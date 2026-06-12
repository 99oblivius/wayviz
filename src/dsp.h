/* wayviz — DSP: FFT, frequency features, onset/beat detection, AGC.
 *
 * Single-threaded usage from the render loop:
 *     dsp_feed(d, mono, n);     // drained capture samples (any amount)
 *     dsp_update(d, dt);        // recompute features once per frame
 *     const WvzAudioFeatures *f = dsp_features(d);
 *
 * Implementation requirements (see docs/LANGUAGE.md §3.1 for semantics):
 *  - 2048-point FFT (self-contained radix-2, no external dependency),
 *    Hann window, over the most recent WVZ_FFT_SIZE samples each frame.
 *  - spectrum[]: log-frequency resampling of the magnitude spectrum,
 *    20 Hz .. 18 kHz, with mild high-frequency slope compensation and
 *    per-bin attack/release smoothing (fast attack ~25 ms, release ~180 ms).
 *    spectrum_raw[] is the same mapping without temporal smoothing.
 *    Both normalized by a slow AGC so typical music sits around 0..1.
 *  - Band features (sub..air) integrate the normalized linear spectrum
 *    over their Hz ranges (§3.1), each with its own gentle AGC.
 *  - flux/bassflux: half-wave-rectified spectral flux, normalized by a
 *    running mean so a typical hit lands near 1.0.
 *  - onset: adaptive-threshold flux peak picking; on detection the
 *    `onset` output jumps to 1 and decays exp(~150 ms).
 *  - beat: bass-onset gate held for 100 ms; beatcount increments;
 *    bpm from autocorrelation of a ~6 s flux history (0 until confident).
 *  - wave[]: most recent WVZ_WAVE_SIZE mono samples, peak-normalized
 *    by the same slow AGC (clamped to [-1,1]).
 */
#pragma once
#include <stddef.h>

#define WVZ_FFT_SIZE   2048
#define WVZ_SPEC_BINS  1024
#define WVZ_WAVE_SIZE  1024
#define WVZ_SGRAM_ROWS 256          /* spectrogram history rows (render.c owns the texture) */

typedef struct WvzAudioFeatures {
    /* levels (AGC-normalized, ~0..1, transient overshoot allowed) */
    float rms, peak, loud;
    /* macro-dynamics: build->drop loudness contrast. Relative rise of a fast
     * loudness envelope over a slow (~4 s) baseline, computed from the *raw*
     * RMS so the master AGC does not flatten it. Idles near 0 during steady
     * sections (busy or quiet alike) and surges through a build into a drop;
     * ~0..1.5. Pair with band()/spectrum() for "drops hit hard, low levels
     * still move." */
    float drop;
    /* raw broadband RMS over the FFT window — *pre-AGC*, NOT normalized, so it
     * is volume-dependent. The general building block for custom macro-dynamics:
     * wrap it with agc()/maxhold() or a smooth()-ratio. `drop` is built from
     * this internally; expose both so power users can roll their own. */
    float rawrms;
    /* bands: 20-60, 60-250, 250-500, 500-2k, 2k-4k, 4k-8k, 8k-16k Hz */
    float sub, bass, lowmid, mid, highmid, presence, air;
    /* novelty */
    float flux, bassflux, onset, beat;
    float beatcount;                /* beats since start */
    float bpm;                      /* 0 until confident; else 60..200 */

    float spectrum[WVZ_SPEC_BINS];      /* log-spaced, smoothed, ~0..1 */
    float spectrum_raw[WVZ_SPEC_BINS];  /* log-spaced, unsmoothed */
    float wave[WVZ_WAVE_SIZE];          /* mono, -1..1 */

    /* linear-frequency normalized magnitudes, for band(lo,hi) queries */
    float linear[WVZ_FFT_SIZE / 2 + 1];
    float bin_hz;                       /* Hz per linear bin */
} WvzAudioFeatures;

/* Canonical table of the scalar audio features, single-sourced for every
 * consumer: X(field, uniform) where `field` is BOTH the WvzAudioFeatures
 * member and the WVZ signal-language feature name, and `uniform` is the GLSL
 * builtin. Order is the canonical feature order. sigrt.c derives its feature
 * enum/names/lookup from this, glslgen.c its uniform declarations, render.c
 * its location cache and per-frame upload — so the four lists cannot drift. */
#define WVZ_AUDIO_FEATURES(X)                          \
    X(rms,      iRms)       X(peak,     iPeak)          \
    X(loud,     iLoud)      X(drop,     iDrop)          \
    X(rawrms,   iRawRms)    X(sub,      iSub)           \
    X(bass,     iBass)      X(lowmid,   iLowMid)        \
    X(mid,      iMid)       X(highmid,  iHighMid)       \
    X(presence, iPresence)  X(air,      iAir)           \
    X(flux,     iFlux)      X(bassflux, iBassFlux)      \
    X(onset,    iOnset)     X(beat,     iBeat)          \
    X(beatcount, iBeatCount) X(bpm,     iBpm)

typedef struct WvzDsp WvzDsp;

WvzDsp *dsp_create(float samplerate);
void dsp_destroy(WvzDsp *d);

/* Append captured mono samples (called with whatever audio_read drained). */
void dsp_feed(WvzDsp *d, const float *mono, size_t n);

/* Recompute all features; call once per rendered frame. */
void dsp_update(WvzDsp *d, float dt);

const WvzAudioFeatures *dsp_features(const WvzDsp *d);

/* Mean normalized magnitude over [lo_hz, hi_hz] of f->linear[]. Used by the
 * band() signal builtin; works on any WvzAudioFeatures. */
float wvz_features_band(const WvzAudioFeatures *f, float lo_hz, float hi_hz);
