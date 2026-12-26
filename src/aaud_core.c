/*
 * aaud_core.c - names, the lock-free ring, the state of streams, the way of samples between a stream and its device, and
 * the few calls of POSIX that the backends for Linux, macOS and the null device share.
 */
#if !defined(_WIN32) && !defined(__wasm__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#include "aaud_internal.h"

const char *aaud_version(void) { return AAUD_VERSION; }

const char *aaud_strerror(int rc) {
    static const char *const TEXT[] = {"no error",
                                       "invalid argument",
                                       "out of memory",
                                       "no such audio device",
                                       "the audio device is in use",
                                       "the audio device was disconnected",
                                       "not a valid format",
                                       "input or output failed",
                                       "not supported",
                                       "not possible in this state",
                                       "over a limit",
                                       "the output does not fit"};
    return rc <= 0 && rc >= AAUD_ERR_OVERFLOW ? TEXT[-rc] : "unknown error";
}

const char *aaud_backend_name(int b) {
    static const char *const NAME[] = {"auto", "null", "wasapi", "alsa", "coreaudio"};
    return b >= 0 && b <= AAUD_BACKEND_COREAUDIO ? NAME[b] : "unknown";
}

void *aaud__calloc(uint64_t count, uint64_t size) {
    uint64_t n;
    void *p;
    if (count && size > (uint64_t)(SIZE_MAX / 2) / count) return 0;
    n = count * size;
    p = aaud__alloc((size_t)(n ? n : 1));
    if (p) aaud__zero(p, (size_t)(n ? n : 1));
    return p;
}

void aaud_free(void *p) {
    if (p) aaud__release(p);
}

size_t aaud__utf8_cut(const char *s, size_t n, size_t max) {
    if (n <= max) return n;
    while (max && ((unsigned char)s[max] & 0xc0) == 0x80) max--;
    return max;
}

/* ---------------------------------------------------------------- the ring */

/* Positions run free over 2^32; the capacity is a power of two, so they stay right when they wrap. Each has a cache
 * line of its own. */
struct aaud_ring {
    uint8_t *data;
    uint32_t mask, frame_bytes;
    char pad0[64];
    uint32_t head; /* written so far: the writer's */
    char pad1[64];
    uint32_t tail; /* read so far: the reader's */
    char pad2[64];
};

int aaud_ring_create(uint32_t min_frames, uint32_t frame_bytes, aaud_ring **out) {
    aaud_ring *r;
    uint32_t cap = 1;
    if (!out) return AAUD_ERR_ARG;
    *out = 0;
    if (!min_frames || !frame_bytes) return AAUD_ERR_ARG;
    if (min_frames > AAUD_MAX_RING_FRAMES) return AAUD_ERR_LIMIT;
    while (cap < min_frames) cap <<= 1;
    if ((uint64_t)cap * frame_bytes > AAUD_MAX_RING_BYTES) return AAUD_ERR_LIMIT;
    r = (aaud_ring *)aaud__calloc(1, sizeof *r);
    if (!r) return AAUD_ERR_NOMEM;
    r->data = (uint8_t *)aaud__calloc(cap, frame_bytes);
    if (!r->data) {
        aaud__release(r);
        return AAUD_ERR_NOMEM;
    }
    r->mask = cap - 1;
    r->frame_bytes = frame_bytes;
    *out = r;
    return AAUD_OK;
}

void aaud_ring_destroy(aaud_ring *r) {
    if (!r) return;
    aaud__release(r->data);
    aaud__release(r);
}

void aaud_ring_reset(aaud_ring *r) {
    if (!r) return;
    AAUD_STORE(&r->head, 0u);
    AAUD_STORE(&r->tail, 0u);
}

uint32_t aaud_ring_capacity(const aaud_ring *r) { return r ? r->mask + 1 : 0; }

/* tail first: head only grows, so the difference is never negative; for a third thread it may be too large */
uint32_t aaud_ring_avail_read(const aaud_ring *r) {
    uint32_t tail, used;
    if (!r) return 0;
    tail = AAUD_LOAD(&r->tail);
    used = AAUD_LOAD(&r->head) - tail;
    return aaud__min(used, r->mask + 1);
}

