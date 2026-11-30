// ============================================================================
//  VectorWaves — WavetableVoice implementation (M0)
//  Pure C++20. No JUCE, no allocation in process().
//
//  Analog character layer (see AnalogCore.hpp):
//    * per-voice component tolerance (pitch / cutoff / resonance / level /
//      envelope times / L-R trim), seeded per voice and scaled by drift*spread
//    * shared power-supply sag from the voice envelope draw, feeding pitch,
//      cutoff and gain
//    * exponential VCA with a linear attack control-voltage ramp
//    * coupling cap + transformer core + hiss at the voice bus
//    * finite edge response and a DC servo on the interpolated table output
// ============================================================================

#include "WavetableVoice.h"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace VectorWaves {

namespace {
// The voice board's fixed filter feedback. There is no resonance knob in M0,
// so the unit-to-unit resonance tolerance trims this fixed Q instead.
constexpr float kVoiceResonance = 0.22f;
}

// ---------------------------------------------------------------------------
//  Constructor
// ---------------------------------------------------------------------------
WavetableVoice::WavetableVoice() {
    drift_.seed(0xABCD1234u);
    // Neutral personality until the first noteOn seeds a real one.
    tol_ = analog::Tolerance::forVoice(0u, 0.0f);
}

// ---------------------------------------------------------------------------
//  prepare
// ---------------------------------------------------------------------------
void WavetableVoice::prepare(double sampleRate) noexcept {
    sr_ = sampleRate > 0.0 ? sampleRate : 44100.0;
    const float sr = static_cast<float>(sr_);

    // Set initial ADSR coefficients
    adsr_.setParams(
        pAttackSec_ .load(std::memory_order_relaxed),
        pDecaySec_  .load(std::memory_order_relaxed),
        pSustainLevel_.load(std::memory_order_relaxed),
        pReleaseSec_.load(std::memory_order_relaxed),
        sr
    );

    // Set initial filter coefficient
    filter_.setCoeff(pFilterCutoffHz_.load(std::memory_order_relaxed),
                     kVoiceResonance, sr);
    filter_.reset();

    // Shared supply and exponential VCA.
    psu_.prepare(sr);
    psu_.reset();
    rail_ = 1.0f;
    railGain_ = 1.0f;
    vca_.reset();
    attackRamp_ = 0.0f;
    attackStep_ = 1.0f / std::max(1.0f, 0.01f * sr);

    // Voice-bus output amplifier: coupling cap, transformer core, hiss.
    // The noise RNG is seeded here (not in process) so a replayed render is
    // bit-identical.
    outStage_.prepare(sr, 4.0f, 21000.0f);
    outStage_.setNoise(-104.0f, -120.0f);
    outStage_.noise.seed(0x9A5F77C3u);
    resetOutputStage();

    // Table output amplifier edge response: a one-pole at 0.38*fs. This is
    // rate-normalised (0.38 of Nyquist region), so it rounds the reset edge
    // the same way at 44.1 and 192 kHz.
    edgeCoef_ = 1.0f - std::exp(-analog::kTwoPi * 0.38f);
    // Table DC servo at ~7 Hz: removes any static offset in the interpolated
    // output without touching audio-band content.
    servoCoef_ = 1.0f - std::exp(-analog::kTwoPi * 7.0f / std::max(8000.0f, sr));

    slewZ_ = 0.0f;
    servoZ_ = 0.0f;
    lastCutoff_ = pFilterCutoffHz_.load(std::memory_order_relaxed);
    lastRes_ = kVoiceResonance;
    voiceDrive_ = 0.1f;

    controlCount_ = 0;
    phase_        = 0.0;
    phaseInc_     = 0.0;

    stereoDelaySamp_ = std::clamp((int)std::lround(sr_ * 0.00016), 1, kStereoDelayMax - 1);
    std::fill(std::begin(stereoDelayBuf_), std::end(stereoDelayBuf_), 0.0f);
    stereoDelayIdx_ = 0;
}

// ---------------------------------------------------------------------------
//  resetOutputStage — clear analog state, keep prepared coefficients
// ---------------------------------------------------------------------------
void WavetableVoice::resetOutputStage() noexcept {
    outStage_.dcX = 0.0f;
    outStage_.dcY = 0.0f;
    outStage_.flux = 0.0f;
    outStage_.hfZ = 0.0f;
    outStage_.humPhase = 0.0f;
}

