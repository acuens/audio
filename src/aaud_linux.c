/*
 * aaud_linux.c - Linux: ALSA, found at run time. libasound.so.2 also leads to PipeWire and PulseAudio where they run.
 * Nothing of ALSA is needed to compile or to link; without the library every call says AAUD_ERR_NO_DEVICE.
 *
 * aaud_open opens the device, a thread per running stream moves the frames. The device is never blocking: the thread
 * looks at least every 50 ms whether it is to end.
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#include "aaud_internal.h"

#ifdef __linux__
#include <dlfcn.h>
#include <errno.h>
#include <stdarg.h>
#include <stdlib.h>

typedef struct snd_pcm snd_pcm;
typedef struct snd_hw_params snd_hw_params;
typedef unsigned long uframes;
typedef long sframes;
typedef void (*error_handler)(const char *file, int line, const char *function, int err, const char *fmt, va_list args);

enum { PLAYBACK = 0, RECORDING = 1, NONBLOCK = 1, INTERLEAVED = 3 };                                     /* snd_pcm_stream_t, mode, access */
static const int ALSA_FMT[] = {14, 2, 32, 10, 1};                                                       /* by aaud_fmt: snd_pcm_format_t */
static const int NATIVE[] = {AAUD_FMT_S32, AAUD_FMT_S24, AAUD_FMT_S16, AAUD_FMT_F32, AAUD_FMT_U8};      /* the order in which we ask a card */

#define ALSA_FUNCTIONS(X) \
    X(int, pcm_open, (snd_pcm **, const char *, int, int)) \
    X(int, pcm_close, (snd_pcm *)) \
    X(int, pcm_set_params, (snd_pcm *, int, int, unsigned, unsigned, int, unsigned)) \
    X(int, pcm_get_params, (snd_pcm *, uframes *, uframes *)) \
    X(int, pcm_hw_params_malloc, (snd_hw_params **)) \
    X(void, pcm_hw_params_free, (snd_hw_params *)) \
    X(int, pcm_hw_params_any, (snd_pcm *, snd_hw_params *)) \
    X(int, pcm_hw_params_set_access, (snd_pcm *, snd_hw_params *, int)) \
    X(int, pcm_hw_params_set_format, (snd_pcm *, snd_hw_params *, int)) \
    X(int, pcm_hw_params_set_channels_near, (snd_pcm *, snd_hw_params *, unsigned *)) \
    X(int, pcm_hw_params_set_rate_near, (snd_pcm *, snd_hw_params *, unsigned *, int *)) \
    X(int, pcm_hw_params_set_buffer_size_near, (snd_pcm *, snd_hw_params *, uframes *)) \
    X(int, pcm_hw_params_set_period_size_near, (snd_pcm *, snd_hw_params *, uframes *, int *)) \
    X(int, pcm_hw_params, (snd_pcm *, snd_hw_params *)) \
    X(int, pcm_prepare, (snd_pcm *)) \
    X(int, pcm_start, (snd_pcm *)) \
    X(int, pcm_drop, (snd_pcm *)) \
    X(int, pcm_wait, (snd_pcm *, int)) \
    X(sframes, pcm_avail_update, (snd_pcm *)) \
    X(int, pcm_delay, (snd_pcm *, sframes *)) \
    X(sframes, pcm_writei, (snd_pcm *, const void *, uframes)) \
    X(sframes, pcm_readi, (snd_pcm *, void *, uframes)) \
    X(int, pcm_recover, (snd_pcm *, int, int)) \
    X(int, device_name_hint, (int, const char *, void ***)) \
    X(char *, device_name_get_hint, (const void *, const char *)) \
    X(int, device_name_free_hint, (void **))

typedef struct alsa {
    void *dll;
#define X(type, name, args) type(*name) args;
    ALSA_FUNCTIONS(X)
#undef X
    error_handler (*set_local)(error_handler); /* may be missing */
} alsa;

