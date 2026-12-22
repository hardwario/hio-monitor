// SimSession against a fake simulator console socket (plan/features/0029, ADR-0208 .. ADR-0212):
// terminal and log apart, the shell's echo dropped, the prompt reported, reset and reconnect.

#include "fake_simulator.h"
#include "hwio/core/error.h"
#include "hwio/device/console_file_sink.h"
#include "hwio/device/console_line.h"
#include "hwio/device/console_session.h"
#include "hwio/device/profile.h"
#include "hwio/device/session_events.h"
#include "hwio/device/session_key.h"
#include "hwio/device/session_registry.h"
#include "hwio/device/sim_session.h"
#include "hwio/hw/sim/sim_address.h"
#include "session_test_support.h"
#include "sim_session_internal.h"

#include <QHostAddress>
#include <QList>
#include <QObject>
#include <QTcpServer>
#include <QTemporaryDir>
#include <QtTypes>

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace {

namespace fs = std::filesystem;
using hwio::ErrorCode;
using hwio::device::Capability;
using hwio::device::Channel;
using hwio::device::ConnectionState;
using hwio::device::ConsoleLine;
using hwio::device::Direction;
using hwio::device::SimSession;
using hwio::device::test::waitFor;
using hwio::sim::testing::FakeSimulator;
using namespace std::chrono_literals;

class SimSessionTest : public ::testing::Test {
protected:
    [[nodiscard]] hwio::device::RegistryOptions registryOptions() const {
        const fs::path root(m_dir.path().toStdString());
        return {.instanceRoot = root / "instances",
                .lockDirectory = root / "locks",
                .consoleDirectory = root / "console"};
    }
    [[nodiscard]] fs::path root() const { return {m_dir.path().toStdString()}; }

    static hwio::device::SimSessionOptions options(quint16 port, bool autoReconnect = false,
                                                   std::optional<fs::path> file = fs::path()) {
        return {.profile = hwio::device::ProfileRegistry::find("chester"),
                .address = hwio::sim::SimAddress{.host = "127.0.0.1", .port = port},
                .autoReconnect = autoReconnect,
                .consoleFile = std::move(file),
                .consoleLog = nullptr};
    }

    static hwio::device::detail::SimSessionTiming fast() {
        hwio::device::detail::SimSessionTiming timing;
        timing.reconnectInterval = 100ms;
        timing.resetRetryInterval = 50ms;
        return timing;
    }

private:
    QTemporaryDir m_dir;
};

struct Lines {
    std::vector<ConsoleLine> all;
    int prompts = 0;
    std::vector<ConnectionState> states;

    void attach(SimSession& session) {
        QObject::connect(&session, &SimSession::linesReceived, &session,
                         [this](const QList<ConsoleLine>& received) {
                             all.insert(all.end(), received.begin(), received.end());
                         });
        QObject::connect(&session, &SimSession::promptSeen, &session, [this] { ++prompts; });
        QObject::connect(
            &session, &SimSession::connectionChanged, &session,
            [this](const hwio::device::ConnectionEvent& event) { states.push_back(event.state); });
    }
    [[nodiscard]] std::vector<std::string> texts(Channel channel) const {
        std::vector<std::string> out;
        for (const ConsoleLine& line : all) {
            if (line.channel == channel) {
                out.push_back(line.text);
            }
        }
        return out;
    }
};

TEST_F(SimSessionTest, IdentityAndCapabilities) {
    FakeSimulator simulator;
    hwio::device::SessionRegistry registry(registryOptions());
    auto session = SimSession::open(registry, options(simulator.port()));
    ASSERT_TRUE(session) << session.error().message;
    const auto identity = (*session)->identity();
    EXPECT_EQ(identity.transport, hwio::device::Transport::Sim);
    EXPECT_EQ(identity.id, std::format("127.0.0.1:{}", simulator.port()));
    EXPECT_EQ(identity.displayName, std::format("Simulator 127.0.0.1:{}", simulator.port()));
    EXPECT_TRUE((*session)->capabilities().testFlag(Capability::Reset));
    EXPECT_TRUE((*session)->capabilities().testFlag(Capability::LogChannel));
    EXPECT_FALSE((*session)->capabilities().testFlag(Capability::Operations));
    EXPECT_EQ((*session)->consoleTargetId(), "app");
    EXPECT_EQ(hwio::device::transportId(hwio::device::Transport::Sim), "sim");
    // One session per simulator address in this process.
    auto second = SimSession::open(registry, options(simulator.port()));
    ASSERT_FALSE(second);
    EXPECT_EQ(second.error().code, ErrorCode::SimConnectFailed);
}

TEST_F(SimSessionTest, RejectsInvalidOptions) {
    hwio::device::SessionRegistry registry(registryOptions());
    auto noProfile = options(4242);
    noProfile.profile = nullptr;
    EXPECT_FALSE(SimSession::open(registry, noProfile));
    auto noPort = options(0);
    const auto opened = SimSession::open(registry, noPort);
    ASSERT_FALSE(opened);
    EXPECT_EQ(opened.error().code, ErrorCode::UsageInvalidArgument);
}

TEST_F(SimSessionTest, CommandEchoPromptAndLog) {
    FakeSimulator simulator;
    hwio::device::SessionRegistry registry(registryOptions());
    auto session = SimSession::open(registry, options(simulator.port()));
    ASSERT_TRUE(session) << session.error().message;
    Lines lines;
    lines.attach(**session);
    ASSERT_TRUE(hwio::device::waitUntilConnected(**session, 5s));
    EXPECT_EQ((*session)->banner(), "CHESTER FDK (simulator)");
    ASSERT_TRUE((*session)->sendLine("kernel uptime"));
    ASSERT_TRUE(waitFor([&] { return simulator.terminalReceived() == "kernel uptime\r\n"; }));
    simulator.terminal("kernel uptime\r\nUptime: 8460 ms\r\nfdk:~$ ");
    simulator.log("[00:00:06.858,000] <inf> app: hello\r\n");
    ASSERT_TRUE(
        waitFor([&] { return lines.prompts == 1 && lines.texts(Channel::Log).size() == 1; }));
    // The session's own echo (In) and the output; the shell's echo is dropped.
    EXPECT_EQ(lines.texts(Channel::Shell),
              (std::vector<std::string>{"kernel uptime", "Uptime: 8460 ms"}));
    ASSERT_GE(lines.all.size(), 1U);
    EXPECT_EQ(lines.all.front().dir, Direction::In);
    EXPECT_EQ(lines.texts(Channel::Log).front(), "[00:00:06.858,000] <inf> app: hello");
    const auto log = std::ranges::find_if(
        lines.all, [](const ConsoleLine& line) { return line.channel == Channel::Log; });
    EXPECT_EQ(log->level, hwio::device::LogLevel::Info);
    EXPECT_EQ((*session)->shellBusyFor(), 0ms);
}

TEST_F(SimSessionTest, RefusedFirstAttemptStops) {
    quint16 port = 0;
    {
        QTcpServer server;
        ASSERT_TRUE(server.listen(QHostAddress::LocalHost, 0));
        port = server.serverPort();
    }
    hwio::device::SessionRegistry registry(registryOptions());
    auto session = SimSession::open(registry, options(port));
    ASSERT_TRUE(session);
    const auto connected = hwio::device::waitUntilConnected(**session, 5s);
    ASSERT_FALSE(connected);
    EXPECT_EQ(connected.error().code, ErrorCode::SimConnectFailed);
    EXPECT_NE(connected.error().message.find(std::to_string(port)), std::string::npos);
    EXPECT_EQ((*session)->connection().state, ConnectionState::Stopped);
}

TEST_F(SimSessionTest, LineWhileNotConnectedIsAWarning) {
    quint16 port = 0;
    {
        QTcpServer server;
        ASSERT_TRUE(server.listen(QHostAddress::LocalHost, 0));
        port = server.serverPort();
    }
    hwio::device::SessionRegistry registry(registryOptions());
    auto session = SimSession::open(registry, options(port));
    ASSERT_TRUE(session);
    std::vector<ErrorCode> warnings;
    QObject::connect(session->get(), &SimSession::warning, session->get(),
                     [&](const hwio::Error& error) { warnings.push_back(error.code); });
    ASSERT_FALSE(hwio::device::waitUntilConnected(**session, 5s));
    ASSERT_TRUE((*session)->sendLine("version"));
    ASSERT_TRUE(waitFor([&] { return !warnings.empty(); }));
    EXPECT_EQ(warnings.front(), ErrorCode::TargetNotConnected);
    // The rejected line no longer counts as in flight.
    for (std::size_t i = 0; i < SimSession::maxLinesInFlight; ++i) {
        ASSERT_TRUE((*session)->sendLine("x")) << i;
        ASSERT_TRUE(waitFor([&] { return warnings.size() == i + 2; }));
    }
}

TEST_F(SimSessionTest, LongOrMultiLineIsRejected) {
    FakeSimulator simulator;
    hwio::device::SessionRegistry registry(registryOptions());
    auto session = SimSession::open(registry, options(simulator.port()));
    ASSERT_TRUE(session);
    auto status = (*session)->sendLine(std::string(SimSession::maxLineBytes + 1, 'x'));
    ASSERT_FALSE(status);
    EXPECT_EQ(status.error().code, ErrorCode::UsageInvalidArgument);
    status = (*session)->sendLine("a\nb");
    ASSERT_FALSE(status);
    EXPECT_EQ(status.error().code, ErrorCode::UsageInvalidArgument);
}

TEST_F(SimSessionTest, ResetReconnectsWithoutAutoReconnect) {
    FakeSimulator simulator;
    hwio::device::SessionRegistry registry(registryOptions());
    auto session =
        hwio::device::detail::openSimSession(registry, options(simulator.port()), fast());
    ASSERT_TRUE(session);
    Lines lines;
    lines.attach(**session);
    ASSERT_TRUE(hwio::device::waitUntilConnected(**session, 5s));
    ASSERT_TRUE((**session).reset());
    ASSERT_TRUE(waitFor(
        [&] { return !simulator.received().empty() && simulator.received().back().kind == 'R'; }));
    simulator.dropClient(); // the warm reboot closes the connection (ADR-0212)
    ASSERT_TRUE(waitFor([&] { return simulator.accepted() == 2 && lines.states.size() >= 3; }));
    ASSERT_TRUE(
        waitFor([&] { return (*session)->connection().state == ConnectionState::Connected; }));
    EXPECT_EQ(lines.states.at(lines.states.size() - 2), ConnectionState::Disconnected);
    EXPECT_EQ((*session)->connection().attach, 2U);
}

TEST_F(SimSessionTest, AutoReconnectAfterLoss) {
    FakeSimulator simulator;
    hwio::device::SessionRegistry registry(registryOptions());
    auto session =
        hwio::device::detail::openSimSession(registry, options(simulator.port(), true), fast());
    ASSERT_TRUE(session);
    ASSERT_TRUE(hwio::device::waitUntilConnected(**session, 5s));
    simulator.dropClient();
    ASSERT_TRUE(waitFor([&] { return simulator.accepted() == 2; }));
    ASSERT_TRUE(
        waitFor([&] { return (*session)->connection().state == ConnectionState::Connected; }));
}

TEST_F(SimSessionTest, LossWithoutAutoReconnectStaysDisconnected) {
    FakeSimulator simulator;
    hwio::device::SessionRegistry registry(registryOptions());
    auto session =
        hwio::device::detail::openSimSession(registry, options(simulator.port()), fast());
    ASSERT_TRUE(session);
    ASSERT_TRUE(hwio::device::waitUntilConnected(**session, 5s));
    simulator.dropClient();
    ASSERT_TRUE(
        waitFor([&] { return (*session)->connection().state == ConnectionState::Disconnected; }));
    const auto error = (*session)->connection().error;
    EXPECT_TRUE(error.has_value() && error->code == ErrorCode::SimDisconnected);
    hwio::device::test::spin(300ms);
    EXPECT_EQ(simulator.accepted(), 1);
    ASSERT_TRUE((*session)->reconnect());
    ASSERT_TRUE(
        waitFor([&] { return (*session)->connection().state == ConnectionState::Connected; }));
}

TEST_F(SimSessionTest, ProtocolMismatchStops) {
    FakeSimulator simulator(true, "9 other");
    hwio::device::SessionRegistry registry(registryOptions());
    auto session =
        hwio::device::detail::openSimSession(registry, options(simulator.port(), true), fast());
    ASSERT_TRUE(session);
    const auto connected = hwio::device::waitUntilConnected(**session, 5s);
    ASSERT_FALSE(connected);
    EXPECT_EQ(connected.error().code, ErrorCode::SimProtocolMismatch);
}

TEST_F(SimSessionTest, ConsoleFileHasBothChannels) {
    FakeSimulator simulator;
    hwio::device::SessionRegistry registry(registryOptions());
    auto session = SimSession::open(registry, options(simulator.port(), false, std::nullopt));
    ASSERT_TRUE(session);
    Lines lines;
    lines.attach(**session);
    ASSERT_TRUE(hwio::device::waitUntilConnected(**session, 5s));
    simulator.terminal("hello\r\n");
    simulator.log("[00:00:01.000,000] <wrn> app: careful\r\n");
    ASSERT_TRUE(waitFor([&] { return lines.all.size() == 2; }));
    ASSERT_TRUE(waitFor([&] { return !(*session)->consoleFile().empty(); }));
    const fs::path file = (*session)->consoleFile();
    EXPECT_NE(file.filename().string().find("chester-sim-"), std::string::npos) << file;
    (*session)->close();
    std::ifstream in(file);
    std::stringstream text;
    text << in.rdbuf();
    EXPECT_NE(text.str().find(" > hello"), std::string::npos) << text.str();
    EXPECT_NE(text.str().find(" # [00:00:01.000,000] <wrn> app: careful"), std::string::npos);
    EXPECT_NE(text.str().find("simulator 127.0.0.1:"), std::string::npos);
    const auto key = hwio::device::consoleFileSessionKey(file);
    EXPECT_TRUE(key.has_value() && std::holds_alternative<hwio::device::SimKey>(*key));
}

TEST_F(SimSessionTest, CloseIsIdempotentAndFreesTheSlot) {
    FakeSimulator simulator;
    hwio::device::SessionRegistry registry(registryOptions());
    for (int round = 0; round < 3; ++round) {
        auto session = SimSession::open(registry, options(simulator.port()));
        ASSERT_TRUE(session) << round << session.error().message;
        ASSERT_TRUE(hwio::device::waitUntilConnected(**session, 5s)) << round;
        (*session)->close();
        (*session)->close();
        EXPECT_FALSE((*session)->sendLine("x"));
    }
}

} // namespace
