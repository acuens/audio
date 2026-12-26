/*
 * aaud_dsp.c - sample formats, channel layouts, resampling, meter, limiter and sine. The same bits come out on every
 * system: double arithmetic without contraction, no libm. Nothing here knows of streams or files.
 */
#include "aaud_internal.h"

/* ---------------------------------------------------------------- formats */

uint32_t aaud_fmt_bytes(int fmt) {
    static const uint8_t BYTES[] = {4, 2, 3, 4, 1};
    return fmt >= 0 && fmt <= AAUD_FMT_U8 ? BYTES[fmt] : 0;
}

void aaud__silence(void *pcm, int fmt, size_t samples) {
    size_t n = samples * aaud_fmt_bytes(fmt), i;
    if (fmt == AAUD_FMT_U8)
        for (i = 0; i < n; i++) ((uint8_t *)pcm)[i] = 0x80;
    else if (n)
        aaud__zero(pcm, n);
}

static double load(const uint8_t *p, int fmt) {
    float f;
    switch (fmt) {
    case AAUD_FMT_F32:
        aaud__copy(&f, p, sizeof f);
        return aaud__finite(f);
    case AAUD_FMT_S16: return ((int)((p[0] | (uint32_t)p[1] << 8) ^ 0x8000u) - 0x8000) / 32768.0;
    case AAUD_FMT_S24: return ((int)((p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16) ^ 0x800000u) - 0x800000) / 8388608.0;
    case AAUD_FMT_S32:
        return (double)((int64_t)((p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24) ^ 0x80000000u) - 0x80000000LL) /
               2147483648.0;
    default: return (p[0] - 128) / 128.0;
    }
}

static double noise(uint32_t *seed) {
    *seed = *seed * 1664525u + 1013904223u;
    return (*seed >> 8) / 16777216.0;
}

static void store(uint8_t *p, int fmt, double x, uint32_t *seed) {
    double full;
    int32_t v;
    uint32_t u;
    if (fmt == AAUD_FMT_F32) {
        float f = aaud__float(x);
        aaud__copy(p, &f, sizeof f);
        return;
    }
    full = fmt == AAUD_FMT_S16 ? 32768.0 : fmt == AAUD_FMT_S24 ? 8388608.0 : fmt == AAUD_FMT_S32 ? 2147483648.0 : 128.0;
    x *= full;
    if (seed) {
        x += noise(seed);
        x -= noise(seed);
    }
    /* in range before the cast; the first comparison is false for NaN, too, which load() has let nowhere */
    if (!(x > -full)) v = (int32_t)-full;
    else if (x >= full - 1) v = (int32_t)(full - 1);
    else v = (int32_t)(x < 0 ? x - 0.5 : x + 0.5);
    u = (uint32_t)v;
    if (fmt == AAUD_FMT_U8) {
        p[0] = (uint8_t)(u + 128);
        return;
    }
    p[0] = (uint8_t)u;
    p[1] = (uint8_t)(u >> 8);
    if (fmt != AAUD_FMT_S16) p[2] = (uint8_t)(u >> 16);
    if (fmt == AAUD_FMT_S32) p[3] = (uint8_t)(u >> 24);
}

int aaud_convert(const void *src, int src_fmt, void *dst, int dst_fmt, size_t samples, uint32_t *dither_seed) {
    const uint8_t *from = (const uint8_t *)src;
    uint8_t *to = (uint8_t *)dst;
    size_t a = aaud_fmt_bytes(src_fmt), b = aaud_fmt_bytes(dst_fmt), i;
    if (!a || !b || (samples && (!src || !dst)) || samples > SIZE_MAX / 4) return AAUD_ERR_ARG;
    if (!samples) return AAUD_OK;
    if (src_fmt == dst_fmt && src_fmt != AAUD_FMT_F32) {
        aaud__move(to, from, samples * a);
        return AAUD_OK;
    }
    if (dst_fmt == AAUD_FMT_F32 || b >= a) dither_seed = 0; /* no bits are dropped */
    if (b <= a) {
        for (i = 0; i < samples; i++) store(to + i * b, dst_fmt, load(from + i * a, src_fmt), dither_seed);
    } else { /* from the end: in place, no sample is written over before it is read */
        for (i = samples; i-- > 0;) store(to + i * b, dst_fmt, load(from + i * a, src_fmt), 0);
    }
    return AAUD_OK;
}

/* ---------------------------------------------------------------- channels */

enum { FL, FR, FC, LFE, BL, BR, BC, SL, SR, SPEAKERS };

