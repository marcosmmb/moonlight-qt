#include "knightbus.h"
#include <knightbus.hpp>

#include <QCoreApplication>
#include <QDebug>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonDocument>
#include <QMap>
#include <QNetworkAccessManager>
#include <QNetworkProxy>
#include <QNetworkReply>
#include <QRandomGenerator>
#include <QSettings>
#include <QSslKey>
#include <QStandardPaths>
#include <QTimer>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>

namespace {
enum SdkStatus
{
    SdkInvalid = KB_INVALID,
    SdkInUse = KB_STATE,
    SdkUnsupported = KB_UNSUPPORTED,
    SdkUnavailable = KB_UNAVAILABLE,
    SdkDenied = KB_DENIED,
    SdkNotFound = KB_NOT_FOUND,
    SdkVersion = KB_VERSION,
    SdkDeadline = KB_DEADLINE,
    SdkCancelled = KB_CANCELLED,
    SdkExhausted = KB_EXHAUSTED,
    SdkInternal = KB_INTERNAL,
    SdkCleanup = KB_CLEANUP,
};

constexpr quint64 RequestTimeoutMs = 3000;
// Leave time to renew all eight grants within their 15-second leases.
constexpr quint64 ActivityTimeoutMs = 1000;

// USB data stays in KnightBus.
class KnightBusControl
{
public:
    virtual ~KnightBusControl() = default;
    virtual void open(const QString& library, const QString& endpoint) = 0;
    virtual QJsonObject call(const QJsonObject& request) = 0;
    virtual void close() = 0;
    virtual bool validIdentity(const QJsonObject& identity) = 0;
    virtual QJsonObject activity(const QJsonObject& request, const std::function<bool()>& cancelled = {})
        = 0;
};

struct KnightBusError
{
    int code;
    QString message;
};

class KnightBusClient final : public KnightBusControl
{
public:
    ~KnightBusClient() override;
    void open(const QString& library, const QString& endpoint) override;
    QJsonObject call(const QJsonObject& request) override;
    void close() override;
    static QString errorText(int code);
    bool validIdentity(const QJsonObject& identity) override;
    QJsonObject activity(const QJsonObject& request, const std::function<bool()>& cancelled = {}) override;

private:
    knightbus::sdk::client m_client;
};

QString tr(const char* text) { return QCoreApplication::translate("KnightBus", text); }

void require(bool condition, int code, const QString& message = {})
{
    if (!condition) {
        throw KnightBusError { code, message.isEmpty() ? KnightBusClient::errorText(code) : message };
    }
}

void require(bool condition, const QString& message) { require(condition, SdkDenied, message); }

QJsonObject kbControl(const QStringList& args)
{
    return { { "kind", "control" }, { "value", QJsonArray::fromStringList(args) } };
}

QString KnightBusClient::errorText(int code)
{
    switch (code) {
    case SdkInvalid:
        return tr("Invalid USB service request or response.");
    case SdkInUse:
        return tr("The USB device or service is in use.");
    case SdkUnsupported:
        return tr("This USB device or operation is unsupported.");
    case SdkUnavailable:
        return tr("Could not reach the local USB service.");
    case SdkDenied:
        return tr("USB device access was denied.");
    case SdkNotFound:
        return tr("The USB device disconnected. Select it again after reconnecting.");
    case SdkVersion:
        return tr("Update the local KnightBus service to match this Moonlight build.");
    case SdkDeadline:
        return tr("The USB service did not respond in time.");
    case SdkCancelled:
        return tr("USB setup was cancelled.");
    case SdkCleanup:
        return tr("USB cleanup is incomplete. The device cannot be captured again yet.");
    default:
        return tr("USB forwarding failed (error %1).").arg(code);
    }
}

KnightBusClient::~KnightBusClient() { close(); }

void KnightBusClient::open(const QString& library, const QString& endpoint)
{
    try {
        m_client.open(
            std::filesystem::u8path(library.toUtf8().toStdString()), endpoint.toUtf8().toStdString());
    } catch (const knightbus::sdk::error& error) {
        throw KnightBusError { error.code, errorText(error.code) };
    }
}

QJsonObject decodeResponse(const std::string& bytes)
{
    QJsonParseError parse;
    const auto doc = QJsonDocument::fromJson(QByteArray::fromStdString(bytes), &parse);
    require(parse.error == QJsonParseError::NoError && doc.isObject(), SdkInvalid);
    return doc.object();
}

QJsonObject KnightBusClient::call(const QJsonObject& request)
{
    try {
        return decodeResponse(m_client.call(
            QJsonDocument(request).toJson(QJsonDocument::Compact).toStdString(), RequestTimeoutMs));
    } catch (const knightbus::sdk::error& error) {
        throw KnightBusError { error.code, errorText(error.code) };
    }
}

QJsonObject KnightBusClient::activity(const QJsonObject& request, const std::function<bool()>& cancelled)
{
    try {
        return decodeResponse(
            m_client.activity(QJsonDocument(request).toJson(QJsonDocument::Compact).toStdString(),
                ActivityTimeoutMs, cancelled));
    } catch (const knightbus::sdk::error& error) {
        throw KnightBusError { error.code, errorText(error.code) };
    }
}

bool KnightBusClient::validIdentity(const QJsonObject& identity)
{
    try {
        return m_client.valid_identity(QJsonDocument(identity).toJson(QJsonDocument::Compact).toStdString());
    } catch (const knightbus::sdk::error& error) {
        throw KnightBusError { error.code, errorText(error.code) };
    }
}

void KnightBusClient::close() { m_client.close(); }

// Inspect devices without capturing them.
class KnightBusInventory
{
public:
    static constexpr int CacheTtlMs = 30000;
    KnightBusInventory() { m_clock.start(); }
    QJsonArray inspect(KnightBusControl& control, const QJsonArray& physical);
    void clear() { m_cache.clear(); }

private:
    struct Entry
    {
        bool selectable;
        qint64 expires;
    };
    using Key = QPair<QString, QString>;
    QMap<Key, Entry> m_cache;
    QElapsedTimer m_clock;
};

QJsonArray KnightBusInventory::inspect(KnightBusControl& control, const QJsonArray& physical)
{
    QJsonArray result;
    QMap<Key, Entry> next;
    for (const auto& value : physical) {
        auto device = value.toObject();
        const Key key { device["id"].toString(), device["registry"].toString() };
        const auto cached = m_cache.constFind(key);
        bool selectable = false;
        if (cached != m_cache.cend() && cached->expires > m_clock.elapsed()) {
            selectable = cached->selectable;
            next.insert(key, *cached);
        } else {
            try {
                const auto reply = control.call(kbControl({ "physical-inspect", key.second }));
                if (!reply["storage"].isBool()) {
                    throw KnightBusError { SdkInvalid, KnightBusClient::errorText(SdkInvalid) };
                }
                selectable = !reply["storage"].toBool();
                next.insert(key, { selectable, m_clock.elapsed() + CacheTtlMs });
            } catch (const KnightBusError& error) {
                // Retry unavailable devices next time. Report service failures as errors.
                if (error.code != SdkInUse && error.code != SdkUnsupported && error.code != SdkDenied
                    && error.code != SdkNotFound) {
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

class KnightBusTrust
{
public:
    static constexpr int ProtocolVersion = KnightBusCapability::ProtocolVersion;
    static constexpr int UsbPort = 3337;
    static constexpr int ControlPort = 3338;
    static constexpr int RequestTimeoutMs = 3000;
    static constexpr int MaxResponseBytes = 64 * 1024;
    static constexpr int NonceBytes = 32;

    using IdentityValidator = std::function<bool(const QJsonObject&)>;
    static QJsonObject exchange(const KnightBusHost& host, const QJsonObject& identity,
        const std::function<bool()>& cancelled, const IdentityValidator& validate);

private:
    static QJsonObject request(const KnightBusHost& host, const QJsonObject& identity,
        const std::function<bool()>& cancelled, const IdentityValidator& validate);
};

QJsonObject KnightBusTrust::exchange(const KnightBusHost& host, const QJsonObject& identity,
    const std::function<bool()>& cancelled, const IdentityValidator& validate)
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
            result = request(host, identity, cancelled, validate);
        } catch (...) {
            failure = std::current_exception();
        }
    }));
    network->setObjectName("KnightBus paired host exchange");
    network->start();
    network->wait();
    if (failure) {
        std::rethrow_exception(failure);
    }
    return result;
}

QJsonObject KnightBusTrust::request(const KnightBusHost& host, const QJsonObject& identity,
    const std::function<bool()>& cancelled, const IdentityValidator& validate)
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
    QByteArray nonce(NonceBytes, Qt::Uninitialized);
    for (auto& byte : nonce) {
        byte = char(QRandomGenerator::system()->generate());
    }
    const auto nonceHex = QString::fromLatin1(nonce.toHex());
    const QJsonObject body { { "version", ProtocolVersion }, { "nonce", nonceHex },
        { "exporter",
            QJsonObject {
                { "certificate", identity["certificate"] }, { "fingerprint", identity["fingerprint"] } } },
        { "usb_port", UsbPort }, { "control_port", ControlPort } };
    std::unique_ptr<QNetworkReply> reply(
        nam.post(request, QJsonDocument(body).toJson(QJsonDocument::Compact)));
    reply->setReadBufferSize(MaxResponseBytes + 1);
    QEventLoop loop;
    bool pinned = false;
    bool timedOut = false;
    bool tooLarge = false;
    QByteArray response;
    QObject::connect(reply.get(), &QNetworkReply::sslErrors, &loop, [&](const QList<QSslError>& errors) {
        if (reply->sslConfiguration().peerCertificate() == host.certificate) {
            reply->ignoreSslErrors(errors);
        }
    });
    QObject::connect(reply.get(), &QNetworkReply::encrypted, &loop, [&] {
        pinned = reply->sslConfiguration().peerCertificate() == host.certificate;
        if (!pinned) {
            reply->abort();
        }
    });
    auto readResponse = [&] {
        response += reply->read(MaxResponseBytes + 1 - response.size());
        if (response.size() > MaxResponseBytes) {
            tooLarge = true;
            reply->abort();
        }
    };
    QObject::connect(reply.get(), &QNetworkReply::readyRead, &loop, readResponse);
    QObject::connect(reply.get(), &QNetworkReply::finished, &loop, &QEventLoop::quit);
    QTimer deadline;
    deadline.setSingleShot(true);
    QObject::connect(&deadline, &QTimer::timeout, &loop, [&] {
        timedOut = true;
        reply->abort();
    });
    deadline.start(RequestTimeoutMs);
    QTimer cancellation;
    constexpr int CancellationPollMs = 50;
    QObject::connect(&cancellation, &QTimer::timeout, &loop, [&] {
        if (cancelled()) {
            reply->abort();
        }
    });
    cancellation.start(CancellationPollMs);
    if (!reply->isFinished()) {
        loop.exec();
    }
    readResponse();
    require(!cancelled(), tr("USB setup cancelled."));
    require(!timedOut, tr("USB setup timed out."));
    require(!tooLarge, tr("The host returned an oversized USB setup response."));
    require(pinned && reply->sslConfiguration().peerCertificate() == host.certificate,
        tr("The host's certificate does not match the paired identity."));
    const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    require(status != 404 && status != 501, tr("This host does not support automatic USB setup."));
    require(status == 200 && reply->error() == QNetworkReply::NoError, tr("The host rejected USB setup."));
    const auto document = QJsonDocument::fromJson(response);
    const auto object = document.object();
    require(object["version"].toInt() == ProtocolVersion && object["nonce"].toString() == nonceHex
            && validate(object["importer"].toObject()),
        tr("The host returned an invalid USB identity."));
    return object["importer"].toObject();
}

