/*
 * fake_system.c - see fake_system.h. Below: cards that keep real time. After them two faces of the same cards: the COM
 * interfaces of WASAPI, and libasound.so.2.
 */
#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif
#include "fake_system.h"

#include "aaud_internal.h"

#include <stdio.h>
#include <stdlib.h>

/* ---------------------------------------------------------------- the cards */

#define HEARD_MAX (1u << 20)
enum { SPEAKERS = 0, HEADPHONES = 1, MICROPHONE = 2, MONITOR = 3 };
#define PACKETS 256

typedef struct voice { /* an open device */
    int card, side_in, echo; /* echo: it hears what others play */
    int fmt;
    uint32_t rate, channels, frame_bytes, size, period;
    int ready, running, broken; /* broken: ran dry or over, for ALSA */
    int generation;     /* of its card when it was opened */
    uint64_t began, seen; /* the time of Start; frames of the card since then */
    uint64_t in, out;   /* frames put in and taken out */
    uint64_t place[PACKETS]; /* the time, in frames since Start, of each packet that waits to be taken */
} voice;

static int mood, opened, live, hang, hang_there;
static uint64_t switches[32]; /* the times at which the music began or stopped */
static int switched;
static int gone[3], generation[3];
static uint64_t music_epoch;
static float *heard[2];
static uint32_t heard_n[2];

#define GET(x) __atomic_load_n(&(x), __ATOMIC_ACQUIRE)
#define SET(x, v) __atomic_store_n(&(x), v, __ATOMIC_RELEASE)
#define ADD(x, v) __atomic_add_fetch(&(x), v, __ATOMIC_ACQ_REL)

void fake_reset(int how) {
    int i;
    SET(mood, how);
    SET(switched, 0);
    SET(opened, 0);
    SET(hang, 0);
    SET(hang_there, 0);
    music_epoch = aaud__now_ns();
    for (i = 0; i < 3; i++) SET(gone[i], 0);
    for (i = 0; i < 2; i++) {
        if (!heard[i]) heard[i] = (float *)malloc(HEARD_MAX * 2 * sizeof(float));
        if (!heard[i]) abort();
        SET(heard_n[i], 0u);
    }
}

void fake_mood(int how) { SET(mood, how); }
void fake_unplug(int which) {
    ADD(generation[which], 1);
    SET(gone[which], 1);
}
void fake_replug(int which) { SET(gone[which], 0); }
void fake_play_music(int on) {
    int n = GET(switched);
    if (on == n % 2 || n == 32) return;
    switches[n] = aaud__now_ns();
    SET(switched, n + 1);
}
static int music_at(uint64_t ns) { /* whenever somebody comes to ask */
    int n = GET(switched);
    while (n && switches[n - 1] > ns) n--;
    return n % 2;
}
void fake_hang(uint32_t ms) { SET(hang, (int)ms); }
void fake_hang_there(uint32_t ms) { SET(hang_there, (int)ms); }
int fake_open(void) { return GET(live); }
int fake_calls(void) { return GET(opened); }

uint32_t fake_heard(int which, float *pcm, uint32_t frames) {
    uint32_t n = GET(heard_n[which]);
    if (pcm) memcpy(pcm, heard[which], (size_t)(n < frames ? n : frames) * 2 * sizeof(float));
    return n;
}

static int first_output(void) { return !GET(gone[SPEAKERS]) ? SPEAKERS : !GET(gone[HEADPHONES]) ? HEADPHONES : -1; }

static int lost(const voice *v) {
    int ms = __atomic_exchange_n(&hang, 0, __ATOMIC_ACQ_REL);
    if (ms) aaud__sleep_ms((uint32_t)ms);
    return GET(gone[v->card]) || GET(generation[v->card]) != v->generation;
}

static void voice_shape(voice *v, int fmt, uint32_t rate, uint32_t channels, uint32_t size) {
    v->fmt = fmt;
    v->rate = rate;
    v->channels = channels;
    v->frame_bytes = aaud_fmt_bytes(fmt) * channels;
    v->size = size;
    v->period = rate / 100;
    v->ready = 1;
}

static void voice_start(voice *v) {
    v->began = aaud__now_ns();
    v->seen = 0;
    v->running = 1;
}

