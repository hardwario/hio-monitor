#include "hwio/hw/sim/sim_link.h"

#include "hwio/core/error.h"
#include "hwio/core/result.h"
#include "hwio/hw/sim/frame_codec.h"
#include "hwio/hw/sim/sim_address.h"

#include <QAbstractSocket>
#include <QByteArray>
#include <QObject>
#include <QString>
#include <QTcpSocket>
#include <QTimer>
#include <QtTypes>

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <format>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace hwio::sim {

SimLink::SimLink(SimAddress address, ISimLinkHandler& handler, LinkTiming timing)
    : m_address(std::move(address)), m_handler(&handler), m_timing(timing), m_socket(this),
      m_timer(this) {
    m_socket.setReadBufferSize(readBufferSize);
    m_timer.setSingleShot(true);
    QObject::connect(&m_socket, &QTcpSocket::connected, this, [this] { onConnected(); });
    QObject::connect(&m_socket, &QTcpSocket::readyRead, this, [this] { onReadyRead(); });
    QObject::connect(&m_socket, &QAbstractSocket::errorOccurred, this,
                     [this](QAbstractSocket::SocketError) { onSocketError(); });
    QObject::connect(&m_socket, &QAbstractSocket::disconnected, this, [this] { onSocketError(); });
    QObject::connect(&m_timer, &QTimer::timeout, this, [this] { onTimeout(); });
}

SimLink::~SimLink() { close(); }

void SimLink::open() {
    close();
    m_decoder.reset();
    m_state = State::Connecting;
    m_timer.start(m_timing.connectTimeout);
    m_socket.connectToHost(QString::fromStdString(m_address.host), m_address.port);
}

void SimLink::close() {
    m_state = State::Idle; // first: abort() may emit disconnected synchronously
    m_timer.stop();
    m_socket.abort();
    m_decoder.reset();
}

void SimLink::onConnected() {
    if (m_state != State::Connecting) {
        return;
    }
    m_state = State::Hello;
    m_timer.start(m_timing.helloTimeout);
}

void SimLink::onTimeout() {
    if (m_state == State::Connecting) {
        fail(makeError(ErrorCode::SimConnectFailed,
                       std::format("{}: no connection within {} ms", m_address.text(),
                                   m_timing.connectTimeout.count())));
    } else if (m_state == State::Hello) {
        fail(makeError(ErrorCode::SimConnectFailed,
                       std::format("{}: no hello within {} ms", m_address.text(),
                                   m_timing.helloTimeout.count())));
    }
}

void SimLink::onSocketError() {
    if (m_state == State::Idle) {
        return;
    }
    const std::string reason = m_socket.errorString().toStdString();
    const ErrorCode code =
        m_state == State::Ready ? ErrorCode::SimDisconnected : ErrorCode::SimConnectFailed;
    fail(makeError(code, std::format("{}: {}", m_address.text(), reason)));
}

void SimLink::fail(Error error) {
    if (m_state == State::Idle) {
        return;
    }
    close();
    m_handler->onDown(std::move(error));
}

void SimLink::onReadyRead() {
    constexpr std::size_t chunkSize = 4096;
    std::array<char, chunkSize> chunk{};
    while (m_state != State::Idle && m_socket.bytesAvailable() > 0) {
        const qint64 read = m_socket.read(chunk.data(), static_cast<qint64>(chunk.size()));
        if (read <= 0) {
            return;
        }
        auto frames =
            m_decoder.feed(std::as_bytes(std::span(chunk).first(static_cast<std::size_t>(read))));
        if (!frames) {
            fail(std::move(frames).error());
            return;
        }
        for (const Frame& frame : *frames) {
            if (m_state == State::Idle) {
                return; // the handler closed the link
            }
            const auto data = std::as_bytes(std::span(frame.data));
            if (m_state == State::Hello) {
                if (frame.kind != static_cast<std::uint8_t>(FrameKind::Hello)) {
                    fail(makeError(ErrorCode::SimProtocolMismatch,
                                   std::format("{}: frame kind {} before the hello",
                                               m_address.text(), static_cast<int>(frame.kind))));
                    return;
                }
                const Hello hello = parseHello(frame.data);
                if (hello.protocol != protocolVersion) {
                    fail(makeError(ErrorCode::SimProtocolMismatch,
                                   std::format("{}: protocol \"{}\" (expected {})",
                                               m_address.text(), hello.protocol, protocolVersion)));
                    return;
                }
                m_timer.stop();
                m_state = State::Ready;
                m_handler->onReady(hello);
                continue;
            }
            switch (frame.kind) {
            case static_cast<std::uint8_t>(FrameKind::Terminal):
                m_handler->onTerminal(data);
                break;
            case static_cast<std::uint8_t>(FrameKind::Log):
                m_handler->onLog(data);
                break;
            default:
                break; // ADR-0208: unknown kinds (and a repeated hello) are ignored
            }
        }
    }
}

Status SimLink::write(std::string_view bytes) {
    if (m_state != State::Ready) {
        return std::unexpected(
            makeError(ErrorCode::TargetNotConnected,
                      std::format("{}: the simulator is not connected", m_address.text())));
    }
    if (static_cast<std::size_t>(m_socket.bytesToWrite()) + bytes.size() > maxPendingTx) {
        return std::unexpected(makeError(
            ErrorCode::InternalQueueFull,
            std::format("{} bytes wait to be written to the simulator", m_socket.bytesToWrite())));
    }
    const qint64 written = m_socket.write(bytes.data(), static_cast<qint64>(bytes.size()));
    if (std::cmp_not_equal(written, bytes.size())) {
        return std::unexpected(makeError(ErrorCode::SimDisconnected,
                                         std::format("{}: write failed: {}", m_address.text(),
                                                     m_socket.errorString().toStdString())));
    }
    return {};
}

Status SimLink::sendTerminal(std::string_view data) { return write(encodeTerminal(data)); }

Status SimLink::sendReset() {
    auto frame = encodeFrame(FrameKind::Reset, {});
    if (!frame) {
        return std::unexpected(std::move(frame).error());
    }
    return write(*frame);
}

} // namespace hwio::sim
