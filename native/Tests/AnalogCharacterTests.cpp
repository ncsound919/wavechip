// ============================================================================
//  VectorChip â€” Analog character & stability tests
//  (native/Tests/AnalogCharacterTests.cpp)
//
//  Proves the analog character layer actually behaves like the mechanisms it
//  models instead of being a single tanh():
//
//    1. Component tolerance â€” deterministic per seed, matched at drift 0,
//       different personalities across seeds, bit-identical replay.
//    2. Power-supply sag â€” a loud voice pulls the rail down and it recovers,
//       feeding pitch / cutoff / gain.
//    3. Exponential VCA â€” the dB law (-60 dB at CV 0, 0 dB at CV 1), monotonic,
//       and a linear attack CV ramp into the VCA.
//    4. Output stage â€” bounded to the +/-1 rails, DC blocked, LF core weight.
//    5. Ladder + voice stability at 44.1 / 48 / 96 / 192 kHz.
//    6. A 10 s finite soak through the whole voice + master chain.
//
//  Build with the CMake test target (this file only registers JUCE unit
//  tests, no main), or standalone (one command, backslash-continued):
//
//    g++ -std=c++20 -O2 -DANALOG_CHARACTER_STANDALONE
//        -I native/DSP -I native/include
//        -o "$env:TEMP\analog_character.exe"
//        native/Tests/AnalogCharacterTests.cpp
//        native/DSP/WavetableVoice.cpp native/DSP/Wavetable.cpp native/DSP/FxRack.cpp
//
// ============================================================================

#include "../DSP/AnalogCore.hpp"
#include "../DSP/Parameters.h"
#include "../DSP/WavetableVoice.h"
#include "../DSP/ChipCore.h"
#include "../DSP/FxRack.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

