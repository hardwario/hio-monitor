#include "hwio/hw/sim/frame_codec.h"

#include "hwio/core/error.h"
#include "hwio/core/result.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <format>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace hwio::sim {

namespace {

void appendHeader(std::string& out, std::uint8_t kind, std::size_t length) {
    out.push_back(static_cast<char>(kind));
    out.push_back(static_cast<char>(length & 0xFFU));
    out.push_back(static_cast<char>((length >> 8U) & 0xFFU));
}

} // namespace

Result<std::string> encodeFrame(FrameKind kind, std::string_view data) {
    if (data.size() > maxFrameData) {
        return std::unexpected(
            makeError(ErrorCode::UsageInvalidArgument,
                      std::format("frame data of {} bytes (at most {})", data.size(), maxFrameData)));
    }
    std::string out;
    out.reserve(frameHeaderSize + data.size());
    appendHeader(out, static_cast<std::uint8_t>(kind), data.size());
    out.append(data);
    return out;
}

std::string encodeTerminal(std::string_view data) {
    std::string out;
    out.reserve(data.size() + (frameHeaderSize * ((data.size() / maxFrameData) + 1)));
    while (!data.empty()) {
        const std::size_t length = std::min(data.size(), maxFrameData);
        appendHeader(out, static_cast<std::uint8_t>(FrameKind::Terminal), length);
        out.append(data.substr(0, length));
        data.remove_prefix(length);
    }
    return out;
}

std::size_t FrameDecoder::announcedLength() const noexcept {
    const auto low = static_cast<std::uint8_t>(m_buffer[1]);
    const auto high = static_cast<std::uint8_t>(m_buffer[2]);
    return low | (static_cast<std::size_t>(high) << 8U);
}

void FrameDecoder::fill(std::span<const std::byte>& bytes, std::size_t wanted) {
    const std::size_t take = std::min(wanted - m_size, bytes.size());
    for (std::size_t i = 0; i < take; ++i) {
        m_buffer.at(m_size + i) = static_cast<char>(bytes[i]);
    }
    m_size += take;
    bytes = bytes.subspan(take);
}

Result<std::vector<Frame>> FrameDecoder::feed(std::span<const std::byte> bytes) {
    if (m_failed) {
        return std::unexpected(makeError(ErrorCode::SimProtocolMismatch, "decoder failed earlier"));
    }
    std::vector<Frame> frames;
    // Each pass either completes a frame or uses up `bytes`; never more than maxBuffered is kept.
    while (true) {
        if (m_size < frameHeaderSize) {
            fill(bytes, frameHeaderSize);
            if (m_size < frameHeaderSize) {
                break;
            }
        }
        const std::size_t length = announcedLength();
        if (length > maxFrameData) {
            m_failed = true;
            return std::unexpected(
                makeError(ErrorCode::SimProtocolMismatch,
                          std::format("a frame of {} bytes (at most {})", length, maxFrameData)));
        }
        const std::size_t wanted = frameHeaderSize + length;
        fill(bytes, wanted);
        if (m_size < wanted) {
            break;
        }
        frames.push_back(Frame{.kind = static_cast<std::uint8_t>(m_buffer[0]),
                               .data = std::string(std::string_view(m_buffer.data(), wanted)
                                                       .substr(frameHeaderSize))});
        m_size = 0;
    }
    return frames;
}

void FrameDecoder::reset() noexcept {
    m_size = 0;
    m_failed = false;
}

Hello parseHello(std::string_view data) {
    const std::size_t space = data.find(' ');
    if (space == std::string_view::npos) {
        return Hello{.protocol = std::string(data), .banner = {}};
    }
    return Hello{.protocol = std::string(data.substr(0, space)),
                 .banner = std::string(data.substr(space + 1))};
}

} // namespace hwio::sim