/* real time goes by */
static void voice_run(voice *v) {
    uint64_t now, step;
    if (!v->running) return;
    now = aaud__scale(aaud__now_ns() - v->began, v->rate, 1000000000u);
    if (!v->side_in) {
        step = now - v->seen;
        if (step > v->in - v->out) {
            step = v->in - v->out;
            v->broken = 1;
        }
        v->out += step;
        v->seen = now;
        return;
    }
    for (; v->seen + v->period <= now; v->seen += v->period) { /* in packets */
        if (v->echo && !music_at(v->began + aaud__scale(v->seen, 1000000000u, v->rate))) continue;
        if (v->in - v->out + v->period > v->size || (v->in - v->out) / v->period >= PACKETS - 1) {
            v->broken = 1;
        } else {
            v->place[v->in / v->period % PACKETS] = v->seen;
            v->in += v->period;
        }
    }
}

static void voice_put(voice *v, const void *pcm, uint32_t frames) {
    uint32_t at = GET(heard_n[v->card]), n = at + frames > HEARD_MAX ? HEARD_MAX - at : frames;
    float *flat = (float *)malloc(((size_t)frames * v->channels + 1) * sizeof(float));
    if (!flat) abort();
    aaud_convert(pcm, v->fmt, flat, AAUD_FMT_F32, (size_t)frames * v->channels, 0);
    if (v->channels != 2) aaud_remix(flat, v->channels, heard[v->card] + (size_t)at * 2, 2, n);
    else memcpy(heard[v->card] + (size_t)at * 2, flat, (size_t)n * 2 * sizeof(float));
    free(flat);
    SET(heard_n[v->card], at + n);
    v->in += frames;
}

/* A microphone hears frame k of its own as k % 1000 / 2000. Music has the time of the computer instead: whoever records
 * it with the pauses can see from every sample whether it is in its place. */
static void voice_take(voice *v, void *pcm, uint32_t frames) {
    float *flat = (float *)malloc(((size_t)frames * v->channels + 1) * sizeof(float));
    uint64_t zero = v->echo ? aaud__scale(v->began - music_epoch, v->rate, 1000000000u) : 0;
    uint32_t i, c;
    if (!flat) abort();
    for (i = 0; i < frames; i++)
        for (c = 0; c < v->channels; c++)
            flat[(size_t)i * v->channels + c] = (float)((zero + v->place[(v->out + i) / v->period % PACKETS] + (v->out + i) % v->period) % 1000) / 2000.0f;
    aaud_convert(flat, AAUD_FMT_F32, pcm, v->fmt, (size_t)frames * v->channels, 0);
    free(flat);
    v->out += frames;
}

#ifdef _WIN32
/* ---------------------------------------------------------------- WASAPI */

#undef LoadLibraryExW /* windows.h says that these come from a DLL; aaud_win.c finds them by the pointers at the end */
#undef GetProcAddress
#undef FreeLibrary
#undef QueryPerformanceCounter
#include <windows.h>

const char *const fake_id[3] = {"{0.0.0.00000000}.{speakers}", "{0.0.0.00000000}.{headphones \xC3\xA4}", "{0.0.1.00000000}.{microphone}"};
static const WCHAR *const WIDE_ID[3] = {L"{0.0.0.00000000}.{speakers}", L"{0.0.0.00000000}.{headphones \x00e4}", L"{0.0.1.00000000}.{microphone}"};
static const WCHAR *const WIDE_NAME[3] = {L"Speakers", L"Headphones", L"Microphone"};

typedef void (*any)(void);

typedef struct object {
    const any *table;
    LONG refs;
    int which;       /* a card, or the direction of a list */
    struct object *owner; /* services: the client */
    voice v;         /* clients */
    HANDLE tick, thread;
    LONG stop;
    BYTE *room;      /* what GetBuffer gives */
    UINT32 asked;
    DWORD flags;
    int refused;
} object;

typedef struct format {
    WORD tag, channels;
    DWORD rate, byte_rate;
    WORD align, bits, more, valid;
    DWORD mask;
    GUID sub;
} format;

#define GONE ((HRESULT)0x88890004)
#define MISSING ((HRESULT)0x80070490)

static object *make(const any *table, int which) {
    object *o = (object *)calloc(1, sizeof *o);
    if (!o) abort();
    o->table = table;
    o->refs = 1;
    o->which = which;
    ADD(live, 1);
    return o;
}

static HRESULT WINAPI query(object *o, const GUID *id, void **out) {
    (void)o, (void)id;
    *out = 0;
    return (HRESULT)0x80004002;
}
static ULONG WINAPI add_ref(object *o) { return (ULONG)InterlockedIncrement(&o->refs); }

static DWORD WINAPI ticker(LPVOID arg) {
    object *o = (object *)arg;
    while (!InterlockedCompareExchange(&o->stop, 0, 0)) {
        Sleep(5);
        SetEvent(o->tick);
    }
    return 0;
}
static HRESULT WINAPI client_stop(object *o) {
    if (o->thread) {
        InterlockedExchange(&o->stop, 1);
        WaitForSingleObject(o->thread, INFINITE);
        CloseHandle(o->thread);
        o->thread = 0;
    }
    voice_run(&o->v);
    o->v.running = 0;
    return lost(&o->v) ? GONE : 0;
}

