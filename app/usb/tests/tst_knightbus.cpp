#include "../knightbus_p.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QSettings>
#include <QSslKey>
#include <QSslSocket>
#include <QStandardPaths>
#include <QTcpServer>
#include <QTemporaryDir>
#include <QtTest>
#include <memory>

// Qt 5 and older Qt 6 releases use the reversed argument order.
#ifndef QVERIFY_THROWS_EXCEPTION
#define QVERIFY_THROWS_EXCEPTION(type, expression) QVERIFY_EXCEPTION_THROWN(expression, type)
#endif

using namespace KnightBus;

class TestKnightBus : public QObject
{
    Q_OBJECT

private slots:
    void initTestCase();

    // Discovery and consent
    void inspectionCacheFollowsDeviceLifetime();
    void storageIsNeverSelectable();
    void inspectionRetriesDeviceErrors_data();
    void inspectionRetriesDeviceErrors();
    void inspectionRejectsMalformedReply();
    void inventoryPropagatesSdkFailure();
    void rememberedSelectionMatchesPortAndModel();
    void oldSettingsDoNotGrantConsent();
    void unsupportedPeerSkipsLocalSetup();

    // Exporter lifecycle
    void disabledDoesNotOpenHost();
    void emptySelectionDoesNotOpenHost();
    void tooManyDevicesRejectedBeforeSetup();
    void localPrerequisites_data();
    void localPrerequisites();
    void denialSkipsRemoteSetup();
    void exchangeSendsOnlyPublicIdentity();
    void exportUsesSelectedDevicesAndAuthenticatedPeer();
    void renewAndStopAreIdempotentAfterStop();
    void cancelAfterExchange();
    void cancelDuringExport();
    void failedExportClosesConnection();
    void locatesRuntimeAndPrivateState();
    void missingSdkFailsWithoutAProcessCrash();
    void embeddedHostUsesTheRealSdk();

    // Paired HTTPS exchange
    void capabilityRequiresPairedHttpsAndKnownVersion();
    void pairedHttpsExchange_data();
    void pairedHttpsExchange();

    // Settings UI
    void noSdkHidesSettings();
    void forwardingStartsDisabled();
    void multiSelectWithMouseAndKeyboard();
    void unavailableSelectionCanBeRemoved();
    void inventoryMessages();
};

// Shared fixtures ---------------------------------------------------------

// Treat device IDs as strings, including values larger than a JSON double can represent.
static const QJsonObject Joystick {{"id", "9007199254740993"}, {"registry", "18446744073709551615"},
    {"name", "Test joystick"}, {"vendor", 123}, {"product", 456}, {"selectable", true}};

static QByteArray fixture(const char* name)
{
    QFile file(QFINDTESTDATA(QString("data/") + name));
    if (!file.open(QIODevice::ReadOnly)) {
        qFatal("Missing TLS fixture");
    }
    return file.readAll();
}

static QJsonObject identity()
{
    const QSslCertificate cert(fixture("cert.pem"));
    return {{"certificate", QString::fromLatin1(cert.toDer().toHex())},
        {"fingerprint", QString::fromLatin1(cert.digest(QCryptographicHash::Sha256).toHex())}};
}

class UiBus : public QObject
{
    Q_OBJECT
    Q_PROPERTY(int maxDevices READ maxDevices CONSTANT)
    Q_PROPERTY(bool enabled MEMBER enabled NOTIFY preferencesChanged)
    Q_PROPERTY(QVariantList selectedDevices MEMBER selectedDevices NOTIFY preferencesChanged)
    Q_PROPERTY(QVariantMap snapshot READ snapshot NOTIFY snapshotChanged)
    Q_PROPERTY(QString message READ message CONSTANT)
    Q_PROPERTY(QString errorMessage READ message CONSTANT)
    Q_PROPERTY(QString lastStreamError READ lastStreamError CONSTANT)
    Q_PROPERTY(bool busy READ busy CONSTANT)
    Q_PROPERTY(bool usesMaterial3Theme READ usesMaterial3Theme CONSTANT)
public:
    int maxDevices() const { return MaxDevices; }
    bool enabled = false;
    QVariantList selectedDevices;
    QVariantMap snapshotValue {
        {"physical", QVariantList {Joystick.toVariantMap()}}, {"inventoryReady", true}};
    QVariantMap snapshot() const { return snapshotValue; }
    void setSnapshot(QVariantMap value)
    {
        snapshotValue = value;
        emit snapshotChanged();
    }
    QString message() const { return {}; }
    QString lastStreamError() const { return {}; }
    bool busy() const { return false; }
    bool usesMaterial3Theme() const { return false; }
    Q_INVOKABLE void setUiNavMode(bool) { }
    Q_INVOKABLE QVariantList usbHosts() const
    {
        return {QVariantMap {{"name", "Sunshine"}, {"online", true}, {"usbSupported", false}}};
    }
    Q_INVOKABLE void setDeviceAllowed(const QVariantMap& device, bool allowed)
    {
        if (allowed) {
            selectedDevices.append(device);
        }
        else {
            for (int i = selectedDevices.size() - 1; i >= 0; --i) {
                if (sameSelectedDevice(QJsonObject::fromVariantMap(selectedDevices[i].toMap()),
                        QJsonObject::fromVariantMap(device))) {
                    selectedDevices.removeAt(i);
                }
            }
        }
        emit preferencesChanged();
    }
    Q_INVOKABLE void refresh() { }
signals:
    void snapshotChanged();
    void preferencesChanged();
};

