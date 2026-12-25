#include "knightbus_p.h"

#include <QCoreApplication>
#include <QDebug>
#include <QDir>
#include <QEventLoop>
#include <QFileInfo>
#include <QJsonDocument>
#include <QNetworkAccessManager>
#include <QNetworkProxy>
#include <QNetworkReply>
#include <QRandomGenerator>
#include <QSettings>
#include <QSslKey>
#include <QStandardPaths>
#include <QTimer>
#include <exception>
#include <memory>

#ifdef Q_OS_MACOS
#include <IOKit/IOKitLib.h>
#include <Security/SecTask.h>
#endif

namespace KnightBus {

// Embedded SDK errors --------------------------------------------

namespace {

constexpr int CacheTtlMs = 30000;
constexpr int RequestTimeoutMs = 3000;
// Leave time to renew all eight grants within their 15-second leases.
constexpr int ActivityTimeoutMs = 1000;

QString tr(const char* text)
{
    return QCoreApplication::translate("KnightBus", text);
}

QString errorText(int code)
{
    switch (code) {
    case KB_INVALID:
        return tr("Invalid USB request or response.");
    case KB_STATE:
        return tr("The USB device or exporter is in use.");
    case KB_UNSUPPORTED:
        return tr("This USB device or operation is unsupported.");
    case KB_UNAVAILABLE:
        return tr("Could not initialize USB forwarding.");
    case KB_DENIED:
        return tr("USB device access was denied.");
    case KB_NOT_FOUND:
        return tr("The USB device disconnected. Select it again after reconnecting.");
    case KB_VERSION:
        return tr("The USB library is incompatible with this Moonlight build.");
    case KB_DEADLINE:
        return tr("The USB operation timed out.");
    case KB_CANCELLED:
        return tr("USB setup was cancelled.");
    case KB_CLEANUP:
        return tr("USB cleanup is incomplete. The device cannot be captured again yet.");
    default:
        return tr("USB forwarding failed (error %1).").arg(code);
    }
}

void require(bool condition, int code, const QString& message = {})
{
    if (!condition) {
        throw Error {code, message.isEmpty() ? errorText(code) : message};
    }
}

void require(bool condition, const QString& message)
{
    require(condition, KB_DENIED, message);
}

std::string encode(const QJsonObject& request)
{
    return QJsonDocument(request).toJson(QJsonDocument::Compact).toStdString();
}

QJsonObject decode(const std::string& bytes)
{
    const auto reply = QJsonDocument::fromJson(QByteArray::fromStdString(bytes));
    require(reply.isObject(), KB_INVALID);
    return reply.object();
}

template <typename Operation> auto sdkCall(Operation operation)
{
    try {
        return operation();
    }
    catch (const knightbus::sdk::error& error) {
        throw Error {error.code, errorText(error.code)};
    }
}

} // namespace

Options localOptions()
{
    const QSettings settings;
    const bool enabled = settings.value("usb/enabled", false).toBool();
    // Portable builds keep the USB identity with the selected settings profile.
    const auto base = settings.format() == QSettings::IniFormat
        ? QFileInfo(settings.fileName()).absolutePath()
        : QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
#ifdef Q_OS_MACOS
    const auto library = QDir::cleanPath(QCoreApplication::applicationDirPath() + "/../Frameworks/libknightbus.dylib");
#elif defined(Q_OS_WIN)
    const auto library = QCoreApplication::applicationDirPath() + "/knightbus.dll";
#elif defined(KNIGHTBUS_SYSTEM_LIBRARY)
    const QString library = QString::fromUtf8(KNIGHTBUS_SYSTEM_LIBRARY);
#else
    const auto library = QCoreApplication::applicationDirPath() + "/libknightbus.so";
#endif
    return {enabled, library, base.isEmpty() ? QString() : QDir(base).filePath("KnightBus")};
}

#ifdef Q_OS_MACOS
static bool hasCaptureEntitlement()
{
    const auto task = SecTaskCreateFromSelf(nullptr);
    require(task != nullptr, KB_DENIED);
    const auto value = SecTaskCopyValueForEntitlement(task, CFSTR("com.apple.vm.device-access"), nullptr);
    CFRelease(task);
    const bool allowed = value && CFEqual(value, kCFBooleanTrue);
    if (value) {
        CFRelease(value);
    }
    return allowed;
}
#endif

void Client::open(const QString& library, const QString& stateDirectory, Purpose purpose)
{
#ifdef Q_OS_MACOS
    // macOS rejects ad-hoc signatures carrying the restricted capture entitlement.
    // Only unentitled builds use the system helper, never retry a denied capture.
    m_serviceCapture = purpose == Purpose::Export && !hasCaptureEntitlement();
    if (m_serviceCapture) {
        try {
            m_client.open(std::filesystem::u8path(library.toStdString()), "/var/run/knightbus/control");
        }
        catch (const knightbus::sdk::error& error) {
            throw Error {error.code, tr("This Moonlight build needs the KnightBus service for USB capture.")};
        }
        return;
    }
#else
    Q_UNUSED(purpose)
#endif
    // The SDK creates and protects the final directory itself.
    require(QDir::isAbsolutePath(stateDirectory)
        && QDir().mkpath(QFileInfo(stateDirectory).absolutePath()), KB_DENIED);
    sdkCall([&] {
        m_client.open_embedded(std::filesystem::u8path(library.toStdString()),
            std::filesystem::u8path(stateDirectory.toStdString()));
    });
}

void Client::close()
{
    m_client.close();
}

QJsonObject Client::call(const QStringList& args)
{
    const QJsonObject request {{"kind", "control"}, {"value", QJsonArray::fromStringList(args)}};
    return sdkCall([&] { return decode(m_client.call(encode(request), RequestTimeoutMs)); });
}

QJsonObject Client::activity(const QJsonObject& request, const Cancelled& cancelled)
{
    return sdkCall([&] { return decode(m_client.activity(encode(request), ActivityTimeoutMs, cancelled)); });
}

bool Client::validIdentity(const QJsonObject& identity)
{
    return sdkCall([&] { return m_client.valid_identity(encode(identity)); });
}

QJsonObject Client::hostStatus()
{
    return call({"host-status"})["host"].toObject()["value"].toObject();
}

QJsonArray Client::physicalDevices()
{
    return call({"physical"})["host"].toObject()["value"].toArray();
}

bool Client::canForward(const QString& registry)
{
    const auto reply = call({"physical-inspect", registry});
    require(reply["storage"].isBool(), KB_INVALID);
    return !reply["storage"].toBool();
}

// Device discovery and saved selections -----------------------------------

QJsonArray Inventory::inspect(Client& client, const QJsonArray& physical)
{
    QJsonArray result;
    QMap<Key, Entry> next;
    for (const auto& value : physical) {
        auto device = value.toObject();
        const Key key {device["id"].toString(), device["registry"].toString()};
        const auto cached = m_cache.constFind(key);
        bool selectable = false;
        if (cached != m_cache.cend() && cached->expires > m_clock.elapsed()) {
            selectable = cached->selectable;
            next.insert(key, *cached);
        }
        else {
            try {
                selectable = client.canForward(key.second);
                next.insert(key, {selectable, m_clock.elapsed() + CacheTtlMs});
            }
            catch (const Error& error) {
                // Retry unavailable devices next time. Report SDK failures as errors.
                if (error.code != KB_STATE && error.code != KB_UNSUPPORTED && error.code != KB_DENIED
                    && error.code != KB_NOT_FOUND) {
                    clear();
                    throw;
                }
            }
        }
        device["selectable"] = selectable;
        result.append(device);
    }
    m_cache = next; // Forget disconnected devices.
    return result;
}

// Remember the selected model at its USB port, not an OS capture incarnation.
bool sameSelectedDevice(const QJsonObject& selected, const QJsonObject& physical)
{
    return !selected["id"].toString().isEmpty() && selected["vendor"].isDouble()
        && selected["product"].isDouble() && selected["id"] == physical["id"]
        && selected["vendor"] == physical["vendor"] && selected["product"] == physical["product"];
}

void Client::authorize(const QJsonArray& selected, const Cancelled& cancelled)
{
#ifdef Q_OS_MACOS
    if (m_serviceCapture) {
        return;
    }
    // DeviceCapture needs explicit consent for the current IORegistry entry.
    // Never prompt while listing devices or for a storage device.
    const auto physical = physicalDevices();
    for (const auto& selector : selected) {
        require(!cancelled(), KB_CANCELLED);
        QString registry;
        for (const auto& entry : physical) {
            const auto device = entry.toObject();
            if (sameSelectedDevice(selector.toObject(), device)) {
                registry = device["registry"].toString();
                break;
            }
        }
        bool valid = false;
        const auto id = registry.toULongLong(&valid);
        require(valid && id != 0, KB_NOT_FOUND);
        require(canForward(registry), KB_UNSUPPORTED);
        const auto service = IOServiceGetMatchingService(MACH_PORT_NULL, IORegistryEntryIDMatching(id));
        require(service != IO_OBJECT_NULL, KB_NOT_FOUND);
        const auto result = IOServiceAuthorize(service, kIOServiceInteractionAllowed);
        IOObjectRelease(service);
        require(result == kIOReturnSuccess, KB_DENIED);
    }
#else
    Q_UNUSED(selected)
    Q_UNUSED(cancelled)
#endif
}

// Paired HTTPS identity exchange ------------------------------------------

namespace {

using KnightBusCapability::ProtocolVersion;
constexpr int NonceBytes = 32;
constexpr int CancellationPollMs = 50;

QString newNonce()
{
    QByteArray nonce(NonceBytes, Qt::Uninitialized);
    for (auto& byte : nonce) {
        byte = char(QRandomGenerator::system()->generate());
    }
    return QString::fromLatin1(nonce.toHex());
}

QByteArray requestBody(const QJsonObject& identity, const QString& nonce)
{
    const QJsonObject exporter {
        {"certificate", identity["certificate"]}, {"fingerprint", identity["fingerprint"]}};
    const QJsonObject body {
        {"version", ProtocolVersion},
        {"nonce", nonce},
        {"exporter", exporter},
        {"usb_port", UsbPort},
        {"control_port", ControlPort},
    };
    return QJsonDocument(body).toJson(QJsonDocument::Compact);
}

// Only the certificate pinned while pairing can authorize this request,
// including when the OS already trusts a different peer certificate.
QByteArray readPinnedResponse(
    QNetworkReply& reply, const QSslCertificate& certificate, const Cancelled& cancelled)
{
    reply.setReadBufferSize(MaxResponseBytes + 1);
    QEventLoop loop;
    bool pinned = false;
    bool timedOut = false;
    bool tooLarge = false;
    QByteArray response;
    QObject::connect(&reply, &QNetworkReply::sslErrors, &loop, [&](const QList<QSslError>& errors) {
        if (reply.sslConfiguration().peerCertificate() == certificate) {
            reply.ignoreSslErrors(errors);
        }
    });
    QObject::connect(&reply, &QNetworkReply::encrypted, &loop, [&] {
        pinned = reply.sslConfiguration().peerCertificate() == certificate;
        if (!pinned) {
            reply.abort();
        }
    });
    auto readResponse = [&] {
        response += reply.read(MaxResponseBytes + 1 - response.size());
        if (response.size() > MaxResponseBytes) {
            tooLarge = true;
            reply.abort();
        }
    };
    QObject::connect(&reply, &QNetworkReply::readyRead, &loop, readResponse);
    QObject::connect(&reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    QTimer deadline;
    deadline.setSingleShot(true);
    QObject::connect(&deadline, &QTimer::timeout, &loop, [&] {
        timedOut = true;
        reply.abort();
    });
    deadline.start(ExchangeTimeoutMs);
    QTimer cancellation;
    QObject::connect(&cancellation, &QTimer::timeout, &loop, [&] {
        if (cancelled()) {
            reply.abort();
        }
    });
    cancellation.start(CancellationPollMs);
    if (!reply.isFinished()) {
        loop.exec();
    }
    if (reply.isOpen()) {
        readResponse();
    }

    require(!cancelled(), tr("USB setup cancelled."));
    require(!timedOut, tr("USB setup timed out."));
    require(!tooLarge, tr("The host returned an oversized USB setup response."));
    require(pinned && reply.sslConfiguration().peerCertificate() == certificate,
        tr("The host's certificate does not match the paired identity."));
    const int status = reply.attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    require(status != 404 && status != 501, tr("This host does not support automatic USB setup."));
    require(status == 200 && reply.error() == QNetworkReply::NoError, tr("The host rejected USB setup."));
    return response;
}

QJsonObject requestIdentity(
    const KnightBusHost& host, const QJsonObject& identity, const Cancelled& cancelled)
{
    QNetworkAccessManager nam;
    nam.setProxy(QNetworkProxy::NoProxy);
    QUrl url;
    url.setScheme("https");
    url.setHost(host.address);
    url.setPort(host.httpsPort);
    url.setPath("/knightbus/session");
    QNetworkRequest request(url);
    request.setSslConfiguration(host.clientIdentity);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    request.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    const auto nonce = newNonce();
    std::unique_ptr<QNetworkReply> reply(nam.post(request, requestBody(identity, nonce)));
    const auto response = readPinnedResponse(*reply, host.certificate, cancelled);
    const auto object = QJsonDocument::fromJson(response).object();
    require(object["version"].toInt() == ProtocolVersion && object["nonce"].toString() == nonce,
        tr("The host returned an invalid USB identity."));
    return object["importer"].toObject();
}

} // namespace

QJsonObject exchangeIdentity(const KnightBusHost& host, const QJsonObject& identity,
    const Cancelled& cancelled, const ValidateIdentity& validate)
{
    require(host.protocolVersion == ProtocolVersion,
        tr("USB forwarding unavailable: this host does not support it."));
    require(!host.certificate.isNull() && !host.address.isEmpty() && host.httpsPort != 0
            && !host.clientIdentity.localCertificate().isNull() && !host.clientIdentity.privateKey().isNull(),
        tr("USB forwarding unavailable: the streaming host must be paired in Moonlight."));
    require(validate(identity), tr("KnightBus returned an invalid local identity."));
    require(!cancelled(), tr("USB setup cancelled."));

    // Network waits must not run other worker tasks during setup.
    QJsonObject result;
    std::exception_ptr failure;
    std::unique_ptr<QThread> network(QThread::create([&] {
        try {
            result = requestIdentity(host, identity, cancelled);
        }
        catch (...) {
            failure = std::current_exception();
        }
    }));
    network->setObjectName("KnightBus paired host exchange");
    network->start();
    network->wait();
    if (failure) {
        std::rethrow_exception(failure);
    }
    require(validate(result), tr("The host returned an invalid USB identity."));
    return result;
}

// USB export and lease renewal --------------------------------------------

namespace {

QJsonObject exporterIdentity(const QJsonObject& status)
{
    // Check local prerequisites before reserving the remote importer.
    require(status["exporter"].toBool(), KB_UNSUPPORTED);
    require(status["grant_leases"].toBool(), KB_VERSION);
    require(status["capture_ready"].toBool(), KB_DENIED);
    require(status["role"].toString() != "importer", KB_STATE);
    return {{"certificate", status["certificate"]}, {"fingerprint", status["fingerprint"]}};
}

QJsonArray deviceSelectors(const QJsonArray& selected)
{
    QJsonArray devices;
    for (const auto& value : selected) {
        const auto device = value.toObject();
        devices.append(
            QJsonObject {{"id", device["id"]}, {"vendor", device["vendor"]}, {"product", device["product"]}});
    }
    return devices;
}

} // namespace

void Session::begin(
    const Options& options, const QJsonArray& selected, const Exchange& exchange, const Cancelled& cancelled)
{
    stop();
    if (!options.enabled || selected.isEmpty()) {
        return;
    }

    require(!cancelled(), KB_CANCELLED);
    require(selected.size() <= MaxDevices, KB_INVALID, tr("Select up to %1 USB devices.").arg(MaxDevices));

    m_client.open(options.library, options.stateDirectory, Purpose::Export);
    try {
        const auto identity = exporterIdentity(m_client.hostStatus());
        m_client.authorize(selected, cancelled);
        require(!cancelled(), KB_CANCELLED);
        const auto importer = exchange(identity);
        require(!cancelled(), KB_CANCELLED);

        const QJsonObject request {
            {"operation", "begin_export"},
            {"peer", importer},
            {"devices", deviceSelectors(selected)},
            {"usb", QString("0.0.0.0:%1").arg(UsbPort)},
            {"control", QString("0.0.0.0:%1").arg(ControlPort)},
        };
        m_active = m_client.activity(request, cancelled)["active"].toBool();
        require(m_active, KB_INVALID);
        require(!cancelled(), KB_CANCELLED);
    }
    catch (...) {
        stop();
        throw;
    }
}

void Session::renew(const Cancelled& cancelled)
{
    if (m_active) {
        m_client.activity({{"operation", "poll"}}, cancelled);
    }
}

void Session::stop()
{
    if (m_active) {
        try {
            m_client.activity({{"operation", "stop"}});
        }
        catch (const Error&) {
            // Closing the handle below also attempts to release outstanding leases.
        }
    }
    m_active = false;
    // The shared SDK also rolls back failed setup and attempts release on close.
    m_client.close();
}

} // namespace KnightBus

using namespace KnightBus;

// Preferences and background work -----------------------------------------

namespace {
KnightBusManager* managerInstance = nullptr;

QVariantList loadDevices()
{
    const auto bytes = QSettings().value("usb/devices").toByteArray();
    return QJsonDocument::fromJson(bytes).array().toVariantList();
}

void saveDevices(const QVariantList& devices)
{
    const auto json = QJsonDocument(QJsonArray::fromVariantList(devices));
    QSettings().setValue("usb/devices", json.toJson(QJsonDocument::Compact));
}

} // namespace

// Serialize all SDK work on one thread. The generation changes immediately on
// stop, so a queued stop can also interrupt an in-flight exchange or activity.
class KnightBusWorker : public QObject
{
    Q_OBJECT

public:
    explicit KnightBusWorker(const std::atomic<quint64>& generation)
        : m_generation(generation)
        , m_session(m_client)
    {
        m_renewal = new QTimer(this);
        m_renewal->setTimerType(Qt::PreciseTimer);
        m_renewal->setInterval(RenewIntervalMs);
        connect(m_renewal, &QTimer::timeout, this, &KnightBusWorker::renew);
    }

signals:
    void busyChanged(bool busy);
    void snapshotChanged(const QVariantMap& snapshot);
    void errorChanged(const QString& message);
    void streamErrorChanged(const QString& message);
    void inspected(const QString& registry, bool selectable, const QString& error);

public:
    void stop()
    {
        m_renewal->stop();
        m_session.stop();
    }

