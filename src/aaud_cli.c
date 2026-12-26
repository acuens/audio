/*
 * aaud_cli.c - the program acuens-audio: devices, play, record, tone, convert, inspect and --selftest. Files of any
 * length go through in blocks. With --json one object in one line is all that is printed, also for an error.
 *
 * Exit status: 0 done, 1 failed, 2 wrong arguments, 3 no device or the device went away.
 */
#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#define _FILE_OFFSET_BITS 64
#endif
#include "aaud_internal.h"

#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#define seek_to _fseeki64
#define where _ftelli64
#else
#include <sys/stat.h>
#include <sys/types.h>
#define seek_to fseeko
#define where ftello
#endif

#define BLOCK 4096u /* frames at a time */
#define HEAD_BYTES 65536u

static volatile sig_atomic_t stop_asked;

static void on_signal(int sig) {
    (void)sig;
    stop_asked = 1;
}

/* ---------------------------------------------------------------- what is printed */

typedef struct text {
    char *p;
    size_t n, cap;
} text;

typedef struct run {
    const char *command; /* NULL before it is known */
    int json;
    int fields; /* the JSON object has been opened */
    text out;
} run;

static void add(text *t, const char *s, size_t n) {
    if (!t->p || t->cap - t->n < n + 1) {
        size_t cap = (t->cap + n + 256) * 2;
        char *p = (char *)realloc(t->p, cap);
        if (!p) {
            fputs("acuens-audio: out of memory\n", stderr);
            exit(1);
        }
        t->p = p;
        t->cap = cap;
    }
    memcpy(t->p + t->n, s, n);
    t->n += n;
    t->p[t->n] = 0;
}

static void adds(text *t, const char *s) { add(t, s, strlen(s)); }

#if defined(__GNUC__) && !defined(_WIN32)
__attribute__((format(printf, 2, 3)))
#endif
static void addf(text *t, const char *fmt, ...) { /* short things; text of the user's goes through add */
    char line[512];
    va_list args;
    int n;
    va_start(args, fmt);
    n = vsnprintf(line, sizeof line, fmt, args);
    va_end(args);
    if (n > 0) add(t, line, (size_t)n < sizeof line ? (size_t)n : sizeof line - 1);
}

/* bytes of the UTF-8 character at s, 0 when it is none */
static size_t character(const unsigned char *s) {
    if (s[0] < 0x80) return 1;
    if (s[0] >= 0xc2 && s[0] < 0xe0 && (s[1] & 0xc0) == 0x80) return 2;
    if ((s[0] & 0xf0) == 0xe0 && (s[1] & 0xc0) == 0x80 && (s[2] & 0xc0) == 0x80 && !(s[0] == 0xe0 && s[1] < 0xa0) && !(s[0] == 0xed && s[1] >= 0xa0)) return 3;
    if (s[0] >= 0xf0 && s[0] < 0xf5 && (s[1] & 0xc0) == 0x80 && (s[2] & 0xc0) == 0x80 && (s[3] & 0xc0) == 0x80 && !(s[0] == 0xf0 && s[1] < 0x90) &&
        !(s[0] == 0xf4 && s[1] >= 0x90))
        return 4;
    return 0;
}

static void add_string(text *t, const char *s) {
    add(t, "\"", 1);
    while (*s) {
        size_t n = character((const unsigned char *)s);
        if (!n) {
            add(t, "\\ufffd", 6);
            n = 1;
        } else if (*s == '"' || *s == '\\') {
            addf(t, "\\%c", *s);
        } else if ((unsigned char)*s < 0x20 || *s == 0x7f) {
            addf(t, "\\u%04x", (unsigned)*s);
        } else {
            add(t, s, n);
        }
        s += n;
    }
    add(t, "\"", 1);
}

static void key(run *r, const char *name) {
    if (!r->fields) {
        r->fields = 1;
        addf(&r->out, "{\"schema\":\"acuens-audio/1\",\"version\":\"%s\"", aaud_version());
        if (r->command) addf(&r->out, ",\"command\":\"%s\"", r->command);
    }
    addf(&r->out, ",\"%s\":", name);
}
static void key_string(run *r, const char *name, const char *value) {
    key(r, name);
    add_string(&r->out, value);
}
static void key_bool(run *r, const char *name, int value) {
    key(r, name);
    adds(&r->out, value ? "true" : "false");
}
static void key_count(run *r, const char *name, uint64_t value) {
    key(r, name);
    addf(&r->out, "%llu", (unsigned long long)value);
}
static void key_number(run *r, const char *name, double value) {
    key(r, name);
    addf(&r->out, "%.9g", value);
}

/* everything at once, at the end; returns the exit status */
static int print(run *r, int status) {
    FILE *to = status && !r->json ? stderr : stdout;
    size_t n;
    if (r->json) adds(&r->out, "}\n");
    n = r->out.n;
#ifdef _WIN32
    if (n && aaud__win_console(to == stderr, r->out.p, n)) n = 0;
#endif
    if (n && fwrite(r->out.p, 1, n, to) != n && !status) status = 1;
    if (fflush(to) && !status) status = 1;
    free(r->out.p);
    return status;
}

static int fail(run *r, int status, int rc, const char *what, const char *detail) {
    text t = {0, 0, 0};
    if (rc == AAUD_ERR_NO_DEVICE || rc == AAUD_ERR_DISCONNECTED) status = 3;
    if (!r->json) adds(&t, "acuens-audio: ");
    adds(&t, what);
    if (detail) {
        adds(&t, ": ");
        adds(&t, detail);
    }
    if (r->json) {
        key_bool(r, "ok", 0);
        key(r, "code");
        addf(&r->out, "%d", rc);
        key_string(r, "error", t.p);
        free(t.p);
    } else {
        adds(&t, "\n");
        free(r->out.p);
        r->out = t;
    }
    return print(r, status);
}

static int fail_rc(run *r, int rc, const char *detail) { return fail(r, 1, rc, aaud_strerror(rc), detail); }

