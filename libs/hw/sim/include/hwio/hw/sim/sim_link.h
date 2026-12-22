#pragma once

// SimLink - the TCP connection to a running simulator's console socket (ADR-0208, ADR-0210,
// ADR-0211; plan/features/0029-sim-transport.md).
//
// Owns a QTcpSocket and the frame codec. open() starts one attempt: TCP connect, then the hello
// frame, whose protocol version must be protocolVersion. The attempt ends in exactly one of
// ISimLinkHandler::onReady() or onDown(); a ready link ends in onDown() when the simulator closes
// the connection (a reboot re-executes the simulator, ADR-0212), the socket fails or the stream is
// malformed. After close() no handler call is made.
//
// Errors given to onDown(): sim.connect_failed (refused, unreachable, connectTimeout, no hello in
// helloTimeout), sim.protocol_mismatch (another protocol version, a frame other than the hello
// first, a frame over maxFrameData), sim.disconnected (a ready link was lost).
//
// Bounds: the socket's read buffer is readBufferSize; at most maxPendingTx bytes wait to be
// written (sendTerminal() fails with internal.queue_full beyond it).
//
// Thread affinity: created, used and destroyed on one thread with an event loop (the session's
// worker thread); not thread-safe. The handler is called on that thread and must outlive the link.

#include "hwio/core/error.h"
#include "hwio/core/result.h"
#include "hwio/hw/sim/frame_codec.h"
#include "hwio/hw/sim/sim_address.h"

#include <QObject>
#include <QTcpSocket>
#include <QTimer>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace hwio::sim {

class ISimLinkHandler {
public:
    ISimLinkHandler() = default;
    ISimLinkHandler(const ISimLinkHandler&) = delete;
    ISimLinkHandler& operator=(const ISimLinkHandler&) = delete;
    ISimLinkHandler(ISimLinkHandler&&) = delete;
    ISimLinkHandler& operator=(ISimLinkHandler&&) = delete;
    virtual ~ISimLinkHandler() = default;

    virtual void onReady(const Hello& hello) = 0;
    virtual void onTerminal(std::span<const std::byte> data) = 0;
    virtual void onLog(std::span<const std::byte> data) = 0;
    virtual void onDown(Error error) = 0;
};

struct LinkTiming {
    std::chrono::milliseconds connectTimeout{3000};
    std::chrono::milliseconds helloTimeout{2000};
};

class SimLink final : public QObject {
    Q_OBJECT

public:
    static constexpr std::size_t maxPendingTx = std::size_t{16} * 1024;
    static constexpr qint64 readBufferSize = qint64{64} * 1024;

    SimLink(SimAddress address, ISimLinkHandler& handler, LinkTiming timing = {});
    ~SimLink() override;
    SimLink(const SimLink&) = delete;
    SimLink& operator=(const SimLink&) = delete;
    SimLink(SimLink&&) = delete;
    SimLink& operator=(SimLink&&) = delete;

    // Starts an attempt; a running attempt or a ready link is dropped first (without onDown()).
    void open();
    // Drops the connection; no handler call follows.
    void close();
    [[nodiscard]] bool ready() const noexcept { return m_state == State::Ready; }
    [[nodiscard]] const SimAddress& address() const noexcept { return m_address; }

    // Errors: target.not_connected (not ready), internal.queue_full (more than maxPendingTx bytes
    // would wait to be written).
    [[nodiscard]] Status sendTerminal(std::string_view data);
    // The reset request (ADR-0212). Errors: target.not_connected, internal.queue_full.
    [[nodiscard]] Status sendReset();

private:
    enum class State : std::uint8_t { Idle, Connecting, Hello, Ready };

    void onConnected();
    void onReadyRead();
    void onSocketError();
    void onTimeout();
    void fail(Error error);
    [[nodiscard]] Status write(std::string_view bytes);

    SimAddress m_address;
    ISimLinkHandler* m_handler;
    LinkTiming m_timing;
    QTcpSocket m_socket; // child of this (Qt parent ownership)
    QTimer m_timer;      // connect and hello timeout; child of this
    FrameDecoder m_decoder;
    State m_state = State::Idle;
};

} // namespace hwio::sim