typedef struct span { /* of a recording, not yet delivered: what one look has found */
    sframes frames;
    uint64_t first; /* the time of its first frame */
} span;
#define SPANS 64

typedef struct card {
    alsa a;
    aaud__thread thread;
    int threaded;
    snd_pcm *pcm; /* NULL after a disconnection */
    uint32_t chunk; /* most frames that are rendered at once */
    uint8_t *block; /* for a recording it has room for all that waits in the card */
    uint32_t left, left_at; /* in block: rendered and not yet taken, or read and not yet delivered */
    int started;
    aaud__gap gap;
    sframes room, waiting; /* its buffer; the frames of all spans that are not in block */
    span wait[SPANS];
    int spans;
    uint64_t period;
    uint64_t until, seen, looked; /* when the last frame came; the last look that found one, and the last of all */
    int doubt; /* the last span seems to have come later than until */
} card;

/* ALSA writes to stderr what it does not like; a library has no business there */
static void quiet(const char *file, int line, const char *function, int err, const char *fmt, va_list args) {
    (void)file, (void)line, (void)function, (void)err, (void)fmt, (void)args;
}

static int find(void *dll, const char *name, void *fn) {
    void *p = dlsym(dll, name);
    memcpy(fn, &p, sizeof p); /* ISO C has no cast from an object's address to a function's */
    return p != 0;
}

static int alsa_open(alsa *a) {
    int all = 1;
    memset(a, 0, sizeof *a);
    /* it stays loaded: it keeps its configuration in memory and would read it, and lose it, once per stream */
    a->dll = dlopen("libasound.so.2", RTLD_LAZY | RTLD_NODELETE);
    if (!a->dll) return AAUD_ERR_NO_DEVICE;
#define X(type, name, args) all &= find(a->dll, "snd_" #name, &a->name);
    ALSA_FUNCTIONS(X)
#undef X
    find(a->dll, "snd_lib_error_set_local", &a->set_local);
    if (all) return AAUD_OK;
    dlclose(a->dll);
    a->dll = 0;
    return AAUD_ERR_NO_DEVICE;
}

static error_handler hush(const alsa *a) { return a->set_local ? a->set_local(quiet) : 0; }
static void unhush(const alsa *a, error_handler before) {
    if (a->set_local) a->set_local(before);
}

static int code(int err) {
    switch (err) {
    case -ENOMEM: return AAUD_ERR_NOMEM;
    case -EBUSY:
    case -EAGAIN: return AAUD_ERR_BUSY;
    case -EINVAL: return AAUD_ERR_FORMAT;
    case -ENODEV:
    case -EBADFD: return AAUD_ERR_DISCONNECTED;
    default: return AAUD_ERR_IO;
    }
}

/* ---------------------------------------------------------------- the list of devices */

static int has_monitor(const char *s) { /* "monitor" or "Monitor": how PulseAudio and PipeWire call it */
    return s && (strstr(s, "monitor") || strstr(s, "Monitor"));
}

static void put(char *to, size_t cap, const char *from) {
    size_t n = aaud__utf8_cut(from, strlen(from), cap - 1), i;
    for (i = 0; i < n; i++) to[i] = from[i] == '\n' ? ' ' : from[i]; /* a description may have two lines */
    to[n] = 0;
}