/* ---------------------------------------------------------------- arguments */

enum { DEVICES = 1, PLAY = 2, RECORD = 4, TONE = 8, CONVERT = 16, INSPECT = 32 };

typedef struct args {
    const char *dir, *backend, *device, *format, *quality, *out, *file[2];
    double volume, duration, freq, amp, rate, channels;
    int loopback, silence, dither, json, files;
} args;

static const struct {
    const char *name;
    int command, files;
} COMMANDS[] = {{"devices", DEVICES, 0}, {"play", PLAY, 1}, {"record", RECORD, 1}, {"tone", TONE, 0}, {"convert", CONVERT, 2}, {"inspect", INSPECT, 1}};

typedef struct option {
    const char *name;
    int commands;
    char kind; /* f flag, w one of the words, s any text, n whole number, d number */
    size_t at; /* in args */
    const char *words;
    double min, max;
} option;

#define AT(field) offsetof(args, field)
static const option OPTIONS[] = {
    {"--json", 63, 'f', AT(json), 0, 0, 0},
    {"--dir", DEVICES, 'w', AT(dir), " play capture loopback all ", 0, 0},
    {"--backend", DEVICES | PLAY | RECORD | TONE, 'w', AT(backend), " auto null ", 0, 0},
    {"--device", PLAY | RECORD, 's', AT(device), 0, 0, 0},
    {"--volume", PLAY, 'd', AT(volume), 0, 0, 16},
    {"--loopback", RECORD, 'f', AT(loopback), 0, 0, 0},
    {"--silence", RECORD, 'f', AT(silence), 0, 0, 0},
    {"--rate", RECORD | TONE | CONVERT, 'n', AT(rate), 0, AAUD_MIN_RATE, AAUD_MAX_RATE},
    {"--channels", RECORD | TONE | CONVERT, 'n', AT(channels), 0, AAUD_MIN_CHANNELS, AAUD_MAX_CHANNELS},
    {"--format", RECORD, 'w', AT(format), " s16 f32 s24 ", 0, 0},
    {"--format", TONE, 'w', AT(format), " s16 f32 ", 0, 0},
    {"--format", CONVERT, 'w', AT(format), " f32 s16 s24 s32 u8 ", 0, 0},
    {"--duration", RECORD | TONE, 'd', AT(duration), 0, 0.001, 604800},
    {"--freq", TONE, 'd', AT(freq), 0, 0, AAUD_MAX_RATE / 2},
    {"--amp", TONE, 'd', AT(amp), 0, 0, 1},
    {"--out", TONE, 's', AT(out), 0, 0, 0},
    {"--quality", CONVERT, 'w', AT(quality), " linear cubic sinc ", 0, 0},
    {"--dither", CONVERT, 'f', AT(dither), 0, 0, 0}};
#define OPTION_COUNT (sizeof OPTIONS / sizeof *OPTIONS)

static const char HELP[] =
    "acuens-audio " AAUD_VERSION ": play, record and convert sound; one file, no libraries\n"
    "\n"
    "  devices [--dir play|capture|loopback|all] [--backend auto|null]\n"
    "  play IN.wav [--device ID] [--backend auto|null] [--volume 0-16]\n"
    "  record OUT.wav [--loopback] [--device ID] [--rate 48000] [--channels 2] [--format s16|f32|s24]\n"
    "         [--duration SEC] [--silence] [--backend auto|null]\n"
    "         --loopback records what the system plays; --silence keeps its pauses. Ctrl+C ends a recording\n"
    "  tone [--freq 440] [--amp 0.25] [--duration 1] [--rate 48000] [--channels 2] [--format s16|f32]\n"
    "       [--out FILE] [--backend auto|null]\n"
    "  convert IN.wav OUT.wav [--rate R] [--channels C] [--format f32|s16|s24|s32|u8]\n"
    "          [--quality linear|cubic|sinc] [--dither]\n"
    "  inspect IN.wav\n"
    "  --selftest, --version, --help\n"
    "\n"
    "--json prints one JSON object in one line. The null backend is a virtual sound card.\n"
    "Exit status: 0 done, 1 failed, 2 wrong arguments, 3 no device or device gone.\n";

/* words begins and ends with a space, as each of them does */
static int one_of(const char *words, const char *s) {
    const char *p = words;
    size_t n = strlen(s);
    if (!n || strchr(s, ' ')) return 0;
    while ((p = strstr(p, s)) != 0) {
        if (p[-1] == ' ' && p[n] == ' ') return 1;
        p++;
    }
    return 0;
}

static int number(const char *s, int whole, double min, double max, double *to) {
    char *end;
    if (!*s || strlen(s) > 40 || strspn(s, whole ? "0123456789" : "0123456789.eE+-") != strlen(s)) return 0;
    *to = strtod(s, &end);
    return !*end && *to >= min && *to <= max;
}

/* its place in OPTIONS, OPTION_COUNT when the command has none of that name */
static size_t option_of(int command, const char *name) {
    size_t k;
    for (k = 0; k < OPTION_COUNT; k++)
        if ((OPTIONS[k].commands & command) && !strcmp(OPTIONS[k].name, name)) break;
    return k;
}

/* --json among the options: not as the value of another one, not after --. Before parse, whose complaints need it. */
static int wants_json(int argc, char **argv, int command) {
    int i;
    for (i = 1; i < argc && strcmp(argv[i], "--") != 0; i++) {
        size_t at = option_of(command, argv[i]);
        if (!strcmp(argv[i], "--json")) return 1;
        i += at < OPTION_COUNT && OPTIONS[at].kind != 'f';
    }
    return 0;
}