static ULONG WINAPI release(object *o) {
    LONG n = InterlockedDecrement(&o->refs);
    if (n) return (ULONG)n;
    if (o->v.running) client_stop(o);
    if (o->owner) release(o->owner);
    free(o->room);
    free(o);
    ADD(live, -1);
    return 0;
}

/* --- strings */

static WCHAR *copy(const WCHAR *s) {
    size_t n = ((size_t)lstrlenW(s) + 1) * sizeof(WCHAR);
    WCHAR *p = (WCHAR *)malloc(n);
    if (!p) abort();
    ADD(live, 1);
    memcpy(p, s, n);
    return p;
}
static void WINAPI task_free(void *p) {
    if (p) ADD(live, -1);
    free(p);
}

/* --- properties */

typedef struct variant {
    USHORT type, pad[3];
    void *p;
    ULONGLONG more;
} variant;

static HRESULT WINAPI get_value(object *o, const void *key, variant *v) {
    (void)key;
    v->type = 31;
    v->p = copy(WIDE_NAME[o->which]);
    return 0;
}
static const any PROPERTIES[] = {(any)query, (any)add_ref, (any)release, (any)query, (any)query, (any)get_value};

/* --- services */

static HRESULT WINAPI render_get(object *o, UINT32 n, BYTE **p) {
    object *c = o->owner;
    if (lost(&c->v)) return GONE;
    voice_run(&c->v);
    if (c->asked || n > c->v.size - (UINT32)(c->v.in - c->v.out)) return (HRESULT)0x88890006;
    free(c->room);
    c->room = (BYTE *)malloc((size_t)n * c->v.frame_bytes + 1);
    if (!c->room) abort();
    c->asked = n;
    *p = c->room;
    return 0;
}
static HRESULT WINAPI render_release(object *o, UINT32 n, DWORD flags) {
    object *c = o->owner;
    (void)flags;
    if (n != c->asked) return (HRESULT)0x88890007;
    voice_put(&c->v, c->room, n);
    c->asked = 0;
    return lost(&c->v) ? GONE : 0;
}
static const any RENDER[] = {(any)query, (any)add_ref, (any)release, (any)render_get, (any)render_release};

static HRESULT WINAPI next_packet(object *o, UINT32 *n) {
    voice *v = &o->owner->v;
    if (lost(v)) return GONE;
    voice_run(v);
    *n = v->in - v->out < v->period ? 0 : v->period;
    return 0;
}
static uint64_t lie;
void fake_lie(uint64_t when) { SET(lie, when); }
static HRESULT WINAPI capture_get(object *o, BYTE **p, UINT32 *n, DWORD *flags, UINT64 *pos, UINT64 *when) {
    object *c = o->owner;
    voice *v = &c->v;
    if (next_packet(o, n)) return GONE;
    if (!*n) return (HRESULT)0x08890001;
    free(c->room);
    c->room = (BYTE *)malloc((size_t)*n * v->frame_bytes);
    if (!c->room) abort();
    *flags = v->broken ? 1 : 0;
    v->broken = 0;
    if (pos) *pos = v->out;
    if (when) *when = (v->began + aaud__scale(v->place[v->out / v->period % PACKETS], 1000000000u, v->rate)) / 100 + __atomic_exchange_n(&lie, 0, __ATOMIC_ACQ_REL);
    voice_take(v, c->room, *n);
    v->out -= *n; /* until it is given back */
    c->asked = *n;
    *p = c->room;
    return 0;
}
static HRESULT WINAPI capture_release(object *o, UINT32 n) {
    object *c = o->owner;
    if (n && n != c->asked) return (HRESULT)0x88890007;
    c->v.out += n;
    c->asked = 0;
    return 0;
}
static const any CAPTURE[] = {(any)query, (any)add_ref, (any)release, (any)capture_get, (any)capture_release, (any)next_packet};

static HRESULT WINAPI frequency(object *o, UINT64 *hz) {
    *hz = (UINT64)o->owner->v.rate * o->owner->v.frame_bytes; /* as Windows does: in bytes */
    return 0;
}
static HRESULT WINAPI position(object *o, UINT64 *pos, UINT64 *when) {
    voice *v = &o->owner->v;
    if (lost(v)) return GONE;
    voice_run(v);
    *pos = v->out * v->frame_bytes;
    if (when) *when = aaud__now_ns() / 100;
    return 0;
}
static const any CLOCK[] = {(any)query, (any)add_ref, (any)release, (any)frequency, (any)position, (any)query};

