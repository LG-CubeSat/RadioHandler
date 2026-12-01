#include "rtl_iq_bridge.h"
#include "rtl_iq_queue.h"

#include <errno.h>
#include <fcntl.h>
#include <float.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

_Static_assert(CHAR_BIT == 8 && sizeof(float) == 4 && FLT_RADIX == 2 &&
               FLT_MANT_DIG == 24 && FLT_MAX_EXP == 128, "float32 required");
_Static_assert(sizeof(float complex) == 2 * sizeof(float), "packed complex float required");

typedef struct {
    rtl_capture_state_t capture;
    rtl_iq_bridge_state_t bridge;
    rtl_iq_queue_t queue;
    atomic_bool capture_done;
    int32_t bridge_status;
} iq_stream_t;

static volatile sig_atomic_t interrupted;

static void handle_stop(int signal_number)
{
    (void)signal_number;
    interrupted = 1;
}

static bool read_integer(const char *text, int64_t minimum, int64_t maximum, int64_t *value)
{
    errno = 0;
    char *end;
    long long number = strtoll(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0' ||
        number < minimum || number > maximum) return false;

    *value = number;
    return true;
}

static bool read_settings(int argc, char **argv, rtl_capture_config_t *capture,
                          rtl_iq_bridge_config_t *dsp)
{
    int64_t center, rate, bandwidth, index, ppm, gain = 0, cutoff, shift, taps;
    if (argc != 10 ||
        !read_integer(argv[1], 1, UINT32_MAX, &center) ||
        !read_integer(argv[2], 1, UINT32_MAX, &rate) ||
        !read_integer(argv[3], 1, UINT32_MAX, &bandwidth) ||
        !read_integer(argv[4], 0, UINT32_MAX, &index) ||
        !read_integer(argv[5], -488, 488, &ppm) ||
        !read_integer(argv[7], 0, UINT32_MAX, &cutoff) ||
        !read_integer(argv[8], INT32_MIN, INT32_MAX, &shift) ||
        !read_integer(argv[9], 3, DSP_MAX_TAPS, &taps)) return false;

    bool automatic_gain = strcmp(argv[6], "auto") == 0;
    if (!automatic_gain && !read_integer(argv[6], INT32_MIN, INT32_MAX, &gain)) return false;
    if (bandwidth >= rate || taps % 2 == 0 || (shift != 0 && cutoff == 0)) return false;

    *capture = (rtl_capture_config_t){
        .device_index = (uint32_t)index,
        .center_frequency_hz = (uint32_t)center,
        .sample_rate_hz = (uint32_t)rate,
        .frequency_correction_ppm = (int32_t)ppm,
        .automatic_gain = automatic_gain,
        .gain_tenths_db = (int32_t)gain,
        .usb_buffer_size_bytes = 65536U
    };
    *dsp = (rtl_iq_bridge_config_t){
        .bandwidth_hz = (double)bandwidth,
        .tap_count = (size_t)taps,
        .cutoff_frequency_hz = (double)cutoff,
        .dsp_enabled = cutoff != 0,
        .frequency_offset_hz = (float)shift
    };
    return true;
}

static void *capture_iq(void *context)
{
    iq_stream_t *stream = context;
    stream->bridge_status = rtl_iq_bridge_run(&stream->bridge, &stream->capture);
    rtl_iq_queue_finish(&stream->queue, stream->bridge_status);
    atomic_store(&stream->capture_done, true);
    return NULL;
}

static bool write_output(const void *data, size_t length, rtl_iq_queue_t *queue)
{
    const unsigned char *bytes = data;
    while (length > 0) {
        if (interrupted || rtl_iq_queue_error(queue) < 0) return false;

        ssize_t written = write(STDOUT_FILENO, bytes, length);
        if (written > 0) {
            bytes += (size_t)written;
            length -= (size_t)written;
        } else if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd output = {.fd = STDOUT_FILENO, .events = POLLOUT};
            if (poll(&output, 1, 100) < 0 && errno != EINTR) {
                perror("IQ output poll");
                return false;
            }
        } else if (written == 0 || errno != EINTR) {
            if (written < 0) perror("IQ output write");
            return false;
        }
    }
    return true;
}

static bool wait_for_decoder(void)
{
    struct pollfd input = {.fd = STDIN_FILENO, .events = POLLIN};
    while (!interrupted) {
        int ready = poll(&input, 1, 100);
        if (ready < 0 && errno != EINTR) break;
        if (ready <= 0) continue;

        unsigned char start;
        ssize_t count = read(STDIN_FILENO, &start, 1);
        if (count < 0 && errno == EINTR) continue;
        if (count == 1 && start == 1) return true;
        break;
    }
    return false;
}

static bool write_stream(iq_stream_t *stream, float complex *samples)
{
    while (!interrupted) {
        size_t count;
        int32_t status = rtl_iq_queue_take(&stream->queue, samples,
                                           stream->bridge.output_capacity, &count);
        if (status == RTL_IQ_QUEUE_TIMEOUT) continue;
        if (status == RTL_IQ_QUEUE_END) return true;
        if (status != RTL_IQ_QUEUE_OK) {
            if (status == RTL_IQ_QUEUE_ERROR_FULL) {
                fprintf(stderr, "IQ queue filled; ending this capture segment\n");
            } else {
                fprintf(stderr, "IQ stream stopped with status %d\n", (int)status);
            }
            return false;
        }
        if (!write_output(samples, count * sizeof(*samples), &stream->queue)) return false;
    }
    return true;
}