void TestKnightBus::initTestCase()
{
    static QTemporaryDir directory;
    QVERIFY(directory.isValid());
    QCoreApplication::setOrganizationName("MoonlightTests");
    QCoreApplication::setApplicationName("KnightBus");
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, directory.path());
    QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope, directory.path());

    QQuickStyle::setStyle("Basic");
    for (auto name : {"ComputerManager", "SdlGamepadKeyNavigation", "SystemProperties"}) {
        qmlRegisterSingletonType<UiBus>(
            name, 1, 0, name, [](QQmlEngine*, QJSEngine*) -> QObject* { return new UiBus; });
    }
}

// Embedded SDK test doubles ----------------------------------------------

namespace {

class FakeClient : public Client
{
public:
    int opens = 0;
    Purpose purpose = Purpose::Inventory;
    bool opened = false;
    int inspectionError = KB_OK;
    QJsonValue storage = false;
    QStringList calls;
    QJsonObject lastActivity;
    QJsonObject status = identity();
    bool denyAccess = false;
    bool failExport = false;
    std::function<void()> onExport;

    FakeClient()
    {
        status["exporter"] = true;
        status["capture_ready"] = true;
        status["grant_leases"] = true;
        status["role"] = "idle";
    }

    void open(const QString&, const QString&, Purpose use = Purpose::Inventory) override
    {
        purpose = use;
        ++opens;
        opened = true;
    }

    void close() override { opened = false; }

    void authorize(const QJsonArray&, const Cancelled&) override
    {
        if (denyAccess) {
            throw Error {KB_DENIED, "access denied"};
        }
    }

    QJsonObject call(const QStringList& args) override
    {
        Q_ASSERT(opened);
        const auto command = args.first();
        calls << command;
        if (command == "host-status") {
            return {{"host", QJsonObject {{"value", status}}}};
        }
        if (command == "physical-inspect") {
            if (inspectionError != KB_OK) {
                throw Error {inspectionError, "inspection failed"};
            }
            return {{"storage", storage}};
        }
        throw Error {KB_INVALID, "unexpected command"};
    }

    QJsonObject activity(const QJsonObject& request, const Cancelled& cancelled) override
    {
        const auto operation = request["operation"].toString();
        calls << operation;
        lastActivity = request;
        if (operation == "begin_export") {
            if (failExport) {
                throw Error {KB_DENIED, "export failed"};
            }
            if (onExport) {
                onExport();
            }
        }
        if (cancelled && cancelled()) {
            throw Error {KB_CANCELLED, "cancelled"};
        }
        return {{"active", operation != "stop"}};
    }
};

struct Export
{
    FakeClient client;
    Session session {client};
    Options options {true, "/sdk/library", "/state"};
    QJsonArray devices {Joystick};
    bool cancelled = false;
    QJsonObject sentIdentity;
    QJsonObject importer {{"certificate", "peer"}, {"fingerprint", "peer fingerprint"}};
    Exchange exchange = [this](const QJsonObject& value) {
        sentIdentity = value;
        return importer;
    };

    void start()
    {
        session.begin(options, devices, exchange, [this] { return cancelled; });
    }
};

struct Discovery
{
    FakeClient client;
    Inventory inventory;

    Discovery() { client.open({}, {}); }

    bool selectable(const QJsonObject& device = Joystick)
    {
        const auto devices = inventory.inspect(client, {device});
        return devices.first().toObject()["selectable"].toBool();
    }
};

} // namespace

// Device discovery and consent --------------------------------------------

