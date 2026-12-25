/*
 * aaud_wav.c - WAV files in memory: RIFF, RF64 and BW64 with PCM or float samples. Every number of a file is checked
 * before it is used; positions are 64-bit, also where size_t is not.
 */
#include "aaud_internal.h"

enum { TAG_PCM = 1, TAG_FLOAT = 3, TAG_EXTENSIBLE = 0xfffe };

/* what follows the tag in the GUID of a WAVE_FORMAT_EXTENSIBLE */
static const uint8_t GUID_TAIL[14] = {0, 0, 0, 0, 0x10, 0, 0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71};

static uint32_t get16(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8; }
static uint32_t get32(const uint8_t *p) { return get16(p) | get16(p + 2) << 16; }
static uint64_t get64(const uint8_t *p) { return get32(p) | (uint64_t)get32(p + 4) << 32; }

static int is(const uint8_t *p, const char *id) {
    return p[0] == (uint8_t)id[0] && p[1] == (uint8_t)id[1] && p[2] == (uint8_t)id[2] && p[3] == (uint8_t)id[3];
}

/* ---------------------------------------------------------------- reading */

static int read_fmt(const uint8_t *p, uint32_t size, aaud_wav_info *w) {
    uint32_t tag, align, bytes, i;
    if (size < 16) return AAUD_ERR_FORMAT;
    tag = get16(p);
    w->channels = get16(p + 2);
    w->rate = get32(p + 4);
    align = get16(p + 12);
    w->valid_bits = get16(p + 14);
    if (tag == TAG_EXTENSIBLE) {
        uint32_t valid;
        if (size < 40 || get16(p + 16) < 22) return AAUD_ERR_FORMAT;
        valid = get16(p + 18);
        w->channel_mask = get32(p + 20);
        tag = get16(p + 24);
        for (i = 0; i < sizeof GUID_TAIL; i++)
            if (p[26 + i] != GUID_TAIL[i]) return AAUD_ERR_UNSUPPORTED;
        if (valid > w->valid_bits || w->valid_bits % 8) return AAUD_ERR_FORMAT;
        if (valid) w->valid_bits = valid;
    }
    if (tag != TAG_PCM && tag != TAG_FLOAT) return AAUD_ERR_UNSUPPORTED;
    if (!w->channels || !w->rate || !align || align % w->channels) return AAUD_ERR_FORMAT;
    if (w->channels > AAUD_MAX_CHANNELS || w->rate < AAUD_MIN_RATE || w->rate > AAUD_MAX_RATE) return AAUD_ERR_LIMIT;
    bytes = align / w->channels;
    w->bits = bytes * 8;
    w->frame_bytes = align;
    /* 12 bits are in 2 bytes; without WAVE_FORMAT_EXTENSIBLE no byte may be idle */
    if (!w->valid_bits || w->valid_bits > w->bits || (get16(p) != TAG_EXTENSIBLE && w->valid_bits <= w->bits - 8)) return AAUD_ERR_FORMAT;
    if (get16(p) == TAG_EXTENSIBLE && get16(p + 14) != w->bits) return AAUD_ERR_FORMAT;
    if (tag == TAG_FLOAT) {
        if (bytes != 4 || w->valid_bits != 32) return AAUD_ERR_UNSUPPORTED;
        w->fmt = AAUD_FMT_F32;
        return AAUD_OK;
    }
    if (bytes > 4) return AAUD_ERR_UNSUPPORTED;
    w->fmt = bytes == 1 ? AAUD_FMT_U8 : bytes == 2 ? AAUD_FMT_S16 : bytes == 3 ? AAUD_FMT_S24 : AAUD_FMT_S32;
    return AAUD_OK;
}

