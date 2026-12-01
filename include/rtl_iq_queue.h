#ifndef RTL_IQ_QUEUE_H
#define RTL_IQ_QUEUE_H

#include <complex.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define RTL_IQ_QUEUE_BLOCKS 8U

typedef struct {
    float complex *storage;
    size_t block_capacity;
    size_t sample_counts[RTL_IQ_QUEUE_BLOCKS];
    size_t read_index;
    size_t write_index;
    size_t block_count;
    bool finished;
    int32_t error;
    pthread_mutex_t lock;
    pthread_cond_t available;
} rtl_iq_queue_t;

typedef enum {
    RTL_IQ_QUEUE_OK = 0,
    RTL_IQ_QUEUE_TIMEOUT = 1,
    RTL_IQ_QUEUE_END = 2,
    RTL_IQ_QUEUE_ERROR_ARGUMENT = -20,
    RTL_IQ_QUEUE_ERROR_MEMORY = -21,
    RTL_IQ_QUEUE_ERROR_SYNC = -22,
    RTL_IQ_QUEUE_ERROR_FULL = -23,
    RTL_IQ_QUEUE_ERROR_CLOSED = -24
} rtl_iq_queue_status_t;

int32_t rtl_iq_queue_init(rtl_iq_queue_t *queue, size_t block_capacity);
int32_t rtl_iq_queue_push(const float complex *samples, size_t sample_count,
                          void *context);
int32_t rtl_iq_queue_take(rtl_iq_queue_t *queue, float complex *samples,
                          size_t capacity, size_t *sample_count);
void rtl_iq_queue_finish(rtl_iq_queue_t *queue, int32_t status);
int32_t rtl_iq_queue_error(rtl_iq_queue_t *queue);
void rtl_iq_queue_close(rtl_iq_queue_t *queue);

#endif
