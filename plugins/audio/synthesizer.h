#pragma once

#include <QJsonObject>
#include <expected>
#include <vector>

struct SoundBank {
    using Clip = std::vector<qint16>;
    struct Score {
        struct Event {
            int frame;
            quint8 sample;
        };

        std::vector<Clip> samples;
        std::vector<Event> events;
        int loopFrames = 0;
    } background;

    std::vector<Clip> clicks;
    std::vector<Clip> tones;
    std::vector<quint8> sequence;
    Clip zero;
    Clip chord;
};

// Synthesize once at the output device's rate. Each clip is mono, even for stereo output.
[[nodiscard]] std::expected<SoundBank, QString> synthesize(QJsonObject settings, int sampleRate);
