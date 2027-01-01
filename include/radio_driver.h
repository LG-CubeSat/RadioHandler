#ifndef RADIO_DRIVER_H
#define RADIO_DRIVER_H

#include <stddef.h>
#include <stdint.h>

/*
what a radio has to provide. to add one, write src/radio_<name>.c that fills this in
and point driver in radio.c at it. queueing, framing, resends and reconnecting
are already handled in radio.c and radio_queue.c.
radio.c does the locking: open and close never run during a send or read_byte,
but send and read_byte can run at the same time on different threads.
*/
typedef struct {
    int (*open)(void);   // open and configure. 0 = ready, -1 = failed (and cleaned up after itself)
    void (*close)(void); // has to be safe to call when nothing is open
    int (*send)(const uint8_t *data, size_t length); // one whole packet, returns when it's safe to send the next. 0 = sent
    int (*read_byte)(uint8_t *byte, int timeout_ms); // 1 = got a byte, 0 = timeout, -1 = error
    int rx_gap_ms;        // quiet this long mid packet = packet broke
    int rx_packet_max_ms; // extra time to finish a packet that already started
} radio_driver_t;

extern const radio_driver_t radio_e22_driver;

#endif