static const uint8_t LAYOUT[9][8] = {{0},
                                     {FC},
                                     {FL, FR},
                                     {FL, FR, FC},
                                     {FL, FR, BL, BR},
                                     {FL, FR, FC, BL, BR},
                                     {FL, FR, FC, LFE, BL, BR},
                                     {FL, FR, FC, LFE, BC, SL, SR},
                                     {FL, FR, FC, LFE, BL, BR, SL, SR}};

#define HALF 0.7071067811865476 /* of the power */

/* gain[speaker]: how much of speaker p goes to the speakers of a layout that are there (has); 1 to 2 of them */
static void spread(int p, const uint8_t *has, double *gain) {
    int right = p == FR || p == BR || p == SR;
    if (has[p]) gain[p] = 1;
    else if (p == FC) gain[FL] = gain[FR] = HALF;
    else if (p == BC && (has[BL] || has[SL])) gain[has[BL] ? BL : SL] = gain[has[BL] ? BR : SR] = HALF;
    else if (p == BC) gain[FL] = gain[FR] = 0.5;
    else if (p == LFE) return;
    else if (has[p < BC ? SL : BL]) gain[(p < BC ? SL : BL) + right] = 1; /* back for side, side for back */
    else if (has[BC]) gain[BC] = HALF;
    else gain[FL + right] = HALF;
}

/* to[d][s]; no row's gains add up to more than 1 */
static void matrix(uint32_t src_ch, uint32_t dst_ch, double to[8][8]) {
    uint8_t has[SPEAKERS] = {0};
    uint32_t s, d, wide = dst_ch == 1 ? 2 : dst_ch;
    double most = 1;
    for (d = 0; d < wide; d++) has[LAYOUT[wide][d]] = 1;
    for (s = 0; s < src_ch; s++) {
        double gain[SPEAKERS] = {0};
        if (src_ch == 1) gain[FL] = gain[FR] = 1; /* mono is heard from the front, at its level */
        else spread(LAYOUT[src_ch][s], has, gain);
        if (dst_ch == 1) to[0][s] = (gain[FL] + gain[FR]) / 2;
        else
            for (d = 0; d < dst_ch; d++) to[d][s] = gain[LAYOUT[dst_ch][d]];
    }
    for (d = 0; d < dst_ch; d++) {
        double sum = 0;
        for (s = 0; s < src_ch; s++) sum += to[d][s];
        if (sum > most) most = sum;
    }
    for (d = 0; d < dst_ch; d++)
        for (s = 0; s < src_ch; s++) to[d][s] /= most;
}

int aaud_remix(const float *src, uint32_t src_ch, float *dst, uint32_t dst_ch, size_t frames) {
    double gain[8][8];
    size_t i;
    uint32_t s, d;
    if (src_ch < 1 || src_ch > AAUD_MAX_CHANNELS || dst_ch < 1 || dst_ch > AAUD_MAX_CHANNELS || (frames && (!src || !dst)) ||
        frames > SIZE_MAX / (AAUD_MAX_CHANNELS * sizeof(float)))
        return AAUD_ERR_ARG;
    if (!frames) return AAUD_OK;
    if (src_ch == dst_ch) {
        for (i = 0; i < frames * src_ch; i++) dst[i] = aaud__finite(src[i]);
        return AAUD_OK;
    }
    matrix(src_ch, dst_ch, gain);
    for (i = 0; i < frames; i++) { /* more channels: from the end, so that in place nothing is lost */
        size_t at = dst_ch > src_ch ? frames - 1 - i : i;
        double in[8];
        for (s = 0; s < src_ch; s++) in[s] = aaud__finite(src[at * src_ch + s]);
        for (d = 0; d < dst_ch; d++) {
            double sum = 0;
            for (s = 0; s < src_ch; s++) sum += in[s] * gain[d][s];
            dst[at * dst_ch + d] = aaud__float(sum);
        }
    }
    return AAUD_OK;
}

/* ---------------------------------------------------------------- resampler */

#define LOBES 8     /* zero crossings of the sinc on each side */
#define DENSE 512   /* table entries between two of them */
#define ROLLOFF 0.9 /* the cutoff, of the lower Nyquist frequency */
#define KAISER 7.0
#define CHUNK 256

/* hist holds frames [0, have) of the input; the next output is at frame at + frac / up of it. An output needs the frames
 * from at - left to at + right. */
