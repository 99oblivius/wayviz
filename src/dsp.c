/* wayviz — DSP implementation. Implements dsp.h (see its header comment and
 * docs/LANGUAGE.md §3.1 for the feature semantics).
 *
 * Self-contained iterative radix-2 complex FFT (bit reversal + butterflies)
 * with precomputed twiddles and Hann window. All features are guarded to be
 * finite and stable under dt <= 0.
 */
#include "dsp.h"
#include "wayviz.h"

#include <math.h>
#include <stddef.h>             /* offsetof, for the band fan-out table */

#define DSP_N         WVZ_FFT_SIZE
#define DSP_HALF      (WVZ_FFT_SIZE / 2)
#define DSP_NBINS     (WVZ_FFT_SIZE / 2 + 1)
#define DSP_HIST      8192                  /* sample history, power of two */
#define DSP_HIST_MASK (DSP_HIST - 1)

/* AGC: the master/band peak is a maxhold whose floor decays with a true
 * *half-life* (hence exp2f below). Distinct from the ballistics taus, which are
 * *time-constants* (hence expf / onepole) — do not unify the two conventions. */
#define DSP_AGC_HALFLIFE 8.0f               /* s, master + band maxhold half-life */
#define DSP_AGC_FLOOR    1e-4f
#define DSP_BAND_FLOOR   1e-3f

/* Ballistics time-constants (seconds), as used by expf(-dt/tau) / onepole(). */
#define DSP_TAU_PEAK      0.1f               /* level peak fast decay */
#define DSP_TAU_LOUD      0.6f               /* loudness EMA */
#define DSP_TAU_DROP_FAST 0.10f              /* macro-dynamics fast envelope */
#define DSP_TAU_DROP_SLOW 4.0f               /* macro-dynamics slow baseline (~4 s) */
#define DSP_TAU_SPEC_ATK  0.025f             /* log-spectrum attack  ~25 ms */
#define DSP_TAU_SPEC_REL  0.18f              /* log-spectrum release ~180 ms */
#define DSP_TAU_FLUXMEAN  3.0f               /* flux running-mean (~3 s) */
#define DSP_TAU_ONSET_ENV 0.15f              /* onset envelope decay ~150 ms */

/* Onset / beat adaptive-threshold gate parameters. */
#define DSP_FLUX_NOISE    0.4f               /* normalized-flux noise floor */
#define DSP_ONSET_THR     1.4f               /* onset trigger: nf > thr * baseline */
#define DSP_ONSET_COOL    0.12f              /* onset re-trigger lockout (s) */
#define DSP_BEAT_THR      1.5f               /* beat trigger: nbf > thr * baseline */
#define DSP_BEAT_COOL     0.25f              /* beat re-trigger lockout (s) */
#define DSP_BEAT_HOLD     0.1f               /* beat output hold (s) */

#define BPM_TICK_DT  0.01f                  /* fixed 100 Hz flux history */
#define BPM_TICKS    600                    /* ~6 s */
#define BPM_LAG_MIN  30                     /* 200 BPM */
#define BPM_LAG_MAX  100                    /* 60 BPM */
#define BPM_CONFIDENCE 1.3                  /* peak/floor ratio (double) to accept a tempo */
#define BPM_SMOOTH     0.3f                 /* EMA blend of successive estimates */

enum {
    BAND_SUB, BAND_BASS, BAND_LOWMID, BAND_MID,
    BAND_HIGHMID, BAND_PRESENCE, BAND_AIR, BAND_COUNT
};

static const float band_lo_hz[BAND_COUNT] = { 20, 60, 250, 500, 2000, 4000, 8000 };
static const float band_hi_hz[BAND_COUNT] = { 60, 250, 500, 2000, 4000, 8000, 16000 };

/* Destination WvzAudioFeatures field for each band, by enum order. Lets the
 * fan-out loop write the 7 named members declaratively (the public struct keeps
 * them as named floats, so they cannot be a plain array). */
static const size_t band_field_off[BAND_COUNT] = {
    offsetof(WvzAudioFeatures, sub),      offsetof(WvzAudioFeatures, bass),
    offsetof(WvzAudioFeatures, lowmid),   offsetof(WvzAudioFeatures, mid),
    offsetof(WvzAudioFeatures, highmid),  offsetof(WvzAudioFeatures, presence),
    offsetof(WvzAudioFeatures, air),
};