static int list_devices(const alsa *a, int dir, aaud_device_info *out, size_t cap, size_t *count) {
    void **hints = 0;
    size_t i;
    if (a->device_name_hint(-1, "pcm", &hints) < 0 || !hints) return AAUD_ERR_NO_DEVICE;
    for (i = 0; hints[i]; i++) {
        char *name = a->device_name_get_hint(hints[i], "NAME"), *text = a->device_name_get_hint(hints[i], "DESC");
        char *side = a->device_name_get_hint(hints[i], "IOID"); /* NULL: both */
        int in = !side || !strcmp(side, "Input"), play = !side || !strcmp(side, "Output"), echo = has_monitor(name) || has_monitor(text);
        if (name && strlen(name) < sizeof out->id && strcmp(name, "null") != 0 && (dir == AAUD_PLAY ? play : in && echo == (dir == AAUD_LOOPBACK))) {
            if (*count < cap) {
                aaud_device_info *d = out + *count;
                memset(d, 0, sizeof *d);
                put(d->id, sizeof d->id, name);
                put(d->name, sizeof d->name, text ? text : name);
                d->dir = dir;
                d->backend = AAUD_BACKEND_ALSA;
                d->is_default = dir == AAUD_LOOPBACK ? !*count : !strcmp(name, "default");
            }
            ++*count;
        }
        free(name);
        free(text);
        free(side);
    }
    a->device_name_free_hint(hints);
    return AAUD_OK;
}

static int linux_devices(int dir, aaud_device_info *out, size_t cap, size_t *count) {
    alsa a;
    error_handler before;
    int rc = alsa_open(&a);
    if (rc) return rc;
    before = hush(&a);
    rc = list_devices(&a, dir, out, cap, count);
    unhush(&a, before);
    dlclose(a.dll);
    return rc;
}

/* ---------------------------------------------------------------- opening */

/* what the card can do that is nearest to the stream; the rest is the bridge's */
static int negotiate(const alsa *a, snd_pcm *pcm, const aaud_cfg *c, uframes buffer, int *fmt, unsigned *rate, unsigned *channels) {
    snd_hw_params *p = 0;
    uframes period = c->period_frames;
    size_t i;
    int rc = a->pcm_hw_params_malloc(&p);
    if (rc < 0) return rc;
    rc = a->pcm_hw_params_any(pcm, p);
    if (rc >= 0) rc = a->pcm_hw_params_set_access(pcm, p, INTERLEAVED);
    if (rc >= 0) {
        rc = a->pcm_hw_params_set_format(pcm, p, ALSA_FMT[c->fmt]);
        *fmt = c->fmt;
        for (i = 0; rc < 0 && i < sizeof NATIVE / sizeof *NATIVE; i++) {
            *fmt = NATIVE[i];
            rc = a->pcm_hw_params_set_format(pcm, p, ALSA_FMT[*fmt]);
        }
    }
    if (rc >= 0) rc = a->pcm_hw_params_set_channels_near(pcm, p, channels);
    if (rc >= 0) rc = a->pcm_hw_params_set_rate_near(pcm, p, rate, 0);
    if (rc >= 0) {
        buffer = (uframes)aaud__scale(buffer, *rate, c->rate);
        period = (uframes)aaud__scale(period, *rate, c->rate);
        rc = a->pcm_hw_params_set_buffer_size_near(pcm, p, &buffer);
    }
    if (rc >= 0) rc = a->pcm_hw_params_set_period_size_near(pcm, p, &period, 0);
    if (rc >= 0) rc = a->pcm_hw_params(pcm, p);
    a->pcm_hw_params_free(p);
    return rc;
}