struct aaud_resampler {
    uint32_t channels;
    int quality;
    uint32_t up, down; /* out_rate and in_rate without common factors */
    uint32_t left, right, cap;
    double scale; /* of the sinc: 1, or less when the rate goes down */
    float *table, *weight, *hist;
    uint32_t have, at, frac;
};

/* the modified Bessel function of order 0 */
static double bessel(double x) {
    double term = 1, sum = 1;
    int k;
    for (k = 1; k < 40; k++) {
        term *= x / (2 * k);
        sum += term * term;
    }
    return sum;
}

static void fill_table(float *t) {
    double whole = bessel(KAISER);
    int i;
    for (i = 0; i < LOBES * DENSE; i++) {
        double x = (double)i / DENSE, w = x / LOBES, half = ROLLOFF * x / 2; /* half: turns */
        double sinc = i ? aaud__sin_turn(half - (int)half) / (half * 6.283185307179586) : 1;
        t[i] = (float)(sinc * bessel(KAISER * aaud__sqrt(1 - w * w)) / whole);
    }
    t[i] = t[i + 1] = 0; /* the window ends at 0.006, the kernel before it at 0.00015 */
}

int aaud_resampler_create(uint32_t in_rate, uint32_t out_rate, uint32_t channels, int quality, aaud_resampler **out) {
    aaud_resampler *rs;
    uint32_t a = in_rate, b = out_rate;
    if (!out) return AAUD_ERR_ARG;
    *out = 0;
    if (!aaud__good_shape(in_rate, channels) || !aaud__good_shape(out_rate, channels) || quality < AAUD_RESAMPLE_LINEAR ||
        quality > AAUD_RESAMPLE_SINC)
        return AAUD_ERR_ARG;
    if (in_rate / AAUD_MAX_RESAMPLE_RATIO > out_rate || out_rate / AAUD_MAX_RESAMPLE_RATIO > in_rate) return AAUD_ERR_LIMIT;
    while (b) {
        uint32_t c = a % b;
        a = b;
        b = c;
    }
    rs = (aaud_resampler *)aaud__calloc(1, sizeof *rs);
    if (!rs) return AAUD_ERR_NOMEM;
    rs->channels = channels;
    rs->quality = quality;
    rs->up = out_rate / a;
    rs->down = in_rate / a;
    rs->scale = 1;
    if (rs->up != rs->down) {
        if (quality == AAUD_RESAMPLE_LINEAR) {
            rs->right = 1;
        } else if (quality == AAUD_RESAMPLE_CUBIC) {
            rs->left = 1;
            rs->right = 2;
        } else {
            if (rs->down > rs->up) rs->scale = (double)rs->up / rs->down;
            rs->right = rs->down > rs->up ? (LOBES * rs->down + rs->up - 1) / rs->up : LOBES;
            rs->left = rs->right - 1;
            rs->table = (float *)aaud__calloc(LOBES * DENSE + 2, sizeof(float));
            rs->weight = (float *)aaud__calloc(rs->left + 1 + rs->right, sizeof(float));
            if (!rs->table || !rs->weight) goto no_memory;
            fill_table(rs->table);
        }
    }
    rs->cap = rs->left + 2 * rs->right + 1 + CHUNK;
    rs->hist = (float *)aaud__calloc(rs->cap, (uint64_t)channels * sizeof(float));
    if (!rs->hist) goto no_memory;
    aaud_resampler_reset(rs);
    *out = rs;
    return AAUD_OK;
no_memory:
    aaud_resampler_destroy(rs);
    return AAUD_ERR_NOMEM;
}

void aaud_resampler_reset(aaud_resampler *rs) {
    if (!rs) return;
    aaud__zero(rs->hist, (size_t)rs->cap * rs->channels * sizeof(float));
    rs->have = rs->at = rs->left; /* silence before the first frame */
    rs->frac = 0;
}

void aaud_resampler_destroy(aaud_resampler *rs) {
    if (!rs) return;
    aaud_free(rs->table);
    aaud_free(rs->weight);
    aaud_free(rs->hist);
    aaud_free(rs);
}

uint32_t aaud__resampler_pending(const aaud_resampler *rs) { return rs->have > rs->at ? rs->have - rs->at : 0; }

size_t aaud_resampler_max_out(const aaud_resampler *rs, size_t in_frames) {
    uint64_t in, n;
    if (!rs) return 0;
    in = (uint64_t)in_frames + rs->left + rs->right + 2;
    if (in < in_frames || in > UINT64_MAX / rs->up - 1) return SIZE_MAX;
    n = (in * rs->up) / rs->down + 2;
    return n > SIZE_MAX ? SIZE_MAX : (size_t)n;
}

