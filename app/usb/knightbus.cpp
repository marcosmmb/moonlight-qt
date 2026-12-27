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

namespace KnightBus {

// Embedded SDK errors --------------------------------------------

namespace {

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

template <typename Operation> auto sdkCall(Operation operation, bool storage = false)
{
    try {
        return operation();
    }
    catch (const knightbus::sdk::error& error) {
        if (storage && (error.code == KB_STATE || error.code == KB_DENIED)) {
            throw Error {error.code, tr("Could not share the drive. Close local files and check removable volume access.")};
        }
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

void openSession(knightbus::sdk::session& session, const Options& options, KbRole role)
{
    require(QDir::isAbsolutePath(options.profile), KB_DENIED);
    sdkCall([&] {
        session.open(std::filesystem::u8path(options.library.toStdString()), role,
            std::filesystem::u8path(options.profile.toStdString()));
    });
}

// Preserve full-width identifiers in Qt settings and QML.
QVariantMap displayDevice(const knightbus::sdk::device& device)
{
    return {{"id", QString::number(device.model.id)}, {"registry", QString::number(device.registry)},
        {"vendor", int(device.model.vendor)}, {"product", int(device.model.product)},
        {"name", QString::fromStdString(device.name)}, {"selectable", device.selectable}};
}

std::vector<knightbus::sdk::selection> selectedModels(const QJsonArray& selected)
{
    require(selected.size() <= MaxDevices, KB_INVALID, tr("Select up to %1 USB devices.").arg(MaxDevices));
    std::vector<knightbus::sdk::selection> models;
    for (const auto& value : selected) {
        const auto device = value.toObject();
        models.push_back(sdkCall([&] {
            return knightbus::sdk::selection::saved(device["id"].toString().toStdString(),
                device["vendor"].toInt(-1), device["product"].toInt(-1));
        }));
    }
    return models;
}

// Remember the selected model at its USB port, not an OS capture incarnation.
bool sameSelectedDevice(const QJsonObject& selected, const QJsonObject& physical)
{
    return selected["storage"].toBool() == physical["storage"].toBool()
        && !selected["id"].toString().isEmpty() && selected["vendor"].isDouble()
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

QByteArray requestBody(const QJsonObject& identity, const QString& nonce, bool storage)
{
    const QJsonObject exporter {
        {"certificate", identity["certificate"]}, {"fingerprint", identity["fingerprint"]}};
    QJsonObject body {
        {"version", ProtocolVersion},
        {"nonce", nonce},
        {"exporter", exporter},
        {"usb_port", UsbPort},
        {"control_port", ControlPort},
    };
    if (storage) {
        body.insert("storage", true);
    }
    return QJsonDocument(body).toJson(QJsonDocument::Compact);
}

// Only the certificate pinned while pairing can authorize this request,
// including when the OS already trusts a different peer certificate.
QByteArray readPinnedResponse(
    QNetworkReply& reply, const QSslCertificate& certificate, const Cancelled& cancelled, bool storage)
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
    require(!storage || status != 403, tr("The host refused USB forwarding. Check the host's USB storage setting."));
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
    std::unique_ptr<QNetworkReply> reply(nam.post(request, requestBody(identity, nonce, !host.storage.isEmpty())));
    const auto response = readPinnedResponse(*reply, host.certificate, cancelled, !host.storage.isEmpty());
    const auto object = QJsonDocument::fromJson(response).object();
    require(object["version"].toInt() == ProtocolVersion && object["nonce"].toString() == nonce,
        tr("The host returned an invalid USB identity."));
    if (!host.storage.isEmpty()) {
        require(object["storage"].toBool(), tr("The host did not accept USB storage."));
    }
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

} // namespace KnightBus

using namespace KnightBus;

// Preferences and background work -----------------------------------------

namespace {
KnightBusManager* managerInstance = nullptr;

// Keep drive preferences out of the ordinary, automatically forwarded devices.
constexpr auto StorageKey = "usb/storage";

QVariantMap storagePreference()
{
    const auto saved = QJsonDocument::fromJson(QSettings().value(StorageKey).toByteArray()).object();
    if (!saved["id"].toString().toULongLong() || saved["vendor"].toInt(-1) < 0 || saved["product"].toInt(-1) < 0) {
        return {};
    }
    return {{"id", saved["id"].toString()}, {"vendor", saved["vendor"].toInt()},
        {"product", saved["product"].toInt()}, {"name", saved["name"].toString()}, {"storage", true}};
}

QVariantList loadDevices()
{
    const auto bytes = QSettings().value("usb/devices").toByteArray();
    QVariantList devices;
    for (const auto& entry : QJsonDocument::fromJson(bytes).array()) {
        if (!entry.toObject().contains("storage")) {
            devices.append(entry.toVariant());
        }
    }
    return devices;
}

void saveDevices(const QVariantList& devices)
{
    const auto json = QJsonDocument(QJsonArray::fromVariantList(devices));
    QSettings().setValue("usb/devices", json.toJson(QJsonDocument::Compact));
}

} // namespace

void KnightBus::rememberStorage(const QVariantMap& device)
{
    // A live registry ID and approval belong exclusively to one stream.
    const auto row = QJsonObject::fromVariantMap(device);
    const QJsonObject saved {{"id", row["id"]}, {"vendor", row["vendor"]},
                             {"product", row["product"]}, {"name", row["name"]}};
    QSettings().setValue(StorageKey, QJsonDocument(saved).toJson(QJsonDocument::Compact));
}

QVariantMap KnightBus::matchingStorage(const QVariantMap& preference, const QVariantList& devices)
{
    const auto selected = QJsonObject::fromVariantMap(preference);
    QVariantMap match;
    for (const auto& entry : devices) {
        const auto live = entry.toMap();
        if (sameSelectedDevice(selected, QJsonObject::fromVariantMap(live))) {
            if (!match.isEmpty() || !live.value("storage").toBool() || !live.value("selectable").toBool()
                || !live.value("registry").toString().toULongLong()) {
                return {};
            }
            match = live;
        }
    }
    return match;
}

// Serialize SDK session calls on one thread. The generation changes immediately on
// stop, so a queued stop can also interrupt an in-flight exchange or activity.
class KnightBusWorker : public QObject
{
    Q_OBJECT

public:
    explicit KnightBusWorker(const std::atomic<quint64>& generation)
        : m_generation(generation)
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
        const auto code = m_session.close();
        if (code != KB_OK) {
            qWarning().noquote() << "KnightBus:" << errorText(code);
        }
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
        auto selected = QJsonArray::fromVariantList(loadDevices());
        if (!host.storage.isEmpty()) {
            selected.append(QJsonObject::fromVariantMap(host.storage));
        }
        if (selected.isEmpty()) {
            return;
        }

        const auto exchange = [&](const std::string& identity) {
            return encode(exchangeIdentity(host, decode(identity), cancelled, [this](const QJsonObject& value) {
                return m_session.valid_identity(encode(value));
            }));
        };
        const auto failed = [this, revision](quint16 code) {
            QMetaObject::invokeMethod(this, [this, revision, code] {
                if (m_generation.load() == revision) {
                    failStream({code, errorText(code)});
                }
            }, Qt::QueuedConnection);
        };

        emit busyChanged(true);
        try {
            const auto models = selectedModels(selected);
            openSession(m_session, options, KB_EXPORT);
#ifdef KB_MANAGED_STORAGE
            const auto registry = host.storage.value("registry").toString().toULongLong();
            require(host.storage.isEmpty() || registry != 0, KB_INVALID);
            sdkCall([&] { m_session.share(models, UsbPort, ControlPort, exchange, cancelled, failed, registry); }, registry != 0);
#else
            require(host.storage.isEmpty(), KB_VERSION);
            sdkCall([&] { m_session.share(models, UsbPort, ControlPort, exchange, cancelled, failed); });
#endif
        }
        catch (const Error& error) {
            failStream(error);
        }
        emit busyChanged(false);
    }

    QVariantMap storageForPrompt(const QVariantMap& preference)
    {
        if (m_session.exporting()) {
            return {};
        }
        try {
            return matchingStorage(preference, inventory());
        }
        catch (const Error& error) {
            stop();
            emit errorChanged(error.message);
            return {};
        }
    }

    void refresh()
    {
        if (m_session.exporting()) {
            emit busyChanged(false);
            return;
        }

        try {
            const auto devices = inventory();
            emit errorChanged({});
            emit snapshotChanged({
                {"physical", devices},
                {"inventoryReady", true},
                {"inventoryError", QString()},
                {"inventoryErrorCode", 0},
                {"needsUpdate", false},
            });
        }
        catch (const Error& error) {
            stop();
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
        emit busyChanged(false);
    }

    void inspect(const QString& registry, bool storage)
    {
        bool selectable = false;
        QString error;
        if (m_session.exporting()) {
            error = tr("Change device selection after the stream ends.");
        }
        else {
            try {
                openInventory();
                bool valid = false;
                const auto id = registry.toULongLong(&valid);
                require(valid, KB_INVALID);
                selectable = sdkCall([&] {
#ifdef KB_MANAGED_STORAGE
                    if (storage) {
                        return m_session.storage_candidate(id);
                    }
#endif
                    return !storage && m_session.can_forward(id);
                });
                if (!selectable) {
                    error = tr("This device cannot be forwarded here.");
                }
            }
            catch (const Error& failure) {
                error = failure.message;
            }
        }
        emit inspected(registry, selectable, error);
        emit busyChanged(false);
    }

private:
    QVariantList inventory()
    {
        openInventory();
        QVariantList devices;
        for (const auto& device : sdkCall([&] { return m_session.inventory(); })) {
            auto row = displayDevice(device);
#ifdef KB_MANAGED_STORAGE
            if (!device.selectable) {
                try {
                    if (m_session.storage_candidate(device.registry)) {
                        row["storage"] = true;
                        row["selectable"] = true;
                    }
                }
                catch (const knightbus::sdk::error&) {
                    // A drive disappearing during inspection must not hide other devices.
                }
            }
#endif
            devices.append(row);
        }
        return devices;
    }

    void openInventory()
    {
        if (!m_session.discovering()) {
            openSession(m_session, localOptions(), KB_INVENTORY);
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
    knightbus::sdk::session m_session;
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
        // The SDL loop runs without pumping queued Qt signals.
        {
            QMutexLocker locker(&m_errorLock);
            m_lastStreamError = message;
        }
        QMetaObject::invokeMethod(this, &KnightBusManager::lastStreamErrorChanged, Qt::QueuedConnection);
    }, Qt::DirectConnection);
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
    auto devices = loadDevices();
    const auto storage = storagePreference();
    if (!storage.isEmpty()) {
        devices.append(storage);
    }
    return devices;
}

QVariantMap KnightBusManager::storageForPrompt()
{
    const auto preference = storagePreference();
    if (!enabled() || preference.isEmpty()) {
        return {};
    }
    // Settings may never have been opened, or the drive may have reconnected.
    // Read fresh inventory on the SDK thread without blocking the UI.
    QVariantMap live;
    QMetaObject::invokeMethod(m_worker, [&] {
        live = m_worker->storageForPrompt(preference);
    }, Qt::BlockingQueuedConnection);
    return live;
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
        if (selectedDevices().size() < MaxDevices && !devices.contains(m_pendingDevice)) {
            if (m_pendingDevice.value("storage").toBool()) {
                rememberStorage(m_pendingDevice);
            }
            else {
                devices.append(m_pendingDevice);
                saveDevices(devices);
            }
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
    const bool storage = device.value("storage").toBool();
    if (storage && !allowed) {
        if (sameSelectedDevice(QJsonObject::fromVariantMap(storagePreference()), QJsonObject::fromVariantMap(device))) {
            QSettings().remove(StorageKey);
            streamStopped();
            emit preferencesChanged();
        }
        return;
    }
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
    if (!allowed || !enabled() || m_busy || selectedDevices().size() >= MaxDevices
        || (storage && !storagePreference().isEmpty())
        || !m_snapshot["physical"].toList().contains(device)) {
        return;
    }
    m_pendingDevice = device;
    m_busy = true;
    emit busyChanged();
    const auto registry = device["registry"].toString();
    QMetaObject::invokeMethod(
        m_worker, [this, registry, storage] { m_worker->inspect(registry, storage); }, Qt::QueuedConnection);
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

QString KnightBusManager::lastStreamError() const
{
    QMutexLocker locker(&m_errorLock);
    return m_lastStreamError;
}

void KnightBusManager::streamStarted(const KnightBusHost& host)
{
    QMutexLocker locker(&m_errorLock);
    m_lastStreamError.clear();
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
