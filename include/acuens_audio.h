/*
 * acuens_audio.h - audio input and output, recording what the system plays, a lock-free ring, sample conversion,
 * resampling, meters and WAV files in pure C99. No third-party library, no libm. MIT license.
 *
 * Functions return AAUD_OK (0) or a negative AAUD_ERR_* unless they say otherwise. No function prints, exits or keeps
 * state outside the objects it is given. Text is UTF-8.
 *
 * Threads: different streams, rings and resamplers may be used by different threads at the same time. Of one stream,
 * one thread at a time calls start, stop, flush, close and the aaud_null_* functions, one thread calls aaud_write or
 * aaud_read, and any thread calls aaud_avail and aaud_clock. A ring has one writing and one reading thread.
 */
#ifndef ACUENS_AUDIO_H
#define ACUENS_AUDIO_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AAUD_VERSION "1.0.0"

/* ---------------------------------------------------------------- codes */

enum {
    AAUD_OK = 0,
    AAUD_ERR_ARG = -1,          /* an argument is wrong */
    AAUD_ERR_NOMEM = -2,        /* out of memory; nothing leaked, nothing half done */
    AAUD_ERR_NO_DEVICE = -3,    /* no such device, or no sound system */
    AAUD_ERR_BUSY = -4,         /* another program (or stream) has it */
    AAUD_ERR_DISCONNECTED = -5, /* the device went away while the stream ran */
    AAUD_ERR_FORMAT = -6,       /* not a sound WAV file, or a format the device does not take */
    AAUD_ERR_IO = -7,           /* the system reported something else */
    AAUD_ERR_UNSUPPORTED = -8,  /* this system or this file cannot do that */
    AAUD_ERR_STATE = -9,        /* not now: stream not running, wrong direction, called from its own callback */
    AAUD_ERR_LIMIT = -10,       /* over a limit of this library */
    AAUD_ERR_OVERFLOW = -11     /* the output does not fit; nothing was consumed */
};

typedef enum aaud_dir {
    AAUD_PLAY = 0,
    AAUD_CAPTURE = 1,
    AAUD_LOOPBACK = 2 /* what the system plays */
} aaud_dir;

/* samples are interleaved and little-endian; full scale is 1.0 or the integer's range */
typedef enum aaud_fmt {
    AAUD_FMT_F32 = 0,
    AAUD_FMT_S16 = 1,
    AAUD_FMT_S24 = 2, /* 3 bytes, packed */
    AAUD_FMT_S32 = 3,
    AAUD_FMT_U8 = 4 /* silence is 128 */
} aaud_fmt;

typedef enum aaud_backend {
    AAUD_BACKEND_AUTO = 0, /* the system's own; never the null backend */
    AAUD_BACKEND_NULL = 1, /* a virtual sound card, on every system */
    AAUD_BACKEND_WASAPI = 2,
    AAUD_BACKEND_ALSA = 3,
    AAUD_BACKEND_COREAUDIO = 4
} aaud_backend;

typedef enum aaud_resample_quality {
    AAUD_RESAMPLE_LINEAR = 0,
    AAUD_RESAMPLE_CUBIC = 1,
    AAUD_RESAMPLE_SINC = 2 /* 16 taps, Kaiser window; stretched by the ratio when the rate goes down */
} aaud_resample_quality;

typedef enum aaud_flags {
    AAUD_F_LOW_LATENCY = 1 << 0,      /* a device buffer of two periods instead of buffer_frames */
    AAUD_F_LOOPBACK_SILENCE = 1 << 1, /* loopback: while the system plays nothing, silence arrives in real time */
    AAUD_F_AUTO_RECOVER = 1 << 2,     /* after a disconnection: the same device, else the default one, until it works */
    AAUD_F_MANUAL_PUMP = 1 << 3       /* null backend: time moves only in aaud_null_pump */
} aaud_flags;

enum { AAUD_STATE_STOPPED = 0, AAUD_STATE_RUNNING = 1, AAUD_STATE_DISCONNECTED = 2 };
enum { AAUD_EVT_DISCONNECTED = 1, AAUD_EVT_RECOVERED = 2 };

const char *aaud_version(void);
const char *aaud_strerror(int rc);     /* English, static, never NULL */
const char *aaud_backend_name(int b);  /* "auto", "null", "wasapi", "alsa", "coreaudio", else "unknown" */

