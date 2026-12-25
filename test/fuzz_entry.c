/*
 * fuzz_entry.c - one input is a row of frames [what][how][length][length bytes]: each does something to a ring, a
 * resampler, two streams of the null device or a WAV file, which live until the input ends. The top bit of `what` makes
 * the allocation number `how` fail. Whatever comes, promises are kept and no memory is left.
 */
#include "aaud_internal.h"

#include <stdio.h>
#include <stdlib.h>

int ac_fuzz_target(const uint8_t *data, size_t size);

#ifdef AAUD_TEST_ALLOC
extern int aaud_test_fail_at, aaud_test_live; /* test_audio.c */

#define MUST(x) ((x) ? (void)0 : (printf("fuzz_entry.c:%d: %s\n", __LINE__, #x), fflush(stdout), abort()))
#define ROOM 131072u /* samples: 64 KiB of mono floats as 8 channels */

typedef struct all {
    aaud_ring *ring;
    aaud_resampler *rs;
    aaud_stream *out, *in;
    float a[ROOM], b[ROOM];
} all;

static uint32_t word(const uint8_t *p, size_t n, size_t at) { return at + 1 < n ? p[at] | (uint32_t)p[at + 1] << 8 : 0; }
static uint32_t rate_of(uint32_t x) { return x & 1 ? 8000 + x * 6 : (x & 6) == 2 ? 44100 : (x & 6) == 4 ? 48000 : x * 7; }

static void wav(const uint8_t *p, size_t n) {
    aaud_wav_info w, again;
    float *pcm = 0, *same = 0;
    uint8_t *file = 0;
    size_t frames = 0, len = 0, m = 0;
    int rc = aaud_wav_probe(p, n, &w);
    MUST(rc || (w.channels && w.data_offset <= n && w.avail_frames <= w.frames && w.avail_frames * w.frame_bytes <= n - w.data_offset));
    rc = aaud_wav_decode_f32(p, n, &w, &pcm, &frames);
    MUST((rc == AAUD_OK) == (pcm != 0) && (rc || frames == w.avail_frames));
    if (!rc && !aaud_wav_encode(pcm, w.rate, w.channels, AAUD_FMT_F32, frames, &file, &len) && !aaud_wav_decode_f32(file, len, &again, &same, &m))
        MUST(m == frames && again.rate == w.rate && !memcmp(pcm, same, m * w.channels * sizeof(float)));
    aaud_free(pcm);
    aaud_free(file);
    aaud_free(same);
}

static void samples(all *x, unsigned how, const uint8_t *p, size_t n) {
    int from = how % 5, to = how / 5 % 5;
    uint32_t seed = how, twin = how, ch = how % 8 + 1, dst = how / 8 % 8 + 1, i;
    size_t count = n / aaud_fmt_bytes(from);
    aaud_meter_info m;
    memcpy(x->b, p, n);
    MUST(!aaud_convert(p, from, x->a, to, count, &seed) && !aaud_convert(x->b, from, x->b, to, count, &twin));
    MUST(!memcmp(x->a, x->b, count * aaud_fmt_bytes(to)) && seed == twin);
    count = n / sizeof(float) / ch;
    memcpy(x->a, p, count * ch * sizeof(float));
    MUST(!aaud_remix(x->a, ch, x->b, dst, count) && !aaud_limit(x->b, dst, count, 0.5f) && !aaud_meter(x->b, dst, count, &m));
    MUST(m.peak <= 0.5f && m.rms <= m.peak * 1.0001f && !m.clipped_samples);
    for (i = 0; i < count * dst; i++) MUST(x->b[i] >= -0.5f && x->b[i] <= 0.5f);
}

static void resample(all *x, unsigned how, const uint8_t *p, size_t n) {
    size_t frames = n / sizeof(float) / 8, got = 0, room;
    if (how & 0x40 || !x->rs) {
        aaud_resampler_destroy(x->rs);
        aaud_resampler_create(rate_of(word(p, n, 0)), rate_of(word(p, n, 2)), how % 8 + 1, how / 8 % 3, &x->rs);
        return;
    }
    if (how & 0x20) aaud_resampler_reset(x->rs);
    room = aaud_resampler_max_out(x->rs, frames);
    if (room > ROOM / 8) room = ROOM / 8;
    memcpy(x->a, p, frames * 8 * sizeof(float)); /* enough for every number of channels */
    if (!aaud_resampler_process(x->rs, x->a, frames, x->b, room, &got)) MUST(got <= room);
    else MUST(!got);
    if (how & 0x80) MUST(aaud_resampler_flush(x->rs, x->b, room, &got) || got <= room);
}

