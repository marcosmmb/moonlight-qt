#pragma once

#include "knightbus.h"

#include <QElapsedTimer>
#include <QJsonArray>
#include <QJsonObject>
#include <QMap>
#include <functional>
#include <knightbus.hpp>

namespace KnightBus {

// Sunshine checks both ports during the v1 exchange. The exporter must listen on
// the same ports it advertises, even when Moonlight uses a custom HTTPS port.
constexpr quint16 UsbPort = 3337;
constexpr quint16 ControlPort = 3338;
constexpr int MaxDevices = KB_MAX_ACTIVITY_DEVICES;
constexpr int RenewIntervalMs = 3000;
constexpr int ExchangeTimeoutMs = 3000;
constexpr int MaxResponseBytes = 64 * 1024;

using Cancelled = std::function<bool()>;
using Exchange = std::function<QJsonObject(const QJsonObject&)>;
using ValidateIdentity = std::function<bool(const QJsonObject&)>;

struct Options
{
    bool enabled;
    QString library;
    QString stateDirectory;
};

struct Error
{
    int code;
    QString message;
};

Options localOptions();
bool sameSelectedDevice(const QJsonObject& selected, const QJsonObject& physical);
QJsonObject exchangeIdentity(const KnightBusHost& host, const QJsonObject& identity,
    const Cancelled& cancelled, const ValidateIdentity& validate);

// Only export needs capture permission. Inventory always runs in-process.
enum class Purpose { Inventory, Export };
class Client
{
public:
    virtual ~Client() = default;
    virtual void open(const QString& library, const QString& stateDirectory, Purpose purpose = Purpose::Inventory);
    virtual void close();
    virtual void authorize(const QJsonArray& selected, const Cancelled& cancelled);
    virtual QJsonObject call(const QStringList& args);
    virtual QJsonObject activity(const QJsonObject& request, const Cancelled& cancelled = {});

    bool validIdentity(const QJsonObject& identity);
    QJsonObject hostStatus();
    QJsonArray physicalDevices();
    bool canForward(const QString& registry);

private:
    knightbus::sdk::client m_client;
#ifdef Q_OS_MACOS
    bool m_serviceCapture = false;
#endif
};

class Inventory
{
public:
    Inventory() { m_clock.start(); }
    QJsonArray inspect(Client& client, const QJsonArray& physical);
    void clear() { m_cache.clear(); }

private:
    struct Entry
    {
        bool selectable;
        qint64 expires;
    };
    using Key = QPair<QString, QString>; // USB port and current OS device instance
    QMap<Key, Entry> m_cache;
    QElapsedTimer m_clock;
};

class Session
{
public:
    explicit Session(Client& client)
        : m_client(client)
    {
    }
    void begin(const Options& options, const QJsonArray& selected, const Exchange& exchange,
        const Cancelled& cancelled);
    void renew(const Cancelled& cancelled = {});
    void stop();
    bool active() const { return m_active; }

private:
    Client& m_client;
    bool m_active = false;
};

} // namespace KnightBus