uint32_t aaud_ring_avail_write(const aaud_ring *r) { return r ? r->mask + 1 - aaud_ring_avail_read(r) : 0; }

/* the bytes of `frames` frames at position pos, and how many of them come before the end of the memory */
static uint8_t *ring_at(const aaud_ring *r, uint32_t pos, uint32_t frames, size_t *first, size_t *rest) {
    uint32_t at = pos & r->mask, n = aaud__min(frames, r->mask + 1 - at);
    *first = (size_t)n * r->frame_bytes;
    *rest = (size_t)(frames - n) * r->frame_bytes;
    return r->data + (size_t)at * r->frame_bytes;
}

uint32_t aaud_ring_write(aaud_ring *r, const void *src, uint32_t frames) {
    size_t first, rest;
    uint8_t *to;
    uint32_t head;
    if (!r || !src) return 0;
    frames = aaud__min(frames, aaud_ring_avail_write(r));
    if (!frames) return 0;
    head = AAUD_LOAD(&r->head);
    to = ring_at(r, head, frames, &first, &rest);
    aaud__copy(to, src, first);
    if (rest) aaud__copy(r->data, (const uint8_t *)src + first, rest);
    AAUD_STORE(&r->head, head + frames);
    return frames;
}

uint32_t aaud_ring_read(aaud_ring *r, void *dst, uint32_t frames) {
    size_t first, rest;
    const uint8_t *from;
    uint32_t tail;
    if (!r || !dst) return 0;
    frames = aaud__min(frames, aaud_ring_avail_read(r));
    if (!frames) return 0;
    tail = AAUD_LOAD(&r->tail);
    from = ring_at(r, tail, frames, &first, &rest);
    aaud__copy(dst, from, first);
    if (rest) aaud__copy((uint8_t *)dst + first, r->data, rest);
    AAUD_STORE(&r->tail, tail + frames);
    return frames;
}

void aaud__ring_drop(aaud_ring *r) { AAUD_STORE(&r->tail, AAUD_LOAD(&r->head)); }

#if !defined(__wasm__) && !defined(AAUD_WASM_HOST)

/* ---------------------------------------------------------------- a loopback timeline without holes */

#define A_DAY (INT64_C(86400) * 1000000000)

/* no two times of one sound: a driver's mistake, or a computer that slept */
static int too_far(int64_t ns) { return ns > A_DAY || ns < -A_DAY; }

static uint64_t frames_ns(uint64_t frames, uint32_t rate) { return aaud__scale(frames, 1000000000u, rate); }

void aaud__gap_start(aaud__gap *g, uint64_t now_ns, uint32_t rate, uint32_t hold_frames) {
    g->end_ns = now_ns;
    g->hold_ns = frames_ns(hold_frames, rate);
    g->rate = rate;
    g->slip = 0;
    g->idle = 1;
}

/* Signed, for a time may come before the one that is reached, also before 0: a computer that has just started may be
 * handed a packet longer than it runs. No more than 10 seconds: the audio thread has a device to look after, and the rest
 * comes with the next silence. */
static uint32_t gap_fill(aaud__gap *g, uint64_t to_ns) {
    int64_t hole = (int64_t)(to_ns - g->end_ns);
    uint64_t n;
    if (hole <= 0) return 0;
    n = aaud__scale((uint64_t)hole, g->rate, 1000000000u);
    if (n > (uint64_t)g->rate * 10) n = (uint64_t)g->rate * 10;
    g->end_ns += frames_ns(n, g->rate);
    return (uint32_t)n;
}

/* A packet may be behind end_ns by slip and jitter: before that there is no silence. */
uint32_t aaud__gap_idle(aaud__gap *g, uint64_t now_ns) {
    uint64_t to_ns = now_ns - g->hold_ns;
    int64_t hole = (int64_t)(to_ns - g->end_ns);
    uint32_t n;
    if (now_ns < g->hold_ns) return 0;
    if (too_far(hole)) { /* on from here */
        g->end_ns = to_ns;
        g->idle = 1;
    }
    if (!g->idle && hole <= g->slip + (int64_t)(g->hold_ns / 2)) return 0;
    n = gap_fill(g, to_ns);
    if (n) g->idle = 1;
    return n;
}