// Remember the selected model at its USB port, not an OS capture incarnation.
bool sameSelectedDevice(const QJsonObject& selected, const QJsonObject& physical)
{
    return !selected["id"].toString().isEmpty() && selected["vendor"].isDouble()
        && selected["product"].isDouble() && selected["id"] == physical["id"]
        && selected["vendor"] == physical["vendor"] && selected["product"] == physical["product"];
}

// Application policy and authenticated exchange stay here; KnightBus owns leases.
class KnightBusSession
{
public:
    static constexpr int MaxDevices = KB_MAX_ACTIVITY_DEVICES;
    static constexpr int RenewIntervalMs = 3000;
    explicit KnightBusSession(KnightBusControl& control)
        : m_control(control)
    {
    }
    using IdentityExchange = std::function<QJsonObject(const QJsonObject&)>;
    void begin(const QJsonObject& options, const QJsonArray& selected, const IdentityExchange& exchange,
        const std::function<bool()>& cancelled);
    void renew(const std::function<bool()>& cancelled = {});
    void stop();
    bool active() const { return m_active; }

private:
    KnightBusControl& m_control;
    bool m_active = false;
};

void KnightBusSession::begin(const QJsonObject& options, const QJsonArray& selected,
    const IdentityExchange& exchange, const std::function<bool()>& cancelled)
{
    stop();
    if (!options["enabled"].toBool() || selected.isEmpty()) {
        return;
    }
    require(!cancelled(), SdkCancelled);
    require(selected.size() <= MaxDevices, SdkInvalid, tr("Select up to eight USB devices."));
    m_control.open(options["library"].toString(), options["endpoint"].toString());
    try {
        const auto status
            = m_control.call(kbControl({ "host-status" }))["host"].toObject()["value"].toObject();
        // Avoid reserving the remote importer when local prerequisites are missing.
        // The SDK rechecks these conditions when creating the activity.
        require(status["exporter"].toBool(), SdkUnsupported);
        require(status["grant_leases"].toBool(), SdkVersion);
        require(status["capture_ready"].toBool(), SdkDenied);
        require(status["role"].toString() != "importer", SdkInUse);
        require(!cancelled(), SdkCancelled);
        // The identity API accepts only these two fields, not host capabilities.
        const QJsonObject identity {
            { "certificate", status["certificate"] }, { "fingerprint", status["fingerprint"] } };
        const auto importer = exchange(identity);
        require(!cancelled(), SdkCancelled);
        QJsonArray devices;
        for (const auto& value : selected) {
            const auto device = value.toObject();
            devices.append(QJsonObject {
                { "id", device["id"] }, { "vendor", device["vendor"] }, { "product", device["product"] } });
        }
        const auto result = m_control.activity(
            { { "operation", "begin_export" }, { "peer", importer }, { "devices", devices },
                { "usb", options["usb"] }, { "control", options["control"] } },
            cancelled);
        m_active = result["active"].toBool();
        require(m_active, SdkInvalid);
        require(!cancelled(), SdkCancelled);
    } catch (...) {
        stop();
        throw;
    }
}