/* NULL, or what is wrong; *culprit is the argument. seen: bit k for OPTIONS[k] */
static const char *parse(int argc, char **argv, int command, int want, uint32_t seen, args *a, const char **culprit) {
    int i, plain = 0;
    size_t at;
    for (i = 2; i < argc; i++) {
        char *to = (char *)a;
        *culprit = argv[i];
        if (plain || argv[i][0] != '-') {
            if (a->files == want) return "one argument too many";
            if (!argv[i][0]) return "a file name is empty";
            a->file[a->files++] = argv[i];
            continue;
        }
        if (!strcmp(argv[i], "--")) {
            plain = 1; /* what follows is a file, also when it is called -x */
            continue;
        }
        at = option_of(command, argv[i]);
        if (at == OPTION_COUNT) return "not an option of this command";
        if (seen >> at & 1) return "given twice";
        seen |= 1u << at;
        to += OPTIONS[at].at;
        if (OPTIONS[at].kind == 'f') {
            *(int *)(void *)to = 1;
            continue;
        }
        if (++i == argc) return "a value is missing after";
        if (OPTIONS[at].kind == 'n' || OPTIONS[at].kind == 'd') {
            if (!number(argv[i], OPTIONS[at].kind == 'n', OPTIONS[at].min, OPTIONS[at].max, (double *)(void *)to)) return "not a number in the range of";
        } else {
            if (!argv[i][0] || (OPTIONS[at].kind == 'w' && !one_of(OPTIONS[at].words, argv[i]))) return "not a value for";
            *(const char **)(void *)to = argv[i];
        }
    }
    *culprit = 0;
    return a->files < want ? "a file name is missing" : 0;
}

static const char *const FORMAT[5] = {"f32", "s16", "s24", "s32", "u8"};

static int format_of(const char *name, int otherwise) {
    int i;
    for (i = 0; name && i < 5; i++)
        if (!strcmp(name, FORMAT[i])) return i;
    return otherwise;
}

static int backend_of(const args *a) { return a->backend && !strcmp(a->backend, "null") ? AAUD_BACKEND_NULL : AAUD_BACKEND_AUTO; }

/* ---------------------------------------------------------------- files */

static FILE *open_file(const char *path, int write) {
#ifdef _WIN32
    return (FILE *)aaud__win_fopen(path, write);
#else
    return fopen(path, write ? "wb" : "rb");
#endif
}

static void remove_file(const char *path) {
#ifdef _WIN32
    aaud__win_remove(path);
#else
    struct stat st;
    if (!lstat(path, &st) && S_ISREG(st.st_mode)) remove(path); /* never /dev/null */
#endif
}

static int same_file(const char *a, const char *b) {
#ifdef _WIN32
    return aaud__win_same_file(a, b);
#else
    struct stat x, y;
    return !stat(a, &x) && !stat(b, &y) && x.st_dev == y.st_dev && x.st_ino == y.st_ino;
#endif
}

typedef struct reader {
    FILE *f;
    aaud_wav_info w; /* avail_frames: of the file */
    uint64_t bytes, left;
} reader;

/* The header is looked for in the first 64 KiB, then in eight times as much and so on: other chunks may come before the
 * sound. */
static int read_head(reader *r) {
    uint8_t *head;
    size_t n = HEAD_BYTES, got;
    int rc;
    for (;;) {
        head = (uint8_t *)malloc(n);
        if (!head) return AAUD_ERR_NOMEM;
        got = seek_to(r->f, 0, SEEK_SET) ? 0 : fread(head, 1, n, r->f);
        rc = ferror(r->f) ? AAUD_ERR_IO : aaud_wav_probe(head, got, &r->w);
        rc = rc == AAUD_ERR_FORMAT && got == n && n < AAUD_MAX_WAV_BYTES && !memcmp(head + 8, "WAVE", 4) ? 1 : rc;
        free(head);
        if (rc != 1) return rc;
        n = n < AAUD_MAX_WAV_BYTES / 8 ? n * 8 : AAUD_MAX_WAV_BYTES;
    }
}

static int read_open(reader *r, const char *path) {
    uint64_t rest;
    int rc = AAUD_ERR_IO;
    memset(r, 0, sizeof *r);
    r->f = open_file(path, 0);
    if (!r->f) return AAUD_ERR_IO;
    if (!seek_to(r->f, 0, SEEK_END) && where(r->f) >= 0) {
        r->bytes = (uint64_t)where(r->f);
        rc = read_head(r);
    }
    if (!rc && seek_to(r->f, (long)r->w.data_offset, SEEK_SET)) rc = AAUD_ERR_IO;
    if (rc) {
        fclose(r->f);
        return rc;
    }
    rest = r->bytes > r->w.data_offset ? r->bytes - r->w.data_offset : 0; /* probe saw a part of the file only */
    if (r->w.streamed) r->w.data_bytes = rest;
    r->w.truncated = r->w.data_bytes > rest;
    r->w.frames = r->w.data_bytes / r->w.frame_bytes;
    r->w.avail_frames = (r->w.truncated ? rest : r->w.data_bytes) / r->w.frame_bytes;
    r->left = r->w.avail_frames;
    return AAUD_OK;
}

/* at most max frames, 0 at the end */
static uint32_t read_frames(reader *r, void *to, uint32_t max) {
    size_t n = r->left < max ? (size_t)r->left : max;
    n = n ? fread(to, r->w.frame_bytes, n, r->f) : 0;
    r->left = n ? r->left - n : 0;
    return (uint32_t)n;
}

typedef struct writer {
    FILE *f;
    uint32_t rate, channels;
    int fmt;
    uint64_t frames;
} writer;

static int write_header(writer *w, uint64_t frames) {
    uint8_t head[AAUD_WAV_HEADER_MAX];
    size_t n;
    return aaud_wav_header_write(head, sizeof head, w->rate, w->channels, w->fmt, frames, &n) || fwrite(head, 1, n, w->f) != n;
}

static int write_open(writer *w, const char *path, uint32_t rate, uint32_t channels, int fmt) {
    w->rate = rate;
    w->channels = channels;
    w->fmt = fmt;
    w->frames = 0;
    w->f = open_file(path, 1);
    if (!w->f) return AAUD_ERR_IO;
    if (!write_header(w, AAUD_WAV_UNKNOWN)) return AAUD_OK;
    fclose(w->f);
    return AAUD_ERR_IO;
}