/* end_ns moves by what is delivered and by nothing else, so whatever is missing or too much is known, and goes into the
 * next silence: a thousand of them lose nothing. Packets that follow each other are taken as they come. The clock of the
 * sound card is not the computer's, and what it drifts is no hole: slip follows it, by 1/256 of what is delivered at most.
 * After silence, or when a packet is later than packets jitter, the time before it is filled to the frame. */
uint32_t aaud__gap_packet(aaud__gap *g, uint64_t first_ns, uint32_t frames) {
    uint32_t fill = 0;
    uint64_t length = frames_ns(frames, g->rate);
    int64_t off = (int64_t)(first_ns - g->end_ns), most = g->slip + (int64_t)(length / 256);
    if (too_far(off)) { /* the packet follows the last one */
        first_ns = g->end_ns;
        off = most = g->slip = 0;
    }
    if (g->idle || off > g->slip + (int64_t)(g->hold_ns / 8 * 3)) { /* less than a packet, where hold is two: one is missing */
        fill = gap_fill(g, first_ns);
        g->slip = (int64_t)(first_ns - g->end_ns);
    } else {
        g->slip = off < most ? off : most;
    }
    g->end_ns += length;
    g->idle = 0;
    return fill;
}

/* ---------------------------------------------------------------- between the stream's format and the device's */

static void bridge_free(aaud__bridge *b) {
    aaud_resampler_destroy(b->rs);
    aaud_free(b->raw);
    aaud_free(b->a);
    aaud_free(b->b);
    aaud_free(b->fifo);
    aaud__zero(b, sizeof *b);
}

int aaud__bridge_set(aaud_stream *s, int dev_fmt, uint32_t dev_rate, uint32_t dev_channels) {
    aaud__bridge *b = &s->br;
    const aaud_cfg *c = &s->cfg;
    int play = c->dir == AAUD_PLAY, rc;
    uint32_t period = c->period_frames, most;
    bridge_free(b);
    if (!aaud_fmt_bytes(dev_fmt) || !aaud__good_shape(dev_rate, dev_channels)) return AAUD_ERR_UNSUPPORTED;
    b->dev_fmt = dev_fmt;
    b->dev_rate = dev_rate;
    b->dev_channels = dev_channels;
    b->dev_bytes = aaud_fmt_bytes(dev_fmt) * dev_channels;
    b->active = dev_fmt != c->fmt || dev_rate != c->rate || dev_channels != c->channels;
    if (!b->active) return AAUD_OK;
    rc = aaud_resampler_create(play ? c->rate : dev_rate, play ? dev_rate : c->rate, play ? dev_channels : c->channels, AAUD_RESAMPLE_SINC, &b->rs);
    if (rc) {
        bridge_free(b); /* all of it or nothing */
        return rc;
    }
    most = c->channels > dev_channels ? c->channels : dev_channels;
    b->fifo_cap = aaud_resampler_max_out(b->rs, period);
    b->raw = (uint8_t *)aaud__calloc(b->fifo_cap > period ? b->fifo_cap : period, s->frame_bytes);
    b->a = (float *)aaud__calloc(period, (uint64_t)most * sizeof(float));
    b->b = (float *)aaud__calloc(period, (uint64_t)most * sizeof(float));
    b->fifo = (float *)aaud__calloc(b->fifo_cap, (uint64_t)most * sizeof(float));
    if (b->raw && b->a && b->b && b->fifo) return AAUD_OK;
    bridge_free(b);
    return AAUD_ERR_NOMEM;
}

/* what is inside the bridge, in frames of the stream */
static uint64_t bridge_pending(const aaud_stream *s) {
    const aaud__bridge *b = &s->br;
    uint64_t in;
    if (!b->active) return 0;
    in = aaud__resampler_pending(b->rs);
    if (s->cfg.dir != AAUD_PLAY) return aaud__scale(in, s->cfg.rate, b->dev_rate);
    return in + aaud__scale(b->fifo_n, s->cfg.rate, b->dev_rate);
}

/* ---------------------------------------------------------------- between the audio thread and the program */

static void call_data(aaud_stream *s, void *pcm, uint32_t frames) {
    AAUD_STORE(&s->cb_thread, aaud__self());
    s->cfg.on_data(s->cfg.user, pcm, frames);
    AAUD_STORE(&s->cb_thread, (uint64_t)0);
}

