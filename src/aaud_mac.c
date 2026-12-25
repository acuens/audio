/*
 * aaud_mac.c - macOS: the HAL output unit of CoreAudio for playing and recording, a process tap (macOS 14.2) for what
 * the system plays. The frameworks are loaded at run time and their binary interface is declared here, so neither
 * Apple's headers nor a -framework are needed.
 *
 * CoreAudio calls on a thread of its own. A second thread of ours looks ten times a second whether the device is still
 * there, and does what follows when it is not.
 */
#include "aaud_internal.h"

#ifdef __APPLE__
#include <dlfcn.h>

typedef int32_t status;
typedef uint32_t object;
typedef const void *cf;
typedef void *unit;

typedef struct address { uint32_t selector, scope, element; } address;
typedef struct description { double rate; uint32_t id, flags, packet_bytes, packet_frames, frame_bytes, channels, bits, reserved; } description;
typedef struct buffer { uint32_t channels, bytes; void *data; } buffer;
typedef struct buffer_list { uint32_t count; buffer first; } buffer_list; /* interleaved: one */
typedef struct timestamp { double sample; uint64_t host; double scalar; uint64_t word; uint8_t smpte[24]; uint32_t flags, reserved; } timestamp;
typedef struct component { uint32_t type, subtype, maker, flags, mask; } component;
typedef status (*render_proc)(void *ref, uint32_t *flags, const timestamp *when, uint32_t bus, uint32_t frames, buffer_list *data);
typedef struct callback { render_proc proc; void *ref; } callback;

#define CC(a, b, c, d) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))
#define SYSTEM_OBJECT 1u
#define GLOBAL CC('g', 'l', 'o', 'b')
#define INPUT CC('i', 'n', 'p', 't')
#define OUTPUT CC('o', 'u', 't', 'p')
#define UTF8 0x08000100u

enum { SCOPE_GLOBAL = 0, SCOPE_INPUT = 1, SCOPE_OUTPUT = 2, UNIT_FORMAT = 8, UNIT_MAX_FRAMES = 14, UNIT_RENDER = 23, UNIT_DEVICE = 2000, UNIT_ENABLE = 2003, UNIT_TAKE = 2005 };

#define MAC_FUNCTIONS(X) \
    X(status, AudioObjectGetPropertyDataSize, (object, const address *, uint32_t, const void *, uint32_t *)) \
    X(status, AudioObjectGetPropertyData, (object, const address *, uint32_t, const void *, uint32_t *, void *)) \
    X(status, AudioHardwareCreateAggregateDevice, (cf, object *)) \
    X(status, AudioHardwareDestroyAggregateDevice, (object)) \
    X(void *, AudioComponentFindNext, (void *, const component *)) \
    X(status, AudioComponentInstanceNew, (void *, unit *)) \
    X(status, AudioComponentInstanceDispose, (unit)) \
    X(status, AudioUnitSetProperty, (unit, uint32_t, uint32_t, uint32_t, const void *, uint32_t)) \
    X(status, AudioUnitGetProperty, (unit, uint32_t, uint32_t, uint32_t, void *, uint32_t *)) \
    X(status, AudioUnitInitialize, (unit)) \
    X(status, AudioOutputUnitStart, (unit)) \
    X(status, AudioOutputUnitStop, (unit)) \
    X(status, AudioUnitRender, (unit, uint32_t *, const timestamp *, uint32_t, uint32_t, buffer_list *)) \
    X(uint8_t, CFStringGetCString, (cf, char *, long, uint32_t)) \
    X(cf, CFStringCreateWithCString, (cf, const char *, uint32_t)) \
    X(cf, CFDictionaryCreate, (cf, const void **, const void **, long, const void *, const void *)) \
    X(cf, CFArrayCreate, (cf, const void **, long, const void *)) \
    X(void, CFRelease, (cf))

typedef struct mac {
    void *core, *tools, *base;
#define X(type, name, args) type(*name) args;
    MAC_FUNCTIONS(X)
#undef X
} mac;

