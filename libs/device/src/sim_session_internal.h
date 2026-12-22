#pragma once

// Internals of SimSession shared by the facade, the worker (its own thread, ADR-0210) and the unit
// tests (plan/features/0029-sim-transport.md).

#include "banner_scan.h"
#include "hwio/core/error.h"
#include "hwio/core/result.h"
#include "hwio/device/console_file_sink.h"
#include "hwio/device/console_line.h"
#include "hwio/device/console_log.h"
#include "hwio/device/firmware_identity.h"
#include "hwio/device/line_assembler.h"
#include "hwio/device/profile.h"
#include "hwio/device/session_events.h"
#include "hwio/device/sim_session.h"
#include "hwio/hw/ble/event_channel.h"
#include "hwio/hw/sim/frame_codec.h"
#include "hwio/hw/sim/sim_address.h"
#include "hwio/hw/sim/sim_link.h"

#include <QObject>
#include <QThread>
#include <QTimer>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <variant>

namespace hwio::device::detail {

// ---- events (worker thread -> owner thread) ----------------------------------------------------

struct SimPromptSeen {};
// The console file the worker writes now (empty: none or stopped after a write failure).
struct SimConsoleFileChanged {
    std::filesystem::path file;
};
// A line sent with sendLine() was rejected (its warning follows); with the echo line it ends the
// line's in-flight accounting of the facade.
struct SimLineRejected {};
struct SimIdentityAdopted {
    FirmwareIdentity identity;
};
struct SimHello {
    std::string banner;
};

using SimSessionEvent = std::variant<ConsoleLine, ConnectionEvent, Warning, SimPromptSeen,
                                     SimConsoleFileChanged, SimLineRejected, SimIdentityAdopted,
                                     SimHello>;

// When the queue is full only device output lines are dropped (as DeviceSession, review R10).
[[nodiscard]] inline bool isDroppableSimEvent(const SimSessionEvent& event) {
    const auto* line = std::get_if<ConsoleLine>(&event);
    return line != nullptr && line->dir == Direction::Out;
}

// The bounded channel of ADR-0080 (generic; it lives in libs/hw/ble for historical reasons).
using SimEventChannel = ble::EventChannel<SimSessionEvent>;

struct SimSessionTiming {
    sim::LinkTiming link;
    std::chrono::milliseconds reconnectInterval = SimSession::reconnectInterval;
    std::chrono::milliseconds resetRetryInterval = SimSession::resetRetryInterval;
    std::chrono::milliseconds flushInterval{250};
    // A sent line's echo from the shell is dropped only within this time after it was sent.
    std::chrono::milliseconds echoWindow{2000};
};

struct SimWorkerConfig {
    const DeviceProfile* profile = nullptr;
    const TargetProfile* target = nullptr; // the console target (routing rules)
    sim::SimAddress address;
    bool autoReconnect = false;
    std::optional<ConsoleFileConfig> consoleFile; // nullopt = no console file
    SimSessionTiming timing;
};

// ---- the worker (its own thread, ADR-0210) ------------------------------------------------------

// Created on the owner thread and moved to the session's thread; start() and every later call run
// on that thread (queued by the facade). shutdown() releases everything thread-affine and moves
// the worker back to the owner thread, which then destroys it after joining the thread.
class SimWorker final : public QObject, public sim::ISimLinkHandler {
    Q_OBJECT

public:
    SimWorker(SimWorkerConfig config, std::shared_ptr<SimEventChannel> channel);
    ~SimWorker() override;
    SimWorker(const SimWorker&) = delete;
    SimWorker& operator=(const SimWorker&) = delete;
    SimWorker(SimWorker&&) = delete;
    SimWorker& operator=(SimWorker&&) = delete;

    void start();
    void shutdown(QThread* ownerThread);
    void sendLine(std::string line, std::uint64_t origin);
    void reconnect();
    void reset();
    void setFirmwareIdentity(const std::optional<FirmwareIdentity>& identity,
                             std::uint64_t attach);

    // sim::ISimLinkHandler
    void onReady(const sim::Hello& hello) override;
    void onTerminal(std::span<const std::byte> data) override;
    void onLog(std::span<const std::byte> data) override;
    void onDown(Error error) override;

private:
    struct PendingEcho {
        std::string text;
        std::chrono::steady_clock::time_point sent;
    };

    void attempt();
    void retryTick();
    void emitEvent(SimSessionEvent event);
    void emitLine(ConsoleLine line);
    void warn(Error error);
    void report(ConnectionState state, std::optional<Error> error = std::nullopt,
                bool force = false);
    void openSink();
    void sinkResult(const Status& status);
    void reportConsoleFile();
    void adoptIdentity(const FirmwareIdentity& identity);
    void flush();
    void closeSink();
    [[nodiscard]] Error notConnected(std::string_view what) const;

    SimWorkerConfig m_config;
    std::shared_ptr<SimEventChannel> m_channel;
    // Thread-affine objects: created in start(), destroyed in shutdown() (the worker's thread).
    std::unique_ptr<sim::SimLink> m_link;
    std::unique_ptr<QTimer> m_retryTimer;
    std::unique_ptr<QTimer> m_flushTimer;
    LineAssembler m_shell;
    LineAssembler m_log;
    std::string m_prompt;
    std::deque<PendingEcho> m_pendingEchoes; // <= SimSession::maxLinesInFlight
    std::unique_ptr<ConsoleFileSink> m_sink;
    bool m_sinkOpened = false;
    std::filesystem::path m_reportedConsoleFile;
    BannerScan m_banner; // plan 0028: attach numbers and the boot banner (D10)
    std::optional<ConnectionState> m_reported;
    std::optional<ErrorCode> m_reportedCode;
    int m_attempts = 0;
    bool m_everConnected = false;
    bool m_fatal = false;
    bool m_afterReset = false; // ADR-0212: reconnect until Connected after a reset
    bool m_stopped = false;
};

// ---- facade state -------------------------------------------------------------------------------

struct SimSessionInternals {
    const DeviceProfile* profile = nullptr;
    const TargetProfile* target = nullptr;
    sim::SimAddress address;
    std::shared_ptr<ConsoleLog> log;
    std::shared_ptr<SimEventChannel> events;

    [[nodiscard]] static Result<std::unique_ptr<SimSession>>
    open(SessionRegistry& registry, SimSessionOptions options, SimSessionTiming timing);
};

// SimSession::open() with test timings.
[[nodiscard]] Result<std::unique_ptr<SimSession>>
openSimSession(SessionRegistry& registry, SimSessionOptions options, SimSessionTiming timing);

} // namespace hwio::device::detail