/* --- clients */

static HRESULT WINAPI initialize(object *o, int share, DWORD flags, LONGLONG length, LONGLONG period, const format *f, const GUID *session) {
    int how = GET(mood), fmt;
    DWORD tag = f->tag == 0xfffe ? f->sub.Data1 : f->tag;
    (void)period, (void)session;
    if (lost(&o->v)) return GONE;
    if (o->refused || o->v.ready || share || !(flags & 0x40000)) return (HRESULT)0x88890002;
    if (how == FAKE_BUSY) return (HRESULT)0x8889000a;
    if (how == FAKE_POOR) return (HRESULT)0x8007000e;
    if (!(flags & 0x20000) != (o->which == MICROPHONE || !o->v.echo) && o->which == MICROPHONE) return (HRESULT)0x88890003;
    fmt = tag == 3 ? AAUD_FMT_F32 : f->bits == 16 ? AAUD_FMT_S16 : f->bits == 24 ? AAUD_FMT_S24 : f->bits == 32 ? AAUD_FMT_S32 : AAUD_FMT_U8;
    if (how == FAKE_STUBBORN && (fmt != AAUD_FMT_S16 || f->rate != 44100 || f->channels != 2)) {
        o->refused = 1;
        return (HRESULT)0x88890008;
    }
    if (how == FAKE_ODD) return (HRESULT)0x88890008;
    voice_shape(&o->v, fmt, f->rate, f->channels, (uint32_t)aaud__scale((uint64_t)length, f->rate, 10000000u));
    if (o->v.size < f->rate / 50) o->v.size = f->rate / 50; /* two of its periods */
    o->v.side_in = o->which == MICROPHONE || (flags & 0x20000);
    o->v.echo = (flags & 0x20000) != 0;
    return 0;
}
static HRESULT WINAPI buffer_size(object *o, UINT32 *n) {
    *n = o->v.size;
    return lost(&o->v) ? GONE : 0;
}
static HRESULT WINAPI current_padding(object *o, UINT32 *n) {
    if (lost(&o->v)) return GONE;
    voice_run(&o->v);
    *n = (UINT32)(o->v.in - o->v.out);
    return 0;
}
static HRESULT WINAPI mix_format(object *o, format **out) {
    int how = GET(mood);
    format *f = (format *)calloc(1, sizeof *f);
    if (!f) abort();
    ADD(live, 1);
    f->channels = how == FAKE_ODD ? 11 : 2;
    f->rate = how == FAKE_STUBBORN ? 44100 : 48000;
    f->tag = how == FAKE_STUBBORN ? 1 : 3;
    f->bits = how == FAKE_STUBBORN ? 16 : 32;
    f->align = (WORD)(f->channels * f->bits / 8);
    f->byte_rate = f->rate * f->align;
    *out = f;
    (void)o;
    return 0;
}
static HRESULT WINAPI client_start(object *o) {
    if (lost(&o->v)) return GONE;
    if (!o->tick || o->v.running) return (HRESULT)0x88890014;
    voice_start(&o->v);
    o->stop = 0;
    o->thread = CreateThread(0, 0, ticker, o, 0, 0);
    if (!o->thread) abort();
    return 0;
}
static HRESULT WINAPI client_reset(object *o) {
    if (o->v.running) return (HRESULT)0x88890005;
    o->v.in = o->v.out = 0;
    return lost(&o->v) ? GONE : 0;
}
static HRESULT WINAPI set_event(object *o, HANDLE h) {
    o->tick = h;
    return 0;
}
static HRESULT WINAPI service(object *o, const GUID *id, void **out) {
    object *s;
    const any *table = id->Data1 == 0xf294acfc && !o->v.side_in ? RENDER : id->Data1 == 0xc8adbd64 && o->v.side_in ? CAPTURE : id->Data1 == 0xcd63314f ? CLOCK : 0;
    if (!table || !o->v.ready) return (HRESULT)0x88890003;
    s = make(table, o->which);
    s->owner = o;
    add_ref(o);
    *out = s;
    return 0;
}
static const any CLIENT[] = {(any)query,           (any)add_ref, (any)release,      (any)initialize, (any)buffer_size, (any)query,
                             (any)current_padding, (any)query,   (any)mix_format,   (any)query,      (any)client_start, (any)client_stop,
                             (any)client_reset,    (any)set_event, (any)service};

/* --- devices */