typedef struct rig {
    mac f;
    aaud__thread thread;
    int threaded;
    unit u;
    object dev, tap, aggregate;
    float *block; /* what AudioUnitRender fills */
    uint32_t most; /* frames of it */
    uint32_t late; /* what the device says of its latency */
    int inside;    /* atomic: CoreAudio is in our callback */
    int closed;    /* atomic: it finds nothing to do there */
} rig;

static int find(void *lib, const char *name, void *fn) {
    void *p = lib ? dlsym(lib, name) : 0;
    aaud__copy(fn, &p, sizeof p);
    return p != 0;
}

/* The frameworks stay loaded: CoreAudio does not take being unloaded. */
static int mac_load(mac *f) {
    int all = 1;
    aaud__zero(f, sizeof *f);
    f->base = dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", RTLD_LAZY | RTLD_GLOBAL);
    f->core = dlopen("/System/Library/Frameworks/CoreAudio.framework/CoreAudio", RTLD_LAZY | RTLD_GLOBAL);
    f->tools = dlopen("/System/Library/Frameworks/AudioToolbox.framework/AudioToolbox", RTLD_LAZY | RTLD_GLOBAL);
#define X(type, name, args) all &= find(RTLD_DEFAULT, #name, &f->name);
    MAC_FUNCTIONS(X)
#undef X
    return f->base && f->core && f->tools && all ? AAUD_OK : AAUD_ERR_NO_DEVICE;
}

/* ---------------------------------------------------------------- properties */

static int get(const mac *f, object o, uint32_t selector, uint32_t scope, void *to, uint32_t size) {
    address a;
    uint32_t n = size;
    a.selector = selector;
    a.scope = scope;
    a.element = 0;
    return f->AudioObjectGetPropertyData(o, &a, 0, 0, &n, to) == 0 && n == size;
}

/* a list of any length, for aaud_free */
static void *get_list(const mac *f, object o, uint32_t selector, uint32_t scope, uint32_t *size) {
    address a;
    void *p;
    a.selector = selector;
    a.scope = scope;
    a.element = 0;
    *size = 0;
    if (f->AudioObjectGetPropertyDataSize(o, &a, 0, 0, size) || !*size) return 0;
    p = aaud__calloc(*size, 1);
    if (p && f->AudioObjectGetPropertyData(o, &a, 0, 0, size, p)) {
        aaud_free(p);
        p = 0;
    }
    return p;
}

static void get_text(const mac *f, object o, uint32_t selector, char *to, size_t cap) {
    cf s = 0;
    to[0] = 0;
    if (!get(f, o, selector, GLOBAL, &s, sizeof s) || !s) return;
    if (!f->CFStringGetCString(s, to, (long)cap, UTF8)) to[0] = 0;
    f->CFRelease(s);
}

static uint32_t channels_of(const mac *f, object o, uint32_t scope) {
    uint32_t size, i, n = 0;
    buffer_list *l = (buffer_list *)get_list(f, o, CC('s', 'l', 'a', 'y'), scope, &size);
    if (l && size >= sizeof *l)
        for (i = 0; i < l->count && offsetof(buffer_list, first) + (i + 1) * sizeof(buffer) <= size; i++) n += (&l->first)[i].channels;
    aaud_free(l);
    return n;
}

static object default_of(const mac *f, int dir) {
    object o = 0;
    get(f, SYSTEM_OBJECT, dir == AAUD_CAPTURE ? CC('d', 'I', 'n', ' ') : CC('d', 'O', 'u', 't'), GLOBAL, &o, sizeof o);
    return o;
}

static uint32_t rate_of(const mac *f, object o) {
    double rate = 0;
    get(f, o, CC('n', 's', 'r', 't'), GLOBAL, &rate, sizeof rate);
    return rate >= AAUD_MIN_RATE && rate <= AAUD_MAX_RATE ? (uint32_t)rate : 0;
}

