// SPDX-License-Identifier: GPL-3.0-only
#include "HySimulMT.h"
#include "AsrModels.h"
#include "veyra/Log.h"

#include <QJsonDocument>
#include <QJsonObject>
#include <algorithm>
#include <array>
#include <cstdlib>
#include <format>
#include <numeric>

namespace veyra::ui {
namespace {
constexpr qsizetype frameSamples = asr::sampleRate / 10;       // 100 ms, 6400 bytes as f32le
constexpr qint64 maxPendingBytes = 256 * 1024;                 // about 4 s of audio not yet sent
constexpr qint64 lagLimitMs = 5000, lagSustainMs = 1000;
constexpr qint64 readyTimeoutMs = 10000;
constexpr qint64 noAudioMs = 2000;
constexpr int64_t gapUs = 150000;                              // same threshold as LiveAsr
constexpr int64_t staleAudioUs = 2000000;
constexpr size_t latencyWindow = 10;
constexpr std::array<qint64, 3> backoffMs{1000, 2000, 5000};
}

HySimulMT::HySimulMT() {
    clock_.start();
    timer_.setInterval(20);
    connect(&timer_, &QTimer::timeout, this, &HySimulMT::tick);
}

HySimulMT::~HySimulMT() {
    timer_.stop();
    endSession(true);
}

double HySimulMT::averageLatencyMs() const {
    if (latencies_.empty()) return 0.0;
    return double(std::accumulate(latencies_.begin(), latencies_.end(), qint64{0})) / double(latencies_.size());
}

void HySimulMT::setStatus(QString value) {
    if (status_ == value) return;
    status_ = std::move(value);
    emit changed();
}

void HySimulMT::setEnabled(bool enabled) {
    if (enabled_ == enabled) return;
    enabled_ = enabled;
    backoffStep_ = 0;
    if (enabled_) {
        state_ = State::Waiting;
        rebuilds_ = 0;
        latencies_.clear();
        lastSummaryAt_ = clock_.elapsed();
        timer_.start();
        tick();
    } else {
        timer_.stop();
        // Turning translation off hides the captions, so the rest of the session is not
        // needed: cancel instead of waiting for eof/done.
        endSession(true);
        state_ = State::Off;
        setStatus({});
    }
    emit changed();
}

void HySimulMT::setUrl(const QUrl& url) {
    if (url_ == url) return;
    url_ = url;
    if (!enabled_) return;
    endSession(true);
    state_ = State::Waiting;
    backoffStep_ = 0;
    tick();
}

void HySimulMT::setPlayback(bool active, bool discontinuity) {
    if (active_ == active && !discontinuity) return;
    active_ = active;
    if (!enabled_) return;
    if (state_ == State::Connecting || state_ == State::Streaming) {
        if (active_) rebuild("discontinuity");
        else {
            endSession(true);
            state_ = State::Waiting;
        }
    }
}

void HySimulMT::attachTap() {
    if (tap_) return;
    tap_ = std::make_shared<asr::AudioTap>();
    sink::addRecordingAudioSink(tap_);
    log::info("hy-simulmt-audio", "tap attached");
}

void HySimulMT::detachTap() {
    if (!tap_) return;
    sink::removeRecordingAudioSink(tap_.get());
    drops_ += tap_->takeDrops();
    tap_.reset();
}

void HySimulMT::start() {
    endSession(false);
    sentSamples_ = latestEndMs_ = 0;
    originUs_ = -1;
    lastAudioEndUs_ = 0;
    renderer_ = nullptr;
    pending_.clear();
    resampler_.reset();
    laggingSince_ = -1;
    ready_ = false;
    sessionStartedAt_ = clock_.elapsed();
    state_ = State::Connecting;
    socket_ = std::make_unique<SimulWebSocket>();
    auto* socket = socket_.get();
    connect(socket, &SimulWebSocket::opened, this, [this, socket] {
        if (socket != socket_.get()) return;
        const QJsonObject config{{"direction", "en-zh"}, {"model_type", "source_target"},
                                 {"input_format", "f32le"}, {"input_sample_rate", asr::sampleRate},
                                 {"input_channels", 1}};
        socket->sendText(QJsonDocument(config).toJson(QJsonDocument::Compact));
    });
    connect(socket, &SimulWebSocket::textMessage, this, [this, socket](const QByteArray& message) {
        if (socket == socket_.get()) receive(message);
    });
    connect(socket, &SimulWebSocket::closed, this, [this, socket](const QString& reason) {
        if (socket == socket_.get()) failed(reason);
    });
    setStatus(tr("正在连接同传服务…"));
    log::info("hy-simulmt", std::format("connect url={}", url_.toString().toStdString()));
    socket->open(url_);
}

void HySimulMT::endSession(bool cancel) {
    detachTap();
    ready_ = false;
    if (!socket_) return;
    auto* socket = socket_.release();
    socket->disconnect(this);
    socket->shutdown(cancel ? QByteArrayLiteral("{\"cancel\":true}") : QByteArray{});
    // This can run inside one of the socket's own signals.
    socket->deleteLater();
}

void HySimulMT::rebuild(const char* reason) {
    ++rebuilds_;
    log::info("hy-simulmt", std::format("rebuild reason={} sentMs={} latestEndMs={}", reason,
        sentSamples_ * 1000 / asr::sampleRate, latestEndMs_));
    endSession(true);
    emit sessionRestarted();
    state_ = State::Waiting;
    if (enabled_ && active_) start();
    emit changed();
}

void HySimulMT::failed(const QString& reason) {
    endSession(false);
    const auto delay = backoffMs[size_t(std::min<int>(backoffStep_, int(backoffMs.size()) - 1))];
    ++backoffStep_;
    state_ = State::Backoff;
    retryAt_ = clock_.elapsed() + delay;
    log::warn("hy-simulmt", std::format("session failed reason={} retryMs={}", reason.toStdString(), delay));
    emit sessionRestarted();
    setStatus(tr("同传服务：%1（%2 秒后重连）").arg(reason).arg(delay / 1000));
}

void HySimulMT::receive(const QByteArray& message) {
    const auto event = QJsonDocument::fromJson(message).object();
    const auto type = event.value("event").toString();
    if (type == QLatin1String("ready")) {
        if (state_ != State::Connecting) return;
        ready_ = true;
        state_ = State::Streaming;
        backoffStep_ = 0;
        lastAudioAt_ = clock_.elapsed();
        log::info("hy-simulmt", std::format("ready chunkMs={} firstChunkMs={} sourceText={}",
            event.value("chunk_ms").toInt(), event.value("first_chunk_ms").toInt(),
            event.value("source_text_enabled").toBool()));
        attachTap();
        setStatus(tr("已连接同传服务"));
        return;
    }
    if (type == QLatin1String("error")) {
        failed(event.value("detail").toString().left(200));
        return;
    }
    if (type == QLatin1String("done")) {
        endSession(false);
        state_ = State::Waiting;
        return;
    }
    if (type != QLatin1String("chunk") && type != QLatin1String("flush")) return;
    if (!ready_) return;
    const auto endMs = event.value("end_ms").toInteger(-1);
    if (endMs > latestEndMs_) latestEndMs_ = endMs;
    const auto text = event.value("text").toString();
    const auto source = event.value("source_text").toString();
    const bool hasFull = event.contains("source_text_full");
    const auto full = hasFull ? event.value("source_text_full").toString() : QString{};
    if (event.value("action").toString() == QLatin1String("EMIT")) ++emits_;
    else ++waits_;
    qint64 latencyMs = -1;
    if (originUs_ >= 0 && endMs >= 0) {
        latencyMs = (sink::recordingClockUs() - (originUs_ + endMs * 1000)) / 1000;
        if (!text.isEmpty()) {
            latencies_.push_back(latencyMs);
            while (latencies_.size() > latencyWindow) latencies_.pop_front();
            emit changed();
        }
    }
    if (!text.isEmpty() || !source.isEmpty() || hasFull) emit output(text, source, full, hasFull, latencyMs);
}

void HySimulMT::flushFrames() {
    while (socket_ && pending_.size() >= size_t(frameSamples)) {
        if (!socket_->sendBinary(reinterpret_cast<const char*>(pending_.data()), frameSamples * qsizetype(sizeof(float))))
            return; // closed() follows
        sentSamples_ += frameSamples;
        pending_.erase(pending_.begin(), pending_.begin() + frameSamples);
    }
    // The socket's write buffer is the send queue. Dropping the oldest audio would break
    // the sample count the server times chunks by, so an overflow starts a new session.
    if (socket_ && socket_->pendingBytes() > maxPendingBytes) rebuild("send-queue");
}

void HySimulMT::pumpAudio(qint64 now) {
    if (!tap_) return;
    if (const auto lost = tap_->takeDrops()) {
        drops_ += lost;
        rebuild("tap-drop");
        return;
    }
    asr::AudioTap::Block block;
    for (int i = 0; i < 64 && tap_ && tap_->pop(block); ++i) {
        const auto clockUs = sink::recordingClockUs();
        if (clockUs - block.playoutUs > staleAudioUs) { rebuild("stale-audio"); return; }
        if (renderer_ && renderer_ != block.renderer) { rebuild("renderer-change"); return; }
        if (lastAudioEndUs_ && std::abs(block.playoutUs - lastAudioEndUs_) > gapUs) { rebuild("audio-gap"); return; }
        if (!renderer_ || block.format != format_)
            log::info("hy-simulmt-audio", std::format("pcm channels={} layout=0x{:x} queuedMs={}",
                block.format.channels, block.format.mask, (block.playoutUs - clockUs) / 1000));
        renderer_ = block.renderer;
        format_ = block.format;
        lastAudioEndUs_ = block.playoutUs + int64_t(block.frames) * 1000000 / asr::inputRate;
        lastAudioAt_ = now;
        if (!resampler_.convert(block, samples_)) { rebuild("resample"); return; }
        if (samples_.empty()) continue;
        if (originUs_ < 0) originUs_ = block.playoutUs;
        pending_.insert(pending_.end(), samples_.begin(), samples_.end());
    }
    flushFrames();
    if (state_ != State::Streaming) return;

    // Falling behind: the server answers for audio more than lagLimitMs older than what was sent.
    const qint64 sentMs = sentSamples_ * 1000 / asr::sampleRate;
    if (sentMs - latestEndMs_ > lagLimitMs) {
        if (laggingSince_ < 0) laggingSince_ = now;
        else if (now - laggingSince_ >= lagSustainMs) { rebuild("lagging"); return; }
    } else {
        laggingSince_ = -1;
    }
    setStatus(now - lastAudioAt_ > noAudioMs ? tr("已连接同传服务 · 当前片源没有 PCM 音频")
                                             : tr("同传中"));
}

void HySimulMT::tick() {
    if (!enabled_) return;
    const auto now = clock_.elapsed();
    if (now - lastSummaryAt_ >= 10000) {
        lastSummaryAt_ = now;
        if (emits_ || waits_ || drops_)
            log::info("hy-simulmt", std::format("emits={} waits={} avgLatencyMs={:.0f} rebuilds={} tapDrops={}",
                emits_, waits_, averageLatencyMs(), rebuilds_, drops_));
        emits_ = waits_ = drops_ = 0;
    }
    switch (state_) {
    case State::Off: return;
    case State::Waiting:
        if (active_) start();
        else setStatus(tr("播放或连接片源后开始翻译"));
        return;
    case State::Backoff:
        if (active_ && now >= retryAt_) start();
        return;
    case State::Connecting:
        if (now - sessionStartedAt_ > readyTimeoutMs) failed(tr("连接超时"));
        return;
    case State::Streaming:
        pumpAudio(now);
        return;
    }
}
}