static int write_frames(writer *w, const void *pcm, size_t frames) {
    w->frames += frames;
    return fwrite(pcm, (size_t)aaud_fmt_bytes(w->fmt) * w->channels, frames, w->f) == frames ? AAUD_OK : AAUD_ERR_IO;
}

static int write_close(writer *w) {
    int bad = (w->frames * aaud_fmt_bytes(w->fmt) * w->channels) % 2 && fputc(0, w->f) == EOF;
    bad |= seek_to(w->f, 0, SEEK_SET) || write_header(w, w->frames);
    bad |= fclose(w->f) != 0;
    return bad ? AAUD_ERR_IO : AAUD_OK;
}

/* ---------------------------------------------------------------- devices */

static void add_device(run *r, text *t, const aaud_device_info *d, const char *dir) {
    if (r->json) {
        adds(t, t->n ? ",{\"id\":" : "{\"id\":");
        add_string(t, d->id);
        adds(t, ",\"name\":");
        add_string(t, d->name);
        addf(t, ",\"dir\":\"%s\",\"backend\":\"%s\",\"default\":%s,\"rate\":%u,\"channels\":%u}", dir, aaud_backend_name(d->backend),
             d->is_default ? "true" : "false", (unsigned)d->rate, (unsigned)d->channels);
        return;
    }
    addf(t, "%-9s%c ", dir, d->is_default ? '*' : ' ');
    adds(t, d->name);
    if (d->rate) addf(t, " (%u Hz, %u ch)", (unsigned)d->rate, (unsigned)d->channels);
    adds(t, "\n           ");
    adds(t, d->id);
    adds(t, "\n");
}

static int run_devices(run *r, const args *a) {
    static const char *const DIR[3] = {"play", "capture", "loopback"};
    aaud_device_info *list = (aaud_device_info *)calloc(AAUD_MAX_DEVICES, sizeof *list);
    size_t all = 0, n, i;
    int dir, rc, bad = AAUD_ERR_NO_DEVICE;
    text t = {0, 0, 0};
    if (!list) return fail_rc(r, AAUD_ERR_NOMEM, 0);
    for (dir = 0; dir < 3; dir++) {
        if (a->dir && strcmp(a->dir, "all") != 0 && strcmp(a->dir, DIR[dir]) != 0) continue;
        rc = aaud_devices(dir, backend_of(a), list, AAUD_MAX_DEVICES, &n);
        if (rc && rc != AAUD_ERR_NO_DEVICE) bad = rc;
        for (i = 0; i < n; i++) add_device(r, &t, list + i, DIR[dir]);
        all += n;
    }
    free(list);
    if (!all) return fail_rc(r, bad, 0);
    if (r->json) {
        key_bool(r, "ok", 1);
        key_count(r, "count", all);
        key(r, "devices");
        adds(&r->out, "[");
    }
    add(&r->out, t.p, t.n);
    if (r->json) adds(&r->out, "]");
    free(t.p);
    return print(r, 0);
}

/* ---------------------------------------------------------------- playing */

typedef struct player {
    aaud_stream *s;
    int manual, started;
    uint32_t period, frame_bytes;
} player;

/* The null device of the command line keeps virtual time: the same input gives the same output, at once. Only a recording
 * that nothing but Ctrl+C ends keeps real time. */
static int open_stream(player *p, int dir, const args *a, int fmt, uint32_t rate, uint32_t channels) {
    aaud_cfg cfg;
    memset(p, 0, sizeof *p);
    aaud_cfg_init(&cfg);
    cfg.dir = dir;
    cfg.backend = backend_of(a);
    cfg.device_id = a->device;
    cfg.fmt = fmt;
    cfg.rate = rate;
    cfg.channels = channels;
    cfg.period_frames = p->period = rate / 100;
    cfg.buffer_frames = rate / 5;
    p->manual = cfg.backend == AAUD_BACKEND_NULL && (dir == AAUD_PLAY || a->duration > 0);
    if (p->manual) cfg.flags |= AAUD_F_MANUAL_PUMP;
    if (a->silence) cfg.flags |= AAUD_F_LOOPBACK_SILENCE;
    p->frame_bytes = aaud_fmt_bytes(fmt) * channels;
    return aaud_open(&cfg, &p->s);
}

/* starts when the buffer is full */
static int feed(player *p, const void *pcm, uint32_t frames) {
    const uint8_t *at = (const uint8_t *)pcm;
    int rc = AAUD_OK;
    while (frames && !rc && !stop_asked) {
        uint32_t n = 0;
        rc = aaud_write(p->s, at, frames, &n);
        at += (size_t)n * p->frame_bytes;
        frames -= n;
        if (rc || !frames) break;
        if (!p->started) {
            rc = aaud_start(p->s);
            p->started = 1;
        } else if (p->manual) {
            rc = aaud_null_pump(p->s, p->period);
        } else if (!n) {
            aaud__sleep_ms(2);
        }
    }
    return rc;
}

/* waits for the end; the clock as it was then */
static int play_out(player *p, int rc, aaud_clock_info *clock) {
    if (!rc && !p->started) rc = aaud_start(p->s);
    if (!rc && !stop_asked) rc = aaud_flush(p->s);
    aaud_clock(p->s, clock);
    aaud_close(p->s);
    return rc;
}

static void key_sound(run *r, int fmt, uint32_t rate, uint32_t channels, uint64_t frames) {
    key_string(r, "format", FORMAT[fmt]);
    key_count(r, "rate", rate);
    key_count(r, "channels", channels);
    key_count(r, "frames", frames);
    key_number(r, "duration", (double)frames / rate);
}