/* ---------------------------------------------------------------- devices */

typedef struct aaud_device_info {
    char id[256];   /* for aaud_cfg.device_id */
    char name[256]; /* for people */
    int dir;
    int backend;
    int is_default;
    uint32_t rate;     /* the device's own; 0 when the system does not say */
    uint32_t channels; /* likewise */
} aaud_device_info;

/* The devices for one direction, at most 256. With out == NULL, *out_count is how many there are. Otherwise at most
 * cap are written, *out_count is how many were, and AAUD_ERR_OVERFLOW says that there are more. AAUD_ERR_NO_DEVICE:
 * none at all. The null backend has two: "null" takes every format, "null:44100" is 44100 Hz s16 stereo only, so a
 * stream on it goes through the format conversion. */
int aaud_devices(int dir, int backend, aaud_device_info *out, size_t cap, size_t *out_count);

/* ---------------------------------------------------------------- streams */

typedef struct aaud_stream aaud_stream;

/* Called on the audio thread with 1 to period_frames frames in the stream's format: for AAUD_PLAY pcm is silent and is
 * to be filled, else it is to be read. Must not block. */
typedef void (*aaud_data_fn)(void *user, void *pcm, uint32_t frames);
/* Called on the audio thread, or by aaud_null_*: evt is AAUD_EVT_*, rc the AAUD_ERR_* behind it. From either callback,
 * start, stop, flush, close and aaud_null_* of the same stream do nothing and return AAUD_ERR_STATE. */
typedef void (*aaud_event_fn)(void *user, int evt, int rc);

typedef struct aaud_cfg {
    int dir;                  /* aaud_dir */
    int backend;              /* aaud_backend */
    int fmt;                  /* aaud_fmt, at this interface; the device may have another */
    uint32_t rate;            /* 8000 to 384000 */
    uint32_t channels;        /* 1 to 8 */
    uint32_t period_frames;   /* 16 to 65536: the largest callback, the step of the audio thread */
    uint32_t buffer_frames;   /* period_frames to 4194304: what aaud_write and aaud_read may be ahead or behind */
    uint32_t flags;           /* aaud_flags */
    const char *device_id;    /* from aaud_devices, is copied; NULL or "" is the default device */
    aaud_data_fn on_data;     /* NULL: aaud_write and aaud_read */
    aaud_event_fn on_event;   /* may be NULL */
    void *user;               /* for both callbacks */
    aaud_stream *null_source; /* null backend, AAUD_LOOPBACK: the null AAUD_PLAY stream to listen to, one listener at
                               * a time; either may be closed first. NULL: nothing plays */
} aaud_cfg;

typedef struct aaud_clock_info {
    uint64_t frames_transferred; /* since aaud_start, at the stream's rate, silence included: given to the device, or
                                  * received from it */
    uint64_t hw_frames;          /* the frame the hardware is at; never goes back while the stream runs */
    uint32_t latency_frames;     /* the distance between the two */
    uint32_t sample_rate;
    uint64_t monotonic_ns;       /* when that was: a monotonic clock (QueryPerformanceCounter, CLOCK_MONOTONIC); with
                                  * AAUD_F_MANUAL_PUMP the virtual time */
    uint64_t xruns;              /* times that a buffer ran dry or over */
    int state;                   /* AAUD_STATE_* */
    int backend;                 /* aaud_backend, never AUTO */
} aaud_clock_info;

/* 48000 Hz, 2 channels, F32, period 480, buffer 1920, AAUD_PLAY on the default device; the rest is 0 */
void aaud_cfg_init(aaud_cfg *cfg);
/* Opens the device; *out is NULL on failure. */
int aaud_open(const aaud_cfg *cfg, aaud_stream **out);
/* Counters start at 0. What was written before stays, what was not read goes. After a disconnection it opens again. */
int aaud_start(aaud_stream *s);
/* Stops at once: what was written and not played is dropped (aaud_flush first to hear it), what was received can still
 * be read. AAUD_OK too when it was not running. */