struct WvzDsp {
    float samplerate;
    WvzAudioFeatures f;

    /* mono sample history ring */
    float hist[DSP_HIST];
    uint32_t hist_pos;                      /* free-running write counter */

    /* FFT tables + workspace */
    float window[DSP_N];                    /* Hann */
    float tw_re[DSP_HALF], tw_im[DSP_HALF]; /* e^(-i 2*pi*k / N) */
    uint16_t brev[DSP_N];
    float re[DSP_N], im[DSP_N];
    /* current analysis frame: last N samples oldest-first; the source for the
     * raw RMS/peak, the windowed FFT, and the wave[] tail */
    float frame[DSP_N];

    float mag[DSP_NBINS];                   /* current magnitudes (2/N scale) */
    float prev_mag[DSP_NBINS];              /* previous frame, for flux */

    /* log-spectrum mapping (precomputed) + per-bin smoothing state */
    float spec_pos[WVZ_SPEC_BINS];          /* fractional linear-bin index */
    float spec_tilt[WVZ_SPEC_BINS];         /* mild HF slope compensation */
    float spec_smooth[WVZ_SPEC_BINS];

    /* AGC state */
    float master_peak;
    float band_peak[BAND_COUNT];

    /* level ballistics */
    float peak_state, loud_state;
    float drop_fast, drop_slow;             /* macro-dynamics envelopes */
    int dyn_seeded;                         /* seed drop envelopes on first frame */

    /* spectral flux */
    int bass_bins;                          /* # linear bins below 250 Hz */
    float flux_raw_mean, bassflux_raw_mean;     /* running means of raw flux (~3 s) */
    float flux_norm_mean, bassflux_norm_mean;   /* running means of normalized flux */

    /* onset / beat detectors */
    float onset_env, onset_cool;
    float beat_timer, beat_cool;
    float beatcount;

    /* bpm */
    float ticks[BPM_TICKS];                 /* 100 Hz flux history ring */
    int tick_pos;
    float tick_acc;
    float bpm_timer;
    float bpm_out;
};

/* 1 - exp(-dt/tau), clamped to a valid one-pole coefficient. */
static float onepole(float dt, float tau) {
    if (tau <= 1e-6f)
        return 1.0f;
    return wvz_clampf(1.0f - expf(-dt / tau), 0.0f, 1.0f);
}

/* Exponential moving average toward `target`, finite-guarded. ema() computes the
 * one-pole coefficient from dt/tau; ema_k() takes a precomputed coefficient (so
 * sites sharing one coef stay bit-identical). Both keep the same op order as the
 * inlined `state + (target - state) * k` form they replace. */
static float ema_k(float state, float target, float k) {
    return wvz_nz(state + (target - state) * k);
}
static float ema(float state, float target, float dt, float tau) {
    return ema_k(state, target, onepole(dt, tau));
}

/* Maxhold AGC: decay the running peak, latch it up to `level`, clamp to a floor
 * (also catching non-finite). Same operation order as the two inlined copies. */
static float maxhold(float peak, float level, float decay, float floor) {
    peak *= decay;
    if (level > peak)
        peak = level;
    if (!isfinite(peak) || peak < floor)
        peak = floor;
    return peak;
}

/* Adaptive-threshold flux gate shared by the onset and beat detectors: fire when
 * not in cooldown and the normalized flux clears both an adaptive (thr*baseline)
 * and an absolute (DSP_FLUX_NOISE) threshold. */
static bool flux_gate(float sig, float baseline, float thr_mul, float cool) {
    return cool <= 0.0f && sig > thr_mul * baseline && sig > DSP_FLUX_NOISE;
}

