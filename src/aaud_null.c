/*
 * aaud_null.c - the virtual sound card: a stream like any other, with a thread that keeps real time or, with
 * AAUD_F_MANUAL_PUMP, moved by aaud_null_pump alone. What a playing stream plays can be heard by one loopback stream
 * through a bus, which belongs to both: they may be closed in any order. No state outside the streams.
 */
#include "aaud_internal.h"

#if !defined(__wasm__) && !defined(AAUD_WASM_HOST)

#define FIXED_ID "null:44100"
#define AWAY_MS 100 /* how long the threaded device stays away after a disconnection */

enum { FREE = 0, LIVE = 1, TAKEN = 2 }; /* a bus without listener, with one that runs, with one that does not */

typedef struct bus {
    int refs, listener; /* atomic */
    uint32_t lost;      /* atomic: times that the listener was too slow */
    aaud_ring *ring;    /* made by the first listener, used by the player only while LIVE */
    int fmt;
    uint32_t rate, channels, period;
} bus;

typedef struct device {
    aaud__thread thread;
    int threaded; /* a thread is to be joined */
    int pull;     /* atomic: the cable is to be pulled */
    bus *line;
    int fmt; /* its format */
    uint32_t rate, channels;
    uint8_t *block; /* one period in it */
    float *tone;
    double phase;
    uint64_t frames; /* that the device moved since the start */
    uint32_t lost;
    aaud__gap gap;
} device;

static void bus_leave(bus *b) {
    if (!b || AAUD_ADD(&b->refs, -1)) return;
    aaud_ring_destroy(b->ring);
    aaud_free(b);
}

static int null_devices(int dir, aaud_device_info *out, size_t cap, size_t *count) {
    static const char *const NAME[3] = {"Virtual output", "Virtual microphone", "Virtual loopback"};
    size_t i;
    *count = 2;
    for (i = 0; i < cap && i < 2; i++) {
        aaud__zero(out + i, sizeof *out);
        aaud__copy(out[i].id, FIXED_ID, i ? sizeof FIXED_ID : 4);
        aaud__copy(out[i].name, NAME[dir], strlen(NAME[dir]));
        if (i) aaud__copy(out[i].name + strlen(NAME[dir]), " (44100 Hz)", 11);
        out[i].dir = dir;
        out[i].backend = AAUD_BACKEND_NULL;
        out[i].is_default = !i;
        out[i].rate = i ? 44100 : 48000;
        out[i].channels = 2;
    }
    return AAUD_OK;
}

