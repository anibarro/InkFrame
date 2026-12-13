#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The receiving side of Google's Quick Share (Nearby Share) over one TCP connection, as NearDrop and
 * rquickshare describe it: connection request, UKEY2 key exchange on P-256, then AES-256-CBC + HMAC-SHA256
 * secure messages carrying the sharing frames and the file chunks. Independent of ESP-IDF (only the PSA
 * crypto API of mbedTLS) so the whole exchange runs in the host tests against a simulated phone.
 *
 * The caller owns the socket: it reads each frame (a 4-byte big-endian length, then the message) and hands
 * the message to qs_session_frame, and calls qs_session_tick about once a second so the phone gets the
 * keep-alives it expects. */

#define QS_MAX_FILES 64
#define QS_NAME_BYTES 128
#define QS_MAX_FRAME (5 * 1024 * 1024) /* larger frames are a protocol error, as in NearDrop */

typedef enum {
    QS_WAIT_REQUEST,      /* connected, waiting for the connection request */
    QS_WAIT_CLIENT_INIT,
    QS_WAIT_CLIENT_FINISH,
    QS_WAIT_CONNECTION_RESPONSE,
    QS_WAIT_PAIRED_KEY,   /* encrypted from here on; the PIN is known */
    QS_WAIT_PAIRED_RESULT,
    QS_WAIT_INTRODUCTION,
    QS_RECEIVING,
    QS_FINISHED,          /* every accepted file arrived */
    QS_REJECTED,          /* nothing we can keep was offered, and the phone was told */
    QS_FAILED,
} qs_state_t;

/* Answers to the phone's offer, as the sharing protocol numbers them. */
typedef enum { QS_ACCEPT = 1, QS_REJECT = 2, QS_NOT_ENOUGH_SPACE = 3, QS_UNSUPPORTED = 4 } qs_answer_t;

typedef struct {
    char name[QS_NAME_BYTES]; /* as the phone sent it */
    char mime[48];
    int64_t payload_id;
    int64_t size;
    int64_t received;
    bool keep;                /* set by the offer callback: false drops the bytes as they arrive */
    bool open;                /* file_begin was called and file_end not yet */
    bool done;
} qs_file_t;

typedef struct qs_session qs_session_t;
typedef struct { int64_t id; uint8_t *data; size_t len, cap; } qs_bytes_t;

typedef struct {
    void *ctx;
    /* Sends bytes on the connection; false if the connection is gone. */
    bool (*send)(void *ctx, const uint8_t *data, size_t len);
    /* The phone offers files: mark the ones to keep and answer. Called once, after the PIN is known. */
    qs_answer_t (*offer)(void *ctx, qs_session_t *session);
    /* A kept file: its first bytes are about to arrive. False stops the transfer. */
    bool (*file_begin)(void *ctx, qs_file_t *file);
    bool (*file_data)(void *ctx, qs_file_t *file, const uint8_t *data, size_t len);
    /* After the last byte (complete) or when the transfer stops part way (not complete). */
    void (*file_end)(void *ctx, qs_file_t *file, bool complete);
    /* Something the screen shows changed: the state, the peer name, the PIN or the bytes received. */
    void (*changed)(void *ctx, const qs_session_t *session);
    /* Bandwidth upgrade (see qs_session_offer_hotspot): the old link has had its last message, send must
     * use the new connection from now on. Optional. */
    void (*switch_channel)(void *ctx);
} qs_callbacks_t;

/* A Wi-Fi network of our own that the phone can join to move the transfer off Bluetooth. */
typedef struct {
    char ssid[33];
    char password[65];
    char gateway[16];  /* our address on it, where the phone connects */
    int port;          /* TCP */
    int frequency;     /* MHz, or -1 */
} qs_hotspot_t;

typedef enum {
    QS_UPGRADE_NONE,
    QS_UPGRADE_OFFERED,     /* the phone has the hotspot's details */
    QS_UPGRADE_INTRODUCED,  /* it connected there and said who it is: winding down the old link */
    QS_UPGRADE_DONE,        /* the session runs on the new connection */
} qs_upgrade_t;

struct qs_session {
    /* Shown to the person. */
    qs_state_t state;
    char peer[64];            /* the phone's name */
    char pin[5];              /* four digits, also shown on the phone */
    char peer_id[5];          /* the phone's endpoint id this time */
    qs_upgrade_t upgrade;
    qs_file_t files[QS_MAX_FILES];
    unsigned file_count;
    int64_t bytes_total, bytes_done; /* of the kept files */
    const char *error;        /* why it failed, in capitals for the panel */