void aaud__event(aaud_stream *s, int evt, int rc) {
    uint64_t before;
    if (!s->cfg.on_event) return;
    before = AAUD_SWAP(&s->cb_thread, aaud__self());
    s->cfg.on_event(s->cfg.user, evt, rc);
    AAUD_STORE(&s->cb_thread, before);
}

int aaud__inside_callback(aaud_stream *s) { return AAUD_LOAD(&s->cb_thread) == aaud__self(); }

/* at most one period, for the device */
static void pull(aaud_stream *s, uint8_t *pcm, uint32_t frames) {
    uint32_t got;
    if (s->cfg.on_data) {
        aaud__silence(pcm, s->cfg.fmt, (size_t)frames * s->cfg.channels);
        call_data(s, pcm, frames);
    } else {
        got = aaud_ring_read(s->ring, pcm, frames);
        if (got) s->fed = 1;
        if (got < frames) {
            aaud__silence(pcm + (size_t)got * s->frame_bytes, s->cfg.fmt, (size_t)(frames - got) * s->cfg.channels);
            if (AAUD_LOAD(&s->drain) == 1) {
                int asked = 1;
                s->drain_at = s->moved + got;
                __atomic_compare_exchange_n(&s->drain, &asked, 2, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE); /* or nobody waits any more */
            } else if (s->fed && !s->starved && !AAUD_LOAD(&s->drain)) {
                s->xruns++;
            }
        }
        s->starved = got < frames;
    }
    s->moved += frames;
}

/* at most one period, from the device */
static void push(aaud_stream *s, const uint8_t *pcm, uint32_t frames) {
    if (s->cfg.on_data) {
        /* the callback may write into its buffer, the device's is not ours: only s->silent and s->br.raw come here */
        call_data(s, (void *)(uintptr_t)pcm, frames);
    } else {
        int over = aaud_ring_write(s->ring, pcm, frames) < frames;
        if (over && !s->starved) s->xruns++;
        s->starved = over;
    }
    s->moved += frames;
}

void aaud__render(aaud_stream *s, void *dev, uint32_t frames) {
    aaud__bridge *b = &s->br;
    uint8_t *to = (uint8_t *)dev;
    while (frames) {
        uint32_t n;
        if (!b->active) {
            n = aaud__min(frames, s->cfg.period_frames);
            pull(s, to, n);
        } else {
            while (!b->fifo_n) { /* ends: every period in brings the output a period nearer */
                size_t got = 0;
                n = s->cfg.period_frames;
                pull(s, b->raw, n);
                aaud_convert(b->raw, s->cfg.fmt, b->a, AAUD_FMT_F32, (size_t)n * s->cfg.channels, 0);
                aaud_remix(b->a, s->cfg.channels, b->b, b->dev_channels, n);
                aaud_resampler_process(b->rs, b->b, n, b->fifo, b->fifo_cap, &got);
                b->fifo_at = 0;
                b->fifo_n = (uint32_t)got;
            }
            n = aaud__min(frames, b->fifo_n);
            aaud_convert(b->fifo + (size_t)b->fifo_at * b->dev_channels, AAUD_FMT_F32, to, b->dev_fmt, (size_t)n * b->dev_channels, 0);
            b->fifo_at += n;
            b->fifo_n -= n;
        }
        to += (size_t)n * b->dev_bytes;
        frames -= n;
    }
}

