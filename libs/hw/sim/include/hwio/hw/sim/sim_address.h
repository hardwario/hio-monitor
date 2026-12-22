#pragma once

// The address of a simulator's console socket (ADR-0209): "HOST:PORT", or "PORT" for
// 127.0.0.1:PORT. The canonical text "<host>:<port>" is the session key and the MCP id suffix.

#include "hwio/core/result.h"

#include <cstdint>
#include <string>
#include <string_view>

namespace hwio::sim {

inline constexpr std::string_view defaultHost = "127.0.0.1";

struct SimAddress {
    std::string host; // a host name or an IPv4 address; an IPv6 address in brackets
    std::uint16_t port = 0;

    // "<host>:<port>".
    [[nodiscard]] std::string text() const;
    friend bool operator==(const SimAddress&, const SimAddress&) = default;
};

// Errors: usage.invalid_argument (empty, no port, a port that is not 1..65535, spaces).
[[nodiscard]] Result<SimAddress> parseSimAddress(std::string_view text);

} // namespace hwio::sim