void KnightBusSession::renew(const std::function<bool()>& cancelled)
{
    if (m_active) {
        m_control.activity({ { "operation", "poll" } }, cancelled);
    }
}

void KnightBusSession::stop()
{
    if (m_active) {
        try {
            m_control.activity({ { "operation", "stop" } });
        } catch (const KnightBusError&) {
        }
    }
    m_active = false;
    // The shared SDK also rolls back failed setup and attempts release on close.
    m_control.close();
}

} // namespace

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

QJsonObject localOptions()
{
    QJsonObject options { { "enabled", QSettings().value("usb/enabled", false).toBool() } };
#ifdef Q_OS_MACOS
    options["library"]
        = QDir::cleanPath(QCoreApplication::applicationDirPath() + "/../Frameworks/libknightbus.dylib");
    options["endpoint"] = "/var/run/knightbus/control";
#elif defined(Q_OS_WIN)
    options["library"] = QCoreApplication::applicationDirPath() + "/knightbus.dll";
    options["endpoint"] = "\\\\.\\pipe\\knightbus-control";
#else
    options["library"] = QCoreApplication::applicationDirPath() + "/libknightbus.so";
    options["endpoint"] = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation) + "/knightbus/control";
#endif
    options["usb"] = QString("0.0.0.0:%1").arg(KnightBusTrust::UsbPort);
    options["control"] = QString("0.0.0.0:%1").arg(KnightBusTrust::ControlPort);
    return options;
}
} // namespace