void aaud__capture(aaud_stream *s, const void *dev, uint32_t frames) {
    aaud__bridge *b = &s->br;
    const uint8_t *from = (const uint8_t *)dev;
    while (frames) {
        uint32_t n = aaud__min(frames, s->cfg.period_frames);
        if (!from && AAUD_LOAD(&s->quit)) return; /* hours of silence after hours of sleep: nobody waits for them */
        if (!b->active) {
            if (from && s->cfg.on_data) aaud__copy(s->silent, from, (size_t)n * s->frame_bytes);
            push(s, from && !s->cfg.on_data ? from : s->silent, n);
            if (s->cfg.on_data) aaud__silence(s->silent, s->cfg.fmt, (size_t)n * s->cfg.channels);
        } else {
            size_t got = 0, at;
            if (from) aaud_convert(from, b->dev_fmt, b->a, AAUD_FMT_F32, (size_t)n * b->dev_channels, 0);
            else aaud__zero(b->a, (size_t)n * b->dev_channels * sizeof(float));
            aaud_remix(b->a, b->dev_channels, b->b, s->cfg.channels, n);
            aaud_resampler_process(b->rs, b->b, n, b->fifo, b->fifo_cap, &got);
            aaud_convert(b->fifo, AAUD_FMT_F32, b->raw, s->cfg.fmt, got * s->cfg.channels, 0);
            for (at = 0; at < got;) {
                uint32_t part = aaud__min((uint32_t)(got - at), s->cfg.period_frames);
                push(s, b->raw + at * s->frame_bytes, part);
                at += part;
            }
        }
        if (from) from += (size_t)n * b->dev_bytes;
        frames -= n;
    }
}

uint32_t aaud__quiet(aaud_stream *s, aaud__gap *g, uint64_t now_ns) {
    uint32_t n;
    if (s->cfg.dir != AAUD_LOOPBACK || !(s->cfg.flags & AAUD_F_LOOPBACK_SILENCE)) return 0;
    if (s->br.dev_rate != g->rate) return 0; /* half a new device: g counts the frames of the old one */
    n = aaud__gap_idle(g, now_ns);
    aaud__capture(s, 0, n);
    return n;
}

void aaud__publish(aaud_stream *s, uint64_t dev_latency, uint64_t ns) {
    uint64_t late = dev_latency ? aaud__scale(dev_latency, s->cfg.rate, s->br.dev_rate) + bridge_pending(s) : bridge_pending(s);
    uint64_t hw = s->cfg.dir != AAUD_PLAY ? s->moved + late : s->moved > late ? s->moved - late : 0;
    uint32_t seq = AAUD_LOAD(&s->seq);
    if (hw < s->hw) hw = s->hw;
    if (s->cfg.dir == AAUD_PLAY && hw > s->moved) hw = s->moved;
    s->hw = hw;
    AAUD_STORE(&s->seq, seq + 1);
    AAUD_STORE(&s->c_moved, s->moved);
    AAUD_STORE(&s->c_hw, hw);
    AAUD_STORE(&s->c_ns, ns);
    AAUD_STORE(&s->c_xruns, s->xruns);
    AAUD_STORE(&s->seq, seq + 2);
}

int aaud__recovering(const aaud_stream *s) { return (s->cfg.flags & AAUD_F_AUTO_RECOVER) && !AAUD_LOAD(&s->quit); }

/* ---------------------------------------------------------------- the interface */

static const aaud__ops *ops_of(int *backend) {
#if defined(_WIN32)
    const int own = AAUD_BACKEND_WASAPI;
#elif defined(__linux__)
    const int own = AAUD_BACKEND_ALSA;
#elif defined(__APPLE__)
    const int own = AAUD_BACKEND_COREAUDIO;
#else
    const int own = -1;
#endif
    if (*backend == AAUD_BACKEND_NULL) return &aaud__null_ops;
    if (*backend == AAUD_BACKEND_AUTO) *backend = own;
#if defined(_WIN32) || defined(__linux__) || defined(__APPLE__)
    if (*backend == own) return &aaud__system_ops;
#endif
    return 0;
}

int aaud_devices(int dir, int backend, aaud_device_info *out, size_t cap, size_t *out_count) {
    const aaud__ops *ops;
    size_t all = 0;
    int rc;
    if (!out_count) return AAUD_ERR_ARG;
    *out_count = 0;
    if (dir < AAUD_PLAY || dir > AAUD_LOOPBACK || backend < 0 || backend > AAUD_BACKEND_COREAUDIO) return AAUD_ERR_ARG;
    ops = ops_of(&backend);
    if (!ops) return AAUD_ERR_UNSUPPORTED;
    if (!out) cap = 0;
    if (cap > AAUD_MAX_DEVICES) cap = AAUD_MAX_DEVICES;
    rc = ops->devices(dir, out, cap, &all);
    if (rc) return rc;
    if (!all) return AAUD_ERR_NO_DEVICE;
    if (all > AAUD_MAX_DEVICES) all = AAUD_MAX_DEVICES;
    *out_count = out && all > cap ? cap : all;
    return out && all > cap ? AAUD_ERR_OVERFLOW : AAUD_OK;
}