static int open_pcm(aaud_stream *s, card *k, const char *id) {
    const alsa *a = &k->a;
    const aaud_cfg *c = &s->cfg;
    int side = c->dir == AAUD_PLAY ? PLAYBACK : RECORDING, fmt = c->fmt, rc;
    unsigned rate = c->rate, channels = c->channels;
    uframes buffer = c->flags & AAUD_F_LOW_LATENCY ? 2 * c->period_frames : c->buffer_frames, period = 0;
    if (side == RECORDING) { /* the ring has room for the rest; the card gives what it has in quarters of its buffer */
        uframes enough = 4 * c->period_frames > rate / 10 ? 4 * c->period_frames : rate / 10;
        if (buffer > enough) buffer = enough;
    }
    if (buffer < 2 * c->period_frames) buffer = 2 * c->period_frames;
    rc = a->pcm_open(&k->pcm, id, side, NONBLOCK);
    if (rc < 0) {
        k->pcm = 0;
        rc = code(rc);
        return rc == AAUD_ERR_BUSY || rc == AAUD_ERR_NOMEM ? rc : AAUD_ERR_NO_DEVICE;
    }
    rc = a->pcm_set_params(k->pcm, ALSA_FMT[fmt], INTERLEAVED, channels, rate, 1, (unsigned)aaud__scale(buffer, 1000000u, rate));
    if (rc < 0) rc = negotiate(a, k->pcm, c, buffer, &fmt, &rate, &channels);
    if (rc >= 0) rc = a->pcm_get_params(k->pcm, &buffer, &period);
    k->room = (sframes)buffer;
    rc = rc < 0 ? code(rc) : aaud__bridge_set(s, fmt, rate, channels);
    if (!rc) {
        aaud_free(k->block);
        k->period = aaud__scale(period, 1000000000u, rate);
        k->chunk = c->period_frames;
        k->block = (uint8_t *)aaud__calloc(side == RECORDING && buffer > k->chunk ? buffer : k->chunk, s->br.dev_bytes);
        if (!k->block) rc = AAUD_ERR_NOMEM;
    }
    k->left = k->left_at = 0;
    k->started = 0;
    if (!rc) return AAUD_OK;
    a->pcm_close(k->pcm);
    k->pcm = 0;
    return rc == AAUD_ERR_DISCONNECTED ? AAUD_ERR_NO_DEVICE : rc;
}

/* the stream's device; "" is ALSA's default, and for a loopback the first monitor that there is */
static int open_card(aaud_stream *s, card *k, const char *id) {
    if (!id[0] && s->cfg.dir == AAUD_LOOPBACK) {
        aaud_device_info *first = (aaud_device_info *)aaud__calloc(1, sizeof *first);
        size_t n = 0;
        int rc = first ? list_devices(&k->a, AAUD_LOOPBACK, first, 1, &n) : AAUD_ERR_NOMEM;
        if (!rc) rc = n ? open_pcm(s, k, first->id) : AAUD_ERR_NO_DEVICE;
        aaud_free(first);
        return rc;
    }
    return open_pcm(s, k, id[0] ? id : "default");
}

static int linux_open(aaud_stream *s) {
    card *k = (card *)aaud__calloc(1, sizeof *k);
    error_handler before;
    int rc;
    if (!k) return AAUD_ERR_NOMEM;
    s->be = k;
    rc = alsa_open(&k->a);
    if (rc) return rc;
    before = hush(&k->a);
    rc = open_card(s, k, s->id);
    unhush(&k->a, before);
    return rc;
}

static void linux_close(aaud_stream *s) {
    card *k = (card *)s->be;
    if (!k) return;
    if (k->pcm) k->a.pcm_close(k->pcm);
    if (k->a.dll) dlclose(k->a.dll);
    aaud_free(k->block);
    aaud_free(k);
}

/* ---------------------------------------------------------------- the thread */

/* as much as the device takes; negative: an error of ALSA */
static sframes play_on(aaud_stream *s, card *k, sframes room) {
    sframes n;
    while (room > 0 || k->left) {
        if (!k->left) {
            k->left = room < (sframes)k->chunk ? (uint32_t)room : k->chunk;
            k->left_at = 0;
            aaud__render(s, k->block, k->left);
        }
        n = k->a.pcm_writei(k->pcm, k->block + (size_t)k->left_at * s->br.dev_bytes, k->left);
        if (n == -EAGAIN || !n) return 0;
        if (n < 0) return n;
        if (n > (sframes)k->left) n = (sframes)k->left;
        k->left -= (uint32_t)n;
        k->left_at += (uint32_t)n;
        room -= n;
    }
    return 0;
}

static uint64_t frames_ns(const card *k, sframes n) { return aaud__scale((uint64_t)n, 1000000000u, k->gap.rate); }