/* The devices with channels in this direction. A loopback listens to the whole system: it has the default output only. */
static int mac_list(const mac *f, int dir, aaud_device_info *out, size_t cap, size_t *count) {
    uint32_t size, i, scope = dir == AAUD_CAPTURE ? INPUT : OUTPUT;
    object first = default_of(f, dir), *ids = (object *)get_list(f, SYSTEM_OBJECT, CC('d', 'e', 'v', '#'), GLOBAL, &size);
    if (!ids) return AAUD_ERR_NO_DEVICE;
    for (i = 0; i < size / sizeof *ids; i++) {
        uint32_t n = channels_of(f, ids[i], scope);
        if (!n || (dir == AAUD_LOOPBACK && ids[i] != first)) continue;
        if (*count < cap) {
            aaud_device_info *d = out + *count;
            aaud__zero(d, sizeof *d);
            get_text(f, ids[i], CC('u', 'i', 'd', ' '), d->id, sizeof d->id);
            get_text(f, ids[i], CC('l', 'n', 'a', 'm'), d->name, sizeof d->name);
            d->dir = dir;
            d->backend = AAUD_BACKEND_COREAUDIO;
            d->is_default = ids[i] == first;
            d->rate = rate_of(f, ids[i]);
            d->channels = n;
        }
        ++*count;
    }
    aaud_free(ids);
    return AAUD_OK;
}

static int mac_devices(int dir, aaud_device_info *out, size_t cap, size_t *count) {
    mac f;
    int rc = mac_load(&f);
    return rc ? rc : mac_list(&f, dir, out, cap, count);
}

static object by_id(const mac *f, const char *id) {
    uint32_t size, i;
    object found = 0, *ids = (object *)get_list(f, SYSTEM_OBJECT, CC('d', 'e', 'v', '#'), GLOBAL, &size);
    char uid[256];
    for (i = 0; ids && !found && i < size / sizeof *ids; i++) {
        get_text(f, ids[i], CC('u', 'i', 'd', ' '), uid, sizeof uid);
        if (!strcmp(uid, id)) found = ids[i];
    }
    aaud_free(ids);
    return found;
}

/* ---------------------------------------------------------------- what the system plays: a tap and a private device around it */

typedef void *(*send0)(void *, void *);
typedef void *(*send1)(void *, void *, cf);

