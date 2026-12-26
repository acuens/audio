/*
 * aaud_win.c - Windows: WASAPI in shared mode through hand-written COM tables, threads, time, and what the command line
 * needs of the system. The only file that includes windows.h. ole32.dll and avrt.dll are loaded when a stream or a
 * list of devices wants them; the program itself imports KERNEL32 and the C runtime.
 *
 * One thread per stream owns every COM object of the stream, from aaud_open to aaud_close. It gets its orders through
 * an event and answers through another.
 */
#include "aaud_internal.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <stdio.h>
#include <windows.h>

/* ---------------------------------------------------------------- threads, time */

static DWORD WINAPI thread_main(LPVOID arg) {
    aaud__thread *t = (aaud__thread *)arg;
    t->fn(t->arg);
    return 0;
}

int aaud__thread_start(aaud__thread *t, void (*fn)(void *), void *arg) {
    HANDLE h;
    t->fn = fn;
    t->arg = arg;
    h = CreateThread(0, 0, thread_main, t, 0, 0);
    t->handle = (uint64_t)(uintptr_t)h;
    return h ? AAUD_OK : AAUD_ERR_NOMEM;
}

void aaud__thread_join(aaud__thread *t) {
    HANDLE h = (HANDLE)(uintptr_t)t->handle;
    WaitForSingleObject(h, INFINITE);
    CloseHandle(h);
}

uint64_t aaud__self(void) { return GetCurrentThreadId(); }

uint64_t aaud__now_ns(void) {
    LARGE_INTEGER t, f;
    uint64_t c, hz;
    QueryPerformanceCounter(&t);
    QueryPerformanceFrequency(&f);
    c = (uint64_t)t.QuadPart;
    hz = (uint64_t)f.QuadPart;
    while (hz > UINT32_MAX) hz >>= 1, c >>= 1;
    return aaud__scale(c, 1000000000u, (uint32_t)hz);
}

void aaud__sleep_ms(uint32_t ms) { Sleep(ms); }

/* ---------------------------------------------------------------- text, files, console */

size_t aaud__win_utf8(const uint16_t *w, char *out, size_t cap) {
    return (size_t)WideCharToMultiByte(CP_UTF8, 0, w, -1, out, out ? (int)cap : 0, 0, 0);
}

/* for aaud_free; n < 0: up to the NUL, which is copied */
static WCHAR *wide(const char *s, int n, int *len) {
    int count = MultiByteToWideChar(CP_UTF8, 0, s, n, 0, 0);
    WCHAR *w = count > 0 ? (WCHAR *)aaud__calloc((uint64_t)count, sizeof(WCHAR)) : 0;
    if (w) MultiByteToWideChar(CP_UTF8, 0, s, n, w, count);
    if (len) *len = count;
    return w;
}

void *aaud__win_fopen(const char *path, int write) {
    WCHAR *w = wide(path, -1, 0);
    FILE *f = w ? _wfopen(w, write ? L"wb" : L"rb") : 0;
    aaud_free(w);
    return f;
}

int aaud__win_same_file(const char *a, const char *b) {
    const char *path[2];
    BY_HANDLE_FILE_INFORMATION info[2];
    int i, ok = 1;
    path[0] = a;
    path[1] = b;
    for (i = 0; ok && i < 2; i++) {
        WCHAR *w = wide(path[i], -1, 0);
        HANDLE h = w ? CreateFileW(w, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, 0) : INVALID_HANDLE_VALUE;
        ok = h != INVALID_HANDLE_VALUE && GetFileInformationByHandle(h, info + i);
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        aaud_free(w);
    }
    return ok && info[0].dwVolumeSerialNumber == info[1].dwVolumeSerialNumber && info[0].nFileIndexLow == info[1].nFileIndexLow &&
           info[0].nFileIndexHigh == info[1].nFileIndexHigh;
}

void aaud__win_remove(const char *path) {
    WCHAR *w = wide(path, -1, 0);
    if (w) DeleteFileW(w);
    aaud_free(w);
}

int aaud__win_console(int err, const char *text, size_t n) {
    HANDLE h = GetStdHandle(err ? STD_ERROR_HANDLE : STD_OUTPUT_HANDLE);
    DWORD mode, done;
    int len = 0;
    WCHAR *w;
    if (n > 1 << 24 || !GetConsoleMode(h, &mode)) return 0;
    w = wide(text, (int)n, &len);
    if (!w) return n == 0;
    WriteConsoleW(h, w, (DWORD)len, &done, 0);
    aaud_free(w);
    return 1;
}

