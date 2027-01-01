// checks the tx queue with a fake radio that fails on purpose, no hardware needed
#include "radio.h"
#include "radio_queue.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "%s:%d: %s failed\n", __FILE__, __LINE__, #expr); \
        exit(1); \
    } \
} while (0)

static atomic_long radio_back_at; // fake radio fails until this time
static uint8_t last[RADIO_MAX_PACKET_SIZE];
static size_t last_length;

static long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static int fake_send(const uint8_t *data, size_t length)
{
    memcpy(last, data, length);
    last_length = length;
    return now_ms() >= atomic_load(&radio_back_at) ? 0 : -1;
}

static void wait_for_queue(void)
{
    struct timespec ts = { .tv_sec = 0, .tv_nsec = 10000000L };
    for (int i = 0; i < 1000 && radio_queue_pending() != 0; i++) nanosleep(&ts, NULL);
    CHECK(radio_queue_pending() == 0);
}

int main(void)
{
    uint8_t ssdv[RADIO_MAX_PAYLOAD];
    for (size_t i = 0; i < sizeof(ssdv); i++) ssdv[i] = (uint8_t)i;
    radio_stats_t stats;

    // one ssdv packet has to fill exactly one radio packet
    CHECK(LG_CCSDS_SSDV_PACKET_SIZE == RADIO_MAX_PAYLOAD);
    CHECK(radio_queue_push(LG_CCSDS_CONTENT_SSDV, ssdv, 256, fake_send) == -1);

    // radio is gone for every attempt, so the packet gets dropped
    atomic_store(&radio_back_at, now_ms() + 60000);
    CHECK(radio_queue_push(LG_CCSDS_CONTENT_SSDV, ssdv, sizeof(ssdv), fake_send) == 0);
    wait_for_queue();
    radio_get_stats(&stats);
    CHECK(stats.packets_dropped == 1 && stats.packets_sent == 0);
    uint8_t dropped[RADIO_MAX_PACKET_SIZE];
    CHECK(last_length == sizeof(dropped));
    memcpy(dropped, last, sizeof(dropped));

    // the ground can still ask for it, and gets the same bytes
    atomic_store(&radio_back_at, 0);
    memset(last, 0, sizeof(last));
    CHECK(radio_resend(LG_CCSDS_APID_SSDV, 0) == 0);
    wait_for_queue();
    CHECK(last_length == sizeof(dropped) && memcmp(last, dropped, sizeof(dropped)) == 0);
    CHECK(radio_resend(LG_CCSDS_APID_SSDV, 1) == -1); // never sent

    // a disconnect of about a second shouldn't lose anything
    atomic_store(&radio_back_at, now_ms() + 1500);
    CHECK(radio_queue_push(LG_CCSDS_CONTENT_SSDV, ssdv, sizeof(ssdv), fake_send) == 0);
    wait_for_queue();
    radio_get_stats(&stats);
    CHECK(stats.packets_dropped == 1);
    CHECK(stats.packets_sent == 2 && stats.packets_resent == 1);
    return 0;
}
