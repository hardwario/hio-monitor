#pragma once

// The frame codec of the simulator's console socket (ADR-0208, plan/features/0029; CHESTER FDK
// subsys/fdk/sim/fdk_sim_console.c, docs/simulator.md "The console socket"):
//   kind (1 byte) | length (2 bytes, little-endian) | data (length bytes, at most maxFrameData)
// Kinds: 'H' hello "<protocol> <banner>" (first, to the client), 'T' terminal (both ways), 'L' log
// (to the client), 'R' reset request (to the simulator, no data).
//
// Not thread-safe; owned by the SimLink of one session.

#include "hwio/core/result.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace hwio::sim {

// The FDK's FRAME_MAX: neither side sends more data in one frame.
inline constexpr std::size_t maxFrameData = 1024;
inline constexpr std::size_t frameHeaderSize = 3;
// The protocol version this codec speaks (the first word of the hello).
inline constexpr std::string_view protocolVersion = "1";

enum class FrameKind : std::uint8_t {
    Hello = 'H',
    Terminal = 'T',
    Log = 'L',
    Reset = 'R',
};

struct Frame {
    std::uint8_t kind = 0; // a FrameKind value, or an unknown kind (ignored by the link)
    std::string data;      // raw bytes, <= maxFrameData
};

// One frame. Errors: usage.invalid_argument when `data` is longer than maxFrameData.
[[nodiscard]] Result<std::string> encodeFrame(FrameKind kind, std::string_view data);

// Terminal frames for `data` of any length, cut into pieces of at most maxFrameData.
[[nodiscard]] std::string encodeTerminal(std::string_view data);

class FrameDecoder {
public:
    // Bound: an incomplete frame is at most this long.
    static constexpr std::size_t maxBuffered = frameHeaderSize + maxFrameData;

    // The frames completed by `bytes`, in order. Errors: sim.protocol_mismatch when a header
    // announces more than maxFrameData bytes (the stream cannot be resynchronised: the caller
    // ends the connection). After an error the decoder stays failed until reset().
    [[nodiscard]] Result<std::vector<Frame>> feed(std::span<const std::byte> bytes);
    void reset() noexcept;
    [[nodiscard]] std::size_t pendingBytes() const noexcept { return m_size; }

private:
    [[nodiscard]] std::size_t announcedLength() const noexcept;
    void fill(std::span<const std::byte>& bytes, std::size_t wanted);

    std::array<char, maxBuffered> m_buffer{};
    std::size_t m_size = 0;
    bool m_failed = false;
};

struct Hello {
    std::string protocol; // "1"
    std::string banner;   // "CHESTER FDK (simulator)"
};

// "<protocol> <banner>" (the banner may be empty).
[[nodiscard]] Hello parseHello(std::string_view data);

} // namespace hwio::sim