/* ---------------------------------------------------------------- the part of COM and WASAPI that is used, by its binary interface */

typedef struct variant {
    USHORT type, pad[3];
    union {
        WCHAR *text;
        ULONGLONG room[2];
    } u;
} variant;

typedef struct property_key {
    GUID set;
    DWORD id;
} property_key;

typedef struct wave_format { /* WAVEFORMATEXTENSIBLE */
    WORD tag, channels;
    DWORD rate, byte_rate;
    WORD align, bits, more, valid_bits;
    DWORD mask;
    GUID sub;
} wave_format;

#define INTERFACE_HEAD(type) \
    HRESULT(WINAPI *QueryInterface)(type *, const GUID *, void **); \
    ULONG(WINAPI *AddRef)(type *); \
    ULONG(WINAPI *Release)(type *);

typedef struct properties properties;
typedef struct mm_device mm_device;
typedef struct mm_list mm_list;
typedef struct mm_enumerator mm_enumerator;
typedef struct audio_client audio_client;
typedef struct render_client render_client;
typedef struct capture_client capture_client;
typedef struct audio_clock audio_clock;

typedef struct properties_table {
    INTERFACE_HEAD(properties)
    HRESULT(WINAPI *GetCount)(properties *, DWORD *);
    HRESULT(WINAPI *GetAt)(properties *, DWORD, property_key *);
    HRESULT(WINAPI *GetValue)(properties *, const property_key *, variant *);
} properties_table;

typedef struct mm_device_table {
    INTERFACE_HEAD(mm_device)
    HRESULT(WINAPI *Activate)(mm_device *, const GUID *, DWORD, variant *, void **);
    HRESULT(WINAPI *OpenPropertyStore)(mm_device *, DWORD, properties **);
    HRESULT(WINAPI *GetId)(mm_device *, WCHAR **);
} mm_device_table;

typedef struct mm_list_table {
    INTERFACE_HEAD(mm_list)
    HRESULT(WINAPI *GetCount)(mm_list *, UINT *);
    HRESULT(WINAPI *Item)(mm_list *, UINT, mm_device **);
} mm_list_table;

typedef struct mm_enumerator_table {
    INTERFACE_HEAD(mm_enumerator)
    HRESULT(WINAPI *EnumAudioEndpoints)(mm_enumerator *, int, DWORD, mm_list **);
    HRESULT(WINAPI *GetDefaultAudioEndpoint)(mm_enumerator *, int, int, mm_device **);
    HRESULT(WINAPI *GetDevice)(mm_enumerator *, const WCHAR *, mm_device **);
} mm_enumerator_table;

typedef struct audio_client_table {
    INTERFACE_HEAD(audio_client)
    HRESULT(WINAPI *Initialize)(audio_client *, int, DWORD, LONGLONG, LONGLONG, const wave_format *, const GUID *);
    HRESULT(WINAPI *GetBufferSize)(audio_client *, UINT32 *);
    HRESULT(WINAPI *GetStreamLatency)(audio_client *, LONGLONG *);
    HRESULT(WINAPI *GetCurrentPadding)(audio_client *, UINT32 *);
    HRESULT(WINAPI *IsFormatSupported)(audio_client *, int, const wave_format *, wave_format **);
    HRESULT(WINAPI *GetMixFormat)(audio_client *, wave_format **);
    HRESULT(WINAPI *GetDevicePeriod)(audio_client *, LONGLONG *, LONGLONG *);
    HRESULT(WINAPI *Start)(audio_client *);
    HRESULT(WINAPI *Stop)(audio_client *);
    HRESULT(WINAPI *Reset)(audio_client *);
    HRESULT(WINAPI *SetEventHandle)(audio_client *, HANDLE);
    HRESULT(WINAPI *GetService)(audio_client *, const GUID *, void **);
} audio_client_table;

typedef struct render_client_table {
    INTERFACE_HEAD(render_client)
    HRESULT(WINAPI *GetBuffer)(render_client *, UINT32, BYTE **);
    HRESULT(WINAPI *ReleaseBuffer)(render_client *, UINT32, DWORD);
} render_client_table;

typedef struct capture_client_table {
    INTERFACE_HEAD(capture_client)
    HRESULT(WINAPI *GetBuffer)(capture_client *, BYTE **, UINT32 *, DWORD *, UINT64 *, UINT64 *);
    HRESULT(WINAPI *ReleaseBuffer)(capture_client *, UINT32);
    HRESULT(WINAPI *GetNextPacketSize)(capture_client *, UINT32 *);
} capture_client_table;