int aaud_stop(aaud_stream *s);
/* Stops and frees. NULL is fine. AAUD_ERR_STATE from a callback of the stream, which then stays open. */
int aaud_close(aaud_stream *s);
/* Without a callback. Never block: *written and *read_frames may be less than frames, also 0. */
int aaud_write(aaud_stream *s, const void *pcm, uint32_t frames, uint32_t *written);
/* After a disconnection what had arrived is read first, then AAUD_ERR_DISCONNECTED comes. */
int aaud_read(aaud_stream *s, void *pcm, uint32_t frames, uint32_t *read_frames);
/* frames that aaud_write or aaud_read would take now; 0 with a callback */
uint32_t aaud_avail(const aaud_stream *s);
/* AAUD_PLAY: waits until everything written was heard (with AAUD_F_MANUAL_PUMP it pumps). Else: drops what was not read.*/
int aaud_flush(aaud_stream *s);
int aaud_clock(const aaud_stream *s, aaud_clock_info *out);

/* The virtual sound card. A null AAUD_CAPTURE stream hears a 440 Hz sine of amplitude 0.25 on all channels. */
/* AAUD_F_MANUAL_PUMP: the device takes or gives frames now, on this thread. A stream that lost its device recovers here
 * first (AAUD_F_AUTO_RECOVER), else AAUD_ERR_DISCONNECTED. */
int aaud_null_pump(aaud_stream *s, uint32_t frames);
/* The virtual cable is pulled out of a running stream; with a thread it takes effect within a period. */
int aaud_null_inject_disconnect(aaud_stream *s);

/* ---------------------------------------------------------------- lock-free ring: one writer, one reader */

typedef struct aaud_ring aaud_ring;

/* min_frames 1 to 4194304 is rounded up to a power of two; the ring takes at most 256 MiB */
int aaud_ring_create(uint32_t min_frames, uint32_t frame_bytes, aaud_ring **out);
void aaud_ring_destroy(aaud_ring *r);
/* empties it; neither thread may be using it */
void aaud_ring_reset(aaud_ring *r);
/* both return the frames copied, 0 to frames */
uint32_t aaud_ring_write(aaud_ring *r, const void *src, uint32_t frames);
uint32_t aaud_ring_read(aaud_ring *r, void *dst, uint32_t frames);
uint32_t aaud_ring_avail_read(const aaud_ring *r);
uint32_t aaud_ring_avail_write(const aaud_ring *r);
uint32_t aaud_ring_capacity(const aaud_ring *r);

/* ---------------------------------------------------------------- samples */

uint32_t aaud_fmt_bytes(int fmt); /* of a sample; 0 when fmt is none */

/* Every pair of formats. Between two integers of growing width and back nothing is lost; to a smaller one it rounds.
 * Out of range is full scale, NaN is 0, an infinity is full scale (in F32: 1.0). dither_seed NULL is no dither, else
 * triangular noise of one step where bits are dropped; the seed moves on. src == dst is fine, else no overlap. */
int aaud_convert(const void *src, int src_fmt, void *dst, int dst_fmt, size_t samples, uint32_t *dither_seed);

/* 1 to 8 channels to 1 to 8, in the order of WAV files: mono; L R; L R C; L R BL BR; L R C BL BR; L R C LFE BL BR;
 * L R C LFE BC SL SR; L R C LFE BL BR SL SR. A speaker that is missing goes to its neighbours, LFE goes nowhere; the
 * sum never exceeds the loudest input. src == dst is fine, else no overlap. */
int aaud_remix(const float *src, uint32_t src_ch, float *dst, uint32_t dst_ch, size_t frames);

typedef struct aaud_resampler aaud_resampler;

/* Output frame n is the input at time n * in_rate / out_rate, exactly, for hours: positions are fractions, not floats.
 * The same input in other portions gives the same bits. N frames in, and a flush, are ceil(N * out / in) frames. */
int aaud_resampler_create(uint32_t in_rate, uint32_t out_rate, uint32_t channels, int quality, aaud_resampler **out);
void aaud_resampler_reset(aaud_resampler *rs);
void aaud_resampler_destroy(aaud_resampler *rs);
/* an output of this many frames is enough for in_frames more input, in any state; and for a flush */
size_t aaud_resampler_max_out(const aaud_resampler *rs, size_t in_frames);
/* Takes all of the input, or, with AAUD_ERR_OVERFLOW, nothing. NaN counts as 0, an infinity as 1.0. No overlap. */
int aaud_resampler_process(aaud_resampler *rs, const float *in, size_t in_frames, float *out, size_t out_cap, size_t *out_frames);
/* What is still to come; then the resampler is as new. */
int aaud_resampler_flush(aaud_resampler *rs, float *out, size_t out_cap, size_t *out_frames);