static HRESULT WINAPI activate(object *o, const GUID *id, DWORD context, void *params, void **out) {
    object *c;
    (void)id, (void)context, (void)params;
    if (GET(gone[o->which])) return GONE;
    c = make(CLIENT, o->which);
    c->v.card = o->which;
    c->v.generation = GET(generation[o->which]);
    ADD(opened, 1);
    *out = c;
    return 0;
}
static HRESULT WINAPI open_properties(object *o, DWORD access, void **out) {
    (void)access;
    *out = make(PROPERTIES, o->which);
    return 0;
}
static HRESULT WINAPI get_id(object *o, WCHAR **id) {
    *id = copy(WIDE_ID[o->which]);
    return 0;
}
static const any DEVICE[] = {(any)query, (any)add_ref, (any)release, (any)activate, (any)open_properties, (any)get_id, (any)query};

static UINT there(int flow, UINT want, int *card) { /* how many; the one at index want */
    UINT n = 0;
    int i;
    for (i = flow ? 2 : 0; i < (flow ? 3 : 2) && GET(mood) != FAKE_EMPTY; i++)
        if (!GET(gone[i]) && n++ == want && card) *card = i;
    return n;
}
static HRESULT WINAPI list_count(object *o, UINT *n) {
    *n = there(o->which, 0, 0);
    return 0;
}
static HRESULT WINAPI list_item(object *o, UINT i, void **out) {
    int card = -1;
    there(o->which, i, &card);
    if (card < 0) return MISSING;
    *out = make(DEVICE, card);
    return 0;
}
static const any LIST[] = {(any)query, (any)add_ref, (any)release, (any)list_count, (any)list_item};

static HRESULT WINAPI endpoints(object *o, int flow, DWORD state, void **out) {
    (void)o, (void)state;
    *out = make(LIST, flow);
    return 0;
}
static HRESULT WINAPI default_endpoint(object *o, int flow, int role, void **out) {
    int card = -1;
    (void)o, (void)role;
    if (GET(mood) != FAKE_EMPTY) card = !flow ? first_output() : GET(gone[MICROPHONE]) ? -1 : MICROPHONE;
    if (card < 0) return MISSING;
    *out = make(DEVICE, card);
    return 0;
}
static HRESULT WINAPI get_device(object *o, const WCHAR *id, void **out) {
    int i;
    (void)o;
    for (i = 0; i < 3; i++) {
        if (lstrcmpW(id, WIDE_ID[i]) || GET(mood) == FAKE_EMPTY) continue;
        *out = make(DEVICE, i); /* also when it is not there: Windows remembers it */
        return 0;
    }
    return (HRESULT)0x80070057;
}
static const any ENUMERATOR[] = {(any)query, (any)add_ref, (any)release, (any)endpoints, (any)default_endpoint, (any)get_device, (any)query, (any)query};

/* --- the libraries */

static HRESULT WINAPI co_initialize(void *reserved, DWORD kind) {
    (void)reserved, (void)kind;
    ADD(live, 1);
    return 0;
}
static void WINAPI co_uninitialize(void) { ADD(live, -1); }
static HRESULT WINAPI co_create(const GUID *class_id, void *outer, DWORD context, const GUID *id, void **out) {
    (void)outer, (void)context, (void)id;
    if (class_id->Data1 != 0xbcde0395) return (HRESULT)0x80040154;
    if (GET(mood) == FAKE_POOR) return (HRESULT)0x8007000e;
    *out = make(ENUMERATOR, 0);
    return 0;
}
static HANDLE WINAPI enter_task(const WCHAR *name, DWORD *index) {
    *index = 1;
    if (lstrcmpW(name, L"Pro Audio")) return 0;
    ADD(live, 1);
    return (HANDLE)(uintptr_t)1;
}
static BOOL WINAPI leave_task(HANDLE h) {
    if (h) ADD(live, -1);
    return TRUE;
}

static char libraries[2];