typedef struct audio_clock_table {
    INTERFACE_HEAD(audio_clock)
    HRESULT(WINAPI *GetFrequency)(audio_clock *, UINT64 *);
    HRESULT(WINAPI *GetPosition)(audio_clock *, UINT64 *, UINT64 *);
} audio_clock_table;

struct properties { const properties_table *v; };
struct mm_device { const mm_device_table *v; };
struct mm_list { const mm_list_table *v; };
struct mm_enumerator { const mm_enumerator_table *v; };
struct audio_client { const audio_client_table *v; };
struct render_client { const render_client_table *v; };
struct capture_client { const capture_client_table *v; };
struct audio_clock { const audio_clock_table *v; };

static const GUID CLASS_ENUMERATOR = {0xbcde0395, 0xe52f, 0x467c, {0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e}};
static const GUID ID_ENUMERATOR = {0xa95664d2, 0x9614, 0x4f35, {0xa7, 0x46, 0xde, 0x8d, 0xb6, 0x36, 0x17, 0xe6}};
static const GUID ID_CLIENT = {0x1cb9ad4c, 0xdbfa, 0x4c32, {0xb1, 0x78, 0xc2, 0xf5, 0x68, 0xa7, 0x03, 0xb2}};
static const GUID ID_RENDER = {0xf294acfc, 0x3146, 0x4483, {0xa7, 0xbf, 0xad, 0xdc, 0xa7, 0xc2, 0x60, 0xe2}};
static const GUID ID_CAPTURE = {0xc8adbd64, 0xe71e, 0x48a0, {0xa4, 0xde, 0x18, 0x5c, 0x39, 0x5c, 0xd3, 0x17}};
static const GUID ID_CLOCK = {0xcd63314f, 0x3fba, 0x4a1b, {0x81, 0x2c, 0xef, 0x96, 0x35, 0x87, 0x28, 0xe7}};
static const property_key FRIENDLY_NAME = {{0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14};
static const GUID SUB_FORMAT = {0, 0, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}}; /* Data1: 1 PCM, 3 float */

enum {
    RENDER = 0, /* EDataFlow */
    CAPTURE = 1,
    CONSOLE = 0, /* ERole */
    ACTIVE = 1,  /* DEVICE_STATE_ACTIVE */
    ANY_CONTEXT = 0x17,
    TEXT_VARIANT = 31, /* VT_LPWSTR */
    SHARED = 0,
    PACKET_BROKEN = 1, /* AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY, _SILENT, _TIMESTAMP_ERROR */
    PACKET_SILENT = 2,
    PACKET_NO_TIME = 4
};
#define FLAG_LOOPBACK 0x00020000u
#define FLAG_EVENT 0x00040000u
#define FLAG_CONVERT 0x88000000u /* AUTOCONVERTPCM | SRC_DEFAULT_QUALITY */
#define E_GONE ((HRESULT)0x88890004)
#define E_WRONG_SIDE ((HRESULT)0x88890003)
#define E_NO_FORMAT ((HRESULT)0x88890008)
#define E_TAKEN ((HRESULT)0x8889000a)
#define E_NO_ENDPOINT ((HRESULT)0x8889000f)
#define E_NO_SERVICE ((HRESULT)0x88890010)
#define E_RESOURCES_GONE ((HRESULT)0x88890026)
#define E_NOT_FOUND ((HRESULT)0x80070490)
#define E_NO_CLASS ((HRESULT)0x80040154)
#define E_BAD_NAME ((HRESULT)0x80070057)
#define E_NO_MEMORY ((HRESULT)0x8007000e)
#define E_NO_SERVER ((HRESULT)0x800706ba) /* the audio service: not there, disabled, not installed, not started */
#define E_DISABLED ((HRESULT)0x80070422)
#define E_NOT_INSTALLED ((HRESULT)0x80070424)
#define E_NOT_STARTED ((HRESULT)0x80070426)
#define S_NO_PACKET ((HRESULT)0x08890001)