typedef struct aaud_meter_info {
    uint32_t channels;
    float peak;               /* largest |sample|; NaN counts as 0, an infinity as 1.0 */
    float rms;
    float peak_dbfs;          /* 0 is full scale, -200 is silence and the least there is */
    float rms_dbfs;           /* a sine of amplitude 1.0 has -3.01 */
    uint64_t clipped_samples; /* |sample| >= 1.0, and NaN */
    float ch_peak[8];
    float ch_rms[8];
    float ch_peak_dbfs[8];
    float ch_rms_dbfs[8];
    uint64_t ch_clipped[8];
} aaud_meter_info;

int aaud_meter(const float *pcm, uint32_t channels, size_t frames, aaud_meter_info *out);

/* Up to 0.8 * ceiling nothing changes, above it bends smoothly and never passes ceiling (over 0, up to 1). NaN is 0. */
int aaud_limit(float *pcm, uint32_t channels, size_t frames, float ceiling);

/* The same sine on every channel, 0 to rate / 2 Hz. *phase_io is in turns, 0 to 1, and moves on: calls join without a
 * step, and any portions give the same bits. NULL starts at 0. */
int aaud_tone_gen(float *pcm, uint32_t channels, size_t frames, uint32_t rate, float freq_hz, float amp, double *phase_io);

/* ---------------------------------------------------------------- WAV files: RIFF and RF64 / BW64 */

typedef struct aaud_wav_info {
    uint32_t rate;
    uint32_t channels;
    int fmt;               /* aaud_fmt */
    uint32_t bits;         /* of the container: 8, 16, 24, 32 */
    uint32_t valid_bits;   /* from WAVE_FORMAT_EXTENSIBLE, else bits */
    uint32_t channel_mask; /* likewise, else 0 */
    uint32_t frame_bytes;
    int rf64;              /* sizes came from a ds64 chunk */
    int streamed;          /* the header says that it does not know the length */
    int truncated;         /* the header promises more than there is */
    uint64_t data_offset;  /* of the first sample */
    uint64_t data_bytes;   /* as the header says; when streamed, what is there */
    uint64_t frames;       /* whole frames in data_bytes */
    uint64_t avail_frames; /* whole frames that are in the buffer, never more than frames */
} aaud_wav_info;

/* buf may be the start of a longer file, as far as its first sample: then avail_frames is small and truncated is set.
 * PCM of 8, 16, 24 and 32 bits and 32-bit float; AAUD_ERR_UNSUPPORTED for other WAV files, AAUD_ERR_LIMIT for more
 * than 8 channels or a rate that this library does not have, AAUD_ERR_FORMAT for the rest. */
int aaud_wav_probe(const uint8_t *buf, size_t len, aaud_wav_info *out);
/* All avail_frames as F32, for aaud_free. len is at most 256 MiB. info may be NULL. *out_pcm is not NULL on success,
 * also with 0 frames, and NULL on failure. */
int aaud_wav_decode_f32(const uint8_t *buf, size_t len, aaud_wav_info *info, float **out_pcm, size_t *out_frames);
/* A whole file of at most 256 MiB, for aaud_free. */
int aaud_wav_encode(const void *pcm, uint32_t rate, uint32_t channels, int fmt, size_t frames, uint8_t **out_buf, size_t *out_len);

#define AAUD_WAV_HEADER_MAX 128
#define AAUD_WAV_UNKNOWN UINT64_MAX
/* The header alone, for a file that is written as the sound comes in: first with AAUD_WAV_UNKNOWN frames (what a crash
 * leaves is still a WAV file), at the end over it with the right number. Its length depends on fmt and channels only.
 * From 4 GiB on it is RF64. When frames * channels * aaud_fmt_bytes(fmt) is odd, one zero byte follows the samples. */
int aaud_wav_header_write(uint8_t *buf, size_t cap, uint32_t rate, uint32_t channels, int fmt, uint64_t frames, size_t *out_len);

void aaud_free(void *p);

/* The module acuens_audio.wasm alone: its memory. A block is aligned to 16 bytes; NULL when there is no more. */
#ifdef __wasm__
void *aaud_wasm_alloc(size_t n);
void aaud_wasm_free(void *p); /* NULL, and what is free already, does nothing */
void aaud_wasm_reset(void);   /* everything at once: no pointer from before may be used again */
#endif

#ifdef __cplusplus
}
#endif
#endif