/* the outputs whose frame `at` comes before frame `end` of hist */
static uint64_t count(const aaud_resampler *rs, uint64_t end) {
    if (end <= rs->at) return 0;
    return ((end - rs->at) * rs->up - rs->frac + rs->down - 1) / rs->down;
}

static void frame(const aaud_resampler *rs, float *out) {
    uint32_t taps = rs->left + 1 + rs->right, ch = rs->channels, c, i;
    const float *h = rs->hist + (size_t)(rs->at - rs->left) * ch;
    double f = (double)rs->frac / rs->up;
    if (rs->quality == AAUD_RESAMPLE_SINC) {
        double sum = 0, w;
        for (i = 0; i < taps; i++) {
            double d = (double)i - rs->left - f, x = (d < 0 ? -d : d) * rs->scale * DENSE;
            uint32_t at = x < LOBES * DENSE ? (uint32_t)x : LOBES * DENSE;
            w = at < LOBES * DENSE ? rs->table[at] + (x - at) * ((double)rs->table[at + 1] - rs->table[at]) : 0;
            rs->weight[i] = (float)w;
            sum += rs->weight[i];
        }
        for (c = 0; c < ch; c++) {
            double y = 0;
            for (i = 0; i < taps; i++) y += (double)h[(size_t)i * ch + c] * rs->weight[i];
            out[c] = aaud__float(y / sum);
        }
        return;
    }
    for (c = 0; c < ch; c++) {
        double a = h[c], b = h[ch + c];
        if (rs->quality == AAUD_RESAMPLE_LINEAR) {
            out[c] = aaud__float(a + (b - a) * f);
        } else { /* Catmull-Rom through b and p, a before and q after */
            double p = h[2 * ch + c], q = h[3 * ch + c];
            out[c] = aaud__float(b + 0.5 * f * (p - a + f * (2 * a - 5 * b + 4 * p - q + f * (3 * (b - p) + q - a))));
        }
    }
}

/* n outputs, and what of the input they leave behind goes */
static void emit(aaud_resampler *rs, float **out, uint64_t n) {
    uint32_t gone;
    while (n--) {
        frame(rs, *out);
        *out += rs->channels;
        rs->frac += rs->down % rs->up;
        rs->at += rs->down / rs->up;
        if (rs->frac >= rs->up) rs->frac -= rs->up, rs->at++;
    }
    gone = aaud__min(rs->at - rs->left, rs->have);
    if (!gone) return;
    rs->have -= gone;
    rs->at -= gone;
    aaud__move(rs->hist, rs->hist + (size_t)gone * rs->channels, (size_t)rs->have * rs->channels * sizeof(float));
}

int aaud_resampler_process(aaud_resampler *rs, const float *in, size_t in_frames, float *out, size_t out_cap, size_t *out_frames) {
    uint64_t n;
    size_t i;
    if (!out_frames) return AAUD_ERR_ARG;
    *out_frames = 0;
    if (!rs || (in_frames && !in) || (out_cap && !out)) return AAUD_ERR_ARG;
    if (in_frames > SIZE_MAX / (AAUD_MAX_CHANNELS * sizeof(float)) || (uint64_t)in_frames > (uint64_t)1 << 40) return AAUD_ERR_LIMIT;
    if (rs->up == rs->down) {
        if (in_frames > out_cap) return AAUD_ERR_OVERFLOW;
        for (i = 0; i < in_frames * rs->channels; i++) out[i] = aaud__finite(in[i]);
        *out_frames = in_frames;
        return AAUD_OK;
    }
    n = (uint64_t)rs->have + in_frames;
    n = n > rs->right ? count(rs, n - rs->right) : 0;
    if (n > out_cap) return AAUD_ERR_OVERFLOW;
    *out_frames = (size_t)n;
    while (in_frames) {
        uint32_t take = rs->cap - rs->have;
        float *to = rs->hist + (size_t)rs->have * rs->channels;
        if (take > in_frames) take = (uint32_t)in_frames;
        for (i = 0; i < (size_t)take * rs->channels; i++) to[i] = aaud__finite(in[i]);
        in += (size_t)take * rs->channels;
        in_frames -= take;
        rs->have += take;
        emit(rs, &out, rs->have > rs->right ? count(rs, rs->have - rs->right) : 0);
    }
    return AAUD_OK;
}

