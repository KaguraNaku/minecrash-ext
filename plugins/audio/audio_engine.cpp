#include "app/music_engine.h"
#include "synthesizer.h"
#include <QAudioDevice>
#include <QAudioFormat>
#include <QAudioSink>
#include <QDebug>
#include <QIODevice>
#include <QMediaDevices>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <inplace_vector>
#include <memory>
#include <span>
#include <utility>

namespace {
QAudioFormat outputFormat(const QAudioDevice& device) {
    QAudioFormat format;
    for (int rate : {48000, 44100, device.preferredFormat().sampleRate()}) {
        if (rate < 16000 || rate > 96000)
            continue;
        format.setSampleRate(rate);
        for (int channels : {2, 1}) {
            format.setChannelCount(channels);
            for (auto type : {QAudioFormat::Int16, QAudioFormat::Float}) {
                format.setSampleFormat(type);
                if (device.isFormatSupported(format))
                    return format;
            }
        }
    }
    return {};
}

qint16 limitPeak(int mixed) {
    // Leave single notes unchanged and soften peaks when several attacks overlap.
    constexpr int knee = 24576;
    constexpr qint64 headroom = 32767 - knee;
    const int excess = std::abs(mixed) - knee;
    if (excess <= 0)
        return static_cast<qint16>(mixed);
    const int level = knee + headroom * excess / (headroom + excess);
    return static_cast<qint16>(mixed < 0 ? -level : level);
}

class Voices {
public:
    void play(std::span<const qint16> clip) {
        if (clip.empty())
            return;
        if (active_.size() < active_.capacity()) {
            active_.push_back(clip);
            return;
        }
        // Replace the shortest tail when this channel is full.
        *std::ranges::min_element(active_, {}, [](auto v) { return v.size(); }) = clip;
    }

    void clear() { active_.clear(); }

    size_t remaining() const {
        size_t longest = 0;
        for (auto voice : active_)
            longest = std::max(longest, voice.size());
        return longest;
    }

    int next() {
        int sample = 0;
        for (size_t i = 0; i < active_.size();) {
            auto& voice = active_[i];
            sample += voice.front();
            voice = voice.subspan(1);
            if (voice.empty()) {
                voice = active_.back();
                active_.pop_back();
            } else {
                ++i;
            }
        }
        return sample;
    }

private:
    std::inplace_vector<std::span<const qint16>, 8> active_;
};
} // namespace

class AudioEngine final : public QIODevice, public IMusicEngine {
    Q_OBJECT
    Q_PLUGIN_METADATA(IID MINECRASH_MUSIC_IID)
    Q_INTERFACES(IMusicEngine)

public:
    ~AudioEngine() override { stop(); }

    bool load(const QJsonObject& settings, QString& error) override {
        const auto device = QMediaDevices::defaultAudioOutput();
        if (device.isNull()) {
            error = "No audio output available";
            return false;
        }
        const auto format = outputFormat(device);
        if (!format.isValid()) {
            error = "No supported audio output format";
            return false;
        }
        auto bank = synthesize(settings, format.sampleRate());
        if (!bank) {
            error = "Invalid field: " + bank.error();
            return false;
        }

        stop();
        bank_ = std::move(*bank);
        format_ = format;
        if (!isOpen())
            open(QIODevice::ReadOnly | QIODevice::Unbuffered);
        sink_ = std::make_unique<QAudioSink>(device, format_);
        sink_->setBufferSize(format_.bytesForDuration(24000));
        connect(sink_.get(), &QAudioSink::stateChanged, this, [this](QAudio::State state) {
            if (state == QAudio::StoppedState && sink_->error() != QAudio::NoError) {
                effects_.clear();
                accompaniment_.clear();
                qWarning() << "Audio output stopped:" << sink_->error();
            }
        });
        if (!bank_.background.events.empty()) {
            sink_->start(this);
            if (sink_->state() == QAudio::StoppedState && sink_->error() != QAudio::NoError) {
                error = "Cannot start audio output";
                return false;
            }
        }
        return true;
    }

