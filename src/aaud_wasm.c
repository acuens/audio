/*
 * aaud_wasm.c - what the module acuens_audio.wasm needs and a system has: memory. Everything else in it is the same
 * aaud_core.c (ring), aaud_dsp.c and aaud_wav.c as everywhere, exported by build.sh. No import.
 *
 * Blocks lie one behind the other from __heap_base on, each with a header of 16 bytes; the first free one that is large
 * enough is taken, neighbours that are free become one on the way. The memory never grows to 65536 pages: there the
 * end would be address 0. With AAUD_WASM_HOST the tests run this file on the computer, on memory of their own.
 */
#include "aaud_internal.h"

#if defined(__wasm__) || defined(AAUD_WASM_HOST)

#define PAGE 65536u
#define MAX_PAGES 65535u
#define USED 0x61756421u
#define IDLE 0x69646c65u

typedef struct block {
    uint32_t size; /* with this header, a multiple of 16 */
    uint32_t state;
    uint32_t pad[2];
} block;

#ifdef __wasm__
extern uint8_t __heap_base;
static uint32_t first(void) { return ((uint32_t)&__heap_base + 15) & ~15u; }
static uint32_t pages(void) { return (uint32_t)__builtin_wasm_memory_size(0); }
static int grow(uint32_t more) { return __builtin_wasm_memory_grow(0, more) != (size_t)-1; }
static block *at(uint32_t pos) { return (block *)(uintptr_t)pos; }
static uint64_t position(const void *p) { return (uintptr_t)p; }
#else
extern uint8_t *aaud_test_memory; /* aligned to 16 */
uint32_t aaud_test_pages(void);
int aaud_test_grow(uint32_t more);
static uint32_t first(void) { return 1024; }
static uint32_t pages(void) { return aaud_test_pages(); }
static int grow(uint32_t more) { return aaud_test_grow(more); }
static block *at(uint32_t pos) { return (block *)(void *)(aaud_test_memory + pos); }
static uint64_t position(const void *p) { return (uint64_t)((uintptr_t)p - (uintptr_t)aaud_test_memory); }
void *aaud_wasm_alloc(size_t n); /* the public header has these for the module alone */
void aaud_wasm_free(void *p);
void aaud_wasm_reset(void);
#endif

static uint32_t top; /* the end of the last block; valid once ready is set, whatever its value */
static int ready;

/* gives everything back at once: no pointer from before may be used again */
void aaud_wasm_reset(void) {
    top = first();
    ready = 1;
}

/* aligned to 16; NULL when there is no more */
void *aaud_wasm_alloc(size_t n) {
    uint64_t need, end, have;
    uint32_t pos;
    block *b;
    if (!ready) aaud_wasm_reset();
    if (n > (uint64_t)MAX_PAGES * PAGE) return 0;
    need = ((uint64_t)n + (n ? 15 : 16)) / 16 * 16 + sizeof(block);
    for (pos = first(); pos < top; pos += b->size) {
        b = at(pos);
        if (b->state != IDLE) continue;
        while (pos + b->size < top && at(pos + b->size)->state == IDLE) {
            block *next = at(pos + b->size);
            b->size += next->size;
            next->state = 0;
        }
        if (b->size < need) continue;
        if (b->size > need) {
            block *rest = at(pos + (uint32_t)need);
            rest->size = b->size - (uint32_t)need;
            rest->state = IDLE;
            b->size = (uint32_t)need;
        }
        b->state = USED;
        return b + 1;
    }
    end = top + need;
    have = (uint64_t)pages() * PAGE;
    if (end > (uint64_t)MAX_PAGES * PAGE) return 0;
    if (end > have && !grow((uint32_t)((end - have + PAGE - 1) / PAGE))) return 0;
    b = at(top);
    b->size = (uint32_t)need;
    b->state = USED;
    top = (uint32_t)end;
    return b + 1;
}

/* NULL, what was freed before and what never came from here does nothing */
void aaud_wasm_free(void *p) {
    uint64_t pos = position(p);
    block *b;
    if (!p || !ready || pos % 16 || pos < first() + sizeof(block) || pos >= top) return;
    b = at((uint32_t)(pos - sizeof(block)));
    if (b->state == USED) b->state = IDLE;
}

void *aaud__alloc(size_t n) { return aaud_wasm_alloc(n); }
void aaud__release(void *p) { aaud_wasm_free(p); }

#ifdef __wasm__
/* where JavaScript finds the fields: docs/ARCHITECTURE.md says these numbers */
#define FIELD(type, field, offset) typedef char field##_is_at[offsetof(type, field) == (offset) ? 1 : -1]
FIELD(aaud_wav_info, rate, 0);
FIELD(aaud_wav_info, fmt, 8);
FIELD(aaud_wav_info, frame_bytes, 24);
FIELD(aaud_wav_info, data_offset, 40);
FIELD(aaud_wav_info, avail_frames, 64);
FIELD(aaud_meter_info, peak, 4);
FIELD(aaud_meter_info, clipped_samples, 24);
FIELD(aaud_meter_info, ch_peak, 32);
FIELD(aaud_meter_info, ch_clipped, 160);
typedef char wav_info_is_72[sizeof(aaud_wav_info) == 72 ? 1 : -1];
typedef char meter_info_is_224[sizeof(aaud_meter_info) == 224 ? 1 : -1];
#endif

#endif