    void start(const KnightBusHost& host, quint64 revision)
    {
        const auto cancelled = [&] { return m_generation.load() != revision; };
        if (cancelled()) {
            return;
        }

        stop();
        emit streamErrorChanged({});
        const auto options = localOptions();
        if (!options.enabled) {
            return;
        }
        if (host.protocolVersion != KnightBusCapability::ProtocolVersion) {
            emit streamErrorChanged(tr("USB forwarding unavailable: this host does not support it."));
            return;
        }
        const auto selected = QJsonArray::fromVariantList(loadDevices());
        if (selected.isEmpty()) {
            return;
        }

        const auto validate = [this](const QJsonObject& value) { return m_client.validIdentity(value); };
        const auto exchange = [&](const QJsonObject& identity) {
            return exchangeIdentity(host, identity, cancelled, validate);
        };

        emit busyChanged(true);
        try {
            m_session.begin(options, selected, exchange, cancelled);
            m_activeGeneration = revision;
            m_renewal->start();
        }
        catch (const Error& error) {
            failStream(error);
        }
        emit busyChanged(false);
    }

    void refresh()
    {
        if (m_session.active()) {
            emit busyChanged(false);
            return;
        }

        try {
            openHost();
            if (!m_client.hostStatus()["exporter"].toBool()) {
                throw Error {KB_UNSUPPORTED, tr("USB device discovery is unavailable on this platform.")};
            }
            const auto devices = m_inventory.inspect(m_client, m_client.physicalDevices());
            emit errorChanged({});
            emit snapshotChanged({
                {"physical", devices.toVariantList()},
                {"inventoryReady", true},
                {"inventoryError", QString()},
                {"inventoryErrorCode", 0},
                {"needsUpdate", false},
            });
        }
        catch (const Error& error) {
            m_inventory.clear();
            emit snapshotChanged({
                {"physical", QVariantList{}},
                {"inventoryReady", false},
                {"inventoryError", error.message},
                {"inventoryErrorCode", error.code},
                {"needsUpdate", error.code == KB_VERSION},
            });
            emit errorChanged(error.message);
            qWarning().noquote() << "KnightBus:" << error.message;
        }
        m_client.close();
        emit busyChanged(false);
    }