HMODULE WINAPI aaud_test_load(LPCWSTR name, HANDLE file, DWORD flags) {
    (void)file;
    if (GET(mood) == FAKE_MISSING || flags != LOAD_LIBRARY_SEARCH_SYSTEM32) return 0;
    ADD(live, 1);
    return (HMODULE)(void *)(libraries + (lstrcmpW(name, L"ole32.dll") ? 1 : 0));
}
BOOL WINAPI aaud_test_unload(HMODULE h) {
    (void)h;
    ADD(live, -1);
    return TRUE;
}
static uint64_t begun; /* what the counter showed when the computer started */
BOOL WINAPI aaud_test_counter(LARGE_INTEGER *t) {
    QueryPerformanceCounter(t);
    t->QuadPart -= (LONGLONG)GET(begun);
    return TRUE;
}
void fake_uptime(uint32_t ms) {
    LARGE_INTEGER t, hz;
    QueryPerformanceCounter(&t);
    QueryPerformanceFrequency(&hz);
    SET(begun, ms ? (uint64_t)t.QuadPart - (uint64_t)hz.QuadPart * ms / 1000 : 0);
}
FARPROC WINAPI aaud_test_proc(HMODULE h, LPCSTR name) {
    static const struct {
        const char *name;
        any fn;
    } ALL[] = {{"CoInitializeEx", (any)co_initialize}, {"CoUninitialize", (any)co_uninitialize}, {"CoCreateInstance", (any)co_create},
               {"CoTaskMemFree", (any)task_free},      {"AvSetMmThreadCharacteristicsW", (any)enter_task}, {"AvRevertMmThreadCharacteristics", (any)leave_task}};
    size_t i;
    (void)h;
    for (i = 0; i < sizeof ALL / sizeof *ALL; i++)
        if (!strcmp(ALL[i].name, name)) return (FARPROC)ALL[i].fn;
    return 0;
}
void *__imp_aaud_test_load = (void *)(uintptr_t)aaud_test_load;
void *__imp_aaud_test_unload = (void *)(uintptr_t)aaud_test_unload;
void *__imp_aaud_test_proc = (void *)(uintptr_t)aaud_test_proc;
void *__imp_aaud_test_counter = (void *)(uintptr_t)aaud_test_counter;

#else
/* ---------------------------------------------------------------- libasound.so.2 */

#include <dlfcn.h>
#include <errno.h>
#include <stdarg.h>

const char *const fake_id[3] = {"default", "hw:CARD=Phones", "hw:CARD=Mic"};

typedef struct snd_pcm {
    voice v;
    uint32_t threshold; /* it starts by itself when so much is written */
    int given; /* FAKE_PIECES: a piece since the last wait */
} snd_pcm;
typedef struct params {
    int fmt;
    unsigned rate, channels;
    unsigned long size, period;
} params;

static int fail(snd_pcm *p) { return lost(&p->v) ? -ENODEV : 0; }

static int pcm_open(snd_pcm **out, const char *name, int side, int mode) {
    int card, echo = 0, how = GET(mood);
    snd_pcm *p;
    *out = 0;
    if (!strcmp(name, "default")) card = side ? MICROPHONE : first_output();
    else if (!strcmp(name, fake_id[1]) && !side) card = HEADPHONES;
    else if (!strcmp(name, fake_id[2]) && side) card = MICROPHONE;
    else if (!strcmp(name, "pulse_monitor") && side) card = first_output(), echo = 1;
    else return -ENOENT;
    if (mode != 1) return -EINVAL;
    if (how == FAKE_EMPTY || card < 0 || GET(gone[card])) return -ENOENT;
    if (how == FAKE_BUSY) return -EBUSY;
    if (how == FAKE_POOR) return -ENOMEM;
    p = (snd_pcm *)calloc(1, sizeof *p);
    if (!p) abort();
    ADD(live, 1);
    ADD(opened, 1);
    p->v.card = card;
    p->v.side_in = side;
    p->v.echo = echo;
    p->v.generation = GET(generation[card]);
    *out = p;
    return 0;
}
static int pcm_close(snd_pcm *p) {
    free(p);
    ADD(live, -1);
    return 0;
}

static int format_of(int alsa) { return alsa == 14 ? AAUD_FMT_F32 : alsa == 2 ? AAUD_FMT_S16 : alsa == 32 ? AAUD_FMT_S24 : alsa == 10 ? AAUD_FMT_S32 : AAUD_FMT_U8; }

static int pcm_set_params(snd_pcm *p, int fmt, int access, unsigned channels, unsigned rate, int soft, unsigned us) {
    int how = GET(mood);
    (void)soft;
    if (fail(p)) return -ENODEV;
    if (access != 3 || how == FAKE_ODD || (how == FAKE_STUBBORN && (fmt != 2 || channels != 2 || rate != 44100))) return -EINVAL;
    voice_shape(&p->v, format_of(fmt), rate, channels, (uint32_t)aaud__scale(us, rate, 1000000u));
    p->v.period = p->v.size / 4;
    p->threshold = p->v.size;
    return 0;
}
static int pcm_get_params(snd_pcm *p, unsigned long *size, unsigned long *period) {
    *size = p->v.size;
    *period = p->v.period;
    return p->v.ready ? 0 : -EBADFD;
}

