#include "knightbus.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDebug>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonDocument>
#include <QLibrary>
#include <QMap>
#include <QNetworkAccessManager>
#include <QNetworkProxy>
#include <QNetworkReply>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QSettings>
#include <QSslKey>
#include <QTimer>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>

namespace {
/*
C declarations adapted from KnightBus:

MIT License

Copyright (c) 2026 KnightBus contributors

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
*/
enum SdkStatus
{
    SdkInvalid = 1,
    SdkInUse = 2,
    SdkUnsupported = 3,
    SdkUnavailable = 4,
    SdkDenied = 5,
    SdkNotFound = 6,
    SdkVersion = 7,
    SdkDeadline = 8,
    SdkCancelled = 9,
    SdkExhausted = 10,
    SdkInternal = 11,
    SdkCleanup = 12,
};

struct KbHandle;
struct KbBuffer;
constexpr uint32_t KB_ABI_VERSION = 1;
constexpr uint32_t KB_JSON_VERSION = 1;
constexpr size_t KB_MAX_JSON = 256 * 1024;
constexpr quint64 RequestTimeoutMs = 3000;
// Stay below the daemon's 32 requests/sec management limit.
constexpr unsigned long RequestSpacingMs = 40;

// USB data stays in KnightBus.
class KnightBusControl
{
public:
    virtual ~KnightBusControl() = default;
    virtual void open(const QString& library, const QString& endpoint) = 0;
    virtual QJsonObject call(const QJsonObject& request) = 0;
    virtual void close() = 0;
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

private:
    QLibrary m_library;
    KbHandle* m_handle = nullptr;
    uint16_t (*m_open)(uint32_t, const uint8_t*, size_t, KbHandle**) = nullptr;
    uint16_t (*m_call)(KbHandle*, uint32_t, const uint8_t*, size_t, uint64_t, KbBuffer**) = nullptr;
    uint16_t (*m_close)(KbHandle*) = nullptr;
    const uint8_t* (*m_data)(const KbBuffer*) = nullptr;
    size_t (*m_size)(const KbBuffer*) = nullptr;
    void (*m_free)(KbBuffer*) = nullptr;
};

QString tr(const char* text)
{
    return QCoreApplication::translate("KnightBus", text);
}

void require(bool condition, int code, const QString& message = {})
{
    if (!condition) {
        throw KnightBusError { code, message.isEmpty() ? KnightBusClient::errorText(code) : message };
    }
}

void require(bool condition, const QString& message)
{
    require(condition, SdkDenied, message);
}

QJsonObject kbControl(const QStringList& args)
{
    return { { "kind", "control" }, { "value", QJsonArray::fromStringList(args) } };
}

QJsonObject kbHost(const QJsonObject& request)
{
    return { { "kind", "host" }, { "value", request } };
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

KnightBusClient::~KnightBusClient()
{
    close();
}

void KnightBusClient::open(const QString& library, const QString& endpoint)
{
    close();
    if (!QFileInfo(library).isAbsolute() || endpoint.isEmpty()) {
        throw KnightBusError { SdkInvalid, errorText(SdkInvalid) };
    }
    m_library.setFileName(library);
    // Keep the SDK loaded while its thread-local cleanup may still run.
    m_library.setLoadHints(QLibrary::PreventUnloadHint);
    if (!m_library.load()) {
        throw KnightBusError { SdkUnavailable,
            QCoreApplication::translate("KnightBus", "KnightBus SDK could not be loaded from %1: %2")
                .arg(library, m_library.errorString()) };
    }
    auto abi = reinterpret_cast<uint32_t (*)()>(m_library.resolve("kb_abi_version"));
    auto json = reinterpret_cast<uint32_t (*)()>(m_library.resolve("kb_json_version"));
    m_open = reinterpret_cast<decltype(m_open)>(m_library.resolve("kb_service_open"));
    m_call = reinterpret_cast<decltype(m_call)>(m_library.resolve("kb_call_json"));
    m_close = reinterpret_cast<decltype(m_close)>(m_library.resolve("kb_close"));
    m_data = reinterpret_cast<decltype(m_data)>(m_library.resolve("kb_buffer_data"));
    m_size = reinterpret_cast<decltype(m_size)>(m_library.resolve("kb_buffer_len"));
    m_free = reinterpret_cast<decltype(m_free)>(m_library.resolve("kb_buffer_free"));
    if (!abi || !json || !m_open || !m_call || !m_close || !m_data || !m_size || !m_free
        || abi() != KB_ABI_VERSION || json() != KB_JSON_VERSION) {
        throw KnightBusError { SdkVersion, errorText(SdkVersion) };
    }
    const auto bytes = endpoint.toUtf8();
    int error = m_open(
        KB_ABI_VERSION, reinterpret_cast<const uint8_t*>(bytes.constData()), size_t(bytes.size()), &m_handle);
    if (error) {
        throw KnightBusError { error, errorText(error) };
    }
}

QJsonObject KnightBusClient::call(const QJsonObject& request)
{
    if (!m_handle) {
        throw KnightBusError { SdkUnavailable, errorText(SdkUnavailable) };
    }
    QThread::msleep(RequestSpacingMs);
    const auto bytes = QJsonDocument(request).toJson(QJsonDocument::Compact);
    KbBuffer* buffer = nullptr;
    int error = m_call(m_handle, KB_JSON_VERSION, reinterpret_cast<const uint8_t*>(bytes.constData()),
        size_t(bytes.size()), RequestTimeoutMs, &buffer);
    if (error) {
        throw KnightBusError { error, errorText(error) };
    }
    const size_t length = m_size(buffer);
    if (!buffer || length > KB_MAX_JSON || !m_data(buffer)) {
        m_free(buffer);
        throw KnightBusError { SdkInvalid, errorText(SdkInvalid) };
    }
    const QByteArray response(reinterpret_cast<const char*>(m_data(buffer)), int(length));
    m_free(buffer);
    QJsonParseError parse;
    const auto doc = QJsonDocument::fromJson(response, &parse);
    if (parse.error != QJsonParseError::NoError || !doc.isObject()) {
        throw KnightBusError { SdkInvalid, errorText(SdkInvalid) };
    }
    return doc.object();
}

void KnightBusClient::close()
{
    if (m_handle) {
        m_close(m_handle);
        m_handle = nullptr;
    }
    m_library.unload();
}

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
    static constexpr int MaxCertificateBytes = 16 * 1024;
    static constexpr int NonceBytes = 32;

    static QJsonObject exchange(
        const KnightBusHost& host, const QJsonObject& identity, const std::function<bool()>& cancelled);
    static bool validIdentity(const QJsonObject& identity);

private:
    static QJsonObject request(
        const KnightBusHost& host, const QJsonObject& identity, const std::function<bool()>& cancelled);
};

bool KnightBusTrust::validIdentity(const QJsonObject& identity)
{
    const auto hex = identity["certificate"].toString();
    if (hex.isEmpty() || hex.size() > MaxCertificateBytes * 2 || hex.size() % 2
        || !QRegularExpression("^[0-9a-f]+$").match(hex).hasMatch()) {
        return false;
    }
    const auto bytes = QByteArray::fromHex(hex.toLatin1());
    const QSslCertificate cert(bytes, QSsl::Der);
    return !cert.isNull() && cert.toDer() == bytes
        && identity["fingerprint"].toString()
        == QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
}

QJsonObject KnightBusTrust::exchange(
    const KnightBusHost& host, const QJsonObject& identity, const std::function<bool()>& cancelled)
{
    require(host.protocolVersion == ProtocolVersion,
        tr("USB forwarding unavailable: this host does not support it."));
    require(!host.certificate.isNull() && !host.address.isEmpty() && host.httpsPort != 0
            && !host.clientIdentity.localCertificate().isNull() && !host.clientIdentity.privateKey().isNull(),
        tr("USB forwarding unavailable: the streaming host must be paired in Moonlight."));
    require(validIdentity(identity), tr("KnightBus returned an invalid local identity."));
    require(!cancelled(), tr("USB setup cancelled."));

    // Network waits must not run other worker tasks during setup.
    QJsonObject result;
    std::exception_ptr failure;
    std::unique_ptr<QThread> network(QThread::create([&] {
        try {
            result = request(host, identity, cancelled);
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

QJsonObject KnightBusTrust::request(
    const KnightBusHost& host, const QJsonObject& identity, const std::function<bool()>& cancelled)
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
            && validIdentity(object["importer"].toObject()),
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

// Runs on the USB worker thread.
class KnightBusSession
{
public:
    static constexpr int MaxDevices = 8;
    static constexpr int LeaseTtlMs = 15000;
    static constexpr int RenewIntervalMs = 3000;
    explicit KnightBusSession(KnightBusControl& control)
        : m_control(control)
    {
    }

    using IdentityExchange = std::function<QJsonObject(const QJsonObject&)>;
    void begin(const QJsonObject& options, const QJsonArray& selected, const IdentityExchange& exchange,
        const std::function<bool()>& cancelled);
    void renew();
    void stop();
    bool active() const { return !m_grants.isEmpty(); }

private:
    QStringList grantArgs(const QString& operation, const QJsonObject& key) const;
    KnightBusControl& m_control;
    QJsonArray m_grants;
    QString m_peer;
    QString m_token;
    QElapsedTimer m_lastRenewal;
};

QStringList KnightBusSession::grantArgs(const QString& operation, const QJsonObject& key) const
{
    QStringList args { operation, key["id"].toString(), key["generation"].toString(), m_peer, m_token };
    if (operation != "release-grant") {
        args << QString::number(LeaseTtlMs);
    }
    return args;
}

void KnightBusSession::begin(const QJsonObject& options, const QJsonArray& selected,
    const IdentityExchange& exchange, const std::function<bool()>& cancelled)
{
    stop();
    if (!options["enabled"].toBool() || selected.isEmpty()) {
        return;
    }
    auto checkCancelled = [&] { require(!cancelled(), SdkCancelled); };
    checkCancelled();
    require(selected.size() <= MaxDevices, SdkInvalid, tr("Select up to eight USB devices."));
    quint64 token;
    do {
        token = QRandomGenerator::system()->generate64();
    } while (!token);
    m_token = QString::number(token);
    m_control.open(options["library"].toString(), options["endpoint"].toString());
    try {
        const auto status
            = m_control.call(kbControl({ "host-status" }))["host"].toObject()["value"].toObject();
        require(status["grant_leases"].toBool(), SdkVersion);
        require(status["exporter"].toBool(), SdkUnsupported);
        require(status["capture_ready"].toBool(), SdkDenied);
        require(status["role"].toString() != "importer", SdkInUse);
        checkCancelled();
        const auto importer = exchange(status);
        checkCancelled();
        require(KnightBusTrust::validIdentity(importer), SdkDenied,
            tr("The paired host returned an invalid KnightBus identity."));
        m_peer = importer["fingerprint"].toString();
        if (!status["peers"].toArray().contains(m_peer)) {
            m_control.call(kbHost({ { "operation", "pair" }, { "certificate", importer["certificate"] },
                { "fingerprint", m_peer } }));
        }
        checkCancelled();
        const auto physical = m_control.call(kbControl({ "physical" }))["host"].toObject()["value"].toArray();
        for (const auto& choiceValue : selected) {
            checkCancelled();
            auto choice = choiceValue.toObject();
            bool present = false;
            for (const auto& deviceValue : physical) {
                const auto device = deviceValue.toObject();
                if (sameSelectedDevice(choice, device)) {
                    choice = device;
                    present = true;
                    break;
                }
            }
            require(present, SdkNotFound,
                tr("A selected USB device is missing or changed. Check its USB port and selection in "
                   "Settings."));
            const auto inspect
                = m_control.call(kbControl({ "physical-inspect", choice["registry"].toString() }));
            require(!inspect["storage"].toBool(), SdkUnsupported,
                tr("Storage forwarding requires a separate unmount and privacy-consent workflow. Use "
                   "KnightBus directly for storage."));
            const auto existing = m_control.call(kbControl({ "list" }))["devices"].toArray();
            QJsonObject key;
            for (const auto& value : existing) {
                auto device = value.toObject();
                if (device["key"].toObject()["id"] == choice["id"]) {
                    key = device["key"].toObject();
                    require(!device["busy"].toBool() && !device["shared"].toBool(), SdkInUse,
                        tr("A selected device is already shared or imported. Release it in KnightBus before "
                           "using stream-only sharing."));
                }
            }
            checkCancelled();
            if (key.isEmpty()) {
                m_control.call(kbHost({ { "operation", "export" }, { "registry", choice["registry"] },
                    { "usb", options["usb"] }, { "control", options["control"] }, { "capture", true },
                    { "storage_unmounted", false }, { "announce", false } }));
                const auto inventory = m_control.call(kbControl({ "list" }))["devices"].toArray();
                for (const auto& value : inventory) {
                    auto device = value.toObject();
                    if (device["key"].toObject()["id"] == choice["id"]) {
                        key = device["key"].toObject();
                        break;
                    }
                }
            }
            require(!key.isEmpty(), SdkNotFound);
            // Recheck the exact incarnation before granting; never replay a stale lease.
            m_control.call(kbControl({ "physical-inspect", choice["registry"].toString() }));
            checkCancelled();
            // Track the grant before sending, in case its response is lost.
            m_grants.append(key);
            m_control.call(kbControl(grantArgs("lease-grant", key)));
            checkCancelled();
            // Keep earlier grants alive while adding more devices.
            renew();
        }
        checkCancelled();
    } catch (...) {
        stop();
        throw;
    }
}

void KnightBusSession::renew()
{
    // After a long pause, stop instead of reviving expired grants.
    if (m_lastRenewal.isValid()) {
        require(m_lastRenewal.elapsed() < LeaseTtlMs, SdkDeadline);
    }
    for (const auto& key : m_grants) {
        m_control.call(kbControl(grantArgs("renew-grant", key.toObject())));
    }
    m_lastRenewal.restart();
}

void KnightBusSession::stop()
{
    // Release only our grants. If release fails, they expire on their own.
    for (const auto& key : m_grants) {
        try {
            m_control.call(kbControl(grantArgs("release-grant", key.toObject())));
        } catch (const KnightBusError&) {
            break;
        }
    }
    m_grants = {};
    m_lastRenewal.invalidate();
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
    options["endpoint"] = "/run/knightbus/control";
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
                    return KnightBusTrust::exchange(host, identity, cancelled);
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
            m_session.renew();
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