namespace {

// ---------------------------------------------------------------------------
//  Tiny check helper: each test function returns its own failure count so the
//  same bodies can run under JUCE or in the standalone main().
// ---------------------------------------------------------------------------
struct Check {
    int failures = 0;
    void operator()(bool ok, const char* what) {
        if (!ok) {
            ++failures;
            std::printf("    FAIL: %s\n", what);
        }
    }
};

std::vector<float> sineTable(int partial = 1) {
    std::vector<float> table(2048);
    const double twoPi = 6.28318530717958647692;
    for (int i = 0; i < 2048; ++i)
        table[static_cast<std::size_t>(i)] =
            static_cast<float>(std::sin(twoPi * partial * i / 2048.0));
    return table;
}

std::vector<float> sawTable() {
    std::vector<float> table(2048);
    for (int i = 0; i < 2048; ++i)
        table[static_cast<std::size_t>(i)] = -1.0f + 2.0f * static_cast<float>(i) / 2048.0f;
    return table;
}

void configureVoice(VectorWaves::WavetableVoice& voice, double sr, float drift,
                    float seed = 4242.0f) {
    voice.prepare(sr);
    const auto table = sawTable();
    voice.loadTable(table.data(), static_cast<int>(sr));

    for (int id = 0; id < 12; ++id)
        voice.setParam(id, VectorWaves::kParamTable[static_cast<std::size_t>(id)].defaultVal);

    voice.setParam(VectorWaves::kDriftAmount, drift);
    voice.setParam(VectorWaves::kDriftSeed, seed);
    voice.setParam(VectorWaves::kFilterCutoffHz, 12000.0f);
    voice.setParam(VectorWaves::kAttackSeconds, 0.005f);
    voice.setParam(VectorWaves::kSustainLevel, 1.0f);
}

struct PeakStats {
    bool finite = true;
    float peakL = 0.0f;
    float peakR = 0.0f;
};

PeakStats renderVoice(VectorWaves::WavetableVoice& voice, int note, float velocity,
                      int numSamples, int blockSize) {
    std::vector<float> l(static_cast<std::size_t>(blockSize), 0.0f);
    std::vector<float> r(static_cast<std::size_t>(blockSize), 0.0f);

    PeakStats stats;
    voice.noteOn(note, velocity);

    for (int done = 0; done < numSamples; done += blockSize) {
        std::fill(l.begin(), l.end(), 0.0f);
        std::fill(r.begin(), r.end(), 0.0f);
        voice.process(l.data(), r.data(), blockSize);

        for (int i = 0; i < blockSize; ++i) {
            const float sl = l[static_cast<std::size_t>(i)];
            const float sr = r[static_cast<std::size_t>(i)];
            if (!std::isfinite(sl) || !std::isfinite(sr)) stats.finite = false;
            stats.peakL = std::max(stats.peakL, std::abs(sl));
            stats.peakR = std::max(stats.peakR, std::abs(sr));
        }
    }
    return stats;
}

// ---------------------------------------------------------------------------
//  1. Component tolerance determinism
// ---------------------------------------------------------------------------
int testToleranceDeterminism() {
    Check check;

    const auto a = analog::Tolerance::forVoice(1234u, 0.8f);
    const auto b = analog::Tolerance::forVoice(1234u, 0.8f);
    check(a.pitchCents == b.pitchCents && a.cutoffPct == b.cutoffPct
          && a.levelPct == b.levelPct && a.envPct == b.envPct
          && a.resPct == b.resPct && a.panOffset == b.panOffset,
          "same seed must give a bit-identical tolerance personality");

    const auto d = analog::Tolerance::forVoice(1235u, 0.8f);
    check(a.pitchCents != d.pitchCents || a.cutoffPct != d.cutoffPct
          || a.levelPct != d.levelPct || a.envPct != d.envPct
          || a.resPct != d.resPct || a.panOffset != d.panOffset,
          "a different seed must give a different personality");

    const auto z = analog::Tolerance::forVoice(1234u, 0.0f);
    check(z.pitchCents == 0.0f && z.cutoffPct == 0.0f && z.levelPct == 1.0f
          && z.envPct == 1.0f && z.resPct == 1.0f && z.panOffset == 0.0f,
          "drift 0 must give a laboratory-matched instrument");

    // Full spread must stay inside a plausible real board's spread.
    bool boundsOk = true;
    for (uint32_t seed = 1; seed <= 256; ++seed) {
        const auto t = analog::Tolerance::forVoice(seed, 1.0f);
        boundsOk = boundsOk
            && std::abs(t.pitchCents) <= 32.0f
            && std::abs(t.cutoffPct) <= 0.20f
            && t.levelPct > 0.70f && t.levelPct < 1.30f
            && t.envPct > 0.50f && t.envPct < 1.50f
            && t.resPct > 0.50f && t.resPct < 1.50f
            && std::abs(t.panOffset) <= 0.25f;
    }
    check(boundsOk, "full drift spread must stay within a real unit-to-unit range");

    // Voice-level: same seed + same note => same personality, other seed => not.
    constexpr double sr = 48000.0;
    VectorWaves::WavetableVoice v1, v2, v3;
    configureVoice(v1, sr, 0.7f, 2000.0f);
    configureVoice(v2, sr, 0.7f, 2000.0f);
    configureVoice(v3, sr, 0.7f, 2001.0f);
    v1.noteOn(60, 0.8f);
    v2.noteOn(60, 0.8f);
    v3.noteOn(60, 0.8f);

    const auto& t1 = v1.tolerance();
    const auto& t2 = v2.tolerance();
    const auto& t3 = v3.tolerance();
    check(t1.pitchCents == t2.pitchCents && t1.cutoffPct == t2.cutoffPct
          && t1.resPct == t2.resPct && t1.panOffset == t2.panOffset,
          "same drift seed + note must give the same voice personality");
    check(t1.pitchCents != t3.pitchCents || t1.cutoffPct != t3.cutoffPct,
          "a different drift seed must give a different voice personality");

    // One physical board: the same instrument plays every note, so the
    // personality must not change with the note number.
    VectorWaves::WavetableVoice otherNote;
    configureVoice(otherNote, sr, 0.7f, 2000.0f);
    otherNote.noteOn(72, 0.8f);
    check(t1.pitchCents == otherNote.tolerance().pitchCents
          && t1.cutoffPct == otherNote.tolerance().cutoffPct,
          "the unit personality must be per voice, not per note");

    // Bit-identical replay of the whole analog chain.
    auto render = [&](float seed) {
        VectorWaves::WavetableVoice v;
        configureVoice(v, sr, 0.8f, seed);
        std::vector<float> l(2048, 0.0f), r(2048, 0.0f);
        v.noteOn(57, 0.9f);
        v.process(l.data(), r.data(), 2048);
        for (int i = 0; i < 16; ++i) {   // more blocks for drift to move
            std::fill(l.begin(), l.end(), 0.0f);
            std::fill(r.begin(), r.end(), 0.0f);
            v.process(l.data(), r.data(), 2048);
        }
        return l;
    };
    const auto runA = render(3131.0f);
    const auto runB = render(3131.0f);
    const auto runC = render(3132.0f);
    check(runA == runB, "the full analog voice must replay bit-identically for a fixed seed");
    check(runA != runC, "a different seed must render a different instrument");

    return check.failures;
}

// ---------------------------------------------------------------------------
//  2. Power-supply sag and recovery
// ---------------------------------------------------------------------------
int testPowerSupplySag() {
    Check check;

    analog::PowerSupply psu;
    psu.prepare(48000.0f);
    psu.reset();

    const float railIdle = psu.tick(0.0f);
    check(std::abs(railIdle - 1.0f) < 1.0e-6f, "idle rail must sit at nominal (1.0)");

    // Tick at the control-block rate the way the voice does (~750 ticks/s).
    for (int i = 0; i < 3000; ++i) psu.tick(1.0f);
    const float railLoaded = psu.rail;
    check(railLoaded < 0.96f, "a full program demand must sag the rail");
    check(railLoaded > 0.90f, "rail sag must stay realistic, not collapse");
    check(psu.pitchCents() < 0.0f, "sagging rail must pull pitch flat");
    check(psu.cutoffScale() < 1.0f, "sagging rail must darken the filter");
    check(psu.gainScale() < 1.0f, "sagging rail must compress the gain");

    // Recovery: reservoir caps recharge slowly.
    for (int i = 0; i < 40000; ++i) psu.tick(0.0f);
    check(psu.rail > 0.99f, "rail must recover after the demand stops");

    // Voice-level: a sounding note must actually be drawing down the rail and
    // the drift must be moving the filter cutoff (thermal offset).
    constexpr double sr = 48000.0;
    VectorWaves::WavetableVoice voice;
    configureVoice(voice, sr, 1.0f, 4242.0f);
    voice.setParam(VectorWaves::kFilterCutoffHz, 6000.0f);
    voice.noteOn(60, 1.0f);

    std::vector<float> l(512, 0.0f), r(512, 0.0f);
    float cutoffMin = 1.0e9f, cutoffMax = 0.0f;
    bool railSagged = false;
    for (int b = 0; b < 200; ++b) {
        std::fill(l.begin(), l.end(), 0.0f);
        std::fill(r.begin(), r.end(), 0.0f);
        voice.process(l.data(), r.data(), 512);
        railSagged = railSagged || voice.lastRail() < 0.995f;
        cutoffMin = std::min(cutoffMin, voice.lastCutoffHz());
        cutoffMax = std::max(cutoffMax, voice.lastCutoffHz());
    }
    check(railSagged, "a sounding voice must load the shared rail");
    check(cutoffMin > 10.0f && cutoffMax < 0.45f * static_cast<float>(sr),
          "voice cutoff must stay inside the filter's legal range");
    check(cutoffMax > cutoffMin * 1.001f,
          "drift must move the filter cutoff (thermal cutoff offset), not only pitch");

    // With drift = 0 the cutoff must be static (only the constant PSU trim).
    VectorWaves::WavetableVoice still;
    configureVoice(still, sr, 0.0f, 4242.0f);
    still.setParam(VectorWaves::kFilterCutoffHz, 6000.0f);
    still.noteOn(60, 1.0f);
    float stillMin = 1.0e9f, stillMax = 0.0f;
    for (int b = 0; b < 100; ++b) {
        std::fill(l.begin(), l.end(), 0.0f);
        std::fill(r.begin(), r.end(), 0.0f);
        still.process(l.data(), r.data(), 512);
        stillMin = std::min(stillMin, still.lastCutoffHz());
        stillMax = std::max(stillMax, still.lastCutoffHz());
    }
    const float stillRange = stillMax / std::max(1.0f, stillMin);
    const float driftRange = cutoffMax / std::max(1.0f, cutoffMin);
    check(stillRange < 1.035f,
          "matched units (drift 0) must not wander in cutoff beyond the supply trim");
    check(driftRange > 1.15f && driftRange > stillRange * 1.5f,
          "drift must move the cutoff far more than a matched unit does");

    return check.failures;
}

// ---------------------------------------------------------------------------
//  3. Exponential VCA law + linear attack CV ramp
// ---------------------------------------------------------------------------
int testVcaLaw() {
    Check check;

    analog::AnalogVca vca;
    vca.reset();

    const float g0  = vca.gain(0.0f);
    const float g05 = vca.gain(0.5f);
    const float g1  = vca.gain(1.0f);

    check(std::abs(g1 - 1.0f) < 1.0e-5f, "VCA must be at 0 dB with CV 1");
    const float db0 = 20.0f * std::log10(std::max(g0, 1.0e-12f));
    const float db05 = 20.0f * std::log10(std::max(g05, 1.0e-12f));
    check(std::abs(db0 + 60.0f) < 0.05f, "VCA must be -60 dB at CV 0");
    check(g0 < g05 && g05 < g1, "VCA law must be monotonic in CV");
    check(db05 < -7.0f && db05 > -8.0f &&
          std::abs(db05 + 7.5f) < 0.61f,
          "VCA must follow the exponential dB law at mid CV");

    // Finite off-isolation: a closed VCA still leaks a tiny amount.
    const float closed = vca.apply(1.0f, 0.0f, -94.0f);
    check(std::abs(closed) < 0.01f, "closed VCA must be heavily isolated");

    // Linear CV ramp into an exponential VCA: half way through the attack the
    // level must be ~-7.5 dB, not -6 dB as a linear gain would be.
    constexpr double sr = 48000.0;
    VectorWaves::WavetableVoice voice;
    voice.prepare(sr);
    const auto sine = sineTable();
    voice.loadTable(sine.data(), static_cast<int>(sr));
    for (int id = 0; id < 12; ++id)
        voice.setParam(id, VectorWaves::kParamTable[static_cast<std::size_t>(id)].defaultVal);
    voice.setParam(VectorWaves::kDriftAmount, 0.0f);
    voice.setParam(VectorWaves::kAttackSeconds, 0.1f);
    voice.setParam(VectorWaves::kSustainLevel, 1.0f);
    voice.setParam(VectorWaves::kFilterCutoffHz, 15000.0f);

    constexpr int total = 4800;   // 0.1 s
    std::vector<float> l(static_cast<std::size_t>(total), 0.0f);
    std::vector<float> r(static_cast<std::size_t>(total), 0.0f);
    voice.noteOn(69, 1.0f);
    voice.process(l.data(), r.data(), total);

    auto peakBetween = [&](int from, int to) {
        float p = 0.0f;
        for (int i = from; i < to; ++i)
            p = std::max(p, std::abs(l[static_cast<std::size_t>(i)]));
        return p;
    };
    const float earlyPeak = peakBetween(1200, 1400);   // ~25% of the ramp
    const float latePeak  = peakBetween(3600, 3800);   // ~75% of the ramp
    const float ratio = (latePeak > 1.0e-6f) ? earlyPeak / latePeak : 0.0f;
    check(ratio > 0.04f && ratio < 0.22f,
          "attack must be a linear CV ramp into the exponential VCA");

    return check.failures;
}

// ---------------------------------------------------------------------------
//  4. Output stage bounded to the rails, DC blocked, LF core weight
// ---------------------------------------------------------------------------
int testOutputStage() {
    Check check;

    analog::OutputStage stage;
    stage.prepare(48000.0f, 4.0f, 19000.0f);
    stage.setNoise(-101.0f, -117.0f);
    stage.noise.seed(0x51ED2701u);

    bool bounded = true;
    float peak = 0.0f;
    for (int i = 0; i < 48000; ++i) {
        const float t = static_cast<float>(i) / 48000.0f;
        const float x = 4.0f * std::sin(2.0f * analog::kPi * 55.0f * t)
                      + 2.0f * std::sin(2.0f * analog::kPi * 1300.0f * t);
        const float y = stage.process(x, 0.8f, 48000.0f);
        if (!std::isfinite(y) || std::abs(y) > 1.0f) bounded = false;
        peak = std::max(peak, std::abs(y));
    }
    check(bounded, "output stage must stay finite and inside the +/-1 rails");
    check(peak > 0.05f, "output stage must actually pass signal");

    // DC injected at the input must not survive the coupling cap.
    float dc = 0.0f;
    for (int i = 0; i < 48000; ++i)
        dc = stage.process(0.6f, 0.0f, 48000.0f);
    check(std::abs(dc) < 0.02f, "coupling cap must block standing DC");

    // A low frequency must gain more core character than a high one.
    auto rmsAt = [&](float hz) {
        analog::OutputStage s;
        s.prepare(48000.0f, 4.0f, 19000.0f);
        s.setNoise(-140.0f, -140.0f);
        s.noise.seed(7u);
        double acc = 0.0;
        for (int i = 0; i < 24000; ++i) {
            const float t = static_cast<float>(i) / 48000.0f;
            const float x = 0.35f * std::sin(2.0f * analog::kPi * hz * t);
            const float y = s.process(x, 0.7f, 48000.0f);
            if (i > 4800) acc += static_cast<double>(y) * y;
        }
        return std::sqrt(acc / 19200.0);
    };
    const double lf = rmsAt(55.0f);
    const double hf = rmsAt(4000.0f);
    check(lf > hf, "transformer core must add more weight at low frequency");

    // The whole master rack must stay inside the rails even when driven hard.
    VectorWaves::FxRack fx;
    fx.prepare(48000.0f);
    fx.setSaturation(1.0f);
    fx.setChorus(1.0f, 0.8f);
    fx.setDelay(1.0f, 1.0f);
    fx.setReverb(1.0f);

    std::vector<float> l(1024, 2.0f);
    std::vector<float> r(1024, -2.0f);
    bool rackBounded = true;
    for (int b = 0; b < 40; ++b) {
        std::fill(l.begin(), l.end(), 2.0f);
        std::fill(r.begin(), r.end(), -2.0f);
        fx.process(l.data(), r.data(), 1024, 1.0f, 1.0f, 1.0f);
        for (int i = 0; i < 1024; ++i) {
            if (!std::isfinite(l[static_cast<std::size_t>(i)])
                || std::abs(l[static_cast<std::size_t>(i)]) > 1.0f) rackBounded = false;
            if (!std::isfinite(r[static_cast<std::size_t>(i)])
                || std::abs(r[static_cast<std::size_t>(i)]) > 1.0f) rackBounded = false;
        }
    }
    check(rackBounded, "master chain must clip at the rails, never exceed +/-1");

    return check.failures;
}

// ---------------------------------------------------------------------------
//  5. Ladder + voice stability at every supported host rate
// ---------------------------------------------------------------------------
int testMultiRateStability() {
    Check check;

    const double rates[] = { 44100.0, 48000.0, 96000.0, 192000.0 };

    for (double sr : rates) {
        // A) Ladder at self-oscillation (the classic acid test): at a musical
        // cutoff, max resonance and max drive it must ring and stay bounded.
        analog::Ladder ladder;
        ladder.reset();
        ladder.set(1000.0f, 1.0f, 0.0f, static_cast<float>(sr));
        float ladderPeak = 0.0f;
        bool ladderFinite = true;
        for (int i = 0; i < static_cast<int>(sr * 0.5); ++i) {
            const float x = (i == 0) ? 1.0f : 0.0f;
            const float y = ladder.process(x);
            if (!std::isfinite(y)) ladderFinite = false;
            if (i > static_cast<int>(sr * 0.25))
                ladderPeak = std::max(ladderPeak, std::abs(y));
        }
        check(ladderFinite, "ladder must stay finite at self-oscillation");
        check(ladderPeak > 0.01f && ladderPeak < 2.0f,
              "ladder self-oscillation must ring but stay bounded");

        // B) Ladder driven hard at the top of its range: no runaway.
        analog::Ladder hot;
        hot.reset();
        hot.set(static_cast<float>(sr * 0.45), 1.0f, 1.0f, static_cast<float>(sr));
        float earlyPeak = 0.0f, latePeak = 0.0f;
        bool hotFinite = true;
        for (int i = 0; i < static_cast<int>(sr * 0.5); ++i) {
            const float x = 1.2f * std::sin(2.0f * analog::kPi * 220.0f
                                            * static_cast<float>(i) / static_cast<float>(sr));
            const float y = hot.process(x);
            if (!std::isfinite(y)) hotFinite = false;
            if (i < static_cast<int>(sr * 0.25)) earlyPeak = std::max(earlyPeak, std::abs(y));
            else                                 latePeak  = std::max(latePeak,  std::abs(y));
        }
        check(hotFinite, "driven ladder must stay finite");
        check(latePeak < std::max(2.0f, earlyPeak * 1.5f),
              "driven ladder must not ring up over time");

        // Full voice, drift at maximum, open and closed filter.
        for (float cutoff : { 20000.0f, 120.0f }) {
            VectorWaves::WavetableVoice voice;
            configureVoice(voice, sr, 1.0f, 777.0f);
            voice.setParam(VectorWaves::kFilterCutoffHz, cutoff);
            const auto stats = renderVoice(voice, 60, 1.0f,
                                           static_cast<int>(sr * 0.5), 256);
            check(stats.finite, "voice must stay finite at every sample rate");
            check(stats.peakL < 1.05f && stats.peakR < 1.05f,
                  "voice must be bounded by the output rails at every sample rate");
            check(stats.peakL > 1.0e-3f, "voice must still produce sound at every sample rate");
        }
    }

    return check.failures;
}

// ---------------------------------------------------------------------------
//  6. 10 second voice + master soak
// ---------------------------------------------------------------------------
int testTenSecondSoak() {
    Check check;

    constexpr double sr = 48000.0;
    constexpr int blockSize = 512;
    const int blocks = static_cast<int>(10.0 * sr / blockSize);

    VectorWaves::WavetableVoice voice;
    configureVoice(voice, sr, 1.0f, 4242.0f);

    VectorWaves::FxRack fx;
    fx.prepare(static_cast<float>(sr));
    fx.setSaturation(0.45f);
    fx.setChorus(0.4f, 0.35f);
    fx.setDelay(0.25f, 0.42f);
    fx.setReverb(0.32f);

    std::vector<float> l(static_cast<std::size_t>(blockSize), 0.0f);
    std::vector<float> r(static_cast<std::size_t>(blockSize), 0.0f);

    voice.noteOn(57, 0.9f);

    bool finite = true;
    float peak = 0.0f;
    for (int b = 0; b < blocks && finite; ++b) {
        std::fill(l.begin(), l.end(), 0.0f);
        std::fill(r.begin(), r.end(), 0.0f);

        // Rapid automation while playing: drift, cutoff, drive.
        if ((b % 97) == 0) {
            voice.setParam(VectorWaves::kFilterCutoffHz,
                           400.0f + 9000.0f * static_cast<float>((b / 97) % 8) / 7.0f);
            voice.setParam(VectorWaves::kDriftAmount,
                           static_cast<float>((b / 53) % 2));
        }
        if (b == blocks / 2)
            voice.noteOff();

        voice.process(l.data(), r.data(), blockSize);
        fx.process(l.data(), r.data(), blockSize, 0.4f, 0.8f, 0.8f);

        for (int i = 0; i < blockSize; ++i) {
            const float sl = l[static_cast<std::size_t>(i)];
            const float sr2 = r[static_cast<std::size_t>(i)];
            if (!std::isfinite(sl) || !std::isfinite(sr2)) finite = false;
            peak = std::max(peak, std::max(std::abs(sl), std::abs(sr2)));
        }
    }

    check(finite, "10 s soak must stay finite and denormal-free");
    check(peak > 1.0e-4f, "10 s soak must keep producing sound");
    check(peak <= 1.0f, "10 s soak must stay inside the output rails");

    return check.failures;
}

[[maybe_unused]] int testChipSlotPersonality() {
    Check check;

    auto render = [](float driftAmount) {
        VectorWaves::ChipCore core;
        core.prepare(48000.0);
        core.setParam(VectorWaves::kChipFamily, 1.0f);          // PSG: deterministic squares
        core.setParam(VectorWaves::kChipVariant, 0.0f);
        core.setParam(VectorWaves::kChipRackInstances, 4.0f);
        core.setParam(VectorWaves::kChipWavePulse, 1.0f);
        core.setParam(VectorWaves::kChipAuthenticTuning, 1.0f);
        core.setParam(VectorWaves::kDriftAmount, driftAmount);
        core.setParam(VectorWaves::kDriftSpread, 1.0f);
        core.setParam(VectorWaves::kChipAttack, 0.005f);
        core.setParam(VectorWaves::kChipSustain, 1.0f);
        core.noteOn(60, 0.9f);

        std::vector<float> l(48000, 0.0f), r(48000, 0.0f);
        core.process(l.data(), r.data(), static_cast<int>(l.size()));
        return l;
    };

    const auto matched  = render(0.0f);
    const auto matched2 = render(0.0f);
    const auto spread   = render(1.0f);
    const auto spread2  = render(1.0f);

    // Deterministic for a fixed configuration (same seed => same performance).
    bool matchedSame = true, spreadSame = true;
    for (std::size_t i = 0; i < matched.size(); ++i) {
        if (matched[i] != matched2[i]) matchedSame = false;
        if (spread[i] != spread2[i])   spreadSame = false;
    }
    check(matchedSame, "drift 0: a fixed configuration renders bit-identically");
    check(spreadSame,  "drift 1: a fixed configuration renders bit-identically");

    // Drift must actually change the rack: separate dies are not copies.
    double diff = 0.0;
    for (std::size_t i = 0; i < matched.size(); ++i)
        diff += std::fabs(static_cast<double>(spread[i]) - matched[i]);
    diff /= static_cast<double>(matched.size());
    check(diff > 1e-5, "drift 1: the rack differs from the matched rack");

    // Bounded and finite.
    bool finite = true;
    float peak = 0.0f;
    for (float x : spread) {
        if (!std::isfinite(x)) finite = false;
        peak = std::max(peak, std::fabs(x));
    }
    check(finite, "chip rack output is finite");
    // ChipCore is pre-master: the plugin's output stage owns the ±1 rails. The
    // rack itself only has to be bounded and audible.
    check(peak < 4.0f, "chip rack output is bounded (master stage owns the rails)");
    check(peak > 0.01f, "chip rack output is audible");

    return check.failures;
}

[[maybe_unused]] int runAll() {
    int failures = 0;
    std::printf("Analog character tests\n");
    int f = testToleranceDeterminism();
    std::printf("  tolerance determinism: %s\n", f == 0 ? "ok" : "see failures");
    failures += f; f = testPowerSupplySag();
    std::printf("  power-supply sag/recovery: %s\n", f == 0 ? "ok" : "see failures");
    failures += f; f = testVcaLaw();
    std::printf("  exponential VCA law: %s\n", f == 0 ? "ok" : "see failures");
    failures += f; f = testOutputStage();
    std::printf("  output stage rails/DC/LF: %s\n", f == 0 ? "ok" : "see failures");
    failures += f; f = testMultiRateStability();
    std::printf("  multi-rate stability: %s\n", f == 0 ? "ok" : "see failures");
    failures += f; f = testTenSecondSoak();
    std::printf("  ten second soak: %s\n", f == 0 ? "ok" : "see failures");
    failures += f;
    f = testChipSlotPersonality();
    std::printf("  chip rack slot personality: %s\n", f == 0 ? "ok" : "see failures");
    failures += f;
    return failures;
}

} // namespace