static int code(HRESULT hr) {
    if (hr >= 0) return AAUD_OK;
    if (hr == E_GONE || hr == E_RESOURCES_GONE) return AAUD_ERR_DISCONNECTED;
    if (hr == E_NOT_FOUND || hr == E_NO_CLASS || hr == E_BAD_NAME || hr == E_NO_SERVICE || hr == E_NO_ENDPOINT || hr == E_WRONG_SIDE) return AAUD_ERR_NO_DEVICE;
    if (hr == E_NO_SERVER || hr == E_DISABLED || hr == E_NOT_INSTALLED || hr == E_NOT_STARTED) return AAUD_ERR_NO_DEVICE;
    if (hr == E_TAKEN) return AAUD_ERR_BUSY;
    if (hr == E_NO_FORMAT) return AAUD_ERR_FORMAT;
    if (hr == E_NO_MEMORY) return AAUD_ERR_NOMEM;
    return AAUD_ERR_IO;
}

/* an interface or NULL; then it is NULL */
#define DROP(p) ((p) ? (void)(p)->v->Release(p) : (void)0, (p) = 0)

typedef void (*any_function)(void);

typedef struct ole {
    HMODULE dll;
    int inited;
    HRESULT(WINAPI *Initialize)(void *, DWORD);
    void(WINAPI *Uninitialize)(void);
    HRESULT(WINAPI *CreateInstance)(const GUID *, void *, DWORD, const GUID *, void **);
    void(WINAPI *Free)(void *);
} ole;

static void ole_close(ole *o) {
    if (o->inited) o->Uninitialize();
    if (o->dll) FreeLibrary(o->dll);
    o->inited = 0;
    o->dll = 0;
}

static int ole_open(ole *o) {
    aaud__zero(o, sizeof *o);
    o->dll = LoadLibraryExW(L"ole32.dll", 0, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!o->dll) return AAUD_ERR_NO_DEVICE;
    o->Initialize = (HRESULT(WINAPI *)(void *, DWORD))(any_function)GetProcAddress(o->dll, "CoInitializeEx");
    o->Uninitialize = (void(WINAPI *)(void))(any_function)GetProcAddress(o->dll, "CoUninitialize");
    o->CreateInstance =
        (HRESULT(WINAPI *)(const GUID *, void *, DWORD, const GUID *, void **))(any_function)GetProcAddress(o->dll, "CoCreateInstance");
    o->Free = (void(WINAPI *)(void *))(any_function)GetProcAddress(o->dll, "CoTaskMemFree");
    if (!o->Initialize || !o->Uninitialize || !o->CreateInstance || !o->Free) {
        ole_close(o);
        return AAUD_ERR_NO_DEVICE;
    }
    o->inited = o->Initialize(0, 0) >= 0; /* no: this thread already has the other kind of apartment, which is fine */
    return AAUD_OK;
}

static mm_enumerator *enumerator(const ole *o, HRESULT *hr) {
    void *p = 0;
    *hr = o->CreateInstance(&CLASS_ENUMERATOR, 0, ANY_CONTEXT, &ID_ENUMERATOR, &p);
    return *hr >= 0 ? (mm_enumerator *)p : 0;
}

/* ---------------------------------------------------------------- formats */

static int fmt_of(const wave_format *f, int *fmt, uint32_t *rate, uint32_t *channels) {
    uint32_t tag = f->tag, bytes = f->bits / 8u;
    if (tag == 0xfffe) {
        if (f->more < 22 || memcmp(&f->sub.Data2, &SUB_FORMAT.Data2, sizeof(GUID) - 4) != 0) return AAUD_ERR_UNSUPPORTED;
        tag = f->sub.Data1;
    }
    if (tag == 3 && bytes == 4) *fmt = AAUD_FMT_F32;
    else if (tag == 1 && bytes >= 1 && bytes <= 4) *fmt = bytes == 1 ? AAUD_FMT_U8 : bytes == 2 ? AAUD_FMT_S16 : bytes == 3 ? AAUD_FMT_S24 : AAUD_FMT_S32;
    else return AAUD_ERR_UNSUPPORTED;
    *rate = f->rate;
    *channels = f->channels;
    return f->align == bytes * f->channels && aaud__good_shape(*rate, *channels) ? AAUD_OK : AAUD_ERR_UNSUPPORTED;
}

static void own_format(const aaud_cfg *c, wave_format *f) {
    static const uint16_t MASK[9] = {0, 4, 3, 7, 0x33, 0x37, 0x3f, 0x70f, 0x63f};
    uint32_t bytes = aaud_fmt_bytes(c->fmt);
    f->tag = 0xfffe;
    f->channels = (WORD)c->channels;
    f->rate = c->rate;
    f->align = (WORD)(bytes * c->channels);
    f->byte_rate = c->rate * f->align;
    f->bits = f->valid_bits = (WORD)(bytes * 8);
    f->more = 22;
    f->mask = MASK[c->channels];
    f->sub = SUB_FORMAT;
    f->sub.Data1 = c->fmt == AAUD_FMT_F32 ? 3 : 1;
}

