#include "synthesizer.h"
#include <QJsonArray>
#include <algorithm>
#include <cmath>
#include <numbers>
#include <random>
#include <span>
#include <utility>

namespace {
enum class Instrument { Sine, Keyboard, Bell };
enum class Selection { ByNumber, Fixed, Sequence };

struct Cue {
    std::vector<double> notes;
    Instrument instrument;
    int durationMs;
    int attackMs;
    int releaseMs;
    int intervalMs;
    double gain;
};

// Scientific pitch notation, e.g. C4, F#4, Bb3. A4 is 440 Hz.
double frequency(const QString& pitch) {
    if (pitch.size() != 2 && pitch.size() != 3)
        return 0;
    const int key = pitch.front().toLatin1() - 'A';
    const int octave = pitch.back().toLatin1() - '0';
    if (key < 0 || key > 6 || octave < 0 || octave > 8)
        return 0;
    constexpr int semitones[]{9, 11, 0, 2, 4, 5, 7};
    int midi = (octave + 1) * 12 + semitones[key];
    if (pitch.size() == 3) {
        if (pitch[1] == '#')
            ++midi;
        else if (pitch[1] == 'b')
            --midi;
        else
            return 0;
    }
    return 440.0 * std::exp2((midi - 69) / 12.0);
}

std::expected<Cue, QString> parseTimbre(QJsonObject object) {
    Cue cue{};
    const auto instrument = object.take("instrument").toString();
    if (instrument == "sine")
        cue.instrument = Instrument::Sine;
    else if (instrument == "keyboard")
        cue.instrument = Instrument::Keyboard;
    else if (instrument == "bell")
        cue.instrument = Instrument::Bell;
    else
        return std::unexpected(QStringLiteral("instrument"));

    // Bound both synthesis work and memory for external themes.
    cue.durationMs = object.take("durationMs").toInt();
    cue.attackMs = object.take("attackMs").toInt();
    cue.releaseMs = object.take("releaseMs").toInt();
    if (cue.durationMs < 10 || cue.durationMs > 4000)
        return std::unexpected(QStringLiteral("durationMs"));
    if (cue.attackMs < 1 || cue.attackMs > cue.durationMs)
        return std::unexpected(QStringLiteral("attackMs"));
    if (cue.releaseMs < 1 || cue.releaseMs > cue.durationMs - cue.attackMs)
        return std::unexpected(QStringLiteral("releaseMs"));
    const auto gainDb = object.take("gainDb").toDouble(1);
    if (gainDb < -60 || gainDb > 0)
        return std::unexpected(QStringLiteral("gainDb"));
    cue.gain = std::pow(10.0, gainDb / 20.0);
    if (!object.isEmpty())
        return std::unexpected(object.constBegin().key());
    return cue;
}

std::expected<Cue, QString> parseCue(QJsonObject object, Selection selection, int rate) {
    const auto mode = object.take("selection").toString();
    if ((selection == Selection::ByNumber && mode != "byNumber") ||
        (selection == Selection::Fixed && mode != "fixed") ||
        (selection == Selection::Sequence && mode != "sequence"))
        return std::unexpected(QStringLiteral("selection"));
    const auto articulation = object.take("articulation").toString();
    if (articulation != "single" &&
        (selection != Selection::Fixed || (articulation != "chord" && articulation != "arpeggio")))
        return std::unexpected(QStringLiteral("articulation"));
    const auto notes = object.take("notes").toArray();
    const int maxNotes = selection == Selection::Sequence ? 256 : 8;
    if (notes.isEmpty() || notes.size() > maxNotes ||
        (selection == Selection::ByNumber && notes.size() != 8) ||
        (selection == Selection::Fixed && articulation == "single" && notes.size() != 1))
        return std::unexpected(QStringLiteral("notes"));
    const auto interval = articulation == "arpeggio" ? object.take("intervalMs").toInt() : 0;
    if (articulation == "arpeggio" && (interval < 1 || interval > 500))
        return std::unexpected(QStringLiteral("intervalMs"));
    auto cue = parseTimbre(object);
    if (!cue)
        return cue;
    cue->intervalMs = interval;
    cue->notes.reserve(notes.size());
    for (const auto& note : notes) {
        const auto hz = frequency(note.toString());
        if (hz <= 0 || hz >= rate * 0.5)
            return std::unexpected(QStringLiteral("notes[%1]").arg(cue->notes.size()));
        cue->notes.push_back(hz);
    }
    return cue;
}

double pitchedSample(Instrument instrument, double phase, double seconds, double hz, int rate) {
    // Bell partials are slightly inharmonic, with a bright, short-lived attack.
    struct Partial {
        double ratio, level, decay;
    };
    static constexpr Partial keyboard[]{
        {1, 1.0, 0.94},  {2, 0.55, 1.5},  {3, 0.29, 2.15}, {4, 0.155, 3.5},
        {5, 0.082, 4.8}, {6, 0.038, 6.5}, {7, 0.023, 9.0},
    };
    static constexpr Partial bell[]{
        {1, 1.0, 3.9},      {2.003, 0.27, 5.4}, {3.01, 0.08, 8.0},
        {4.08, 0.15, 11.0}, {5.43, 0.07, 17.0}, {6.79, 0.04, 24.0},
    };
    const auto partials = instrument == Instrument::Bell ? std::span<const Partial>(bell)
                                                         : std::span<const Partial>(keyboard);
    double sample = 0;
    for (const auto& [ratio, level, decay] : partials) {
        if (hz * ratio >= rate * 0.5)
            break;
        sample += level * std::exp(-decay * seconds) * std::sin(ratio * phase + 0.31 * (ratio - 1));
    }
    return sample;
}

SoundBank::Clip normalize(const std::vector<float>& mix, double gain) {
    float peak = 0;
    for (const auto sample : mix)
        peak = std::max(peak, std::abs(sample));
    SoundBank::Clip clip(mix.size());
    if (peak > 0) {
        const auto scale = 32767 * gain / peak;
        std::ranges::transform(mix, clip.begin(), [scale](float sample) {
            return static_cast<qint16>(std::lround(sample * scale));
        });
    }
    return clip;
}

SoundBank::Clip render(const Cue& cue, std::span<const double> notes, int rate) {
    const auto frames = [rate](int ms) { return ms * rate / 1000; };
    const int length = frames(cue.durationMs);
    const double attack = frames(cue.attackMs);
    const double release = frames(cue.releaseMs);
    const int gap = frames(cue.intervalMs);
    std::vector<float> mix(length + (notes.size() - 1) * gap);
    int start = 0;
    for (const auto hz : notes) {
        const double step = 2 * std::numbers::pi * hz / rate;
        for (int i = 0; i < length; ++i) {
            const double phase = i * step;
            const double sample =
                cue.instrument == Instrument::Sine
                    ? std::sin(phase) * std::exp(-11.0 * std::max(0.0, i - attack) / rate)
                    : pitchedSample(cue.instrument, phase, double(i) / rate, hz, rate);
            const auto envelope = std::min({1.0, i / attack, (length - 1 - i) / release});
            mix[start + i] += static_cast<float>(sample * envelope);
        }
        start += gap;
    }
    return normalize(mix, cue.gain);
}

std::expected<SoundBank, QString> renderSequence(const Cue& cue, int rate) {
    SoundBank bank;
    // Store each pitch once. A repeated note costs just one index in the melody.
    std::vector<double> pitches;
    for (const double hz : cue.notes) {
        const auto found = std::ranges::find(pitches, hz);
        const auto index = found - pitches.begin();
        if (found == pitches.end()) {
            if (pitches.size() >= 16)
                return std::unexpected(QStringLiteral("on.reveal.notes (maximum 16 pitches)"));
            pitches.push_back(hz);
        }
        bank.sequence.push_back(static_cast<quint8>(index));
    }
    for (const auto& hz : pitches)
        bank.tones.push_back(render(cue, {&hz, 1}, rate));
    return bank;
}

std::expected<SoundBank, QString> shaker(QJsonObject object, int rate) {
    if (object.take("instrument").toString() != "shaker")
        return std::unexpected(QStringLiteral("on.click.instrument"));
    const auto ms = object.take("durationMs").toInt();
    const auto gainDb = object.take("gainDb").toDouble(1);
    if (ms < 30 || ms > 250)
        return std::unexpected(QStringLiteral("on.click.durationMs"));
    if (gainDb < -60 || gainDb > 0)
        return std::unexpected(QStringLiteral("on.click.gainDb"));
    if (!object.isEmpty())
        return std::unexpected("on.click." + object.constBegin().key());

    // Two short clusters of grains. Remove the low end so the shaker leaves
    // the pitched instruments clear, even when the player clicks off the beat.
    const auto coefficient = [rate](double hz) {
        return 1.0 - std::exp(-2.0 * std::numbers::pi * hz / rate);
    };
    const double low = coefficient(2800);
    const double high = coefficient(std::min(9000.0, rate * 0.42));
    std::minstd_rand random(31);
    std::uniform_real_distribution<double> noise(-1, 1);
    SoundBank bank;
    for (int variation = 0; variation < 4; ++variation) {
        std::vector<float> wave(ms * rate / 1000);
        const double second = 0.42 + noise(random) * 0.065;
        double slow = 0;
        double fast = 0;
        for (size_t i = 0; i < wave.size(); ++i) {
            const double t = double(i) / (wave.size() - 1);
            const double grain = noise(random);
            fast += high * (grain - fast);
            slow += low * (grain - slow);
            const double a = (t - 0.16) / 0.11;
            const double b = (t - second) / 0.22;
            const double envelope = std::exp(-a * a) + 0.5 * std::exp(-b * b);
            const double fade = std::min({1.0, t * 16, (1 - t) * 8});
            wave[i] = static_cast<float>((fast - slow) * envelope * fade);
        }
        bank.clicks.push_back(normalize(wave, std::pow(10.0, gainDb / 20.0)));
    }
    return bank;
}

// Each bar contains [tick, pitch, ...] entries. Store only the start frame and
// sample index, so long loops and repeated chords do not duplicate PCM data.
std::expected<SoundBank::Score, QString> compileScore(QJsonObject object, int rate) {
    const int bpm = object.take("bpm").toInt();
    const int beats = object.take("beatsPerBar").toInt();
    const int ticks = object.take("ticksPerBeat").toInt();
    const auto tracks = object.take("tracks").toArray();
    if (bpm < 40 || bpm > 240)
        return std::unexpected(QStringLiteral("background.bpm"));
    if (beats < 1 || beats > 12)
        return std::unexpected(QStringLiteral("background.beatsPerBar"));
    if (ticks < 1 || ticks > 16)
        return std::unexpected(QStringLiteral("background.ticksPerBeat"));
    if (tracks.isEmpty() || tracks.size() > 4)
        return std::unexpected(QStringLiteral("background.tracks"));
    if (!object.isEmpty())
        return std::unexpected("background." + object.constBegin().key());

    const int ticksPerBar = beats * ticks;
    const auto frameAt = [=](int tick) {
        // Rounding each interval separately would cause cumulative timing drift.
        return int((qint64(tick) * rate * 60 + bpm * ticks / 2) / (bpm * ticks));
    };
    SoundBank::Score score;
    for (int i = 0; i < tracks.size(); ++i) {
        const auto path = QStringLiteral("background.tracks[%1].").arg(i);
        auto track = tracks.at(i).toObject();
        const auto bars = track.take("bars").toArray();
        if (bars.isEmpty() || bars.size() > 128)
            return std::unexpected(path + "bars");
        const int length = frameAt(int(bars.size()) * ticksPerBar);
        if (i && score.loopFrames != length)
            return std::unexpected(path + "bars (unequal track lengths)");
        score.loopFrames = length;
        const auto cue = parseTimbre(track);
        if (!cue)
            return std::unexpected(path + cue.error());

        std::vector<std::vector<double>> chords;
        const auto base = score.samples.size();
        for (int bar = 0; bar < bars.size(); ++bar) {
            const auto field = path + QStringLiteral("bars[%1]").arg(bar);
            if (!bars.at(bar).isArray())
                return std::unexpected(field);
            const auto entries = bars.at(bar).toArray();
            int previous = -1;
            for (const auto& value : entries) {
                const auto entry = value.toArray();
                if (entry.size() < 2 || entry.size() > 5 || score.events.size() >= 2048)
                    return std::unexpected(field);
                const int tick = entry.at(0).toInt(-1);
                if (tick <= previous || tick >= ticksPerBar)
                    return std::unexpected(field);
                previous = tick;
                std::vector<double> chord;
                for (int j = 1; j < entry.size(); ++j) {
                    const auto hz = frequency(entry.at(j).toString());
                    if (hz <= 0 || hz >= rate * 0.5)
                        return std::unexpected(field);
                    chord.push_back(hz);
                }
                const auto found = std::ranges::find(chords, chord);
                const auto index = base + (found - chords.begin());
                if (found == chords.end()) {
                    if (score.samples.size() >= 32)
                        return std::unexpected(path + "bars (too many unique sounds)");
                    score.samples.push_back(render(*cue, chord, rate));
                    chords.push_back(std::move(chord));
                }
                score.events.push_back(
                    {frameAt(bar * ticksPerBar + tick), static_cast<quint8>(index)});
            }
        }
    }
    if (score.events.empty())
        return std::unexpected(QStringLiteral("background.tracks (empty score)"));
    std::ranges::sort(score.events, {}, &SoundBank::Score::Event::frame);
    return score;
}

std::expected<SoundBank, QString> feedback(const QJsonObject& events, int sampleRate) {
    if (events.contains("click")) {
        if (events.size() != 1 || !events.value("click").isObject())
            return std::unexpected(QStringLiteral("on.click"));
        return shaker(events.value("click").toObject(), sampleRate);
    }
    if (events.contains("reveal")) {
        if (events.size() != 1 || !events.value("reveal").isObject())
            return std::unexpected(QStringLiteral("on.reveal"));
        const auto cue =
            parseCue(events.value("reveal").toObject(), Selection::Sequence, sampleRate);
        if (!cue)
            return std::unexpected("on.reveal." + cue.error());
        return renderSequence(*cue, sampleRate);
    }
    if (!events.contains("number"))
        return std::unexpected(QStringLiteral("on.number"));

    SoundBank bank;
    for (auto it = events.constBegin(); it != events.constEnd(); ++it) {
        const auto key = it.key();
        const auto path = "on." + key;
        const bool numbered = key == "number";
        if ((!numbered && key != "zero" && key != "chord") || !it.value().isObject())
            return std::unexpected(path);
        const auto selection = numbered ? Selection::ByNumber : Selection::Fixed;
        const auto cue = parseCue(it.value().toObject(), selection, sampleRate);
        if (!cue)
            return std::unexpected(path + '.' + cue.error());

        if (numbered) {
            for (const auto& hz : cue->notes)
                bank.tones.push_back(render(*cue, {&hz, 1}, sampleRate));
        } else {
            auto& clip = key == "zero" ? bank.zero : bank.chord;
            clip = render(*cue, cue->notes, sampleRate);
        }
    }
    return bank;
}
} // namespace

std::expected<SoundBank, QString> synthesize(QJsonObject settings, int sampleRate) {
    const auto events = settings.take("on");
    const auto background = settings.take("background");
    if (!settings.isEmpty())
        return std::unexpected(settings.constBegin().key());
    if (events.isUndefined() && background.isUndefined())
        return std::unexpected(QStringLiteral("on"));

    SoundBank bank;
    if (!events.isUndefined()) {
        auto effects = feedback(events.toObject(), sampleRate);
        if (!effects)
            return std::unexpected(effects.error());
        bank = std::move(*effects);
    }
    if (!background.isUndefined()) {
        auto score = compileScore(background.toObject(), sampleRate);
        if (!score)
            return std::unexpected(score.error());
        bank.background = std::move(*score);
    }
    return bank;
}