static int run_play(run *r, const args *a) {
    reader in;
    player p;
    aaud_clock_info clock;
    uint64_t frames = 0;
    float *pcm;
    uint32_t n, ch, i;
    int rc = read_open(&in, a->file[0]);
    if (rc) return fail_rc(r, rc, a->file[0]);
    ch = in.w.channels;
    memset(&clock, 0, sizeof clock);
    pcm = (float *)malloc((size_t)BLOCK * ch * sizeof(float));
    rc = pcm ? open_stream(&p, AAUD_PLAY, a, AAUD_FMT_F32, in.w.rate, ch) : AAUD_ERR_NOMEM;
    if (rc) {
        free(pcm);
        fclose(in.f);
        return fail_rc(r, rc, a->device);
    }
    while (!rc && !stop_asked && (n = read_frames(&in, pcm, BLOCK)) > 0) {
        aaud_convert(pcm, in.w.fmt, pcm, AAUD_FMT_F32, (size_t)n * ch, 0);
        for (i = 0; a->volume < 1 || a->volume > 1 ? i < n * ch : 0; i++) pcm[i] = aaud__float(pcm[i] * a->volume);
        if (a->volume > 1) aaud_limit(pcm, ch, n, 1.0f);
        frames += n;
        rc = feed(&p, pcm, n);
    }
    rc = play_out(&p, rc, &clock);
    if (!rc && ferror(in.f)) rc = AAUD_ERR_IO;
    free(pcm);
    fclose(in.f);
    if (rc) return fail_rc(r, rc, a->file[0]);
    if (r->json) {
        key_bool(r, "ok", 1);
        key_string(r, "file", a->file[0]);
        key_string(r, "backend", aaud_backend_name(clock.backend));
        key_sound(r, in.w.fmt, in.w.rate, ch, frames);
        key_bool(r, "truncated", in.w.truncated);
        key_count(r, "xruns", clock.xruns);
        key_bool(r, "interrupted", stop_asked);
    } else {
        addf(&r->out, "played %.3f s, %u Hz, %u ch, %s\n", (double)frames / in.w.rate, (unsigned)in.w.rate, (unsigned)ch, FORMAT[in.w.fmt]);
    }
    return print(r, 0);
}

static int run_tone(run *r, const args *a) {
    uint32_t rate = (uint32_t)a->rate, ch = (uint32_t)a->channels, n;
    uint64_t frames = (uint64_t)(a->duration * rate + 0.5), left = frames;
    int fmt = format_of(a->format, AAUD_FMT_S16), rc;
    double phase = 0;
    aaud_clock_info clock;
    player p;
    writer w;
    float *pcm;
    memset(&clock, 0, sizeof clock);
    if (a->freq > rate / 2.0) return fail(r, 2, AAUD_ERR_ARG, "a tone above half of the rate", 0);
    pcm = (float *)malloc((size_t)BLOCK * ch * sizeof(float));
    rc = !pcm ? AAUD_ERR_NOMEM : a->out ? write_open(&w, a->out, rate, ch, fmt) : open_stream(&p, AAUD_PLAY, a, fmt, rate, ch);
    if (rc) {
        free(pcm);
        return fail_rc(r, rc, a->out);
    }
    while (!rc && left && !stop_asked) {
        n = left < BLOCK ? (uint32_t)left : BLOCK;
        aaud_tone_gen(pcm, ch, n, rate, (float)a->freq, (float)a->amp, &phase);
        aaud_convert(pcm, AAUD_FMT_F32, pcm, fmt, (size_t)n * ch, 0);
        rc = a->out ? write_frames(&w, pcm, n) : feed(&p, pcm, n);
        left -= n;
    }
    free(pcm);
    if (a->out) {
        if (write_close(&w) && !rc) rc = AAUD_ERR_IO;
        if (rc) remove_file(a->out);
    } else {
        rc = play_out(&p, rc, &clock);
    }
    if (rc) return fail_rc(r, rc, a->out);
    if (r->json) {
        key_bool(r, "ok", 1);
        if (a->out) key_string(r, "file", a->out);
        else key_string(r, "backend", aaud_backend_name(clock.backend));
        key_number(r, "freq", a->freq);
        key_number(r, "amp", a->amp);
        key_sound(r, fmt, rate, ch, frames - left);
        if (!a->out) key_count(r, "xruns", clock.xruns);
        key_bool(r, "interrupted", stop_asked);
    } else {
        addf(&r->out, "%g Hz for %.3f s\n", a->freq, (double)(frames - left) / rate);
    }
    return print(r, 0);
}

/* ---------------------------------------------------------------- recording */

