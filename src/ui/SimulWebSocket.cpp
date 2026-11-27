// SPDX-License-Identifier: GPL-3.0-only
#include "SimulWebSocket.h"

#include <QCryptographicHash>
#include <QNetworkProxy>
#include <QRandomGenerator>
#include <QTimer>
#include <array>

namespace veyra::ui {
namespace {
constexpr qsizetype maxHandshakeBytes = 16 * 1024;
constexpr qint64 shutdownGraceMs = 1500;

QByteArray acceptFor(const QByteArray& key) {
    return QCryptographicHash::hash(key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11", QCryptographicHash::Sha1)
        .toBase64();
}
}

SimulWebSocket::SimulWebSocket(QObject* parent) : QObject(parent) {}

SimulWebSocket::~SimulWebSocket() {
    if (socket_) {
        socket_->disconnect(this);
        socket_->abort();
        delete socket_.data();
    }
}

bool SimulWebSocket::validUrl(const QUrl& url) {
    return url.isValid() && url.scheme() == QLatin1String("ws") && !url.host().isEmpty() &&
        url.userInfo().isEmpty() && url.port(80) > 0;
}

void SimulWebSocket::open(const QUrl& url) {
    if (state_ != State::Idle) return;
    if (!validUrl(url)) { fail(QStringLiteral("invalid-url")); return; }
    url_ = url;
    auto* socket = new QTcpSocket(this);
    socket_ = socket;
    // A LAN service: a system or application proxy must not route it elsewhere.
    socket->setProxy(QNetworkProxy::NoProxy);
    connect(socket, &QTcpSocket::connected, this, [this] {
        socket_->setSocketOption(QAbstractSocket::LowDelayOption, 1);
        std::array<quint32, 4> random{};
        QRandomGenerator::system()->fillRange(random.data(), random.size());
        key_ = QByteArray(reinterpret_cast<const char*>(random.data()), 16).toBase64();
        auto path = url_.path(QUrl::FullyEncoded);
        if (path.isEmpty()) path = QStringLiteral("/");
        if (url_.hasQuery()) path += QStringLiteral("?") + url_.query(QUrl::FullyEncoded);
        auto host = url_.host(QUrl::FullyEncoded);
        if (host.contains(QLatin1Char(':'))) host = QStringLiteral("[") + host + QStringLiteral("]"); // IPv6 literal
        if (url_.port(80) != 80) host += QStringLiteral(":") + QString::number(url_.port());
        const QByteArray request = "GET " + path.toUtf8() + " HTTP/1.1\r\n"
            "Host: " + host.toUtf8() + "\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            "Sec-WebSocket-Key: " + key_ + "\r\n"
            "Sec-WebSocket-Version: 13\r\n\r\n";
        state_ = State::Handshake;
        if (socket_->write(request) != request.size()) fail(QStringLiteral("handshake-write"));
    });
    connect(socket, &QTcpSocket::readyRead, this, [this] {
        if (state_ == State::Handshake) readHandshake();
        else if (state_ == State::Open) readFrames();
    });
    connect(socket, &QTcpSocket::errorOccurred, this, [this, socket](QAbstractSocket::SocketError) {
        fail(socket->errorString());
    });
    connect(socket, &QTcpSocket::disconnected, this, [this] { fail(QStringLiteral("disconnected")); });
    state_ = State::Connecting;
    socket->connectToHost(url_.host(), quint16(url_.port(80)));
}

void SimulWebSocket::readHandshake() {
    handshake_ += socket_->readAll();
    const auto end = handshake_.indexOf("\r\n\r\n");
    if (end < 0) {
        if (handshake_.size() > maxHandshakeBytes) fail(QStringLiteral("handshake-size"));
        return;
    }
    const auto head = handshake_.first(end);
    const auto rest = handshake_.mid(end + 4);
    handshake_.clear();
    const auto lines = head.split('\n');
    const auto status = lines.value(0).trimmed();
    if (!status.startsWith("HTTP/1.1 101")) {
        fail(QStringLiteral("handshake-status: ") + QString::fromLatin1(status.left(80)));
        return;
    }
    QByteArray accept;
    bool upgrade = false;
    for (qsizetype i = 1; i < lines.size(); ++i) {
        const auto line = lines[i].trimmed();
        const auto colon = line.indexOf(':');
        if (colon <= 0) continue;
        const auto name = line.first(colon).trimmed().toLower();
        const auto value = line.mid(colon + 1).trimmed();
        if (name == "sec-websocket-accept") accept = value;
        else if (name == "upgrade") upgrade = value.toLower() == "websocket";
    }
    if (!upgrade || accept != acceptFor(key_)) { fail(QStringLiteral("handshake-accept")); return; }
    state_ = State::Open;
    reader_.reset();
    emit opened();
    if (state_ == State::Open && !rest.isEmpty()) {
        reader_.feed(std::string_view(rest.constData(), size_t(rest.size())));
        readFrames();
    }
}

void SimulWebSocket::readFrames() {
    if (!socket_) return;
    const auto bytes = socket_->readAll();
    if (!bytes.isEmpty()) reader_.feed(std::string_view(bytes.constData(), size_t(bytes.size())));
    ws::FrameReader::Message message;
    std::string error;
    while (state_ == State::Open) {
        const auto result = reader_.next(message, error);
        if (result == ws::FrameReader::Result::NeedMore) return;
        if (result == ws::FrameReader::Result::Error) { fail(QStringLiteral("frame: ") + QString::fromStdString(error)); return; }
        switch (message.opcode) {
        case ws::Text:
            emit textMessage(QByteArray(message.payload.data(), qsizetype(message.payload.size())));
            break;
        case ws::Ping:
            sendFrame(ws::Pong, message.payload.data(), qsizetype(message.payload.size()));
            break;
        case ws::Close: {
            QString reason = QStringLiteral("server-close");
            if (message.payload.size() >= 2) {
                const int code = (uint8_t(message.payload[0]) << 8) | uint8_t(message.payload[1]);
                reason += QStringLiteral(" %1").arg(code);
                if (message.payload.size() > 2)
                    reason += QStringLiteral(" ") + QString::fromUtf8(message.payload.data() + 2, qsizetype(message.payload.size() - 2)).left(120);
            }
            fail(reason);
            return;
        }
        default: break; // pong, binary (the service sends none)
        }
    }
}

bool SimulWebSocket::sendFrame(uint8_t opcode, const char* data, qsizetype size) {
    if (state_ != State::Open || !socket_) return false;
    const auto frame = ws::clientFrame(opcode, std::string_view(data, size_t(size)), QRandomGenerator::global()->generate());
    if (socket_->write(frame.data(), qint64(frame.size())) != qint64(frame.size())) {
        fail(QStringLiteral("write"));
        return false;
    }
    return true;
}

bool SimulWebSocket::sendText(const QByteArray& utf8) { return sendFrame(ws::Text, utf8.constData(), utf8.size()); }
bool SimulWebSocket::sendBinary(const char* data, qsizetype size) { return sendFrame(ws::Binary, data, size); }

void SimulWebSocket::shutdown(const QByteArray& last) {
    if (!socket_) { state_ = State::Closed; return; }
    QTcpSocket* socket = socket_.data();
    socket_.clear();
    socket->disconnect(this);
    if (state_ == State::Open) {
        if (!last.isEmpty()) {
            const auto text = ws::clientFrame(ws::Text, std::string_view(last.constData(), size_t(last.size())),
                                              QRandomGenerator::global()->generate());
            socket->write(text.data(), qint64(text.size()));
        }
        const char normal[2] = {char(0x03), char(0xE8)}; // 1000
        const auto close = ws::clientFrame(ws::Close, std::string_view(normal, 2), QRandomGenerator::global()->generate());
        socket->write(close.data(), qint64(close.size()));
    }
    state_ = State::Closed;
    // Let the last frames leave, but never keep the socket longer than the grace period.
    socket->setParent(nullptr);
    connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
    QTimer::singleShot(shutdownGraceMs, socket, [socket] { socket->abort(); socket->deleteLater(); });
    if (socket->state() == QAbstractSocket::ConnectedState) socket->disconnectFromHost();
    else { socket->abort(); socket->deleteLater(); }
}

void SimulWebSocket::fail(const QString& reason) {
    if (state_ == State::Closed) return;
    state_ = State::Closed;
    if (socket_) {
        QTcpSocket* socket = socket_.data();
        socket_.clear();
        socket->disconnect(this);
        socket->abort();
        socket->deleteLater();
    }
    emit closed(reason);
}
}