static int params_malloc(params **out) {
    *out = (params *)calloc(1, sizeof **out);
    if (!*out) abort();
    ADD(live, 1);
    return 0;
}
static void params_free(params *h) {
    free(h);
    ADD(live, -1);
}
static int params_any(snd_pcm *p, params *h) {
    (void)h;
    return fail(p);
}
static int set_access(snd_pcm *p, params *h, int access) {
    (void)h;
    return access == 3 ? fail(p) : -EINVAL;
}
static int set_format(snd_pcm *p, params *h, int fmt) {
    if (GET(mood) == FAKE_STUBBORN && fmt != 2) return -EINVAL;
    h->fmt = fmt;
    return fail(p);
}
static int set_channels(snd_pcm *p, params *h, unsigned *n) {
    if (GET(mood) == FAKE_ODD) *n = 11;
    if (GET(mood) == FAKE_STUBBORN) *n = 2;
    h->channels = *n;
    return fail(p);
}
static int set_rate(snd_pcm *p, params *h, unsigned *n, int *way) {
    (void)way;
    if (GET(mood) == FAKE_STUBBORN) *n = 44100;
    h->rate = *n;
    return fail(p);
}
static int set_size(snd_pcm *p, params *h, unsigned long *n) {
    h->size = *n;
    return fail(p);
}
static int set_period(snd_pcm *p, params *h, unsigned long *n, int *way) {
    (void)way;
    h->period = *n;
    return fail(p);
}
static int pcm_hw_params(snd_pcm *p, params *h) {
    voice_shape(&p->v, format_of(h->fmt), h->rate, h->channels, (uint32_t)h->size);
    p->v.period = (uint32_t)h->period;
    p->threshold = 1;
    return fail(p);
}

static int pcm_prepare(snd_pcm *p) {
    if (fail(p)) return -ENODEV;
    p->v.running = p->v.broken = 0;
    p->v.in = p->v.out = 0;
    return p->v.ready ? 0 : -EBADFD;
}
static int pcm_start(snd_pcm *p) {
    if (fail(p)) return -ENODEV;
    if (p->v.running || p->v.broken) return -EBADFD;
    if (!p->v.side_in && p->v.in == p->v.out) return -EPIPE;
    voice_start(&p->v);
    return 0;
}
static int pcm_drop(snd_pcm *p) {
    p->v.running = 0;
    p->v.in = p->v.out;
    return fail(p);
}
static long pcm_avail(snd_pcm *p) {
    if (fail(p)) return -ENODEV;
    voice_run(&p->v);
    if (p->v.broken) {
        p->v.running = 0;
        return -EPIPE;
    }
    return p->v.side_in ? (long)(p->v.in - p->v.out) : (long)(p->v.size - (p->v.in - p->v.out));
}
static long lie;
void fake_lie(uint64_t frames) { SET(lie, (long)frames); }
static long pcm_avail_update(snd_pcm *p) {
    long n;
    int ms = __atomic_exchange_n(&hang_there, 0, __ATOMIC_ACQ_REL);
    if (ms) aaud__sleep_ms((uint32_t)ms);
    n = pcm_avail(p);
    return n < 0 ? n : n + __atomic_exchange_n(&lie, 0, __ATOMIC_ACQ_REL);
}
static int pcm_wait(snd_pcm *p, int ms) {
    long n;
    p->given = 0;
    if (GET(mood) >= FAKE_PIECES) aaud__sleep_ms(10), ms -= 10;
    for (;;) {
        n = pcm_avail(p);
        if (n < 0) return (int)n;
        if (n >= (long)p->v.period) return 1;
        if (ms-- <= 0) return 0;
        aaud__sleep_ms(1);
    }
}
static int pcm_delay(snd_pcm *p, long *n) {
    if (fail(p)) return -ENODEV;
    voice_run(&p->v);
    *n = (long)(p->v.in - p->v.out);
    return 0;
}
static long pcm_writei(snd_pcm *p, const void *pcm, unsigned long frames) {
    long room = pcm_avail(p);
    if (room < 0) return room;
    if (p->v.side_in || !frames) return -EINVAL;
    if (!room) return -EAGAIN;
    if (frames > (unsigned long)room) frames = (unsigned long)room;
    voice_put(&p->v, pcm, (uint32_t)frames);
    if (!p->v.running && p->v.in - p->v.out >= p->threshold) voice_start(&p->v);
    return (long)frames;
}
static long pcm_readi(snd_pcm *p, void *pcm, unsigned long frames) {
    long there = pcm_avail(p);
    if (there < 0) return there;
    if (!p->v.side_in || !frames) return -EINVAL;
    if (!there || p->given || GET(mood) == FAKE_STUCK) return -EAGAIN;
    if (GET(mood) == FAKE_PIECES) {
        p->given = 1;
        if (there > (long)p->v.period / 4) there = (long)p->v.period / 4;
    }
    if (frames > (unsigned long)there) frames = (unsigned long)there;
    voice_take(&p->v, pcm, (uint32_t)frames);
    return (long)frames;
}
static int pcm_recover(snd_pcm *p, int err, int silent) { return !silent || err != -EPIPE ? err : pcm_prepare(p); }