// ---------------------------------------------------------------------------
//  seedTolerance — unit personality
//
//  Seeded from the drift seed only, not from the note: this is one physical
//  voice board, so it keeps its own parts for its whole life. Note-to-note
//  movement comes from the drift oscillator, not from swapping components.
// ---------------------------------------------------------------------------
void WavetableVoice::seedTolerance() noexcept {
    const float driftAmount = pDriftAmount_.load(std::memory_order_relaxed);
    const float driftSpread = pDriftSpread_.load(std::memory_order_relaxed);

    // Spread is the product of the two drift controls, squared against the
    // drift depth: driftAmount is the depth of the wander, driftSpread is how
    // far the units are from each other. driftAmount = 0 gives a
    // laboratory-matched instrument; a barely-drifted unit is a freshly
    // calibrated one, and both controls at 1 give the full +/-8 cents /
    // +/-4 % board spread.
    const float spread = analog::clampf(driftAmount * driftSpread * driftAmount,
                                        0.0f, 1.0f);

    const auto seedParam = static_cast<uint32_t>(pDriftSeed_.load(std::memory_order_relaxed));
    const uint32_t seed = seedParam * 2654435761u + 0x51EDu;

    tol_ = analog::Tolerance::forVoice(seed, spread);
    levelTrim_ = std::clamp(tol_.levelPct, 0.5f, 1.5f);
    envTrim_   = std::clamp(tol_.envPct,   0.5f, 2.0f);
    panTrimL_  = 1.0f + tol_.panOffset;
    panTrimR_  = 1.0f - tol_.panOffset;
}

// ---------------------------------------------------------------------------
//  noteOn
// ---------------------------------------------------------------------------
void WavetableVoice::noteOn(int midiNote, float velocity) noexcept {
    midiNote_ = std::max(0, std::min(midiNote, 127));
    velocity_ = std::max(0.0f, std::min(velocity, 1.0f));

    const float tuneCents = pTuneCents_.load(std::memory_order_relaxed);
    const float freq      = midiToHz(midiNote_, tuneCents);
    phaseInc_ = freq / sr_;

    // This voice board keeps its own parts.
    seedTolerance();

    // Reset/re-seed drift for deterministic personality
    const uint32_t driftSeed = static_cast<uint32_t>(midiNote_ * 1337 + 42);
    drift_.seed(driftSeed);

    const float warmupSec  = pDriftWarmup_.load(std::memory_order_relaxed);
    const int   warmupTicks = static_cast<int>(warmupSec * static_cast<float>(sr_) / kControlPeriod);
    drift_.setWarmup(warmupTicks);
    drift_.burnWarmup();

    // Start the attack CV from where the amplifier actually is: a retrigger
    // must not step the gain. A note from silence starts from zero; the VCA
    // CV-feedthrough memory is only cleared when the gate was closed.
    if (!adsr_.isActive())
        vca_.reset();
    attackRamp_ = adsr_.level();

    adsr_.noteOn();
}

// ---------------------------------------------------------------------------
//  noteOff
// ---------------------------------------------------------------------------
void WavetableVoice::noteOff() noexcept {
    adsr_.noteOff();
}

// ---------------------------------------------------------------------------
//  setParam — real-time safe atomic store
// ---------------------------------------------------------------------------
void WavetableVoice::setParam(int id, float value) noexcept {
    // Clamp to valid range
    value = clampPlain(id, value);

    switch (static_cast<ParamId>(id)) {
    case kMasterGain:      pMasterGain_    .store(value, std::memory_order_relaxed); break;
    case kTuneCents:       pTuneCents_     .store(value, std::memory_order_relaxed); break;
    case kAttackSeconds:   pAttackSec_     .store(value, std::memory_order_relaxed); break;
    case kDecaySeconds:    pDecaySec_      .store(value, std::memory_order_relaxed); break;
    case kSustainLevel:    pSustainLevel_  .store(value, std::memory_order_relaxed); break;
    case kReleaseSeconds:  pReleaseSec_    .store(value, std::memory_order_relaxed); break;
    case kFilterCutoffHz:  pFilterCutoffHz_.store(value, std::memory_order_relaxed); break;
    case kDriftAmount:     pDriftAmount_   .store(value, std::memory_order_relaxed); break;
    case kDriftRate:       pDriftRate_     .store(value, std::memory_order_relaxed); break;
    case kDriftSpread:     pDriftSpread_   .store(value, std::memory_order_relaxed); break;
    case kDriftWarmup:     pDriftWarmup_   .store(value, std::memory_order_relaxed); break;
    case kDriftAge:        pDriftAge_      .store(value, std::memory_order_relaxed); break;
    case kDriftTempCorr:   pDriftTempCorr_.store(value, std::memory_order_relaxed); break;
    case kDriftSeed:       pDriftSeed_     .store(value, std::memory_order_relaxed); break;
    default: break;
    }
}

