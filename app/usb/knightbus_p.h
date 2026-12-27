#pragma once

#include "knightbus.h"

#include <QJsonArray>
#include <QJsonObject>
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
void rememberStorage(const QVariantMap& device);
QVariantMap matchingStorage(const QVariantMap& preference, const QVariantList& devices);
bool sameSelectedDevice(const QJsonObject& selected, const QJsonObject& physical);
QJsonObject exchangeIdentity(const KnightBusHost& host, const QJsonObject& identity,
    const Cancelled& cancelled, const ValidateIdentity& validate);

void openSession(knightbus::sdk::session& session, const Options& options, KbRole role);
std::vector<knightbus::sdk::selection> selectedModels(const QJsonArray& selected);
QVariantMap displayDevice(const knightbus::sdk::device& device);

} // namespace KnightBus