/* ALSA gives no times, and a read may give less than there is. What has come since the last look is a span with a time, as
 * a packet of WASAPI is: a pause stays between the frames that it was between, however late they are read. When a look has
 * seen that nothing more came for a period, there was a pause, and the new has come now. Else it follows what came before,
 * also when it seems to be later, for this thread may be late. That is in doubt, and is not delivered, until the next look
 * with news: when the music goes on at once, the late one was its beginning. A period without news: it was the end. */
static void arrive(card *k, sframes there, uint64_t now) {
    sframes fresh;
    if (there > k->room) there = k->room; /* the card is mistaken */
    if (there < k->waiting) { /* it began anew: only what is in block is still there */
        k->waiting = k->doubt = 0;
        k->wait[0].frames = k->left;
        k->spans = k->left > 0;
    }
    fresh = there - k->waiting;
    if (fresh) {
        uint64_t length = frames_ns(k, fresh);
        if (k->doubt && now < k->seen + length + k->period) { /* no period is missing between the two */
            span *last = k->wait + k->spans - 1;
            uint64_t end = now < k->seen + length ? now - length : k->seen;
            last->first = end - frames_ns(k, last->frames);
            k->until = end + length;
            k->doubt = 0;
        } else {
            k->until += length + length / 256; /* the card may be slow */
            if (k->until > now || k->seen + (length < k->period ? length : k->period) <= k->looked) k->until = now;
            k->doubt = now > k->until + k->gap.hold_ns / 8 * 3; /* as aaud__gap has it */
        }
        k->seen = now;
        if (k->spans < SPANS) {
            k->wait[k->spans].frames = 0;
            k->wait[k->spans++].first = k->until - length; /* also before 0: aaud__gap knows */
        }
        k->wait[k->spans - 1].frames += fresh;
        k->waiting = there;
    } else if (now >= k->seen + k->period) {
        k->doubt = 0;
    }
    k->looked = now;
}

/* asked: the time before the question what is there, and now: after it. The thread may have slept in between. */
static sframes take_in(aaud_stream *s, card *k, sframes there, uint64_t asked, uint64_t now) {
    int fill = s->cfg.dir == AAUD_LOOPBACK && (s->cfg.flags & AAUD_F_LOOPBACK_SILENCE), some = 0;
    span *head = k->wait;
    arrive(k, there, now);
    while (k->spans) {
        sframes n = head->frames - (sframes)k->left;
        if (n) n = k->a.pcm_readi(k->pcm, k->block + (size_t)k->left * s->br.dev_bytes, (uframes)n);
        if (n < 0 && n != -EAGAIN) return n;
        if (n > 0) {
            k->left += (uint32_t)n;
            k->waiting -= n;
        }
        if (k->doubt && k->spans == 1) {
            if (fill) break;
            k->doubt = 0;
        }
        if (!k->left) break;
        if (fill) aaud__capture(s, 0, aaud__gap_packet(&k->gap, head->first, k->left));
        aaud__capture(s, k->block, k->left);
        head->first += frames_ns(k, (sframes)k->left);
        head->frames -= (sframes)k->left;
        k->left = 0;
        if (!head->frames) memmove(head, head + 1, (size_t)--k->spans * sizeof *head);
        some = 1;
    }
    /* No silence while the music may go on, nor after the question, nor before what waits, unless that has been there for a
     * second: then it is none. */
    if (!some && asked > k->seen + k->gap.hold_ns)
        aaud__quiet(s, &k->gap, k->spans && asked - head->first < 1000000000u ? head->first : asked);
    return 0;
}