/* ---------------------------------------------------------------- the list of devices */

/* id and name; 0 when the id is longer than a program can give back */
static int describe(const ole *o, mm_device *dev, aaud_device_info *info) {
    WCHAR *id = 0;
    properties *props = 0;
    audio_client *client = 0;
    wave_format *mix = 0;
    void *p = 0;
    size_t n;
    int fmt;
    aaud__zero(info, sizeof *info);
    if (dev->v->GetId(dev, &id) < 0 || !id) return 0;
    n = aaud__win_utf8(id, 0, 0);
    if (n && n <= sizeof info->id) aaud__win_utf8(id, info->id, sizeof info->id);
    o->Free(id);
    if (!info->id[0]) return 0;
    if (dev->v->OpenPropertyStore(dev, 0, &props) >= 0) {
        variant v;
        aaud__zero(&v, sizeof v);
        if (props->v->GetValue(props, &FRIENDLY_NAME, &v) >= 0 && v.type == TEXT_VARIANT && v.u.text) {
            char *text;
            n = aaud__win_utf8(v.u.text, 0, 0);
            text = n ? (char *)aaud__calloc(n, 1) : 0;
            if (text) {
                aaud__win_utf8(v.u.text, text, n);
                aaud__copy(info->name, text, aaud__utf8_cut(text, n - 1, sizeof info->name - 1));
                aaud_free(text);
            }
            o->Free(v.u.text);
        }
        DROP(props);
    }
    if (dev->v->Activate(dev, &ID_CLIENT, ANY_CONTEXT, 0, &p) >= 0) {
        client = (audio_client *)p;
        if (client->v->GetMixFormat(client, &mix) >= 0 && mix) {
            if (fmt_of(mix, &fmt, &info->rate, &info->channels)) info->rate = info->channels = 0;
            o->Free(mix);
        }
        DROP(client);
    }
    return 1;
}

static int win_devices(int dir, aaud_device_info *out, size_t cap, size_t *count) {
    int flow = dir == AAUD_CAPTURE ? CAPTURE : RENDER, rc;
    ole o;
    HRESULT hr;
    mm_enumerator *e;
    mm_list *list = 0;
    mm_device *dev = 0;
    aaud_device_info *info;
    char first[256] = "";
    UINT i, n = 0;
    rc = ole_open(&o);
    if (rc) return rc;
    info = (aaud_device_info *)aaud__calloc(1, sizeof *info);
    e = enumerator(&o, &hr);
    if (info && e) {
        if (e->v->GetDefaultAudioEndpoint(e, flow, CONSOLE, &dev) >= 0) {
            if (describe(&o, dev, info)) aaud__copy(first, info->id, sizeof first);
            DROP(dev);
        }
        hr = e->v->EnumAudioEndpoints(e, flow, ACTIVE, &list);
        if (hr >= 0) hr = list->v->GetCount(list, &n);
        for (i = 0; hr >= 0 && i < n; i++) {
            if (list->v->Item(list, i, &dev) < 0) continue; /* went away just now */
            if (describe(&o, dev, info)) {
                info->dir = dir;
                info->backend = AAUD_BACKEND_WASAPI;
                info->is_default = !strcmp(info->id, first);
                if (*count < cap) out[*count] = *info;
                ++*count;
            }
            DROP(dev);
        }
    }
    rc = info ? code(hr) : AAUD_ERR_NOMEM;
    aaud_free(info);
    DROP(list);
    DROP(e);
    ole_close(&o);
    return rc;
}

/* ---------------------------------------------------------------- a stream, on its thread */

enum { ORDER_START = 1, ORDER_STOP = 2, ORDER_END = 3 };

typedef struct machine {
    aaud_stream *s;
    aaud__thread thread;
    int threaded;
    HANDLE order, answer, audio; /* events */
    int what;                    /* atomic: ORDER_* */
    int rc;                      /* of the last order; handed over by the answer event */
    /* the thread's own */
    ole o;
    audio_client *client;
    render_client *play;
    capture_client *take;
    audio_clock *clock;
    uint32_t size; /* of the device's buffer in frames */
    uint32_t hz;   /* of the clock's position; 0: do not ask it */
    uint64_t given;
    aaud__gap gap;
} machine;

