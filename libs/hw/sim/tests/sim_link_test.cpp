// Unit tests of SimLink against a fake simulator socket (plan/features/0029, ADR-0208).

#include "fake_simulator.h"
#include "hwio/core/error.h"
#include "hwio/core/result.h"
#include "hwio/hw/sim/frame_codec.h"
#include "hwio/hw/sim/sim_address.h"
#include "hwio/hw/sim/sim_link.h"

#include <QHostAddress>
#include <QTcpServer>
#include <QtTypes>

#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace {

using hwio::ErrorCode;
using hwio::sim::SimAddress;
using hwio::sim::SimLink;
using hwio::sim::testing::FakeSimulator;
using hwio::sim::testing::rawFrame;
using hwio::sim::testing::waitFor;

struct Recorder final : hwio::sim::ISimLinkHandler {
    std::optional<hwio::sim::Hello> hello;
    std::string terminal;
    std::string log;
    std::vector<hwio::Error> downs;

    void onReady(const hwio::sim::Hello& value) override { hello = value; }
    void onTerminal(std::span<const std::byte> data) override {
        terminal.append(reinterpret_cast<const char*>(data.data()), data.size()); // NOLINT
    }
    void onLog(std::span<const std::byte> data) override {
        log.append(reinterpret_cast<const char*>(data.data()), data.size()); // NOLINT
    }
    void onDown(hwio::Error error) override { downs.push_back(std::move(error)); }
};

SimAddress local(quint16 port) { return SimAddress{.host = "127.0.0.1", .port = port}; }

TEST(SimLink, ConnectsAndRoutesChannels) {
    FakeSimulator simulator;
    Recorder recorder;
    SimLink link(local(simulator.port()), recorder);
    link.open();
    ASSERT_TRUE(waitFor([&] { return link.ready(); }));
    ASSERT_TRUE(recorder.hello.has_value());
    EXPECT_EQ(recorder.hello.value_or(hwio::sim::Hello{}).banner, "CHESTER FDK (simulator)");
    simulator.terminal("kernel uptime\r\nUptime: 8460 ms\r\nfdk:~$ ");
    simulator.log("[00:00:06.858,000] <inf> app: hello\r\n");
    simulator.send(rawFrame('Z', "ignored"));
    ASSERT_TRUE(waitFor([&] { return !recorder.log.empty() && !recorder.terminal.empty(); }));
    EXPECT_EQ(recorder.terminal, "kernel uptime\r\nUptime: 8460 ms\r\nfdk:~$ ");
    EXPECT_EQ(recorder.log, "[00:00:06.858,000] <inf> app: hello\r\n");
    EXPECT_TRUE(recorder.downs.empty());
}

TEST(SimLink, SendsTerminalAndReset) {
    FakeSimulator simulator;
    Recorder recorder;
    SimLink link(local(simulator.port()), recorder);
    link.open();
    ASSERT_TRUE(waitFor([&] { return link.ready(); }));
    ASSERT_TRUE(link.sendTerminal("kernel uptime\r\n"));
    ASSERT_TRUE(link.sendReset());
    ASSERT_TRUE(waitFor([&] { return simulator.received().size() >= 2; }));
    EXPECT_EQ(simulator.terminalReceived(), "kernel uptime\r\n");
    EXPECT_EQ(simulator.received().back().kind, 'R');
}

TEST(SimLink, RefusedConnectionFails) {
    quint16 port = 0;
    {
        QTcpServer server; // a free port that nobody listens on afterwards
        ASSERT_TRUE(server.listen(QHostAddress::LocalHost, 0));
        port = server.serverPort();
    }
    Recorder recorder;
    SimLink link(local(port), recorder);
    link.open();
    ASSERT_TRUE(waitFor([&] { return !recorder.downs.empty(); }, std::chrono::seconds(15)));
    EXPECT_EQ(recorder.downs.front().code, ErrorCode::SimConnectFailed);
    EXPECT_FALSE(link.ready());
    EXPECT_EQ(recorder.downs.size(), 1U);
}

TEST(SimLink, WrongProtocolFails) {
    FakeSimulator simulator(true, "2 future");
    Recorder recorder;
    SimLink link(local(simulator.port()), recorder);
    link.open();
    ASSERT_TRUE(waitFor([&] { return !recorder.downs.empty(); }));
    EXPECT_EQ(recorder.downs.front().code, ErrorCode::SimProtocolMismatch);
    EXPECT_FALSE(recorder.hello);
}

TEST(SimLink, MissingHelloTimesOut) {
    FakeSimulator simulator(false);
    Recorder recorder;
    SimLink link(local(simulator.port()), recorder,
                 hwio::sim::LinkTiming{.connectTimeout = std::chrono::milliseconds(1000),
                                       .helloTimeout = std::chrono::milliseconds(100)});
    link.open();
    ASSERT_TRUE(waitFor([&] { return !recorder.downs.empty(); }));
    EXPECT_EQ(recorder.downs.front().code, ErrorCode::SimConnectFailed);
}

TEST(SimLink, LostConnectionIsDisconnected) {
    FakeSimulator simulator;
    Recorder recorder;
    SimLink link(local(simulator.port()), recorder);
    link.open();
    ASSERT_TRUE(waitFor([&] { return link.ready(); }));
    simulator.dropClient();
    ASSERT_TRUE(waitFor([&] { return !recorder.downs.empty(); }));
    EXPECT_EQ(recorder.downs.front().code, ErrorCode::SimDisconnected);
    EXPECT_EQ(recorder.downs.size(), 1U); // errorOccurred + disconnected: one onDown
    const auto sent = link.sendTerminal("x");
    ASSERT_FALSE(sent);
    EXPECT_EQ(sent.error().code, ErrorCode::TargetNotConnected);
}

TEST(SimLink, OversizeFrameEndsLink) {
    FakeSimulator simulator;
    Recorder recorder;
    SimLink link(local(simulator.port()), recorder);
    link.open();
    ASSERT_TRUE(waitFor([&] { return link.ready(); }));
    simulator.send(std::string{'T', '\xFF', '\xFF'});
    ASSERT_TRUE(waitFor([&] { return !recorder.downs.empty(); }));
    EXPECT_EQ(recorder.downs.front().code, ErrorCode::SimProtocolMismatch);
}

TEST(SimLink, CloseStopsCallbacks) {
    FakeSimulator simulator;
    Recorder recorder;
    SimLink link(local(simulator.port()), recorder);
    link.open();
    ASSERT_TRUE(waitFor([&] { return link.ready(); }));
    link.close();
    simulator.dropClient();
    waitFor([] { return false; }, std::chrono::milliseconds(100));
    EXPECT_TRUE(recorder.downs.empty());
}

TEST(SimLink, PendingTxIsBounded) {
    FakeSimulator simulator;
    Recorder recorder;
    SimLink link(local(simulator.port()), recorder);
    link.open();
    ASSERT_TRUE(waitFor([&] { return link.ready(); }));
    // Without returning to the event loop nothing is written: the bound is reached.
    const std::string chunk(1000, 'x');
    hwio::Status status;
    for (int i = 0; i < 100 && status; ++i) {
        status = link.sendTerminal(chunk);
    }
    ASSERT_FALSE(status);
    EXPECT_EQ(status.error().code, ErrorCode::InternalQueueFull);
}

} // namespace