static int run_record(run *r, const args *a) {
    uint32_t rate = (uint32_t)a->rate, ch = (uint32_t)a->channels, n;
    uint64_t want = a->duration > 0 ? (uint64_t)(a->duration * rate + 0.5) : UINT64_MAX, t0, limit;
    int fmt = format_of(a->format, AAUD_FMT_S16), rc;
    double peak = 0, energy = 0;
    aaud_clock_info clock;
    aaud_meter_info level;
    player p;
    writer w;
    uint8_t *pcm;
    float *f32;
    if (a->silence && !a->loopback) return fail(r, 2, AAUD_ERR_ARG, "--silence goes with --loopback", 0);
    rc = open_stream(&p, a->loopback ? AAUD_LOOPBACK : AAUD_CAPTURE, a, fmt, rate, ch);
    if (rc) return fail_rc(r, rc, a->device);
    rc = write_open(&w, a->file[0], rate, ch, fmt);
    if (rc) {
        aaud_close(p.s);
        return fail_rc(r, rc, a->file[0]);
    }
    pcm = (uint8_t *)malloc((size_t)BLOCK * p.frame_bytes);
    f32 = (float *)malloc((size_t)BLOCK * ch * sizeof(float));
    rc = pcm && f32 ? aaud_start(p.s) : AAUD_ERR_NOMEM;
    memset(&clock, 0, sizeof clock);
    t0 = aaud__now_ns();
    /* a loopback has nothing to give while nothing plays: then the time ends the recording, not the number of frames */
    limit = a->duration > 0 ? (uint64_t)(a->duration * 1e9) + 1000000000u : UINT64_MAX;
    while (!rc && w.frames < want && !stop_asked) {
        rc = p.manual ? aaud_null_pump(p.s, p.period) : AAUD_OK;
        if (!rc) rc = aaud_read(p.s, pcm, want - w.frames < BLOCK ? (uint32_t)(want - w.frames) : BLOCK, &n);
        if (rc) break;
        aaud_clock(p.s, &clock);
        if (n) {
            rc = write_frames(&w, pcm, n);
            aaud_convert(pcm, fmt, f32, AAUD_FMT_F32, (size_t)n * ch, 0);
            aaud_meter(f32, ch, n, &level);
            if (level.peak > peak) peak = level.peak;
            energy += (double)level.rms * level.rms * n;
        } else if ((p.manual ? clock.monotonic_ns : aaud__now_ns() - t0) > limit) {
            break;
        } else if (!p.manual) {
            aaud__sleep_ms(3);
        }
    }
    aaud_close(p.s);
    free(pcm);
    free(f32);
    if (write_close(&w) && !rc) rc = AAUD_ERR_IO;
    if (rc) return fail_rc(r, rc, a->file[0]);
    if (!w.frames && !a->loopback && !stop_asked) return fail(r, 1, AAUD_ERR_IO, "the device gives no sound", 0);
    peak = aaud__dbfs(peak);
    energy = aaud__dbfs(aaud__sqrt(w.frames ? energy / (double)w.frames : 0));
    if (r->json) {
        key_bool(r, "ok", 1);
        key_string(r, "file", a->file[0]);
        key_string(r, "dir", a->loopback ? "loopback" : "capture");
        key_string(r, "backend", aaud_backend_name(clock.backend));
        key_sound(r, fmt, rate, ch, w.frames);
        key_number(r, "peak_dbfs", peak);
        key_number(r, "rms_dbfs", energy);
        key_count(r, "xruns", clock.xruns);
        key_bool(r, "interrupted", stop_asked);
    } else {
        addf(&r->out, "recorded %.3f s, %u Hz, %u ch, %s, peak %.1f dBFS\n", (double)w.frames / rate, (unsigned)rate, (unsigned)ch, FORMAT[fmt], peak);
    }
    return print(r, 0);
}

/* ---------------------------------------------------------------- converting */

typedef struct machine {
    reader in;
    writer out;
    aaud_resampler *rs;
    uint8_t *raw; /* a block as it is in the input, later as it goes out */
    float *a, *b; /* a block; after the resampler */
    size_t most;  /* frames of b */
    uint32_t seed, *dither;
} machine;

static int convert_block(machine *m, uint32_t n) { /* n 0: the end of the resampler */
    uint32_t ch = m->in.w.channels, to = m->out.channels;
    size_t got = n;
    int rc;
    if (!m->rs && ch == to) { /* from integer to integer, all bits of it */
        aaud_convert(m->raw, m->in.w.fmt, m->raw, m->out.fmt, (size_t)n * ch, m->dither);
        return write_frames(&m->out, m->raw, n);
    }
    if (n) {
        aaud_convert(m->raw, m->in.w.fmt, m->a, AAUD_FMT_F32, (size_t)n * ch, 0);
        aaud_remix(m->a, ch, m->a, to, n);
    }
    if (m->rs) {
        rc = n ? aaud_resampler_process(m->rs, m->a, n, m->b, m->most, &got) : aaud_resampler_flush(m->rs, m->b, m->most, &got);
        if (rc) return rc;
    }
    aaud_convert(m->rs ? m->b : m->a, AAUD_FMT_F32, m->raw, m->out.fmt, got * to, m->dither);
    return write_frames(&m->out, m->raw, got);
}

static int run_convert(run *r, const args *a) {
    static const char *const QUALITY[3] = {"linear", "cubic", "sinc"};
    machine m;
    uint32_t rate, ch, wide, n;
    int fmt, quality = a->quality ? a->quality[0] == 'l' ? 0 : a->quality[0] == 'c' ? 1 : 2 : 2, rc;
    memset(&m, 0, sizeof m);
    if (same_file(a->file[0], a->file[1])) return fail(r, 2, AAUD_ERR_ARG, "input and output are the same file", a->file[1]);
    rc = read_open(&m.in, a->file[0]);
    if (rc) return fail_rc(r, rc, a->file[0]);
    rate = a->rate > 0 ? (uint32_t)a->rate : m.in.w.rate;
    ch = a->channels > 0 ? (uint32_t)a->channels : m.in.w.channels;
    fmt = format_of(a->format, m.in.w.fmt);
    m.dither = a->dither ? &m.seed : 0;
    m.most = BLOCK;
    if (rate != m.in.w.rate) rc = aaud_resampler_create(m.in.w.rate, rate, ch, quality, &m.rs);
    if (m.rs) m.most = aaud_resampler_max_out(m.rs, BLOCK);
    wide = ch > m.in.w.channels ? ch : m.in.w.channels;
    m.raw = (uint8_t *)malloc((m.most > BLOCK ? m.most : BLOCK) * wide * sizeof(float));
    m.a = (float *)malloc((size_t)BLOCK * wide * sizeof(float));
    m.b = (float *)malloc(m.most * ch * sizeof(float));
    if (!rc && (!m.raw || !m.a || !m.b)) rc = AAUD_ERR_NOMEM;
    if (!rc) rc = write_open(&m.out, a->file[1], rate, ch, fmt);
    if (!rc) {
        while (!rc && !stop_asked && (n = read_frames(&m.in, m.raw, BLOCK)) > 0) rc = convert_block(&m, n);
        if (!rc && ferror(m.in.f)) rc = AAUD_ERR_IO;
        if (!rc && m.rs) rc = convert_block(&m, 0);
        if (write_close(&m.out) && !rc) rc = AAUD_ERR_IO;
        if (rc || stop_asked) remove_file(a->file[1]);
    }
    fclose(m.in.f);
    aaud_resampler_destroy(m.rs);
    free(m.raw);
    free(m.a);
    free(m.b);
    if (rc) return fail_rc(r, rc, a->file[1]);
    if (stop_asked) return fail(r, 1, AAUD_ERR_IO, "interrupted", 0);
    if (r->json) {
        key_bool(r, "ok", 1);
        key_string(r, "input", a->file[0]);
        key_string(r, "file", a->file[1]);
        key_count(r, "input_frames", m.in.w.avail_frames);
        key_bool(r, "truncated", m.in.w.truncated);
        if (rate != m.in.w.rate) key_string(r, "quality", QUALITY[quality]);
        key_sound(r, fmt, rate, ch, m.out.frames);
    } else {
        addf(&r->out, "%.3f s, %u Hz, %u ch, %s\n", (double)m.out.frames / rate, (unsigned)rate, (unsigned)ch, FORMAT[fmt]);
    }
    return print(r, 0);
}