    /* Internal. */
    qs_callbacks_t cb;
    uint8_t *client_init, *server_init;
    size_t client_init_len, server_init_len;
    uint8_t commitment[64];
    uint32_t private_key;     /* psa_key_id_t */
    uint32_t encrypt_key, decrypt_key;
    uint8_t send_hmac[32], recv_hmac[32];
    int32_t send_seq, recv_seq;
    bool encrypted;
    qs_bytes_t bytes[2];      /* sharing frames being put together */
    uint32_t ticks_since_send;
    qs_hotspot_t hotspot;
    bool offer_hotspot;
    bool (*send_new)(void *ctx, const uint8_t *data, size_t len);
    void *send_new_ctx;
};

/* Once, before any session (it starts the PSA crypto). */
bool qs_crypto_init(void);
void qs_session_init(qs_session_t *s, const qs_callbacks_t *cb);
/* One received message without its length prefix. False once the connection should close: finished,
 * rejected or failed (see state). */
bool qs_session_frame(qs_session_t *s, const uint8_t *frame, size_t len);
/* About once a second: sends the keep-alives. False if sending failed. */
bool qs_session_tick(qs_session_t *s);
/* Before the handshake: once the session is encrypted, offer the phone this hotspot to carry on over
 * (Nearby's bandwidth upgrade, WIFI_HOTSPOT medium). Then the phone joins it, opens a TCP connection to
 * gateway:port and sends one plaintext frame there: hand it to qs_session_upgrade_intro. */
void qs_session_offer_hotspot(qs_session_t *s, const qs_hotspot_t *hotspot);
/* The first frame (without its length prefix) on a new connection while an upgrade is offered. True if it
 * is this phone introducing itself: it is acknowledged through send_new and the old link is wound down
 * (the session calls switch_channel when it is time to use send_new's connection: read nothing from it
 * until then). False: not ours, close that connection; the session carries on unchanged. */
bool qs_session_upgrade_intro(qs_session_t *s, const uint8_t *frame, size_t len,
                              bool (*send_new)(void *ctx, const uint8_t *data, size_t len), void *new_ctx);
/* The phone did not finish winding down the old link in time: switch anyway. */
void qs_session_upgrade_finish(qs_session_t *s);
/* Tells the phone we are going (best effort) and closes any file still open. */
void qs_session_close(qs_session_t *s);
/* Frees the keys and buffers; ends a file still open as incomplete. */
void qs_session_free(qs_session_t *s);

/* The PIN Quick Share shows on both devices for a 32-byte UKEY2 authentication string. */
void qs_pin_from_auth(const uint8_t auth[32], char pin[5]);
/* HKDF-SHA256 (RFC 5869). */
bool qs_hkdf(const uint8_t *salt, size_t salt_len, const uint8_t *ikm, size_t ikm_len, const uint8_t *info,
             size_t info_len, uint8_t *out, size_t out_len);
bool qs_hmac_sha256(const uint8_t key[32], const uint8_t *data, size_t len, uint8_t out[32]);

/* Advertising: the mDNS instance name and the "n" TXT value, both URL-safe base64 without padding.
 * endpoint_id is 4 alphanumeric characters; device_type 3 is a laptop's icon. */
void qs_service_name(const char endpoint_id[4], char out[16]);
void qs_endpoint_info(uint8_t device_type, const char *name, const uint8_t random16[16], char *out, size_t size);
size_t qs_base64url(const uint8_t *data, size_t len, char *out, size_t size);

/* Whether an offered file is a photo the frame can show (JPEG or PNG, by type or name). */
bool qs_is_photo(const qs_file_t *file);
/* A file name for the card: the phone's name without folders or characters FAT refuses, with a
 * .jpg or .png extension. */
void qs_card_name(const qs_file_t *file, char *out, size_t size);

/* The Wi-Fi network from wifi.txt on the card: "ssid=..." and "password=..." lines (also "name", "network",
 * "pass", "psk", in any case, with = or :), or just the name on the first line and the password on the
 * second. Spaces around the values are dropped. False when no network name is found. */
bool qs_parse_wifi(const char *text, char ssid[33], char password[65]);
