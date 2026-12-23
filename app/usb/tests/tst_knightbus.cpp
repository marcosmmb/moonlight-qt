// Test private helpers without adding them to the public header.
#include "../knightbus.cpp"
#include <QQmlContext>
#include <QSettings>
#include <QSet>
#include <QFile>
#include <QSslKey>
#include <QSslSocket>
#include <QTcpServer>
#include <QJsonDocument>
#include <QCryptographicHash>
#include <QTemporaryDir>

#include <QtTest>
#include <QQmlEngine>
#include <QQmlComponent>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QQuickItem>

namespace {
QByteArray fixture(const char* name)
{
    QFile file(QFINDTESTDATA(QString("data/") + name));
    if (!file.open(QIODevice::ReadOnly)) {
        qFatal("Missing TLS fixture");
    }
    return file.readAll();
}
QJsonObject identity()
{
    const QSslCertificate cert(fixture("cert.pem"));
    return { { "certificate", QString::fromLatin1(cert.toDer().toHex()) },
        { "fingerprint", QString::fromLatin1(cert.digest(QCryptographicHash::Sha256).toHex()) } };
}
QJsonObject exchange(const QJsonObject&) { return identity(); }
const QJsonObject Physical { { "id", "9007199254740993" }, { "registry", "18446744073709551615" },
    { "name", "Test joystick" }, { "vendor", 123 }, { "product", 456 }, { "selectable", true } };
QJsonObject options(bool enabled = true)
{
    return { { "enabled", enabled }, { "library", "/sdk/library" }, { "endpoint", "/service" },
        { "usb", "0.0.0.0:3337" }, { "control", "0.0.0.0:3338" } };
}
class FakeControl : public KnightBusControl
{
public:
    QStringList calls;
    QStringList inspected;
    int opens = 0;
    bool opened = false;
    bool leases = true;
    bool storage = false;
    bool unavailable = false;
    QString failOperation;
    std::function<void(QString)> after;
    void open(const QString&, const QString&) override
    {
        ++opens;
        if (unavailable) {
            throw KnightBusError { 4, "unavailable" };
        }
        opened = true;
    }
    void close() override { opened = false; }
    bool validIdentity(const QJsonObject& value) override { return value == identity(); }
    QJsonObject lastActivity;
    QJsonObject activity(const QJsonObject& request, const std::function<bool()>& cancelled = {}) override
    {
        const auto op = request["operation"].toString();
        calls << op;
        lastActivity = request;
        if (after) {
            after(op);
        }
        if ((cancelled && cancelled()) || op == failOperation) {
            throw KnightBusError { SdkCancelled, "activity cancelled or failed" };
        }
        return { { "active", op != "stop" } };
    }
    QJsonObject call(const QJsonObject& request) override
    {
        Q_ASSERT(opened);
        auto args = request["value"].toArray();
        QString op = request["kind"] == "host" ? request["value"].toObject()["operation"].toString()
                                               : args[0].toString();
        calls << op;
        if (after) {
            after(op);
        }
        if (op == failOperation) {
            throw KnightBusError { 5, "denied" };
        }
        if (op == "host-status")
            return { { "host",
                QJsonObject { { "value",
                    QJsonObject { { "exporter", true }, { "capture_ready", true }, { "grant_leases", leases },
                        { "role", "idle" }, { "certificate", identity()["certificate"] },
                        { "fingerprint", identity()["fingerprint"] } } } } } };
        if (op == "physical")
            return { { "host", QJsonObject { { "value", QJsonArray { Physical } } } } };
        if (op == "physical-inspect") {
            inspected << args[1].toString();
            return { { "storage", storage } };
        }
        throw KnightBusError { 1, "unexpected command" };
    }
};
}

