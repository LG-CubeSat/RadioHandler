#include "rtl_iq_queue.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

int32_t rtl_iq_queue_init(rtl_iq_queue_t *queue, size_t block_capacity)
{
    if (queue == NULL || queue->storage != NULL || block_capacity == 0 ||
        block_capacity > SIZE_MAX / RTL_IQ_QUEUE_BLOCKS / sizeof(float complex)) {
        return RTL_IQ_QUEUE_ERROR_ARGUMENT;
    }

    *queue = (rtl_iq_queue_t){0};
    queue->storage = malloc(RTL_IQ_QUEUE_BLOCKS * block_capacity * sizeof(*queue->storage));
    if (queue->storage == NULL) return RTL_IQ_QUEUE_ERROR_MEMORY;

    if (pthread_mutex_init(&queue->lock, NULL) != 0) {
        free(queue->storage);
        queue->storage = NULL;
        return RTL_IQ_QUEUE_ERROR_SYNC;
    }
    if (pthread_cond_init(&queue->available, NULL) != 0) {
        pthread_mutex_destroy(&queue->lock);
        free(queue->storage);
        queue->storage = NULL;
        return RTL_IQ_QUEUE_ERROR_SYNC;
    }

    queue->block_capacity = block_capacity;
    return RTL_IQ_QUEUE_OK;
}

int32_t rtl_iq_queue_push(const float complex *samples, size_t sample_count,
                          void *context)
{
    rtl_iq_queue_t *queue = context;
    if (queue == NULL || samples == NULL || sample_count == 0 ||
        sample_count > queue->block_capacity) {
        return RTL_IQ_QUEUE_ERROR_ARGUMENT;
    }

    pthread_mutex_lock(&queue->lock);
    int32_t status = queue->error;
    if (status == RTL_IQ_QUEUE_OK) {
        if (queue->finished) {
            status = RTL_IQ_QUEUE_ERROR_CLOSED;
        } else if (queue->block_count == RTL_IQ_QUEUE_BLOCKS) {
            status = RTL_IQ_QUEUE_ERROR_FULL;
            queue->error = status;
        } else {
            size_t index = queue->write_index;
            memcpy(queue->storage + index * queue->block_capacity,
                   samples, sample_count * sizeof(*samples));
            queue->sample_counts[index] = sample_count;
            queue->write_index = (index + 1) % RTL_IQ_QUEUE_BLOCKS;
            queue->block_count++;
        }
        pthread_cond_signal(&queue->available);
    }
    pthread_mutex_unlock(&queue->lock);
    return status;
}

int32_t rtl_iq_queue_take(rtl_iq_queue_t *queue, float complex *samples,
                          size_t capacity, size_t *sample_count)
{
    if (queue == NULL || samples == NULL || sample_count == NULL ||
        capacity < queue->block_capacity) {
        return RTL_IQ_QUEUE_ERROR_ARGUMENT;
    }
    *sample_count = 0;

    struct timespec deadline;
    if (clock_gettime(CLOCK_REALTIME, &deadline) != 0) return RTL_IQ_QUEUE_ERROR_SYNC;
    deadline.tv_nsec += 100000000L;
    if (deadline.tv_nsec >= 1000000000L) {
        deadline.tv_sec++;
        deadline.tv_nsec -= 1000000000L;
    }

    pthread_mutex_lock(&queue->lock);
    int wait_status = 0;
    while (queue->block_count == 0 && !queue->finished &&
           queue->error == RTL_IQ_QUEUE_OK && wait_status == 0) {
        wait_status = pthread_cond_timedwait(&queue->available, &queue->lock, &deadline);
    }

    int32_t status = queue->error;
    if (status == RTL_IQ_QUEUE_OK) {
        if (queue->block_count > 0) {
            size_t index = queue->read_index;
            *sample_count = queue->sample_counts[index];
            memcpy(samples, queue->storage + index * queue->block_capacity,
                   *sample_count * sizeof(*samples));
            queue->read_index = (index + 1) % RTL_IQ_QUEUE_BLOCKS;
            queue->block_count--;
        } else if (queue->finished) {
            status = RTL_IQ_QUEUE_END;
        } else {
            status = wait_status == ETIMEDOUT ? RTL_IQ_QUEUE_TIMEOUT : RTL_IQ_QUEUE_ERROR_SYNC;
        }
    }
    pthread_mutex_unlock(&queue->lock);
    return status;
}

void rtl_iq_queue_finish(rtl_iq_queue_t *queue, int32_t status)
{
    pthread_mutex_lock(&queue->lock);
    queue->finished = true;
    if (queue->error == RTL_IQ_QUEUE_OK && status < 0) queue->error = status;
    pthread_cond_signal(&queue->available);
    pthread_mutex_unlock(&queue->lock);
}

int32_t rtl_iq_queue_error(rtl_iq_queue_t *queue)
{
    pthread_mutex_lock(&queue->lock);
    int32_t status = queue->error;
    pthread_mutex_unlock(&queue->lock);
    return status;
}

void rtl_iq_queue_close(rtl_iq_queue_t *queue)
{
    if (queue == NULL || queue->storage == NULL) return;
    pthread_cond_destroy(&queue->available);
    pthread_mutex_destroy(&queue->lock);
    free(queue->storage);
    *queue = (rtl_iq_queue_t){0};
}