static int probe(const uint8_t *buf, size_t len, aaud_wav_info *w) {
    uint64_t big = 0, have;
    size_t pos = 12;
    int ds64 = 0, rc;
    uint32_t riff;
    if (len < 12 || !is(buf + 8, "WAVE")) return AAUD_ERR_FORMAT;
    w->rf64 = is(buf, "RF64") || is(buf, "BW64");
    if (!w->rf64 && !is(buf, "RIFF")) return AAUD_ERR_FORMAT;
    riff = get32(buf + 4);
    while (len - pos >= 8) { /* every turn moves on by 8 bytes or more */
        const uint8_t *id = buf + pos, *body = id + 8;
        uint32_t size = get32(id + 4);
        have = len - pos - 8;
        if (is(id, "data")) {
            if (!w->frame_bytes) return AAUD_ERR_FORMAT;
            w->data_offset = (uint64_t)pos + 8;
            w->data_bytes = size;
            if (size == 0xffffffffu) {
                if (w->rf64 && !ds64) return AAUD_ERR_FORMAT;
                w->data_bytes = big;
                w->streamed = !w->rf64 || big == UINT64_MAX;
            } else if (!size && (!riff || riff == 0xffffffffu)) {
                w->streamed = 1;
            }
            if (w->streamed) w->data_bytes = have;
            if (w->data_bytes > (uint64_t)INT64_MAX) return AAUD_ERR_FORMAT;
            w->truncated = w->data_bytes > have;
            w->frames = w->data_bytes / w->frame_bytes;
            w->avail_frames = (w->truncated ? have : w->data_bytes) / w->frame_bytes;
            return AAUD_OK;
        }
        if (size > have) return AAUD_ERR_FORMAT;
        if (is(id, "fmt ")) {
            if (w->frame_bytes) return AAUD_ERR_FORMAT; /* two of them: which one counts? */
            rc = read_fmt(body, size, w);
            if (rc) return rc;
        } else if (is(id, "ds64") && w->rf64 && !ds64) {
            if (size < 28) return AAUD_ERR_FORMAT;
            big = get64(body + 8);
            ds64 = 1;
        }
        have -= size;
        pos += 8 + (size_t)size;
        if ((size & 1) && have) pos++; /* chunks begin at even places */
    }
    return AAUD_ERR_FORMAT;
}

int aaud_wav_probe(const uint8_t *buf, size_t len, aaud_wav_info *out) {
    int rc;
    if (!out) return AAUD_ERR_ARG;
    aaud__zero(out, sizeof *out);
    if (!buf) return len ? AAUD_ERR_ARG : AAUD_ERR_FORMAT;
    rc = probe(buf, len, out);
    if (rc) aaud__zero(out, sizeof *out);
    return rc;
}

int aaud_wav_decode_f32(const uint8_t *buf, size_t len, aaud_wav_info *info, float **out_pcm, size_t *out_frames) {
    aaud_wav_info w;
    uint64_t samples;
    int rc;
    if (info) aaud__zero(info, sizeof *info);
    if (out_pcm) *out_pcm = 0;
    if (out_frames) *out_frames = 0;
    if (!out_pcm || !out_frames) return AAUD_ERR_ARG;
    if (len > AAUD_MAX_WAV_BYTES) return AAUD_ERR_LIMIT;
    rc = aaud_wav_probe(buf, len, &w);
    if (rc) return rc;
    samples = w.avail_frames * w.channels; /* less than len */
    if (samples > SIZE_MAX / 2 / sizeof(float)) return AAUD_ERR_LIMIT;
    *out_pcm = (float *)aaud__alloc(samples ? (size_t)samples * sizeof(float) : sizeof(float));
    if (!*out_pcm) return AAUD_ERR_NOMEM;
    **out_pcm = 0;
    aaud_convert(buf + (size_t)w.data_offset, w.fmt, *out_pcm, AAUD_FMT_F32, (size_t)samples, 0);
    *out_frames = (size_t)w.avail_frames;
    if (info) *info = w;
    return AAUD_OK;
}

/* ---------------------------------------------------------------- writing */

static uint8_t *put16(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    return p + 2;
}
static uint8_t *put32(uint8_t *p, uint32_t v) { return put16(put16(p, v), v >> 16); }
static uint8_t *put64(uint8_t *p, uint64_t v) { return put32(put32(p, (uint32_t)v), (uint32_t)(v >> 32)); }
static uint8_t *put_id(uint8_t *p, const char *id, uint32_t size) {
    aaud__copy(p, id, 4);
    return put32(p + 4, size);
}

static size_t header_len(uint32_t channels, int fmt, int room) {
    size_t n = 12 + 8 + (channels > 2 ? 40u : fmt == AAUD_FMT_F32 ? 18u : 16u) + 8;
    if (fmt == AAUD_FMT_F32) n += 12;
    return room ? n + 36 : n;
}