static int null_listen(aaud_stream *s, device *d) {
    aaud_stream *from = s->cfg.null_source;
    int nobody = FREE;
    uint64_t room;
    bus *b;
    if (from->cfg.backend != AAUD_BACKEND_NULL || from->cfg.dir != AAUD_PLAY) return AAUD_ERR_ARG;
    b = ((device *)from->be)->line;
    if (!__atomic_compare_exchange_n(&b->listener, &nobody, TAKEN, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return AAUD_ERR_BUSY;
    AAUD_ADD(&b->refs, 1);
    d->line = b;
    if (b->ring) return AAUD_OK;
    /* a second or more, and all that a flush gives: what is written, and the period that ends it */
    room = aaud__scale((uint64_t)aaud_ring_capacity(from->ring) + from->cfg.buffer_frames, b->rate, from->cfg.rate);
    if (room < b->rate) room = b->rate;
    if (room > AAUD_MAX_RING_FRAMES) room = AAUD_MAX_RING_FRAMES;
    return aaud_ring_create((uint32_t)room, aaud_fmt_bytes(b->fmt) * b->channels, &b->ring);
}

static int null_open(aaud_stream *s) {
    int fixed = !strcmp(s->id, FIXED_ID), rc;
    int fmt = fixed ? (int)AAUD_FMT_S16 : s->cfg.fmt;
    uint32_t rate = fixed ? 44100 : s->cfg.rate, channels = fixed ? 2 : s->cfg.channels;
    device *d;
    if (!fixed && s->id[0] && strcmp(s->id, "null") != 0) return AAUD_ERR_NO_DEVICE;
    d = (device *)aaud__calloc(1, sizeof *d);
    if (!d) return AAUD_ERR_NOMEM;
    s->be = d;
    if (s->cfg.dir == AAUD_PLAY) {
        d->line = (bus *)aaud__calloc(1, sizeof *d->line);
        if (!d->line) return AAUD_ERR_NOMEM;
        d->line->refs = 1;
        d->line->fmt = fmt;
        d->line->rate = rate;
        d->line->channels = channels;
        d->line->period = (uint32_t)aaud__scale(s->cfg.period_frames, rate, s->cfg.rate);
    } else if (s->cfg.null_source) {
        rc = null_listen(s, d);
        if (rc) return rc;
        fmt = d->line->fmt;
        rate = d->line->rate;
        channels = d->line->channels;
    }
    d->fmt = fmt;
    d->rate = rate;
    d->channels = channels;
    rc = aaud__bridge_set(s, fmt, rate, channels);
    if (rc) return rc;
    d->block = (uint8_t *)aaud__calloc(s->cfg.period_frames, s->br.dev_bytes);
    d->tone = (float *)aaud__calloc(s->cfg.period_frames, (uint64_t)channels * sizeof(float));
    return d->block && d->tone ? AAUD_OK : AAUD_ERR_NOMEM;
}

static void null_close(aaud_stream *s) {
    device *d = (device *)s->be;
    if (!d) return;
    if (d->line && s->cfg.dir == AAUD_LOOPBACK) AAUD_STORE(&d->line->listener, (int)FREE);
    bus_leave(d->line);
    aaud_free(d->block);
    aaud_free(d->tone);
    aaud_free(d);
}

/* ---------------------------------------------------------------- moving frames, in the device's count */

/* what there is on the bus, at most n */
static uint32_t hear(aaud_stream *s, device *d, uint32_t n) {
    uint32_t got, all = 0, lost;
    if (!d->line) return 0;
    while (all < n && (got = aaud_ring_read(d->line->ring, d->block, aaud__min(n - all, s->cfg.period_frames))) > 0) {
        aaud__capture(s, d->block, got);
        all += got;
    }
    lost = AAUD_LOAD(&d->line->lost);
    if (lost != d->lost) s->xruns++;
    d->lost = lost;
    return all;
}

static void move(aaud_stream *s, device *d, uint32_t frames) {
    uint32_t n;
    d->frames += frames;
    if (s->cfg.dir == AAUD_LOOPBACK) {
        n = hear(s, d, frames);
        if (n < frames && (s->cfg.flags & AAUD_F_LOOPBACK_SILENCE)) aaud__capture(s, 0, frames - n);
        return;
    }
    for (; frames; frames -= n) {
        n = aaud__min(frames, s->cfg.period_frames);
        if (s->cfg.dir == AAUD_CAPTURE) {
            aaud_tone_gen(d->tone, s->br.dev_channels, n, s->br.dev_rate, 440.0f, 0.25f, &d->phase);
            aaud_convert(d->tone, AAUD_FMT_F32, d->block, s->br.dev_fmt, (size_t)n * s->br.dev_channels, 0);
            aaud__capture(s, d->block, n);
        } else {
            aaud__render(s, d->block, n);
            if (AAUD_LOAD(&d->line->listener) == LIVE && aaud_ring_write(d->line->ring, d->block, n) < n) AAUD_ADD(&d->line->lost, 1u);
        }
    }
}

static void lose(aaud_stream *s) {
    AAUD_STORE(&s->state, AAUD_STATE_DISCONNECTED);
    aaud__event(s, AAUD_EVT_DISCONNECTED, AAUD_ERR_DISCONNECTED);
}

/* the cable is in again: like a new device, with nothing left of the old one's conversion */
static int find_again(aaud_stream *s) {
    device *d = (device *)s->be;
    int rc = aaud__bridge_set(s, d->fmt, d->rate, d->channels);
    if (rc) return rc;
    AAUD_STORE(&s->state, AAUD_STATE_RUNNING);
    aaud__event(s, AAUD_EVT_RECOVERED, AAUD_OK);
    return AAUD_OK;
}

/* ---------------------------------------------------------------- in real time */

static void listen_live(aaud_stream *s, device *d) {
    uint64_t now = aaud__now_ns();
    uint32_t rate = s->br.dev_rate, n = d->line ? aaud_ring_avail_read(d->line->ring) : 0;
    if (s->cfg.flags & AAUD_F_LOOPBACK_SILENCE) {
        uint32_t quiet = n ? aaud__gap_packet(&d->gap, now - aaud__scale(n, 1000000000u, rate), n) : aaud__gap_idle(&d->gap, now);
        aaud__capture(s, 0, quiet);
    }
    if (n) hear(s, d, n);
    aaud__publish(s, 0, now);
}

static void null_thread(void *arg) {
    aaud_stream *s = (aaud_stream *)arg;
    device *d = (device *)s->be;
    uint32_t rate = d->rate, period = (uint32_t)aaud__scale(s->cfg.period_frames, rate, s->cfg.rate), i;
    uint64_t start = aaud__now_ns(), done = 0;
    uint32_t hold = d->line ? 2 * d->line->period : 0; /* the player gives a period at once */
    aaud__gap_start(&d->gap, start, rate, hold < rate / 50 ? rate / 50 : hold);
    while (!AAUD_LOAD(&s->quit)) {
        if (AAUD_SWAP(&d->pull, 0)) {
            lose(s);
            if (!aaud__recovering(s)) return;
            do {
                for (i = 0; i < AWAY_MS && !AAUD_LOAD(&s->quit); i++) aaud__sleep_ms(1);
            } while (!AAUD_LOAD(&s->quit) && find_again(s));
            start = aaud__now_ns();
            done = 0;
        } else if (s->cfg.dir == AAUD_LOOPBACK) {
            listen_live(s, d);
        } else if (aaud__scale(aaud__now_ns() - start, rate, 1000000000u) >= done + period) {
            move(s, d, period);
            done += period;
            aaud__publish(s, 0, aaud__now_ns());
            continue;
        }
        aaud__sleep_ms(1);
    }
}

static int null_start(aaud_stream *s) {
    device *d = (device *)s->be;
    int rc;
    if (!s->br.dev_rate) { /* there was no memory to find it again */
        rc = aaud__bridge_set(s, d->fmt, d->rate, d->channels);
        if (rc) return rc;
    }
    d->frames = 0;
    d->phase = 0;
    AAUD_STORE(&d->pull, 0);
    if (d->line && s->cfg.dir == AAUD_LOOPBACK) {
        aaud__ring_drop(d->line->ring);
        d->lost = AAUD_LOAD(&d->line->lost);
        AAUD_STORE(&d->line->listener, (int)LIVE);
    }
    if (s->cfg.flags & AAUD_F_MANUAL_PUMP) return AAUD_OK;
    rc = aaud__thread_start(&d->thread, null_thread, s);
    d->threaded = !rc;
    return rc;
}

static void null_stop(aaud_stream *s) {
    device *d = (device *)s->be;
    if (d->threaded) aaud__thread_join(&d->thread);
    d->threaded = 0;
    if (d->line && s->cfg.dir == AAUD_LOOPBACK) AAUD_STORE(&d->line->listener, (int)TAKEN);
}

const aaud__ops aaud__null_ops = {null_devices, null_open, null_start, null_stop, null_close};

/* ---------------------------------------------------------------- the interface */

int aaud_null_pump(aaud_stream *s, uint32_t frames) {
    device *d;
    int state, rc;
    if (!s || s->cfg.backend != AAUD_BACKEND_NULL) return AAUD_ERR_ARG;
    state = AAUD_LOAD(&s->state);
    if (!(s->cfg.flags & AAUD_F_MANUAL_PUMP) || state == AAUD_STATE_STOPPED || aaud__inside_callback(s)) return AAUD_ERR_STATE;
    d = (device *)s->be;
    if (state == AAUD_STATE_DISCONNECTED) {
        if (!aaud__recovering(s)) return AAUD_ERR_DISCONNECTED;
        rc = find_again(s);
        if (rc) return rc;
    }
    move(s, d, frames);
    aaud__publish(s, 0, aaud__scale(d->frames, 1000000000u, s->br.dev_rate));
    return AAUD_OK;
}

int aaud_null_inject_disconnect(aaud_stream *s) {
    if (!s || s->cfg.backend != AAUD_BACKEND_NULL) return AAUD_ERR_ARG;
    if (AAUD_LOAD(&s->state) != AAUD_STATE_RUNNING || aaud__inside_callback(s)) return AAUD_ERR_STATE;
    if (s->cfg.flags & AAUD_F_MANUAL_PUMP) lose(s);
    else AAUD_STORE(&((device *)s->be)->pull, 1);
    return AAUD_OK;
}

#endif