static void streams(all *x, unsigned how, const uint8_t *p, size_t n) {
    uint32_t got = 0, frames = word(p, n, 0) % 2048;
    aaud_cfg cfg;
    aaud_clock_info c;
    if (!x->out || how & 0x80) {
        MUST(!aaud_close(x->in) && !aaud_close(x->out));
        x->in = x->out = 0;
        aaud_cfg_init(&cfg);
        cfg.backend = AAUD_BACKEND_NULL;
        cfg.flags = AAUD_F_MANUAL_PUMP | (how & 1 ? AAUD_F_AUTO_RECOVER : 0) | (how & 2 ? AAUD_F_LOOPBACK_SILENCE : 0);
        cfg.fmt = (int)(word(p, n, 2) % 6);
        cfg.rate = rate_of(word(p, n, 4));
        cfg.channels = word(p, n, 6) % 9;
        cfg.period_frames = word(p, n, 8) % 1024;
        cfg.buffer_frames = word(p, n, 10) % 4096;
        cfg.device_id = how & 4 ? "null:44100" : "null";
        if (aaud_open(&cfg, &x->out)) return;
        cfg.device_id = 0;
        cfg.dir = how & 8 ? AAUD_CAPTURE : AAUD_LOOPBACK;
        cfg.null_source = how & 8 ? 0 : x->out;
        cfg.fmt = (int)(word(p, n, 12) % 5);
        cfg.channels = 2;
        aaud_open(&cfg, &x->in);
        aaud_start(x->out);
        aaud_start(x->in ? x->in : x->out);
        return;
    }
    switch (how % 8) {
    case 0: aaud_write(x->out, x->a, frames < ROOM / 8 ? frames : 0, &got); break;
    case 1: aaud_null_pump(x->out, frames); break;
    case 2: aaud_null_pump(x->in, frames); break;
    case 3: aaud_read(x->in, x->b, frames < ROOM / 8 ? frames : 0, &got); break;
    case 4: aaud_null_inject_disconnect(how & 8 ? x->in : x->out); break;
    case 5: aaud_flush(how & 8 ? x->in : x->out); break;
    case 6: aaud_stop(how & 8 ? x->in : x->out); break;
    default: aaud_start(how & 8 ? x->in : x->out);
    }
    MUST(got <= frames && !aaud_clock(x->out, &c) && c.hw_frames <= c.frames_transferred);
}

static void ring(all *x, unsigned how, const uint8_t *p, size_t n) {
    uint32_t was, k = word(p, n, 0) % ROOM;
    if (!x->ring) {
        aaud_ring_create(word(p, n, 0) % 1000, 4, &x->ring);
        return;
    }
    was = aaud_ring_avail_read(x->ring);
    memcpy(x->a, p, n);
    if (how & 1) MUST(aaud_ring_read(x->ring, x->b, k) == (k < was ? k : was));
    else MUST(aaud_ring_write(x->ring, x->a, (uint32_t)n / 4) + was == aaud_ring_avail_read(x->ring));
    MUST(aaud_ring_avail_read(x->ring) + aaud_ring_avail_write(x->ring) == aaud_ring_capacity(x->ring));
}

int ac_fuzz_target(const uint8_t *data, size_t size) {
    static all x;
    int before = aaud_test_live;
    while (size >= 4) {
        size_t n = data[2] | (size_t)data[3] << 8;
        unsigned how = data[1];
        if (n > size - 4) n = size - 4;
        aaud_test_fail_at = data[0] & 0x80 ? (int)how % 16 + 1 : 0;
        switch (data[0] % 5) {
        case 0: wav(data + 4, n); break;
        case 1: samples(&x, how, data + 4, n); break;
        case 2: resample(&x, how, data + 4, n); break;
        case 3: streams(&x, how, data + 4, n); break;
        default: ring(&x, how, data + 4, n);
        }
        data += 4 + n;
        size -= 4 + n;
    }
    aaud_test_fail_at = 0;
    aaud_ring_destroy(x.ring);
    aaud_resampler_destroy(x.rs);
    MUST(!aaud_close(x.in) && !aaud_close(x.out) && aaud_test_live == before);
    memset(&x, 0, sizeof x);
    return 0;
}
#endif
