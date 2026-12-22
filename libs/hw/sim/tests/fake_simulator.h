#pragma once

// A fake simulator console socket for the unit tests (plan/features/0029): a QTcpServer on
// 127.0.0.1 that accepts one client, sends frames and records the frames it receives.

#include "hwio/hw/sim/frame_codec.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QHostAddress>
#include <QPointer>
#include <QTcpServer>
#include <QTcpSocket>

#include <chrono>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace hwio::sim::testing {

// Runs the event loop until `done` or `timeout`.
inline bool waitFor(const std::function<bool()>& done,
                    std::chrono::milliseconds timeout = std::chrono::milliseconds(3000)) {
    QElapsedTimer timer;
    timer.start();
    while (!done()) {
        if (timer.elapsed() > timeout.count()) {
            return false;
        }
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
    }
    return true;
}

inline std::string rawFrame(char kind, std::string_view data) {
    std::string out;
    out.push_back(kind);
    out.push_back(static_cast<char>(data.size() & 0xFFU));
    out.push_back(static_cast<char>((data.size() >> 8U) & 0xFFU));
    out.append(data);
    return out;
}

class FakeSimulator {
public:
    explicit FakeSimulator(bool sendHello = true, std::string hello = "1 CHESTER FDK (simulator)")
        : m_sendHello(sendHello), m_hello(std::move(hello)) {
        m_server.listen(QHostAddress::LocalHost, 0);
        QObject::connect(&m_server, &QTcpServer::newConnection, &m_server, [this] {
            QTcpSocket* client = m_server.nextPendingConnection(); // child of the server
            if (client == nullptr) {
                return;
            }
            m_client = client;
            ++m_accepted;
            QObject::connect(client, &QTcpSocket::readyRead, client, [this, client] {
                const QByteArray data = client->readAll();
                auto frames = m_decoder.feed(std::as_bytes(
                    std::span(data.constData(), static_cast<std::size_t>(data.size()))));
                if (frames) {
                    m_received.insert(m_received.end(), frames->begin(), frames->end());
                }
            });
            if (m_sendHello) {
                send(rawFrame('H', m_hello));
            }
        });
    }

    [[nodiscard]] quint16 port() const { return m_server.serverPort(); }
    [[nodiscard]] int accepted() const { return m_accepted; }
    [[nodiscard]] const std::vector<Frame>& received() const { return m_received; }
    [[nodiscard]] std::string terminalReceived() const {
        std::string out;
        for (const Frame& frame : m_received) {
            if (frame.kind == 'T') {
                out += frame.data;
            }
        }
        return out;
    }
    [[nodiscard]] bool connected() const {
        return !m_client.isNull() && m_client->state() == QAbstractSocket::ConnectedState;
    }

    void send(const std::string& bytes) {
        if (!m_client.isNull()) {
            m_client->write(bytes.data(), static_cast<qint64>(bytes.size()));
            m_client->flush();
        }
    }
    void terminal(std::string_view text) { send(rawFrame('T', text)); }
    void log(std::string_view text) { send(rawFrame('L', text)); }
    void dropClient() {
        if (!m_client.isNull()) {
            m_client->disconnectFromHost();
            m_client->abort();
            m_decoder.reset();
        }
    }
    void stopListening() { m_server.close(); }

private:
    QTcpServer m_server;
    QPointer<QTcpSocket> m_client;
    FrameDecoder m_decoder;
    std::vector<Frame> m_received;
    bool m_sendHello;
    std::string m_hello;
    int m_accepted = 0;
};

} // namespace hwio::sim::testing
