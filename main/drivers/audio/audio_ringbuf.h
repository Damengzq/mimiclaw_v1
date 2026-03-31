/**
 * @file audio_ringbuf.h
 * @brief Lock-free single-producer single-consumer (SPSC) PCM ring buffer.
 *
 * Bridge between the I2S capture task (Core 0) and the ASR/Agent consumer
 * (Core 1).  The buffer holds signed 16-bit mono PCM samples.
 *
 * Memory: allocated in internal SRAM (MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA)
 *         to ensure DMA safety and cache-coherent access from both cores.
 *
 * Thread model: SPSC — producer (Core 0) calls audio_ringbuf_push(),
 *               consumer (Core 1) calls audio_ringbuf_pop() or
 *               audio_ringbuf_read().  No mutex needed; only the head/tail
 *               indices are shared and each side only writes one of them.
 *
 * Overflow: oldest samples are silently dropped when the producer wraps
 *           faster than the consumer can drain.
 *
 * Reference: FreeRTOS StreamBuffer (src/stream_buffer.c) SPSC pattern.
 */

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <esp_err.h>

/**
 * @brief Opaque ring buffer handle.
 */
typedef struct audio_ringbuf audio_ringbuf_t;

/**
 * @brief Audio format metadata stored in the ring buffer.
 */
typedef struct {
    uint32_t sample_rate_hz;
    uint8_t  bits_per_sample;   /* always 16 for now */
    uint8_t  channels;          /* always 1 (mono) */
    uint8_t  mono_channel;      /* 0=RIGHT slot, 1=LEFT slot (ES7210) */
} audio_ringbuf_format_t;

/**
 * @brief Create a ring buffer.
 *
 * @param capacity_words  Number of int16_t samples the buffer holds.
 *                        Rounded up to the next power of 2 internally.
 * @return Handle or NULL on allocation failure.
 */
audio_ringbuf_t *audio_ringbuf_create(size_t capacity_words);

/**
 * @brief Destroy a ring buffer and free its memory.
 */
void audio_ringbuf_destroy(audio_ringbuf_t *rb);

/**
 * @brief Push samples into the ring buffer (producer side — call from Core 0).
 *
 * @param rb    Ring buffer handle.
 * @param data  Source sample array.
 * @param n     Number of samples in `data`.
 * @return      Number of samples actually written (may be less than `n` if
 *              the buffer is full; overflow samples are dropped silently).
 */
size_t audio_ringbuf_push(audio_ringbuf_t *rb, const int16_t *data, size_t n);

/**
 * @brief Read available samples without removing them (non-destructive peek).
 *
 * @param rb    Ring buffer handle.
 * @param data  Destination buffer (must be at least `n` elements).
 * @param n     Maximum number of samples to read.
 * @return      Number of samples copied.
 */
size_t audio_ringbuf_peek(const audio_ringbuf_t *rb, int16_t *data, size_t n);

/**
 * @brief Pop (consume) samples from the ring buffer (consumer side).
 *
 * @param rb    Ring buffer handle.
 * @param data  Destination buffer (must be at least `n` elements).
 * @param n     Maximum number of samples to consume.
 * @return      Number of samples actually consumed.
 */
size_t audio_ringbuf_pop(audio_ringbuf_t *rb, int16_t *data, size_t n);

/**
 * @brief Number of samples currently available to consume.
 */
size_t audio_ringbuf_available(const audio_ringbuf_t *rb);

/**
 * @brief Total capacity in samples.
 */
size_t audio_ringbuf_capacity(const audio_ringbuf_t *rb);

/**
 * @brief Flush (discard) all buffered samples.
 */
void audio_ringbuf_flush(audio_ringbuf_t *rb);

/**
 * @brief Check if the ring buffer is empty.
 */
bool audio_ringbuf_is_empty(const audio_ringbuf_t *rb);

/**
 * @brief Check if the ring buffer overflowed since the last call.
 *
 * Sets the overflow flag to false after reading.
 */
bool audio_ringbuf_overflow_take(audio_ringbuf_t *rb);

/**
 * @brief Fill a human-readable info string (for CLI status display).
 *
 * @param rb    Ring buffer handle.
 * @param buf   Output buffer.
 * @param len   Buffer length.
 */
void audio_ringbuf_describe(const audio_ringbuf_t *rb, char *buf, size_t len);