// Runs SDK calls off the UI and streaming threads.
class KnightBusWorker : public QObject
{
    Q_DECLARE_TR_FUNCTIONS(KnightBus)
public:
    explicit KnightBusWorker(KnightBusManager* manager)
        : m_manager(manager)
        , m_generation(manager->m_generation)
        , m_session(m_client)
    {
    }

    void initialize()
    {
        auto timer = new QTimer(this);
        timer->setTimerType(Qt::PreciseTimer);
        timer->setInterval(KnightBusSession::RenewIntervalMs);
        connect(timer, &QTimer::timeout, this, &KnightBusWorker::renew);
        timer->start();
    }

    void stop()
    {
        m_session.stop();
        m_activeGeneration = 0;
    }

    void start(const KnightBusHost& host, quint64 revision)
    {
        if (m_generation.load() != revision) {
            return;
        }
        stop();
        setStreamError({});
        const auto options = localOptions();
        if (!options["enabled"].toBool()) {
            return;
        }
        if (host.protocolVersion != KnightBusTrust::ProtocolVersion) {
            setStreamError(tr("USB forwarding unavailable: this host does not support it."));
            return;
        }
        const auto devices = QJsonArray::fromVariantList(loadDevices());
        if (devices.isEmpty()) {
            return;
        }

        setBusy(true);
        try {
            const auto cancelled = [&] { return m_generation.load() != revision; };
            m_session.begin(
                options, devices,
                [&](const QJsonObject& identity) {
                    return KnightBusTrust::exchange(host, identity, cancelled,
                        [&](const QJsonObject& value) { return m_client.validIdentity(value); });
                },
                cancelled);
            m_activeGeneration = revision;
        } catch (const KnightBusError& error) {
            setStreamError(error.message);
            fail(error);
        }
        setBusy(false);
    }

