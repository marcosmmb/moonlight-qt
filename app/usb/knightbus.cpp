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

#include <limits>

namespace KnightBus {

// Embedded SDK errors --------------------------------------------

namespace {

constexpr int CacheTtlMs = 30000;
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
    return {enabled, library, base};
}

void Client::open(const QString& library, const QString& profile, Purpose purpose)
{
    require(QDir::isAbsolutePath(profile), KB_DENIED);
    sdkCall([&] {
        m_client.open(std::filesystem::u8path(library.toStdString()),
            purpose == Purpose::Export ? KB_EXPORT : KB_INVENTORY, std::filesystem::u8path(profile.toStdString()));
    });
}

void Client::close()
{
    const auto code = m_client.close();
    if (code != KB_OK) {
        qWarning().noquote() << "KnightBus:" << errorText(code);
    }
}

QJsonObject Client::prepare(const QJsonArray& selected, const Cancelled& cancelled)
{
    std::vector<knightbus::sdk::selection> devices;
    for (const auto& value : selected) {
        const auto device = value.toObject();
        bool valid = false;
        const auto id = device["id"].toString().toULongLong(&valid);
        const auto vendor = device["vendor"].toInt(-1);
        const auto product = device["product"].toInt(-1);
        constexpr auto maxId = std::numeric_limits<quint16>::max();
        require(valid && QString::number(id) == device["id"].toString()
                && vendor >= 0 && vendor <= maxId && product >= 0 && product <= maxId, KB_INVALID);
        devices.push_back({id, quint16(vendor), quint16(product)});
    }
    return sdkCall([&] { return decode(m_client.prepare_export(devices, cancelled)); });
}

void Client::start(const QJsonObject& importer, const Cancelled& cancelled,
    const knightbus::sdk::session::failure& failed)
{
    sdkCall([&] { m_client.start_export(encode(importer), UsbPort, ControlPort, cancelled, failed); });
}

bool Client::validIdentity(const QJsonObject& identity)
{
    return sdkCall([&] { return m_client.valid_identity(encode(identity)); });
}

QJsonArray Client::physicalDevices()
{
    const auto bytes = sdkCall([&] { return m_client.devices(); });
    const auto reply = QJsonDocument::fromJson(QByteArray::fromStdString(bytes));
    require(reply.isArray(), KB_INVALID);
    return reply.array();
}

bool Client::canForward(const QString& registry)
{
    bool valid = false;
    const auto id = registry.toULongLong(&valid);
    require(valid, KB_INVALID);
    return sdkCall([&] { return m_client.can_forward(id); });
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

// USB export --------------------------------------------------------------

void Session::begin(const Options& options, const QJsonArray& selected, const Exchange& exchange,
    const Cancelled& cancelled, const knightbus::sdk::session::failure& failed)
{
    stop();
    if (!options.enabled || selected.isEmpty()) {
        return;
    }

    require(!cancelled(), KB_CANCELLED);
    require(selected.size() <= MaxDevices, KB_INVALID, tr("Select up to %1 USB devices.").arg(MaxDevices));

    m_client.open(options.library, options.profile, Purpose::Export);
    try {
        const auto identity = m_client.prepare(selected, cancelled);
        require(!cancelled(), KB_CANCELLED);
        const auto importer = exchange(identity);
        require(!cancelled(), KB_CANCELLED);
        m_client.start(importer, cancelled, failed);
        require(!cancelled(), KB_CANCELLED);
        m_active = true;
    }
    catch (...) {
        stop();
        throw;
    }
}

void Session::stop()
{
    m_active = false;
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

// Serialize SDK session calls on one thread. The generation changes immediately on
// stop, so a queued stop can also interrupt an in-flight exchange or activity.
class KnightBusWorker : public QObject
{
    Q_OBJECT

public:
    explicit KnightBusWorker(const std::atomic<quint64>& generation)
        : m_generation(generation)
        , m_session(m_client)
    {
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
        m_session.stop();
    }

    void start(const KnightBusHost& host, quint64 revision)
    {
        const auto cancelled = [this, revision] { return m_generation.load() != revision; };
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
            m_session.begin(options, selected, exchange, cancelled, [this, revision](quint16 code) {
                QMetaObject::invokeMethod(this, [this, revision, code] {
                    if (m_generation.load() == revision) {
                        failStream({code, errorText(code)});
                    }
                }, Qt::QueuedConnection);
            });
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
        m_client.open(options.library, options.profile);
    }

    void failStream(const Error& error)
    {
        stop();
        emit streamErrorChanged(error.message);
        emit errorChanged(error.message);
        qWarning().noquote() << "KnightBus:" << error.message;
    }

    const std::atomic<quint64>& m_generation;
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
