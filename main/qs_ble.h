#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The Bluetooth LE side of receiving (NimBLE): advertises the Quick Share receiver service 0xFEF3, serves its
 * GATT characteristics and passes the weave packets a phone writes to the receive task, which answers with
 * qs_ble_notify. One phone at a time. Everything here runs only while the RECEIVE screen is open. */

typedef enum {
    QS_BLE_CONNECTED,    /* a phone connected */
    QS_BLE_PACKET,       /* it wrote a weave packet: data (free it), len */
    QS_BLE_DISCONNECTED, /* it is gone; advertising again. len 1: it looked like a Windows PC (see qs_ble.c) */
} qs_ble_event_type_t;

typedef struct {
    qs_ble_event_type_t type;
    uint8_t *data;
    size_t len;
} qs_ble_event_t;

/* Starts Bluetooth and advertises; advert is the 0xFEF3 service data (qs_ble_advertisement), also served
 * as the "slot 0" characteristic. */
bool qs_ble_start(const uint8_t *advert, size_t len);
/* Stops advertising, drops any phone and turns Bluetooth off. */
void qs_ble_stop(void);
/* The next event, if any. */
bool qs_ble_next(qs_ble_event_t *event);
/* Whether a phone is connected now. */
bool qs_ble_connected(void);
/* The largest notification the connection carries now (ATT MTU - 3). */
unsigned qs_ble_max_packet(void);
/* Notifies one packet to the connected phone, waiting a little for buffers. False if it could not. */
bool qs_ble_notify(const uint8_t *packet, size_t len);
/* Ends the connection with the phone (it goes on advertising). */
void qs_ble_disconnect(void);
