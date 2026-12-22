// Unit tests of the simulator frame codec and address parser (plan/features/0029, ADR-0208).

#include "hwio/core/error.h"
#include "hwio/hw/sim/frame_codec.h"
#include "hwio/hw/sim/sim_address.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

using hwio::ErrorCode;
using hwio::sim::Frame;
using hwio::sim::FrameDecoder;
using hwio::sim::FrameKind;

std::span<const std::byte> bytesOf(std::string_view text) { return std::as_bytes(std::span(text)); }

std::string frame(char kind, std::string_view data) {
    std::string out;
    out.push_back(kind);
    out.push_back(static_cast<char>(data.size() & 0xFFU));
    out.push_back(static_cast<char>((data.size() >> 8U) & 0xFFU));
    out.append(data);
    return out;
}

TEST(SimFrameCodec, EncodesHeaderLittleEndian) {
    const auto encoded = hwio::sim::encodeFrame(FrameKind::Terminal, std::string(300, 'x'));
    ASSERT_TRUE(encoded);
    ASSERT_EQ(encoded->size(), 303U);
    EXPECT_EQ((*encoded)[0], 'T');
    EXPECT_EQ(static_cast<unsigned char>((*encoded)[1]), 300U & 0xFFU);
    EXPECT_EQ(static_cast<unsigned char>((*encoded)[2]), 1U);
    const auto reset = hwio::sim::encodeFrame(FrameKind::Reset, {});
    ASSERT_TRUE(reset);
    EXPECT_EQ(*reset, std::string("R\0\0", 3));
}

TEST(SimFrameCodec, RejectsOversizeEncode) {
    const auto encoded =
        hwio::sim::encodeFrame(FrameKind::Terminal, std::string(hwio::sim::maxFrameData + 1, 'x'));
    ASSERT_FALSE(encoded);
    EXPECT_EQ(encoded.error().code, ErrorCode::UsageInvalidArgument);
}

TEST(SimFrameCodec, TerminalIsCutIntoFrames) {
    const std::string data((hwio::sim::maxFrameData * 2) + 5, 'a');
    FrameDecoder decoder;
    const auto frames = decoder.feed(bytesOf(hwio::sim::encodeTerminal(data)));
    ASSERT_TRUE(frames);
    ASSERT_EQ(frames->size(), 3U);
    std::string joined;
    for (const Frame& item : *frames) {
        EXPECT_EQ(item.kind, static_cast<std::uint8_t>(FrameKind::Terminal));
        EXPECT_LE(item.data.size(), hwio::sim::maxFrameData);
        joined += item.data;
    }
    EXPECT_EQ(joined, data);
    EXPECT_TRUE(hwio::sim::encodeTerminal({}).empty());
}

TEST(SimFrameCodec, DecodesMergedFrames) {
    FrameDecoder decoder;
    const std::string stream = frame('H', "1 CHESTER FDK (simulator)") + frame('L', "log\r\n") +
                               frame('R', {}) + frame('T', "uptime");
    const auto frames = decoder.feed(bytesOf(stream));
    ASSERT_TRUE(frames);
    ASSERT_EQ(frames->size(), 4U);
    EXPECT_EQ((*frames)[0].kind, 'H');
    EXPECT_EQ((*frames)[1].data, "log\r\n");
    EXPECT_EQ((*frames)[2].kind, 'R');
    EXPECT_TRUE((*frames)[2].data.empty());
    EXPECT_EQ((*frames)[3].data, "uptime");
    EXPECT_EQ(decoder.pendingBytes(), 0U);
}

TEST(SimFrameCodec, DecodesByteByByte) {
    FrameDecoder decoder;
    const std::string stream = frame('T', "kernel uptime\r\n") + frame('X', "?");
    std::vector<Frame> all;
    for (const char c : stream) {
        auto frames = decoder.feed(bytesOf(std::string_view(&c, 1)));
        ASSERT_TRUE(frames);
        all.insert(all.end(), frames->begin(), frames->end());
    }
    ASSERT_EQ(all.size(), 2U);
    EXPECT_EQ(all[0].data, "kernel uptime\r\n");
    EXPECT_EQ(all[1].kind, 'X'); // unknown kinds are decoded; the link ignores them
}

TEST(SimFrameCodec, OversizeFrameFailsUntilReset) {
    FrameDecoder decoder;
    const std::string header{'T', '\x01', '\x08'}; // 0x0801 = 2049 bytes
    auto frames = decoder.feed(bytesOf(header));
    ASSERT_FALSE(frames);
    EXPECT_EQ(frames.error().code, ErrorCode::SimProtocolMismatch);
    EXPECT_FALSE(decoder.feed(bytesOf(frame('T', "x"))));
    decoder.reset();
    frames = decoder.feed(bytesOf(frame('T', "x")));
    ASSERT_TRUE(frames);
    EXPECT_EQ(frames->size(), 1U);
}

TEST(SimFrameCodec, MaxFrameIsAccepted) {
    FrameDecoder decoder;
    const auto frames =
        decoder.feed(bytesOf(frame('L', std::string(hwio::sim::maxFrameData, 'l'))));
    ASSERT_TRUE(frames);
    ASSERT_EQ(frames->size(), 1U);
    EXPECT_EQ((*frames)[0].data.size(), hwio::sim::maxFrameData);
}

TEST(SimFrameCodec, ParsesHello) {
    const auto hello = hwio::sim::parseHello("1 CHESTER FDK (simulator)");
    EXPECT_EQ(hello.protocol, "1");
    EXPECT_EQ(hello.banner, "CHESTER FDK (simulator)");
    EXPECT_EQ(hwio::sim::parseHello("2").protocol, "2");
    EXPECT_TRUE(hwio::sim::parseHello("2").banner.empty());
}

TEST(SimAddress, Parses) {
    auto address = hwio::sim::parseSimAddress("127.0.0.1:4242");
    ASSERT_TRUE(address);
    EXPECT_EQ(address->host, "127.0.0.1");
    EXPECT_EQ(address->port, 4242);
    EXPECT_EQ(address->text(), "127.0.0.1:4242");
    address = hwio::sim::parseSimAddress("4243");
    ASSERT_TRUE(address);
    EXPECT_EQ(address->text(), "127.0.0.1:4243");
    address = hwio::sim::parseSimAddress("localhost:1");
    ASSERT_TRUE(address);
    EXPECT_EQ(address->host, "localhost");
}

TEST(SimAddress, RejectsInvalid) {
    for (const std::string_view text :
         {"", ":4242", "host:", "host:0", "host:65536", "host:12a", "host:123456", "a b:1"}) {
        const auto address = hwio::sim::parseSimAddress(text);
        ASSERT_FALSE(address) << text;
        EXPECT_EQ(address.error().code, ErrorCode::UsageInvalidArgument) << text;
        EXPECT_FALSE(address.error().message.empty());
    }
}

} // namespace