int main(int argc, char **argv)
{
    rtl_capture_config_t config;
    rtl_iq_bridge_config_t dsp;
    if (!read_settings(argc, argv, &config, &dsp)) {
        fprintf(stderr, "Usage: %s CENTER_HZ RATE_HZ BW_HZ DEVICE PPM GAIN_OR_auto "
                        "CUTOFF_HZ SHIFT_HZ TAPS\n", argv[0]);
        return EXIT_FAILURE;
    }

    const uint32_t byte_order = 1;
    if (*(const unsigned char *)&byte_order != 1 || isatty(STDOUT_FILENO)) {
        fprintf(stderr, "IQ output requires a little-endian host and a pipe or file\n");
        return EXIT_FAILURE;
    }

    struct sigaction action = {.sa_handler = handle_stop};
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGINT, &action, NULL) != 0 ||
        sigaction(SIGTERM, &action, NULL) != 0 || signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
        perror("IQ signal setup");
        return EXIT_FAILURE;
    }
    int flags = fcntl(STDOUT_FILENO, F_GETFL);
    if (flags < 0 || fcntl(STDOUT_FILENO, F_SETFL, flags | O_NONBLOCK) < 0) {
        perror("IQ output setup");
        return EXIT_FAILURE;
    }

    iq_stream_t stream = {0};
    atomic_init(&stream.capture_done, false);
    int32_t status = rtl_capture_open(&stream.capture, &config);
    if (status != RTL_CAPTURE_OK) {
        fprintf(stderr, "RTL-SDR: %s\n", rtl_capture_status_string(status));
        fcntl(STDOUT_FILENO, F_SETFL, flags);
        return EXIT_FAILURE;
    }

    int result = EXIT_FAILURE;
    if (!dsp.dsp_enabled) dsp.cutoff_frequency_hz = stream.capture.actual_sample_rate_hz / 4.0;
    status = rtl_iq_bridge_init(&stream.bridge, &stream.capture, &dsp,
                                rtl_iq_queue_push, &stream.queue);
    if (status != RTL_IQ_BRIDGE_OK) {
        fprintf(stderr, "IQ bridge: %s\n", rtl_iq_bridge_status_string(status));
        goto close_capture;
    }

    size_t capacity = stream.bridge.output_capacity;
    status = rtl_iq_queue_init(&stream.queue, capacity);
    if (status != RTL_IQ_QUEUE_OK) {
        fprintf(stderr, "Cannot initialize IQ queue: %d\n", (int)status);
        goto close_bridge;
    }

    float complex *samples = malloc(capacity * sizeof(*samples));
    if (samples == NULL) {
        perror("IQ output buffer");
        goto close_queue;
    }

    unsigned char header[12] = {'I', 'Q', 'F', '1'};
    memcpy(header + 4, &stream.capture.actual_sample_rate_hz, 4);
    memcpy(header + 8, &stream.capture.actual_center_frequency_hz, 4);
    if (!write_output(header, sizeof(header), &stream.queue)) goto free_samples;
    if (!wait_for_decoder()) {
        if (interrupted) result = EXIT_SUCCESS;
        else fprintf(stderr, "IQ decoder closed before starting capture\n");
        goto free_samples;
    }

    sigset_t stop_signals, old_mask;
    sigemptyset(&stop_signals);
    sigaddset(&stop_signals, SIGINT);
    sigaddset(&stop_signals, SIGTERM);
    if (pthread_sigmask(SIG_BLOCK, &stop_signals, &old_mask) != 0) {
        fprintf(stderr, "Cannot prepare capture thread signal mask\n");
        goto free_samples;
    }

    pthread_t thread;
    int thread_status = pthread_create(&thread, NULL, capture_iq, &stream);
    pthread_sigmask(SIG_SETMASK, &old_mask, NULL);
    if (thread_status != 0) {
        fprintf(stderr, "Cannot start capture thread: %s\n", strerror(thread_status));
        goto free_samples;
    }

    bool written = write_stream(&stream, samples);
    const struct timespec retry = {.tv_nsec = 10000000L};
    while (!atomic_load(&stream.capture_done)) {
        rtl_capture_request_stop(&stream.capture);
        nanosleep(&retry, NULL);
    }
    pthread_join(thread, NULL);

    if (stream.bridge_status != RTL_IQ_BRIDGE_OK) {
        fprintf(stderr, "IQ bridge: %s (capture %d, pipeline %d, sink %d)\n",
                rtl_iq_bridge_status_string(stream.bridge_status),
                (int)stream.bridge.last_capture_status, (int)stream.bridge.last_pipeline_status,
                (int)stream.bridge.last_sink_status);
    } else if (written || interrupted) {
        result = EXIT_SUCCESS;
    }

free_samples:
    free(samples);
close_queue:
    rtl_iq_queue_close(&stream.queue);
close_bridge:
    rtl_iq_bridge_close(&stream.bridge);
close_capture:
    rtl_capture_close(&stream.capture);
    fcntl(STDOUT_FILENO, F_SETFL, flags);
    return result;
}