/* one turn: wait, move, tell the time; negative when the device is lost */
static int turn(aaud_stream *s, card *k) {
    const alsa *a = &k->a;
    sframes n = 0, late = 0;
    uint64_t asked;
    int ms = s->cfg.dir == AAUD_LOOPBACK ? 10 : 50; /* only who looks sees a pause */
    if (k->doubt && k->seen + k->period < k->looked + 10000000u) ms = (int)((k->seen + k->period - k->looked) / 1000000u) + 1;
    if (k->started) n = a->pcm_wait(k->pcm, ms);
    asked = aaud__now_ns();
    if (n >= 0) n = a->pcm_avail_update(k->pcm);
    if (n >= 0) n = s->cfg.dir == AAUD_PLAY ? play_on(s, k, n) : take_in(s, k, k->started ? n : 0, asked, aaud__now_ns());
    if (n >= 0 && !k->started) {
        n = a->pcm_start(k->pcm);
        if (n == -EBADFD) n = 0; /* it began by itself when its buffer was full */
        k->started = 1;
    }
    if (n < 0) { /* too late, or back from sleep: once more from the beginning */
        if (n == -EPIPE) s->xruns++;
        if (a->pcm_recover(k->pcm, (int)n, 1) < 0) return (int)n;
        k->started = 0;
        return 0;
    }
    if (a->pcm_delay(k->pcm, &late) < 0 || late < 0) late = 0;
    aaud__publish(s, (uint64_t)late + k->left, aaud__now_ns());
    return 0;
}

static void begin_gap(aaud_stream *s, card *k, uint64_t from) {
    uint32_t rate = s->br.dev_rate, hold = 2 * (uint32_t)aaud__scale(k->period, rate, 1000000000u);
    aaud__gap_start(&k->gap, from, rate, hold < rate / 20 ? rate / 20 : hold);
    k->waiting = k->spans = k->doubt = 0;
    k->until = k->seen = k->looked = 0;
}

static void linux_thread(void *arg) {
    aaud_stream *s = (aaud_stream *)arg;
    card *k = (card *)s->be;
    int err, i;
    hush(&k->a); /* this thread's alone */
    begin_gap(s, k, aaud__now_ns());
    while (!AAUD_LOAD(&s->quit)) {
        err = turn(s, k);
        if (!err) continue;
        k->a.pcm_close(k->pcm);
        k->pcm = 0;
        AAUD_STORE(&s->state, AAUD_STATE_DISCONNECTED);
        aaud__event(s, AAUD_EVT_DISCONNECTED, code(err));
        while (aaud__recovering(s)) {
            for (i = 0; i < 25 && !AAUD_LOAD(&s->quit); i++) aaud__sleep_ms(10);
            aaud__quiet(s, &k->gap, aaud__now_ns());
            if (AAUD_LOAD(&s->quit) || (open_card(s, k, s->id) && (!s->id[0] || open_card(s, k, "")))) continue;
            begin_gap(s, k, k->gap.end_ns);
            AAUD_STORE(&s->state, AAUD_STATE_RUNNING);
            aaud__event(s, AAUD_EVT_RECOVERED, AAUD_OK);
            break;
        }
        if (!k->pcm) return;
    }
}

static int linux_start(aaud_stream *s) {
    card *k = (card *)s->be;
    error_handler before = hush(&k->a);
    int rc = AAUD_OK;
    if (k->pcm && k->a.pcm_prepare(k->pcm) < 0) { /* lost while nothing ran */
        k->a.pcm_close(k->pcm);
        k->pcm = 0;
    }
    if (!k->pcm) rc = open_card(s, k, s->id);
    unhush(&k->a, before);
    if (rc) return rc;
    k->started = 0;
    k->left = 0;
    rc = aaud__thread_start(&k->thread, linux_thread, s);
    k->threaded = !rc;
    return rc;
}

static void linux_stop(aaud_stream *s) {
    card *k = (card *)s->be;
    if (k->threaded) aaud__thread_join(&k->thread);
    k->threaded = 0;
    if (k->pcm) k->a.pcm_drop(k->pcm);
}

const aaud__ops aaud__system_ops = {linux_devices, linux_open, linux_start, linux_stop, linux_close};
#endif
