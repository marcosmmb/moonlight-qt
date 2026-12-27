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
    void deviceRoundTripPreservesWideIds();
    void malformedSelections_data();
    void malformedSelections();
    void rememberedSelectionMatchesPortAndModel();
    void oldSettingsDoNotGrantConsent();
    void storagePreferenceSurvivesRestart();
    void storageRequiresOneLiveMatch();
    void unsupportedPeerSkipsLocalSetup();

    // Exporter lifecycle
    void inactiveStreamSkipsSetup_data();
    void inactiveStreamSkipsSetup();
    void oversizedSelectionSkipsSetup();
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
    void selectOneLiveDrive();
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

// Device display and stored choices ---------------------------------------

void TestKnightBus::deviceRoundTripPreservesWideIds()
{
    const knightbus::sdk::device device {{9007199254740993ULL, 123, 456}, UINT64_MAX, "Test joystick", true};
    const auto view = QJsonObject::fromVariantMap(displayDevice(device));
    QCOMPARE(view, Joystick);
    const auto saved = selectedModels({view});
    QCOMPARE(saved.size(), size_t(1));
    QCOMPARE(saved.front().id, device.model.id);
    QCOMPARE(saved.front().vendor, device.model.vendor);
    QCOMPARE(saved.front().product, device.model.product);
    auto replacement = device;
    replacement.registry = 1;
    replacement.selectable = false;
    QVERIFY(!displayDevice(replacement)["selectable"].toBool());
    QVERIFY(sameSelectedDevice(view, QJsonObject::fromVariantMap(displayDevice(replacement))));
}

void TestKnightBus::malformedSelections_data()
{
    QTest::addColumn<QString>("field");
    QTest::addColumn<QJsonValue>("value");
    QTest::newRow("numeric ID loses precision") << QString("id") << QJsonValue(123);
    QTest::newRow("ID overflow") << QString("id") << QJsonValue("18446744073709551616");
    QTest::newRow("noncanonical ID") << QString("id") << QJsonValue("01");
    QTest::newRow("negative vendor") << QString("vendor") << QJsonValue(-1);
    QTest::newRow("missing vendor") << QString("vendor") << QJsonValue();
    QTest::newRow("oversized product") << QString("product") << QJsonValue(65536);
    QTest::newRow("fractional product") << QString("product") << QJsonValue(1.5);
}

void TestKnightBus::malformedSelections()
{
    QFETCH(QString, field);
    QFETCH(QJsonValue, value);
    auto device = Joystick;
    device[field] = value;
    QVERIFY_THROWS_EXCEPTION(Error, selectedModels({Joystick, device}));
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
    auto drive = Joystick;
    drive["storage"] = true;
    QSettings().setValue("usb/devices", QJsonDocument(QJsonArray{drive}).toJson());
    KnightBusManager manager;
    QVERIFY(manager.storageForPrompt().isEmpty());
    QVERIFY(!manager.enabled());
    QVERIFY(manager.selectedDevices().isEmpty());
}

void TestKnightBus::storagePreferenceSurvivesRestart()
{
    QSettings().remove("usb/devices");
    auto drive = Joystick.toVariantMap();
    drive["storage"] = true;
    {
        KnightBusManager manager;
        rememberStorage(drive);
        QVERIFY(!QSettings().contains("usb/devices"));
        const auto stored = QJsonDocument::fromJson(QSettings().value("usb/storage").toByteArray()).object();
        QVERIFY(!stored.contains("registry"));
        QVERIFY(!stored.contains("selectable"));
        manager.setEnabled(false);
        QVERIFY(manager.storageForPrompt().isEmpty());
    }

    KnightBusManager manager;
    manager.setEnabled(true);
    QCOMPARE(manager.selectedDevices().size(), 1);
    const auto preference = manager.selectedDevices().first().toMap();
    QVERIFY(preference["storage"].toBool());
    QVERIFY(!preference.contains("registry"));

    // Keeping the drive local must leave no automatic exports, even on the next stream.
    KnightBusHost host;
    host.protocolVersion = KnightBusCapability::ProtocolVersion;
    QSignalSpy busy(&manager, &KnightBusManager::busyChanged);
    QSignalSpy completed(&manager, &KnightBusManager::lastStreamErrorChanged);
    for (int stream = 0; stream < 2; ++stream) {
        manager.streamStarted(host);
        QTRY_COMPARE(completed.size(), stream + 1);
        manager.streamStopped();
        QVERIFY(busy.isEmpty());
        QCOMPARE(manager.selectedDevices().first().toMap(), preference);
    }
    drive["registry"] = "777";
    manager.setDeviceAllowed(drive, false);
    QVERIFY(manager.selectedDevices().isEmpty());
    QVERIFY(!QSettings().contains("usb/storage"));
    manager.setEnabled(false);
}