// Local TLS server. Its key is public test data only.
class TestSunshine : public QTcpServer
{
public:
    QString scenario;
    int requests = 0;
    bool clientCertificateSeen = false;
    void incomingConnection(qintptr descriptor) override
    {
        auto socket = new QSslSocket(this);
        socket->setLocalCertificate(QSslCertificate(fixture("cert.pem")));
        socket->setPrivateKey(QSslKey(fixture("key.pem"), QSsl::Rsa));
        socket->setPeerVerifyMode(QSslSocket::QueryPeer);
        connect(socket, &QSslSocket::disconnected, socket, &QObject::deleteLater);
        QVERIFY(socket->setSocketDescriptor(descriptor));
        auto input = std::make_shared<QByteArray>();
        connect(socket, &QSslSocket::readyRead, socket, [this, socket, input] {
            *input += socket->readAll();
            const auto split = input->indexOf("\r\n\r\n");
            if (split < 0) {
                return;
            }
            int length = 0;
            for (const auto& line : input->left(split).split('\n')) {
                if (line.toLower().startsWith("content-length:"))
                    length = line.mid(15).trimmed().toInt();
            }
            if (input->size() < split + 4 + length || length == 0) {
                return;
            }
            ++requests;
            clientCertificateSeen = !socket->peerCertificate().isNull();
            const auto request = QJsonDocument::fromJson(input->mid(split + 4, length)).object();
            QVERIFY(input->startsWith("POST /knightbus/session HTTP/1.1"));
            QCOMPARE(request["exporter"].toObject(), identity());
            QCOMPARE(request["usb_port"].toInt(), KnightBusTrust::UsbPort);
            QCOMPARE(request["control_port"].toInt(), KnightBusTrust::ControlPort);
            if (scenario == "timeout" || scenario == "cancel") {
                return;
            }
            QJsonObject result { { "version", KnightBusTrust::ProtocolVersion },
                { "nonce", request["nonce"] }, { "importer", identity() } };
            if (scenario == "nonce")
                result["nonce"] = "wrong";
            if (scenario == "version")
                result["version"] = 2;
            if (scenario == "identity")
                result["importer"] = QJsonObject { { "certificate", "00" }, { "fingerprint", identity()["fingerprint"] } };
            QByteArray body = scenario == "oversize" ? QByteArray(KnightBusTrust::MaxResponseBytes + 1, 'x')
                                                     : QJsonDocument(result).toJson();
            const QByteArray status = scenario == "unsupported" ? "404 Not Found"
                : scenario == "redirect"                        ? "302 Found"
                                                                : "200 OK";
            socket->write("HTTP/1.1 " + status
                + "\r\nContent-Type: application/json\r\nLocation: "
                  "https://localhost/elsewhere\r\nConnection: close\r\nContent-Length: "
                + QByteArray::number(body.size()) + "\r\n\r\n" + body);
            socket->disconnectFromHost();
        });
        socket->startServerEncryption();
    }
};

class UiBus : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool enabled MEMBER enabled NOTIFY preferencesChanged)
    Q_PROPERTY(QVariantList selectedDevices MEMBER selectedDevices NOTIFY preferencesChanged)
    Q_PROPERTY(QVariantMap snapshot READ snapshot NOTIFY snapshotChanged)
    Q_PROPERTY(QString message READ message CONSTANT)
    Q_PROPERTY(QString errorMessage READ message CONSTANT)
    Q_PROPERTY(QString lastStreamError READ lastStreamError CONSTANT)
    Q_PROPERTY(bool busy READ busy CONSTANT)
    Q_PROPERTY(bool usesMaterial3Theme READ usesMaterial3Theme CONSTANT)
public:
    bool enabled = false;
    QVariantList selectedDevices;
    QVariantMap snapshotValue { { "physical", QVariantList { Physical.toVariantMap() } },
        { "inventoryReady", true } };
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
        return { QVariantMap { { "name", "Sunshine" }, { "online", true }, { "usbSupported", false } } };
    }
    Q_INVOKABLE void setDeviceAllowed(const QVariantMap& device, bool allowed)
    {
        if (allowed) {
            selectedDevices.append(device);
        } else {
            for (int i = selectedDevices.size() - 1; i >= 0; --i) {
                if (sameSelectedDevice(QJsonObject::fromVariantMap(selectedDevices[i].toMap()),
                        QJsonObject::fromVariantMap(device)))
                    selectedDevices.removeAt(i);
            }
        }
        emit preferencesChanged();
    }
    Q_INVOKABLE void refresh() { }
signals:
    void snapshotChanged();
    void preferencesChanged();
};

