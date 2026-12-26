/*
 * aaud_internal.h - limits, atomics, arithmetic without libm, and what the files of acuens/audio share. Not installed.
 */
#ifndef AAUD_INTERNAL_H
#define AAUD_INTERNAL_H

#include "acuens_audio.h"

#if defined(__wasm__)
#define aaud__copy(d, s, n) __builtin_memcpy(d, s, n)
#define aaud__move(d, s, n) __builtin_memmove(d, s, n)
#define aaud__zero(d, n) __builtin_memset(d, 0, n)
#else
#include <string.h>
#define aaud__copy(d, s, n) memcpy(d, s, n)
#define aaud__move(d, s, n) memmove(d, s, n)
#define aaud__zero(d, n) memset(d, 0, n)
#endif

/* ---------------------------------------------------------------- limits: the audit compares them with test/invariants.json */

#define AAUD_MIN_RATE 8000
#define AAUD_MAX_RATE 384000
#define AAUD_MIN_CHANNELS 1
#define AAUD_MAX_CHANNELS 8
#define AAUD_MIN_PERIOD_FRAMES 16
#define AAUD_MAX_PERIOD_FRAMES 65536
#define AAUD_MAX_RING_FRAMES 4194304
#define AAUD_MAX_RING_BYTES 268435456
#define AAUD_MAX_WAV_BYTES 268435456
#define AAUD_MAX_RESAMPLE_RATIO 64
#define AAUD_MAX_DEVICES 256

/* ---------------------------------------------------------------- memory */

#ifdef AAUD_TEST_ALLOC /* the tests count and fail allocations */
void *aaud_test_alloc(size_t n);
void aaud_test_free(void *p);
#define aaud__alloc aaud_test_alloc
#define aaud__release aaud_test_free
#elif defined(__wasm__) || defined(AAUD_WASM_HOST)
void *aaud__alloc(size_t n); /* aaud_wasm.c */
void aaud__release(void *p);
#else
#include <stdlib.h>
#define aaud__alloc(n) malloc(n)
#define aaud__release(p) free(p)
#endif

void *aaud__calloc(uint64_t count, uint64_t size); /* zeroed; NULL also when the product does not fit; at least 1 byte */

/* ---------------------------------------------------------------- atomics: what one thread publishes, another acquires */

#define AAUD_LOAD(p) __atomic_load_n(p, __ATOMIC_ACQUIRE)
#define AAUD_STORE(p, v) __atomic_store_n(p, v, __ATOMIC_RELEASE)
#define AAUD_SWAP(p, v) __atomic_exchange_n(p, v, __ATOMIC_ACQ_REL)
#define AAUD_ADD(p, v) __atomic_add_fetch(p, v, __ATOMIC_ACQ_REL)

/* ---------------------------------------------------------------- arithmetic */

static inline uint64_t aaud__bits(double x) {
    uint64_t u;
    aaud__copy(&u, &x, sizeof u);
    return u;
}

static inline double aaud__from_bits(uint64_t u) {
    double x;
    aaud__copy(&x, &u, sizeof x);
    return x;
}

/* to float: NaN is 0, what is too large is the largest */
static inline float aaud__float(double x) {
    if (!(x > -3.4028234663852886e38)) return x < 0 ? -3.4028234663852886e38f : 0.0f;
    if (x > 3.4028234663852886e38) return 3.4028234663852886e38f;
    return (float)x;
}

/* a sample that arithmetic can use: NaN is 0, an infinity is full scale */
static inline float aaud__finite(float x) {
    if (x >= -3.40282347e38f && x <= 3.40282347e38f) return x;
    return x > 0 ? 1.0f : x < 0 ? -1.0f : 0.0f;
}

/* x >= 0, finite */
static inline double aaud__sqrt(double x) {
    double y;
    int i;
    if (!(x > 0)) return 0;
    if (x < 1e-280) return aaud__sqrt(x * 1.6069380442589903e60) * 7.888609052210118e-31; /* 2^200, 2^-100 */
    y = aaud__from_bits((aaud__bits(x) >> 1) + 0x1ff8000000000000u);
    for (i = 0; i < 5; i++) y = 0.5 * (y + x / y);
    return y;
}