static void rig_down(machine *m) {
    if (m->client) m->client->v->Stop(m->client);
    DROP(m->play);
    DROP(m->take);
    DROP(m->clock);
    DROP(m->client);
}

/* the device by its id, or the default one; everything up to Start */
static int rig_up(machine *m, const char *id) {
    aaud_stream *s = m->s;
    const aaud_cfg *c = &s->cfg;
    int flow = c->dir == AAUD_CAPTURE ? CAPTURE : RENDER, turn, fmt = c->fmt, rc = AAUD_OK;
    uint32_t rate = c->rate, channels = c->channels, frames = c->flags & AAUD_F_LOW_LATENCY ? 2 * c->period_frames : c->buffer_frames;
    LONGLONG length = (LONGLONG)aaud__scale(frames, 10000000u, c->rate);
    DWORD flags = FLAG_EVENT | (c->dir == AAUD_LOOPBACK ? FLAG_LOOPBACK : 0);
    mm_device *dev = 0;
    mm_enumerator *e;
    wave_format own, *mix = 0;
    UINT64 hz = 0;
    HRESULT hr;
    void *p = 0;
    e = enumerator(&m->o, &hr);
    if (!e) return code(hr);
    if (id && id[0]) {
        WCHAR *w = wide(id, -1, 0);
        hr = w ? e->v->GetDevice(e, w, &dev) : E_NO_MEMORY;
        aaud_free(w);
    } else {
        hr = e->v->GetDefaultAudioEndpoint(e, flow, CONSOLE, &dev);
    }
    DROP(e);
    aaud__zero(&own, sizeof own);
    own_format(c, &own);
    for (turn = 0; hr >= 0 && turn < 2; turn++) { /* the stream's format, which Windows converts; else the mixer's, and we do */
        const wave_format *f = &own;
        DROP(m->client); /* one that has refused a format is of no more use */
        hr = dev->v->Activate(dev, &ID_CLIENT, ANY_CONTEXT, 0, &p);
        if (hr < 0) break;
        m->client = (audio_client *)p;
        if (turn) {
            hr = m->client->v->GetMixFormat(m->client, &mix);
            if (hr < 0 || !mix) break;
            rc = fmt_of(mix, &fmt, &rate, &channels);
            if (rc) break;
            f = mix;
        }
        hr = m->client->v->Initialize(m->client, SHARED, flags | (turn ? 0 : FLAG_CONVERT), length, 0, f, 0);
        if (hr >= 0 || hr == E_GONE) break;
        if (!turn) hr = 0;
    }
    if (mix) m->o.Free(mix);
    DROP(dev);
    if (hr >= 0 && !rc) hr = m->client->v->SetEventHandle(m->client, m->audio);
    if (hr >= 0 && !rc) hr = m->client->v->GetBufferSize(m->client, &m->size);
    p = 0;
    if (hr >= 0 && !rc) hr = m->client->v->GetService(m->client, c->dir == AAUD_PLAY ? &ID_RENDER : &ID_CAPTURE, &p);
    if (hr >= 0 && !rc) {
        if (c->dir == AAUD_PLAY) m->play = (render_client *)p;
        else m->take = (capture_client *)p;
        p = 0;
        m->hz = 0;
        if (m->client->v->GetService(m->client, &ID_CLOCK, &p) >= 0) {
            m->clock = (audio_clock *)p;
            if (m->clock->v->GetFrequency(m->clock, &hz) >= 0 && hz <= UINT32_MAX) m->hz = (uint32_t)hz;
        }
        rc = aaud__bridge_set(s, fmt, rate, channels);
    }
    if (!rc) rc = code(hr);
    if (rc) rig_down(m);
    return rc == AAUD_ERR_DISCONNECTED ? AAUD_ERR_NO_DEVICE : rc;
}

/* a time that the system gives, in 100 ns, or 0; one that is not within a minute of mine is none */
static uint64_t time_of(UINT64 when, uint64_t mine) {
    uint64_t ns = when > UINT64_MAX / 100 ? 0 : when * 100;
    return ns && (ns > mine ? ns - mine : mine - ns) < UINT64_C(60000000000) ? ns : mine;
}