static int run_inspect(run *r, const args *a) {
    reader in;
    const aaud_wav_info *w = &in.w;
    int rc = read_open(&in, a->file[0]);
    if (rc) return fail_rc(r, rc, a->file[0]);
    fclose(in.f);
    if (r->json) {
        key_bool(r, "ok", 1);
        key_string(r, "file", a->file[0]);
        key_string(r, "container", w->rf64 ? "RF64" : "RIFF");
        key_sound(r, w->fmt, w->rate, w->channels, w->avail_frames);
        key_count(r, "bits", w->bits);
        key_count(r, "valid_bits", w->valid_bits);
        key_count(r, "channel_mask", w->channel_mask);
        key_count(r, "data_offset", w->data_offset);
        key_count(r, "data_bytes", w->data_bytes);
        key_count(r, "file_bytes", in.bytes);
        key_bool(r, "streamed", w->streamed);
        key_bool(r, "truncated", w->truncated);
    } else {
        addf(&r->out, "%s, %s, %u Hz, %u ch, %.3f s, %llu frames%s\n", w->rf64 ? "RF64" : "RIFF", FORMAT[w->fmt], (unsigned)w->rate, (unsigned)w->channels,
             (double)w->avail_frames / w->rate, (unsigned long long)w->avail_frames, w->truncated ? ", truncated" : "");
    }
    return print(r, 0);
}

/* ---------------------------------------------------------------- the self-test: every part once, on the null device */

typedef struct test {
    int checks, failed;
    const char *first; /* that failed */
} test;

static void check(test *t, int ok, const char *name) {
    t->checks++;
    if (!ok && !t->failed++) t->first = name;
}

static int near(float a, float b, float by) { return a - b <= by && b - a <= by; }

/* play a sine into the virtual card and hear the same samples on its loopback */
static void test_loop(test *t, int fmt, const char *device) {
    aaud_cfg cfg;
    aaud_stream *out = 0, *in = 0;
    float sine[960], heard[960];
    uint8_t sent[3840], back[3840];
    double phase = 0;
    uint32_t n = 0, m = 0;
    aaud_clock_info c;
    aaud_cfg_init(&cfg);
    cfg.backend = AAUD_BACKEND_NULL;
    cfg.flags = AAUD_F_MANUAL_PUMP;
    cfg.fmt = fmt;
    cfg.device_id = device;
    check(t, aaud_open(&cfg, &out) == AAUD_OK, "open play");
    cfg.dir = AAUD_LOOPBACK;
    cfg.device_id = 0;
    cfg.null_source = out;
    check(t, aaud_open(&cfg, &in) == AAUD_OK, "open loopback");
    if (out && in) {
        aaud_tone_gen(sine, 2, 480, 48000, 440, 0.25f, &phase);
        aaud_convert(sine, AAUD_FMT_F32, sent, fmt, 960, 0);
        check(t, !aaud_start(out) && !aaud_start(in), "start");
        check(t, !aaud_write(out, sent, 480, &n) && n == 480, "write");
        check(t, !aaud_flush(out) && !aaud_null_pump(in, 480), "pump");
        check(t, !aaud_read(in, back, 480, &m), "read");
        if (!device) {
            check(t, m == 480 && !memcmp(sent, back, (size_t)960 * aaud_fmt_bytes(fmt)), "loopback bits");
        } else {
            aaud_convert(back, fmt, heard, AAUD_FMT_F32, (size_t)m * 2, 0);
            check(t, m > 300 && near(heard[400], sine[400], 0.02f), "loopback through 44100 Hz");
        }
        check(t, !aaud_clock(out, &c) && c.frames_transferred >= 480 && !c.xruns, "clock");
        check(t, !aaud_null_inject_disconnect(out) && aaud_null_pump(out, 1) == AAUD_ERR_DISCONNECTED, "disconnection");
    }
    check(t, !aaud_close(out) && !aaud_close(in), "close");
}

static void test_wav(test *t, int fmt) { /* to a file and back */
    static const float LEVELS[8] = {0.0f, 0.5f, -0.5f, 0.25f, -1.0f, 0.99f, 1e-3f, -1e-3f};
    aaud_wav_info info;
    uint8_t *wav = 0, raw[32];
    float *pcm = 0;
    size_t len = 0, n = 0;
    int i;
    check(t, !aaud_convert(LEVELS, AAUD_FMT_F32, raw, fmt, 8, 0) && !aaud_wav_encode(raw, 44100, 2, fmt, 4, &wav, &len), "encode");
    check(t, !aaud_wav_decode_f32(wav, len, &info, &pcm, &n) && n == 4 && info.fmt == fmt && info.rate == 44100, "decode");
    for (i = 0; pcm && i < 8; i++) check(t, near(pcm[i], LEVELS[i], 0.0041f), "sample");
    aaud_free(wav);
    aaud_free(pcm);
}