void TestKnightBus::inspectionCacheFollowsDeviceLifetime()
{
    Discovery usb;
    QVERIFY(usb.selectable());
    QVERIFY(usb.selectable());
    QCOMPARE(usb.client.calls, QStringList {"physical-inspect"});

    auto replugged = Joystick;
    replugged["registry"] = "replacement";
    QVERIFY(usb.selectable(replugged));
    QCOMPARE(usb.client.calls.size(), 2);

    usb.inventory.inspect(usb.client, {});
    QVERIFY(usb.selectable(replugged));
    QCOMPARE(usb.client.calls.size(), 3);
}

void TestKnightBus::storageIsNeverSelectable()
{
    Discovery usb;
    usb.client.storage = true;
    QVERIFY(!usb.selectable());
    QCOMPARE(usb.client.calls, QStringList {"physical-inspect"});
}

void TestKnightBus::inspectionRetriesDeviceErrors_data()
{
    QTest::addColumn<int>("code");
    QTest::newRow("denied") << int(KB_DENIED);
    QTest::newRow("busy") << int(KB_STATE);
    QTest::newRow("unsupported") << int(KB_UNSUPPORTED);
    QTest::newRow("disconnected") << int(KB_NOT_FOUND);
}

void TestKnightBus::inspectionRetriesDeviceErrors()
{
    QFETCH(int, code);
    Discovery usb;
    usb.client.inspectionError = code;
    QVERIFY(!usb.selectable());
    usb.client.inspectionError = KB_OK;
    QVERIFY(usb.selectable());
    QCOMPARE(usb.client.calls.count("physical-inspect"), 2);
}

void TestKnightBus::inspectionRejectsMalformedReply()
{
    Discovery usb;
    usb.client.storage = "false";
    QVERIFY_THROWS_EXCEPTION(Error, usb.selectable());
}

void TestKnightBus::inventoryPropagatesSdkFailure()
{
    Discovery usb;
    usb.client.inspectionError = KB_UNAVAILABLE;
    QVERIFY_THROWS_EXCEPTION(Error, usb.selectable());
}

void TestKnightBus::rememberedSelectionMatchesPortAndModel()
{
    QVERIFY(sameSelectedDevice(Joystick, Joystick));
    for (const auto& field : {"id", "vendor", "product"}) {
        auto changed = Joystick;
        changed[field] = field == QString("id") ? QJsonValue("another-port") : QJsonValue(999);
        QVERIFY(!sameSelectedDevice(Joystick, changed));
    }
}

void TestKnightBus::oldSettingsDoNotGrantConsent()
{
    QSettings().setValue("usb/options", "{\"enabled\":true}");
    QSettings().setValue("usb/hosts/old", "{\"enabled\":true}");
    KnightBusManager manager;
    QVERIFY(!manager.enabled());
    QVERIFY(manager.selectedDevices().isEmpty());
}

void TestKnightBus::unsupportedPeerSkipsLocalSetup()
{
    KnightBusManager manager;
    manager.setEnabled(true);
    QVERIFY(manager.enabled());
    manager.streamStarted(KnightBusHost {});
    QTRY_VERIFY(manager.lastStreamError().contains("host"));
    QVERIFY(manager.lastStreamError().contains("unavailable"));
    QVERIFY(!manager.lastStreamError().contains("SDK"));
    manager.setEnabled(false);
}

// Export setup, cancellation and cleanup ----------------------------------

void TestKnightBus::disabledDoesNotOpenHost()
{
    Export usb;
    usb.options.enabled = false;
    usb.start();
    QCOMPARE(usb.client.opens, 0);
    QVERIFY(usb.client.calls.isEmpty());
    QVERIFY(!usb.session.active());
}

void TestKnightBus::emptySelectionDoesNotOpenHost()
{
    Export usb;
    usb.devices = {};
    usb.start();
    QCOMPARE(usb.client.opens, 0);
}

void TestKnightBus::tooManyDevicesRejectedBeforeSetup()
{
    Export usb;
    while (usb.devices.size() <= MaxDevices) {
        usb.devices.append(Joystick);
    }
    QVERIFY_THROWS_EXCEPTION(Error, usb.start());
    QCOMPARE(usb.client.opens, 0);
}

void TestKnightBus::localPrerequisites_data()
{
    QTest::addColumn<QString>("field");
    QTest::addColumn<QJsonValue>("value");
    QTest::newRow("no lease support") << QString("grant_leases") << QJsonValue(false);
    QTest::newRow("capture denied") << QString("capture_ready") << QJsonValue(false);
    QTest::newRow("no exporter") << QString("exporter") << QJsonValue(false);
    QTest::newRow("already importing") << QString("role") << QJsonValue("importer");
}