static QQuickItem* findItem(QQuickItem* root, const QString& name)
{
    if (root->objectName() == name)
        return root;
    for (auto item : root->childItems()) {
        if (auto result = findItem(item, name))
            return result;
    }
    return nullptr;
}

// Extract the USB section, ignoring braces in strings and comments.
static QByteArray usbSettingsGroup(const QByteArray& source, bool withLoader = false)
{
    const auto id = source.indexOf("id: usbSettingsGroupBox");
    const auto start = source.lastIndexOf(withLoader ? "Loader {" : "GroupBox {", id);
    if (id < 0 || start < 0) {
        return {};
    }
    int depth = 0;
    char quote = 0;
    for (auto i = start; i < source.size(); ++i) {
        const char ch = source[i];
        if (quote) {
            if (ch == '\\') {
                ++i;
            } else if (ch == quote) {
                quote = 0;
            }
        } else if (source.mid(i, 2) == "//") {
            i = source.indexOf('\n', i);
            if (i < 0) {
                return {};
            }
        } else if (source.mid(i, 2) == "/*") {
            i = source.indexOf("*/", i + 2);
            if (i < 0) {
                return {};
            }
            ++i;
        } else if (ch == '"' || ch == '\'') {
            quote = ch;
        } else if (ch == '{') {
            ++depth;
        } else if (ch == '}' && --depth == 0) {
            return source.mid(start, i - start + 1);
        }
    }
    return {};
}

