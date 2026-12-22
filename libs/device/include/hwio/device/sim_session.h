#pragma once

// SimSession - a console session over a CHESTER FDK simulator's console socket (plan/features/
// 0029-sim-transport.md, ADR-0208 .. ADR-0213; ConsoleSession ADR-0079).
//
// A QObject facade on the owner thread. The session owns a worker thread (ADR-0210, a QThread with
// an event loop) that owns the sim::SimLink (QTcpSocket, frame codec) and runs the console
// pipeline: a LineAssembler for the terminal ('T') and one for the log ('L') - the log channel kept
// apart as RTT's logger buffer - the shell's own echo of a sent line dropped (the session emits
// its echo line itself once the line was written, as DeviceSession), prompt detection with
// SimProfile::shellPrompt (not emitted as a line, promptSeen() instead) and the ConsoleFileSink
// (flushed every <= 250 ms and on close). Finished lines and state events come back through a
// bounded event queue (eventQueueCapacity; when full only the oldest device output lines are
// dropped, reported as linesDropped).
//
// Monitor only connects (ADR-0211). open() is non-blocking: it validates, takes the registry slot,
// starts the worker and returns. Connecting until the simulator's hello arrived, then Connected;
// a failed first attempt is Stopped (without autoReconnect) or Disconnected (with it), a protocol
// mismatch is always Stopped. With autoReconnect a Disconnected session retries every
// reconnectInterval; reconnect() tries at once. reset() asks the simulator for a warm reboot
// (ADR-0212): the simulator closes the connection and the session reconnects by itself (every
// resetRetryInterval, also without autoReconnect) until it is Connected again.
//
// close() stops the worker thread and joins it (the connection closed, the console file's last
// line written and flushed), then releases the registry slot.
//
// Thread safety: every member function must be called on the owner thread.

#include "hwio/core/error.h"
#include "hwio/core/result.h"
#include "hwio/device/console_line.h"
#include "hwio/device/console_log.h"
#include "hwio/device/console_session.h"
#include "hwio/device/firmware_identity.h"
#include "hwio/device/profile.h"
#include "hwio/device/session_events.h"
#include "hwio/hw/sim/sim_address.h"

#include <QList>
#include <QObject>
#include <QThread>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace hwio::device {

class SessionRegistry;

namespace detail {
struct SimSessionInternals;
class SimWorker;
} // namespace detail

struct SimSessionOptions {
    const DeviceProfile* profile = nullptr; // must have profile->sim
    sim::SimAddress address;
    bool autoReconnect = false;
    // nullopt = default console file, empty path = none, otherwise this file (M1 rules).
    std::optional<std::filesystem::path> consoleFile;
    // ADR-0063: nullptr = the session creates its own log.
    std::shared_ptr<ConsoleLog> consoleLog;
    // ADR-0156: the default console file goes into this directory; nullopt = the default one.
    std::optional<std::filesystem::path> consoleFileDir = std::nullopt;
};

class SimSession final : public ConsoleSession {
    Q_OBJECT

    struct Passkey {
        explicit Passkey() = default;
    };

public:
    static constexpr std::size_t eventQueueCapacity = 10000;
    // Lines sent and not yet echoed or rejected (synchronous back-pressure, as BleSession).
    static constexpr std::size_t maxLinesInFlight = 64;
    // The longest command line (the Zephyr shell's default command buffer, 256 bytes with "\r\n").
    static constexpr std::size_t maxLineBytes = 254;
    static constexpr std::chrono::milliseconds reconnectInterval{3000};
    static constexpr std::chrono::milliseconds resetRetryInterval{500};

    // Errors: usage.invalid_argument (no profile, a profile without a simulator, no port),
    // internal.session_limit, sim.connect_failed (this address is used by another session of this
    // process), io.write_failed (thread start).
    [[nodiscard]] static Result<std::unique_ptr<SimSession>> open(SessionRegistry& registry,
                                                                  SimSessionOptions options);

    SimSession(Passkey key, SessionRegistry& registry,
               std::unique_ptr<detail::SimSessionInternals> internals);
    ~SimSession() override; // closes
    SimSession(const SimSession&) = delete;
    SimSession& operator=(const SimSession&) = delete;
    SimSession(SimSession&&) = delete;
    SimSession& operator=(SimSession&&) = delete;

    // Errors: usage.invalid_argument (longer than maxLineBytes, or a line break in it),
    // internal.queue_full (maxLinesInFlight lines are not written or rejected yet), cancelled
    // (closed). A line while not connected is a warning (target.not_connected).
    [[nodiscard]] Status sendLine(std::string line) override;
    [[nodiscard]] Status reconnect() override;
    // Capability::Reset (ADR-0212): a warm reboot of the simulated device. A reset while not
    // connected is a warning (target.not_connected). Errors: cancelled (closed).
    [[nodiscard]] Status reset();

    [[nodiscard]] const ConsoleLog& log() const override;
    [[nodiscard]] const ConnectionEvent& connection() const noexcept override {
        return m_connection;
    }
    // {Sim, "<host>:<port>", "Simulator <host>:<port>"}.
    [[nodiscard]] SessionIdentity identity() const override;
    // Reset | LogChannel (no operations).
    [[nodiscard]] Capabilities capabilities() const override;
    [[nodiscard]] const DeviceProfile& profile() const noexcept override;
    [[nodiscard]] std::string_view consoleTargetId() const override;
    [[nodiscard]] std::filesystem::path consoleFile() const override;
    [[nodiscard]] Status setFirmwareIdentity(std::optional<FirmwareIdentity> identity,
                                             std::uint64_t attach) override;
    // The simulator's banner from its hello ("CHESTER FDK (simulator)"); empty before the first.
    [[nodiscard]] const std::string& banner() const noexcept { return m_banner; }

protected:
    void closeSession() override;

private:
    friend struct detail::SimSessionInternals;

    Q_INVOKABLE void drainEvents();
    void wakeUp(); // worker thread: one coalesced queued drainEvents()
    void closeNow();

    SessionRegistry* m_registry;
    std::unique_ptr<detail::SimSessionInternals> m_internals;
    QThread m_thread;                            // ADR-0210; joined in closeNow()
    std::unique_ptr<detail::SimWorker> m_worker; // lives on m_thread until it is joined
    std::atomic<bool> m_wakePending{false};
    ConnectionEvent m_connection;
    std::filesystem::path m_consoleFile;
    std::string m_banner;
    std::uint64_t m_reportedDrops = 0;
    std::size_t m_linesInFlight = 0; // <= maxLinesInFlight
    bool m_closed = false;
};

} // namespace hwio::device