void TestKnightBus::localPrerequisites()
{
    QFETCH(QString, field);
    QFETCH(QJsonValue, value);
    Export usb;
    usb.client.status[field] = value;
    QVERIFY_THROWS_EXCEPTION(Error, usb.start());
    QVERIFY(usb.sentIdentity.isEmpty());
    QVERIFY(!usb.client.opened);
    QCOMPARE(usb.client.calls, QStringList {"host-status"});
}

void TestKnightBus::denialSkipsRemoteSetup()
{
    Export usb;
    usb.client.denyAccess = true;
    QVERIFY_THROWS_EXCEPTION(Error, usb.start());
    QVERIFY(usb.sentIdentity.isEmpty());
    QVERIFY(!usb.client.opened);
    QVERIFY(!usb.session.active());
}

void TestKnightBus::exchangeSendsOnlyPublicIdentity()
{
    Export usb;
    usb.start();
    QCOMPARE(usb.client.purpose, Purpose::Export);
    QCOMPARE(usb.sentIdentity, identity());
    usb.session.stop();
}

void TestKnightBus::exportUsesSelectedDevicesAndAuthenticatedPeer()
{
    Export usb;
    usb.start();
    QVERIFY(usb.session.active());
    const auto request = usb.client.lastActivity;
    QCOMPARE(request["operation"].toString(), QString("begin_export"));
    QCOMPARE(request["peer"].toObject(), usb.importer);
    const QJsonObject selector {{"id", Joystick["id"]}, {"vendor", 123}, {"product", 456}};
    QCOMPARE(request["devices"].toArray(), QJsonArray {selector});
    QCOMPARE(request["usb"].toString(), QString("0.0.0.0:3337"));
    QCOMPARE(request["control"].toString(), QString("0.0.0.0:3338"));
    usb.session.stop();
}

void TestKnightBus::renewAndStopAreIdempotentAfterStop()
{
    Export usb;
    usb.start();
    usb.session.renew();
    usb.session.stop();
    usb.session.renew();
    usb.session.stop();
    const QStringList expected {"host-status", "begin_export", "poll", "stop"};
    QCOMPARE(usb.client.calls, expected);
    QVERIFY(!usb.session.active());
    QVERIFY(!usb.client.opened);
}

void TestKnightBus::cancelAfterExchange()
{
    Export usb;
    usb.exchange = [&](const QJsonObject&) {
        usb.cancelled = true;
        return usb.importer;
    };
    QVERIFY_THROWS_EXCEPTION(Error, usb.start());
    QVERIFY(!usb.client.calls.contains("begin_export"));
    QVERIFY(!usb.client.opened);
}

void TestKnightBus::cancelDuringExport()
{
    Export usb;
    usb.client.onExport = [&] { usb.cancelled = true; };
    QVERIFY_THROWS_EXCEPTION(Error, usb.start());
    QCOMPARE(usb.client.calls.count("begin_export"), 1);
    QVERIFY(!usb.client.opened);
    QVERIFY(!usb.session.active());
}

void TestKnightBus::failedExportClosesConnection()
{
    Export usb;
    usb.client.failExport = true;
    QVERIFY_THROWS_EXCEPTION(Error, usb.start());
    QVERIFY(!usb.client.opened);
    QVERIFY(!usb.session.active());
    QVERIFY(!usb.client.calls.contains("lease-grant"));
}

// SDK loading and embedded host --------------------------------------------

void TestKnightBus::locatesRuntimeAndPrivateState()
{
    const auto settings = localOptions();
    QVERIFY(QDir::isAbsolutePath(settings.stateDirectory));
    QCOMPARE(QFileInfo(settings.stateDirectory).fileName(), QString("KnightBus"));
#ifdef Q_OS_MACOS
    QCOMPARE(settings.library, QDir::cleanPath(QCoreApplication::applicationDirPath() + "/../Frameworks/libknightbus.dylib"));
#elif defined(Q_OS_WIN)
    QCOMPARE(settings.library, QCoreApplication::applicationDirPath() + "/knightbus.dll");
#else
#ifdef KNIGHTBUS_SYSTEM_LIBRARY
    QCOMPARE(settings.library, QString::fromUtf8(KNIGHTBUS_SYSTEM_LIBRARY));
    QVERIFY(QDir::isAbsolutePath(settings.library));
#else
    QCOMPARE(settings.library, QCoreApplication::applicationDirPath() + "/libknightbus.so");
#endif
#endif
}

