#pragma once

// SessionKey - what a session of this process is bound to (ADR-0083, plan 0011 B2): a J-Link
// probe by serial number, a Bluetooth device by its id or a simulator by its address (plan 0029).
// One session per key; J-Link and BLE sessions share SessionRegistry::maxSessions.

#include "hwio/hw/ble/types.h"

#include <cstdint>
#include <string>
#include <variant>

namespace hwio::device {

struct ProbeKey {
    std::uint32_t sn = 0;
    friend bool operator==(const ProbeKey&, const ProbeKey&) = default;
};

struct BleKey {
    ble::BleDeviceId id;
    friend bool operator==(const BleKey&, const BleKey&) = default;
};

// Plan 0029 (ADR-0208): a simulator's console socket by its canonical address "<host>:<port>".
struct SimKey {
    std::string address;
    friend bool operator==(const SimKey&, const SimKey&) = default;
};

using SessionKey = std::variant<ProbeKey, BleKey, SimKey>;

} // namespace hwio::device