/* 20 * log10(x), not under -200 */
static inline double aaud__dbfs(double x) {
    uint64_t u;
    double m, t, t2, sum = 0;
    int e, k;
    if (!(x > 1e-10)) return -200.0;
    u = aaud__bits(x);
    e = (int)(u >> 52) - 1023;
    m = aaud__from_bits((u & 0xfffffffffffffu) | 0x3ff0000000000000u); /* 1 <= m < 2 */
    if (m > 1.4142135623730951) m *= 0.5, e++;
    t = (m - 1) / (m + 1); /* ln m = 2 (t + t^3 / 3 + ...), |t| < 0.172 */
    t2 = t * t;
    for (k = 21; k > 0; k -= 2) sum = sum * t2 + 1.0 / k;
    return 8.685889638065035 * (2 * t * sum + e * 0.6931471805599453); /* 20 / ln 10 */
}

/* the sine of a turn's part, 0 <= t < 1 */
static inline double aaud__sin_turn(double t) {
    static const double C[10] = {-8.220635246624329e-18, 2.8114572543455206e-15, -7.647163731819816e-13, 1.6059043836821613e-10, -2.505210838544172e-08,
                                 2.7557319223985893e-06, -1.984126984126984e-04, 8.333333333333333e-03, -1.6666666666666666e-01, 1.0};
    double y, y2, sum = 0;
    int i;
    if (t > 0.75) t -= 1;
    else if (t > 0.25) t = 0.5 - t;
    y = t * 6.283185307179586;
    y2 = y * y;
    for (i = 0; i < 10; i++) sum = sum * y2 + C[i];
    return y * sum;
}

/* a * b / c without the overflow of a * b; b, c < 2^32, c > 0; the result fits when the caller's numbers make sense */
static inline uint64_t aaud__scale(uint64_t a, uint32_t b, uint32_t c) { return a / c * b + a % c * b / c; }

static inline uint32_t aaud__min(uint32_t a, uint32_t b) { return a < b ? a : b; }

static inline int aaud__good_shape(uint32_t rate, uint32_t channels) {
    return rate >= AAUD_MIN_RATE && rate <= AAUD_MAX_RATE && channels >= AAUD_MIN_CHANNELS && channels <= AAUD_MAX_CHANNELS;
}

/* ---------------------------------------------------------------- inside aaud_core.c and aaud_dsp.c */

void aaud__ring_drop(aaud_ring *r);                          /* the reader throws away what is there */
uint32_t aaud__resampler_pending(const aaud_resampler *rs);  /* input frames taken and not yet passed by the output */
void aaud__silence(void *pcm, int fmt, size_t samples);
size_t aaud__utf8_cut(const char *s, size_t n, size_t max);  /* n or less, at most max, not inside a character */

#if !defined(__wasm__) && !defined(AAUD_WASM_HOST)

/* ---------------------------------------------------------------- the system: aaud_win.c, or aaud_core.c for POSIX */

typedef struct aaud__thread {
    void (*fn)(void *);
    void *arg;
    uint64_t handle;
} aaud__thread;

int aaud__thread_start(aaud__thread *t, void (*fn)(void *), void *arg); /* t stays where it is until the join */
void aaud__thread_join(aaud__thread *t);
uint64_t aaud__self(void); /* the calling thread, never 0 */
uint64_t aaud__now_ns(void);
void aaud__sleep_ms(uint32_t ms);

#ifdef _WIN32 /* for the command line, which does not include windows.h */
void *aaud__win_fopen(const char *path, int write); /* a FILE */
size_t aaud__win_utf8(const uint16_t *w, char *out, size_t cap); /* bytes with the NUL; out may be NULL */
int aaud__win_console(int err, const char *text, size_t n);      /* 0: stdout or stderr is no console */
int aaud__win_same_file(const char *a, const char *b);
void aaud__win_remove(const char *path);
#endif

/* ---------------------------------------------------------------- streams */