class TestKnightBus : public QObject
{
    Q_OBJECT
private slots:
    void inventoryInspectsWithoutCaptureAndCachesByIncarnation()
    {
        FakeControl control;
        control.open({}, {});
        KnightBusInventory inventory;
        auto result = inventory.inspect(control, QJsonArray { Physical });
        QVERIFY(result[0].toObject()["selectable"].toBool());
        QCOMPARE(control.calls, QStringList { "physical-inspect" });
        inventory.inspect(control, QJsonArray { Physical });
        QCOMPARE(control.calls.count("physical-inspect"), 1);
        auto replugged = Physical;
        replugged["registry"] = "replacement";
        inventory.inspect(control, QJsonArray { replugged });
        QCOMPARE(control.calls.count("physical-inspect"), 2);
        inventory.inspect(control, QJsonArray {});
        inventory.inspect(control, QJsonArray { replugged });
        QCOMPARE(control.calls.count("physical-inspect"), 3);
    }
    void inventoryExcludesStorageAndRetriesAccessFailures()
    {
        FakeControl control;
        control.open({}, {});
        KnightBusInventory inventory;
        control.storage = true;
        QVERIFY(!inventory.inspect(control, QJsonArray { Physical })[0].toObject()["selectable"].toBool());
        inventory.clear();
        control.storage = false;
        control.failOperation = "physical-inspect"; // Permission denied, as on an OS-owned dock.
        QVERIFY(!inventory.inspect(control, QJsonArray { Physical })[0].toObject()["selectable"].toBool());
        control.failOperation.clear();
        QVERIFY(inventory.inspect(control, QJsonArray { Physical })[0].toObject()["selectable"].toBool());
        QVERIFY(!control.calls.contains("export"));
        QVERIFY(!control.calls.contains("lease-grant"));
    }
    void inventoryPropagatesServiceFailure()
    {
        class BrokenControl : public FakeControl
        {
        public:
            void open(const QString&, const QString&) override {}
            void close() override {}
            QJsonObject call(const QJsonObject&) override
            {
                throw KnightBusError { 4, "Service unavailable" };
            }
        } control;
        KnightBusInventory inventory;
        QVERIFY_EXCEPTION_THROWN(inventory.inspect(control, QJsonArray { Physical }), KnightBusError);
    }
    void capabilityRequiresPairedHttpsAndKnownVersion()
    {
        using KnightBusCapability::negotiatedVersion;
        QCOMPARE(negotiatedVersion("1", true, true, true, false), 1);
        for (const auto& advertised : { "", "0", "2", "01", "1junk" }) {
            QCOMPARE(negotiatedVersion(advertised, true, true, true, false), 0);
        }
        QCOMPARE(negotiatedVersion("1", false, true, true, false), 0);
        QCOMPARE(negotiatedVersion("1", true, false, true, false), 0);
        QCOMPARE(negotiatedVersion("1", true, true, false, false), 0);
        QCOMPARE(negotiatedVersion("1", true, true, true, true), 0);
    }
    void pairedHttpsExchange_data()
    {
        QTest::addColumn<QString>("scenario");
        for (auto name : { "success", "pin", "unsupported", "redirect", "nonce", "version", "identity",
                 "oversize", "timeout", "cancel" }) {
            QTest::newRow(name) << QString(name);
        }
    }
    void pairedHttpsExchange()
    {
        QFETCH(QString, scenario);
        TestSunshine server;
        server.scenario = scenario;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        KnightBusHost host;
        host.address = "127.0.0.1";
        host.httpsPort = server.serverPort();
        host.protocolVersion = KnightBusTrust::ProtocolVersion;
        host.certificate = QSslCertificate(fixture("cert.pem"));
        host.clientIdentity = QSslConfiguration::defaultConfiguration();
        host.clientIdentity.setLocalCertificate(host.certificate);
        host.clientIdentity.setPrivateKey(QSslKey(fixture("key.pem"), QSsl::Rsa));
        if (scenario == "pin") {
            host.certificate = QSslCertificate(fixture("other-cert.pem"));
        }
        QJsonObject result;
        QString failure;
        std::atomic<bool> done { false };
        std::atomic<bool> cancelled { false };
        std::unique_ptr<QThread> worker(QThread::create([&] {
            try {
                result = KnightBusTrust::exchange(
                    host, identity(), [&] { return cancelled.load(); },
                    [](const QJsonObject& value) { return value == identity(); });
            } catch (const KnightBusError& error) {
                failure = error.message;
            }
            done.store(true);
        }));
        worker->start();
        if (scenario == "cancel") {
            QTRY_COMPARE(server.requests, 1);
            cancelled.store(true);
        }
        QTRY_VERIFY_WITH_TIMEOUT(done.load(), KnightBusTrust::RequestTimeoutMs + 3000);
        worker->wait();
        if (scenario == "success") {
            QVERIFY2(failure.isEmpty(), qPrintable(failure));
            QCOMPARE(result, identity());
            QVERIFY(server.clientCertificateSeen);
        } else {
            QVERIFY(result.isEmpty());
            QVERIFY2(!failure.isEmpty(), qPrintable(scenario));
        }
        if (scenario == "pin")
            QCOMPARE(server.requests, 0);
        else
            QCOMPARE(server.requests, 1); // Do not follow redirects.
    }
    void settingsDoNotMigrateOldConsentAndUnsupportedHostSkipsService()
    {
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        QCoreApplication::setOrganizationName("MoonlightTests");
        QCoreApplication::setApplicationName("KnightBus");
        QSettings::setDefaultFormat(QSettings::IniFormat);
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, directory.path());
        QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope, directory.path());
        QSettings().setValue("usb/options", "{\"enabled\":true}");
        QSettings().setValue("usb/hosts/old", "{\"enabled\":true}");
        KnightBusManager manager;
        QVERIFY(!manager.enabled());
        QVERIFY(manager.selectedDevices().isEmpty());
        manager.setEnabled(true);
        QVERIFY(manager.enabled());
        manager.streamStarted(KnightBusHost {});
        QTRY_VERIFY(manager.lastStreamError().contains("host"));
        QVERIFY(manager.lastStreamError().contains("unavailable"));
        QVERIFY(!manager.lastStreamError().contains("SDK"));
        manager.setEnabled(false);
        manager.streamStopped();
    }
    void disabledDoesNotContactService()
    {
        FakeControl control;
        KnightBusSession session(control);
        session.begin(options(false), QJsonArray { Physical }, exchange, [] { return false; });
        QCOMPARE(control.opens, 0);
        QVERIFY(control.calls.isEmpty());
        QVERIFY(!session.active());
    }
    void incompatibleLocalServiceDoesNotReserveTheRemoteImporter()
    {
        FakeControl control;
        control.leases = false;
        KnightBusSession session(control);
        bool exchanged = false;
        QVERIFY_EXCEPTION_THROWN(session.begin(
                                     options(), QJsonArray { Physical },
                                     [&](const QJsonObject&) {
                                         exchanged = true;
                                         return identity();
                                     },
                                     [] { return false; }),
            KnightBusError);
        QVERIFY(!exchanged);
        QVERIFY(!control.opened);
        QVERIFY(!control.calls.contains("begin_export"));
    }
    void identityExchangeExcludesLocalHostStatusFields()
    {
        FakeControl control;
        KnightBusSession session(control);
        QJsonObject sentIdentity;
        session.begin(options(), QJsonArray { Physical },
            [&](const QJsonObject& value) {
                sentIdentity = value;
                return identity();
            },
            [] { return false; });
        QCOMPARE(sentIdentity, identity());
        QVERIFY(control.validIdentity(sentIdentity));
        session.stop();
    }
    void selectedDevicesAndAuthenticatedPeerArePassedToActivity()
    {
        FakeControl control;
        KnightBusSession session(control);
        session.begin(options(), QJsonArray { Physical }, exchange, [] { return false; });
        QVERIFY(session.active());
        QCOMPARE(control.lastActivity["operation"].toString(), QString("begin_export"));
        QCOMPARE(control.lastActivity["peer"].toObject(), identity());
        const auto selections = control.lastActivity["devices"].toArray();
        QCOMPARE(selections.size(), 1);
        QCOMPARE(selections[0].toObject(),
            (QJsonObject { { "id", Physical["id"] }, { "vendor", Physical["vendor"] },
                { "product", Physical["product"] } }));
        QCOMPARE(control.lastActivity["usb"], options()["usb"]);
        session.renew();
        QCOMPARE(control.lastActivity["operation"].toString(), QString("poll"));
        session.stop();
        QCOMPARE(control.lastActivity["operation"].toString(), QString("stop"));
        QVERIFY(!session.active());
        QVERIFY(!control.opened);
        session.stop();
        QCOMPARE(control.calls.count("stop"), 1);
    }
    void cancelledSetupClosesSdkWithoutStartingActivity()
    {
        FakeControl control;
        KnightBusSession session(control);
        bool cancelled = false;
        QVERIFY_EXCEPTION_THROWN(session.begin(
                                     options(), QJsonArray { Physical },
                                     [&](const QJsonObject&) {
                                         cancelled = true;
                                         return identity();
                                     },
                                     [&] { return cancelled; }),
            KnightBusError);
        QVERIFY(!control.calls.contains("begin_export"));
        QVERIFY(!control.opened);
    }
    void cancellationDuringSdkSetupIsForwardedAndConnectionIsClosed()
    {
        FakeControl control;
        KnightBusSession session(control);
        bool cancelled = false;
        control.after = [&](const QString& op) {
            if (op == "begin_export")
                cancelled = true;
        };
        QVERIFY_EXCEPTION_THROWN(
            session.begin(options(), QJsonArray { Physical }, exchange, [&] { return cancelled; }),
            KnightBusError);
        QCOMPARE(control.calls.count("begin_export"), 1);
        QVERIFY(!control.opened);
        QVERIFY(!session.active());
    }
    void failedSdkActivityClosesConnectionWithoutRawLeaseCommands()
    {
        FakeControl control;
        control.failOperation = "begin_export";
        KnightBusSession session(control);
        QVERIFY_EXCEPTION_THROWN(
            session.begin(options(), QJsonArray { Physical }, exchange, [] { return false; }),
            KnightBusError);
        QVERIFY(!control.opened);
        QVERIFY(!session.active());
        QVERIFY(!control.calls.contains("lease-grant"));
    }
    void rememberedSelectionMatchesPortAndModel()
    {
        QVERIFY(sameSelectedDevice(Physical, Physical));
        for (const auto& field : { "id", "vendor", "product" }) {
            auto changed = Physical;
            changed[field] = field == QString("id") ? QJsonValue("another-port") : QJsonValue(999);
            QVERIFY(!sameSelectedDevice(Physical, changed));
        }
    }
    void locatesPrivateRuntimeAndSharedService()
    {
        const auto settings = localOptions();
        const auto directory = QCoreApplication::applicationDirPath();
#ifdef Q_OS_MACOS
        QCOMPARE(settings["library"].toString(), QDir::cleanPath(directory + "/../Frameworks/libknightbus.dylib"));
        QCOMPARE(settings["endpoint"].toString(), QString("/var/run/knightbus/control"));
#elif defined(Q_OS_WIN)
        QCOMPARE(settings["library"].toString(), directory + "/knightbus.dll");
        QCOMPARE(settings["endpoint"].toString(), QString(R"(\\.\pipe\knightbus-control)"));
#else
        QCOMPARE(settings["library"].toString(), directory + "/libknightbus.so");
        QCOMPARE(settings["endpoint"].toString(),
            QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation) + "/knightbus/control");