int aaud_resampler_flush(aaud_resampler *rs, float *out, size_t out_cap, size_t *out_frames) {
    uint64_t n;
    if (!out_frames) return AAUD_ERR_ARG;
    *out_frames = 0;
    if (!rs || (out_cap && !out)) return AAUD_ERR_ARG;
    n = count(rs, rs->have);
    if (n > out_cap) return AAUD_ERR_OVERFLOW;
    aaud__zero(rs->hist + (size_t)rs->have * rs->channels, (size_t)rs->right * rs->channels * sizeof(float));
    emit(rs, &out, n);
    *out_frames = (size_t)n;
    aaud_resampler_reset(rs);
    return AAUD_OK;
}

/* ---------------------------------------------------------------- meter, limiter, sine */

int aaud_meter(const float *pcm, uint32_t channels, size_t frames, aaud_meter_info *out) {
    double sum[8] = {0}, all = 0;
    size_t i;
    uint32_t c;
    if (!out) return AAUD_ERR_ARG;
    aaud__zero(out, sizeof *out);
    if (channels < 1 || channels > AAUD_MAX_CHANNELS || (frames && !pcm)) return AAUD_ERR_ARG;
    for (i = 0; i < frames; i++) {
        for (c = 0; c < channels; c++) {
            float x = *pcm++, y = aaud__finite(x);
            if (y < 0) y = -y;
            if (y > out->ch_peak[c]) out->ch_peak[c] = y;
            if (!(x > -1.0f && x < 1.0f)) out->ch_clipped[c]++;
            sum[c] += (double)y * y;
        }
    }
    out->channels = channels;
    for (c = 0; c < channels; c++) {
        all += sum[c];
        if (frames) out->ch_rms[c] = aaud__float(aaud__sqrt(sum[c] / (double)frames));
        out->ch_peak_dbfs[c] = (float)aaud__dbfs(out->ch_peak[c]);
        out->ch_rms_dbfs[c] = (float)aaud__dbfs(out->ch_rms[c]);
        out->clipped_samples += out->ch_clipped[c];
        if (out->ch_peak[c] > out->peak) out->peak = out->ch_peak[c];
    }
    if (frames) out->rms = aaud__float(aaud__sqrt(all / ((double)frames * channels)));
    out->peak_dbfs = (float)aaud__dbfs(out->peak);
    out->rms_dbfs = (float)aaud__dbfs(out->rms);
    return AAUD_OK;
}

int aaud_limit(float *pcm, uint32_t channels, size_t frames, float ceiling) {
    double top = ceiling, knee = 0.8 * top, room = top - knee;
    size_t i;
    if (channels < 1 || channels > AAUD_MAX_CHANNELS || (frames && !pcm) || !(ceiling > 0 && ceiling <= 1)) return AAUD_ERR_ARG;
    if (frames > SIZE_MAX / (AAUD_MAX_CHANNELS * sizeof(float))) return AAUD_ERR_ARG;
    for (i = 0; i < frames * channels; i++) {
        float x = aaud__finite(pcm[i]);
        double y = x < 0 ? -(double)x : x;
        if (y > knee) {
            double over = y - knee;
            float bent = (float)(knee + room * over / (room + over)); /* slope 1 at the knee, ceiling at infinity */
            if (bent > ceiling || pcm[i] - pcm[i] != 0) bent = ceiling;
            x = x < 0 ? -bent : bent;
        }
        pcm[i] = x;
    }
    return AAUD_OK;
}

int aaud_tone_gen(float *pcm, uint32_t channels, size_t frames, uint32_t rate, float freq_hz, float amp, double *phase_io) {
    double phase = phase_io ? *phase_io : 0, step;
    size_t i;
    uint32_t c;
    if (!aaud__good_shape(rate, channels) || (frames && !pcm) || !(freq_hz >= 0 && freq_hz <= (float)rate / 2) || !(amp >= -3.4e38f && amp <= 3.4e38f))
        return AAUD_ERR_ARG;
    if (!(phase >= 0 && phase < 1)) {
        if (phase > -1e15 && phase < 1e15) phase -= (double)(int64_t)phase;
        else phase = 0; /* NaN, too */
        if (phase < 0) phase += 1;
        if (!(phase < 1)) phase = 0;
    }
    step = (double)freq_hz / rate;
    for (i = 0; i < frames; i++) {
        float y = aaud__float(amp * aaud__sin_turn(phase));
        for (c = 0; c < channels; c++) *pcm++ = y;
        phase += step;
        if (phase >= 1) phase -= 1;
    }
    if (phase_io) *phase_io = phase;
    return AAUD_OK;
}