static int tap_open(rig *r) {
    const mac *f = &r->f;
    status (*create)(void *, object *);
    void *(*class_of)(const char *), *(*name_of)(const char *), *(*pool_open)(void), *send, *pool, *kind, *what, *uuid = 0;
    void (*pool_close)(void *);
    const void *keys[5], *values[5], *yes, *on = dlsym(RTLD_DEFAULT, "kCFTypeDictionaryKeyCallBacks"), *of = dlsym(RTLD_DEFAULT, "kCFTypeDictionaryValueCallBacks"),
                                            *in = dlsym(RTLD_DEFAULT, "kCFTypeArrayCallBacks"), *truth = dlsym(RTLD_DEFAULT, "kCFBooleanTrue");
    static const char *const KEY[7] = {"uid", "drift", "uid", "name", "private", "tapautostart", "taps"};
    cf names[7], none, part, parts, all;
    int i, rc = AAUD_ERR_UNSUPPORTED;
    send0 call;
    send1 call_with;
    dlopen("/usr/lib/libobjc.A.dylib", RTLD_LAZY | RTLD_GLOBAL);
    if (!find(RTLD_DEFAULT, "AudioHardwareCreateProcessTap", &create) || !find(RTLD_DEFAULT, "objc_getClass", &class_of) ||
        !find(RTLD_DEFAULT, "sel_registerName", &name_of) || !find(RTLD_DEFAULT, "objc_msgSend", &send) ||
        !find(RTLD_DEFAULT, "objc_autoreleasePoolPush", &pool_open) || !find(RTLD_DEFAULT, "objc_autoreleasePoolPop", &pool_close) || !on || !of || !in ||
        !truth)
        return AAUD_ERR_UNSUPPORTED; /* before macOS 14.2 */
    aaud__copy(&call, &send, sizeof call);
    aaud__copy(&call_with, &send, sizeof call_with);
    aaud__copy(&yes, truth, sizeof yes);
    kind = class_of("CATapDescription");
    if (!kind) return AAUD_ERR_UNSUPPORTED;
    pool = pool_open();
    none = f->CFArrayCreate(0, 0, 0, in);
    what = call(kind, name_of("alloc"));
    if (what && none) what = call_with(what, name_of("initStereoGlobalTapButExcludeProcesses:"), none);
    if (what && none) uuid = call(what, name_of("UUID"));
    if (uuid) uuid = call(uuid, name_of("UUIDString")); /* an NSString is a CFString */
    if (uuid) rc = create(what, &r->tap) ? AAUD_ERR_IO : AAUD_OK;
    if (!rc) {
        for (i = 0; i < 7; i++) names[i] = f->CFStringCreateWithCString(0, KEY[i], UTF8);
        keys[0] = names[0], values[0] = uuid;
        keys[1] = names[1], values[1] = yes;
        part = f->CFDictionaryCreate(0, keys, values, 2, on, of);
        values[0] = part;
        parts = f->CFArrayCreate(0, values, 1, in);
        for (i = 0; i < 5; i++) keys[i] = names[2 + i], values[i] = i < 2 ? (const void *)uuid : yes;
        values[4] = parts;
        all = f->CFDictionaryCreate(0, keys, values, 5, on, of);
        rc = all && !f->AudioHardwareCreateAggregateDevice(all, &r->aggregate) ? AAUD_OK : AAUD_ERR_IO;
        if (all) f->CFRelease(all);
        if (parts) f->CFRelease(parts);
        if (part) f->CFRelease(part);
        for (i = 0; i < 7; i++)
            if (names[i]) f->CFRelease(names[i]);
    }
    if (what) call(what, name_of("release"));
    if (none) f->CFRelease(none);
    pool_close(pool);
    r->dev = r->aggregate;
    return rc;
}

/* ---------------------------------------------------------------- the unit */

static void rig_down(rig *r) {
    status (*destroy)(object);
    if (r->u) {
        r->f.AudioOutputUnitStop(r->u);
        r->f.AudioComponentInstanceDispose(r->u);
    }
    if (r->aggregate) r->f.AudioHardwareDestroyAggregateDevice(r->aggregate);
    if (r->tap && find(RTLD_DEFAULT, "AudioHardwareDestroyProcessTap", &destroy)) destroy(r->tap);
    aaud_free(r->block);
    r->u = 0;
    r->aggregate = r->tap = 0;
    r->block = 0;
}

/* CoreAudio's thread */
static status on_io(void *ref, uint32_t *flags, const timestamp *when, uint32_t bus, uint32_t frames, buffer_list *data) {
    aaud_stream *s = (aaud_stream *)ref;
    rig *r = (rig *)s->be;
    buffer_list l;
    AAUD_STORE(&r->inside, 1);
    if (s->cfg.dir == AAUD_PLAY) {
        uint32_t n = data && data->first.data ? data->first.bytes / s->br.dev_bytes : 0;
        if (n > frames) n = frames;
        if (AAUD_LOAD(&r->closed)) aaud__silence(data ? data->first.data : 0, s->br.dev_fmt, (size_t)n * s->br.dev_channels);
        else aaud__render(s, data ? data->first.data : 0, n);
    } else if (!AAUD_LOAD(&r->closed) && frames <= r->most) {
        l.count = 1;
        l.first.channels = s->br.dev_channels;
        l.first.bytes = frames * s->br.dev_bytes;
        l.first.data = r->block;
        if (r->f.AudioUnitRender(r->u, flags, when, bus, frames, &l) == 0) aaud__capture(s, r->block, frames);
        else s->xruns++;
    }
    if (!AAUD_LOAD(&r->closed)) aaud__publish(s, r->late, aaud__now_ns());
    AAUD_STORE(&r->inside, 0);
    return 0;
}