void aaud_cfg_init(aaud_cfg *cfg) {
    if (!cfg) return;
    aaud__zero(cfg, sizeof *cfg);
    cfg->dir = AAUD_PLAY;
    cfg->backend = AAUD_BACKEND_AUTO;
    cfg->fmt = AAUD_FMT_F32;
    cfg->rate = 48000;
    cfg->channels = 2;
    cfg->period_frames = 480;
    cfg->buffer_frames = 1920;
}

static int check(const aaud_cfg *c) {
    const uint32_t known = AAUD_F_LOW_LATENCY | AAUD_F_LOOPBACK_SILENCE | AAUD_F_AUTO_RECOVER | AAUD_F_MANUAL_PUMP;
    if (c->dir < AAUD_PLAY || c->dir > AAUD_LOOPBACK || c->backend < 0 || c->backend > AAUD_BACKEND_COREAUDIO) return AAUD_ERR_ARG;
    if (!aaud_fmt_bytes(c->fmt) || !aaud__good_shape(c->rate, c->channels) || (c->flags & ~known)) return AAUD_ERR_ARG;
    if (c->period_frames < AAUD_MIN_PERIOD_FRAMES || c->period_frames > AAUD_MAX_PERIOD_FRAMES) return AAUD_ERR_ARG;
    if (c->buffer_frames < c->period_frames || c->buffer_frames > AAUD_MAX_RING_FRAMES) return AAUD_ERR_ARG;
    if ((c->flags & AAUD_F_MANUAL_PUMP) && c->backend != AAUD_BACKEND_NULL) return AAUD_ERR_ARG;
    if (c->null_source && (c->backend != AAUD_BACKEND_NULL || c->dir != AAUD_LOOPBACK)) return AAUD_ERR_ARG;
    return AAUD_OK;
}

static void destroy(aaud_stream *s) {
    s->ops->close(s);
    bridge_free(&s->br);
    aaud_ring_destroy(s->ring);
    aaud_free(s->silent);
    aaud_free(s);
}

int aaud_open(const aaud_cfg *cfg, aaud_stream **out) {
    aaud_stream *s;
    size_t n = 0;
    int rc, backend;
    const aaud__ops *ops;
    if (!out) return AAUD_ERR_ARG;
    *out = 0;
    if (!cfg) return AAUD_ERR_ARG;
    rc = check(cfg);
    if (rc) return rc;
    backend = cfg->backend;
    ops = ops_of(&backend);
    if (!ops) return AAUD_ERR_UNSUPPORTED;
    if (cfg->device_id)
        while (cfg->device_id[n])
            if (++n >= sizeof s->id) return AAUD_ERR_NO_DEVICE; /* aaud_devices gave no such name */
    s = (aaud_stream *)aaud__calloc(1, sizeof *s);
    if (!s) return AAUD_ERR_NOMEM;
    s->cfg = *cfg;
    s->cfg.backend = backend;
    if (n) aaud__copy(s->id, cfg->device_id, n);
    s->cfg.device_id = s->id;
    s->ops = ops;
    s->frame_bytes = aaud_fmt_bytes(cfg->fmt) * cfg->channels;
    s->silent = (uint8_t *)aaud__calloc(cfg->period_frames, s->frame_bytes);
    rc = s->silent ? AAUD_OK : AAUD_ERR_NOMEM;
    if (!rc) aaud__silence(s->silent, cfg->fmt, (size_t)cfg->period_frames * cfg->channels);
    if (!rc && !cfg->on_data) rc = aaud_ring_create(cfg->buffer_frames, s->frame_bytes, &s->ring);
    if (!rc) rc = ops->open(s);
    if (rc) {
        destroy(s);
        return rc;
    }
    *out = s;
    return AAUD_OK;
}