static void test_resampler(test *t, int quality) {
    static float in[4800], out[9800];
    aaud_resampler *rs = 0;
    size_t n = 0, rest = 0;
    int i, good = 0;
    aaud_tone_gen(in, 1, 4800, 48000, 1000, 0.5f, 0);
    check(t, !aaud_resampler_create(48000, 96000, 1, quality, &rs), "resampler");
    if (!rs) return;
    check(t, !aaud_resampler_process(rs, in, 4800, out, 9800, &n) && !aaud_resampler_flush(rs, out + n, 9800 - n, &rest) && n + rest == 9600, "resample");
    for (i = 100; i < 4700; i++) good += near(out[2 * i], in[i], 0.01f);
    check(t, good == 4600, "resampled samples");
    aaud_resampler_destroy(rs);
}

static int run_selftest(run *r) {
    test t = {0, 0, 0};
    aaud_ring *ring = 0;
    aaud_meter_info m;
    float pcm[960], pair[2] = {5, 0.1f};
    uint32_t i, in[3], out[3];
    int k;
    for (k = 0; k < 5; k++) test_loop(&t, k, 0);
    test_loop(&t, AAUD_FMT_F32, "null:44100");
    for (k = 0; k < 5; k++) test_wav(&t, k);
    for (k = 0; k < 3; k++) test_resampler(&t, k);
    check(&t, !aaud_ring_create(5, 4, &ring) && aaud_ring_capacity(ring) == 8, "ring");
    for (i = 0; ring && i < 100; i++) {
        in[0] = i;
        in[1] = i * 7;
        in[2] = ~i;
        check(&t, aaud_ring_write(ring, in, 3) == 3 && aaud_ring_read(ring, out, 3) == 3 && !memcmp(in, out, sizeof in), "ring order");
    }
    aaud_ring_destroy(ring);
    aaud_tone_gen(pcm, 2, 480, 48000, 1000, 0.5f, 0);
    check(&t, !aaud_meter(pcm, 2, 480, &m) && near(m.peak_dbfs, -6.02f, 0.01f) && near(m.rms_dbfs, -9.03f, 0.01f), "meter");
    check(&t, !aaud_limit(pair, 2, 1, 0.5f) && pair[0] <= 0.5f && pair[0] > 0.45f && near(pair[1], 0.1f, 0), "limiter");
    check(&t, !aaud_remix(pcm, 2, pcm, 1, 480) && !aaud_remix(pcm, 1, pcm, 8, 100) && near(pcm[8 * 12], 0.5f, 0.001f), "remix");
    if (t.failed) return fail(r, 1, AAUD_ERR_IO, "self-test failed", t.first);
    if (r->json) {
        key_bool(r, "ok", 1);
        key_count(r, "checks", (uint64_t)t.checks);
    } else {
        addf(&r->out, "self-test: %d checks passed\n", t.checks);
    }
    return print(r, 0);
}

/* ---------------------------------------------------------------- main */

static int run_all(int argc, char **argv) {
    run r;
    args a;
    const char *bad, *culprit = 0;
    int lead = argc > 1 && !strcmp(argv[1], "--json"); /* it may also come first */
    size_t k;
    memset(&r, 0, sizeof r);
    memset(&a, 0, sizeof a);
#ifdef _WIN32
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    argv += lead;
    argc -= lead;
    r.json = lead;
    if (argc < 2) return fail(&r, 2, AAUD_ERR_ARG, "what is to be done? See --help", 0);
    for (k = 0; k < sizeof COMMANDS / sizeof *COMMANDS; k++)
        if (!strcmp(argv[1], COMMANDS[k].name)) break;
    r.json |= wants_json(argc, argv, k < sizeof COMMANDS / sizeof *COMMANDS ? COMMANDS[k].command : 0);
    if (!strcmp(argv[1], "--help") || !strcmp(argv[1], "--version") || !strcmp(argv[1], "--selftest")) {
        r.command = argv[1] + 2;
        k = 2 + (!lead && argc > 2 && !strcmp(argv[2], "--json"));
        if ((size_t)argc > k) return fail(&r, 2, AAUD_ERR_ARG, "one argument too many", argv[k]);
        if (argv[1][2] == 's') return run_selftest(&r);
        if (r.json) key_bool(&r, "ok", 1);
        else if (argv[1][2] == 'h') adds(&r.out, HELP);
        else addf(&r.out, "acuens-audio %s\n", aaud_version());
        return print(&r, 0);
    }
    if (k == sizeof COMMANDS / sizeof *COMMANDS) return fail(&r, 2, AAUD_ERR_ARG, "no such command", argv[1]);
    r.command = COMMANDS[k].name;
    a.volume = 1;
    a.freq = 440;
    a.amp = 0.25;
    if (COMMANDS[k].command == TONE) a.duration = 1;
    if (COMMANDS[k].command != CONVERT) {
        a.rate = 48000;
        a.channels = 2;
    }
    bad = parse(argc, argv, COMMANDS[k].command, COMMANDS[k].files, (uint32_t)lead, &a, &culprit);
    if (bad) return fail(&r, 2, AAUD_ERR_ARG, bad, culprit);
    switch (COMMANDS[k].command) {
    case DEVICES: return run_devices(&r, &a);
    case PLAY: return run_play(&r, &a);
    case RECORD: return run_record(&r, &a);
    case TONE: return run_tone(&r, &a);
    case CONVERT: return run_convert(&r, &a);
    default: return run_inspect(&r, &a);
    }
}

#ifdef _WIN32
int wmain(int argc, uint16_t **argv);
int wmain(int argc, uint16_t **argv) { /* a WCHAR has 16 bits: from UTF-16 to the UTF-8 that everything here speaks */
    char **utf8 = (char **)calloc((size_t)argc + 1, sizeof(char *));
    int i;
    for (i = 0; utf8 && i < argc; i++) {
        size_t n = aaud__win_utf8(argv[i], 0, 0);
        utf8[i] = (char *)calloc(n + 1, 1);
        if (!utf8[i]) return 1;
        if (n) aaud__win_utf8(argv[i], utf8[i], n);
    }
    return utf8 ? run_all(argc, utf8) : 1;
}
#else
int main(int argc, char **argv) { return run_all(argc, argv); }
#endif