static void describe(description *d, int fmt, uint32_t rate, uint32_t channels) {
    uint32_t bytes = aaud_fmt_bytes(fmt);
    aaud__zero(d, sizeof *d);
    d->rate = rate;
    d->id = CC('l', 'p', 'c', 'm');
    d->flags = 8u | (fmt == AAUD_FMT_F32 ? 1u : fmt == AAUD_FMT_U8 ? 0 : 4u); /* packed; float, unsigned, signed */
    d->packet_frames = 1;
    d->frame_bytes = d->packet_bytes = bytes * channels;
    d->channels = channels;
    d->bits = bytes * 8;
}

static int rig_up(aaud_stream *s, rig *r, const char *id) {
    const mac *f = &r->f;
    const aaud_cfg *c = &s->cfg;
    int play = c->dir == AAUD_PLAY, rc, fmt = play ? c->fmt : (int)AAUD_FMT_F32;
    uint32_t rate = c->rate, channels = c->channels, on = 1, off = 0, scope = play ? OUTPUT : INPUT, size = sizeof r->most, part = 0;
    component what = {CC('a', 'u', 'o', 'u'), CC('a', 'h', 'a', 'l'), CC('a', 'p', 'p', 'l'), 0, 0};
    description d;
    callback cb;
    void *found;
    if (c->dir == AAUD_LOOPBACK) {
        rc = tap_open(r);
        if (rc) goto failed;
    } else {
        r->dev = id[0] ? by_id(f, id) : default_of(f, c->dir);
        rc = AAUD_ERR_NO_DEVICE;
        if (!r->dev || !channels_of(f, r->dev, scope)) goto failed;
    }
    rc = AAUD_ERR_IO;
    found = f->AudioComponentFindNext(0, &what);
    if (!found || f->AudioComponentInstanceNew(found, &r->u)) goto failed;
    if (!play) {
        if (f->AudioUnitSetProperty(r->u, UNIT_ENABLE, SCOPE_INPUT, 1, &on, sizeof on) || f->AudioUnitSetProperty(r->u, UNIT_ENABLE, SCOPE_OUTPUT, 0, &off, sizeof off))
            goto failed;
        rate = rate_of(f, r->dev); /* the unit converts no rates on this side: the bridge does */
        channels = channels_of(f, r->dev, scope);
        if (channels > AAUD_MAX_CHANNELS) channels = AAUD_MAX_CHANNELS;
        rc = AAUD_ERR_UNSUPPORTED;
        if (!rate || !channels) goto failed;
    }
    rc = AAUD_ERR_IO;
    if (f->AudioUnitSetProperty(r->u, UNIT_DEVICE, SCOPE_GLOBAL, 0, &r->dev, sizeof r->dev)) goto failed;
    describe(&d, fmt, rate, channels);
    rc = AAUD_ERR_FORMAT;
    if (f->AudioUnitSetProperty(r->u, UNIT_FORMAT, play ? SCOPE_INPUT : SCOPE_OUTPUT, play ? 0 : 1, &d, sizeof d)) goto failed;
    cb.proc = on_io;
    cb.ref = s;
    rc = AAUD_ERR_IO;
    if (f->AudioUnitSetProperty(r->u, play ? UNIT_RENDER : UNIT_TAKE, play ? SCOPE_INPUT : SCOPE_GLOBAL, 0, &cb, sizeof cb)) goto failed;
    if (f->AudioUnitInitialize(r->u)) goto failed;
    r->most = 0;
    f->AudioUnitGetProperty(r->u, UNIT_MAX_FRAMES, SCOPE_GLOBAL, 0, &r->most, &size);
    if (r->most < 4096) r->most = 4096;
    rc = aaud__bridge_set(s, fmt, rate, channels);
    if (rc) goto failed;
    if (!play) r->block = (float *)aaud__calloc(r->most, s->br.dev_bytes);
    rc = play || r->block ? AAUD_OK : AAUD_ERR_NOMEM;
    if (rc) goto failed;
    r->late = 0;
    if (get(f, r->dev, CC('l', 't', 'n', 'c'), scope, &part, sizeof part)) r->late = part;
    if (get(f, r->dev, CC('s', 'a', 'f', 't'), scope, &part, sizeof part)) r->late += part;
    if (get(f, r->dev, CC('f', 's', 'i', 'z'), scope, &part, sizeof part)) r->late += part;
    if (r->late > rate) r->late = rate;
    return AAUD_OK;
failed:
    rig_down(r);
    return rc;
}

