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
constexpr int ExchangeTimeoutMs = 3000;
constexpr int MaxResponseBytes = 64 * 1024;

using Cancelled = std::function<bool()>;
using Exchange = std::function<QJsonObject(const QJsonObject&)>;
using ValidateIdentity = std::function<bool(const QJsonObject&)>;

struct Options
{
    bool enabled;
    QString library;
    QString profile;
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
    virtual void open(const QString& library, const QString& profile, Purpose purpose = Purpose::Inventory);
    virtual void close();
    virtual QJsonObject prepare(const QJsonArray& selected, const Cancelled& cancelled);
    virtual void start(const QJsonObject& importer, const Cancelled& cancelled,
        const knightbus::sdk::session::failure& failed);
    virtual bool canForward(const QString& registry);
    bool validIdentity(const QJsonObject& identity);
    QJsonArray physicalDevices();

private:
    knightbus::sdk::session m_client;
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
        const Cancelled& cancelled, const knightbus::sdk::session::failure& failed = {});
    void stop();
    bool active() const { return m_active; }

private:
    Client& m_client;
    bool m_active = false;
};

} // namespace KnightBus