WvzDsp *dsp_create(float samplerate) {
    WvzDsp *d = xmalloc(sizeof *d);
    if (!isfinite(samplerate) || samplerate <= 0.0f)
        samplerate = 48000.0f;
    d->samplerate = samplerate;
    d->f.bin_hz = samplerate / (float)DSP_N;

    /* Hann window */
    for (int i = 0; i < DSP_N; i++)
        d->window[i] = 0.5f * (1.0f - cosf(2.0f * (float)M_PI * (float)i
                                           / (float)(DSP_N - 1)));
    /* twiddles e^(-i 2*pi k / N) */
    for (int k = 0; k < DSP_HALF; k++) {
        double a = -2.0 * M_PI * (double)k / (double)DSP_N;
        d->tw_re[k] = (float)cos(a);
        d->tw_im[k] = (float)sin(a);
    }

    /* bit-reversal permutation table */
    int bits = 0;
    while ((1 << bits) < DSP_N)
        bits++;
    for (int i = 0; i < DSP_N; i++) {
        unsigned r = 0;
        for (int b = 0; b < bits; b++)
            r |= ((unsigned)(i >> b) & 1u) << (bits - 1 - b);
        d->brev[i] = (uint16_t)r;
    }

    /* geometric 20 Hz .. 18 kHz mapping into linear bins, plus HF tilt */
    float nyquist = samplerate * 0.5f;
    for (int i = 0; i < WVZ_SPEC_BINS; i++) {
        float t = (float)i / (float)(WVZ_SPEC_BINS - 1);
        float hz = 20.0f * powf(18000.0f / 20.0f, t);
        if (hz > nyquist)
            hz = nyquist;
        float pos = hz / d->f.bin_hz;
        if (pos > (float)(DSP_NBINS - 1))
            pos = (float)(DSP_NBINS - 1);
        d->spec_pos[i] = pos;
        d->spec_tilt[i] = wvz_clampf(powf(hz / 200.0f, 0.25f), 1.0f, 3.0f);
    }

    d->bass_bins = (int)ceilf(250.0f / d->f.bin_hz);
    if (d->bass_bins < 1)
        d->bass_bins = 1;
    if (d->bass_bins > DSP_NBINS)
        d->bass_bins = DSP_NBINS;

    d->master_peak = DSP_AGC_FLOOR;
    for (int b = 0; b < BAND_COUNT; b++)
        d->band_peak[b] = DSP_BAND_FLOOR;
    /* normalized flux idles at ~1; start the detector baselines there */
    d->flux_norm_mean = 1.0f;
    d->bassflux_norm_mean = 1.0f;
    return d;
}

void dsp_destroy(WvzDsp *d) {
    free(d);
}

void dsp_feed(WvzDsp *d, const float *mono, size_t n) {
    if (!d || !mono)
        return;
    for (size_t i = 0; i < n; i++) {
        float s = mono[i];
        d->hist[d->hist_pos & DSP_HIST_MASK] = isfinite(s) ? s : 0.0f;
        d->hist_pos++;
    }
}

static void dsp_fft(WvzDsp *d) {
    float *re = d->re, *im = d->im;
    /* in-place bit-reversal permutation (j > i swaps each pair exactly once) */
    for (int i = 0; i < DSP_N; i++) {
        int j = d->brev[i];
        if (j > i) {
            float t;
            t = re[i]; re[i] = re[j]; re[j] = t;
            t = im[i]; im[i] = im[j]; im[j] = t;
        }
    }
    for (int m = 2; m <= DSP_N; m <<= 1) {
        int half = m >> 1;
        int step = DSP_N / m;
        for (int base = 0; base < DSP_N; base += m) {
            for (int j = 0; j < half; j++) {
                float wr = d->tw_re[j * step], wi = d->tw_im[j * step];
                int p = base + j, q = p + half;
                float tr = re[q] * wr - im[q] * wi;
                float ti = re[q] * wi + im[q] * wr;
                re[q] = re[p] - tr;
                im[q] = im[p] - ti;
                re[p] += tr;
                im[p] += ti;
            }
        }
    }
}

