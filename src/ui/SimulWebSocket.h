// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// A minimal ws:// client on QTcpSocket for the Hy-SimulMT LAN service. No TLS and no
// extensions: the service is plain WebSocket on a trusted network, and this keeps the
// package free of an extra Qt module. Everything is asynchronous on the owner's thread.
#include "SimulWsCodec.h"

#include <QByteArray>
#include <QObject>
#include <QPointer>
#include <QTcpSocket>
#include <QUrl>

namespace veyra::ui {
class SimulWebSocket final : public QObject {
    Q_OBJECT
public:
    explicit SimulWebSocket(QObject* parent = nullptr);
    ~SimulWebSocket() override;
    // Only ws:// with a host is accepted.
    static bool validUrl(const QUrl& url);
    void open(const QUrl& url);
    bool isOpen() const { return state_ == State::Open; }
    // Bytes the socket has not handed to the network yet (the send queue).
    qint64 pendingBytes() const { return socket_ ? socket_->bytesToWrite() : 0; }
    bool sendText(const QByteArray& utf8);
    bool sendBinary(const char* data, qsizetype size);
    // Sends `last` as a text message if open, then closes without emitting closed().
    // The socket finishes writing in the background and is deleted afterwards.
    void shutdown(const QByteArray& last = {});

signals:
    void opened();
    void textMessage(const QByteArray& utf8);
    void closed(const QString& reason);

private:
    enum class State { Idle, Connecting, Handshake, Open, Closed };
    void readHandshake();
    void readFrames();
    bool sendFrame(uint8_t opcode, const char* data, qsizetype size);
    void fail(const QString& reason);

    QPointer<QTcpSocket> socket_;
    State state_ = State::Idle;
    QByteArray key_, handshake_;
    QUrl url_;
    ws::FrameReader reader_;
};
}
