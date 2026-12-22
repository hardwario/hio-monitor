#include "hwio/hw/sim/sim_address.h"

#include "hwio/core/error.h"
#include "hwio/core/result.h"

#include <QCoreApplication>
#include <QString>
#include <QtTypes>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <format>
#include <string>
#include <string_view>

namespace hwio::sim {

namespace {

Error invalidAddress(std::string_view text) {
    Error error = makeError(ErrorCode::UsageInvalidArgument, std::string(text));
    error.message = QCoreApplication::translate(
                        "hwio::sim", "The simulator address must be HOST:PORT or PORT, not \"%1\".")
                        .arg(QString::fromUtf8(text.data(), static_cast<qsizetype>(text.size())))
                        .toStdString();
    return error;
}

} // namespace

std::string SimAddress::text() const { return std::format("{}:{}", host, port); }

Result<SimAddress> parseSimAddress(std::string_view text) {
    constexpr std::size_t maxText = 255;
    if (text.empty() || text.size() > maxText ||
        std::ranges::any_of(text, [](char c) { return c == ' ' || c == '\t'; })) {
        return std::unexpected(invalidAddress(text));
    }
    std::string_view host = defaultHost;
    std::string_view port = text;
    if (const std::size_t colon = text.rfind(':'); colon != std::string_view::npos) {
        host = text.substr(0, colon);
        port = text.substr(colon + 1);
    }
    constexpr std::size_t maxDigits = 5;
    if (host.empty() || port.empty() || port.size() > maxDigits ||
        !std::ranges::all_of(port, [](char c) { return c >= '0' && c <= '9'; })) {
        return std::unexpected(invalidAddress(text));
    }
    unsigned value = 0;
    for (const char c : port) {
        value = (value * 10U) + static_cast<unsigned>(c - '0');
    }
    constexpr unsigned maxPort = 65535;
    if (value == 0 || value > maxPort) {
        return std::unexpected(invalidAddress(text));
    }
    return SimAddress{.host = std::string(host), .port = static_cast<std::uint16_t>(value)};
}

} // namespace hwio::sim