// ---------------------------------------------------------------------------
//  applyControlRate — called every kControlPeriod samples from process()
// ---------------------------------------------------------------------------
void WavetableVoice::applyControlRate() noexcept {
    const float sr = static_cast<float>(sr_);

    // --- Drift advance ---
    // Temp coefficient biases drift depth (warmer silicon wanders more).
    const float driftRate   = pDriftRate_  .load(std::memory_order_relaxed);
    const float tempCorr    = pDriftTempCorr_.load(std::memory_order_relaxed);
    const float driftAmount = pDriftAmount_.load(std::memory_order_relaxed)
                              * (0.3f + 0.7f * tempCorr);
    const DriftOutput drift = drift_.update(driftRate, driftAmount);

    // Deterministic personality: reseed only when the seed parameter changes
    // (setParam is called every block, so blind reseeding would kill drift).
    const auto seedVal = static_cast<uint32_t>(pDriftSeed_.load(std::memory_order_relaxed));
    if (seedVal != lastSeed_)
    {
        lastSeed_ = seedVal;
        drift_.seed(seedVal);
    }

    // Level drift: apply the mild amplitude wander the oscillator already computes.
    levelMod_ = drift.levelMod;

    // --- Power supply sag ---
    // Every sounding voice pulls envelope current from the unregulated rail.
    // In this M0 engine there is one voice per instance, so the summed demand
    // is its own envelope level; the model is the same one a polyphonic
    // engine uses.
    rail_ = psu_.tick(adsr_.level() * 0.26f);
    railGain_ = psu_.gainScale();
    // An instrument is tuned at its nominal load, so a single sounding voice
    // only bends pitch by a fraction of a cent. The sensitivity is deliberately
    // lower than the generic recipe (which assumes a large polyphonic load):
    // pitch, cutoff and gain all follow the same rail.
    const float railCents = (rail_ - 1.0f) * 8.0f;

    // --- ADSR coefficients (with unit-to-unit envelope timing spread) ---
    const float attackSec = std::max(0.001f,
        pAttackSec_ .load(std::memory_order_relaxed) * envTrim_);
    const float decaySec  = std::max(0.001f,
        pDecaySec_  .load(std::memory_order_relaxed) * envTrim_);
    const float releaseSec = std::max(0.001f,
        pReleaseSec_.load(std::memory_order_relaxed) * envTrim_);

    adsr_.setAttack (attackSec, sr);
    adsr_.setDecay  (decaySec,  sr);
    adsr_.setSustain(pSustainLevel_.load(std::memory_order_relaxed));
    adsr_.setRelease(releaseSec, sr);

    // Linear attack CV ramp: 0 -> 1 across the attack time. The VCA turns
    // that straight line into a dB-linear rise, which is how a real analog
    // envelope feels snappy instead of swelly.
    attackStep_ = 1.0f / std::max(1.0f, attackSec * sr);

    // --- Pitch: tuning + drift + bend + component offset + rail droop ---
    const float tuneCents  = pTuneCents_.load(std::memory_order_relaxed);
    const float pitchBend  = pitchBendCents_.load(std::memory_order_relaxed);
    const float totalCents = tuneCents + drift.pitchCents + pitchBend
                           + tol_.pitchCents + railCents;
    const float freq = midiToHz(midiNote_, totalCents);
    phaseInc_ = freq / sr;

    // --- Filter cutoff: base * unit trim * thermal drift * supply ---
    // The drift term is the thermal cutoff offset: it is what makes drift
    // audible as movement in the filter, not only as pitch wobble.
    const float baseCutoff = pFilterCutoffHz_.load(std::memory_order_relaxed);
    const float thermal    = std::pow(2.0f, drift.filterMod * 2.0f);
    float cutoff = baseCutoff * (1.0f + tol_.cutoffPct)
                 * thermal * psu_.cutoffScale();
    cutoff = std::clamp(cutoff, 20.0f, sr * 0.45f);

    lastCutoff_ = cutoff;
    lastRes_ = std::clamp(kVoiceResonance * tol_.resPct, 0.0f, 0.95f);
    filter_.setCoeff(cutoff, lastRes_, sr);

    // The mip level depends only on pitch, which is resolved here — selecting it per
    // sample meant a log2() call inside the render loop.
    mipLvl_ = selectMip(static_cast<float>(phaseInc_ * sr_));

    // Voice-bus transformer is pushed harder when the instrument is "drifted"
    // (aged/looser unit); no new parameter is required.
    voiceDrive_ = std::clamp(0.08f + 0.30f * driftAmount, 0.0f, 1.0f);
}