int aaud_stop(aaud_stream *s) {
    if (!s) return AAUD_ERR_ARG;
    if (aaud__inside_callback(s)) return AAUD_ERR_STATE;
    if (AAUD_LOAD(&s->state) == AAUD_STATE_STOPPED) return AAUD_OK;
    AAUD_STORE(&s->quit, 1);
    s->ops->stop(s);
    AAUD_STORE(&s->state, AAUD_STATE_STOPPED);
    if (s->ring && s->cfg.dir == AAUD_PLAY) aaud__ring_drop(s->ring); /* its reader has ended; aaud_write may go on */
    return AAUD_OK;
}

/* What was recorded and not read is thrown away. The other thread may be in aaud_read, and a ring has one reader: they
 * take turns. The audio thread, which writes, has no part in this. */
static void forget(aaud_stream *s) {
    while (AAUD_SWAP(&s->reading, 1)) aaud__sleep_ms(0);
    aaud__ring_drop(s->ring);
    AAUD_STORE(&s->reading, 0);
}

int aaud_start(aaud_stream *s) {
    int rc, state;
    if (!s) return AAUD_ERR_ARG;
    state = AAUD_LOAD(&s->state); /* once: a stream may recover at any time */
    if (aaud__inside_callback(s) || state == AAUD_STATE_RUNNING) return AAUD_ERR_STATE;
    if (state == AAUD_STATE_DISCONNECTED) aaud_stop(s);
    if (s->ring && s->cfg.dir != AAUD_PLAY) forget(s);
    if (s->br.active) aaud_resampler_reset(s->br.rs);
    s->br.fifo_at = s->br.fifo_n = 0;
    s->moved = s->hw = s->xruns = 0;
    s->fed = s->starved = 0;
    AAUD_STORE(&s->drain, 0);
    AAUD_STORE(&s->quit, 0);
    aaud__publish(s, 0, s->cfg.flags & AAUD_F_MANUAL_PUMP ? 0 : aaud__now_ns());
    AAUD_STORE(&s->state, AAUD_STATE_RUNNING);
    rc = s->ops->start(s);
    if (rc) AAUD_STORE(&s->state, AAUD_STATE_STOPPED);
    return rc;
}

int aaud_close(aaud_stream *s) {
    int rc;
    if (!s) return AAUD_OK;
    rc = aaud_stop(s);
    if (!rc) destroy(s);
    return rc;
}

int aaud_write(aaud_stream *s, const void *pcm, uint32_t frames, uint32_t *written) {
    if (!written) return AAUD_ERR_ARG;
    *written = 0;
    if (!s || (!pcm && frames)) return AAUD_ERR_ARG;
    if (s->cfg.dir != AAUD_PLAY || !s->ring) return AAUD_ERR_STATE;
    if (AAUD_LOAD(&s->state) == AAUD_STATE_DISCONNECTED && !aaud__recovering(s)) return AAUD_ERR_DISCONNECTED;
    *written = aaud_ring_write(s->ring, pcm, frames);
    return AAUD_OK;
}

int aaud_read(aaud_stream *s, void *pcm, uint32_t frames, uint32_t *read_frames) {
    int gone;
    if (!read_frames) return AAUD_ERR_ARG;
    *read_frames = 0;
    if (!s || (!pcm && frames)) return AAUD_ERR_ARG;
    if (s->cfg.dir == AAUD_PLAY || !s->ring) return AAUD_ERR_STATE;
    gone = AAUD_LOAD(&s->state) == AAUD_STATE_DISCONNECTED && !aaud__recovering(s); /* before the read: nothing comes after it */
    if (AAUD_SWAP(&s->reading, 1)) return AAUD_OK; /* all that there was is being thrown away */
    *read_frames = aaud_ring_read(s->ring, pcm, frames);
    AAUD_STORE(&s->reading, 0);
    return gone && frames && !*read_frames ? AAUD_ERR_DISCONNECTED : AAUD_OK;
}

uint32_t aaud_avail(const aaud_stream *s) {
    if (!s || !s->ring) return 0;
    return s->cfg.dir == AAUD_PLAY ? aaud_ring_avail_write(s->ring) : aaud_ring_avail_read(s->ring);
}