void TestKnightBus::missingSdkFailsWithoutAProcessCrash()
{
    Client client;
    QVERIFY_THROWS_EXCEPTION(Error, client.open("/missing/libknightbus.dylib", QDir::tempPath() + "/missing-state"));
    client.close();
}

void TestKnightBus::embeddedHostUsesTheRealSdk()
{
    const auto library = qEnvironmentVariable("KNIGHTBUS_TEST_LIBRARY");
    if (library.isEmpty()) {
        QSKIP("Set KNIGHTBUS_TEST_LIBRARY to exercise the embedded SDK");
    }
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const auto state = directory.filePath("USB state");
    Client client;
    client.open(library, state);
    const auto fingerprint = client.hostStatus()["fingerprint"].toString();
    QVERIFY(!fingerprint.isEmpty());
    client.close();
    client.open(library, state);
    QCOMPARE(client.hostStatus()["fingerprint"].toString(), fingerprint);
    const auto info = client.call({"info"});
    QCOMPARE(info["version"].toInt(), int(KB_CONTROL_VERSION));
    QVERIFY(info["epoch"].isString());
    const auto status = client.hostStatus();
    QVERIFY(status["grant_leases"].toBool());
    const QJsonObject localIdentity {
        {"certificate", status["certificate"]}, {"fingerprint", status["fingerprint"]}};
    QVERIFY(client.validIdentity(localIdentity));
    QVERIFY(!client.validIdentity(status));
    QCOMPARE(status["role"].toString(), QString("idle"));
    // An eight-device request must reach device checks, not fail its lease budget.
    // Use missing devices so this never captures hardware.
    QJsonArray devices;
    QSet<QString> ids;
    if (status["exporter"].toBool()) {
        const auto physical = client.physicalDevices();
        for (const auto& value : physical) {
            ids.insert(value.toObject()["id"].toString());
        }
    }
    for (quint64 id = 1; devices.size() < MaxDevices; ++id) {
        if (!ids.contains(QString::number(id))) {
            devices.append(QJsonObject {{"id", QString::number(id)}, {"vendor", 0}, {"product", 0}});
        }
    }
    try {
        client.activity({{"operation", "begin_export"}, {"peer", identity()}, {"devices", devices},
            {"usb", "127.0.0.1:3337"}, {"control", "127.0.0.1:3338"}});
        QFAIL("Missing devices must not start forwarding");
    }
    catch (const Error& error) {
        QVERIFY2(error.code == KB_NOT_FOUND || error.code == KB_DENIED || error.code == KB_UNSUPPORTED,
            qPrintable(error.message));
    }
    QVERIFY(client.call({"list"})["devices"].toArray().isEmpty());
    QVERIFY(client.call({"sessions"})["sessions"].toArray().isEmpty());
    client.close();
}

// Paired HTTPS exchange ---------------------------------------------------

// The server runs on the test thread while the real client performs the exchange.
class MockKnightBusHost : public QTcpServer
{
public:
    QString scenario;
    int requests = 0;
    bool clientCertificateSeen = false;

    KnightBusHost pairedHost() const
    {
        KnightBusHost host;
        host.address = "127.0.0.1";
        host.httpsPort = serverPort();
        host.protocolVersion = KnightBusCapability::ProtocolVersion;
        host.certificate = QSslCertificate(fixture("cert.pem"));
        host.clientIdentity = QSslConfiguration::defaultConfiguration();
        host.clientIdentity.setLocalCertificate(host.certificate);
        host.clientIdentity.setPrivateKey(QSslKey(fixture("key.pem"), QSsl::Rsa));
        if (scenario == "pin") {
            host.certificate = QSslCertificate(fixture("other-cert.pem"));
        }
        return host;
    }

private:
    void incomingConnection(qintptr descriptor) override
    {
        auto socket = new QSslSocket(this);
        socket->setLocalCertificate(QSslCertificate(fixture("cert.pem")));
        socket->setPrivateKey(QSslKey(fixture("key.pem"), QSsl::Rsa));
        socket->setPeerVerifyMode(QSslSocket::QueryPeer);
        connect(socket, &QSslSocket::disconnected, socket, &QObject::deleteLater);
        QVERIFY(socket->setSocketDescriptor(descriptor));
        connect(socket, &QSslSocket::readyRead, socket, [this, socket] {
            const auto input = socket->peek(socket->bytesAvailable());
            const int split = input.indexOf("\r\n\r\n");
            if (split < 0) {
                return;
            }
            int length = 0;
            for (const auto& line : input.left(split).split('\n')) {
                if (line.toLower().startsWith("content-length:")) {
                    length = line.mid(15).trimmed().toInt();
                }
            }
            if (length > 0 && input.size() >= split + 4 + length) {
                socket->readAll();
                QVERIFY(input.startsWith("POST /knightbus/session HTTP/1.1"));
                respond(socket, QJsonDocument::fromJson(input.mid(split + 4, length)).object());
            }
        });
        socket->startServerEncryption();
    }