// ---------------------------------------------------------------------------
//  process — the render loop. ZERO allocation. ZERO I/O.
// ---------------------------------------------------------------------------
void WavetableVoice::process(float* outL, float* outR, int numFrames) noexcept {
    if (!adsr_.isActive() && adsr_.level() < 1e-6f)
        return; // silent — do not write zeros over existing buffer content

    const float gain = pMasterGain_.load(std::memory_order_relaxed);
    const float sr   = static_cast<float>(sr_);

    for (int i = 0; i < numFrames; ++i) {
        // Control-rate boundary
        if (controlCount_ == 0)
            applyControlRate();

        if (++controlCount_ >= kControlPeriod)
            controlCount_ = 0;

        // Wavetable read (cubic interpolation inside mipMap_.read); the mip level is
        // resolved once per control period in applyControlRate().
        const float table   = mipMap_.read(mipLvl_, phase_);

        // Advance phase
        phase_ += phaseInc_;
        if (phase_ >= 1.0) phase_ -= 1.0;

        // Non-ideal table playback. A real wavetable output amplifier has a
        // finite edge response (one-pole at ~0.38*fs, i.e. about half a sample
        // of rounding) and the table itself is servoed to zero mean. Neither
        // touches mip selection or adds content above Nyquist.
        slewZ_ += edgeCoef_ * (table - slewZ_);
        servoZ_ += servoCoef_ * (slewZ_ - servoZ_);
        const float sample = slewZ_ - servoZ_;

        // ADSR
        const float env   = adsr_.process();

        // Exponential VCA: linear attack CV ramp, otherwise the envelope level
        // is the control voltage. `apply` also adds the finite off-isolation
        // floor and a little CV feedthrough.
        float cv;
        if (adsr_.state() == AdsrEnvelope::State::Attack) {
            attackRamp_ += attackStep_;
            if (attackRamp_ > 1.0f) attackRamp_ = 1.0f;
            cv = attackRamp_;
        } else {
            attackRamp_ = env;   // keep the ramp aligned for the next attack
            cv = env;
        }

        // Two-pole voice filter (thermal + supply cutoff, per-unit Q trim).
        const float filt  = filter_.process(sample);

        float out = vca_.apply(filt, cv, -94.0f);
        out *= velocity_ * gain * levelTrim_ * railGain_ * (1.0f + levelMod_);

        // Voice-bus output amplifier: coupling cap, transformer core (LF
        // weight + even harmonics), hiss, leakage-inductance HF loss, rails —
        // all inside analog::OutputStage.
        out = outStage_.process(out, voiceDrive_, sr);

            // Stereo widening: SR-aware Haas delay (~0.16 ms) for consistent width.
        // Read before writing so the delay is exactly stereoDelaySamp_ samples.
        const float delayedR = stereoDelayBuf_[stereoDelayIdx_];
        stereoDelayBuf_[stereoDelayIdx_] = out;
        stereoDelayIdx_ = (stereoDelayIdx_ + 1) % stereoDelaySamp_;
        outL[i] += out * panTrimL_;
        outR[i] += delayedR * panTrimR_;
    }
}

// ---------------------------------------------------------------------------
//  loadTable — message thread / background thread only.
// ---------------------------------------------------------------------------
void WavetableVoice::loadTable(const float* cycle2048, int sr) {
    // build() fills the inactive buffer slot and atomically publishes it.
    // MUST NOT be called from the render callback.
    mipMap_.build(cycle2048, sr);
}

} // namespace VectorWaves
