#include "hwio/device/sim_session.h"

#include "hwio/core/error.h"
#include "hwio/core/log.h"
#include "hwio/core/result.h"
#include "hwio/core/version.h"
#include "hwio/device/console_file_sink.h"
#include "hwio/device/console_line.h"
#include "hwio/device/console_log.h"
#include "hwio/device/console_session.h"
#include "hwio/device/firmware_identity.h"
#include "hwio/device/line_assembler.h"
#include "hwio/device/profile.h"
#include "hwio/device/session_events.h"
#include "hwio/device/session_key.h"
#include "hwio/device/session_registry.h"
#include "hwio/hw/sim/frame_codec.h"
#include "hwio/hw/sim/sim_address.h"
#include "hwio/hw/sim/sim_link.h"
#include "sim_session_internal.h"

#include <QCoreApplication>
#include <QList>
#include <QLoggingCategory>
#include <QMetaObject>
#include <QObject>
#include <QString>
#include <QStringLiteral>
#include <QThread>
#include <QTimer>
#include <QtCore/qnamespace.h>
#include <QtLogging>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <format>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

namespace hwio::device {

namespace {

template <class... Ts> struct Overloaded : Ts... {
    using Ts::operator()...;
};

Error invalidOption(const QString& message, std::string detail) {
    Error error = makeError(ErrorCode::UsageInvalidArgument, std::move(detail));
    error.message = message.toStdString();
    return error;
}

QString simDisplayName(const sim::SimAddress& address) {
    return QCoreApplication::translate("hwio::device", "Simulator %1")
        .arg(toQString(address.text()));
}

} // namespace

namespace detail {

// ---- SimWorker (the session's thread) -----------------------------------------------------------

SimWorker::SimWorker(SimWorkerConfig config, std::shared_ptr<SimEventChannel> channel)
    : m_config(std::move(config)), m_channel(std::move(channel)),
      m_shell(Channel::Shell, m_config.target->hashPrefixIsLog),
      m_log(Channel::Log, m_config.target->hashPrefixIsLog),
      m_prompt(m_config.profile->sim ? std::string(m_config.profile->sim->shellPrompt)
                                     : std::string()) {}

// shutdown() has released the thread-affine objects; nothing is left to stop here.
SimWorker::~SimWorker() = default;

void SimWorker::start() {
    m_link = std::make_unique<sim::SimLink>(m_config.address, *this, m_config.timing.link);
    m_retryTimer = std::make_unique<QTimer>();
    m_retryTimer->setSingleShot(true);
    QObject::connect(m_retryTimer.get(), &QTimer::timeout, this, [this] { retryTick(); });
    m_flushTimer = std::make_unique<QTimer>();
    m_flushTimer->setInterval(m_config.timing.flushInterval);
    QObject::connect(m_flushTimer.get(), &QTimer::timeout, this, [this] { flush(); });
    m_flushTimer->start();
    openSink();
    report(ConnectionState::Connecting);
    attempt();
}

void SimWorker::shutdown(QThread* ownerThread) {
    m_stopped = true;
    m_link.reset(); // closes the socket without a handler call
    m_retryTimer.reset();
    m_flushTimer.reset();
    closeSink();
    // Back to the owner thread, which destroys the worker after joining this thread.
    moveToThread(ownerThread);
}

void SimWorker::attempt() {
    if (m_stopped || !m_link) {
        return;
    }
    ++m_attempts;
    m_shell.reset(); // a new connection starts from scratch
    m_log.reset();
    m_pendingEchoes.clear();
    m_link->open();
}

void SimWorker::retryTick() {
    if (m_stopped || m_fatal || m_reported == ConnectionState::Connected) {
        return;
    }
    attempt();
}

void SimWorker::reconnect() {
    if (m_stopped) {
        return;
    }
    m_fatal = false;
    m_retryTimer->stop();
    report(ConnectionState::Connecting);
    attempt();
}

void SimWorker::reset() {
    if (m_stopped) {
        return;
    }
    if (!m_link->ready()) {
        warn(notConnected("reset not sent"));
        return;
    }
    if (const Status sent = m_link->sendReset(); !sent) {
        warn(sent.error());
        return;
    }
    qCInfo(log::lcDevice).noquote() << "Simulator reset requested";
    m_afterReset = true; // the simulator closes the connection; reconnect until Connected
}

void SimWorker::emitEvent(SimSessionEvent event) {
    static_cast<void>(m_channel->push(std::move(event))); // fails only after detach (closed)
}

void SimWorker::warn(Error error) {
    qCWarning(log::lcDevice).noquote()
        << "Warning:" << toQString(error.message) << toQString(error.detail);
    emitEvent(Warning{.error = std::move(error)});
}

Error SimWorker::notConnected(std::string_view what) const {
    Error error = makeError(ErrorCode::TargetNotConnected,
                            std::format("{}: the simulator is not connected", what));
    if ((m_config.autoReconnect || m_afterReset) && !m_fatal) {
        error.suggestion =
            QCoreApplication::translate("hwio::device", "Wait for the console to reconnect.")
                .toStdString();
    }
    return error;
}

void SimWorker::emitLine(ConsoleLine line) {
    if (m_sink) {
        sinkResult(m_sink->write(line));
    }
    if (line.dir == Direction::Out && m_reported == ConnectionState::Connected) {
        // Plan 0028 (D10): the boot banner of this attach.
        if (auto banner = m_banner.feed(line.text, std::chrono::steady_clock::now())) {
            adoptIdentity(*banner);
        }
    }
    emitEvent(std::move(line));
}

void SimWorker::report(ConnectionState state, std::optional<Error> error, bool force) {
    const std::optional<ErrorCode> code =
        error ? std::optional<ErrorCode>(error->code) : std::nullopt;
    if (m_reported == state && m_reportedCode == code && !force) {
        return;
    }
    m_reported = state;
    m_reportedCode = code;
    std::string text(connectionStateId(state));
    if (error) {
        text += ": " + error->message;
        qCInfo(log::lcDevice).noquote()
            << "Connection" << toQString(text) << "-" << toQString(error->detail);
    } else {
        qCInfo(log::lcDevice).noquote() << "Connection" << toQString(text);
    }
    if (m_sink) {
        sinkResult(m_sink->writeConnection(text, std::chrono::system_clock::now()));
    }
    if (state == ConnectionState::Connected) {
        m_banner.attached(std::chrono::steady_clock::now()); // plan 0028: a new attach
    }
    emitEvent(ConnectionEvent{.state = state,
                              .error = std::move(error),
                              .targetMillivolts = std::nullopt,
                              .transport = Transport::Sim,
                              .mtu = std::nullopt,
                              .attach = m_banner.attach()});
}

void SimWorker::adoptIdentity(const FirmwareIdentity& identity) {
    emitEvent(SimIdentityAdopted{.identity = identity});
    if (m_sink) {
        sinkResult(m_sink->adoptIdentity(identity, std::chrono::system_clock::now()));
    }
}

void SimWorker::setFirmwareIdentity(const std::optional<FirmwareIdentity>& identity,
                                    std::uint64_t attach) {
    // Plan 0028: only for the current attach; nullopt may fall back to the boot banner (D10).
    if (auto adopted = m_banner.answer(identity, attach)) {
        adoptIdentity(*adopted);
    }
}

void SimWorker::sinkResult(const Status& status) {
    if (!status && m_sink) {
        m_sink.reset(); // the session continues without the file
        reportConsoleFile();
        warn(status.error());
        return;
    }
    if (m_sink) {
        reportConsoleFile();
        if (auto warning = m_sink->takeWarning()) {
            warn(std::move(*warning));
        }
    }
}

void SimWorker::reportConsoleFile() {
    static const std::filesystem::path none;
    const std::filesystem::path& current = m_sink ? m_sink->currentFile() : none;
    if (current.native() == m_reportedConsoleFile.native()) {
        return;
    }
    m_reportedConsoleFile = current;
    emitEvent(SimConsoleFileChanged{.file = current});
}

void SimWorker::openSink() {
    if (m_sinkOpened || !m_config.consoleFile) {
        return;
    }
    m_sinkOpened = true;
    const std::string header =
        std::format("Console: {}, simulator {}, hwio {}", m_config.profile->displayName,
                    m_config.address.text(), buildInfo().version);
    auto sink = ConsoleFileSink::open(*m_config.consoleFile,
                                      SimKey{.address = m_config.address.text()}, header,
                                      std::chrono::system_clock::now());
    if (!sink) {
        warn(std::move(sink).error());
        return;
    }
    m_sink = std::move(*sink);
    sinkResult({});
}

void SimWorker::flush() {
    if (m_sink) {
        sinkResult(m_sink->flush());
    }
}

void SimWorker::closeSink() {
    if (m_sink) {
        sinkResult(m_sink->writeConnection(std::string(connectionStateId(ConnectionState::Stopped)),
                                           std::chrono::system_clock::now()));
        flush();
    }
    m_sink.reset();
}

void SimWorker::sendLine(std::string line, std::uint64_t origin) {
    if (m_stopped) {
        return;
    }
    if (!m_link->ready()) {
        emitEvent(SimLineRejected{});
        warn(notConnected("command not sent"));
        return;
    }
    if (const Status sent = m_link->sendTerminal(line + "\r\n"); !sent) {
        emitEvent(SimLineRejected{});
        warn(sent.error());
        return;
    }
    if (m_pendingEchoes.size() >= SimSession::maxLinesInFlight) {
        m_pendingEchoes.pop_front();
    }
    m_pendingEchoes.push_back(PendingEcho{.text = line, .sent = std::chrono::steady_clock::now()});
    ConsoleLine echo;
    echo.channel = Channel::Shell;
    echo.dir = Direction::In;
    echo.time = std::chrono::system_clock::now();
    echo.text = std::move(line);
    echo.origin = origin;
    emitLine(std::move(echo)); // only after it was written (ADR-0034)
}

void SimWorker::onReady(const sim::Hello& hello) {
    m_everConnected = true;
    m_afterReset = false;
    m_retryTimer->stop();
    qCInfo(log::lcDevice).noquote()
        << "Simulator" << toQString(m_config.address.text()) << toQString(hello.banner);
    emitEvent(SimHello{.banner = hello.banner});
    report(ConnectionState::Connected, std::nullopt, true);
}

void SimWorker::onTerminal(std::span<const std::byte> data) {
    const auto now = std::chrono::system_clock::now();
    const auto steadyNow = std::chrono::steady_clock::now();
    for (ConsoleLine& line : m_shell.feed(data, now)) {
        // The shell echoes a received line; the session emitted its own echo line already.
        while (!m_pendingEchoes.empty() &&
               steadyNow - m_pendingEchoes.front().sent > m_config.timing.echoWindow) {
            m_pendingEchoes.pop_front();
        }
        if (line.channel == Channel::Shell && !m_pendingEchoes.empty() &&
            !m_pendingEchoes.front().text.empty() &&
            line.text.ends_with(m_pendingEchoes.front().text)) {
            m_pendingEchoes.pop_front();
            continue;
        }
        emitLine(std::move(line));
    }
    // ADR-0082 / ADR-0104: the prompt is not a line; the session reports it instead.
    if (isPrompt(m_shell.partial(), m_prompt)) {
        m_shell.reset();
        emitEvent(SimPromptSeen{});
    }
}

void SimWorker::onLog(std::span<const std::byte> data) {
    for (ConsoleLine& line : m_log.feed(data, std::chrono::system_clock::now())) {
        emitLine(std::move(line));
    }
}

void SimWorker::onDown(Error error) {
    if (m_stopped) {
        return;
    }
    const QString address = toQString(m_config.address.text());
    if (error.code == ErrorCode::SimConnectFailed) {
        error.message =
            QCoreApplication::translate("hwio::device", "Could not connect to the simulator at %1.")
                .arg(address)
                .toStdString();
    } else if (error.code == ErrorCode::SimDisconnected) {
        error.message = (m_afterReset ? QCoreApplication::translate(
                                            "hwio::device", "The simulator at %1 is restarting.")
                                      : QCoreApplication::translate(
                                            "hwio::device",
                                            "The connection to the simulator at %1 was lost."))
                            .arg(address)
                            .toStdString();
    }
    m_pendingEchoes.clear();
    const bool initial = !m_everConnected && m_attempts <= 1;
    if (error.code == ErrorCode::SimProtocolMismatch ||
        (initial && !m_config.autoReconnect && !m_afterReset)) {
        m_fatal = true;
        report(ConnectionState::Stopped, std::move(error), true);
        return;
    }
    report(ConnectionState::Disconnected, std::move(error));
    if (m_afterReset) {
        m_retryTimer->start(m_config.timing.resetRetryInterval);
    } else if (m_config.autoReconnect) {
        m_retryTimer->start(m_config.timing.reconnectInterval);
    }
}

// ---- open ---------------------------------------------------------------------------------------

Result<std::unique_ptr<SimSession>> openSimSession(SessionRegistry& registry,
                                                   SimSessionOptions options,
                                                   SimSessionTiming timing) {
    return SimSessionInternals::open(registry, std::move(options), timing);
}

Result<std::unique_ptr<SimSession>> SimSessionInternals::open(SessionRegistry& registry,
                                                              SimSessionOptions options,
                                                              SimSessionTiming timing) {
    if (options.profile == nullptr) {
        return std::unexpected(invalidOption(
            QCoreApplication::translate("hwio::device", "No device profile was given."), {}));
    }
    if (!options.profile->sim) {
        return std::unexpected(invalidOption(
            QCoreApplication::translate("hwio::device", "The device %1 has no simulator.")
                .arg(toQString(options.profile->displayName)),
            std::string(options.profile->id)));
    }
    const SimProfile& simProfile = *options.profile->sim;
    const TargetProfile* target = findTarget(*options.profile, simProfile.consoleTargetId);
    if (target == nullptr) {
        return std::unexpected(invalidOption(
            QCoreApplication::translate("hwio::device", "The device %1 has no target \"%2\".")
                .arg(toQString(options.profile->displayName),
                     toQString(simProfile.consoleTargetId)),
            {}));
    }
    if (options.address.host.empty() || options.address.port == 0) {
        return std::unexpected(invalidOption(
            QCoreApplication::translate("hwio::device", "No simulator address was given."),
            options.address.text()));
    }
    if (auto available = registry.checkAvailable(
            std::optional<SessionKey>(SimKey{.address = options.address.text()}));
        !available) {
        return std::unexpected(std::move(available).error());
    }

    auto internals = std::make_unique<SimSessionInternals>();
    internals->profile = options.profile;
    internals->target = target;
    internals->address = options.address;
    internals->log = options.consoleLog ? options.consoleLog : std::make_shared<ConsoleLog>();

    SimWorkerConfig config{.profile = options.profile,
                           .target = target,
                           .address = options.address,
                           .autoReconnect = options.autoReconnect,
                           .consoleFile = std::nullopt,
                           .timing = timing};
    if (!options.consoleFile || !options.consoleFile->empty()) {
        config.consoleFile = ConsoleFileConfig{.explicitFile = options.consoleFile,
                                               .directory = registry.options().consoleDirectory,
                                               .profileId = std::string(options.profile->id),
                                               .targetId = std::string(target->id),
                                               .lockDirectory = registry.options().lockDirectory,
                                               .consoleFileDir = options.consoleFileDir};
    }

    auto session = std::make_unique<SimSession>(SimSession::Passkey{}, registry,
                                                std::move(internals));
    SimSession* facade = session.get();
    SimSessionInternals& state = *facade->m_internals;
    // The wake function runs on the worker thread; detach() (closeNow) stops it before the facade
    // goes away.
    state.events = std::make_shared<SimEventChannel>(
        SimSession::eventQueueCapacity, &isDroppableSimEvent, [facade] { facade->wakeUp(); });
    facade->m_worker = std::make_unique<SimWorker>(std::move(config), state.events);
    facade->m_thread.setObjectName(QStringLiteral("hwio-sim"));
    facade->m_worker->moveToThread(&facade->m_thread);
    facade->m_thread.start();
    registry.add(facade);
    SimWorker* worker = facade->m_worker.get();
    QMetaObject::invokeMethod(worker, [worker] { worker->start(); }, Qt::QueuedConnection);
    qCInfo(log::lcDevice).noquote() << QStringLiteral("Session opened: %1 on the simulator %2")
                                           .arg(toQString(options.profile->id),
                                                toQString(options.address.text()));
    return session;
}

} // namespace detail

// ---- SimSession ---------------------------------------------------------------------------------

Result<std::unique_ptr<SimSession>> SimSession::open(SessionRegistry& registry,
                                                     SimSessionOptions options) {
    return detail::openSimSession(registry, std::move(options), detail::SimSessionTiming{});
}

SimSession::SimSession(Passkey /*key*/, SessionRegistry& registry,
                       std::unique_ptr<detail::SimSessionInternals> internals)
    : m_registry(&registry), m_internals(std::move(internals)) {
    m_connection.transport = Transport::Sim;
}

SimSession::~SimSession() { closeNow(); }

void SimSession::closeSession() { closeNow(); }

void SimSession::closeNow() {
    if (m_closed) {
        return;
    }
    m_closed = true;
    if (m_internals->events) {
        m_internals->events->detach();
    }
    if (m_worker) {
        if (m_thread.isRunning()) {
            // ADR-0210: the worker closes the connection and the console file on its own thread
            // and moves itself back; the worker never waits for the owner thread, so this cannot
            // deadlock.
            detail::SimWorker* worker = m_worker.get();
            QThread* owner = thread();
            QMetaObject::invokeMethod(
                worker, [worker, owner] { worker->shutdown(owner); },
                Qt::BlockingQueuedConnection);
            m_thread.quit();
            m_thread.wait();
        }
        m_worker.reset();
    }
    if (m_registry != nullptr) {
        m_registry->remove(this);
        m_registry = nullptr;
    }
    qCInfo(log::lcDevice) << "Simulator session closed";
}

Status SimSession::sendLine(std::string line) {
    if (m_closed) {
        return fail(ErrorCode::Cancelled);
    }
    if (line.size() > maxLineBytes) {
        return std::unexpected(
            invalidOption(QCoreApplication::translate(
                              "hwio::device", "A command line must not be longer than %1 bytes.")
                              .arg(maxLineBytes),
                          std::to_string(line.size())));
    }
    if (line.find_first_of("\r\n") != std::string::npos) {
        return std::unexpected(invalidOption(
            QCoreApplication::translate("hwio::device", "A command line must be a single line."),
            {}));
    }
    if (m_linesInFlight + heldLineCount() >= maxLinesInFlight) {
        return std::unexpected(
            makeError(ErrorCode::InternalQueueFull,
                      std::format("{} lines are not written yet", m_linesInFlight + heldLineCount())));
    }
    if (Status held; holdLine(line, held)) {
        return held; // plan 0021: a shell query runs (ADR-0175)
    }
    const std::uint64_t origin = sendingOrigin();
    detail::SimWorker* worker = m_worker.get();
    QMetaObject::invokeMethod(
        worker, [worker, line = std::move(line), origin]() mutable {
            worker->sendLine(std::move(line), origin);
        },
        Qt::QueuedConnection);
    ++m_linesInFlight;
    lineQueued();
    return {};
}

Status SimSession::reconnect() {
    if (m_closed) {
        return fail(ErrorCode::Cancelled);
    }
    detail::SimWorker* worker = m_worker.get();
    QMetaObject::invokeMethod(worker, [worker] { worker->reconnect(); }, Qt::QueuedConnection);
    return {};
}

Status SimSession::reset() {
    if (m_closed) {
        return fail(ErrorCode::Cancelled);
    }
    detail::SimWorker* worker = m_worker.get();
    QMetaObject::invokeMethod(worker, [worker] { worker->reset(); }, Qt::QueuedConnection);
    return {};
}

const ConsoleLog& SimSession::log() const { return *m_internals->log; }

SessionIdentity SimSession::identity() const {
    return SessionIdentity{.transport = Transport::Sim,
                           .id = m_internals->address.text(),
                           .displayName = simDisplayName(m_internals->address).toStdString()};
}

Capabilities SimSession::capabilities() const {
    return Capabilities(Capability::Reset) | Capability::LogChannel;
}

const DeviceProfile& SimSession::profile() const noexcept { return *m_internals->profile; }

std::string_view SimSession::consoleTargetId() const { return m_internals->target->id; }

std::filesystem::path SimSession::consoleFile() const { return m_consoleFile; }

Status SimSession::setFirmwareIdentity(std::optional<FirmwareIdentity> identity,
                                       std::uint64_t attach) {
    if (m_closed) {
        return fail(ErrorCode::Cancelled);
    }
    detail::SimWorker* worker = m_worker.get();
    QMetaObject::invokeMethod(
        worker,
        [worker, identity = std::move(identity), attach] {
            worker->setFirmwareIdentity(identity, attach);
        },
        Qt::QueuedConnection);
    return {};
}

void SimSession::wakeUp() {
    if (!m_wakePending.exchange(true)) {
        QMetaObject::invokeMethod(this, "drainEvents", Qt::QueuedConnection);
    }
}

void SimSession::drainEvents() {
    m_wakePending.store(false);
    if (m_closed) {
        return;
    }
    detail::SimSessionInternals& state = *m_internals;
    const std::uint64_t dropped = state.events->droppedCount();
    if (dropped != m_reportedDrops) {
        const std::uint64_t count = dropped - m_reportedDrops;
        m_reportedDrops = dropped;
        qCWarning(log::lcDevice) << "Session events dropped (queue full):" << count;
        emit linesDropped(count);
    }
    QList<ConsoleLine> batch;
    const auto flushBatch = [&] {
        if (!batch.isEmpty()) {
            emit linesReceived(batch);
            batch.clear();
        }
    };
    // Bounded per call; anything left is drained by the next (rescheduled) call.
    for (std::size_t i = 0; i < eventQueueCapacity && !m_closed; ++i) {
        auto event = state.events->pop();
        if (!event) {
            break;
        }
        std::visit(Overloaded{
                       [&](ConsoleLine& line) {
                           if (line.dir == Direction::In && m_linesInFlight > 0) {
                               --m_linesInFlight; // the echo: written
                           }
                           if (captureLine(line)) {
                               return; // a silent shell query took it (plan 0021, ADR-0175)
                           }
                           line.seq = state.log->append(line);
                           batch.push_back(std::move(line));
                       },
                       [&](ConnectionEvent& connection) {
                           flushBatch();
                           m_connection = std::move(connection);
                           emit connectionChanged(m_connection);
                       },
                       [&](const Warning& item) {
                           flushBatch();
                           emit warning(item.error);
                       },
                       [&](const detail::SimPromptSeen&) {
                           flushBatch();
                           emit promptSeen();
                       },
                       [&](detail::SimConsoleFileChanged& changed) {
                           m_consoleFile = std::move(changed.file);
                       },
                       [&](const detail::SimLineRejected&) {
                           if (m_linesInFlight > 0) {
                               --m_linesInFlight;
                           }
                       },
                       [&](detail::SimIdentityAdopted& adopted) {
                           flushBatch();
                           setAdoptedIdentity(std::move(adopted.identity));
                       },
                       [&](detail::SimHello& hello) { m_banner = std::move(hello.banner); },
                   },
                   *event);
    }
    if (m_closed) {
        return;
    }
    flushBatch();
    if (state.events->size() > 0) {
        wakeUp();
    }
}

} // namespace hwio::device