/* room: leave the place that a ds64 chunk takes, and put one there when the sizes need 64 bits */
static void put_header(uint8_t *p, uint32_t rate, uint32_t channels, int fmt, uint64_t frames, int room) {
    static const uint32_t MASK[9] = {0, 4, 3, 7, 0x33, 0x37, 0x3f, 0x70f, 0x63f}; /* SPEAKER_* of the layouts in the header */
    uint32_t bytes = aaud_fmt_bytes(fmt), align = bytes * channels, tag = fmt == AAUD_FMT_F32 ? TAG_FLOAT : TAG_PCM;
    int unknown = room && frames == AAUD_WAV_UNKNOWN, rf64;
    uint64_t data = unknown ? 0 : frames * align, riff = header_len(channels, fmt, room) - 8 + data + (data & 1);
    rf64 = room && !unknown && riff >= 0xffffffffu;
    p = put_id(p, rf64 ? "RF64" : "RIFF", rf64 || unknown ? 0xffffffffu : (uint32_t)riff);
    aaud__copy(p, "WAVE", 4);
    p += 4;
    if (room) {
        p = put_id(p, rf64 ? "ds64" : "JUNK", 28);
        aaud__zero(p, 28);
        if (rf64) {
            put64(p, riff);
            put64(p + 8, data);
            put64(p + 16, frames);
        }
        p += 28;
    }
    p = put_id(p, "fmt ", channels > 2 ? 40 : tag == TAG_FLOAT ? 18 : 16);
    p = put16(p, channels > 2 ? (uint32_t)TAG_EXTENSIBLE : tag);
    p = put16(p, channels);
    p = put32(p, rate);
    p = put32(p, rate * align);
    p = put16(p, align);
    p = put16(p, bytes * 8);
    if (channels > 2) {
        p = put16(p, 22);
        p = put16(p, bytes * 8);
        p = put32(p, MASK[channels]);
        p = put16(p, tag);
        aaud__copy(p, GUID_TAIL, sizeof GUID_TAIL);
        p += sizeof GUID_TAIL;
    } else if (tag == TAG_FLOAT) {
        p = put16(p, 0);
    }
    if (tag == TAG_FLOAT) {
        p = put_id(p, "fact", 4);
        p = put32(p, frames > 0xffffffffu ? 0xffffffffu : (uint32_t)frames);
    }
    put_id(p, "data", rf64 || unknown ? 0xffffffffu : (uint32_t)data);
}

int aaud_wav_header_write(uint8_t *buf, size_t cap, uint32_t rate, uint32_t channels, int fmt, uint64_t frames, size_t *out_len) {
    size_t n;
    if (!out_len) return AAUD_ERR_ARG;
    *out_len = 0;
    if (!buf || !aaud__good_shape(rate, channels) || !aaud_fmt_bytes(fmt)) return AAUD_ERR_ARG;
    if (frames != AAUD_WAV_UNKNOWN && frames > (uint64_t)INT64_MAX / 64) return AAUD_ERR_LIMIT;
    n = header_len(channels, fmt, 1);
    if (cap < n) return AAUD_ERR_OVERFLOW;
    put_header(buf, rate, channels, fmt, frames, 1);
    *out_len = n;
    return AAUD_OK;
}

int aaud_wav_encode(const void *pcm, uint32_t rate, uint32_t channels, int fmt, size_t frames, uint8_t **out_buf, size_t *out_len) {
    size_t head, data;
    if (out_buf) *out_buf = 0;
    if (out_len) *out_len = 0;
    if (!out_buf || !out_len || (!pcm && frames) || !aaud__good_shape(rate, channels) || !aaud_fmt_bytes(fmt)) return AAUD_ERR_ARG;
    head = header_len(channels, fmt, 0);
    if (frames > (AAUD_MAX_WAV_BYTES - head - 1) / (channels * aaud_fmt_bytes(fmt))) return AAUD_ERR_LIMIT;
    data = frames * channels * aaud_fmt_bytes(fmt);
    *out_buf = (uint8_t *)aaud__alloc(head + data + (data & 1));
    if (!*out_buf) return AAUD_ERR_NOMEM;
    put_header(*out_buf, rate, channels, fmt, frames, 0);
    if (data) aaud__copy(*out_buf + head, pcm, data);
    if (data & 1) (*out_buf)[head + data] = 0;
    *out_len = head + data + (data & 1);
    return AAUD_OK;
}
