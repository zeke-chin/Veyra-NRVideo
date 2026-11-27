// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Live translation provider that streams Veyra's rendered audio to a Hy-SimulMT service on
// the LAN and receives incremental English source and Chinese translation. Contract:
// docs/HY_SIMULMT_LIVE_TRANSLATION_PLAN_2026-11-28.md. Runs on the UI thread with
// asynchronous sockets: the audio and render threads only fill AudioTap's ring.
#include "AsrAudioTap.h"
#include "SimulWebSocket.h"

#include <QElapsedTimer>
#include <QTimer>
#include <QUrl>
#include <deque>
#include <memory>
#include <vector>

namespace veyra::ui {
class HySimulMT final : public QObject {
    Q_OBJECT
public:
    HySimulMT();
    ~HySimulMT() override;
    void setEnabled(bool enabled);
    void setUrl(const QUrl& url);
    // Playing, or a seek, source change, resume, capture drop or PTS break (discontinuity).
    void setPlayback(bool active, bool discontinuity);
    QString status() const { return status_; }
    bool connected() const { return state_ == State::Streaming; }
    double averageLatencyMs() const;
    int rebuilds() const { return rebuilds_; }

signals:
    void changed();
    // Incremental output of one chunk/flush. `sourceFull` is set when the server replaced
    // this session's source text so far. `latencyMs` < 0 when the chunk has no audio time.
    void output(const QString& text, const QString& source, const QString& sourceFull, bool hasSourceFull,
                qint64 latencyMs);
    // A new server session begins; text from now on is not a continuation.
    void sessionRestarted();

private:
    enum class State { Off, Connecting, Streaming, Backoff, Waiting };
    void tick();
    void start();
    void endSession(bool cancel);
    void rebuild(const char* reason);
    void failed(const QString& reason);
    void receive(const QByteArray& message);
    void pumpAudio(qint64 now);
    void flushFrames();
    void setStatus(QString value);
    void attachTap();
    void detachTap();

    QUrl url_;
    std::unique_ptr<SimulWebSocket> socket_;
    std::shared_ptr<asr::AudioTap> tap_;
    asr::Resampler resampler_;
    std::vector<float> samples_, pending_;
    QTimer timer_;
    QElapsedTimer clock_;
    QString status_;
    State state_ = State::Off;
    bool enabled_ = false, active_ = false, ready_ = false;
    qint64 sessionStartedAt_ = 0, retryAt_ = 0, lastAudioAt_ = 0, laggingSince_ = -1, lastSummaryAt_ = 0;
    int64_t originUs_ = -1, lastAudioEndUs_ = 0;
    const void* renderer_ = nullptr;
    sink::AudioFormat format_;
    qint64 sentSamples_ = 0, latestEndMs_ = 0;
    int backoffStep_ = 0, rebuilds_ = 0;
    unsigned drops_ = 0, emits_ = 0, waits_ = 0;
    std::deque<qint64> latencies_;
};
}