typedef struct aaud__ops {
    int (*devices)(int dir, aaud_device_info *out, size_t cap, size_t *count); /* count: all there are; writes min(cap, all) */
    int (*open)(aaud_stream *s);   /* sets s->be, calls aaud__bridge_set; on failure close follows */
    int (*start)(aaud_stream *s);
    void (*stop)(aaud_stream *s);  /* when it returns, no callback runs or comes */
    void (*close)(aaud_stream *s); /* s->be may be NULL */
} aaud__ops;

extern const aaud__ops aaud__null_ops, aaud__system_ops; /* the second one: aaud_win.c, aaud_linux.c or aaud_mac.c */

/* between the stream's format and the device's, when they differ */
typedef struct aaud__bridge {
    int active, dev_fmt;
    uint32_t dev_rate, dev_channels, dev_bytes; /* dev_bytes: of a frame; valid also when not active */
    aaud_resampler *rs;
    uint8_t *raw;           /* a block in the stream's format */
    float *a, *b, *fifo;    /* a block as float; after the remix; after the resampler */
    size_t fifo_cap;
    uint32_t fifo_at, fifo_n; /* AAUD_PLAY: converted and not yet given to the device */
} aaud__bridge;

/* a loopback timeline without holes: silence for the time in which the system played nothing */
typedef struct aaud__gap {
    uint64_t end_ns; /* the time of the start, and the length of all that was delivered since */
    uint64_t hold_ns; /* a packet may be this late */
    uint32_t rate;
    int idle;     /* silence was the last that came, or nothing yet */
    int64_t slip; /* how much later than end_ns packets come, those that come soonest */
} aaud__gap;

void aaud__gap_start(aaud__gap *g, uint64_t now_ns, uint32_t rate, uint32_t hold_frames);
uint32_t aaud__gap_idle(aaud__gap *g, uint64_t now_ns);                          /* silence that is due, no packet having come */
uint32_t aaud__quiet(aaud_stream *s, aaud__gap *g, uint64_t now_ns);             /* the same, given to a stream that asked for it */
uint32_t aaud__gap_packet(aaud__gap *g, uint64_t first_ns, uint32_t frames);     /* silence that belongs before this packet */

struct aaud_stream {
    aaud_cfg cfg; /* device_id is id, backend is never AUTO */
    char id[256];
    const aaud__ops *ops;
    void *be;
    aaud_ring *ring;
    uint32_t frame_bytes;
    uint8_t *silent; /* one period, in the stream's format */
    aaud__bridge br;

    int state;          /* atomic */
    int quit;           /* atomic: the audio thread is to end */
    int reading;        /* atomic: 1 while aaud_read, aaud_start or aaud_flush is the reader of a recording's ring */
    uint64_t cb_thread; /* atomic: which thread is inside a callback, 0 when none */
    int drain;          /* atomic: 1 aaud_flush asks for the last frame, 2 it is in drain_at */
    uint64_t drain_at;

    /* the audio thread's */
    uint64_t moved, hw, xruns;
    int fed, starved;

    /* what it tells the others: seq is odd while they change; all atomic */
    uint32_t seq;
    uint64_t c_moved, c_hw, c_ns, c_xruns;
};

int aaud__bridge_set(aaud_stream *s, int dev_fmt, uint32_t dev_rate, uint32_t dev_channels);
void aaud__render(aaud_stream *s, void *dev, uint32_t frames);         /* frames for the device, in its format */
void aaud__capture(aaud_stream *s, const void *dev, uint32_t frames);  /* frames from the device; NULL is silence */
/* the clock: dev_latency in the device's frames, between it and the last render or capture */
void aaud__publish(aaud_stream *s, uint64_t dev_latency, uint64_t ns);
void aaud__event(aaud_stream *s, int evt, int rc);
int aaud__recovering(const aaud_stream *s); /* AAUD_F_AUTO_RECOVER is set and nobody asked to stop */
int aaud__inside_callback(aaud_stream *s); /* this thread runs one of the callbacks of s */

#endif
#endif
