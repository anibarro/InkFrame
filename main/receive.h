#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "qs_proto.h"

/* Receiving photos from a phone with Quick Share while the RECEIVE screen is open, one phone at a time:
 * - over Bluetooth, always: the frame advertises itself as a Quick Share receiver, the phone connects and
 *   sets the transfer up there, then joins a Wi-Fi hotspot the frame opens for it and sends the photos
 *   over that (no network or manual joining needed on either side);
 * - over the home Wi-Fi in wifi.txt on the card, when there is one: phones on that network find the frame
 *   with mDNS.
 * JPEG and PNG files are saved into /photos. Everything runs in its own task; the screen polls the status. */

#define RECEIVE_WIFI_FILE "/sdcard/wifi.txt"
#define RECEIVE_NAME "InkFrame" /* the name the phone shows */

typedef enum {
    RECEIVE_OFF,
    RECEIVE_STARTING,
    RECEIVE_READY,        /* visible to phones */
    RECEIVE_CONNECTED,    /* a phone is setting up a transfer: PIN once known */
    RECEIVE_RECEIVING,
    RECEIVE_FAILED,       /* could not start (see error) */
} receive_phase_t;

typedef enum {
    RECEIVE_WIFI_NONE,    /* no wifi.txt (or no network name in it) */
    RECEIVE_WIFI_JOINING,
    RECEIVE_WIFI_JOINED,
    RECEIVE_WIFI_FAILED,  /* see wifi_error */
} receive_wifi_t;

typedef struct {
    receive_phase_t phase;
    uint32_t version;        /* changes whenever anything below does */
    bool bluetooth;          /* advertising (or connected) over Bluetooth */
    receive_wifi_t wifi;
    char ssid[33];
    char ip[16];
    char wifi_error[32];
    const char *link;        /* how the phone is connected: "BLUETOOTH", "HOTSPOT" or "WI-FI" */
    char peer[64];
    char pin[5];
    char file[QS_NAME_BYTES];   /* being received */
    int64_t bytes_done, bytes_total;
    unsigned saved;             /* photos saved since the screen opened */
    char last_saved[QS_NAME_BYTES];
    char error[32];             /* the last problem, for the panel; empty if none */
    int64_t last_activity;      /* esp_timer time of the last connection or progress */
} receive_status_t;

/* Starts the service; the card must be mounted. */
bool receive_start(void);
void receive_status(receive_status_t *out);
/* Stops the service and turns the radios off; waits for the task to end. */
void receive_stop(void);