/* Autocorrelation tempo estimate over the 100 Hz flux history. */
static void dsp_bpm_estimate(WvzDsp *d) {
    float x[BPM_TICKS];
    double mean = 0.0;
    for (int i = 0; i < BPM_TICKS; i++) {
        x[i] = d->ticks[(d->tick_pos + i) % BPM_TICKS];     /* oldest first */
        mean += x[i];
    }
    mean /= (double)BPM_TICKS;
    for (int i = 0; i < BPM_TICKS; i++)
        x[i] -= (float)mean;

    double corr[BPM_LAG_MAX + 1] = { 0 };
    double best = 0.0, pos_sum = 0.0;
    int best_lag = 0;
    for (int lag = BPM_LAG_MIN; lag <= BPM_LAG_MAX; lag++) {
        double c = 0.0;
        int cnt = BPM_TICKS - lag;
        for (int i = 0; i < cnt; i++)
            c += (double)x[i] * (double)x[i + lag];
        c /= (double)cnt;
        corr[lag] = c;
        if (c > 0.0)
            pos_sum += c;
        if (c > best) {
            best = c;
            best_lag = lag;
        }
    }
    double pos_mean = pos_sum / (double)(BPM_LAG_MAX - BPM_LAG_MIN + 1);

    /* confidence: the peak must clearly stand out of the correlation floor */
    if (best_lag == 0 || best <= 1e-9 || pos_mean <= 0.0 || best / pos_mean < BPM_CONFIDENCE) {
        d->bpm_out = 0.0f;
        return;
    }

    /* parabolic peak refinement for sub-lag precision */
    double lagf = (double)best_lag;
    if (best_lag > BPM_LAG_MIN && best_lag < BPM_LAG_MAX) {
        double cm = corr[best_lag - 1], c0 = corr[best_lag], cp = corr[best_lag + 1];
        double den = cm - 2.0 * c0 + cp;
        if (fabs(den) > 1e-12) {
            double delta = 0.5 * (cm - cp) / den;
            if (delta > 0.5) delta = 0.5;
            if (delta < -0.5) delta = -0.5;
            lagf += delta;
        }
    }
    float bpm = wvz_clampf((float)(60.0 * (1.0 / BPM_TICK_DT) / lagf), 60.0f, 200.0f);
    if (d->bpm_out <= 0.0f)
        d->bpm_out = bpm;                       /* first confident estimate seeds directly */
    else
        d->bpm_out += (bpm - d->bpm_out) * BPM_SMOOTH;  /* else blend successive estimates */
    d->bpm_out = wvz_nz(d->bpm_out);
}