    QByteArray responseBody(const QJsonObject& request) const
    {
        if (scenario == "oversize") {
            return QByteArray(MaxResponseBytes + 1, 'x');
        }
        QJsonObject reply {{"version", 1}, {"nonce", request["nonce"]}, {"importer", identity()}};
        if (scenario == "nonce") {
            reply["nonce"] = "wrong";
        }
        else if (scenario == "version") {
            reply["version"] = 2;
        }
        else if (scenario == "identity") {
            auto invalid = identity();
            invalid["certificate"] = "00";
            reply["importer"] = invalid;
        }
        return QJsonDocument(reply).toJson();
    }

    void respond(QSslSocket* socket, const QJsonObject& request)
    {
        ++requests;
        clientCertificateSeen = !socket->peerCertificate().isNull();
        QCOMPARE(request["exporter"].toObject(), identity());
        QCOMPARE(request["version"].toInt(), 1);
        QCOMPARE(request["nonce"].toString().size(), 64);
        QCOMPARE(request["usb_port"].toInt(), 3337);
        QCOMPARE(request["control_port"].toInt(), 3338);
        if (scenario == "timeout" || scenario == "cancel") {
            return;
        }

        QByteArray status = "200 OK";
        if (scenario == "unsupported") {
            status = "404 Not Found";
        }
        else if (scenario == "redirect") {
            status = "302 Found";
        }
        const auto body = responseBody(request);
        socket->write("HTTP/1.1 " + status
            + "\r\nContent-Type: application/json\r\n"
              "Location: https://localhost/elsewhere\r\nConnection: close\r\nContent-Length: "
            + QByteArray::number(body.size()) + "\r\n\r\n" + body);
        socket->disconnectFromHost();
    }
};

void TestKnightBus::capabilityRequiresPairedHttpsAndKnownVersion()
{
    using KnightBusCapability::negotiatedVersion;
    QCOMPARE(negotiatedVersion("1", true, true, true, false), 1);
    for (const auto& advertised : {"", "0", "2", "01", "1junk"}) {
        QCOMPARE(negotiatedVersion(advertised, true, true, true, false), 0);
    }
    QCOMPARE(negotiatedVersion("1", false, true, true, false), 0);
    QCOMPARE(negotiatedVersion("1", true, false, true, false), 0);
    QCOMPARE(negotiatedVersion("1", true, true, false, false), 0);
    QCOMPARE(negotiatedVersion("1", true, true, true, true), 0);
}

void TestKnightBus::pairedHttpsExchange_data()
{
    QTest::addColumn<QString>("expectedError");
    QTest::newRow("success") << QString();
    QTest::newRow("pin") << QString("certificate");
    QTest::newRow("unsupported") << QString("does not support");
    QTest::newRow("redirect") << QString("rejected");
    QTest::newRow("nonce") << QString("invalid USB identity");
    QTest::newRow("version") << QString("invalid USB identity");
    QTest::newRow("identity") << QString("invalid USB identity");
    QTest::newRow("oversize") << QString("oversized");
    QTest::newRow("timeout") << QString("timed out");
    QTest::newRow("cancel") << QString("cancelled");
}

void TestKnightBus::pairedHttpsExchange()
{
    QFETCH(QString, expectedError);
    MockKnightBusHost server;
    server.scenario = QTest::currentDataTag();
    QVERIFY(server.listen(QHostAddress::LocalHost));
    const auto host = server.pairedHost();
    const auto localIdentity = identity();
    QJsonObject result;
    QString failure;
    std::atomic<bool> done {false};
    std::atomic<bool> cancelled {false};
    std::unique_ptr<QThread> worker(QThread::create([&] {
        try {
            result = exchangeIdentity(
                host, localIdentity, [&] { return cancelled.load(); },
                [&](const QJsonObject& value) { return value == localIdentity; });
        }
        catch (const Error& error) {
            failure = error.message;
        }
        done.store(true);
    }));
    worker->start();
    if (server.scenario == "cancel") {
        QTRY_COMPARE(server.requests, 1);
        cancelled.store(true);
    }
    QTRY_VERIFY_WITH_TIMEOUT(done.load(), ExchangeTimeoutMs + 3000);
    worker->wait();
    if (server.scenario == "success") {
        QVERIFY2(failure.isEmpty(), qPrintable(failure));
        QCOMPARE(result, identity());
        QVERIFY(server.clientCertificateSeen);
    }
    else {
        QVERIFY(result.isEmpty());
        QVERIFY2(failure.contains(expectedError), qPrintable(failure));
    }
    if (server.scenario == "pin") {
        QCOMPARE(server.requests, 0);
    }
    else {
        QCOMPARE(server.requests, 1); // Do not follow redirects.
    }
}