/* fills what is free of the device's buffer */
static HRESULT play_on(machine *m) {
    UINT32 padding = 0, n;
    UINT64 pos = 0, when = 0;
    BYTE *p = 0;
    uint64_t at, late;
    HRESULT hr = m->client->v->GetCurrentPadding(m->client, &padding);
    if (hr < 0) return hr;
    n = padding < m->size ? m->size - padding : 0;
    if (n) {
        hr = m->play->v->GetBuffer(m->play, n, &p);
        if (hr < 0) return hr;
        aaud__render(m->s, p, n);
        hr = m->play->v->ReleaseBuffer(m->play, n, 0);
        if (hr < 0) return hr;
        m->given += n;
    }
    late = (uint64_t)padding + n;
    when = 0;
    if (m->hz && m->clock->v->GetPosition(m->clock, &pos, &when) == 0) {
        at = aaud__scale(pos, m->s->br.dev_rate, m->hz);
        late = m->given > at ? m->given - at : 0;
    }
    aaud__publish(m->s, late, time_of(when, aaud__now_ns()));
    return 0;
}

/* everything that has arrived; for a loopback also the silence that did not */
static HRESULT take_in(machine *m) {
    aaud_stream *s = m->s;
    int fill = s->cfg.dir == AAUD_LOOPBACK && (s->cfg.flags & AAUD_F_LOOPBACK_SILENCE), some = 0;
    uint32_t rate = s->br.dev_rate, quiet;
    uint64_t now = aaud__now_ns(); /* before the questions: there is no silence yet for the time after them */
    HRESULT hr;
    for (;;) {
        UINT32 n = 0;
        DWORD flags = 0;
        UINT64 pos = 0, when = 0;
        uint64_t first, length;
        BYTE *p = 0;
        hr = m->take->v->GetNextPacketSize(m->take, &n);
        if (hr < 0) return hr;
        if (!n) break;
        hr = m->take->v->GetBuffer(m->take, &p, &n, &flags, &pos, &when);
        if (hr < 0) return hr;
        if (hr == S_NO_PACKET || !n) break;
        length = aaud__scale(n, 1000000000u, rate);
        first = aaud__now_ns();
        first = time_of(flags & PACKET_NO_TIME ? 0 : when, first > length ? first - length : 0);
        if (fill) {
            quiet = aaud__gap_packet(&m->gap, first, n);
            aaud__capture(s, 0, quiet);
        }
        if ((flags & PACKET_BROKEN) && m->given && s->cfg.dir == AAUD_CAPTURE) s->xruns++; /* a loopback starts anew after silence */
        aaud__capture(s, flags & PACKET_SILENT ? 0 : p, n);
        m->given += n;
        some = 1;
        aaud__publish(s, 0, first + length);
        hr = m->take->v->ReleaseBuffer(m->take, n);
        if (hr < 0) return hr;
    }
    if (!some) {
        quiet = aaud__quiet(s, &m->gap, now);
        if (quiet) aaud__publish(s, 0, m->gap.end_ns);
    }
    return 0;
}

static int go(machine *m) {
    HRESULT hr = 0;
    m->given = 0;
    m->client->v->Reset(m->client);
    if (m->play) hr = play_on(m); /* a full buffer first */
    if (hr >= 0) hr = m->client->v->Start(m->client);
    return code(hr);
}

/* the timeline of a loopback begins here, and goes on over a change of the device */
static void begin_gap(machine *m, uint64_t from) {
    uint32_t rate = m->s->br.dev_rate, hold = 2 * m->s->cfg.period_frames;
    if (hold > rate) hold = rate;
    aaud__gap_start(&m->gap, from, rate, hold < rate * 3 / 100 ? rate * 3 / 100 : hold);
}

/* sound on; a device that does not want to is closed */
static int begin(machine *m) {
    int rc;
    begin_gap(m, aaud__now_ns());
    rc = go(m);
    if (rc) rig_down(m);
    return rc;
}

/* until aaud_stop, 1, or until the device is lost for good, 0 */
static int run(machine *m) {
    aaud_stream *s = m->s;
    HANDLE both[2];
    DWORD timeout = s->cfg.dir == AAUD_LOOPBACK ? 10 : 200;
    both[0] = m->order;
    both[1] = m->audio;
    for (;;) {
        HRESULT hr;
        if (WaitForMultipleObjects(2, both, FALSE, timeout) == WAIT_OBJECT_0) return 1;
        hr = m->play ? play_on(m) : take_in(m);
        if (hr >= 0) continue;
        rig_down(m);
        AAUD_STORE(&s->state, AAUD_STATE_DISCONNECTED);
        aaud__event(s, AAUD_EVT_DISCONNECTED, code(hr));
        for (;;) {
            if (!aaud__recovering(s)) return AAUD_LOAD(&s->quit) ? WaitForSingleObject(m->order, INFINITE) == WAIT_OBJECT_0 : 0;
            if (WaitForSingleObject(m->order, 250) == WAIT_OBJECT_0) return 1;
            aaud__quiet(s, &m->gap, aaud__now_ns());
            if (rig_up(m, s->id) && (!s->id[0] || rig_up(m, 0))) continue;
            begin_gap(m, m->gap.end_ns);
            if (!go(m)) break;
            rig_down(m);
        }
        AAUD_STORE(&s->state, AAUD_STATE_RUNNING);
        aaud__event(s, AAUD_EVT_RECOVERED, AAUD_OK);
    }
}

