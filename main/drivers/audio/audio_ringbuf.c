/**
 * @file audio_ringbuf.c
 * @brief Lock-free SPSC PCM ring buffer implementation.
 *
 * See audio_ringbuf.h for design notes.
 *
 * Thread safety: SPSC (single-producer single-consumer).
 * Producer (Core 0) writes write_idx and reads read_idx.
 * Consumer (Core 1) writes read_idx  and reads write_idx.
 * On ESP32-S3, aligned 32-bit loads/stores are atomic, so no mutex is needed.
 * Overflow detection uses a bool flag that is written by producer, read+cleared
 * by consumer — also safe (non-simultaneous, single-writer each side).
 */

#include "audio_ringbuf.h"
#include <string.h>
#include <esp_log.h>
#include <esp_heap_caps.h>

static const char *TAG = "audio_ringbuf";

/* ------------------------------------------------------------------ */
/*  Internal structure                                                  */
/* ------------------------------------------------------------------ */

struct audio_ringbuf {
    /* Buffer — must be MALLOC_CAP_INTERNAL so both cores can DMA through it.
     * Size is always a power of 2 for fast AND-based wrap. */
    int16_t              *buf;
    size_t               capacity;      /* total slots (power of 2) */
    size_t               capacity_mask; /* capacity - 1 (for AND-based wrap) */

    /* SPSC indices — each is only written by one side:
     *   write_idx: producer (Core 0) writes; consumer reads
     *   read_idx:  consumer (Core 1) writes; producer reads
     * Aligned 32-bit volatile so reads/writes are atomic on Xtensa LX7. */
    volatile uint32_t    write_idx;
    volatile uint32_t    read_idx;

    /* Overflow flag — set by producer (single-writer), cleared by consumer */
    volatile bool        overflow;
};

/* ------------------------------------------------------------------ */
/*  Utilities                                                          */
/* ------------------------------------------------------------------ */

/* Round up n to the next power of 2.  Used to make capacity a clean mask. */
static size_t next_pow2(size_t n)
{
    if (n == 0) return 1;
    n--;
    n |= n >> 1;
    n |= n >> 2;
    n |= n >> 4;
    n |= n >> 8;
    n |= n >> 16;
    n |= n >> 32;
    return n + 1;
}

/* ------------------------------------------------------------------ */
/*  Public API                                                          */
/* ------------------------------------------------------------------ */

audio_ringbuf_t *audio_ringbuf_create(size_t capacity_words)
{
    if (capacity_words == 0) {
        ESP_LOGE(TAG, "capacity_words must be > 0");
        return NULL;
    }

    size_t cap = next_pow2(capacity_words);

    /* Allocate in internal SRAM — DMA-safe, cache-coherent across cores */
    int16_t *buf = (int16_t *)heap_caps_calloc(cap, sizeof(int16_t),
                                                MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    if (buf == NULL) {
        ESP_LOGE(TAG, "Failed to allocate %u words of internal SRAM", (unsigned)cap);
        return NULL;
    }

    audio_ringbuf_t *rb = (audio_ringbuf_t *)heap_caps_calloc(1, sizeof(audio_ringbuf_t),
                                                               MALLOC_CAP_INTERNAL);
    if (rb == NULL) {
        free(buf);
        ESP_LOGE(TAG, "Failed to allocate ringbuf struct");
        return NULL;
    }

    rb->buf           = buf;
    rb->capacity      = cap;
    rb->capacity_mask = cap - 1;
    rb->write_idx     = 0;
    rb->read_idx      = 0;
    rb->overflow      = false;

    ESP_LOGI(TAG, "Ring buffer created: %u words (pow2=%u), mask=0x%X",
             (unsigned)capacity_words, (unsigned)cap, (unsigned)rb->capacity_mask);
    ESP_LOGI(TAG, "  buf @ %p, %u bytes, caps=INTERNAL|DMA",
             (void *)buf, (unsigned)(cap * sizeof(int16_t)));

    return rb;
}

void audio_ringbuf_destroy(audio_ringbuf_t *rb)
{
    if (rb == NULL) return;
    free(rb->buf);
    free(rb);
}

size_t audio_ringbuf_push(audio_ringbuf_t *rb, const int16_t *data, size_t n)
{
    if (rb == NULL || data == NULL || n == 0) return 0;

    /* SPSC: only producer writes write_idx; only consumer writes read_idx.
     * Aligned 32-bit read of write_idx is atomic. */
    uint32_t write_idx = rb->write_idx;
    uint32_t read_idx  = rb->read_idx;
    size_t   free      = rb->capacity - (write_idx - read_idx);

    if (n > free) {
        /* Overflow — drop oldest samples by advancing read_idx */
        rb->read_idx = write_idx - free + (n - free);
        rb->overflow = true;
        n = free;
    }

    if (n == 0) return 0;

    /* Write samples, handling wrap with AND-mask (fast modulo) */
    for (size_t i = 0; i < n; i++) {
        rb->buf[(write_idx + i) & rb->capacity_mask] = data[i];
    }
    /* Memory barrier not strictly required here because the buf write above
     * establishes program order with the write_idx store below. */
    rb->write_idx = write_idx + n;

    return n;
}

size_t audio_ringbuf_peek(const audio_ringbuf_t *rb, int16_t *data, size_t n)
{
    if (rb == NULL || data == NULL || n == 0) return 0;

    uint32_t write_idx = rb->write_idx;
    uint32_t read_idx  = rb->read_idx;
    size_t   avail     = write_idx - read_idx;
    if (n > avail) n = avail;

    for (size_t i = 0; i < n; i++) {
        data[i] = rb->buf[(read_idx + i) & rb->capacity_mask];
    }
    /* read_idx unchanged — non-destructive peek */

    return n;
}

size_t audio_ringbuf_pop(audio_ringbuf_t *rb, int16_t *data, size_t n)
{
    if (rb == NULL || data == NULL || n == 0) return 0;

    uint32_t write_idx = rb->write_idx;
    uint32_t read_idx  = rb->read_idx;
    size_t   avail     = write_idx - read_idx;
    if (n > avail) n = avail;

    for (size_t i = 0; i < n; i++) {
        data[i] = rb->buf[(read_idx + i) & rb->capacity_mask];
    }
    rb->read_idx = read_idx + n;

    return n;
}

size_t audio_ringbuf_available(const audio_ringbuf_t *rb)
{
    if (rb == NULL) return 0;
    return rb->write_idx - rb->read_idx;
}

size_t audio_ringbuf_capacity(const audio_ringbuf_t *rb)
{
    return rb ? rb->capacity : 0;
}

void audio_ringbuf_flush(audio_ringbuf_t *rb)
{
    if (rb == NULL) return;
    rb->read_idx  = rb->write_idx;
    rb->overflow  = false;
}

bool audio_ringbuf_is_empty(const audio_ringbuf_t *rb)
{
    return audio_ringbuf_available(rb) == 0;
}

bool audio_ringbuf_overflow_take(audio_ringbuf_t *rb)
{
    if (rb == NULL) return false;
    bool v = rb->overflow;
    rb->overflow = false;
    return v;
}

void audio_ringbuf_describe(const audio_ringbuf_t *rb, char *buf, size_t len)
{
    if (rb == NULL || buf == NULL) {
        if (buf) buf[0] = '\0';
        return;
    }
    size_t avail = rb->write_idx - rb->read_idx;
    snprintf(buf, len, "cap=%u words, used=%u (%.1f%%), overflow=%s",
             (unsigned)rb->capacity,
             (unsigned)avail,
             (float)avail * 100.0f / rb->capacity,
             rb->overflow ? "YES" : "no");
}
