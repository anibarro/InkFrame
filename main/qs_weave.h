#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Quick Share over Bluetooth LE, as phones do it when there is no Wi-Fi network: the frame advertises the
 * Nearby service 0xFEF3, the phone connects to its GATT server and runs the "weave" socket over two
 * characteristics (it writes packets to one, we notify packets on the other). Inside that socket travel the
 * same [4-byte length][message] frames as over TCP, so qs_proto runs unchanged on top.
 *
 * This part is independent of the Bluetooth stack: it turns written packets into frames and frames into
 * packets to notify. Layout from Google's nearby sources as rquickshare's BLE receiver (Martin Alderson)
 * documents it, verified there against a Pixel. */

#define QS_WEAVE_MIN_PACKET 20
#define QS_WEAVE_MAX_PACKET 509

typedef struct {
    void *ctx;
    /* One packet to notify to the phone; false if the link is gone. */
    bool (*notify)(void *ctx, const uint8_t *packet, size_t len);
    /* One complete message from the phone, without its length prefix; false stops the socket. */
    bool (*frame)(void *ctx, const uint8_t *frame, size_t len);
} qs_weave_cb_t;

typedef struct {
    qs_weave_cb_t cb;
    bool connected;           /* the phone's connection request was confirmed */
    bool closed;              /* the phone said goodbye on the socket */
    unsigned packet_size;     /* agreed bytes per packet, header included */
    unsigned max_packet;      /* the most the link carries (ATT MTU - 3) */
    uint8_t counter;          /* of the packets we send */
    uint8_t *in;              /* message being put together */
    size_t in_len, in_cap;
    uint8_t *out;             /* frame bytes from the session waiting to be complete */
    size_t out_len, out_cap;
} qs_weave_t;

/* max_packet: the largest notification the link carries (ATT MTU - 3), at least QS_WEAVE_MIN_PACKET. */
void qs_weave_init(qs_weave_t *w, const qs_weave_cb_t *cb, unsigned max_packet);
void qs_weave_free(qs_weave_t *w);
/* A packet the phone wrote. False once the socket is over (error, or the phone disconnected it). */
bool qs_weave_input(qs_weave_t *w, const uint8_t *packet, size_t len);
/* Bytes the session sends (length prefixes and messages, in any pieces): each complete frame goes out as
 * packets. False if the link is gone or the frame is not valid. Usable as qs_callbacks_t.send. */
bool qs_weave_send(void *weave, const uint8_t *data, size_t len);

/* The 0xFEF3 service data: who we are, for the advertisement and the GATT "slot 0" characteristic.
 * endpoint_id as in the mDNS name; device_type 3 is a laptop's icon; random16 two salt bytes and the
 * metadata-key hash (random is fine); token two random bytes. Returns the length, 0 if out is too small. */
size_t qs_ble_advertisement(const char endpoint_id[4], uint8_t device_type, const char *name, const uint8_t random16[16],
                            const uint8_t token[2], uint8_t *out, size_t size);

#define QS_BLE_HEADER_LEN 17
/* The short (legacy) 0xFEF3 service data: Nearby's version 2 advertisement header. It tells a scanner that
 * can't read extended advertisements which services we offer (a bloom filter of "NearbySharing" and a random
 * decoy id) and to connect and read the full advertisement from the GATT "slot 0" characteristic.
 * dummy_id is 128 random bytes; extended says whether the full advertisement is also advertised. */
bool qs_ble_header(const uint8_t *advert, size_t advert_len, const uint8_t dummy_id[128], bool extended,
                   uint8_t out[QS_BLE_HEADER_LEN]);
