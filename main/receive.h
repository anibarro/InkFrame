#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "qs_proto.h"

/* Receiving photos from a phone with Quick Share while the RECEIVE screen is open: joins the Wi-Fi network in
 * wifi.txt on the card, shows up in the phone's share sheet (mDNS), takes one phone at a time and saves the
 * JPEG and PNG files it sends into /photos. Everything runs in its own task; the screen polls the status. */

#define RECEIVE_WIFI_FILE "/sdcard/wifi.txt"
#define RECEIVE_NAME "InkFrame" /* the name the phone shows */

typedef enum {
    RECEIVE_OFF,
    RECEIVE_NO_WIFI_FILE, /* wifi.txt missing or without a network name */
    RECEIVE_JOINING,      /* connecting to the network */
    RECEIVE_NO_WIFI,      /* the network did not let us in (see error) */
    RECEIVE_READY,        /* visible to phones on the same network */
    RECEIVE_CONNECTED,    /* a phone is setting up a transfer: PIN once known */
    RECEIVE_RECEIVING,
    RECEIVE_FAILED,       /* could not start (see error) */
} receive_phase_t;

typedef struct {
    receive_phase_t phase;
    uint32_t version;        /* changes whenever anything below does */
    char ssid[33];
    char ip[16];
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
/* Stops the service and turns the radio off; waits for the task to end. */
void receive_stop(void);