/* --- the list */

static const struct hint {
    const char *name, *text, *side;
    int card;
} HINTS[] = {{"null", "Discard all samples", 0, -1},
             {"default", "Default Audio Device", 0, -1},
             {"hw:CARD=Phones", "Headphones\nDirect hardware device", "Output", HEADPHONES},
             {"hw:CARD=Mic", "Microphone", "Input", MICROPHONE},
             {"pulse_monitor", "Monitor of Speakers", "Input", -1}};
#define HINT_COUNT (sizeof HINTS / sizeof *HINTS)

static int name_hint(int card, const char *kind, void ***out) {
    void **list;
    size_t i, n = 0;
    if (card != -1 || strcmp(kind, "pcm") != 0) return -EINVAL;
    if (GET(mood) == FAKE_POOR) return -ENOMEM;
    list = (void **)calloc(HINT_COUNT + 1, sizeof *list);
    if (!list) abort();
    for (i = 0; i < HINT_COUNT && (!i || (GET(mood) != FAKE_EMPTY && first_output() >= 0)); i++)
        if (HINTS[i].card < 0 || !GET(gone[HINTS[i].card])) list[n++] = (void *)(uintptr_t)(HINTS + i);
    ADD(live, 1);
    *out = list;
    return 0;
}
static char *get_hint(const void *p, const char *what) {
    const struct hint *h = (const struct hint *)p;
    const char *s = !strcmp(what, "NAME") ? h->name : !strcmp(what, "DESC") ? h->text : h->side;
    char *copy;
    if (!s) return 0;
    copy = (char *)malloc(strlen(s) + 1); /* the caller calls free */
    if (!copy) abort();
    return strcpy(copy, s);
}
static int free_hint(void **list) {
    free(list);
    ADD(live, -1);
    return 0;
}

typedef void (*handler)(const char *, int, const char *, int, const char *, va_list);
static handler set_local(handler h) {
    (void)h;
    return 0;
}

static char library;

void *aaud_test_dlopen(const char *name, int flags) {
    (void)flags;
    if (GET(mood) == FAKE_MISSING || strcmp(name, "libasound.so.2") != 0) return 0;
    ADD(live, 1);
    return &library;
}
int aaud_test_dlclose(void *h) {
    ADD(live, -1);
    return h != &library;
}

void *aaud_test_dlsym(void *restrict h, const char *restrict name) {
    typedef void (*any)(void);
    static const struct {
        const char *name;
        any fn;
    } ALL[] = {{"snd_pcm_open", (any)pcm_open},
               {"snd_pcm_close", (any)pcm_close},
               {"snd_pcm_set_params", (any)pcm_set_params},
               {"snd_pcm_get_params", (any)pcm_get_params},
               {"snd_pcm_hw_params_malloc", (any)params_malloc},
               {"snd_pcm_hw_params_free", (any)params_free},
               {"snd_pcm_hw_params_any", (any)params_any},
               {"snd_pcm_hw_params_set_access", (any)set_access},
               {"snd_pcm_hw_params_set_format", (any)set_format},
               {"snd_pcm_hw_params_set_channels_near", (any)set_channels},
               {"snd_pcm_hw_params_set_rate_near", (any)set_rate},
               {"snd_pcm_hw_params_set_buffer_size_near", (any)set_size},
               {"snd_pcm_hw_params_set_period_size_near", (any)set_period},
               {"snd_pcm_hw_params", (any)pcm_hw_params},
               {"snd_pcm_prepare", (any)pcm_prepare},
               {"snd_pcm_start", (any)pcm_start},
               {"snd_pcm_drop", (any)pcm_drop},
               {"snd_pcm_wait", (any)pcm_wait},
               {"snd_pcm_avail_update", (any)pcm_avail_update},
               {"snd_pcm_delay", (any)pcm_delay},
               {"snd_pcm_writei", (any)pcm_writei},
               {"snd_pcm_readi", (any)pcm_readi},
               {"snd_pcm_recover", (any)pcm_recover},
               {"snd_device_name_hint", (any)name_hint},
               {"snd_device_name_get_hint", (any)get_hint},
               {"snd_device_name_free_hint", (any)free_hint},
               {"snd_lib_error_set_local", (any)set_local}};
    size_t i;
    void *p = 0;
    if (h != &library) return 0;
    for (i = 0; i < sizeof ALL / sizeof *ALL; i++)
        if (!strcmp(ALL[i].name, name)) memcpy(&p, &ALL[i].fn, sizeof p);
    return p;
}
#endif