    void play(MusicEvent event) override {
        if (!sink_)
            return;
        const auto clip = selectClip(event);
        if (clip.empty())
            return;

        effects_.play(clip);
        if (sink_->state() == QAudio::StoppedState) {
            sink_->start(this);
            if (sink_->state() == QAudio::StoppedState)
                effects_.clear();
        } else if (bank_.background.events.empty()) {
            emit readyRead();
        }
    }

    void resetRound() override {
        // A board reset must not reset the output device underneath a playing song.
        if (bank_.background.events.empty()) {
            stop();
        } else {
            effects_.clear();
            step_ = 0;
        }
    }

    void stop() override {
        if (sink_ && sink_->state() != QAudio::StoppedState)
            sink_->reset();
        effects_.clear();
        accompaniment_.clear();
        step_ = 0;
        nextEvent_ = 0;
        frame_ = 0;
    }

    bool isSequential() const override { return true; }

    qint64 bytesAvailable() const override {
        // A looping score is a continuous stream. Offer a bounded window to Qt.
        const qint64 available = bank_.background.events.empty()
                                     ? qint64(effects_.remaining()) * format_.bytesPerFrame()
                                     : format_.bytesForDuration(100000);
        return QIODevice::bytesAvailable() + available;
    }

private:
    int nextSample() {
        const auto& score = bank_.background;
        if (score.events.empty())
            return effects_.next();

        while (nextEvent_ < score.events.size() && score.events[nextEvent_].frame == frame_) {
            const auto& note = score.events[nextEvent_++];
            accompaniment_.play(score.samples[note.sample]);
        }
        if (++frame_ == score.loopFrames) {
            // Let the final note decay naturally into the new verse.
            nextEvent_ = 0;
            frame_ = 0;
        }
        return effects_.next() + accompaniment_.next();
    }

    std::span<const qint16> selectClip(MusicEvent event) {
        if (!bank_.clicks.empty()) {
            const auto& clip = bank_.clicks[step_];
            step_ = (step_ + 1) % bank_.clicks.size();
            return clip;
        }

        // Each reveal action advances the same melody, including floods and chords.
        if (!bank_.sequence.empty() && event.kind != MusicEvent::Kind::Click) {
            const auto index = bank_.sequence[step_];
            step_ = (step_ + 1) % bank_.sequence.size();
            return bank_.tones[index];
        }
        switch (event.kind) {
        case MusicEvent::Kind::Number:
            if (event.number < 1 || event.number > bank_.tones.size())
                return {};
            return bank_.tones[event.number - 1];
        case MusicEvent::Kind::Zero:
            return bank_.zero;
        case MusicEvent::Kind::Chord:
            return bank_.chord;
        case MusicEvent::Kind::Click:
            return {};
        }
        return {};
    }

    qint64 readData(char* data, qint64 maxSize) override {
        const auto frameSize = format_.bytesPerFrame();
        const auto frames = std::min(maxSize, bytesAvailable()) / frameSize;
        for (qint64 i = 0; i < frames; ++i) {
            const auto sample = limitPeak(nextSample());
            if (format_.sampleFormat() == QAudioFormat::Int16) {
                std::memcpy(data, &sample, sizeof(sample));
            } else {
                const float value = sample / 32768.0f;
                std::memcpy(data, &value, sizeof(value));
            }
            if (format_.channelCount() == 2)
                std::memcpy(data + frameSize / 2, data, frameSize / 2);
            data += frameSize;
        }
        return frames * frameSize;
    }

    qint64 writeData(const char*, qint64) override { return -1; }

    SoundBank bank_;
    size_t step_ = 0;
    Voices effects_;
    Voices accompaniment_;
    size_t nextEvent_ = 0;
    int frame_ = 0;
    QAudioFormat format_;
    std::unique_ptr<QAudioSink> sink_;
};

#include "audio_engine.moc"
