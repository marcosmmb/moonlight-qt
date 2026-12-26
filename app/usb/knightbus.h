#pragma once

#include <QString>

namespace KnightBusCapability {
constexpr int ProtocolVersion = 1;
// Host support does not grant device access.
inline int negotiatedVersion(const QString& advertised, bool https, bool pinned, bool paired, bool nvidia)
{
    return https && pinned && paired && !nvidia && advertised == QString::number(ProtocolVersion)
        ? ProtocolVersion
        : 0;
}
}

#ifdef HAVE_KNIGHTBUS
#include <QMutex>
#include <QObject>
#include <QThread>
#include <QSslCertificate>
#include <QSslConfiguration>
#include <QVariantList>
#include <QVariantMap>
#include <atomic>

// Use the existing host pairing for USB setup.
struct KnightBusHost
{
    QString address;
    quint16 httpsPort = 0;
    QSslCertificate certificate = QSslCertificate();
    QSslConfiguration clientIdentity;
    int protocolVersion = 0;
    QVariantMap storage = {}; // One live drive, approved for this stream only.
};

class KnightBusWorker;

class KnightBusManager : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool enabled READ enabled WRITE setEnabled NOTIFY preferencesChanged)
    Q_PROPERTY(QVariantList selectedDevices READ selectedDevices NOTIFY preferencesChanged)
    Q_PROPERTY(QVariantMap snapshot READ snapshot NOTIFY snapshotChanged)
    Q_PROPERTY(QString errorMessage READ errorMessage NOTIFY errorMessageChanged)
    Q_PROPERTY(QString lastStreamError READ lastStreamError NOTIFY lastStreamErrorChanged)
    Q_PROPERTY(int maxDevices READ maxDevices CONSTANT)
    Q_PROPERTY(bool busy READ busy NOTIFY busyChanged)

public:
    explicit KnightBusManager(QObject* parent = nullptr);
    ~KnightBusManager() override;
    // Created on the main thread before streaming starts.
    static KnightBusManager* instance();
    bool enabled() const;
    QVariantList selectedDevices() const;
    void setEnabled(bool enabled);
    QVariantMap snapshot() const { return m_snapshot; }
    QString errorMessage() const { return m_errorMessage; }
    QString lastStreamError() const;
    int maxDevices() const;
    bool busy() const { return m_busy; }
    Q_INVOKABLE void setDeviceAllowed(const QVariantMap& device, bool allowed);
    Q_INVOKABLE void refresh();
    // Take the pending choice once, on the UI thread, before asking for consent.
    QVariantMap takeStorage();
    // Safe from any thread. Stopping also cancels pending setup.
    void streamStarted(const KnightBusHost& host);
    void streamStopped();

signals:
    void preferencesChanged();
    void snapshotChanged();
    void errorMessageChanged();
    void busyChanged();
    void lastStreamErrorChanged();

private:
    void finishInspection(const QString& registry, bool selectable, const QString& error);
    QThread m_thread;
    KnightBusWorker* m_worker;
    std::atomic<quint64> m_generation { 0 };
    QVariantMap m_snapshot;
    QString m_errorMessage;
    mutable QMutex m_errorLock;
    QString m_lastStreamError;
    bool m_busy = false;
    QVariantMap m_pendingDevice;
    QVariantMap m_storage;
};

#endif
