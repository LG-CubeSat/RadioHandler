#include "radio.h"
#include "radio_deframer.h"
#include "radio_driver.h"
#include "radio_queue.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

/*
the part of the radio code that is the same for any radio. the hardware is behind radio_driver.h.
radio_send queues into radio_queue.c, its tx thread frames each chunk in ccsds and calls send_packet.
radio_receive pulls whole ccsds packets out of the incoming bytes with radio_deframer.c.
*/

#define RX_TIMEOUT_MS 1000
#define INIT_RETRY_MS 1000       // don't hammer a missing module with reinit attempts

static const radio_driver_t *const driver = &radio_e22_driver; // point this at another driver to swap radios

/* lock order: init_lock -> tx_lock -> rx_lock */
static pthread_mutex_t init_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t tx_lock = PTHREAD_MUTEX_INITIALIZER; // keeps two senders' packets from interleaving
static pthread_mutex_t rx_lock = PTHREAD_MUTEX_INITIALIZER;
static atomic_int ready = 0;
static int init_attempted = 0;
static long last_init_ms = 0;
static radio_deframer_t rx_deframer; // holds a partial packet between radio_receive calls

static long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

/* opens the radio if it isn't open. retries after a failure, at most once per INIT_RETRY_MS */
static int ensure_ready(void)
{
    pthread_mutex_lock(&init_lock);
    if (!atomic_load(&ready)) {
        long now = now_ms();
        if (!init_attempted || now - last_init_ms >= INIT_RETRY_MS) {
            init_attempted = 1;
            last_init_ms = now;

            // nobody can be mid send/receive on the old fds while we swap them
            pthread_mutex_lock(&tx_lock);
            pthread_mutex_lock(&rx_lock);
            driver->close();
            radio_deframer_reset(&rx_deframer);
            atomic_store(&ready, driver->open() == 0);
            pthread_mutex_unlock(&rx_lock);
            pthread_mutex_unlock(&tx_lock);
        }
    }
    int ok = atomic_load(&ready);
    pthread_mutex_unlock(&init_lock);
    return ok ? 0 : -1;
}

/* called by the tx thread in radio_queue.c with one packet (<= 240 bytes) at a time */
static int send_packet(const uint8_t *data, size_t length)
{
    if (ensure_ready() != 0) return -1;

    pthread_mutex_lock(&tx_lock);
    int result = driver->send(data, length);
    pthread_mutex_unlock(&tx_lock);
    if (result != 0) atomic_store(&ready, 0); // retry by reopening after a disconnect
    return result;
}

static int queue(lg_ccsds_content_type_t content, const uint8_t *data, size_t length)
{
    // fail now instead of queueing data the radio can't send
    if (ensure_ready() != 0) return -1;

    return radio_queue_push(content, data, length, send_packet);
}

int radio_send(const uint8_t *data, size_t length)
{
    return queue(LG_CCSDS_CONTENT_RAW_TELEMETRY, data, length);
}

int radio_send_command(const uint8_t *data, size_t length)
{
    return queue(LG_CCSDS_CONTENT_COMMAND, data, length);
}

int radio_send_ssdv(const uint8_t *data, size_t length)
{
    return queue(LG_CCSDS_CONTENT_SSDV, data, length);
}

int radio_receive(uint8_t *buffer, uint16_t max_length)
{
    if (buffer == NULL || max_length == 0) return -1;

    uint8_t packet[RADIO_MAX_PACKET_SIZE];
    int packet_length = radio_receive_packet(packet, sizeof(packet));
    if (packet_length <= 0) return packet_length;

    lg_ccsds_profile_view_t view;
    lg_ccsds_profile_parse(packet, (size_t)packet_length, &view); // already checked by the deframer
    if (view.payload_length > max_length) return -1;

    memcpy(buffer, view.payload, view.payload_length);
    return (int)view.payload_length;
}

int radio_receive_packet(uint8_t *buffer, uint16_t max_length)
{
    if (buffer == NULL || max_length == 0) return -1;

    if (ensure_ready() != 0) return -1;

    pthread_mutex_lock(&rx_lock);

    uint8_t packet[RADIO_MAX_PACKET_SIZE];
    size_t packet_length = 0;
    long start = now_ms();
    long give_up = start + RX_TIMEOUT_MS + driver->rx_packet_max_ms; // hard stop even if garbage never ends
    int failed = 0;

    /* read one byte at a time into the deframer. it keeps partial packets between
       calls and uses the ccsds length to know where each packet ends */
    while (packet_length == 0) {
        long now = now_ms();
        if (now >= give_up) break;

        int wait_ms;
        if (radio_deframer_buffered(&rx_deframer) > 0) {
            wait_ms = driver->rx_gap_ms; // mid packet, the rest should be right behind
        } else {
            wait_ms = (int)(start + RX_TIMEOUT_MS - now);
            if (wait_ms <= 0) break; // timed out, nothing heard
        }

        uint8_t byte;
        int n = driver->read_byte(&byte, wait_ms);
        if (n < 0) {
            failed = 1;
            break;
        }
        if (n == 0) {
            // line went quiet in the middle of a packet.
            radio_stats_rx_skipped(radio_deframer_buffered(&rx_deframer));
            radio_deframer_reset(&rx_deframer);
            continue;
        }
        radio_deframer_push(&rx_deframer, byte);
        packet_length = radio_deframer_next(&rx_deframer, packet);
    }

    pthread_mutex_unlock(&rx_lock);

    if (failed) {
        fprintf(stderr, "[RADIO] receive failed, will reopen\n");
        atomic_store(&ready, 0); // reopen on the next call
        return -1;
    }
    if (packet_length == 0) return 0; // timed out, nothing heard
    if (packet_length > max_length) return -1;

    memcpy(buffer, packet, packet_length);
    return (int)packet_length;
}