/* after this CoreAudio does nothing for the stream any more */
static void silence(rig *r) {
    AAUD_STORE(&r->closed, 1);
    if (r->u) r->f.AudioOutputUnitStop(r->u);
    while (AAUD_LOAD(&r->inside)) aaud__sleep_ms(1);
}

static int speak(rig *r) {
    AAUD_STORE(&r->closed, 0);
    return r->f.AudioOutputUnitStart(r->u) ? AAUD_ERR_IO : AAUD_OK;
}

static void mac_thread(void *arg) {
    aaud_stream *s = (aaud_stream *)arg;
    rig *r = (rig *)s->be;
    while (!AAUD_LOAD(&s->quit)) {
        uint32_t alive = 0;
        aaud__sleep_ms(100);
        if (get(&r->f, r->dev, CC('l', 'i', 'v', 'n'), GLOBAL, &alive, sizeof alive) && alive) continue;
        silence(r);
        rig_down(r);
        AAUD_STORE(&s->state, AAUD_STATE_DISCONNECTED);
        aaud__event(s, AAUD_EVT_DISCONNECTED, AAUD_ERR_DISCONNECTED);
        while (aaud__recovering(s)) {
            aaud__sleep_ms(100);
            if (rig_up(s, r, s->id) && (!s->id[0] || rig_up(s, r, ""))) continue;
            AAUD_STORE(&s->state, AAUD_STATE_RUNNING);
            aaud__event(s, AAUD_EVT_RECOVERED, AAUD_OK);
            if (!speak(r)) break; /* after the event: the two callbacks never run at the same time */
            rig_down(r);
            AAUD_STORE(&s->state, AAUD_STATE_DISCONNECTED);
            aaud__event(s, AAUD_EVT_DISCONNECTED, AAUD_ERR_IO);
        }
        if (!r->u) return;
    }
}

static int mac_open(aaud_stream *s) {
    rig *r = (rig *)aaud__calloc(1, sizeof *r);
    int rc;
    if (!r) return AAUD_ERR_NOMEM;
    s->be = r;
    r->closed = 1;
    rc = mac_load(&r->f);
    return rc ? rc : rig_up(s, r, s->id);
}

static int mac_start(aaud_stream *s) {
    rig *r = (rig *)s->be;
    int rc = r->u ? speak(r) : AAUD_ERR_NO_DEVICE;
    if (rc) { /* it was lost before, or while nothing ran */
        rig_down(r);
        rc = rig_up(s, r, s->id);
        if (!rc) rc = speak(r);
    }
    if (!rc) {
        rc = aaud__thread_start(&r->thread, mac_thread, s);
        r->threaded = !rc;
        if (rc) silence(r);
    }
    return rc;
}

static void mac_stop(aaud_stream *s) {
    rig *r = (rig *)s->be;
    if (r->threaded) aaud__thread_join(&r->thread);
    r->threaded = 0;
    silence(r);
}

static void mac_close(aaud_stream *s) {
    rig *r = (rig *)s->be;
    if (r) rig_down(r);
    aaud_free(r);
}

const aaud__ops aaud__system_ops = {mac_devices, mac_open, mac_start, mac_stop, mac_close};
#endif