static void answer(machine *m, int rc) {
    m->rc = rc;
    SetEvent(m->answer);
}

static void win_thread(void *arg) {
    machine *m = (machine *)arg;
    HMODULE avrt = LoadLibraryExW(L"avrt.dll", 0, LOAD_LIBRARY_SEARCH_SYSTEM32); /* without it: an ordinary thread */
    HANDLE(WINAPI * enter)(const WCHAR *, DWORD *) = 0;
    BOOL(WINAPI * leave)(HANDLE) = 0;
    HANDLE task = 0;
    DWORD index = 0;
    int rc = ole_open(&m->o), what;
    if (avrt) {
        enter = (HANDLE(WINAPI *)(const WCHAR *, DWORD *))(any_function)GetProcAddress(avrt, "AvSetMmThreadCharacteristicsW");
        leave = (BOOL(WINAPI *)(HANDLE))(any_function)GetProcAddress(avrt, "AvRevertMmThreadCharacteristics");
    }
    if (!rc) rc = rig_up(m, m->s->id);
    answer(m, rc);
    for (;;) {
        WaitForSingleObject(m->order, INFINITE);
        what = AAUD_LOAD(&m->what);
        if (what == ORDER_END) break;
        if (what == ORDER_START) {
            rc = m->client ? begin(m) : AAUD_ERR_NO_DEVICE;
            if (rc) { /* it was lost before, or while nothing ran */
                rc = rig_up(m, m->s->id);
                if (!rc) rc = begin(m);
            }
            answer(m, rc);
            if (rc) continue;
            if (enter && leave) task = enter(L"Pro Audio", &index);
            rc = run(m);
            if (task) leave(task);
            task = 0;
            if (!rc) continue; /* the order to stop is still to come */
            if (m->client) m->client->v->Stop(m->client);
            what = AAUD_LOAD(&m->what);
        }
        answer(m, AAUD_OK);
        if (what == ORDER_END) break;
    }
    rig_down(m);
    ole_close(&m->o);
    if (avrt) FreeLibrary(avrt);
}

static int order(machine *m, int what) {
    AAUD_STORE(&m->what, what);
    SetEvent(m->order);
    WaitForSingleObject(m->answer, INFINITE);
    return m->rc;
}

static int win_open(aaud_stream *s) {
    machine *m = (machine *)aaud__calloc(1, sizeof *m);
    int rc;
    if (!m) return AAUD_ERR_NOMEM;
    s->be = m;
    m->s = s;
    m->order = CreateEventW(0, FALSE, FALSE, 0);
    m->answer = CreateEventW(0, FALSE, FALSE, 0);
    m->audio = CreateEventW(0, FALSE, FALSE, 0);
    if (!m->order || !m->answer || !m->audio) return AAUD_ERR_NOMEM;
    rc = aaud__thread_start(&m->thread, win_thread, m);
    if (rc) return rc;
    m->threaded = 1;
    WaitForSingleObject(m->answer, INFINITE);
    return m->rc;
}

static int win_start(aaud_stream *s) { return order((machine *)s->be, ORDER_START); }
static void win_stop(aaud_stream *s) { order((machine *)s->be, ORDER_STOP); }

static void win_close(aaud_stream *s) {
    machine *m = (machine *)s->be;
    if (!m) return;
    if (m->threaded) {
        AAUD_STORE(&m->what, (int)ORDER_END);
        SetEvent(m->order);
        aaud__thread_join(&m->thread);
    }
    if (m->order) CloseHandle(m->order);
    if (m->answer) CloseHandle(m->answer);
    if (m->audio) CloseHandle(m->audio);
    aaud_free(m);
}

const aaud__ops aaud__system_ops = {win_devices, win_open, win_start, win_stop, win_close};
#endif