void TestKnightBus::storageRequiresOneLiveMatch()
{
    auto saved = Joystick.toVariantMap();
    saved["storage"] = true;
    auto live = saved;
    live["registry"] = "777";
    live["name"] = "Current enclosure";
    QCOMPARE(matchingStorage(saved, {live}), live);
    QVERIFY(matchingStorage(saved, {}).isEmpty());
    QVERIFY(matchingStorage(saved, {saved, live}).isEmpty());
    for (const auto key : {"id", "vendor", "product", "registry", "storage", "selectable"}) {
        auto invalid = live;
        invalid.remove(key);
        QVERIFY2(matchingStorage(saved, {invalid}).isEmpty(), key);
    }
    auto other = live;
    other["id"] = "12345";
    QVERIFY(matchingStorage(saved, {other}).isEmpty());
    QCOMPARE(matchingStorage(saved, {other, live}), live);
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

void TestKnightBus::inactiveStreamSkipsSetup_data()
{
    QTest::addColumn<bool>("enabled");
    QTest::newRow("forwarding disabled") << false;
    QTest::newRow("no devices") << true;
}

void TestKnightBus::inactiveStreamSkipsSetup()
{
    QFETCH(bool, enabled);
    QSettings().remove("usb/devices");
    KnightBusManager manager;
    manager.setEnabled(enabled);
    QSignalSpy busy(&manager, &KnightBusManager::busyChanged);
    KnightBusHost host;
    host.protocolVersion = KnightBusCapability::ProtocolVersion;
    QSignalSpy completed(&manager, &KnightBusManager::lastStreamErrorChanged);
    manager.streamStarted(host);
    QTRY_VERIFY(!completed.isEmpty());
    manager.streamStopped();
    QVERIFY(manager.lastStreamError().isEmpty());
    QVERIFY(busy.isEmpty());
    manager.setEnabled(false);
}

void TestKnightBus::oversizedSelectionSkipsSetup()
{
    QJsonArray devices;
    while (devices.size() <= MaxDevices) {
        devices.append(Joystick);
    }
    QVERIFY_THROWS_EXCEPTION(Error, selectedModels(devices));
}

// SDK loading and embedded host --------------------------------------------

void TestKnightBus::locatesRuntimeAndPrivateState()
{
    const auto settings = localOptions();
    QVERIFY(QDir::isAbsolutePath(settings.profile));
    QCOMPARE(settings.profile, QFileInfo(QSettings().fileName()).absolutePath());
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
    knightbus::sdk::session session;
    const Options missing {true, "/missing/libknightbus.dylib", QDir::tempPath()};
    QVERIFY_THROWS_EXCEPTION(Error, openSession(session, missing, KB_INVENTORY));
    QVERIFY(!session.discovering());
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
    knightbus::sdk::session session;
    const Options options {true, library, state};
    openSession(session, options, KB_INVENTORY);
    QVERIFY(QDir(state).exists("KnightBus"));
    QVERIFY(session.discovering());
    QVERIFY(session.valid_identity(QJsonDocument(identity()).toJson(QJsonDocument::Compact).toStdString()));
    QVERIFY(!session.valid_identity({}));
    for (const auto& item : session.inventory()) {
        const auto row = QJsonObject::fromVariantMap(displayDevice(item));
        QCOMPARE(selectedModels({row}).front().id, item.model.id);
    }
    session.inventory();
    QCOMPARE(session.close(), quint16(KB_OK));
    QVERIFY(!session.discovering());
    openSession(session, options, KB_INVENTORY);
    QCOMPARE(session.close(), quint16(KB_OK));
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
        if (scenario == "storage") {
            reply["storage"] = true;
        }
        else if (scenario == "invalid-storage") {
            reply["storage"] = "true";
        }
        else if (scenario == "nonce") {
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
        if (scenario.contains("storage")) {
            QCOMPARE(request["storage"].toBool(), true);
        }
        else {
            QVERIFY(!request.contains("storage"));
        }
        if (scenario == "timeout" || scenario == "cancel") {
            return;
        }

        QByteArray status = "200 OK";
        if (scenario == "denied-storage") {
            status = "403 Forbidden";
        }
        else if (scenario == "unsupported") {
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
    QTest::newRow("storage") << QString();
    QTest::newRow("no-storage-ack") << QString("did not accept");
    QTest::newRow("invalid-storage") << QString("did not accept");
    QTest::newRow("denied-storage") << QString("storage setting");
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
    auto host = server.pairedHost();
    if (server.scenario.contains("storage")) {
        host.storage = {{"registry", "12345"}};
    }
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
    if (expectedError.isEmpty()) {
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

void TestKnightBus::selectOneLiveDrive()
{
    SettingsPage ui;
    ui.load();
    auto drive = Joystick.toVariantMap();
    drive["storage"] = true;
    auto second = drive;
    second["registry"] = "222";
    second["id"] = "333";
    ui.showDevices({drive, second});
    ui.openPicker();
    auto notice = ui.page->findChild<QQuickItem*>("usbStorageNotice");
    QVERIFY(notice);
    QVERIFY(!notice->isVisible());
    const auto name = "usbDevice-" + drive["registry"].toString();
    QTRY_VERIFY(findItem(ui.choices, name));
    auto first = findItem(ui.choices, name);
    QTest::mouseClick(&ui.window, Qt::LeftButton, Qt::NoModifier,
        first->mapToScene(first->boundingRect().center()).toPoint());
    QTRY_COMPARE(ui.selectedCount(), 1);
    QTRY_VERIFY(notice->isVisible());
    QTRY_VERIFY(findItem(ui.choices, "usbDevice-222"));
    QVERIFY(!findItem(ui.choices, "usbDevice-222")->isEnabled());

    // The checkmark follows the model and port across a new registry ID.
    drive["registry"] = "444";
    ui.showDevices({drive});
    QTRY_COMPARE(ui.deviceCount(), 1);
    QTRY_VERIFY(findItem(ui.choices, "usbDevice-444"));
    QVERIFY(findItem(ui.choices, "usbDevice-444")->property("checked").toBool());
    QCOMPARE(findItem(ui.choices, "usbDevice-444")->property("text").toString(),
        drive["name"].toString() + " (storage)");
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