// Settings UI -------------------------------------------------------------

static QQuickItem* findItem(QQuickItem* root, const QString& name)
{
    if (root->objectName() == name) {
        return root;
    }
    for (auto item : root->childItems()) {
        if (auto result = findItem(item, name)) {
            return result;
        }
    }
    return nullptr;
}

struct SettingsPage
{
    UiBus bus;
    QQmlEngine engine;
    QSignalSpy warnings {&engine, &QQmlEngine::warnings};
    QQuickWindow window;
    QScopedPointer<QQuickItem> loader;
    QObject* page = nullptr;
    QObject* enabled = nullptr;
    QObject* picker = nullptr;
    QObject* popup = nullptr;
    QQuickItem* choices = nullptr;

    void load(bool available = true)
    {
        engine.rootContext()->setContextProperty("usbSettings", available ? &bus : nullptr);
        QQmlComponent component(&engine, QUrl::fromLocalFile(QFINDTESTDATA("../../gui/UsbSettings.qml")));
        loader.reset(qobject_cast<QQuickItem*>(component.create()));
        QVERIFY2(loader, qPrintable(component.errorString()));
        window.resize(900, 700);
        loader->setParentItem(window.contentItem());
        loader->setWidth(window.width());
        window.show();
        QCoreApplication::processEvents();
        page = loader->property("item").value<QObject*>();
        if (!available) {
            return;
        }
        QVERIFY(page);
        enabled = page->findChild<QObject*>("usbFeatureEnabled");
        picker = page->findChild<QObject*>("usbDevicePicker");
        QVERIFY(enabled);
        QVERIFY(picker);
        popup = picker->property("popup").value<QObject*>();
        QVERIFY(popup);
        choices = popup->property("contentItem").value<QQuickItem*>();
        QVERIFY(choices);
    }

    void showDevices(const QVariantList& devices)
    {
        bus.setSnapshot({{"physical", devices}, {"inventoryReady", true}});
    }

    void openPicker()
    {
        enabled->setProperty("checked", true);
        QVERIFY(QMetaObject::invokeMethod(enabled, "clicked"));
        QVERIFY(picker->property("enabled").toBool());
        QVERIFY(QMetaObject::invokeMethod(popup, "open"));
        QTRY_VERIFY(popup->property("opened").toBool());
    }

    int selectedCount() const { return page->property("selected").toList().size(); }
    int deviceCount() const { return page->property("devices").toList().size(); }
    QString label() const { return picker->property("displayText").toString(); }
};

static QVariantMap blockedDevice()
{
    auto blocked = Joystick.toVariantMap();
    blocked["id"] = "777";
    blocked["registry"] = "888";
    blocked["name"] = "Unavailable dock";
    blocked["selectable"] = false;
    return blocked;
}

void TestKnightBus::noSdkHidesSettings()
{
    SettingsPage ui;
    ui.load(false);
    QVERIFY(ui.loader);
    QVERIFY(!ui.loader->property("active").toBool());
    QVERIFY(!ui.page);
    QVERIFY(ui.warnings.isEmpty());
}

void TestKnightBus::forwardingStartsDisabled()
{
    SettingsPage ui;
    ui.load();
    QVERIFY(ui.choices);
    QCOMPARE(ui.selectedCount(), 0);
    QVERIFY(!ui.enabled->property("checked").toBool());
    QVERIFY(!ui.picker->property("enabled").toBool());
    QCOMPARE(ui.label(), QString("Select USB devices"));
    QVERIFY(ui.warnings.isEmpty());
}