int aaud_clock(const aaud_stream *s, aaud_clock_info *out) {
    uint32_t seq;
    uint64_t far;
    if (!out) return AAUD_ERR_ARG;
    aaud__zero(out, sizeof *out);
    if (!s) return AAUD_ERR_ARG;
    do { /* every load acquires: none moves before the first look at seq or behind the second */
        seq = AAUD_LOAD(&s->seq);
        out->frames_transferred = AAUD_LOAD(&s->c_moved);
        out->hw_frames = AAUD_LOAD(&s->c_hw);
        out->monotonic_ns = AAUD_LOAD(&s->c_ns);
        out->xruns = AAUD_LOAD(&s->c_xruns);
    } while ((seq & 1) || seq != AAUD_LOAD(&s->seq));
    far = out->hw_frames > out->frames_transferred ? out->hw_frames - out->frames_transferred : out->frames_transferred - out->hw_frames;
    out->latency_frames = far > UINT32_MAX ? UINT32_MAX : (uint32_t)far;
    out->sample_rate = s->cfg.rate;
    out->state = AAUD_LOAD(&s->state);
    out->backend = s->cfg.backend;
    return AAUD_OK;
}

/* until the audio thread has met the end of what was written, and then until the hardware is there */
static int drain(aaud_stream *s) {
    aaud_clock_info c;
    int manual = (s->cfg.flags & AAUD_F_MANUAL_PUMP) != 0, rc;
    uint64_t limit;
    aaud_clock(s, &c);
    limit = aaud__now_ns() + frames_ns((uint64_t)aaud_ring_avail_read(s->ring) + s->cfg.buffer_frames + c.latency_frames, s->cfg.rate) + 2000000000u;
    AAUD_STORE(&s->drain, 1);
    for (;;) {
        int found = AAUD_LOAD(&s->drain) == 2;
        aaud_clock(s, &c);
        if (found && c.hw_frames >= s->drain_at) return AAUD_OK;
        if (c.state == AAUD_STATE_DISCONNECTED && !aaud__recovering(s)) return AAUD_ERR_DISCONNECTED;
        if (manual) {
            rc = aaud_null_pump(s, s->cfg.period_frames);
            if (rc) return rc;
        } else {
            if (aaud__now_ns() > limit) return AAUD_ERR_IO;
            aaud__sleep_ms(1);
        }
    }
}

int aaud_flush(aaud_stream *s) {
    int rc;
    if (!s) return AAUD_ERR_ARG;
    if (aaud__inside_callback(s) || !s->ring) return AAUD_ERR_STATE;
    if (s->cfg.dir != AAUD_PLAY) {
        forget(s);
        return AAUD_OK;
    }
    if (AAUD_LOAD(&s->state) == AAUD_STATE_STOPPED) return aaud_ring_avail_read(s->ring) ? AAUD_ERR_STATE : AAUD_OK;
    rc = drain(s);
    AAUD_STORE(&s->drain, 0);
    return rc;
}

/* ---------------------------------------------------------------- POSIX */

#ifndef _WIN32
#include <pthread.h>
#include <signal.h>
#include <time.h>

typedef char aaud__handle_fits[sizeof(pthread_t) <= sizeof(uint64_t) ? 1 : -1];

static void *thread_main(void *arg) {
    aaud__thread *t = (aaud__thread *)arg;
    t->fn(t->arg);
    return 0;
}

int aaud__thread_start(aaud__thread *t, void (*fn)(void *), void *arg) {
    pthread_t h;
    sigset_t all, before;
    int rc;
    t->fn = fn;
    t->arg = arg;
    sigfillset(&all); /* signals are the program's: none is delivered to this thread */
    pthread_sigmask(SIG_SETMASK, &all, &before);
    rc = pthread_create(&h, 0, thread_main, t);
    pthread_sigmask(SIG_SETMASK, &before, 0);
    if (rc) return AAUD_ERR_NOMEM;
    memcpy(&t->handle, &h, sizeof h);
    return AAUD_OK;
}

void aaud__thread_join(aaud__thread *t) {
    pthread_t h;
    memcpy(&h, &t->handle, sizeof h);
    pthread_join(h, 0);
}

uint64_t aaud__self(void) { return (uint64_t)(uintptr_t)pthread_self(); }

uint64_t aaud__now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

void aaud__sleep_ms(uint32_t ms) {
    struct timespec t;
    t.tv_sec = (time_t)(ms / 1000);
    t.tv_nsec = (long)(ms % 1000) * 1000000;
    nanosleep(&t, 0);
}
#endif
#endif