    void inspect(const QString& registry)
    {
        bool selectable = false;
        QString error;
        if (m_session.active()) {
            error = tr("Change device selection after the stream ends.");
        }
        else {
            try {
                openHost();
                selectable = m_client.canForward(registry);
                if (!selectable) {
                    error = tr("This device cannot be forwarded here.");
                }
            }
            catch (const Error& failure) {
                error = failure.message;
            }
            m_client.close();
        }
        if (!selectable) {
            m_inventory.clear();
        }
        emit inspected(registry, selectable, error);
        emit busyChanged(false);
    }

private:
    void openHost()
    {
        const auto options = localOptions();
        m_client.open(options.library, options.stateDirectory);
    }

    void renew()
    {
        const auto cancelled = [this] { return m_generation.load() != m_activeGeneration; };
        if (cancelled()) {
            stop();
            return;
        }
        try {
            m_session.renew(cancelled);
        }
        catch (const Error& error) {
            failStream(error);
        }
    }

    void failStream(const Error& error)
    {
        stop();
        emit streamErrorChanged(error.message);
        emit errorChanged(error.message);
        qWarning().noquote() << "KnightBus:" << error.message;
    }

    const std::atomic<quint64>& m_generation;
    quint64 m_activeGeneration = 0;
    QTimer* m_renewal;
    Inventory m_inventory;
    Client m_client;
    Session m_session;
};

// UI and streaming lifecycle ----------------------------------------------

KnightBusManager::KnightBusManager(QObject* parent)
    : QObject(parent)
{
    Q_ASSERT(!managerInstance);
    managerInstance = this;
    m_worker = new KnightBusWorker(m_generation);
    m_worker->moveToThread(&m_thread);
    connect(m_worker, &KnightBusWorker::inspected, this, &KnightBusManager::finishInspection);
    connect(m_worker, &KnightBusWorker::busyChanged, this, [this](bool busy) {
        m_busy = busy;
        emit busyChanged();
    });
    connect(m_worker, &KnightBusWorker::snapshotChanged, this, [this](const QVariantMap& snapshot) {
        m_snapshot = snapshot;
        emit snapshotChanged();
    });
    connect(m_worker, &KnightBusWorker::errorChanged, this, [this](const QString& message) {
        m_errorMessage = message;
        emit errorMessageChanged();
    });
    connect(m_worker, &KnightBusWorker::streamErrorChanged, this, [this](const QString& message) {
        m_lastStreamError = message;
        emit lastStreamErrorChanged();
    });
    connect(&m_thread, &QThread::finished, m_worker, &QObject::deleteLater);
    m_thread.setObjectName("KnightBus management");
    m_thread.start();
}

KnightBusManager::~KnightBusManager()
{
    m_generation.fetch_add(1);
    QMetaObject::invokeMethod(m_worker, [this] { m_worker->stop(); }, Qt::BlockingQueuedConnection);
    m_thread.quit();
    m_thread.wait();
    managerInstance = nullptr;
}

KnightBusManager* KnightBusManager::instance()
{
    return managerInstance;
}

int KnightBusManager::maxDevices() const
{
    return MaxDevices;
}

bool KnightBusManager::enabled() const
{
    return QSettings().value("usb/enabled", false).toBool();
}

QVariantList KnightBusManager::selectedDevices() const
{
    return loadDevices();
}

void KnightBusManager::setEnabled(bool enabled)
{
    // Save the setting before cancelling pending stream setup.
    QSettings().setValue("usb/enabled", enabled);
    m_pendingDevice.clear();
    streamStopped();
    emit preferencesChanged();
}

void KnightBusManager::finishInspection(const QString& registry, bool selectable, const QString& error)
{
    if (m_pendingDevice["registry"].toString() != registry) {
        return;
    }
    if (selectable) {
        auto devices = loadDevices();
        if (devices.size() < MaxDevices && !devices.contains(m_pendingDevice)) {
            devices.append(m_pendingDevice);
            saveDevices(devices);
            streamStopped();
            emit preferencesChanged();
        }
    }
    m_pendingDevice.clear();
    m_errorMessage = error;
    emit errorMessageChanged();
}

void KnightBusManager::setDeviceAllowed(const QVariantMap& device, bool allowed)
{
    auto devices = loadDevices();
    for (auto entry = devices.begin(); entry != devices.end(); ++entry) {
        const auto saved = entry->toMap();
        if (sameSelectedDevice(QJsonObject::fromVariantMap(saved), QJsonObject::fromVariantMap(device))) {
            if (!allowed) {
                devices.erase(entry);
                saveDevices(devices);
                streamStopped();
                emit preferencesChanged();
            }
            return;
        }
    }
    if (!allowed || m_busy || devices.size() >= MaxDevices
        || !m_snapshot["physical"].toList().contains(device)) {
        return;
    }
    m_pendingDevice = device;
    m_busy = true;
    emit busyChanged();
    const auto registry = device["registry"].toString();
    QMetaObject::invokeMethod(
        m_worker, [this, registry] { m_worker->inspect(registry); }, Qt::QueuedConnection);
}

void KnightBusManager::refresh()
{
    if (m_busy) {
        return;
    }
    m_busy = true;
    emit busyChanged();
    QMetaObject::invokeMethod(m_worker, [this] { m_worker->refresh(); }, Qt::QueuedConnection);
}

void KnightBusManager::streamStarted(const KnightBusHost& host)
{
    const quint64 revision = m_generation.fetch_add(1) + 1;
    QMetaObject::invokeMethod(
        m_worker, [this, host, revision] { m_worker->start(host, revision); }, Qt::QueuedConnection);
}

void KnightBusManager::streamStopped()
{
    const quint64 revision = m_generation.fetch_add(1) + 1;
    QMetaObject::invokeMethod(
        m_worker,
        [this, revision] {
            if (m_generation.load() == revision) {
                m_worker->stop();
            }
        },
        Qt::QueuedConnection);
}

#include "knightbus.moc"