// ============================================================================
//  Standalone entry point
// ============================================================================
#ifdef ANALOG_CHARACTER_STANDALONE
int main() {
    const int failures = runAll();
    std::printf("\nAnalogCharacterTests: %s (%d failures)\n",
                failures == 0 ? "PASSED" : "FAILED", failures);
    return failures == 0 ? 0 : 1;
}
#endif

// ============================================================================
//  JUCE test registration (when built by native/CMakeLists.txt)
// ============================================================================
#ifndef ANALOG_CHARACTER_STANDALONE
#include <juce_core/juce_core.h>

class AnalogCharacterTest final : public juce::UnitTest {
public:
    AnalogCharacterTest() : juce::UnitTest("Analog â€” tolerance, sag, VCA, rails, soak") {}

    void runTest() override {
        beginTest("tolerance determinism");
        expect(testToleranceDeterminism() == 0, "component tolerance must be deterministic");

        beginTest("power-supply sag and recovery");
        expect(testPowerSupplySag() == 0, "rail must sag under load and recover");

        beginTest("exponential VCA law and linear attack CV");
        expect(testVcaLaw() == 0, "VCA must follow the exponential dB law");

        beginTest("output stage rails, DC block and LF weight");
        expect(testOutputStage() == 0, "output stage must clip at the rails");

        beginTest("ladder and voice stability at 44.1/48/96/192 kHz");
        expect(testMultiRateStability() == 0, "ladder and voice must be stable at every rate");

        beginTest("ten second full-chain soak");
        expect(testTenSecondSoak() == 0, "10 s soak must stay finite");

        beginTest("chip rack slot personality");
        expect(testChipSlotPersonality() == 0, "chip slots must be deterministic and differ when drift is on");
    }
};

static AnalogCharacterTest analogCharacterTest;
#endif