    void refresh()
    {
        if (m_session.active()) {
            setBusy(false);
            return;
        }
        setBusy(true);
        try {
            openLocalService();
            const auto status
                = m_client.call(kbControl({ "host-status" }))["host"].toObject()["value"].toObject();
            require(status["exporter"].toBool(), SdkUnsupported,
                tr("The local USB service cannot list devices on this platform."));
            const auto physical
                = m_client.call(kbControl({ "physical" }))["host"].toObject()["value"].toArray();
            const auto devices = m_inventory.inspect(m_client, physical);
            m_client.close();
            setError({});
            setSnapshot({ { "physical", devices.toVariantList() }, { "inventoryReady", true },
                { "inventoryError", QString() }, { "inventoryErrorCode", 0 } });
        } catch (const KnightBusError& error) {
            m_client.close();
            m_inventory.clear();
            // Clear stale devices and show the read error.
            setSnapshot({ { "physical", QVariantList {} }, { "inventoryReady", false },
                { "inventoryError", error.message }, { "inventoryErrorCode", error.code } });
            fail(error);
        }
        setBusy(false);
    }

    void inspect(const QString& registry)
    {
        bool selectable = false;
        QString error;
        if (m_session.active()) {
            error = tr("Change device selection after the stream ends.");
        } else {
            try {
                openLocalService();
                const auto reply = m_client.call(kbControl({ "physical-inspect", registry }));
                m_client.close();
                selectable = reply["storage"].isBool() && !reply["storage"].toBool();
                if (!selectable) {
                    error = tr("This device cannot be forwarded here.");
                }
            } catch (const KnightBusError& failure) {
                m_client.close();
                error = failure.message;
            }
        }
        if (!selectable) {
            m_inventory.clear();
        }
        post([registry, selectable, error](
                 KnightBusManager& manager) { manager.finishInspection(registry, selectable, error); });
        setBusy(false);
    }

private:
    void openLocalService()
    {
        const auto options = localOptions();
        m_client.open(options["library"].toString(), options["endpoint"].toString());
    }

    void renew()
    {
        if (!m_session.active()) {
            return;
        }
        if (m_generation.load() != m_activeGeneration) {
            stop();
            return;
        }
        try {
            m_session.renew([&] { return m_generation.load() != m_activeGeneration; });
        } catch (const KnightBusError& error) {
            setStreamError(error.message);
            fail(error);
        }
    }

    void fail(const KnightBusError& error)
    {
        stop();
        setError(error.message);
        qWarning().noquote() << "KnightBus:" << error.message;
    }

    void post(const std::function<void(KnightBusManager&)>& update)
    {
        QMetaObject::invokeMethod(
            m_manager, [manager = m_manager, update] { update(*manager); }, Qt::QueuedConnection);
    }

    void setSnapshot(const QVariantMap& value)
    {
        post([value](KnightBusManager& manager) {
            manager.m_snapshot = value;
            emit manager.snapshotChanged();
        });
    }

    void setError(const QString& message)
    {
        post([message](KnightBusManager& manager) {
            manager.m_errorMessage = message;
            emit manager.errorMessageChanged();
        });
    }

    void setStreamError(const QString& message)
    {
        post([message](KnightBusManager& manager) {
            manager.m_lastStreamError = message;
            emit manager.lastStreamErrorChanged();
        });
    }

    void setBusy(bool busy)
    {
        post([busy](KnightBusManager& manager) {
            manager.m_busy = busy;
            emit manager.busyChanged();
        });
    }

    KnightBusManager* m_manager;
    std::atomic<quint64>& m_generation;
    quint64 m_activeGeneration = 0;
    KnightBusInventory m_inventory;
    KnightBusClient m_client;
    KnightBusSession m_session;
};

KnightBusManager::KnightBusManager(QObject* parent)
    : QObject(parent)
{
    Q_ASSERT(!managerInstance);
    managerInstance = this;
    m_worker = new KnightBusWorker(this);
    m_worker->moveToThread(&m_thread);
    connect(&m_thread, &QThread::started, m_worker, &KnightBusWorker::initialize);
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
        if (devices.size() < KnightBusSession::MaxDevices && !devices.contains(m_pendingDevice)) {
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
    if (!allowed || m_busy || devices.size() >= KnightBusSession::MaxDevices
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