#endif
    }

    void missingSdkFailsWithoutAProcessCrash()
    {
        KnightBusClient client;
        QVERIFY_EXCEPTION_THROWN(
            client.open("/missing/libknightbus.dylib", "/missing/service"), KnightBusError);
        client.close();
    }
    void liveServiceUsesTheRealSdk()
    {
        const auto library = qEnvironmentVariable("KNIGHTBUS_TEST_LIBRARY");
        const auto endpoint = qEnvironmentVariable("KNIGHTBUS_TEST_ENDPOINT");
        if (library.isEmpty() || endpoint.isEmpty())
            QSKIP("Set SDK and isolated daemon paths to run the real service smoke test");
        KnightBusClient client;
        client.open(library, endpoint);
        const auto info = client.call(kbControl({ "info" }));
        QCOMPARE(info["version"].toInt(), int(KB_CONTROL_VERSION));
        QVERIFY(info["epoch"].isString());
        const auto status = client.call(kbControl({ "host-status" }))["host"].toObject()["value"].toObject();
        QVERIFY(status["grant_leases"].toBool());
        const QJsonObject localIdentity {
            { "certificate", status["certificate"] }, { "fingerprint", status["fingerprint"] } };
        QVERIFY(client.validIdentity(localIdentity));
        QVERIFY(!client.validIdentity(status));
        QCOMPARE(status["role"].toString(), QString("idle"));
        // An eight-device request must reach device checks, not fail its lease budget.
        // Use missing devices so this never captures hardware.
        QJsonArray devices;
        QSet<QString> ids;
        if (status["exporter"].toBool()) {
            const auto physical = client.call(kbControl({ "physical" }))["host"].toObject()["value"].toArray();
            for (const auto& value : physical) {
                ids.insert(value.toObject()["id"].toString());
            }
        }
        for (quint64 id = 1; devices.size() < KnightBusSession::MaxDevices; ++id) {
            if (!ids.contains(QString::number(id))) {
                devices.append(QJsonObject { { "id", QString::number(id) }, { "vendor", 0 }, { "product", 0 } });
            }
        }
        try {
            client.activity({ { "operation", "begin_export" }, { "peer", identity() },
                { "devices", devices }, { "usb", "127.0.0.1:3337" }, { "control", "127.0.0.1:3338" } });
            QFAIL("Missing devices must not start forwarding");
        } catch (const KnightBusError& error) {
            QVERIFY2(error.code == SdkNotFound || error.code == SdkDenied || error.code == SdkUnsupported,
                qPrintable(error.message));
        }
        QVERIFY(client.call(kbControl({ "list" }))["devices"].toArray().isEmpty());
        QVERIFY(client.call(kbControl({ "sessions" }))["sessions"].toArray().isEmpty());
        client.close();
    }
    void preferencesLoadWithSharingOffAndNoDeviceSelected()
    {
        QQuickStyle::setStyle("Basic");
        for (auto name :
            { "ComputerManager", "SdlGamepadKeyNavigation", "SystemProperties", "StreamingPreferences" }) {
            qmlRegisterSingletonType<UiBus>(
                name, 1, 0, name, [](QQmlEngine*, QJSEngine*) -> QObject* { return new UiBus; });
        }
        QQmlEngine engine;
        QSignalSpy warnings(&engine, &QQmlEngine::warnings);
        UiBus uiBus;
        engine.rootContext()->setContextProperty("usbSettings", &uiBus);
        const auto settingsPath = QFINDTESTDATA("../../gui/SettingsView.qml");
        QFile settingsFile(settingsPath);
        QVERIFY(settingsFile.open(QIODevice::ReadOnly));
        const auto settingsSource = settingsFile.readAll();
        const auto group = usbSettingsGroup(settingsSource);
        QVERIFY(!group.isEmpty());
        QQmlComponent component(&engine);
        component.setData(settingsSource.left(settingsSource.indexOf("Flickable {")) + group,
            QUrl::fromLocalFile(settingsPath));
        QScopedPointer<QObject> page(component.create());
        QVERIFY2(page, qPrintable(component.errorString()));
        QQuickWindow window;
        window.resize(900, 700);
        auto root = qobject_cast<QQuickItem*>(page.data());
        QVERIFY(root);
        root->setParentItem(window.contentItem());
        root->setWidth(window.width());
        root->setHeight(window.height());
        window.show();
        QCoreApplication::processEvents();
        QCOMPARE(page->property("selected").toList().size(), 0);
        auto enabled = page->findChild<QObject*>("usbFeatureEnabled");
        QVERIFY(enabled);
        QVERIFY(!enabled->property("checked").toBool());
        auto picker = page->findChild<QObject*>("usbDevicePicker");
        QVERIFY(picker);
        QVERIFY(!picker->property("enabled").toBool());
        QCOMPARE(picker->property("displayText").toString(), QString("Select USB devices"));
        auto bus = &uiBus;
        QVERIFY(bus);
        auto second = Physical.toVariantMap();
        second["registry"] = "123456";
        second["id"] = "654321";
        second["name"] = "Second joystick";
        bus->setSnapshot(
            { { "physical", QVariantList { Physical.toVariantMap(), second } }, { "inventoryReady", true } });
        enabled->setProperty("checked", true);
        QVERIFY(QMetaObject::invokeMethod(enabled, "clicked"));
        QVERIFY(picker->property("enabled").toBool());
        auto popup = picker->property("popup").value<QObject*>();
        QVERIFY(popup);
        QVERIFY(QMetaObject::invokeMethod(popup, "open"));
        QTRY_VERIFY(popup->property("opened").toBool());
        auto choices = popup->property("contentItem").value<QQuickItem*>();
        QVERIFY(choices);
        QTRY_VERIFY(findItem(choices, "usbDevice-" + Physical["registry"].toString()));
        auto device = findItem(choices, "usbDevice-" + Physical["registry"].toString());
        QVERIFY(!device->property("checked").toBool());
        // Keep the dropdown open after a click.
        QTest::mouseClick(&window, Qt::LeftButton, Qt::NoModifier,
            device->mapToScene(QPointF(device->width() / 2, device->height() / 2)).toPoint());
        QTRY_COMPARE(page->property("selected").toList().size(), 1);
        QVERIFY(popup->property("opened").toBool());
        QCOMPARE(picker->property("displayText").toString(), Physical["name"].toString());
        auto refreshed = Physical.toVariantMap();
        refreshed["registry"] = "after-release";
        bus->setSnapshot({ { "physical", QVariantList { refreshed, second } }, { "inventoryReady", true } });
        QTRY_COMPARE(page->property("devices").toList().size(), 2);
        QTRY_VERIFY(findItem(choices, "usbDevice-after-release"));
        QVERIFY(findItem(choices, "usbDevice-after-release")->property("checked").toBool());
        // Keep it open for keyboard selection too.
        QTest::keyClick(&window, Qt::Key_Down);
        QTest::keyClick(&window, Qt::Key_Space);
        QTRY_COMPARE(page->property("selected").toList().size(), 2);
        QCOMPARE(picker->property("displayText").toString(), QString("2 devices selected"));
        QVERIFY(popup->property("opened").toBool());
        QTest::keyClick(&window, Qt::Key_Space);
        QTRY_COMPARE(page->property("selected").toList().size(), 1);
        QTest::keyClick(&window, Qt::Key_Up);
        QTest::keyClick(&window, Qt::Key_Return);
        QTRY_COMPARE(page->property("selected").toList().size(), 0);
        QCOMPARE(picker->property("displayText").toString(), QString("Select USB devices"));
        QTest::keyClick(&window, Qt::Key_Escape);
        QTRY_VERIFY(!popup->property("visible").toBool());
        auto blocked = Physical.toVariantMap();
        blocked["id"] = "777";
        blocked["registry"] = "888";
        blocked["name"] = "Unavailable dock";
        blocked["selectable"] = false;
        bus->setSnapshot({ { "physical", QVariantList { Physical.toVariantMap(), blocked } },
            { "inventoryReady", true } });
        QCOMPARE(page->property("devices").toList().size(), 1);
        // Allow removing disconnected devices.
        bus->setDeviceAllowed(blocked, true);
        QCOMPARE(page->property("devices").toList().size(), 2);
        QVERIFY(QMetaObject::invokeMethod(popup, "open"));
        QTRY_VERIFY(popup->property("opened").toBool());
        QTRY_VERIFY(findItem(choices, "usbDevice-888"));
        auto unavailableChoice = findItem(choices, "usbDevice-888");
        QVERIFY(unavailableChoice->property("checked").toBool());
        QVERIFY(unavailableChoice->property("text").toString().contains("unavailable"));
        QVERIFY(QMetaObject::invokeMethod(unavailableChoice, "clicked"));
        QTRY_COMPARE(page->property("selected").toList().size(), 0);
        QCOMPARE(page->property("devices").toList().size(), 1);
        QVERIFY(QMetaObject::invokeMethod(popup, "close"));
        QTRY_VERIFY(!popup->property("visible").toBool());
        auto inventoryStatus = page->findChild<QObject*>("usbInventoryStatus");
        QVERIFY(inventoryStatus);
        QVERIFY(!inventoryStatus->property("visible").toBool());
        bus->setSnapshot({ { "physical", QVariantList { blocked } }, { "inventoryReady", true } });
        QCOMPARE(inventoryStatus->property("text").toString(), QString("No compatible USB devices."));
        bus->setSnapshot({ { "physical", QVariantList {} }, { "inventoryReady", true } });
        QCOMPARE(inventoryStatus->property("text").toString(), QString("No USB devices connected."));
        bus->setSnapshot({ { "physical", QVariantList {} }, { "inventoryReady", false },
            { "inventoryError", "Incompatible local service" }, { "inventoryErrorCode", 7 } });
        QVERIFY(inventoryStatus->property("visible").toBool());
        QCOMPARE(inventoryStatus->property("text").toString(), QString("USB service needs updating."));
        bus->setSnapshot({ { "physical", QVariantList {} }, { "inventoryReady", false },
            { "inventoryError", "Service unavailable" }, { "inventoryErrorCode", 4 } });
        QCOMPARE(inventoryStatus->property("text").toString(), QString("Couldn't read USB devices."));
        bus->setSnapshot(
            { { "physical", QVariantList { Physical.toVariantMap() } }, { "inventoryReady", true } });
        QVERIFY(!inventoryStatus->property("visible").toBool());
        QVERIFY2(warnings.isEmpty(), "The USB section emitted QML warnings");

        QQmlEngine disabledEngine;
        disabledEngine.rootContext()->setContextProperty("usbSettings", static_cast<QObject*>(nullptr));
        QSignalSpy disabledWarnings(&disabledEngine, &QQmlEngine::warnings);
        QQmlComponent disabled(&disabledEngine);
        disabled.setData(settingsSource.left(settingsSource.indexOf("Flickable {"))
                + "Column { width: 900; padding: 10; " + usbSettingsGroup(settingsSource, true) + " }",
            QUrl::fromLocalFile(settingsPath));
        QScopedPointer<QObject> hidden(disabled.create());
        QVERIFY2(hidden, qPrintable(disabled.errorString()));
        const auto loader = qobject_cast<QQuickItem*>(hidden.data())->childItems().first();
        QVERIFY(!loader->property("active").toBool());
        QVERIFY(!loader->property("item").value<QObject*>());
        QVERIFY(disabledWarnings.isEmpty());
    }
};

QTEST_MAIN(TestKnightBus)
#include "tst_knightbus.moc"
