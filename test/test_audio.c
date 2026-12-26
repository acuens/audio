/*
 * test_audio.c - the tests of acuens/audio. One source, four programs (build.sh makes them):
 *
 *   as it is           the library on the sound system of fake_system.c, with allocations that are counted and fail:
 *                      dsp resample ring wrap wav gap stream live system oom mutate
 *   AAUD_WASM_HOST     what the module has, on the allocator of aaud_wasm.c: dsp resample ring wav alloc
 *   AAUD_WASM_RUN      wasm FILE: the module itself, in the interpreter of wasm_run.h, against the library, bit for bit
 *   AAUD_CLI_TEST      cli PROGRAM DIR: arguments, JSON, exit status, files; real PROGRAM DIR: the devices of this
 *                      computer; seeds DIR: first samples for the fuzzer; bench
 *
 * test_audio GROUP runs one group, test_audio all of them. The last line counts the checks.
 */
#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif
#include "aaud_internal.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#ifndef AAUD_FUZZ /* the fuzzer takes the allocator from here and nothing else */
static int checks, failures;

static int check(int ok, const char *what, int line) {
    __atomic_add_fetch(&checks, 1, __ATOMIC_ACQ_REL);
    if (!ok && __atomic_add_fetch(&failures, 1, __ATOMIC_ACQ_REL) <= 20) {
        printf("FAILED test_audio.c:%d: %s\n", line, what);
        fflush(stdout);
    }
    return ok;
}
#define CHECK(x) check((x) != 0, #x, __LINE__)
/* a check of each of many samples counts as one */
#define EACH(i, n, x) \
    do { \
        size_t i, bad_ = 0; \
        for (i = 0; i < (size_t)(n); i++) bad_ += !(x); \
        check(!bad_, "for each " #i ": " #x, __LINE__); \
    } while (0)

static uint64_t state_of_rnd = 88172645463325252u;
static uint32_t rnd(void) {
    state_of_rnd ^= state_of_rnd << 13;
    state_of_rnd ^= state_of_rnd >> 7;
    state_of_rnd ^= state_of_rnd << 17;
    return (uint32_t)(state_of_rnd >> 16);
}
static float frnd(void) { return (float)(rnd() % 2000001) / 1000000.0f - 1.0f; }

#ifndef AAUD_WASM_RUN
static double absolute(double x) { return x < 0 ? -x : x; }
static int close_to(double a, double b, double by) { return absolute(a - b) <= by; }
#endif

static void *need(size_t n) {
    void *p = calloc(n ? n : 1, 1);
    if (!p) {
        printf("FAILED: the test itself has no memory\n");
        exit(1);
    }
    return p;
}
#endif

#ifdef AAUD_TEST_ALLOC
/* the allocator of the library in the tests: number aaud_test_fail_at from now on fails, and only that one */
int aaud_test_fail_at, aaud_test_live;

void *aaud_test_alloc(size_t n) {
    void *p;
    if (AAUD_LOAD(&aaud_test_fail_at) > 0 && !AAUD_ADD(&aaud_test_fail_at, -1)) return 0;
    p = malloc(n);
    if (!p) return 0;
    memset(p, 0xa5, n < 65536 ? n : 65536);
    AAUD_ADD(&aaud_test_live, 1);
    return p;
}
void aaud_test_free(void *p) {
    AAUD_ADD(&aaud_test_live, -1);
    free(p);
}
#endif

#if !defined(AAUD_WASM_RUN) && !defined(AAUD_CLI_TEST) && !defined(AAUD_FUZZ)

static float from_bits(uint32_t u) {
    float f;
    memcpy(&f, &u, sizeof f);
    return f;
}
#define NOT_A_NUMBER from_bits(0x7fc00000u)
#define INFINITE from_bits(0x7f800000u)

/* ---------------------------------------------------------------- dsp: formats */

static const int WIDTH[5] = {0, 16, 24, 32, 8};

static void put_int(uint8_t *p, int fmt, int32_t v) {
    uint32_t u = (uint32_t)v + (fmt == AAUD_FMT_U8 ? 128u : 0u);
    int i;
    for (i = 0; i < WIDTH[fmt] / 8; i++) p[i] = (uint8_t)(u >> 8 * i);
}
static int32_t get_int(const uint8_t *p, int fmt) {
    uint32_t u = 0;
    int i;
    for (i = 0; i < WIDTH[fmt] / 8; i++) u |= (uint32_t)p[i] << 8 * i;
    if (fmt == AAUD_FMT_U8) return (int32_t)u - 128;
    return (int32_t)(u << (32 - WIDTH[fmt])) >> (32 - WIDTH[fmt]);
}

/* integers alone say what must come out: half goes away from zero, too much is full scale */
static int32_t narrowed(int32_t v, int from, int to) {
    int d = WIDTH[from] - WIDTH[to];
    int64_t half, r, top = ((int64_t)1 << (WIDTH[to] - 1)) - 1;
    if (d <= 0) return (int32_t)((int64_t)v * ((int64_t)1 << -d));
    half = (int64_t)1 << (d - 1);
    r = v >= 0 ? (v + half) >> d : -((-(int64_t)v + half) >> d);
    return (int32_t)(r > top ? top : r);
}

static void test_integers(void) {
    enum { N = 70000 };
    uint8_t *src = (uint8_t *)need(N * 4), *dst = (uint8_t *)need(N * 4), *back = (uint8_t *)need(N * 4);
    float *f = (float *)need(N * sizeof(float));
    int a, b, i;
    for (a = 1; a < 5; a++) {
        int bytes = WIDTH[a] / 8;
        for (i = 0; i < N; i++) {
            int32_t v = (int32_t)(rnd() ^ rnd() << 16) >> (32 - WIDTH[a]);
            if (i < 65536 && WIDTH[a] <= 16) v = (int32_t)((uint32_t)i << 16) >> (32 - WIDTH[a]); /* all of them */
            if (i >= N - 64) v = (int32_t)((uint32_t)(i % 2 ? 0x80000000u : 0x7fffffffu) >> (32 - WIDTH[a])) - (i % 2 ? 0 : (i - N + 64) / 2);
            if (i >= N - 64 && i % 2) v = (int32_t)(0x80000000u + ((uint32_t)(i - N + 64) << (32 - WIDTH[a]))) >> (32 - WIDTH[a]);
            put_int(src + i * bytes, a, v);
        }
        for (b = 1; b < 5; b++) {
            CHECK(!aaud_convert(src, a, dst, b, N, 0));
            EACH(k, N, get_int(dst + k * (size_t)(WIDTH[b] / 8), b) == narrowed(get_int(src + k * (size_t)bytes, a), a, b));
            if (WIDTH[b] < WIDTH[a]) continue;
            CHECK(!aaud_convert(dst, b, back, a, N, 0) && !memcmp(src, back, (size_t)N * (size_t)bytes));
        }
        CHECK(!aaud_convert(src, a, f, AAUD_FMT_F32, N, 0));
        EACH(k, N, f[k] >= -1 && f[k] <= 1);
        if (a == AAUD_FMT_S32) continue; /* 24 bits are in a float */
        CHECK(!aaud_convert(f, AAUD_FMT_F32, back, a, N, 0) && !memcmp(src, back, (size_t)N * (size_t)bytes));
    }
    free(src);
    free(dst);
    free(back);
    free(f);
}

static void test_floats(void) {
    static const double HARD[] = {0, 1, -1, 0.5, -0.5, 0.99999994, -0.99999994, 1.0000001, 1e30, -1e30, 3.4028234e38, 1e-45, -1e-45, 1e-38, 1.0 / 65536, -1.0 / 65536, 1.0 / 256, 3e-10};
    float x[32], y[32], z;
    uint8_t out[128];
    int n = (int)(sizeof HARD / sizeof *HARD), i, b;
    for (i = 0; i < n; i++) x[i] = (float)HARD[i];
    x[n] = NOT_A_NUMBER;
    x[n + 1] = INFINITE;
    x[n + 2] = -INFINITE;
    x[n + 3] = from_bits(0x7f800001u); /* a signalling NaN */
    x[n + 4] = from_bits(0xffffffffu);
    for (b = 1; b < 5; b++) {
        double full = (double)((int64_t)1 << (WIDTH[b] - 1));
        int size = WIDTH[b] / 8;
        CHECK(!aaud_convert(x, AAUD_FMT_F32, out, b, (size_t)n + 5, 0));
        for (i = 0; i < n; i++) {
            double want = (double)x[i] * full;
            int64_t v = want >= full - 1 ? (int64_t)full - 1 : want <= -full ? -(int64_t)full : (int64_t)(want < 0 ? want - 0.5 : want + 0.5);
            CHECK(get_int(out + i * size, b) == v);
        }
        CHECK(get_int(out + n * size, b) == 0 && get_int(out + (n + 3) * size, b) == 0 && get_int(out + (n + 4) * size, b) == 0);
        CHECK(get_int(out + (n + 1) * size, b) == (int64_t)full - 1 && get_int(out + (n + 2) * size, b) == -(int64_t)full);
    }
    CHECK(!aaud_convert(x, AAUD_FMT_F32, y, AAUD_FMT_F32, (size_t)n + 5, 0) && !memcmp(x, y, (size_t)n * sizeof(float)));
    z = y[n];
    CHECK(z == 0 && y[n + 1] == 1 && y[n + 2] == -1 && y[n + 3] == 0 && y[n + 4] == 0);
}

static void test_in_place(void) {
    static uint8_t raw[4100], a[4100], b[4100];
    int from, to, shift, i;
    for (i = 0; i < 4100; i++) raw[i] = (uint8_t)rnd();
    for (from = 0; from < 5; from++) {
        for (to = 0; to < 5; to++) {
            for (shift = 0; shift < 4; shift += 3) { /* no alignment is asked for */
                memcpy(a + shift, raw, 4096);
                CHECK(!aaud_convert(a + shift, from, b, to, 1024, 0) && !aaud_convert(a + shift, from, a + shift, to, 1024, 0));
                CHECK(!memcmp(a + shift, b, 1024 * aaud_fmt_bytes(to)));
            }
        }
    }
}

static void test_dither(void) {
    enum { N = 100000 };
    float *x = (float *)need(N * sizeof(float));
    uint8_t *y = (uint8_t *)need(N * 4), *z = (uint8_t *)need(N * 4);
    uint32_t seed = 7, twin = 7;
    double mean = 0, power = 0;
    int i, least = 9, most = -9;
    for (i = 0; i < N; i++) x[i] = 0.3f / 32768;
    CHECK(!aaud_convert(x, AAUD_FMT_F32, y, AAUD_FMT_S16, N, 0));
    EACH(k, N, get_int(y + 2 * k, AAUD_FMT_S16) == 0);
    CHECK(!aaud_convert(x, AAUD_FMT_F32, y, AAUD_FMT_S16, N, &seed) && !aaud_convert(x, AAUD_FMT_F32, z, AAUD_FMT_S16, N / 2, &twin));
    CHECK(!aaud_convert(x, AAUD_FMT_F32, z + N, AAUD_FMT_S16, N / 2, &twin) && seed == twin && seed != 7 && !memcmp(y, z, N * 2));
    for (i = 0; i < N; i++) {
        int v = (int)get_int(y + 2 * i, AAUD_FMT_S16);
        mean += v;
        power += (v - 0.3) * (v - 0.3);
        if (v < least) least = v;
        if (v > most) most = v;
    }
    CHECK(close_to(mean / N, 0.3, 0.01)); /* what is smaller than a step is still there, on average */
    CHECK(close_to(power / N, 0.25, 0.01) && least == -1 && most == 1); /* triangular: the noise does not move with the signal */
    seed = 7;
    CHECK(!aaud_convert(y, AAUD_FMT_S16, z, AAUD_FMT_S24, 100, &seed) && seed == 7); /* nothing is dropped */
    CHECK(!aaud_convert(y, AAUD_FMT_S16, z, AAUD_FMT_F32, 100, &seed) && seed == 7);
    for (i = 0; i < 100; i++) x[i] = i % 2 ? 1.0f : -1.0f;
    CHECK(!aaud_convert(x, AAUD_FMT_F32, y, AAUD_FMT_S32, 100, &seed)); /* noise on top of full scale does not wrap */
    EACH(k, 100, k % 2 ? get_int(y + 4 * k, AAUD_FMT_S32) > 2147483000 : get_int(y + 4 * k, AAUD_FMT_S32) < -2147483000);
    free(x);
    free(y);
    free(z);
}

/* ---------------------------------------------------------------- dsp: channels, meter, limiter, sine, arithmetic */

static void test_remix(void) {
    enum { N = 64 };
    float x[N * 8], y[N * 8], z[N * 8];
    uint32_t a, b;
    int i;
    for (a = 1; a <= 8; a++) {
        for (b = 1; b <= 8; b++) {
            for (i = 0; i < N * 8; i++) x[i] = z[i] = i < N * 4 ? frnd() : 1.0f; /* the second half: all speakers at full scale */
            CHECK(!aaud_remix(x, a, y, b, N) && !aaud_remix(z, a, z, b, N) && !memcmp(y, z, N * b * sizeof(float)));
            EACH(k, N * b, y[k] <= 1.0f && y[k] >= -1.0f);
            if (a == b) CHECK(!memcmp(x, y, N * a * sizeof(float)));
        }
    }
    x[0] = z[0] = NOT_A_NUMBER;
    x[1] = z[1] = INFINITE;
    x[2] = z[2] = -INFINITE;
    x[3] = z[3] = 0.25f;
    CHECK(!aaud_remix(x, 2, y, 2, 2) && y[0] == 0.0f && y[1] == 1.0f && y[2] == -1.0f && y[3] == 0.25f); /* as with every other matrix */
    CHECK(!aaud_remix(z, 1, z, 1, 4) && !memcmp(y, z, 4 * sizeof(float)));
    for (i = 0; i < 8; i++) x[i] = (float)(1 << i) / 256;
    CHECK(!aaud_remix(x, 1, y, 2, 1) && y[0] == x[0] && y[1] == x[0]);
    CHECK(!aaud_remix(x, 1, y, 8, 1) && y[0] == x[0] && y[1] == x[0] && y[2] == 0 && y[3] == 0 && y[4] == 0 && y[7] == 0);
    CHECK(!aaud_remix(x, 2, y, 1, 1) && y[0] == (x[0] + x[1]) / 2);
    CHECK(!aaud_remix(x, 2, y, 6, 1) && y[0] == x[0] && y[1] == x[1] && y[2] == 0 && y[3] == 0 && y[4] == 0 && y[5] == 0);
    CHECK(!aaud_remix(x, 6, y, 2, 1)); /* L R C LFE BL BR: 1, 0.707, 0, 0.707 over their sum */
    CHECK(close_to(y[0], (x[0] + 0.70710678 * (x[2] + x[4])) / 2.41421356, 1e-7) && close_to(y[1], (x[1] + 0.70710678 * (x[2] + x[5])) / 2.41421356, 1e-7));
    CHECK(!aaud_remix(x, 8, y, 6, 1) && close_to(y[4], (x[4] + x[6]) / 2, 1e-7) && close_to(y[5], (x[5] + x[7]) / 2, 1e-7) && close_to(y[3], x[3] / 2, 1e-7));
    CHECK(!aaud_remix(x, 7, y, 8, 1) && y[6] == x[5] && y[7] == x[6] && close_to(y[4], 0.70710678 * x[4], 1e-7)); /* back centre to both backs */
    x[0] = NOT_A_NUMBER;
    x[1] = INFINITE;
    CHECK(!aaud_remix(x, 2, y, 1, 1) && y[0] == 0.5f);
    CHECK(aaud_remix(x, 0, y, 1, 1) == AAUD_ERR_ARG && aaud_remix(x, 9, y, 1, 1) == AAUD_ERR_ARG && aaud_remix(x, 1, y, 0, 1) == AAUD_ERR_ARG);
    CHECK(aaud_remix(x, 1, y, 9, 1) == AAUD_ERR_ARG && aaud_remix(0, 1, y, 1, 1) == AAUD_ERR_ARG && aaud_remix(x, 1, 0, 1, 1) == AAUD_ERR_ARG);
    CHECK(aaud_remix(x, 1, y, 2, SIZE_MAX) == AAUD_ERR_ARG && aaud_remix(0, 1, 0, 2, 0) == AAUD_OK);
}

static void test_meter(void) {
    enum { N = 48000 };
    float *x = (float *)need(N * 2 * sizeof(float));
    aaud_meter_info m;
    int i;
    CHECK(!aaud_tone_gen(x, 2, N, 48000, 1000, 1.0f, 0));
    for (i = 0; i < N; i++) x[2 * i + 1] *= 0.1f;
    CHECK(!aaud_meter(x, 2, N, &m) && m.channels == 2);
    CHECK(close_to(m.ch_peak_dbfs[0], 0, 1e-4) && close_to(m.ch_rms_dbfs[0], -3.0103, 1e-4) && close_to(m.ch_peak_dbfs[1], -20, 1e-4) && close_to(m.ch_rms_dbfs[1], -23.0103, 1e-4));
    CHECK(close_to(m.rms, 0.5024938, 1e-5) && close_to(m.peak, 1, 1e-6) && m.ch_peak[2] == 0 && m.ch_peak_dbfs[7] == 0);
    CHECK(!aaud_meter(x, 1, 0, &m) && m.peak == 0 && m.rms == 0 && m.peak_dbfs == -200 && m.rms_dbfs == -200);
    memset(x, 0, 64);
    x[1] = NOT_A_NUMBER;
    x[2] = -INFINITE;
    x[3] = 1.0f;
    x[4] = 0.99999994f;
    x[5] = from_bits(1); /* the smallest there is */
    CHECK(!aaud_meter(x, 1, 8, &m) && m.clipped_samples == 3 && m.peak == 1.0f && close_to(m.rms, 0.6123724, 1e-6));
    for (i = 0; i < 1000; i++) x[i] = 3e38f;
    CHECK(!aaud_meter(x, 1, 1000, &m) && close_to(m.rms / 3e38, 1, 1e-6) && m.rms_dbfs > 760 && m.clipped_samples == 1000);
    CHECK(aaud_meter(x, 0, 1, &m) == AAUD_ERR_ARG && aaud_meter(x, 9, 1, &m) == AAUD_ERR_ARG && aaud_meter(0, 1, 1, &m) == AAUD_ERR_ARG && aaud_meter(x, 1, 1, 0) == AAUD_ERR_ARG);
    free(x);
}

static void test_limit(void) {
    enum { N = 4001 };
    static const float CEILING[] = {1.0f, 0.5f, 0.001f, 1e-40f, 0.99999994f};
    static float x[N], y[N];
    size_t c;
    int i;
    for (c = 0; c < sizeof CEILING / sizeof *CEILING; c++) {
        float top = CEILING[c];
        for (i = 0; i < N; i++) x[i] = y[i] = (float)(i - 2000) / 500 * top;
        CHECK(!aaud_limit(y, 1, N, top));
        EACH(k, N, y[k] <= top && y[k] >= -top && y[k] == -y[N - 1 - k]);
        EACH(k, N - 1, y[k] <= y[k + 1]);
        EACH(k, N, absolute(x[k]) > 0.8 * (double)top || y[k] == x[k]);
        CHECK(y[N - 1] > 0.95f * top);
    }
    x[0] = NOT_A_NUMBER;
    x[1] = INFINITE;
    x[2] = -INFINITE;
    x[3] = 3.4e38f;
    CHECK(!aaud_limit(x, 2, 2, 0.5f) && x[0] == 0 && x[1] == 0.5f && x[2] == -0.5f && x[3] <= 0.5f && x[3] > 0.49f);
    CHECK(aaud_limit(x, 1, 1, 0) == AAUD_ERR_ARG && aaud_limit(x, 1, 1, 1.01f) == AAUD_ERR_ARG && aaud_limit(x, 1, 1, NOT_A_NUMBER) == AAUD_ERR_ARG);
    CHECK(aaud_limit(x, 0, 1, 1) == AAUD_ERR_ARG && aaud_limit(x, 9, 1, 1) == AAUD_ERR_ARG && aaud_limit(0, 1, 1, 1) == AAUD_ERR_ARG && aaud_limit(x, 1, SIZE_MAX, 1) == AAUD_ERR_ARG);
}

static void test_tone(void) {
    enum { N = 48000 };
    float *x = (float *)need(N * sizeof(float)), *y = (float *)need(N * sizeof(float));
    double phase = 0, other = 0, bad[4];
    int i, at, ups = 0;
    CHECK(!aaud_tone_gen(x, 1, N, 48000, 440, 0.5f, &phase) && (close_to(phase, 0, 1e-9) || close_to(phase, 1, 1e-9)));
    for (i = 1; i < N; i++) ups += x[i - 1] < 0 && x[i] >= 0;
    CHECK(ups == 439 || ups == 440);
    for (at = 0; at < N;) { /* any portions, the same bits */
        int n = (int)(rnd() % 777) + 1;
        if (n > N - at) n = N - at;
        CHECK(!aaud_tone_gen(y + at, 1, (size_t)n, 48000, 440, 0.5f, &other));
        at += n;
    }
    CHECK(!memcmp(x, y, N * sizeof(float)) && phase == other);
    phase = 0;
    CHECK(!aaud_tone_gen(x, 1, 48, 48000, 1000, 1.0f, &phase));
    CHECK(x[0] == 0 && close_to(x[4], 0.5, 1e-7) && close_to(x[6], 0.70710678, 1e-7) && x[12] == 1.0f && close_to(x[16], 0.8660254, 1e-7) && x[36] == -1.0f);
    CHECK(!aaud_tone_gen(x, 8, 3, 8000, 4000, 1.0f, 0) && absolute(x[8]) < 1e-15 && !aaud_tone_gen(x, 1, 5, 8000, 0, 1.0f, 0) && x[4] == 0);
    bad[0] = aaud__from_bits(0x7ff8000000000000u);
    bad[1] = aaud__from_bits(0x7ff0000000000000u);
    bad[2] = -1234.75;
    bad[3] = 1e300;
    for (i = 0; i < 4; i++) {
        CHECK(!aaud_tone_gen(x, 1, 100, 48000, 440, 1.0f, bad + i) && bad[i] >= 0 && bad[i] < 1);
        EACH(k, 100, x[k] >= -1 && x[k] <= 1);
    }
    CHECK(aaud_tone_gen(x, 1, 1, 48000, 24001, 1, 0) == AAUD_ERR_ARG && aaud_tone_gen(x, 1, 1, 48000, -1, 1, 0) == AAUD_ERR_ARG);
    CHECK(aaud_tone_gen(x, 1, 1, 48000, NOT_A_NUMBER, 1, 0) == AAUD_ERR_ARG && aaud_tone_gen(x, 1, 1, 48000, 1, INFINITE, 0) == AAUD_ERR_ARG);
    CHECK(aaud_tone_gen(x, 1, 1, 7999, 1, 1, 0) == AAUD_ERR_ARG && aaud_tone_gen(x, 1, 1, 384001, 1, 1, 0) == AAUD_ERR_ARG && aaud_tone_gen(0, 1, 1, 48000, 1, 1, 0) == AAUD_ERR_ARG);
    free(x);
    free(y);
}

static void test_arithmetic(void) {
    int i;
    CHECK(aaud__sqrt(0) == 0 && aaud__sqrt(-1) == 0 && aaud__sqrt(4) == 2 && aaud__sqrt(1) == 1 && close_to(aaud__sqrt(2), 1.4142135623730951, 1e-15));
    for (i = -1070; i <= 1020; i += 11) { /* down to what is not normal */
        double x = aaud__from_bits((uint64_t)(i > -1023 ? i + 1023 : 0) << 52 | (i > -1023 ? rnd() : (uint64_t)1 << (i + 1074))), y = aaud__sqrt(x);
        CHECK(close_to(y / x * y, 1, 1e-14));
    }
    CHECK(close_to(aaud__dbfs(0.5), -6.0205999132796239, 1e-12) && close_to(aaud__dbfs(1e-5), -100, 1e-11) && aaud__dbfs(0) == -200 && aaud__dbfs(1e-11) == -200 && close_to(aaud__dbfs(1000), 60, 1e-11));
    for (i = 0; i < 1000; i++) {
        double t = i / 1000.0, s = aaud__sin_turn(t), c = aaud__sin_turn(t < 0.75 ? t + 0.25 : t - 0.75);
        if (!close_to(s * s + c * c, 1, 1e-15)) CHECK(!"sin^2 + cos^2 = 1");
    }
    CHECK(aaud__scale(UINT64_MAX / 1000, 1000, 1000) == UINT64_MAX / 1000 && aaud__scale(10, 3, 4) == 7);
    CHECK(aaud__utf8_cut("ab\xC3\xA4z", 5, 3) == 2 && aaud__utf8_cut("ab\xC3\xA4z", 5, 4) == 4 && aaud__utf8_cut("ab", 2, 9) == 2 && aaud__utf8_cut("\xE2\x82\xAC", 3, 2) == 0);
}

static void test_names(void) {
    int i;
    CHECK(!strcmp(aaud_version(), AAUD_VERSION));
    for (i = 0; i >= AAUD_ERR_OVERFLOW; i--) CHECK(aaud_strerror(i)[0] && strcmp(aaud_strerror(i), "unknown error") != 0);
    CHECK(!strcmp(aaud_strerror(1), "unknown error") && !strcmp(aaud_strerror(-12), "unknown error") && !strcmp(aaud_strerror(-2147483647 - 1), "unknown error"));
    CHECK(!strcmp(aaud_backend_name(AAUD_BACKEND_WASAPI), "wasapi") && !strcmp(aaud_backend_name(-1), "unknown") && !strcmp(aaud_backend_name(5), "unknown"));
    CHECK(aaud_fmt_bytes(AAUD_FMT_F32) == 4 && aaud_fmt_bytes(AAUD_FMT_S24) == 3 && aaud_fmt_bytes(AAUD_FMT_U8) == 1 && !aaud_fmt_bytes(-1) && !aaud_fmt_bytes(5));
    CHECK(aaud_convert(&i, 5, &i, 0, 1, 0) == AAUD_ERR_ARG && aaud_convert(&i, 0, &i, -1, 1, 0) == AAUD_ERR_ARG && aaud_convert(0, 0, &i, 0, 1, 0) == AAUD_ERR_ARG);
    CHECK(aaud_convert(&i, 0, 0, 0, 1, 0) == AAUD_ERR_ARG && aaud_convert(0, 0, 0, 1, 0, 0) == AAUD_OK && aaud_convert(&i, 0, &i, 0, SIZE_MAX, 0) == AAUD_ERR_ARG);
}

static void group_dsp(void) {
    test_names();
    test_integers();
    test_floats();
    test_in_place();
    test_dither();
    test_remix();
    test_meter();
    test_limit();
    test_tone();
    test_arithmetic();
}

/* ---------------------------------------------------------------- resample */

static void test_portions(uint32_t from, uint32_t to, uint32_t ch, int quality) {
    enum { N = 1501 };
    uint64_t want = ((uint64_t)N * to + from - 1) / from;
    size_t cap = (size_t)want + 8, got = 0, rest = 0, sum = 0, at = 0, room;
    float *in = (float *)need(N * ch * sizeof(float)), *a = (float *)need(cap * ch * sizeof(float)), *b = (float *)need(cap * ch * sizeof(float));
    aaud_resampler *rs = 0;
    uint32_t i;
    for (i = 0; i < N * ch; i++) in[i] = frnd();
    CHECK(!aaud_resampler_create(from, to, ch, quality, &rs) && rs);
    CHECK(aaud_resampler_max_out(rs, N) >= want);
    CHECK(!aaud_resampler_process(rs, in, N, a, cap, &got) && !aaud_resampler_flush(rs, a + got * ch, cap - got, &rest) && got + rest == want);
    while (at < N) { /* after a flush it is as new; the same bits in any portions */
        size_t n = rnd() % 5 ? rnd() % 40 : rnd() % 900;
        if (n > N - at) n = N - at;
        room = aaud_resampler_max_out(rs, n);
        if (room > cap - sum) room = cap - sum;
        got = 99;
        if (aaud_resampler_process(rs, in + at * ch, n, b + sum * ch, room, &got)) CHECK(!"process");
        if (got && rnd() % 4 == 0) { /* one frame of room too little: nothing happens */
            size_t none = 99;
            aaud_resampler *twin = 0;
            CHECK(!aaud_resampler_create(from, to, ch, quality, &twin));
            CHECK(aaud_resampler_process(twin, in, N, a, 0, &none) == AAUD_ERR_OVERFLOW && !none);
            aaud_resampler_destroy(twin);
        }
        at += n;
        sum += got;
    }
    CHECK(aaud_resampler_flush(rs, b + sum * ch, cap - sum, &got) == AAUD_OK && sum + got == want && !memcmp(a, b, (size_t)want * ch * sizeof(float)));
    /* too little room says so and changes nothing */
    CHECK(aaud_resampler_process(rs, in, N, b, 1, &got) == AAUD_ERR_OVERFLOW && !got);
    CHECK(!aaud_resampler_process(rs, in, N, b, cap, &got));
    if (rest) CHECK(aaud_resampler_flush(rs, b, rest - 1, &sum) == AAUD_ERR_OVERFLOW && !sum);
    CHECK(!aaud_resampler_flush(rs, b + got * ch, rest, &sum) && got + sum == want && !memcmp(a, b, (size_t)want * ch * sizeof(float)));
    aaud_resampler_destroy(rs);
    free(in);
    free(a);
    free(b);
}

/* the rest after the tone that should be there was taken away, in dB under full scale; edges are left out */
static double leftover(uint32_t from, uint32_t to, float freq, int quality, int gone) {
    size_t n = from / 4, cap = to / 4 + 64, got = 0, edge = to / 100, i;
    float *in = (float *)need(n * sizeof(float)), *out = (float *)need(cap * sizeof(float)), *want = (float *)need(cap * sizeof(float));
    aaud_resampler *rs = 0;
    double sum = 0;
    CHECK(!aaud_tone_gen(in, 1, n, from, freq, 1.0f, 0) && !aaud_resampler_create(from, to, 1, quality, &rs));
    CHECK(!aaud_resampler_process(rs, in, n, out, cap, &got) && got > 4 * edge);
    if (!gone) CHECK(!aaud_tone_gen(want, 1, got, to, freq, 1.0f, 0));
    for (i = edge; i + edge < got; i++) sum += ((double)out[i] - want[i]) * ((double)out[i] - want[i]);
    aaud_resampler_destroy(rs);
    free(in);
    free(out);
    free(want);
    return aaud__dbfs(aaud__sqrt(2 * sum / (double)(got - 2 * edge)));
}

static void test_quality(void) {
    static const float FREQ[] = {100, 1000, 5000, 10000};
    float x[600], y[1400], z[1400];
    aaud_resampler *rs = 0;
    size_t i, n = 0, m = 0;
    for (i = 0; i < 4; i++) {
        double up = leftover(44100, 48000, FREQ[i], AAUD_RESAMPLE_SINC, 0), down = leftover(48000, 44100, FREQ[i], AAUD_RESAMPLE_SINC, 0);
        double cubic = leftover(44100, 48000, FREQ[i], AAUD_RESAMPLE_CUBIC, 0), linear = leftover(44100, 48000, FREQ[i], AAUD_RESAMPLE_LINEAR, 0);
        printf("resample: %5g Hz, error in dB: sinc 44100 to 48000 %.1f, back %.1f; cubic %.1f, linear %.1f\n", (double)FREQ[i], up, down, cubic, linear);
        CHECK(up < -75 && down < -75 && cubic < linear && (up < cubic || FREQ[i] < 2000)); /* a slow sine is easy for a cubic */
    }
    CHECK(leftover(96000, 48000, 30000, AAUD_RESAMPLE_SINC, 1) < -60); /* what has no place in the lower rate */
    CHECK(leftover(48000, 16000, 12000, AAUD_RESAMPLE_SINC, 1) < -60);
    CHECK(leftover(384000, 8000, 30000, AAUD_RESAMPLE_SINC, 1) < -60);
    for (i = 0; i < 600; i++) x[i] = 1.0f; /* a constant stays one */
    CHECK(!aaud_resampler_create(44100, 96000, 1, AAUD_RESAMPLE_SINC, &rs) && !aaud_resampler_process(rs, x, 600, y, 1400, &n) && n > 1200);
    EACH(k, 1000, close_to(y[k + 100], 1, 1e-6));
    aaud_resampler_reset(rs);
    x[10] = NOT_A_NUMBER;
    x[11] = INFINITE;
    CHECK(!aaud_resampler_process(rs, x, 600, y, 1400, &n));
    EACH(k, n, y[k] > -3 && y[k] < 3);
    x[12] = -INFINITE; /* as the header says: the bits that 0, 1 and -1 give */
    aaud_resampler_reset(rs);
    CHECK(!aaud_resampler_process(rs, x, 600, y, 1400, &n) && n > 1200);
    x[10] = 0;
    x[11] = 1;
    x[12] = -1;
    aaud_resampler_reset(rs);
    CHECK(!aaud_resampler_process(rs, x, 600, z, 1400, &m) && m == n && !memcmp(y, z, n * sizeof(float)));
    aaud_resampler_destroy(rs);
}

/* Ten minutes in small portions: the last frame is at its time, to a fraction of a frame. */
static void test_drift(void) {
    enum { MINUTES = 2, BLOCK = 441 };
    static float in[BLOCK], out[600], want[600];
    aaud_resampler *rs = 0;
    double phase = 0, other = 0;
    size_t n = 0;
    int i, bad = 0;
    CHECK(!aaud_resampler_create(44100, 48000, 1, AAUD_RESAMPLE_CUBIC, &rs));
    for (i = 0; i < MINUTES * 6000; i++) {
        aaud_tone_gen(in, 1, BLOCK, 44100, 441, 1.0f, &phase); /* a period is 100 frames in */
        if (aaud_resampler_process(rs, in, BLOCK, out, 600, &n)) bad++;
        aaud_tone_gen(want, 1, n, 48000, 441, 1.0f, &other);
        if (i > 1 && (!close_to(out[0], want[0], 0.001) || !close_to(out[n - 1], want[n - 1], 0.001))) bad++;
    }
    CHECK(!bad);
    aaud_resampler_destroy(rs);
}

static void group_resample(void) {
    static const uint32_t PAIR[][2] = {{48000, 44100}, {44100, 48000}, {8000, 384000}, {384000, 8000}, {48000, 16000}, {16000, 48000}, {44100, 44100}, {22050, 48000}, {96000, 48000}, {44101, 48000}, {11025, 192000}};
    aaud_resampler *rs = (aaud_resampler *)&checks;
    float x[4] = {0, 0, 0, 0};
    size_t i, n = 7;
    int q;
    for (i = 0; i < sizeof PAIR / sizeof *PAIR; i++)
        for (q = 0; q < 3; q++) test_portions(PAIR[i][0], PAIR[i][1], (uint32_t)(i * 3 + (size_t)q) % 8 + 1, q);
    test_quality();
    test_drift();
    CHECK(aaud_resampler_create(7999, 48000, 1, 0, &rs) == AAUD_ERR_ARG && !rs);
    CHECK(aaud_resampler_create(48000, 384001, 1, 0, &rs) == AAUD_ERR_ARG && aaud_resampler_create(48000, 44100, 0, 0, &rs) == AAUD_ERR_ARG);
    CHECK(aaud_resampler_create(48000, 44100, 9, 0, &rs) == AAUD_ERR_ARG && aaud_resampler_create(48000, 44100, 1, 3, &rs) == AAUD_ERR_ARG);
    CHECK(aaud_resampler_create(48000, 44100, 1, -1, &rs) == AAUD_ERR_ARG && aaud_resampler_create(48000, 44100, 1, 0, 0) == AAUD_ERR_ARG);
    CHECK(aaud_resampler_process(0, x, 1, x, 1, &n) == AAUD_ERR_ARG && !n && aaud_resampler_flush(0, x, 1, &n) == AAUD_ERR_ARG && !aaud_resampler_max_out(0, 1));
    CHECK(!aaud_resampler_create(8000, 384000, 2, AAUD_RESAMPLE_SINC, &rs) && aaud_resampler_max_out(rs, SIZE_MAX) == SIZE_MAX);
    CHECK(aaud_resampler_process(rs, 0, 1, x, 1, &n) == AAUD_ERR_ARG && aaud_resampler_process(rs, x, 1, 0, 1, &n) == AAUD_ERR_ARG && aaud_resampler_process(rs, x, 1, x, 1, 0) == AAUD_ERR_ARG);
    CHECK(aaud_resampler_process(rs, x, SIZE_MAX, x, 1, &n) == AAUD_ERR_LIMIT && !aaud_resampler_process(rs, 0, 0, 0, 0, &n) && !n);
    CHECK(!aaud_resampler_flush(rs, 0, 0, &n) && !n); /* nothing in, nothing out */
    aaud_resampler_destroy(rs);
    aaud_resampler_destroy(0);
    aaud_resampler_reset(0);
}

/* ---------------------------------------------------------------- ring */

static void test_ring_alone(void) {
    aaud_ring *r = (aaud_ring *)&checks;
    uint8_t in[3 * 64], out[3 * 64];
    uint32_t put = 0, got = 0, i, n;
    CHECK(aaud_ring_create(0, 4, &r) == AAUD_ERR_ARG && !r && aaud_ring_create(1, 0, &r) == AAUD_ERR_ARG && aaud_ring_create(1, 1, 0) == AAUD_ERR_ARG);
    CHECK(aaud_ring_create(AAUD_MAX_RING_FRAMES + 1, 1, &r) == AAUD_ERR_LIMIT && aaud_ring_create(UINT32_MAX, UINT32_MAX, &r) == AAUD_ERR_LIMIT);
    CHECK(aaud_ring_create(AAUD_MAX_RING_FRAMES, 65, &r) == AAUD_ERR_LIMIT && aaud_ring_create(1, AAUD_MAX_RING_BYTES + 1, &r) == AAUD_ERR_LIMIT && !r);
    CHECK(!aaud_ring_create(1, 1, &r) && aaud_ring_capacity(r) == 1);
    aaud_ring_destroy(r);
    CHECK(!aaud_ring_create(33, 3, &r) && aaud_ring_capacity(r) == 64 && !aaud_ring_avail_read(r) && aaud_ring_avail_write(r) == 64);
    for (i = 0; i < 20000; i++) { /* a counter goes in and comes out, 3 bytes each */
        uint32_t want = rnd() % 70, k, fit = aaud_ring_avail_write(r);
        for (k = 0; k < (want < 64 ? want : 64); k++) in[3 * k] = (uint8_t)(put + k), in[3 * k + 1] = (uint8_t)((put + k) >> 8), in[3 * k + 2] = (uint8_t)((put + k) >> 16);
        if (want > 64) want = 64;
        n = aaud_ring_write(r, in, want);
        if (n != (want < fit ? want : fit)) CHECK(!"written");
        put += n;
        n = aaud_ring_read(r, out, rnd() % 64);
        for (k = 0; k < n; k++)
            if ((out[3 * k] | (uint32_t)out[3 * k + 1] << 8 | (uint32_t)out[3 * k + 2] << 16) != got + k) CHECK(!"read");
        got += n;
        if (aaud_ring_avail_read(r) != put - got || aaud_ring_avail_read(r) + aaud_ring_avail_write(r) != 64) CHECK(!"room");
    }
    CHECK(got > 100000);
    aaud_ring_reset(r);
    CHECK(!aaud_ring_avail_read(r) && aaud_ring_write(r, in, 5) == 5 && aaud_ring_read(r, out, 9) == 5 && !memcmp(in, out, 15));
    CHECK(!aaud_ring_write(r, 0, 5) && !aaud_ring_read(r, 0, 5) && !aaud_ring_write(0, in, 5) && !aaud_ring_read(0, out, 5) && !aaud_ring_capacity(0) && !aaud_ring_avail_read(0) && !aaud_ring_avail_write(0));
    aaud_ring_destroy(r);
    aaud_ring_destroy(0);
    aaud_ring_reset(0);
}

#ifndef AAUD_WASM_HOST
#define THROUGH 2000000u

static void ring_writer(void *arg) {
    aaud_ring *r = (aaud_ring *)arg;
    uint64_t block[300];
    uint32_t put = 0, i, n, seed = 1;
    while (put < THROUGH) {
        seed = seed * 1103515245u + 12345u;
        n = (seed >> 16) % 300 + 1;
        if (n > THROUGH - put) n = THROUGH - put;
        for (i = 0; i < n; i++) block[i] = (uint64_t)(put + i) * 0x100000001u;
        put += aaud_ring_write(r, block, n);
    }
}

/* two threads, two million frames, no lock: every one arrives, whole and in its turn */
static void test_ring_threads(void) {
    static uint64_t block[500];
    aaud_ring *r = 0;
    aaud__thread t;
    uint32_t got = 0, i, n, bad = 0;
    CHECK(!aaud_ring_create(1000, 8, &r) && !aaud__thread_start(&t, ring_writer, r));
    while (got < THROUGH) {
        n = aaud_ring_read(r, block, got % 500 + 1);
        for (i = 0; i < n; i++) bad += block[i] != (uint64_t)(got + i) * 0x100000001u;
        got += n;
    }
    aaud__thread_join(&t);
    CHECK(!bad && got == THROUGH && !aaud_ring_avail_read(r));
    aaud_ring_destroy(r);
}
#endif

static void group_ring(void) {
    test_ring_alone();
#ifndef AAUD_WASM_HOST
    test_ring_threads();
#endif
}

/* the counters of a ring pass 2^32 */
static void group_wrap(void) {
    enum { N = AAUD_MAX_RING_FRAMES };
    uint8_t *in = (uint8_t *)need(N), *out = (uint8_t *)need(N);
    aaud_ring *r = 0;
    uint64_t sum = 0;
    uint32_t n, bad = 0;
    int i;
    for (i = 0; i < N; i++) in[i] = (uint8_t)rnd();
    CHECK(!aaud_ring_create(N, 1, &r) && aaud_ring_capacity(r) == N);
    for (i = 0; sum < ((uint64_t)1 << 32) + 3 * (uint64_t)N; i++) {
        uint32_t want = i % 2 ? N : N - 12345;
        n = aaud_ring_write(r, in, want);
        bad += n != want || aaud_ring_avail_read(r) != n || aaud_ring_avail_write(r) != N - n;
        out[0] = out[n / 2] = out[n - 1] = 0;
        bad += aaud_ring_read(r, out, N) != n || out[0] != in[0] || out[n / 2] != in[n / 2] || out[n - 1] != in[n - 1];
        sum += n;
    }
    CHECK(!bad);
    CHECK(aaud_ring_write(r, in, N) == N && !aaud_ring_write(r, in, 1) && aaud_ring_read(r, out, N) == N && !memcmp(in, out, N) && !aaud_ring_read(r, out, 1));
    aaud_ring_destroy(r);
    free(in);
    free(out);
}

/* ---------------------------------------------------------------- wav */

static uint8_t *w16(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    return p + 2;
}
static uint8_t *w32(uint8_t *p, uint32_t v) { return w16(w16(p, v), v >> 16); }
static uint8_t *chunk(uint8_t *p, const char *id, uint32_t size) {
    memcpy(p, id, 4);
    return w32(p + 4, size);
}
static uint8_t *fmt_chunk(uint8_t *p, uint32_t tag, uint32_t ch, uint32_t rate, uint32_t align, uint32_t bits) {
    p = chunk(p, "fmt ", 16);
    p = w16(p, tag);
    p = w16(p, ch);
    p = w32(p, rate);
    p = w32(p, rate * align);
    p = w16(p, align);
    return w16(p, bits);
}

static void test_wav_round(void) {
    static const size_t FRAMES[] = {0, 1, 2, 3, 100, 1001};
    uint8_t raw[1001 * 8 * 4], head[AAUD_WAV_HEADER_MAX];
    float want[1001 * 8];
    uint32_t ch;
    size_t i, k, n, m;
    int fmt;
    for (i = 0; i < sizeof raw; i++) raw[i] = (uint8_t)rnd();
    for (fmt = 0; fmt < 5; fmt++) {
        for (ch = 1; ch <= 8; ch++) {
            for (i = 0; i < 6; i++) {
                uint8_t *file = 0;
                float *pcm = 0;
                aaud_wav_info w, v;
                size_t bytes = FRAMES[i] * ch * aaud_fmt_bytes(fmt);
                CHECK(!aaud_wav_encode(raw, 44100, ch, fmt, FRAMES[i], &file, &n) && file && n % 2 == 0);
                CHECK(!aaud_wav_probe(file, n, &w) && w.rate == 44100 && w.channels == ch && w.fmt == fmt && w.frames == FRAMES[i] && w.avail_frames == FRAMES[i] && w.data_bytes == bytes);
                CHECK(!w.rf64 && !w.streamed && !w.truncated && w.frame_bytes == ch * aaud_fmt_bytes(fmt) && w.valid_bits == w.bits && w.data_offset + bytes + bytes % 2 == n);
                CHECK((ch > 2) == (w.channel_mask != 0) && !memcmp(file + w.data_offset, raw, bytes));
                CHECK(!aaud_wav_decode_f32(file, n, &v, &pcm, &m) && m == FRAMES[i] && !memcmp(&w, &v, sizeof w));
                CHECK(!aaud_convert(raw, fmt, want, AAUD_FMT_F32, m * ch, 0) && !memcmp(want, pcm, m * ch * sizeof(float)));
                aaud_free(pcm);
                /* the header for a stream, first without a length, then with it */
                CHECK(!aaud_wav_header_write(head, sizeof head, 44100, ch, fmt, AAUD_WAV_UNKNOWN, &k) && !aaud_wav_probe(head, k, &v) && v.streamed && v.data_offset == k && !v.frames);
                CHECK(!aaud_wav_header_write(head, k, 44100, ch, fmt, FRAMES[i], &m) && m == k && !aaud_wav_probe(head, k, &v) && v.frames == FRAMES[i] && !v.streamed && v.data_offset == k);
                CHECK(v.truncated == (bytes != 0) && !v.avail_frames && aaud_wav_header_write(head, k - 1, 44100, ch, fmt, 1, &m) == AAUD_ERR_OVERFLOW && !m);
                aaud_free(file);
            }
        }
    }
}

static void test_wav_big(void) {
    uint8_t head[AAUD_WAV_HEADER_MAX], *file = (uint8_t *)&checks;
    aaud_wav_info w;
    size_t n, len;
    uint64_t f;
    /* around 4 GiB: the sizes move to 64 bits, the length of the header stays */
    for (f = (0xffffffffu - 100) / 8; f < (0xffffffffu + (uint64_t)100) / 8; f++) {
        CHECK(!aaud_wav_header_write(head, sizeof head, 48000, 2, AAUD_FMT_F32, f, &n) && !aaud_wav_probe(head, n, &w));
        CHECK(w.frames == f && w.data_bytes == f * 8 && w.truncated && w.rf64 == (f * 8 + n - 8 >= 0xffffffffu));
    }
    CHECK(!aaud_wav_header_write(head, sizeof head, 384000, 8, AAUD_FMT_S32, (uint64_t)1 << 50, &n) && !aaud_wav_probe(head, n, &w) && w.frames == (uint64_t)1 << 50 && w.rf64);
    CHECK(aaud_wav_header_write(head, sizeof head, 48000, 2, 0, UINT64_MAX - 1, &n) == AAUD_ERR_LIMIT && aaud_wav_header_write(0, 128, 48000, 2, 0, 1, &n) == AAUD_ERR_ARG);
    CHECK(aaud_wav_header_write(head, 128, 1, 2, 0, 1, &n) == AAUD_ERR_ARG && aaud_wav_header_write(head, 128, 48000, 9, 0, 1, &n) == AAUD_ERR_ARG && aaud_wav_header_write(head, 128, 48000, 1, 7, 1, &n) == AAUD_ERR_ARG);
    CHECK(aaud_wav_encode(head, 48000, 2, AAUD_FMT_F32, AAUD_MAX_WAV_BYTES / 8, &file, &len) == AAUD_ERR_LIMIT && !file && !len);
    CHECK(aaud_wav_encode(head, 48000, 8, AAUD_FMT_S32, SIZE_MAX, &file, &len) == AAUD_ERR_LIMIT && aaud_wav_encode(0, 48000, 1, 0, 1, &file, &len) == AAUD_ERR_ARG);
    CHECK(aaud_wav_encode(head, 48000, 0, 0, 1, &file, &len) == AAUD_ERR_ARG && aaud_wav_encode(head, 48000, 1, 9, 1, &file, &len) == AAUD_ERR_ARG && aaud_wav_encode(head, 48000, 1, 0, 1, 0, &len) == AAUD_ERR_ARG);
}

static int probe_of(const uint8_t *file, const uint8_t *end, aaud_wav_info *w) { return aaud_wav_probe(file, (size_t)(end - file), w); }

/* files as others write them, and as nobody should */
static void test_wav_strange(void) {
    uint8_t f[512], *p, *q;
    aaud_wav_info w;
    float *pcm = 0;
    size_t n = 0;
    static const struct {
        uint32_t tag, ch, rate, align, bits;
        int rc;
    } FMT[] = {{1, 2, 48000, 4, 16, 0},      {1, 1, 48000, 2, 12, 0},     {1, 1, 48000, 3, 20, 0},      {3, 1, 48000, 4, 32, 0},     {1, 1, 48000, 1, 8, 0},       {1, 0, 48000, 4, 16, -6},
               {1, 9, 48000, 18, 16, -10},   {1, 65535, 48000, 65535, 8, -10}, {1, 2, 0, 4, 16, -6},    {1, 2, 7999, 4, 16, -10},    {1, 2, 384001, 4, 16, -10},   {1, 2, 0xffffffffu, 4, 16, -10},
               {1, 2, 48000, 0, 16, -6},     {1, 2, 48000, 3, 16, -6},    {1, 2, 48000, 4, 0, -6},      {1, 2, 48000, 4, 17, -6},    {1, 2, 48000, 4, 8, -6},      {1, 2, 48000, 16, 64, -8},
               {3, 1, 48000, 8, 64, -8},     {3, 1, 48000, 2, 16, -8},    {2, 1, 48000, 4, 4, -8},      {85, 2, 48000, 1, 0, -8},    {0, 1, 48000, 2, 16, -8},     {1, 1, 48000, 5, 40, -8}};
    size_t i;
    for (i = 0; i < sizeof FMT / sizeof *FMT; i++) {
        memcpy(chunk(f, "RIFF", 40), "WAVE", 4);
        p = fmt_chunk(f + 12, FMT[i].tag, FMT[i].ch, FMT[i].rate, FMT[i].align, FMT[i].bits);
        p = chunk(p, "data", 4) + 4;
        CHECK(probe_of(f, p, &w) == FMT[i].rc);
        if (FMT[i].rc) CHECK(!w.rate && !w.channels && !w.frames);
    }
    memcpy(chunk(f, "RIFF", 0), "WAVE", 4);
    p = chunk(f + 12, "LIST", 3); /* an odd chunk has a byte behind it */
    memcpy(p, "abc", 4);
    p = fmt_chunk(p + 4, 1, 1, 8000, 2, 16);
    q = p;
    p = chunk(p, "data", 0xffffffffu); /* a stream: the length is what there is */
    memset(p, 0x40, 11);
    CHECK(!probe_of(f, p + 11, &w) && w.streamed && !w.truncated && w.frames == 5 && w.avail_frames == 5 && w.data_bytes == 11);
    chunk(q, "data", 0); /* and with a size of 0 in RIFF, too */
    CHECK(!probe_of(f, p + 10, &w) && w.streamed && w.frames == 5);
    w32(f + 4, 100);
    CHECK(!probe_of(f, p + 10, &w) && !w.streamed && !w.frames);
    chunk(q, "data", 8);
    CHECK(!probe_of(f, p + 5, &w) && w.truncated && w.frames == 4 && w.avail_frames == 2);
    CHECK(!aaud_wav_decode_f32(f, (size_t)(p + 5 - f), &w, &pcm, &n) && n == 2 && close_to(pcm[1], 0x4040 / 32768.0, 1e-7));
    aaud_free(pcm);
    chunk(q, "LIST", 0xffffffffu); /* longer than the file */
    CHECK(probe_of(f, p + 11, &w) == AAUD_ERR_FORMAT);
    chunk(q, "LIST", 0xfffffff7u); /* and one that wraps in 32 bits */
    CHECK(probe_of(f, p + 11, &w) == AAUD_ERR_FORMAT);
    fmt_chunk(q, 1, 1, 8000, 2, 16); /* two formats */
    CHECK(probe_of(f, q + 24, &w) == AAUD_ERR_FORMAT);
    chunk(f + 12, "data", 4); /* samples before their format */
    CHECK(probe_of(f, f + 24, &w) == AAUD_ERR_FORMAT);
    CHECK(aaud_wav_probe(f, 0, &w) == AAUD_ERR_FORMAT && aaud_wav_probe(0, 0, &w) == AAUD_ERR_FORMAT && aaud_wav_probe(0, 9, &w) == AAUD_ERR_ARG && aaud_wav_probe(f, 9, 0) == AAUD_ERR_ARG);
    pcm = (float *)&n;
    CHECK(aaud_wav_decode_f32(f, (size_t)AAUD_MAX_WAV_BYTES + 1, 0, &pcm, &n) == AAUD_ERR_LIMIT && !pcm); /* before a byte is read */
    CHECK(aaud_wav_decode_f32(f, 40, 0, 0, &n) == AAUD_ERR_ARG && aaud_wav_decode_f32(f, 40, 0, &pcm, 0) == AAUD_ERR_ARG);
    /* RF64 */
    memcpy(chunk(f, "RF64", 0xffffffffu), "WAVE", 4);
    p = chunk(f + 12, "ds64", 28);
    memset(p, 0, 28);
    w32(p + 8, 6);
    q = p;
    p = fmt_chunk(p + 28, 1, 1, 8000, 2, 16);
    p = chunk(p, "data", 0xffffffffu);
    memset(p, 0, 16);
    CHECK(!probe_of(f, p + 6, &w) && w.rf64 && w.frames == 3 && !w.streamed && !w.truncated);
    memcpy(f, "BW64", 4);
    CHECK(!probe_of(f, p + 6, &w) && w.rf64 && w.frames == 3);
    w32(q + 12, 0x7fffffffu); /* nearly 2^63 bytes */
    CHECK(!probe_of(f, p + 6, &w) && w.truncated && w.avail_frames == 3 && w.frames > (uint64_t)1 << 61);
    CHECK(!aaud_wav_decode_f32(f, (size_t)(p + 6 - f), &w, &pcm, &n) && n == 3);
    aaud_free(pcm);
    w32(q + 12, 0x80000000u);
    CHECK(probe_of(f, p + 6, &w) == AAUD_ERR_FORMAT);
    w32(q + 8, 0xffffffffu);
    w32(q + 12, 0xffffffffu); /* it does not know, either */
    CHECK(!probe_of(f, p + 6, &w) && w.streamed && w.frames == 3);
    chunk(f + 12, "JUNK", 28); /* RF64 without ds64 */
    CHECK(probe_of(f, p + 6, &w) == AAUD_ERR_FORMAT);
    chunk(f + 12, "ds64", 27);
    CHECK(probe_of(f, p + 6, &w) == AAUD_ERR_FORMAT);
    /* the long format */
    memcpy(chunk(f, "RIFF", 200), "WAVE", 4);
    p = fmt_chunk(f + 12, 0xfffe, 2, 48000, 8, 32);
    w32(f + 16, 40);
    p = w16(p, 22);
    p = w16(p, 24);
    p = w32(p, 3);
    memcpy(p, "\x01\0\0\0\0\0\x10\0\x80\0\0\xaa\0\x38\x9b\x71", 16);
    q = chunk(p + 16, "data", 0);
    CHECK(!probe_of(f, q, &w) && w.fmt == AAUD_FMT_S32 && w.valid_bits == 24 && w.bits == 32 && w.channel_mask == 3);
    p[0] = 3;
    CHECK(probe_of(f, q, &w) == AAUD_ERR_UNSUPPORTED); /* a float of 24 bits */
    w16(p - 6, 0);
    CHECK(!probe_of(f, q, &w) && w.fmt == AAUD_FMT_F32);
    p[15] = 0;
    CHECK(probe_of(f, q, &w) == AAUD_ERR_UNSUPPORTED);
    p[15] = 0x71;
    w16(p - 6, 33);
    CHECK(probe_of(f, q, &w) == AAUD_ERR_FORMAT);
    w16(p - 6, 32);
    w16(p - 8, 21);
    CHECK(probe_of(f, q, &w) == AAUD_ERR_FORMAT);
}

/* cut at every byte, every byte with every bit turned: an answer, and never one that points outside */
static void test_wav_hostile(void) {
    int fmt, turn;
    for (fmt = 0; fmt < 5; fmt++) {
        uint8_t *file = 0, raw[96], *cut;
        float *pcm;
        size_t len = 0, i, n;
        aaud_wav_info w;
        for (i = 0; i < sizeof raw; i++) raw[i] = (uint8_t)rnd();
        CHECK(!aaud_wav_encode(raw, 48000, 3, fmt, 8, &file, &len));
        if (!file) return;
        for (i = 0; i <= len; i++) {
            cut = (uint8_t *)need(i); /* no byte behind the end: the sanitizers would see */
            memcpy(cut, file, i);
            turn = aaud_wav_decode_f32(cut, i, &w, &pcm, &n);
            CHECK((turn == AAUD_OK) == (pcm != 0) && (turn || (n <= 8 && w.data_offset + n * w.frame_bytes <= i)));
            aaud_free(pcm);
            free(cut);
        }
        for (i = 0; i < len * 8; i++) {
            file[i / 8] ^= (uint8_t)(1 << i % 8);
            turn = aaud_wav_decode_f32(file, len, &w, &pcm, &n);
            if ((turn == AAUD_OK) != (pcm != 0) || (!turn && w.data_offset + (uint64_t)n * w.frame_bytes > len)) CHECK(!"a turned bit");
            aaud_free(pcm);
            file[i / 8] ^= (uint8_t)(1 << i % 8);
        }
        for (turn = 0; turn < 20000; turn++) { /* and several at once */
            uint8_t bent[256];
            size_t k = len < sizeof bent ? len : sizeof bent;
            memcpy(bent, file, k);
            for (i = rnd() % 4 + 1; i--;) bent[rnd() % (rnd() % 2 ? 80 : k)] = rnd() % 3 ? (uint8_t)rnd() : (uint8_t)(rnd() % 2 * 255);
            if (!aaud_wav_decode_f32(bent, k, &w, &pcm, &n) && w.data_offset + (uint64_t)n * w.frame_bytes > k) CHECK(!"a bent file");
            aaud_free(pcm);
        }
        aaud_free(file);
    }
}

static void group_wav(void) {
    test_wav_round();
    test_wav_big();
    test_wav_strange();
    test_wav_hostile();
}

#ifdef AAUD_WASM_HOST
/* ---------------------------------------------------------------- the allocator of the module, on memory of the test */

#define ALLOC_PAGES 1024u
uint8_t *aaud_test_memory;
static uint32_t alloc_pages = 2, alloc_most = ALLOC_PAGES;
uint32_t aaud_test_pages(void);
int aaud_test_grow(uint32_t more);
void *aaud_wasm_alloc(size_t n);
void aaud_wasm_free(void *p);
void aaud_wasm_reset(void);

uint32_t aaud_test_pages(void) { return alloc_pages; }
int aaud_test_grow(uint32_t more) {
    if (more > alloc_most - alloc_pages) return 0;
    alloc_pages += more;
    return 1;
}

static void group_alloc(void) {
    enum { SLOTS = 200 };
    uint8_t *p[SLOTS] = {0}, *a, *b, *c;
    uint32_t n[SLOTS] = {0}, i, k, full = 0;
    aaud_wasm_reset();
    a = (uint8_t *)aaud_wasm_alloc(0);
    b = (uint8_t *)aaud_wasm_alloc(1);
    c = (uint8_t *)aaud_wasm_alloc(16);
    CHECK(a && b == a + 32 && c == b + 32 && (uintptr_t)(a - aaud_test_memory) % 16 == 0);
    aaud_wasm_free(b);
    CHECK(aaud_wasm_alloc(16) == b);
    aaud_wasm_free(a);
    aaud_wasm_free(b);
    aaud_wasm_free(b); /* twice is once */
    CHECK((uint8_t *)aaud_wasm_alloc(48) == a); /* the two became one */
    aaud_wasm_free(0);
    aaud_wasm_free(a + 16);
    aaud_wasm_free(a + 1);
    aaud_wasm_free(aaud_test_memory);
    aaud_wasm_free(c + 4096);
    for (i = 0; i < 100000; i++) { /* blocks never lie on each other */
        k = rnd() % SLOTS;
        if (p[k]) {
            if (p[k][0] != (uint8_t)k || p[k][n[k] - 1] != (uint8_t)k || p[k][n[k] / 2] != (uint8_t)k) CHECK(!"a block of another");
            aaud_wasm_free(p[k]);
            p[k] = 0;
        } else {
            n[k] = rnd() % 8 ? rnd() % 3000 + 1 : rnd() % 9000000 + 1;
            p[k] = (uint8_t *)aaud_wasm_alloc(n[k]);
            if (p[k]) p[k][0] = p[k][n[k] / 2] = p[k][n[k] - 1] = (uint8_t)k;
            else full++;
        }
    }
    CHECK(full > 0 && alloc_pages <= ALLOC_PAGES);
    aaud_wasm_reset();
    CHECK((uint8_t *)aaud_wasm_alloc(1) == a && !aaud_wasm_alloc(SIZE_MAX) && !aaud_wasm_alloc(SIZE_MAX - 15) && !aaud_wasm_alloc(0xffffffffu));
    CHECK(!aaud_wasm_alloc((size_t)65535 * 65536) && aaud_wasm_alloc(1));
    /* a memory that would let itself grow to its end: position 2^32 is not one */
    alloc_most = 65536;
    CHECK(!aaud_wasm_alloc((size_t)65535 * 65536 - 16) && !aaud_wasm_alloc(0xfffffff0u));
    alloc_most = ALLOC_PAGES;
}

#else /* AAUD_WASM_HOST */

/* ---------------------------------------------------------------- gap: a loopback with its pauses */

#define SECOND 1000000000u

/* what idle gives until it has no more, never more than 10 seconds at a time */
static uint64_t gap_all(aaud__gap *g, uint64_t now) {
    uint64_t total = 0;
    uint32_t n;
    while ((n = aaud__gap_idle(g, now)) != 0 && n <= g->rate * 10) total += n;
    return n ? UINT64_MAX : total;
}

static void group_gap(void) {
    aaud__gap g;
    uint64_t now = 5 * (uint64_t)SECOND, music, total, start = now;
    static const uint64_t FAR[] = {INT64_MAX, (uint64_t)INT64_MAX + 1, INT64_MAX - (int64_t)SECOND, (uint64_t)INT64_MAX + SECOND, UINT64_MAX / 4, UINT64_MAX / 4 * 3};
    uint32_t n, turn, step, wrong = 0;
    /* a second of nothing: frames for all but the time that a packet may be late */
    aaud__gap_start(&g, now, 48000, 960);
    for (total = 0; now < start + SECOND; now += SECOND / 100) total += aaud__gap_idle(&g, now);
    CHECK(total >= 48000 - 960 - 480 && total <= 48000 - 960);
    /* packets every 10 ms with a jitter of 3 ms and a sound card that is 0.1 % fast, or slow: no silence between them, and the
     * next silence makes good what the card was wrong by */
    for (step = 9990000; step <= 10010000; step += 20000) {
        start = now;
        aaud__gap_start(&g, now, 48000, 1440);
        total = aaud__gap_packet(&g, now, 480) + 480;
        for (turn = 0; turn < 20000; turn++) {
            now += step;
            wrong += aaud__gap_packet(&g, now + rnd() % 3000000, 480) != 0;
            wrong += aaud__gap_idle(&g, now + 10000000) != 0;
            total += 480;
        }
        now += SECOND;
        total += gap_all(&g, now) + 1440;
        CHECK(!wrong && total <= (now - start) / 1000 * 48 / 1000 && total + 2 > (now - start) / 1000 * 48 / 1000);
    }
    /* a thousand pieces of music with pauses: at the end not a frame is missing, and none too many */
    start = now;
    aaud__gap_start(&g, now, 44100, 1323);
    for (total = 0, turn = 0; turn < 1000; turn++) {
        for (n = rnd() % 5 + 4; n--; now += SECOND / 100) total += aaud__gap_idle(&g, now);
        music = now + rnd() % (SECOND / 200);
        for (n = rnd() % 9 + 1; n--; music += SECOND / 100) {
            uint32_t quiet = aaud__gap_packet(&g, music, 441);
            uint64_t at = aaud__scale(music - start, 44100, SECOND);
            total += quiet;
            if (total > at + 1 || total + 2 < at) wrong++;
            total += 441;
        }
        now = music;
    }
    CHECK(!wrong);
    /* pauses that are shorter than packets jitter: together they are as long as they were */
    start = now;
    aaud__gap_start(&g, now, 48000, 1440);
    for (total = 0, turn = 0; turn < 1000; turn++, now += SECOND / 1000 * 21) {
        total += aaud__gap_packet(&g, now, 480) + 480;
        wrong += total > (turn * 21 + 10) * 48 || total + 900 < (turn * 21 + 10) * 48;
        wrong += aaud__gap_idle(&g, now + SECOND / 1000 * 20) != 0;
    }
    CHECK(!wrong && total + gap_all(&g, now + SECOND) + 1440 == 22000 * 48);
    /* one packet is missing, where hold is two: that is a pause, also when the next is early; one that is late is none */
    aaud__gap_start(&g, now, 48000, 2400);
    CHECK(!aaud__gap_packet(&g, now, 1200) && aaud__gap_packet(&g, now + SECOND / 1000 * 48, 1200) == 23 * 48 && !aaud__gap_packet(&g, now + SECOND / 1000 * 91, 1200));
    /* time that stands still or goes back does no harm */
    CHECK(!aaud__gap_idle(&g, 0) && !aaud__gap_packet(&g, 1, 441) && !aaud__gap_packet(&g, 0, 441));
    /* a computer that runs for two seconds and gets a packet of ten: it began before 0, which is no silence */
    aaud__gap_start(&g, 2 * (uint64_t)SECOND, 8000, 320);
    CHECK(aaud__gap_idle(&g, 2050000000u) == 80 && !aaud__gap_packet(&g, (uint64_t)2055000000u - 10 * (uint64_t)SECOND, 80000));
    /* times that cannot be fill nothing, and what follows them is in its place; a hole of two hours is one, and comes in
     * pieces that the audio thread has time for */
    for (turn = 0; turn < sizeof FAR / sizeof *FAR; turn++) {
        aaud__gap_start(&g, start, 48000, 960);
        CHECK(aaud__gap_idle(&g, start + SECOND) == 47040 && aaud__gap_packet(&g, start + SECOND, 480) == 960);
        for (n = 0; n < 3; n++) CHECK(!aaud__gap_packet(&g, g.end_ns + FAR[turn], 480));
        CHECK(!aaud__gap_packet(&g, start + SECOND + SECOND / 25, 480) && aaud__gap_packet(&g, start + 7200 * (uint64_t)SECOND, 480) == 480000);
        CHECK(gap_all(&g, start + 7201 * (uint64_t)SECOND) == 7200 * 48000u - 6 * 480 - 480000 - 960 && !aaud__gap_packet(&g, g.end_ns + FAR[turn], 480));
        /* the same without a packet, and a computer that slept for a day: from there it goes on */
        CHECK(!aaud__gap_idle(&g, g.end_ns + FAR[turn]) && aaud__gap_idle(&g, g.end_ns + g.hold_ns + SECOND) == 48000);
        CHECK(!aaud__gap_idle(&g, start) && !aaud__gap_idle(&g, start + 100000 * (uint64_t)SECOND) && aaud__gap_idle(&g, start + 100001 * (uint64_t)SECOND) == 48000);
    }
}

/* ---------------------------------------------------------------- stream: the null device, step by step */

typedef struct log {
    aaud_stream *s;
    int rate_ok, calls, frames, most, loud, events[8], codes[8], event_count, forbidden, misuse;
    float value;
} log_;

static void on_data(void *user, void *pcm, uint32_t frames) {
    log_ *l = (log_ *)user;
    float *x = (float *)pcm;
    uint32_t i;
    AAUD_ADD(&l->calls, 1);
    AAUD_ADD(&l->frames, (int)frames);
    if ((int)frames > AAUD_LOAD(&l->most)) AAUD_STORE(&l->most, (int)frames);
    for (i = 0; i < 2 * frames; i++) {
        if (x[i] != 0) AAUD_ADD(&l->loud, 1);
        x[i] = l->value;
    }
    if (l->misuse && l->s)
        AAUD_STORE(&l->forbidden, (aaud_stop(l->s) == AAUD_ERR_STATE) + (aaud_start(l->s) == AAUD_ERR_STATE) + (aaud_close(l->s) == AAUD_ERR_STATE) + (aaud_flush(l->s) == AAUD_ERR_STATE) +
                                      (aaud_null_pump(l->s, 1) != AAUD_OK) + (aaud_null_inject_disconnect(l->s) != AAUD_OK));
}
static void on_event(void *user, int evt, int rc) {
    log_ *l = (log_ *)user;
    int n = AAUD_LOAD(&l->event_count);
    if (n < 8) {
        l->events[n] = evt;
        l->codes[n] = rc;
    }
    if (l->misuse && l->s) l->forbidden += aaud_stop(l->s) == AAUD_ERR_STATE;
    AAUD_STORE(&l->event_count, n + 1);
}

static aaud_cfg null_cfg(int dir) {
    aaud_cfg c;
    aaud_cfg_init(&c);
    c.backend = AAUD_BACKEND_NULL;
    c.dir = dir;
    c.flags = AAUD_F_MANUAL_PUMP;
    return c;
}

static void test_open(void) {
    aaud_cfg c, d;
    aaud_stream *s = (aaud_stream *)&checks;
    aaud_device_info info[3];
    char id[300];
    size_t n = 9;
    int dir;
    aaud_cfg_init(&c);
    aaud_cfg_init(0);
    CHECK(c.rate == 48000 && c.channels == 2 && c.fmt == AAUD_FMT_F32 && c.period_frames == 480 && c.buffer_frames == 1920 && c.dir == AAUD_PLAY && !c.flags && !c.device_id && !c.backend);
    CHECK(aaud_open(0, &s) == AAUD_ERR_ARG && !s && aaud_open(&c, 0) == AAUD_ERR_ARG);
    d = null_cfg(AAUD_PLAY);
#define REFUSED(change) (c = d, change, aaud_open(&c, &s) == AAUD_ERR_ARG && !s)
    CHECK(REFUSED(c.dir = 3) && REFUSED(c.dir = -1) && REFUSED(c.backend = 5) && REFUSED(c.backend = -1) && REFUSED(c.fmt = 5) && REFUSED(c.fmt = -1));
    CHECK(REFUSED(c.rate = 7999) && REFUSED(c.rate = 384001) && REFUSED(c.channels = 0) && REFUSED(c.channels = 9) && REFUSED(c.flags = 1u << 4));
    CHECK(REFUSED(c.period_frames = 15) && REFUSED(c.period_frames = 65537) && REFUSED(c.buffer_frames = 479) && REFUSED(c.buffer_frames = AAUD_MAX_RING_FRAMES + 1));
    CHECK(REFUSED(c.backend = AAUD_BACKEND_AUTO)); /* only the null device can be pumped */
    CHECK(!aaud_open(&d, &s));
    d.null_source = s;
    CHECK(aaud_open(&d, &s) == AAUD_ERR_ARG);
    CHECK(!aaud_close(d.null_source));
    d.null_source = 0;
    c = d;
    c.flags = 0;
    c.backend = AAUD_BACKEND_COREAUDIO;
#ifndef __APPLE__
    CHECK(aaud_open(&c, &s) == AAUD_ERR_UNSUPPORTED && aaud_devices(0, AAUD_BACKEND_COREAUDIO, 0, 0, &n) == AAUD_ERR_UNSUPPORTED && !n);
#endif
    c = d;
    c.device_id = "no such thing";
    CHECK(aaud_open(&c, &s) == AAUD_ERR_NO_DEVICE && !s);
    memset(id, 'x', sizeof id);
    id[299] = 0;
    c.device_id = id;
    CHECK(aaud_open(&c, &s) == AAUD_ERR_NO_DEVICE && !s);
    for (dir = 0; dir < 3; dir++) {
        CHECK(!aaud_devices(dir, AAUD_BACKEND_NULL, 0, 0, &n) && n == 2);
        CHECK(!aaud_devices(dir, AAUD_BACKEND_NULL, info, 3, &n) && n == 2 && !strcmp(info[0].id, "null") && !strcmp(info[1].id, "null:44100") && info[1].rate == 44100);
        CHECK(info[0].is_default && !info[1].is_default && info[0].dir == dir && info[0].backend == AAUD_BACKEND_NULL && info[0].name[0] == 'V');
        CHECK(aaud_devices(dir, AAUD_BACKEND_NULL, info, 1, &n) == AAUD_ERR_OVERFLOW && n == 1);
    }
    CHECK(aaud_devices(3, 1, 0, 0, &n) == AAUD_ERR_ARG && aaud_devices(-1, 1, 0, 0, &n) == AAUD_ERR_ARG && aaud_devices(0, 9, 0, 0, &n) == AAUD_ERR_ARG && aaud_devices(0, 1, 0, 0, 0) == AAUD_ERR_ARG);
}

/* what is played comes out of the loopback, bit for bit, in every format */
static void test_loopback(void) {
    static uint8_t sent[4800 * 8 * 4], back[4800 * 8 * 4];
    static const uint32_t PERIOD[3] = {16, 480, 1000};
    int fmt;
    uint32_t ch, i;
    for (i = 0; i < sizeof sent; i++) sent[i] = (uint8_t)(i % 4 == 3 ? 0x3e : rnd()); /* as floats: all good ones */
    for (fmt = 0; fmt < 5; fmt++) {
        for (ch = 1; ch <= 8; ch += 1 + ch / 3) {
            aaud_cfg c = null_cfg(AAUD_PLAY);
            aaud_stream *out = 0, *in = 0, *third = 0;
            uint32_t n = 0, put = 0, got = 0, bytes = ch * aaud_fmt_bytes(fmt);
            c.fmt = fmt;
            c.channels = ch;
            c.period_frames = PERIOD[(fmt + (int)ch) % 3];
            CHECK(!aaud_open(&c, &out));
            c.dir = AAUD_LOOPBACK;
            c.null_source = out;
            c.buffer_frames = 4800;
            CHECK(!aaud_open(&c, &in) && aaud_open(&c, &third) == AAUD_ERR_BUSY && !third);
            CHECK(!aaud_start(out) && !aaud_start(in));
            while (got < 4800) {
                uint32_t step = rnd() % 700;
                if (put < 4800) CHECK(!aaud_write(out, sent + put * bytes, 4800 - put, &n) && (put += n) <= 4800);
                if (step > put - got) step = put - got;
                CHECK(!aaud_null_pump(out, step) && !aaud_null_pump(in, step));
                CHECK(!aaud_read(in, back + got * bytes, 4800 - got, &n) && n == step);
                got += n;
            }
            CHECK(!memcmp(sent, back, 4800 * bytes));
            /* whichever is closed first */
            CHECK(!aaud_close(ch % 2 ? out : in));
            if (ch % 2) CHECK(!aaud_null_pump(in, 100) && !aaud_avail(in));
            else CHECK(!aaud_null_pump(out, 100));
            CHECK(!aaud_close(ch % 2 ? in : out));
        }
    }
}

/* through a device of 44100 Hz, s16, stereo, and back: the same sine */
static void test_bridge(void) {
    enum { N = 24000 };
    static const uint32_t RATE[] = {48000, 8000, 96000, 44100};
    float *x = (float *)need(N * 3 * sizeof(float)), *want = (float *)need(N * sizeof(float));
    size_t r;
    for (r = 0; r < 4; r++) {
        aaud_cfg c = null_cfg(AAUD_PLAY);
        aaud_stream *out = 0, *in = 0;
        aaud_clock_info k;
        uint32_t n = 0, put = 0, got = 0, i, lag;
        double sum = 0;
        c.device_id = "null:44100";
        c.rate = RATE[r];
        c.channels = 3;
        c.buffer_frames = 4096;
        CHECK(!aaud_open(&c, &out));
        c.dir = AAUD_LOOPBACK;
        c.device_id = 0;
        c.null_source = out;
        c.channels = 1;
        CHECK(!aaud_open(&c, &in) && !aaud_start(out) && !aaud_start(in));
        aaud_tone_gen(x, 3, N, RATE[r], 500, 0.5f, 0);
        for (i = 0; i < N; i++) x[3 * i + 2] = 0; /* the centre is silent: left and right alone, which 3 to 2 makes smaller */
        while (put < N) {
            CHECK(!aaud_write(out, x + 3 * put, N - put, &n));
            put += n;
            CHECK(!aaud_null_pump(out, 441) && !aaud_null_pump(in, 441) && !aaud_read(in, want + got, N - got, &n));
            got += n;
        }
        CHECK(!aaud_clock(out, &k) && k.sample_rate == RATE[r] && k.hw_frames <= k.frames_transferred && k.latency_frames == k.frames_transferred - k.hw_frames && k.latency_frames < 1000);
        CHECK(!k.xruns && got > N / 2 && got < N);
        /* no delay is added: frame i in is frame i out */
        aaud_tone_gen(x, 1, got, RATE[r], 500, 0.5f * 0.5857864f, 0);
        lag = RATE[r] / 100;
        for (i = lag; i < got; i++) sum += (x[i] - want[i]) * (double)(x[i] - want[i]);
        if (!CHECK(aaud__sqrt(sum / got) < 0.0005)) printf("%u Hz: %g\n", (unsigned)RATE[r], aaud__sqrt(sum / got));
        CHECK(!aaud_close(in) && !aaud_close(out));
    }
    free(x);
    free(want);
}

/* the bus counts in the device's frames, and holds all that the player's buffer does, also when the listener comes later */
static void test_long_buffer(void) {
    enum { MOST = 1 << 17 };
    static const uint32_t RATE[] = {8000, 11025, 44100, 384000};
    float *x = (float *)need(MOST * sizeof(float));
    size_t r;
    for (r = 0; r < sizeof RATE / sizeof *RATE; r++) {
        aaud_cfg c = null_cfg(AAUD_PLAY);
        aaud_stream *out = 0, *in = 0;
        aaud_clock_info k;
        uint32_t n = 0, got = 0;
        c.device_id = "null:44100";
        c.rate = RATE[r];
        c.channels = 1;
        c.period_frames = 20000;
        c.buffer_frames = 40000; /* the ring has room for 65536 */
        CHECK(!aaud_open(&c, &out));
        c.dir = AAUD_LOOPBACK;
        c.null_source = out;
        c.period_frames = 480;
        c.buffer_frames = MOST;
        CHECK(!aaud_open(&c, &in) && !aaud_start(out) && !aaud_start(in));
        aaud_tone_gen(x, 1, 65536, c.rate, 440.0f, 0.5f, 0);
        CHECK(!aaud_write(out, x, 65536, &n) && n == 65536 && !aaud_flush(out));
        CHECK(!aaud_null_pump(in, (uint32_t)aaud__scale(65536 + 1000, 44100, c.rate)) && !aaud_read(in, x, MOST, &got) && !aaud_clock(in, &k));
        if (!CHECK(got >= 65536 && !k.xruns)) printf("%u Hz: %u frames\n", (unsigned)c.rate, (unsigned)got);
        CHECK(!aaud_close(in) && !aaud_close(out));
    }
    free(x);
}

static void test_states(void) {
    aaud_cfg c = null_cfg(AAUD_PLAY);
    aaud_stream *s = 0;
    aaud_clock_info k;
    float x[2 * 1920] = {0}, y[2 * 1920];
    uint32_t n = 9, i;
    CHECK(!aaud_open(&c, &s) && !aaud_clock(s, &k) && k.state == AAUD_STATE_STOPPED && k.backend == AAUD_BACKEND_NULL && !k.frames_transferred);
    CHECK(aaud_avail(s) == 2048 && aaud_null_pump(s, 1) == AAUD_ERR_STATE && aaud_null_inject_disconnect(s) == AAUD_ERR_STATE && !aaud_stop(s) && !aaud_flush(s));
    CHECK(aaud_read(s, x, 1, &n) == AAUD_ERR_STATE && !n && aaud_write(s, 0, 1, &n) == AAUD_ERR_ARG && aaud_write(s, x, 1, 0) == AAUD_ERR_ARG && !aaud_write(s, 0, 0, &n));
    CHECK(!aaud_write(s, x, 1920, &n) && n == 1920 && aaud_avail(s) == 128 && aaud_flush(s) == AAUD_ERR_STATE); /* it would never end */
    CHECK(!aaud_start(s) && aaud_start(s) == AAUD_ERR_STATE && !aaud_clock(s, &k) && k.state == AAUD_STATE_RUNNING);
    CHECK(!aaud_null_pump(s, 1000) && aaud_avail(s) == 1128 && !aaud_clock(s, &k) && k.frames_transferred == 1000 && k.hw_frames == 1000 && k.monotonic_ns == 20833333 && !k.xruns);
    CHECK(!aaud_flush(s) && !aaud_clock(s, &k) && k.frames_transferred >= 1920 && !k.xruns && aaud_avail(s) == 2048);
    CHECK(!aaud_null_pump(s, 4800) && !aaud_clock(s, &k) && !k.xruns); /* all was said, and flushed: silence is no accident */
    CHECK(!aaud_write(s, x, 480, &n) && !aaud_null_pump(s, 4800) && !aaud_clock(s, &k) && k.xruns == 1); /* one, however long it lasts */
    CHECK(!aaud_write(s, x, 480, &n) && !aaud_null_pump(s, 960) && !aaud_clock(s, &k) && k.xruns == 2);
    CHECK(!aaud_write(s, x, 480, &n) && !aaud_stop(s) && aaud_avail(s) == 2048 && !aaud_stop(s)); /* what was not played is gone */
    CHECK(!aaud_start(s) && !aaud_clock(s, &k) && !k.frames_transferred && !k.xruns && !aaud_null_pump(s, 1) && !aaud_close(s));
    /* a microphone: 440 Hz; what is not read is lost and counted */
    c = null_cfg(AAUD_CAPTURE);
    CHECK(!aaud_open(&c, &s) && !aaud_start(s) && !aaud_null_pump(s, 1920) && aaud_avail(s) == 1920 && !aaud_read(s, x, 1920, &n) && n == 1920);
    CHECK(!aaud_tone_gen(y, 2, 1920, 48000, 440, 0.25f, 0) && !memcmp(x, y, sizeof x));
    CHECK(aaud_write(s, x, 1, &n) == AAUD_ERR_STATE && !aaud_null_pump(s, 4000) && !aaud_clock(s, &k) && k.xruns == 1 && aaud_avail(s) == 2048);
    CHECK(!aaud_flush(s) && !aaud_avail(s) && !aaud_null_pump(s, 10) && aaud_avail(s) == 10 && !aaud_stop(s) && aaud_avail(s) == 10); /* what has arrived can still be read */
    CHECK(!aaud_read(s, x, 100, &n) && n == 10 && !aaud_read(s, x, 100, &n) && !n && !aaud_close(s));
    /* silence for a night of sleep does not hold up aaud_stop */
    CHECK(!aaud_open(&c, &s) && !aaud_start(s));
    AAUD_STORE(&s->quit, 1);
    aaud__capture(s, 0, UINT32_MAX);
    CHECK(!s->moved && !aaud_close(s));
    /* a loopback that nobody plays to: nothing, or silence */
    for (i = 0; i < 2; i++) {
        c = null_cfg(AAUD_LOOPBACK);
        c.fmt = AAUD_FMT_U8;
        if (i) c.flags |= AAUD_F_LOOPBACK_SILENCE;
        CHECK(!aaud_open(&c, &s) && !aaud_start(s) && !aaud_null_pump(s, 1000) && aaud_avail(s) == i * 1000);
        CHECK(!aaud_read(s, x, 1000, &n) && n == i * 1000);
        EACH(b, 2 * n, ((uint8_t *)x)[b] == 0x80);
        CHECK(!aaud_close(s));
    }
    CHECK(aaud_stop(0) == AAUD_ERR_ARG && aaud_start(0) == AAUD_ERR_ARG && !aaud_close(0) && aaud_flush(0) == AAUD_ERR_ARG && aaud_clock(0, &k) == AAUD_ERR_ARG && !aaud_avail(0));
    CHECK(aaud_write(0, x, 1, &n) == AAUD_ERR_ARG && aaud_read(0, x, 1, &n) == AAUD_ERR_ARG && aaud_null_pump(0, 1) == AAUD_ERR_ARG && aaud_null_inject_disconnect(0) == AAUD_ERR_ARG);
}

static void test_callbacks(void) {
    aaud_cfg c = null_cfg(AAUD_PLAY);
    log_ l;
    aaud_stream *in = 0;
    float x[2 * 480];
    uint32_t n = 0;
    memset(&l, 0, sizeof l);
    c.on_data = on_data;
    c.on_event = on_event;
    c.user = &l;
    c.flags |= AAUD_F_AUTO_RECOVER;
    l.value = 0.25f;
    l.misuse = 1;
    CHECK(!aaud_open(&c, &l.s) && !aaud_start(l.s));
    CHECK(aaud_write(l.s, x, 1, &n) == AAUD_ERR_STATE && !aaud_avail(l.s) && aaud_flush(l.s) == AAUD_ERR_STATE);
    c.dir = AAUD_LOOPBACK;
    c.null_source = l.s;
    c.on_data = 0;
    c.on_event = 0;
    CHECK(!aaud_open(&c, &in) && !aaud_start(in));
    CHECK(!aaud_null_pump(l.s, 1000) && l.calls == 3 && l.frames == 1000 && l.most == 480 && !l.loud); /* the buffer comes silent */
    CHECK(l.forbidden == 6 && !aaud_null_pump(in, 480) && !aaud_read(in, x, 480, &n) && n == 480);
    EACH(k, 960, x[k] == 0.25f);
    l.forbidden = 0;
    CHECK(!aaud_null_inject_disconnect(l.s) && l.event_count == 1 && l.events[0] == AAUD_EVT_DISCONNECTED && l.codes[0] == AAUD_ERR_DISCONNECTED && l.forbidden == 1);
    CHECK(!aaud_null_pump(l.s, 480) && l.event_count == 2 && l.events[1] == AAUD_EVT_RECOVERED && !l.codes[1] && l.frames == 1480);
    CHECK(!aaud_close(l.s) && !aaud_close(in));
    memset(&l, 0, sizeof l); /* recording into a callback, through the conversion */
    c = null_cfg(AAUD_CAPTURE);
    c.device_id = "null:44100";
    c.on_data = on_data;
    c.user = &l;
    CHECK(!aaud_open(&c, &l.s) && !aaud_start(l.s) && !aaud_null_pump(l.s, 44100) && l.frames > 47900 && l.frames <= 48000 && l.most <= 480 && l.loud > 90000 && !aaud_close(l.s));
}

static void test_disconnect(void) {
    aaud_cfg c = null_cfg(AAUD_CAPTURE);
    aaud_stream *s = 0;
    aaud_clock_info k;
    float x[2 * 480];
    uint32_t n = 0;
    CHECK(!aaud_open(&c, &s) && !aaud_start(s) && !aaud_null_pump(s, 100) && !aaud_null_inject_disconnect(s) && !aaud_clock(s, &k) && k.state == AAUD_STATE_DISCONNECTED);
    CHECK(aaud_null_pump(s, 1) == AAUD_ERR_DISCONNECTED && aaud_null_inject_disconnect(s) == AAUD_ERR_STATE);
    CHECK(!aaud_read(s, x, 480, &n) && n == 100 && aaud_read(s, x, 480, &n) == AAUD_ERR_DISCONNECTED && !n && !aaud_read(s, x, 0, &n));
    CHECK(!aaud_start(s) && !aaud_null_pump(s, 5) && !aaud_read(s, x, 480, &n) && n == 5 && !aaud_close(s)); /* a new start opens again */
    c = null_cfg(AAUD_PLAY);
    CHECK(!aaud_open(&c, &s) && !aaud_start(s) && !aaud_write(s, x, 480, &n) && !aaud_null_inject_disconnect(s) && aaud_write(s, x, 1, &n) == AAUD_ERR_DISCONNECTED && !n);
    CHECK(aaud_flush(s) == AAUD_ERR_DISCONNECTED && !aaud_stop(s) && !aaud_write(s, x, 1, &n) && n == 1 && !aaud_close(s));
    c.flags |= AAUD_F_AUTO_RECOVER;
    CHECK(!aaud_open(&c, &s) && !aaud_start(s) && !aaud_null_inject_disconnect(s) && !aaud_write(s, x, 480, &n) && n == 480 && !aaud_clock(s, &k) && k.state == AAUD_STATE_DISCONNECTED);
    CHECK(!aaud_flush(s) && !aaud_clock(s, &k) && k.state == AAUD_STATE_RUNNING && k.hw_frames >= 480 && !aaud_close(s));
}

static void group_stream(void) {
    test_open();
    test_loopback();
    test_bridge();
    test_long_buffer();
    test_states();
    test_callbacks();
    test_disconnect();
}

/* ---------------------------------------------------------------- live: the null device in real time, on its thread */

static int soon(const int *value, int least) { /* within ten seconds, also on a computer that is busy */
    int i;
    for (i = 0; i < 10000 && AAUD_LOAD(value) < least; i++) aaud__sleep_ms(1);
    return AAUD_LOAD(value) >= least;
}

typedef struct watch {
    const aaud_stream *s;
    int quit, looks, wrong;
} watch;

static void watch_clock(void *arg) { /* a third thread looks at the clock all the time */
    watch *w = (watch *)arg;
    aaud_clock_info a, b;
    memset(&a, 0, sizeof a);
    while (!AAUD_LOAD(&w->quit)) {
        aaud_clock(w->s, &b);
        w->wrong += b.frames_transferred < a.frames_transferred || b.hw_frames < a.hw_frames || b.monotonic_ns < a.monotonic_ns || b.hw_frames > b.frames_transferred;
        w->wrong += aaud_avail(w->s) > 65536;
        a = b;
        w->looks++;
        if (w->looks % 64 == 0) aaud__sleep_ms(1);
    }
}

static void test_live_play(void) {
    enum { N = 9600 };
    aaud_cfg c = null_cfg(AAUD_PLAY);
    aaud_stream *out = 0, *in = 0;
    aaud__thread t;
    watch w;
    aaud_clock_info k;
    int16_t *x = (int16_t *)need(N * 4), *y = (int16_t *)need(N * 4);
    uint32_t n = 0, got = 0, i, off;
    uint64_t t0;
    for (i = 0; i < 2 * N; i++) x[i] = (int16_t)(rnd() | 1);
    c.flags = 0;
    c.fmt = AAUD_FMT_S16;
    c.buffer_frames = 16384;
    CHECK(!aaud_open(&c, &out));
    c.dir = AAUD_LOOPBACK;
    c.null_source = out;
    c.buffer_frames = 65536;
    CHECK(!aaud_open(&c, &in) && !aaud_start(in) && !aaud_write(out, x, N, &n) && n == N);
    memset(&w, 0, sizeof w);
    w.s = out;
    t0 = aaud__now_ns();
    CHECK(!aaud_start(out) && aaud_null_pump(out, 1) == AAUD_ERR_STATE && !aaud__thread_start(&t, watch_clock, &w));
    CHECK(!aaud_flush(out) && aaud__now_ns() - t0 >= 190000000u); /* 200 ms of sound take 200 ms */
    CHECK(!aaud_clock(out, &k) && k.hw_frames >= N && !k.xruns && k.state == AAUD_STATE_RUNNING && k.monotonic_ns >= t0);
    for (i = 0; i < 5000 && got < N; i++) {
        CHECK(!aaud_read(in, y + 2 * got, N - got, &n));
        got += n;
        aaud__sleep_ms(1);
    }
    for (off = 0; off < got && !y[2 * off]; off++) {}
    CHECK(got == N && !off && !memcmp(x, y, N * 4));
    AAUD_STORE(&w.quit, 1);
    aaud__thread_join(&t);
    CHECK(w.looks > 10 && !w.wrong && !aaud_stop(out) && !aaud_start(out) && !aaud_close(out) && !aaud_close(in));
    free(x);
    free(y);
}

/* pauses are as long as they are, and stopping does not wait for anything */
static void test_live_silence(void) {
    aaud_cfg c = null_cfg(AAUD_LOOPBACK);
    aaud_stream *s = 0;
    uint64_t t0, ms;
    uint32_t n;
    c.flags = AAUD_F_LOOPBACK_SILENCE;
    c.buffer_frames = 1 << 20;
    c.period_frames = 240;
    CHECK(!aaud_open(&c, &s));
    t0 = aaud__now_ns();
    CHECK(!aaud_start(s));
    aaud__sleep_ms(250);
    n = aaud_avail(s);
    ms = (aaud__now_ns() - t0) / 1000000;
    CHECK(n <= ms * 48 + 48 && n + 2400 + 48 * 100 >= ms * 48); /* 20 ms are held back; the rest is for a busy computer */
    CHECK(!aaud_close(s));
}

/* how often music begins, after 20 ms of silence or more */
static int pieces_in(const float *x, uint32_t n, uint32_t rate) {
    uint32_t i, quiet = rate;
    int pieces = 0;
    for (i = 0; i < n; i++) {
        if (x[i] > 0.002f || x[i] < -0.002f) {
            pieces += quiet >= rate / 50;
            quiet = 0;
        } else {
            quiet++;
        }
    }
    return pieces;
}

/* A device with a rate of its own: a period is as long there as in the stream, and a long one hides no pause. First pumped by
 * hand, at the highest rate: that asks nothing of the computer. Then live, for only the thread of the device knows periods and
 * what to hold back, at a rate that a thread sanitizer on a shared computer keeps up with. A period of 160 ms hides pauses up
 * to 120 ms; counted in frames of the wrong rate it would hide those up to 261 ms. The music fits into one period, so a thread
 * that is late does not tear it. A computer that is busy may need another try. */
static void test_live_other_rate(void) {
    enum { PERIOD = 15360, TENTH = 38400, MUSIC = 14400, MOST = 524288 };
    aaud_cfg c = null_cfg(AAUD_PLAY);
    aaud_stream *in = 0, *out = 0;
    float *x = (float *)need(MOST * sizeof(float));
    double phase = 0;
    uint64_t t0, end = 0;
    uint32_t n;
    int turn, part, pieces = 0;
    c.device_id = "null:44100";
    c.rate = 384000;
    c.channels = 1;
    c.period_frames = PERIOD;
    c.buffer_frames = MOST;
    CHECK(!aaud_open(&c, &out));
    c.dir = AAUD_LOOPBACK;
    c.flags |= AAUD_F_LOOPBACK_SILENCE;
    c.null_source = out;
    CHECK(!aaud_open(&c, &in) && !aaud_start(in));
    for (part = 0; part < 2; part++) { /* 100 ms of music, 200 ms without */
        aaud_tone_gen(x, 1, TENTH, c.rate, 440.0f, 0.4f, &phase);
        CHECK(!aaud_write(out, x, TENTH, &n) && n == TENTH && !aaud_start(out) && !aaud_null_pump(out, 4410) && !aaud_stop(out) && !aaud_null_pump(in, 3 * 4410));
    }
    CHECK(!aaud_read(in, x, MOST, &n) && n <= 6 * TENTH && n + 1000 >= 6 * TENTH && pieces_in(x, n, c.rate) == 2 && !aaud_close(in) && !aaud_close(out));
    c.rate = 96000;
    c.dir = AAUD_CAPTURE;
    c.flags = 0;
    c.null_source = 0;
    for (turn = 0, n = MOST; turn < 3 && n > 2 * PERIOD; turn++) {
        CHECK(!aaud_open(&c, &in) && !aaud_start(in));
        for (part = 0; part < 5000 && !(n = aaud_avail(in)); part++) aaud__sleep_ms(1);
        CHECK(!aaud_close(in));
    }
    CHECK(n && n <= 2 * PERIOD);
    for (turn = 0; turn < 3 && pieces != 2; turn++) {
        c.dir = AAUD_PLAY;
        c.flags = 0;
        c.null_source = 0;
        CHECK(!aaud_open(&c, &out));
        c.dir = AAUD_LOOPBACK;
        c.flags = AAUD_F_LOOPBACK_SILENCE;
        c.null_source = out;
        t0 = aaud__now_ns();
        CHECK(!aaud_open(&c, &in) && !aaud_start(in));
        for (part = 0; part < 2; part++) {
            aaud_tone_gen(x, 1, MUSIC, c.rate, 440.0f, 0.4f, &phase);
            CHECK(!aaud_write(out, x, MUSIC, &n) && n == MUSIC && !aaud_start(out) && !aaud_flush(out) && !aaud_stop(out));
            end = aaud__now_ns() - t0;
            aaud__sleep_ms(200);
        }
        for (part = 0; part < 5000 && aaud_avail(in) < aaud__scale(end, c.rate, 1000000000u); part++) aaud__sleep_ms(1); /* the listener may be late */
        CHECK(!aaud_stop(in) && !aaud_read(in, x, MOST, &n) && !aaud_close(in) && !aaud_close(out));
        pieces = pieces_in(x, n, c.rate);
    }
    if (!CHECK(pieces == 2)) printf("%d pieces in %u frames\n", pieces, (unsigned)n);
    free(x);
}

static void test_live_events(int recover) {
    aaud_cfg c = null_cfg(AAUD_PLAY);
    log_ l;
    aaud_clock_info k;
    int before;
    memset(&l, 0, sizeof l);
    c.flags = recover ? AAUD_F_AUTO_RECOVER : 0;
    c.on_data = on_data;
    c.on_event = on_event;
    c.user = &l;
    c.device_id = recover ? "null:44100" : 0;
    CHECK(!aaud_open(&c, &l.s) && !aaud_start(l.s) && soon(&l.calls, 3) && !aaud_null_inject_disconnect(l.s) && soon(&l.event_count, 1));
    CHECK(l.events[0] == AAUD_EVT_DISCONNECTED);
    if (recover) {
        CHECK(soon(&l.event_count, 2) && l.events[1] == AAUD_EVT_RECOVERED);
        before = AAUD_LOAD(&l.calls);
        CHECK(soon(&l.calls, before + 3) && !aaud_clock(l.s, &k) && k.state == AAUD_STATE_RUNNING);
        CHECK(!aaud_null_inject_disconnect(l.s) && soon(&l.event_count, 3) && !aaud_stop(l.s)); /* stopped while it is away */
    } else {
        CHECK(!aaud_clock(l.s, &k) && k.state == AAUD_STATE_DISCONNECTED && !aaud_start(l.s));
        before = AAUD_LOAD(&l.calls);
        CHECK(soon(&l.calls, before + 2));
    }
    CHECK(!aaud_close(l.s));
}

/* the samples' thread writes or reads all the time, and does not know when another one starts, stops and flushes */
typedef struct rival {
    aaud_stream *s;
    float *pcm;
    int play, hold, quit;
    uint32_t laps;
} rival;
enum { ROOM = 8192, PART = ROOM / 4 };

static void samples(void *arg) {
    rival *r = (rival *)arg;
    uint32_t n;
    while (!AAUD_LOAD(&r->quit)) {
        if (AAUD_LOAD(&r->hold)) aaud__sleep_ms(0);
        else if (r->play) aaud_write(r->s, r->pcm, PART, &n);
        else aaud_read(r->s, r->pcm, PART, &n);
        AAUD_ADD(&r->laps, 1u);
    }
}

/* until what the other thread was doing is done; how often there was something to read */
static uint32_t lap(rival *r) {
    uint32_t from = AAUD_LOAD(&r->laps), looks = 0, some = 0;
    do {
        some += aaud_avail(r->s) != 0;
        if (++looks % 256 == 0) aaud__sleep_ms(0);
    } while (AAUD_LOAD(&r->laps) - from < 2);
    return some;
}

static void test_live_rivals(int dir) {
    aaud_cfg c = null_cfg(dir);
    aaud__thread t;
    rival r;
    uint32_t n, turn, wrong = 0;
    memset(&r, 0, sizeof r);
    c.flags |= AAUD_F_LOOPBACK_SILENCE;
    c.channels = 8;
    c.period_frames = PART;
    c.buffer_frames = ROOM;
    r.play = dir == AAUD_PLAY;
    r.pcm = (float *)need(PART * 8 * sizeof(float));
    CHECK(!aaud_open(&c, &r.s) && !aaud__thread_start(&t, samples, &r));
    for (turn = 0; turn < 400; turn++) {
        wrong += aaud_start(r.s) != 0;
        n = lap(&r);
        if (!r.play) wrong += n != 0; /* nothing was recorded since: there is nothing */
        wrong += aaud_null_pump(r.s, ROOM) != 0;
        if (!r.play) {
            wrong += aaud_flush(r.s) || lap(&r);
            wrong += aaud_null_pump(r.s, ROOM) || aaud_flush(r.s) || aaud_null_pump(r.s, ROOM);
        } else {
            wrong += aaud_stop(r.s) != 0;
            AAUD_STORE(&r.hold, 1);
            lap(&r);
            wrong += aaud_start(r.s) || aaud_null_pump(r.s, ROOM) || aaud_avail(r.s) != ROOM; /* there was no more than fits */
            AAUD_STORE(&r.hold, 0);
        }
        wrong += aaud_stop(r.s) != 0;
    }
    if (!CHECK(!wrong)) printf("direction %d: %u times\n", dir, (unsigned)wrong);
    AAUD_STORE(&r.quit, 1);
    aaud__thread_join(&t);
    CHECK(!aaud_close(r.s));
    free(r.pcm);
}

static void many(void *arg) { /* streams of its own, next to those of other threads */
    int i, dir = *(int *)arg % 3;
    for (i = 0; i < 6; i++) {
        aaud_cfg c = null_cfg(dir);
        aaud_stream *s = 0;
        float x[2 * 480] = {0};
        uint32_t n;
        c.flags = AAUD_F_LOOPBACK_SILENCE;
        c.device_id = i % 2 ? "null:44100" : "null";
        CHECK(!aaud_open(&c, &s) && !aaud_start(s));
        aaud__sleep_ms((uint32_t)i * 5);
        if (dir == AAUD_PLAY) CHECK(!aaud_write(s, x, 480, &n) && (i % 2 || !aaud_flush(s)));
        else CHECK(!aaud_read(s, x, 480, &n));
        CHECK(!aaud_close(s));
    }
}

static void group_live(void) {
    aaud__thread t[6];
    int id[6], i;
    test_live_play();
    test_live_silence();
    test_live_other_rate();
    test_live_events(0);
    test_live_events(1);
    test_live_rivals(AAUD_PLAY);
    test_live_rivals(AAUD_LOOPBACK);
    for (i = 0; i < 6; i++) {
        id[i] = i;
        CHECK(!aaud__thread_start(t + i, many, id + i));
    }
    for (i = 0; i < 6; i++) aaud__thread_join(t + i);
}

#ifdef AAUD_TEST_SYSTEM
/* ---------------------------------------------------------------- system: aaud_win.c or aaud_linux.c on fake_system.c */

static aaud_cfg auto_cfg(int dir) {
    aaud_cfg c;
    aaud_cfg_init(&c);
    c.dir = dir;
    c.buffer_frames = 9600;
    return c;
}

static void test_system_devices(void) {
    aaud_device_info info[8];
    aaud_stream *s = 0;
    size_t n = 0, i;
    int dir, firsts;
    fake_reset(FAKE_NICE);
    for (dir = 0; dir < 3; dir++) {
        CHECK(!aaud_devices(dir, AAUD_BACKEND_AUTO, 0, 0, &n) && n >= 1 && n <= 2);
        CHECK(!aaud_devices(dir, AAUD_BACKEND_AUTO, info, 8, &n) && n <= 2);
        for (i = 0, firsts = 0; i < n; i++) {
            aaud_cfg c = auto_cfg(dir);
            firsts += info[i].is_default;
            CHECK(info[i].id[0] && info[i].name[0] && !strchr(info[i].name, '\n') && info[i].dir == dir && info[i].backend > AAUD_BACKEND_NULL);
            c.device_id = info[i].id;
            CHECK(!aaud_open(&c, &s) && !aaud_close(s));
        }
        CHECK(firsts == 1);
        if (n == 2) CHECK(aaud_devices(dir, AAUD_BACKEND_AUTO, info, 1, &n) == AAUD_ERR_OVERFLOW && n == 1);
        fake_mood(FAKE_EMPTY);
        CHECK(aaud_devices(dir, AAUD_BACKEND_AUTO, info, 8, &n) == AAUD_ERR_NO_DEVICE && !n);
        fake_mood(FAKE_MISSING);
        CHECK(aaud_devices(dir, AAUD_BACKEND_AUTO, info, 8, &n) == AAUD_ERR_NO_DEVICE && !n);
        fake_mood(FAKE_POOR);
        CHECK(aaud_devices(dir, AAUD_BACKEND_AUTO, info, 8, &n) < 0 && !n);
        fake_mood(FAKE_NICE);
    }
    CHECK(!fake_open());
}

static void test_system_refusals(void) {
    static const int MOOD[][2] = {{FAKE_ODD, AAUD_ERR_UNSUPPORTED}, {FAKE_BUSY, AAUD_ERR_BUSY}, {FAKE_EMPTY, AAUD_ERR_NO_DEVICE}, {FAKE_MISSING, AAUD_ERR_NO_DEVICE}, {FAKE_POOR, AAUD_ERR_NOMEM}};
    aaud_stream *s = (aaud_stream *)&checks;
    size_t i;
    int dir, rc;
    for (dir = 0; dir < 3; dir++) {
        aaud_cfg c = auto_cfg(dir);
        for (i = 0; i < 5; i++) {
            fake_reset(MOOD[i][0]);
            rc = aaud_open(&c, &s);
            if (!CHECK(!s && (rc == MOOD[i][1] || (dir == AAUD_LOOPBACK && rc < 0)))) printf("direction %d, mood %d: %d\n", dir, MOOD[i][0], rc);
            CHECK(!fake_open());
        }
        fake_reset(FAKE_NICE);
        c.device_id = "nobody";
        CHECK(aaud_open(&c, &s) == AAUD_ERR_NO_DEVICE && !s && !fake_open());
        c.device_id = "\xff\xfe";
        CHECK(aaud_open(&c, &s) == AAUD_ERR_NO_DEVICE && !s && !fake_open());
    }
}

/* everything that is written reaches the card, in the card's format when it takes no other */
static void test_system_play(int mood, uint32_t flags) {
    enum { N = 9600 };
    aaud_cfg c = auto_cfg(AAUD_PLAY);
    aaud_stream *s = 0;
    aaud_clock_info k;
    float *x = (float *)need(N * 2 * sizeof(float)), *y = (float *)need(N * 2 * 2 * sizeof(float));
    uint32_t n = 0, heard;
    double phase = 0;
    int i;
    fake_reset(mood);
    c.flags = flags;
    aaud_tone_gen(x, 2, N, 48000, 440, 0.5f, &phase);
    CHECK(!aaud_open(&c, &s) && !aaud_write(s, x, N, &n) && n == N && !aaud_start(s) && !aaud_flush(s) && !aaud_clock(s, &k));
    CHECK(k.hw_frames >= N && k.hw_frames <= k.frames_transferred && k.state == AAUD_STATE_RUNNING && k.backend > AAUD_BACKEND_NULL && k.monotonic_ns);
    CHECK(!aaud_stop(s));
    heard = fake_heard(0, y, N * 2);
    if (mood == FAKE_NICE) {
        CHECK(heard >= N && !memcmp(x, y, N * 2 * sizeof(float)));
    } else { /* 44100 Hz, s16 */
        aaud_tone_gen(x, 2, 8000, 44100, 440, 0.5f, 0);
        CHECK(heard >= 8820);
        EACH(a, 15000, a < 200 || close_to(x[a], y[a], 0.001));
    }
    for (i = 0; i < 3; i++) CHECK(!aaud_start(s) && (i || !aaud_write(s, x, 480, &n)) && !aaud_stop(s)); /* again and again */
    CHECK(!aaud_close(s) && !fake_open());
    free(x);
    free(y);
}

/* no frame is missing and none comes twice */
static void test_system_capture(int mood) {
    enum { N = 9600 };
    aaud_cfg c = auto_cfg(AAUD_CAPTURE);
    aaud_stream *s = 0;
    aaud_clock_info k;
    float *x = (float *)need(N * 2 * sizeof(float));
    uint32_t n, got = 0;
    int i;
    fake_reset(mood);
    CHECK(!aaud_open(&c, &s) && !aaud_start(s));
    for (i = 0; i < 10000 && got < N; i++) {
        CHECK(!aaud_read(s, x + 2 * got, N - got, &n));
        got += n;
        aaud__sleep_ms(1);
    }
    CHECK(got == N && !aaud_clock(s, &k) && k.frames_transferred >= N && k.hw_frames >= k.frames_transferred);
    if (mood == FAKE_NICE && !k.xruns) EACH(a, N, close_to(x[2 * a], (double)(a % 1000) / 2000, 1e-6) && x[2 * a] == x[2 * a + 1]);
    CHECK(!aaud_close(s) && !fake_open());
    free(x);
}

/* Music, pause, music, pause: with AAUD_F_LOOPBACK_SILENCE every sample is at its time. The music says when it was
 * played: frame k has k % 1000. 1 when all is as it should be; a computer that is busy may need another try. */
static int loopback_once(int silence, int last) {
    enum { MOST = 192000, PACKET = 480 };
    static const int PLAN[] = {50, 80, 70, 40, 60, 100, 40}; /* ms; the odd ones are music */
    aaud_cfg c = auto_cfg(AAUD_LOOPBACK);
    aaud_stream *s = 0;
    float *x = (float *)need(MOST * sizeof(float));
    uint32_t n, got, i, quiet = 0, least, before, after;
    int first = -1, worst = 0, turn, music = 0, good;
    uint64_t t0;
    fake_reset(FAKE_NICE);
    c.channels = 1;
    c.buffer_frames = MOST;
    c.flags = silence ? AAUD_F_LOOPBACK_SILENCE : 0;
    CHECK(!aaud_open(&c, &s));
    t0 = aaud__now_ns();
    CHECK(!aaud_start(s));
    for (turn = 0; turn < 7; turn++) {
        fake_play_music(turn % 2);
        if (turn % 2) music += PLAN[turn];
        aaud__sleep_ms((uint32_t)PLAN[turn]);
    }
    before = (uint32_t)((aaud__now_ns() - t0) / 1000000) * 48;
    least = silence ? before - 120 * 48 : (uint32_t)(music - 30) * 48; /* a packet less for each time that it began */
    for (i = 0; i < 2000 && aaud_avail(s) < least; i++) aaud__sleep_ms(1);
    CHECK(!aaud_read(s, x, MOST, &n));
    after = (uint32_t)((aaud__now_ns() - t0) / 1000000) * 48;
    got = n;
    for (i = 0; i < got; i++) {
        int at = (int)((double)x[i] * 2000 + 0.5), off;
        if (!at) {
            quiet++;
            continue;
        }
        off = (int)((at + 1000 - i % 1000) % 1000);
        if (first < 0) first = off;
        off = (off - first + 1500) % 1000 - 500;
        if (off < 0) off = -off;
        if (off > worst) worst = off;
    }
    good = got >= least && got <= after + PACKET;
    if (!silence) good = good && quiet <= got / PACKET + 1; /* the music itself is 0 once in 1000 frames */
#ifdef _WIN32
    else good = good && quiet > got / 4 && worst <= 2; /* the packets have times */
#else
    else good = good && quiet > got / 4 && worst <= 400; /* the time is when the thread came to look */
#endif
    if (!good && last) printf("%u frames of %u to %u, %u of them silent, %d beside their place\n", (unsigned)got, (unsigned)least, (unsigned)after, (unsigned)quiet, worst);
    CHECK(!aaud_close(s) && !fake_open());
    free(x);
    return good;
}

static void test_system_loopback(int silence) { CHECK(loopback_once(silence, 0) || loopback_once(silence, 0) || loopback_once(silence, 1)); }

/* a driver that gives times which cannot be, or frames that are not there: no hours of silence, and the clock does not go
 * there */
static void test_system_lies(int early) {
#ifdef _WIN32
    enum { S = 10000000 };
    static const uint64_t LIE[2][3] = {{3 * 3600 * (uint64_t)S, UINT64_MAX / 2, 0 - 3600 * (uint64_t)S},
                                       {0 - 31 * (uint64_t)S, 0 - 45 * (uint64_t)S, 0 - 80 * (uint64_t)S}}; /* before 0 */
#else
    static const uint64_t LIE[1][3] = {{500000000000000, INT64_MAX / 2, 1000000}};
#endif
    aaud_cfg c = auto_cfg(AAUD_LOOPBACK);
    aaud_stream *s = 0;
    aaud_clock_info k;
    uint64_t t0, t1;
    uint32_t n, turn, wrong = 0;
    fake_uptime(early ? 30000 : 0);
    fake_reset(FAKE_NICE);
    c.flags = AAUD_F_LOOPBACK_SILENCE;
    c.buffer_frames = 1 << 20;
    CHECK(!aaud_open(&c, &s));
    t0 = aaud__now_ns();
    CHECK(!aaud_start(s));
    for (turn = 0; turn < 3; turn++) {
        fake_play_music(0);
        aaud__sleep_ms(10);
        fake_lie(LIE[early][turn]); /* in the silence, and with the music */
        aaud__sleep_ms(150);
        fake_lie(LIE[early][turn]);
        fake_play_music(1);
        for (t1 = aaud__now_ns(); aaud__now_ns() - t1 < 40000000u;) { /* a clock that is wrong is so until the next packet */
            aaud_clock(s, &k);
            wrong += k.monotonic_ns + SECOND < t0 || k.monotonic_ns > aaud__now_ns() + SECOND;
        }
    }
    n = aaud_avail(s);
    /* without its time a packet is off by what the thread came late */
    CHECK(!wrong && n > 4800 && n <= (aaud__now_ns() - t0) / 1000000 * 48 + 4800);
    CHECK(!aaud_close(s) && !fake_open());
    fake_uptime(0);
}

/* the speakers are pulled out: the headphones play on */
static void test_system_lost(void) {
    aaud_cfg c = auto_cfg(AAUD_PLAY);
    log_ l;
    aaud_clock_info k;
    aaud_stream *s = 0;
    float x[2 * 480] = {0};
    uint32_t n;
    int i, rc;
    uint64_t t0;
    memset(&l, 0, sizeof l);
    fake_reset(FAKE_NICE);
    c.flags = AAUD_F_AUTO_RECOVER;
    c.on_data = on_data;
    c.on_event = on_event;
    c.user = &l;
    c.device_id = fake_id[0];
    l.value = 0.5f;
    CHECK(!aaud_open(&c, &l.s) && !aaud_start(l.s) && soon(&l.calls, 3));
    fake_unplug(0);
    CHECK(soon(&l.event_count, 2) && l.events[0] == AAUD_EVT_DISCONNECTED && l.codes[0] == AAUD_ERR_DISCONNECTED && l.events[1] == AAUD_EVT_RECOVERED && !l.codes[1]);
    i = AAUD_LOAD(&l.calls);
    CHECK(soon(&l.calls, i + 3) && fake_heard(1, x, 1) > 0 && x[0] == 0.5f && !aaud_clock(l.s, &k) && k.state == AAUD_STATE_RUNNING);
    fake_unplug(1); /* no output is left: it waits, and ends at once when asked to */
    CHECK(soon(&l.event_count, 3) && !aaud_clock(l.s, &k) && k.state == AAUD_STATE_DISCONNECTED);
    t0 = aaud__now_ns();
    CHECK(!aaud_stop(l.s) && aaud__now_ns() - t0 < 3000000000u && aaud_start(l.s) == AAUD_ERR_NO_DEVICE);
    CHECK(!aaud_clock(l.s, &k) && k.state == AAUD_STATE_STOPPED);
    fake_replug(0);
    CHECK(!aaud_start(l.s) && !aaud_close(l.s) && !fake_open());

    /* without AAUD_F_AUTO_RECOVER it is over until the next start */
    fake_reset(FAKE_NICE);
    c = auto_cfg(AAUD_PLAY);
    CHECK(!aaud_open(&c, &s) && !aaud_start(s));
    fake_unplug(0);
    for (i = 0, rc = 0; i < 5000 && !rc; i++) {
        rc = aaud_write(s, x, 480, &n);
        aaud__sleep_ms(1);
    }
    CHECK(rc == AAUD_ERR_DISCONNECTED && aaud_flush(s) == AAUD_ERR_DISCONNECTED && !aaud_start(s) && !aaud_write(s, x, 480, &n) && n == 480 && !aaud_flush(s) && fake_heard(1, 0, 0) >= 480);
    /* lost while it stood still */
    CHECK(!aaud_stop(s));
    fake_replug(0);
    fake_unplug(1);
    CHECK(!aaud_start(s) && !aaud_close(s) && !fake_open());

    /* a microphone goes and comes back */
    fake_reset(FAKE_NICE);
    memset(&l, 0, sizeof l);
    c = auto_cfg(AAUD_CAPTURE);
    c.flags = AAUD_F_AUTO_RECOVER;
    c.on_event = on_event;
    c.user = &l;
    CHECK(!aaud_open(&c, &l.s) && !aaud_start(l.s));
    fake_unplug(2);
    CHECK(soon(&l.event_count, 1) && aaud_read(l.s, x, 1, &n) == AAUD_OK);
    fake_replug(2);
    CHECK(soon(&l.event_count, 2) && l.events[1] == AAUD_EVT_RECOVERED && !aaud_flush(l.s));
    for (i = 0; i < 5000 && !aaud_avail(l.s); i++) aaud__sleep_ms(1);
    CHECK(aaud_avail(l.s) > 0 && !aaud_close(l.s) && !fake_open());
}

/* a thread that comes too late: the card has run dry, or over; it is counted, and goes on */
static void test_system_late(int dir) {
    aaud_cfg c = auto_cfg(dir);
    aaud_stream *s = 0;
    aaud_clock_info k;
    log_ l;
    int before;
    memset(&l, 0, sizeof l);
    fake_reset(FAKE_NICE);
    c.buffer_frames = 960;
    c.on_data = on_data;
    c.user = &l;
    CHECK(!aaud_open(&c, &s) && !aaud_start(s) && soon(&l.calls, 5));
    fake_hang(200);
    aaud__sleep_ms(250);
    before = AAUD_LOAD(&l.calls);
    CHECK(soon(&l.calls, before + 5) && !aaud_clock(s, &k) && k.state == AAUD_STATE_RUNNING);
#ifdef _WIN32
    if (dir == AAUD_CAPTURE) CHECK(k.xruns >= 1); /* WASAPI does not say that an output ran dry */
#else
    CHECK(k.xruns >= 1);
#endif
    CHECK(!aaud_close(s) && !fake_open());
}

/* A recording with its pauses is as long as the time that went by: also while its device is away, and when it never gives
 * the last that it says it has. */
static void test_system_away(void) {
    aaud_cfg c = auto_cfg(AAUD_LOOPBACK);
    log_ l;
    uint64_t t0, ms;
    uint32_t n;
    int i;
    memset(&l, 0, sizeof l);
    fake_reset(FAKE_NICE);
    c.flags = AAUD_F_LOOPBACK_SILENCE | AAUD_F_AUTO_RECOVER;
    c.buffer_frames = 1 << 20;
    c.on_event = on_event;
    c.user = &l;
    CHECK(!aaud_open(&c, &l.s));
    t0 = aaud__now_ns();
    CHECK(!aaud_start(l.s));
    aaud__sleep_ms(100);
    fake_unplug(0);
    fake_unplug(1);
    CHECK(soon(&l.event_count, 1));
    n = aaud_avail(l.s);
    for (i = 0; i < 5000 && aaud_avail(l.s) < n + 48 * 300; i++) aaud__sleep_ms(1);
    CHECK(i < 5000 && AAUD_LOAD(&l.event_count) == 1);
    fake_replug(1);
    CHECK(soon(&l.event_count, 2));
    fake_mood(FAKE_STUCK);
    fake_play_music(1);
    aaud__sleep_ms(60);
    fake_play_music(0);
    aaud__sleep_ms(250);
    do { /* a busy computer comes a little later */
        aaud__sleep_ms(1);
        n = aaud_avail(l.s);
        ms = (aaud__now_ns() - t0) / 1000000;
    } while (n + 48 * 120 < ms * 48 && ms < 8000);
    if (!CHECK(n <= ms * 48 + 480 && n + 48 * 120 >= ms * 48)) printf("%u frames in %u ms\n", (unsigned)n, (unsigned)ms);
    CHECK(!aaud_close(l.s) && !fake_open());
}

/* What has piled up is read in pieces, by a thread that is late once more, from a card that is stuck for a while: the music
 * comes without a hole, and the pauses are between the pieces of music that they were between, also when the next has begun
 * before the last is read. The script: + and - begin and end the music, w waits, h hangs in the next call and a in the next
 * answer of ALSA what there is, l lies about it, m changes the mood. 1 when all is as it should be. */
static int pauses_once(int mood, uint32_t rate, uint32_t period, const char *script, int last) {
    enum { MOST = 192000 };
    aaud_cfg c = auto_cfg(AAUD_LOOPBACK);
    aaud_stream *s = 0;
    float *x = (float *)need(MOST * sizeof(float));
    uint64_t t0, ms;
    uint32_t n, i, pieces = 0, starts = 0, torn = 0, quiet = 0, khz = rate / 1000;
    const char *p = script;
    int good, was = 0;
    fake_reset(mood);
    c.flags = AAUD_F_LOOPBACK_SILENCE;
    c.rate = rate;
    c.channels = 1;
    if (period) c.period_frames = period;
    c.buffer_frames = MOST;
    CHECK(!aaud_open(&c, &s));
    t0 = aaud__now_ns();
    CHECK(!aaud_start(s));
    while (*p) {
        char what = *p++;
        uint32_t much = 0;
        while (*p >= '0' && *p <= '9') much = much * 10 + (uint32_t)(*p++ - '0');
        if (what == '+' || what == '-') fake_play_music(what == '+'), pieces += what == '+';
        else if (what == 'w') aaud__sleep_ms(much);
        else if (what == 'h') fake_hang(much);
        else if (what == 'a') fake_hang_there(much);
        else if (what == 'm') fake_mood((int)much);
        else if (what == 'l') fake_lie(much);
    }
    ms = (aaud__now_ns() - t0) / 1000000;
    CHECK(!aaud_read(s, x, MOST, &n));
    for (i = 0; i < n; i++) {
        int at = (int)((double)x[i] * 2000 + 0.5), step = (at - was + 1000) % 1000;
        if (!at) { /* also the music, once in 1000 frames */
            quiet++;
            continue;
        }
        if (quiet > 1) torn += starts++ && step <= 2;
        else torn += step != (int)quiet + 1;
        was = at;
        quiet = 0;
    }
    good = n <= ms * rate / 1000 + 10 * khz && n + 120 * khz >= ms * khz && starts == pieces && !torn;
    if (!good && last) printf("%s: %u frames in %u ms, music began %u times and is torn %u times\n", script, (unsigned)n, (unsigned)ms, (unsigned)starts, (unsigned)torn);
    CHECK(!aaud_close(s) && !fake_open());
    free(x);
    return good;
}

static void test_system_pauses(void) { /* none of 125 or 250 ms: the music would look as if there had been none */
#define ROUND "w100 + h90 w100 - w80 + w80 - w30 h60 w70 m8 w80 m7 w30 " /* 7: FAKE_PIECES, 8: FAKE_STUCK */
#define SHORT "w33 + w50 - "
    static const struct {
        int mood;
        uint32_t rate, period;
        const char *script;
    } ALL[] = {{FAKE_PIECES, 48000, 0, ROUND ROUND ROUND "w250"},
               {FAKE_PIECES, 48000, 0, "w100 + w50 - w50 + h55 w75 - w280"}, /* late, while the music before the pause still waits */
               {FAKE_NICE, 48000, 0, "w100 + w55 - w55 + a65 w100 - w200"}, /* two periods or more come while ALSA answers */
               {FAKE_NICE, 48000, 0, "w88 + w50 - w27 a75 w50 + w27 - w200"}, /* a long answer that there is nothing, until the next is there */
               {FAKE_NICE, 48000, 0, "w88 + w50 - w17 m8 h75 w38 + w65 m0 w80 - w250"}, /* late after a pause, of which it knows nothing yet: */
               {FAKE_PIECES, 48000, 0, "w88 + w30 - w30 + h55 w75 - w280"}, /* with no music left to read, and with the last of it */
               {FAKE_NICE, 48000, 0, "w88 + w50 - w17 h151 w25 + w170 - w250"}, /* the card is full */
               {FAKE_NICE, 48000, 0, "w100 + w48 - w17 h55 w20 + w56 l240 w100 - w250"}, /* what comes next comes in two parts */
               {FAKE_NICE, 48000, 0, "w88 + w41 h58 w9 - w54 h48 w5 + w75 - w250"}, /* late twice: with the end, and with the next beginning */
               {FAKE_NICE, 48000, 0, "w88 + w50 - w15 h52 w21 + w48 a18 w150 - w250"}, /* and what tells it comes late as well */
               {FAKE_NICE, 48000, 0, "w88 + w60 - a16 w25 h30 + w150 - w250"}, /* a little late with the end, and then with the beginning */
               {FAKE_NICE, 48000, 0, "w100 + w80 - " SHORT SHORT SHORT SHORT "w200"}, /* one period, or two, without music */
               {FAKE_STUBBORN, 44100, 220, "w88 + w37 h26 w3 - w24 + w150 - w250"}, /* periods of 5 ms: no music for one of them */
               {FAKE_NICE, 48000, 0, "w88 + w35 m8 w16 h45 w1 - w48 + w52 m0 w98 - w250"}, /* the same, while two pieces wait in the card */
               {FAKE_STUBBORN, 44100, 441, "w67 " SHORT SHORT SHORT SHORT SHORT SHORT SHORT SHORT "w160"}};
#undef ROUND
#undef SHORT
    size_t i;
    int turn, good;
    for (i = 0; i < sizeof ALL / sizeof *ALL; i++) { /* a computer that is busy may need another try */
        for (turn = good = 0; turn < 3 && !good; turn++) good = pauses_once(ALL[i].mood, ALL[i].rate, ALL[i].period, ALL[i].script, turn == 2);
        CHECK(good);
    }
}

/* the mixer has a rate of its own, and gives what it has in its own time: a long period of the stream hides no pause */
static void test_system_other_rate(void) {
    enum { MOST = 524288 };
    aaud_cfg c = auto_cfg(AAUD_LOOPBACK);
    aaud_stream *s = 0;
    float *x = (float *)need(MOST * sizeof(float));
    uint32_t n;
    int turn, part, pieces = 0;
    c.flags = AAUD_F_LOOPBACK_SILENCE;
    c.rate = 384000;
    c.channels = 1;
    c.period_frames = 15360;
    c.buffer_frames = MOST;
    for (turn = 0; turn < 3 && pieces != 2; turn++) {
        fake_reset(FAKE_STUBBORN);
        CHECK(!aaud_open(&c, &s) && !aaud_start(s));
        aaud__sleep_ms(80);
        for (part = 0; part < 4; part++) {
            fake_play_music(part % 2 == 0);
            aaud__sleep_ms(part % 2 ? 200 : 100);
        }
        CHECK(!aaud_read(s, x, MOST, &n) && !aaud_close(s) && !fake_open());
        pieces = pieces_in(x, n, c.rate);
    }
    CHECK(pieces == 2);
    free(x);
}

static void group_system(void) {
    test_system_devices();
    test_system_refusals();
    test_system_play(FAKE_NICE, 0);
    test_system_play(FAKE_NICE, AAUD_F_LOW_LATENCY);
    test_system_play(FAKE_STUBBORN, 0);
    test_system_capture(FAKE_NICE);
    test_system_capture(FAKE_STUBBORN);
    test_system_loopback(0);
    test_system_loopback(1);
    test_system_lies(0);
#ifdef _WIN32
    test_system_lies(1);
#endif
    test_system_lost();
    test_system_late(AAUD_PLAY);
    test_system_late(AAUD_CAPTURE);
    test_system_away();
    test_system_pauses();
    test_system_other_rate();
}
#endif

/* ---------------------------------------------------------------- oom: every allocation fails once */

static int oom_ring(void) {
    aaud_ring *r = 0;
    int rc = aaud_ring_create(100, 8, &r);
    CHECK((rc == 0) == (r != 0));
    aaud_ring_destroy(r);
    return rc;
}
static int oom_resampler(void) {
    aaud_resampler *r = 0;
    int rc = aaud_resampler_create(48000, 44100, 2, AAUD_RESAMPLE_SINC, &r);
    CHECK((rc == 0) == (r != 0));
    aaud_resampler_destroy(r);
    return rc;
}
static int oom_wav(void) {
    float x[8] = {0}, *pcm = 0;
    uint8_t *file = 0;
    size_t len = 0, n = 0;
    int rc = aaud_wav_encode(x, 48000, 2, AAUD_FMT_F32, 4, &file, &len);
    CHECK((rc == 0) == (file != 0));
    if (rc) return rc;
    rc = aaud_wav_decode_f32(file, len, 0, &pcm, &n);
    CHECK((rc == 0) == (pcm != 0) && (rc == 0) == (n == 4));
    aaud_free(pcm);
    aaud_free(file);
    return rc;
}
static int oom_null(void) {
    aaud_cfg c = null_cfg(AAUD_PLAY);
    aaud_stream *out = 0, *in = 0;
    int rc;
    c.device_id = "null:44100";
    rc = aaud_open(&c, &out);
    CHECK((rc == 0) == (out != 0));
    if (!rc) {
        c.dir = AAUD_LOOPBACK;
        c.device_id = 0;
        c.null_source = out;
        rc = aaud_open(&c, &in);
        CHECK((rc == 0) == (in != 0));
        if (rc) CHECK(!aaud_start(out) && !aaud_null_pump(out, 500)); /* the other one does not mind */
    }
    CHECK(!aaud_close(in) && !aaud_close(out));
    return rc;
}
static int oom_recover(void) { /* what fails on the way back fails that once */
    aaud_cfg c = null_cfg(AAUD_CAPTURE);
    aaud_stream *s = 0;
    int rc, fail = aaud_test_fail_at;
    aaud_test_fail_at = 0;
    c.device_id = "null:44100";
    c.flags |= AAUD_F_AUTO_RECOVER;
    CHECK(!aaud_open(&c, &s) && !aaud_start(s) && !aaud_null_inject_disconnect(s));
    aaud_test_fail_at = fail;
    rc = aaud_null_pump(s, 100);
    if (rc) CHECK(!aaud_stop(s) && !aaud_start(s) && !aaud_null_pump(s, 100)); /* the next start makes what is missing */
    CHECK(aaud_avail(s) > 50 && !aaud_close(s));
    return rc;
}
#ifdef AAUD_TEST_SYSTEM
#ifdef _WIN32 /* libasound and strings of its own: nothing of ours on Linux */
static int oom_devices(void) {
    aaud_device_info info[4];
    size_t n = 0;
    int rc = aaud_devices(AAUD_PLAY, 0, info, 4, &n);
    CHECK((rc == 0) == (n != 0));
    return rc;
}
#endif
static int oom_system(void) {
    aaud_cfg c = auto_cfg(AAUD_PLAY);
    aaud_stream *s = 0;
    int rc = aaud_open(&c, &s);
    CHECK((rc == 0) == (s != 0));
    if (s) CHECK(!aaud_start(s));
    CHECK(!aaud_close(s));
    return rc;
}
static int oom_listen(void) {
    aaud_cfg c = auto_cfg(AAUD_LOOPBACK);
    aaud_stream *s = 0;
    int rc = aaud_open(&c, &s);
    CHECK((rc == 0) == (s != 0) && !aaud_close(s));
    return rc;
}
static int oom_restart(void) { /* the device was lost: start opens another one */
    aaud_cfg c = auto_cfg(AAUD_CAPTURE);
    aaud_stream *s = 0;
    int rc, fail = aaud_test_fail_at;
    aaud_test_fail_at = 0;
    CHECK(!aaud_open(&c, &s));
    fake_unplug(2);
    fake_replug(2);
    aaud_test_fail_at = fail;
    rc = aaud_start(s);
    if (rc) CHECK(!aaud_start(s));
    CHECK(!aaud_close(s));
    return rc;
}
static int oom_back(void) { /* recovering goes on until it works */
    aaud_cfg c = auto_cfg(AAUD_CAPTURE);
    log_ l;
    int fail = aaud_test_fail_at;
    memset(&l, 0, sizeof l);
    aaud_test_fail_at = 0;
    c.flags = AAUD_F_AUTO_RECOVER;
    c.on_event = on_event;
    c.user = &l;
    CHECK(!aaud_open(&c, &l.s) && !aaud_start(l.s));
    AAUD_STORE(&aaud_test_fail_at, fail);
    fake_unplug(2);
    fake_replug(2);
    CHECK(soon(&l.event_count, 2) && l.events[1] == AAUD_EVT_RECOVERED && !aaud_close(l.s));
    return fail && !AAUD_LOAD(&aaud_test_fail_at) ? AAUD_ERR_NOMEM : AAUD_OK;
}
#endif

static void out_of_memory(const char *name, int (*fn)(void), int may_hide) {
    int n, rc, left;
    for (n = 1; n < 200; n++) {
        aaud_test_fail_at = n;
        rc = fn();
        left = AAUD_LOAD(&aaud_test_fail_at);
        aaud_test_fail_at = 0;
        if (!CHECK(aaud_test_live == 0)) printf("%s: allocation %d fails: %d blocks are left\n", name, n, aaud_test_live);
#ifdef AAUD_TEST_SYSTEM
        if (!CHECK(!fake_open())) printf("%s: allocation %d fails: %d objects of the system are left\n", name, n, fake_open());
#endif
        if (left) break; /* it does not have so many */
        if (!CHECK(rc == AAUD_ERR_NOMEM || (may_hide && !rc))) printf("%s: allocation %d fails: %d\n", name, n, rc);
        CHECK(fn() == AAUD_OK && !aaud_test_live); /* and the next time everything is as before */
    }
    CHECK(!rc && n > 1 && n < 200);
    printf("oom: %s: each of %d allocations failed once\n", name, n - 1);
}

static void group_oom(void) {
    out_of_memory("ring", oom_ring, 0);
    out_of_memory("resampler", oom_resampler, 0);
    out_of_memory("wav", oom_wav, 0);
    out_of_memory("null streams", oom_null, 0);
    out_of_memory("null recovery", oom_recover, 0);
#ifdef AAUD_TEST_SYSTEM
    fake_reset(FAKE_NICE);
#ifdef _WIN32
    out_of_memory("devices", oom_devices, 1); /* without memory for its name a device is listed without one */
#endif
    out_of_memory("system stream", oom_system, 0);
    out_of_memory("system loopback", oom_listen, 0);
    fake_reset(FAKE_STUBBORN);
    out_of_memory("converted stream", oom_system, 0);
    out_of_memory("system restart", oom_restart, 0);
    out_of_memory("system recovery", oom_back, 0);
#endif
}
#endif /* not AAUD_WASM_HOST */
#endif /* the library's groups */

/* ---------------------------------------------------------------- first samples for the fuzzer, and a short run without one */

#if !defined(AAUD_WASM_HOST) && !defined(AAUD_WASM_RUN) && !defined(AAUD_FUZZ)
#define SEEDS 8

static uint8_t *frame(uint8_t *p, unsigned what, unsigned how, const void *data, size_t n) {
    p[0] = (uint8_t)what;
    p[1] = (uint8_t)how;
    p[2] = (uint8_t)n;
    p[3] = (uint8_t)(n >> 8);
    if (data) memcpy(p + 4, data, n);
    else memset(p + 4, 0x3d, n);
    return p + 4 + n;
}

static size_t make_seed(int k, uint8_t *to) { /* less than 2048 bytes; see fuzz_entry.c */
    static const uint8_t OPEN[14] = {0, 0, 0, 0, 4, 1, 2, 0, 100, 0, 0, 2, 1, 0}, FEW[2] = {200, 0};
    uint8_t *p = to, *file = 0;
    size_t len = 0;
    int i;
    if (k < 5) { /* a WAV file of every format */
        uint8_t raw[60];
        memset(raw, 0x3c, sizeof raw);
        if (!aaud_wav_encode(raw, 48000, (uint32_t)k + 1, k, 3, &file, &len)) p = frame(p, 0, 0, file, len);
        aaud_free(file);
        return (size_t)(p - to);
    }
    if (k == 5) {
        for (i = 0; i < 25; i += 3) p = frame(p, 1, (unsigned)i + 25, 0, 64);
        for (i = 0; i < 3; i++) p = frame(p, 2, 0x40u + (unsigned)i * 8 + 1, "\0\0\2\0", 4), p = frame(p, 2, 0x80, 0, 320);
    } else if (k == 6) {
        p = frame(p, 3, 0x83, OPEN, sizeof OPEN);
        for (i = 0; i < 24; i++) p = frame(p, 3, (unsigned)"\0\1\2\3\4\1\2\5\14\2\3\15\6\7\16\17"[i % 16], FEW, 2);
    } else {
        p = frame(p, 4, 0, "\144", 2);
        for (i = 0; i < 9; i++) p = frame(p, 4, (unsigned)i, FEW, i % 2 ? 2 : 2), p = frame(p, 4, 0, 0, 100);
    }
    return (size_t)(p - to);
}
#endif

#if defined(AAUD_TEST_ALLOC) && !defined(AAUD_FUZZ)
int ac_fuzz_target(const uint8_t *data, size_t size);

static void group_mutate(void) {
    static uint8_t seed[SEEDS][2048], bent[4096];
    size_t len[SEEDS], n;
    uint64_t end = aaud__now_ns() + 8 * (uint64_t)SECOND;
    int i, k, turns = 0;
    for (k = 0; k < SEEDS; k++) {
        len[k] = make_seed(k, seed[k]);
        CHECK(len[k] > 40 && len[k] < 2048 && !ac_fuzz_target(seed[k], len[k]));
        for (n = 0; n < len[k]; n++) ac_fuzz_target(seed[k], n);
    }
    for (; turns < 20000 && aaud__now_ns() < end; turns++) {
        k = (int)(rnd() % SEEDS);
        n = len[k];
        memcpy(bent, seed[k], n);
        if (rnd() % 4 == 0) { /* two of them */
            k = (int)(rnd() % SEEDS);
            memcpy(bent + n, seed[k], len[k]);
            n += len[k];
        }
        for (i = (int)(rnd() % 6); i >= 0; i--) bent[rnd() % n] = rnd() % 2 ? (uint8_t)rnd() : (uint8_t)"\0\1\x7f\x80\xff\xfe"[rnd() % 6];
        ac_fuzz_target(bent, n);
    }
    CHECK(turns > 500 && !aaud_test_live);
    printf("mutate: %d inputs\n", turns);
}
#endif

#if defined(AAUD_CLI_TEST)
#include "cli_test.h"
#elif defined(AAUD_WASM_RUN)
#include "wasm_run.h"
#endif

/* ---------------------------------------------------------------- main */

#ifndef AAUD_FUZZ
typedef struct group {
    const char *name;
    void (*run)(void);
} group;

#if !defined(AAUD_WASM_RUN) && !defined(AAUD_CLI_TEST)
static const group ALL[] = {
#ifdef AAUD_WASM_HOST
    {"dsp", group_dsp},   {"resample", group_resample}, {"ring", group_ring}, {"wav", group_wav}, {"alloc", group_alloc}, {"wrap", group_wrap},
#else
    {"dsp", group_dsp},   {"resample", group_resample}, {"ring", group_ring}, {"wrap", group_wrap}, {"wav", group_wav},
    {"gap", group_gap},   {"stream", group_stream},     {"live", group_live}, {"oom", group_oom},   {"mutate", group_mutate},
#ifdef AAUD_TEST_SYSTEM
    {"system", group_system},
#endif
#endif
};
#endif

int main(int argc, char **argv) {
    const char *want = argc > 1 ? argv[1] : "all";
    int found = 0;
#if defined(AAUD_CLI_TEST)
    found = cli_main(argc, argv);
#elif defined(AAUD_WASM_RUN)
    found = wasm_main(argc, argv);
#else
    size_t i;
#ifdef AAUD_WASM_HOST
    uint8_t *room = (uint8_t *)need(((size_t)ALLOC_PAGES << 16) + 16);
    aaud_test_memory = room + (16 - (uintptr_t)room % 16) % 16;
#endif
    for (i = 0; i < sizeof ALL / sizeof *ALL; i++) {
        if (strcmp(want, "all") != 0 && strcmp(want, ALL[i].name) != 0) continue;
        found = 1;
#ifdef AAUD_TEST_SYSTEM
        fake_reset(FAKE_NICE);
#endif
        ALL[i].run();
#ifdef AAUD_TEST_ALLOC
        CHECK(aaud_test_live == 0);
#endif
    }
#ifdef AAUD_WASM_HOST
    free(room);
#endif
#endif
    if (!found) {
        printf("test_audio: no group %s\n", want);
        return 2;
    }
    printf("%s: %d checks, %d failed\n", want, checks, failures);
    return failures != 0;
}
#endif