void TestKnightBus::multiSelectWithMouseAndKeyboard()
{
    SettingsPage ui;
    ui.load();
    QVERIFY(ui.choices);
    auto second = Joystick.toVariantMap();
    second["registry"] = "123456";
    second["id"] = "654321";
    second["name"] = "Second joystick";
    ui.showDevices({Joystick.toVariantMap(), second});
    ui.openPicker();
    QVERIFY(ui.popup->property("opened").toBool());

    const auto name = "usbDevice-" + Joystick["registry"].toString();
    QTRY_VERIFY(findItem(ui.choices, name));
    auto device = findItem(ui.choices, name);
    QVERIFY(!device->property("checked").toBool());
    QTest::mouseClick(&ui.window, Qt::LeftButton, Qt::NoModifier,
        device->mapToScene(device->boundingRect().center()).toPoint());
    QTRY_COMPARE(ui.selectedCount(), 1);
    QVERIFY(ui.popup->property("opened").toBool());
    QCOMPARE(ui.label(), Joystick["name"].toString());

    // The OS registry ID changes when the device is released.
    auto refreshed = Joystick.toVariantMap();
    refreshed["registry"] = "after-release";
    ui.showDevices({refreshed, second});
    QTRY_COMPARE(ui.deviceCount(), 2);
    QTRY_VERIFY(findItem(ui.choices, "usbDevice-after-release"));
    QVERIFY(findItem(ui.choices, "usbDevice-after-release")->property("checked").toBool());

    QTest::keyClick(&ui.window, Qt::Key_Down);
    QTest::keyClick(&ui.window, Qt::Key_Space);
    QTRY_COMPARE(ui.selectedCount(), 2);
    QCOMPARE(ui.label(), QString("2 devices selected"));
    QVERIFY(ui.popup->property("opened").toBool());

    QTest::keyClick(&ui.window, Qt::Key_Space);
    QTRY_COMPARE(ui.selectedCount(), 1);
    QTest::keyClick(&ui.window, Qt::Key_Up);
    QTest::keyClick(&ui.window, Qt::Key_Return);
    QTRY_COMPARE(ui.selectedCount(), 0);
    QCOMPARE(ui.label(), QString("Select USB devices"));
    QTest::keyClick(&ui.window, Qt::Key_Escape);
    QTRY_VERIFY(!ui.popup->property("visible").toBool());
    QVERIFY(ui.warnings.isEmpty());
}

void TestKnightBus::unavailableSelectionCanBeRemoved()
{
    SettingsPage ui;
    ui.load();
    QVERIFY(ui.choices);
    const auto blocked = blockedDevice();
    ui.showDevices({Joystick.toVariantMap(), blocked});
    QCOMPARE(ui.deviceCount(), 1);
    ui.bus.setDeviceAllowed(blocked, true);
    QCOMPARE(ui.deviceCount(), 2);
    ui.openPicker();
    QVERIFY(ui.popup->property("opened").toBool());
    QTRY_VERIFY(findItem(ui.choices, "usbDevice-888"));
    auto choice = findItem(ui.choices, "usbDevice-888");
    QVERIFY(choice->property("checked").toBool());
    QVERIFY(choice->property("text").toString().contains("unavailable"));
    QVERIFY(QMetaObject::invokeMethod(choice, "clicked"));
    QTRY_COMPARE(ui.selectedCount(), 0);
    QCOMPARE(ui.deviceCount(), 1);
    QVERIFY(QMetaObject::invokeMethod(ui.popup, "close"));
    QTRY_VERIFY(!ui.popup->property("visible").toBool());
    QVERIFY(ui.warnings.isEmpty());
}

void TestKnightBus::inventoryMessages()
{
    SettingsPage ui;
    ui.load();
    QVERIFY(ui.choices);
    auto status = ui.page->findChild<QObject*>("usbInventoryStatus");
    QVERIFY(status);
    QVERIFY(!status->property("visible").toBool());

    ui.showDevices({blockedDevice()});
    QCOMPARE(status->property("text").toString(), QString("No compatible USB devices."));
    ui.showDevices({});
    QCOMPARE(status->property("text").toString(), QString("No USB devices connected."));

    ui.bus.setSnapshot({{"inventoryReady", false}, {"inventoryError", "Incompatible SDK"},
        {"needsUpdate", true}});
    QVERIFY(status->property("visible").toBool());
    QCOMPARE(status->property("text").toString(), QString("Incompatible USB library."));
    ui.bus.setSnapshot({{"inventoryReady", false}, {"inventoryError", "Library unavailable"},
        {"needsUpdate", false}});
    QCOMPARE(status->property("text").toString(), QString("Couldn't read USB devices."));
    ui.showDevices({Joystick.toVariantMap()});
    QVERIFY(!status->property("visible").toBool());
    QVERIFY(ui.warnings.isEmpty());
}

QTEST_MAIN(TestKnightBus)
#include "tst_knightbus.moc"