void dsp_update(WvzDsp *d, float dt) {
    if (!d)
        return;
    if (!isfinite(dt) || dt < 0.0f)
        dt = 0.0f;
    if (dt > 1.0f)
        dt = 1.0f;
    WvzAudioFeatures *f = &d->f;

    /* ----- gather the most recent N samples (oldest first) ----- */
    uint32_t start = d->hist_pos - (uint32_t)DSP_N;
    for (int i = 0; i < DSP_N; i++)
        d->frame[i] = d->hist[(start + (uint32_t)i) & DSP_HIST_MASK];

    /* raw time-domain levels over the window */
    double sq = 0.0;
    float abs_peak = 0.0f;
    for (int i = 0; i < DSP_N; i++) {
        float s = d->frame[i];
        sq += (double)s * (double)s;
        float a = fabsf(s);
        if (a > abs_peak)
            abs_peak = a;
    }
    float raw_rms = wvz_nz(sqrtf((float)(sq / (double)DSP_N)));

    /* ----- windowed FFT + magnitudes ----- */
    for (int i = 0; i < DSP_N; i++) {
        d->re[i] = d->frame[i] * d->window[i];
        d->im[i] = 0.0f;
    }
    dsp_fft(d);
    const float mag_scale = 2.0f / (float)DSP_N;
    float mag_max = 0.0f;
    for (int k = 0; k < DSP_NBINS; k++) {
        float m = sqrtf(d->re[k] * d->re[k] + d->im[k] * d->im[k]) * mag_scale;
        m = wvz_nz(m);
        d->mag[k] = m;
        if (m > mag_max)
            mag_max = m;
    }

    /* ----- master AGC: maxhold of magnitudes/levels, half-life ~8 s ----- */
    float agc_decay = exp2f(-dt / DSP_AGC_HALFLIFE);
    float level = mag_max;
    if (abs_peak > level) level = abs_peak;
    if (raw_rms > level)  level = raw_rms;
    d->master_peak = maxhold(d->master_peak, level, agc_decay, DSP_AGC_FLOOR);
    const float inv_peak = 1.0f / d->master_peak;

    /* ----- linear normalized spectrum ----- */
    for (int k = 0; k < DSP_NBINS; k++)
        f->linear[k] = wvz_nz(d->mag[k] * inv_peak);

    /* ----- log spectrum: interpolate, tilt, asymmetric smooth ----- */
    float ka = onepole(dt, DSP_TAU_SPEC_ATK);   /* attack  ~25 ms */
    float kr = onepole(dt, DSP_TAU_SPEC_REL);   /* release ~180 ms */
    for (int i = 0; i < WVZ_SPEC_BINS; i++) {
        float pos = d->spec_pos[i];
        int i0 = (int)pos;
        if (i0 > DSP_NBINS - 2)
            i0 = DSP_NBINS - 2;
        float fr = wvz_clampf(pos - (float)i0, 0.0f, 1.0f);
        float v = (f->linear[i0] * (1.0f - fr) + f->linear[i0 + 1] * fr)
                  * d->spec_tilt[i];
        if (!isfinite(v) || v < 0.0f)
            v = 0.0f;
        f->spectrum_raw[i] = v;
        /* asymmetric one-pole: rise with the attack coef, fall with release */
        d->spec_smooth[i] = ema_k(d->spec_smooth[i], v, v > d->spec_smooth[i] ? ka : kr);
        f->spectrum[i] = d->spec_smooth[i];
    }

    /* ----- bands: mean of linear[] per Hz range, own maxhold AGC, scattered
     * into the named sub..air fields via band_field_off (enum order) ----- */
    for (int b = 0; b < BAND_COUNT; b++) {
        float raw = wvz_features_band(f, band_lo_hz[b], band_hi_hz[b]);
        d->band_peak[b] = maxhold(d->band_peak[b], raw, agc_decay, DSP_BAND_FLOOR);
        *(float *)((char *)f + band_field_off[b]) = wvz_nz(raw / d->band_peak[b]);
    }

    /* ----- levels ----- */
    f->rms = wvz_nz(raw_rms * inv_peak);
    f->rawrms = wvz_nz(raw_rms);                /* pre-AGC level (volume-dependent) */
    float frame_peak = wvz_nz(abs_peak * inv_peak);
    d->peak_state *= expf(-dt / DSP_TAU_PEAK);  /* fast decay, no floor */
    if (frame_peak > d->peak_state)
        d->peak_state = frame_peak;
    f->peak = wvz_nz(d->peak_state);
    d->loud_state = ema(d->loud_state, f->rms, dt, DSP_TAU_LOUD);
    f->loud = d->loud_state;

    /* ----- macro-dynamics ----- */
    /* drop = fast/slow raw-RMS ratio - 1, scaled. Uses the pre-AGC raw_rms: the
     * master AGC would adapt within a couple seconds and flatten the build->drop
     * contrast. Seeded on the first frame so startup reads calm. See dsp.h for
     * the public contract. */
    if (!d->dyn_seeded) {
        d->drop_fast = d->drop_slow = raw_rms;
        d->dyn_seeded = 1;
    }
    d->drop_fast = ema(d->drop_fast, raw_rms, dt, DSP_TAU_DROP_FAST);
    d->drop_slow = ema(d->drop_slow, raw_rms, dt, DSP_TAU_DROP_SLOW);
    float drop_ratio = d->drop_fast / fmaxf(d->drop_slow, 0.01f);
    f->drop = wvz_clampf((drop_ratio - 1.0f) * 0.7f, 0.0f, 1.5f);

    /* ----- spectral flux (half-wave rectified) ----- */
    float raw_flux = 0.0f, raw_bassflux = 0.0f;
    for (int k = 0; k < DSP_NBINS; k++) {
        float dm = d->mag[k] - d->prev_mag[k];
        if (dm > 0.0f) {
            raw_flux += dm;
            if (k < d->bass_bins)
                raw_bassflux += dm;
        }
        d->prev_mag[k] = d->mag[k];
    }
    float km = onepole(dt, DSP_TAU_FLUXMEAN);
    d->flux_raw_mean     = ema_k(d->flux_raw_mean,     raw_flux,     km);
    d->bassflux_raw_mean = ema_k(d->bassflux_raw_mean, raw_bassflux, km);
    float nf  = wvz_clampf(wvz_nz(raw_flux     / fmaxf(d->flux_raw_mean,     1e-6f)), 0.0f, 16.0f);
    float nbf = wvz_clampf(wvz_nz(raw_bassflux / fmaxf(d->bassflux_raw_mean, 1e-6f)), 0.0f, 16.0f);
    f->flux = nf;
    f->bassflux = nbf;

    /* Onset and beat share the same adaptive flux gate (see flux_gate); they
     * differ only in input, baseline, threshold, and the post-hit envelope. */

    /* ----- onset detector (full spectrum) ----- */
    d->onset_cool = fmaxf(d->onset_cool - dt, 0.0f);
    if (flux_gate(nf, d->flux_norm_mean, DSP_ONSET_THR, d->onset_cool)) {
        d->onset_env = 1.0f;
        d->onset_cool = DSP_ONSET_COOL;
    } else {
        d->onset_env *= expf(-dt / DSP_TAU_ONSET_ENV);
    }
    f->onset = wvz_nz(d->onset_env);

    /* ----- beat detector (bass flux) ----- */
    d->beat_cool = fmaxf(d->beat_cool - dt, 0.0f);
    d->beat_timer = fmaxf(d->beat_timer - dt, 0.0f);
    if (flux_gate(nbf, d->bassflux_norm_mean, DSP_BEAT_THR, d->beat_cool)) {
        d->beat_timer = DSP_BEAT_HOLD;
        d->beat_cool = DSP_BEAT_COOL;
        d->beatcount += 1.0f;
    }
    f->beat = d->beat_timer > 0.0f ? 1.0f : 0.0f;
    f->beatcount = wvz_nz(d->beatcount);

    /* detector baselines adapt after the comparison */
    d->flux_norm_mean     = ema_k(d->flux_norm_mean,     nf,  km);
    d->bassflux_norm_mean = ema_k(d->bassflux_norm_mean, nbf, km);

    /* ----- bpm: fixed 100 Hz flux tick history + 1 Hz autocorrelation ----- */
    d->tick_acc += dt;
    while (d->tick_acc >= BPM_TICK_DT) {        /* dt <= 1 s -> bounded loop */
        d->ticks[d->tick_pos] = nf;
        d->tick_pos = (d->tick_pos + 1) % BPM_TICKS;
        d->tick_acc -= BPM_TICK_DT;
    }
    d->bpm_timer += dt;
    if (d->bpm_timer >= 1.0f) {
        d->bpm_timer = 0.0f;
        dsp_bpm_estimate(d);
    }
    f->bpm = wvz_nz(d->bpm_out);

    /* ----- waveform: last WVZ_WAVE_SIZE samples of the frame, AGC-normalized ----- */
    for (int i = 0; i < WVZ_WAVE_SIZE; i++) {
        float v = d->frame[DSP_N - WVZ_WAVE_SIZE + i] * inv_peak;
        f->wave[i] = wvz_clampf(wvz_nz(v), -1.0f, 1.0f);
    }
}

const WvzAudioFeatures *dsp_features(const WvzDsp *d) {
    return &d->f;
}

float wvz_features_band(const WvzAudioFeatures *f, float lo_hz, float hi_hz) {
    if (!f || !(f->bin_hz > 0.0f))
        return 0.0f;
    if (!isfinite(lo_hz)) lo_hz = 0.0f;
    if (!isfinite(hi_hz)) hi_hz = 0.0f;
    if (hi_hz < lo_hz) {
        float t = lo_hz;
        lo_hz = hi_hz;
        hi_hz = t;
    }
    const int max_bin = WVZ_FFT_SIZE / 2;
    int i0 = (int)floorf(lo_hz / f->bin_hz);
    int i1 = (int)floorf(hi_hz / f->bin_hz);
    if (i0 < 0) i0 = 0;
    if (i0 > max_bin) i0 = max_bin;
    if (i1 < i0) i1 = i0;
    if (i1 > max_bin) i1 = max_bin;
    float sum = 0.0f;
    for (int k = i0; k <= i1; k++)
        sum += f->linear[k];
    return wvz_nz(sum / (float)(i1 - i0 + 1));
}
