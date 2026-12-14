#include "receive.h"
#include "qs_ble.h"
#include "qs_mdns.h"
#include "qs_proto.h"
#include "qs_weave.h"
#include "storage.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static const char *TAG = "receive";

#define JOIN_TIMEOUT_US (30 * 1000000LL)
#define JOIN_RETRIES 5
#define TEMP_FILE STORAGE_PHOTOS "/.receiving"
#define SPACE_MARGIN (1024 * 1024) /* leave a little room on the card */
#define SILENT_PHONE_US (30 * 1000000LL) /* a phone that says nothing for this long is gone (it keeps alive every 10 s) */
#define WIND_DOWN_US (5 * 1000000LL)     /* the phone has this long to let go of Bluetooth after joining the hotspot */
#define HOTSPOT_CHANNEL 6                /* when the home Wi-Fi does not decide it */

static SemaphoreHandle_t lock;
static receive_status_t status;
static TaskHandle_t task;
static volatile bool stopping;
static SemaphoreHandle_t finished; /* given by the task as it ends */
static EventGroupHandle_t wifi_events;
#define GOT_IP BIT0
#define DISCONNECTED BIT1
static volatile uint8_t disconnect_reason;
static int listener = -1; /* TCP, on every network we are on */

/* ---- Status ---- */

static void update(void (*change)(receive_status_t *s, const void *arg), const void *arg)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    change(&status, arg);
    ++status.version;
    xSemaphoreGive(lock);
}

static void set_phase_fn(receive_status_t *s, const void *arg) { s->phase = *(const receive_phase_t *)arg; }
static void set_phase(receive_phase_t phase) { update(set_phase_fn, &phase); }
static void set_error_fn(receive_status_t *s, const void *arg) { snprintf(s->error, sizeof(s->error), "%s", (const char *)arg); }
static void set_error(const char *text) { update(set_error_fn, text); }
static void set_link_fn(receive_status_t *s, const void *arg) { s->link = arg; }
static void set_link(const char *link) { update(set_link_fn, link); }
static void set_bluetooth_fn(receive_status_t *s, const void *arg) { s->bluetooth = *(const bool *)arg; }
static void set_wifi_fn(receive_status_t *s, const void *arg)
{
    s->wifi = *(const receive_wifi_t *)arg;
    if (s->wifi == RECEIVE_WIFI_JOINED || s->wifi == RECEIVE_WIFI_JOINING) s->wifi_error[0] = 0;
}
static void set_wifi(receive_wifi_t wifi) { update(set_wifi_fn, &wifi); }
static void set_wifi_error_fn(receive_status_t *s, const void *arg)
{
    snprintf(s->wifi_error, sizeof(s->wifi_error), "%s", (const char *)arg);
}

void receive_status(receive_status_t *out)
{
    if (!lock) { *out = (receive_status_t){0}; return; }
    xSemaphoreTake(lock, portMAX_DELAY);
    *out = status;
    xSemaphoreGive(lock);
}

/* ---- Wi-Fi: the home network (station) and our own hotspot (access point) ---- */

static void on_wifi(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        disconnect_reason = ((wifi_event_sta_disconnected_t *)data)->reason;
        xEventGroupSetBits(wifi_events, DISCONNECTED);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        xEventGroupSetBits(wifi_events, GOT_IP);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STACONNECTED) {
        ESP_LOGI(TAG, "a phone joined the hotspot");
    }
}

static const char *reason_text(uint8_t reason)
{
    switch (reason) {
    case WIFI_REASON_NO_AP_FOUND:
    case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
    case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
    case WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD:
        return "NOT FOUND (2.4 GHZ?)";
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_MIC_FAILURE:
        return "WRONG PASSWORD?";
    default:
        return "COULD NOT CONNECT";
    }
}

static esp_netif_t *sta, *ap;
static bool wifi_inited, wifi_running, sta_on, ap_on;

/* The network stack and its interfaces, once per boot: needed before any socket, Wi-Fi or not. */
static bool net_init(void)
{
    static bool once;
    if (!once) {
        esp_err_t e = esp_netif_init();
        if (!e) { e = esp_event_loop_create_default(); if (e == ESP_ERR_INVALID_STATE) e = ESP_OK; }
        if (e || !(sta = esp_netif_create_default_wifi_sta()) || !(ap = esp_netif_create_default_wifi_ap())) {
            ESP_LOGE(TAG, "netif: %s", esp_err_to_name(e));
            return false;
        }
        esp_netif_set_hostname(sta, "inkframe");
        once = true;
    }
    return true;
}

static bool wifi_init(void)
{
    if (!net_init()) return false;
    if (wifi_inited) return true;
    if (!wifi_events && !(wifi_events = xEventGroupCreate())) return false;
    const wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    esp_err_t e = esp_wifi_init(&init);
    if (e) { ESP_LOGE(TAG, "wifi init: %s", esp_err_to_name(e)); return false; }
    wifi_inited = true;
    esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, on_wifi, NULL);
    esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_AP_STACONNECTED, on_wifi, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_wifi, NULL);
    esp_wifi_set_storage(WIFI_STORAGE_RAM);
    return true;
}

/* Station, access point or both, as wanted now. */
static bool wifi_apply_mode(void)
{
    const wifi_mode_t mode = sta_on && ap_on ? WIFI_MODE_APSTA : sta_on ? WIFI_MODE_STA : ap_on ? WIFI_MODE_AP : WIFI_MODE_NULL;
    esp_err_t e = esp_wifi_set_mode(mode);
    if (!e && !wifi_running) { e = esp_wifi_start(); wifi_running = !e; }
    if (e) ESP_LOGE(TAG, "wifi mode %d: %s", mode, esp_err_to_name(e));
    return !e;
}

static bool sta_start(const char *ssid, const char *password)
{
    if (!wifi_init()) return false;
    wifi_config_t config = {0};
    memcpy(config.sta.ssid, ssid, strnlen(ssid, sizeof(config.sta.ssid)));
    memcpy(config.sta.password, password, strnlen(password, sizeof(config.sta.password)));
    config.sta.threshold.authmode = WIFI_AUTH_OPEN;
    config.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
    config.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    config.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    sta_on = true;
    esp_err_t e;
    if (!wifi_apply_mode() || (e = esp_wifi_set_config(WIFI_IF_STA, &config))) { sta_on = false; return false; }
    return true;
}

/* Our own network for one phone: a fresh name and password each time, on the home network's channel if we
 * are on one (the radio can only be on one channel). */
static bool hotspot_start(qs_hotspot_t *h)
{
    if (!wifi_init()) return false;
    static const char alnum[] = "abcdefghijkmnpqrstuvwxyz23456789";
    char tag[3] = {alnum[esp_random() % 32], alnum[esp_random() % 32], 0};
    *h = (qs_hotspot_t){.frequency = -1};
    snprintf(h->ssid, sizeof(h->ssid), "DIRECT-%s-InkFrame", tag);
    for (int i = 0; i < 12; ++i) h->password[i] = alnum[esp_random() % 32];
    h->password[12] = 0;
    wifi_config_t config = {0};
    memcpy(config.ap.ssid, h->ssid, strlen(h->ssid));
    config.ap.ssid_len = (uint8_t)strlen(h->ssid);
    memcpy(config.ap.password, h->password, strlen(h->password));
    config.ap.authmode = WIFI_AUTH_WPA2_PSK;
    config.ap.max_connection = 2;
    config.ap.channel = HOTSPOT_CHANNEL;
    wifi_ap_record_t home;
    if (sta_on && esp_wifi_sta_get_ap_info(&home) == ESP_OK) config.ap.channel = home.primary;
    ap_on = true;
    esp_err_t e = ESP_OK;
    if (!wifi_apply_mode() || (e = esp_wifi_set_config(WIFI_IF_AP, &config))) {
        ESP_LOGE(TAG, "hotspot: %s", esp_err_to_name(e));
        ap_on = false;
        wifi_apply_mode();
        return false;
    }
    if (config.ap.channel <= 13) h->frequency = 2407 + 5 * config.ap.channel;
    esp_netif_ip_info_t info;
    if (esp_netif_get_ip_info(ap, &info)) return false;
    snprintf(h->gateway, sizeof(h->gateway), IPSTR, IP2STR(&info.ip));
    ESP_LOGI(TAG, "hotspot %s on channel %u at %s", h->ssid, config.ap.channel, h->gateway);
    return true;
}

static void hotspot_stop(void)
{
    if (!ap_on) return;
    ap_on = false;
    wifi_apply_mode();
}

static void wifi_off(void)
{
    if (!wifi_inited) return;
    esp_event_handler_unregister(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, on_wifi);
    esp_event_handler_unregister(WIFI_EVENT, WIFI_EVENT_AP_STACONNECTED, on_wifi);
    esp_event_handler_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, on_wifi);
    if (sta_on) esp_wifi_disconnect();
    esp_wifi_stop();
    esp_wifi_deinit();
    wifi_inited = wifi_running = sta_on = ap_on = false;
}

/* ---- Files on the card ---- */

typedef struct {
    FILE *f;
    char *buffer;
} sink_t;

static sink_t sink;

static void set_file_fn(receive_status_t *s, const void *arg)
{
    snprintf(s->file, sizeof(s->file), "%s", (const char *)arg);
    s->last_activity = esp_timer_get_time();
}

static qs_answer_t offer(void *ctx, qs_session_t *session)
{
    (void)ctx;
    int64_t wanted = 0;
    bool any = false;
    for (unsigned i = 0; i < session->file_count; ++i) {
        qs_file_t *file = &session->files[i];
        file->keep = qs_is_photo(file);
        ESP_LOGI(TAG, "offered %s (%s, %lld bytes)%s", file->name, file->mime, (long long)file->size, file->keep ? "" : ": skipped");
        if (file->keep) { any = true; wanted += file->size; }
    }
    if (!any) return QS_UNSUPPORTED;
    uint64_t total = 0, free_bytes = 0;
    if (esp_vfs_fat_info(STORAGE_ROOT, &total, &free_bytes) != ESP_OK) {
        session->error = "NO SD CARD (FAT32)";
        return QS_NOT_ENOUGH_SPACE;
    }
    if ((uint64_t)wanted + SPACE_MARGIN > free_bytes) return QS_NOT_ENOUGH_SPACE;
    mkdir(STORAGE_PHOTOS, 0777);
    return QS_ACCEPT;
}

static bool file_begin(void *ctx, qs_file_t *file)
{
    (void)ctx;
    char name[QS_NAME_BYTES];
    qs_card_name(file, name, sizeof(name));
    update(set_file_fn, name);
    sink.f = fopen(TEMP_FILE, "wb");
    if (!sink.f) { ESP_LOGE(TAG, "cannot create %s: %d", TEMP_FILE, errno); return false; }
    sink.buffer = heap_caps_malloc(32 * 1024, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    if (sink.buffer) setvbuf(sink.f, sink.buffer, _IOFBF, 32 * 1024);
    return true;
}

static bool file_data(void *ctx, qs_file_t *file, const uint8_t *data, size_t len)
{
    (void)ctx; (void)file;
    return fwrite(data, 1, len, sink.f) == len;
}

/* name.jpg, else "name (2).jpg", "name (3).jpg" ... */
static bool free_path(const char *name, char *path, size_t size)
{
    struct stat st;
    for (int n = 1; n < 1000; ++n) {
        char candidate[STORAGE_NAME_BYTES];
        if (n == 1) snprintf(candidate, sizeof(candidate), "%s", name);
        else {
            const char *dot = strrchr(name, '.');
            const int stem = dot ? (int)(dot - name) : (int)strlen(name);
            char suffix[24];
            snprintf(suffix, sizeof(suffix), " (%d)%s", n, dot ? dot : "");
            const int room = (int)sizeof(candidate) - 1 - (int)strlen(suffix);
            snprintf(candidate, sizeof(candidate), "%.*s%s", stem < room ? stem : room, name, suffix);
        }
        if (!storage_path(path, size, STORAGE_PHOTOS, candidate)) return false;
        if (stat(path, &st)) return true;
    }
    return false;
}

static void saved_fn(receive_status_t *s, const void *arg)
{
    ++s->saved;
    snprintf(s->last_saved, sizeof(s->last_saved), "%s", (const char *)arg);
    s->file[0] = 0;
}

static void file_end(void *ctx, qs_file_t *file, bool complete)
{
    (void)ctx;
    bool ok = sink.f && fclose(sink.f) == 0 && complete;
    sink.f = NULL;
    free(sink.buffer);
    sink.buffer = NULL;
    char name[QS_NAME_BYTES], path[STORAGE_PATH_BYTES];
    qs_card_name(file, name, sizeof(name));
    if (ok && free_path(name, path, sizeof(path)) && rename(TEMP_FILE, path) == 0) {
        update(saved_fn, strrchr(path, '/') + 1);
        ESP_LOGI(TAG, "saved %s", path);
        return;
    }
    remove(TEMP_FILE);
    if (complete) set_error("CANNOT SAVE ON THE CARD");
}

static void session_fn(receive_status_t *s, const void *arg)
{
    const qs_session_t *q = arg;
    snprintf(s->peer, sizeof(s->peer), "%s", q->peer);
    snprintf(s->pin, sizeof(s->pin), "%s", q->pin);
    s->bytes_done = q->bytes_done;
    s->bytes_total = q->bytes_total;
    s->last_activity = esp_timer_get_time();
    if (q->state == QS_RECEIVING) s->phase = RECEIVE_RECEIVING;
    else if (q->state < QS_RECEIVING) s->phase = RECEIVE_CONNECTED;
}

static void changed(void *ctx, const qs_session_t *session)
{
    (void)ctx;
    update(session_fn, session);
}

/* ---- The phone (one at a time) ---- */

typedef enum { LINK_NONE, LINK_TCP, LINK_BLE } link_t;

static struct {
    link_t link;
    int fd;                /* TCP: the phone on the home Wi-Fi, or on our hotspot after an upgrade */
    uint8_t head[4];
    size_t head_got;
    uint8_t *frame;
    size_t frame_len, frame_got;
    qs_weave_t weave;      /* the Bluetooth socket */
    bool hotspot;          /* our hotspot is up for this phone */
    int64_t introduced_at; /* it joined the hotspot: Bluetooth is being wound down */
    int64_t ble_drop_at;   /* after the switch: when to let go of Bluetooth */
    int64_t last_heard;    /* esp_timer time of the last bytes from the phone */
    bool ble_heard;        /* a Bluetooth visitor sent data, not just read our advertisement */
    qs_session_t *session;
} client = {.fd = -1};

static bool send_fd(int fd, const uint8_t *data, size_t len)
{
    while (len) {
        const ssize_t n = send(fd, data, len, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        data += n;
        len -= (size_t)n;
    }
    return true;
}

static bool send_tcp(void *ctx, const uint8_t *data, size_t len) { return send_fd(*(const int *)ctx, data, len); }

static bool notify(void *ctx, const uint8_t *packet, size_t len)
{
    (void)ctx;
    return qs_ble_notify(packet, len);
}

static bool weave_frame(void *ctx, const uint8_t *frame, size_t len)
{
    (void)ctx;
    return qs_session_frame(client.session, frame, len);
}

/* The session now runs over the hotspot connection in client.fd. */
static void switched(void *ctx)
{
    (void)ctx;
    client.link = LINK_TCP;
    client.head_got = 0;
    client.introduced_at = 0;
    client.ble_drop_at = esp_timer_get_time() + 500000; /* time for the goodbye to go out */
    set_link("HOTSPOT");
    ESP_LOGI(TAG, "moved to the hotspot");
}

static const qs_callbacks_t callbacks = {.offer = offer, .file_begin = file_begin, .file_data = file_data,
                                         .file_end = file_end, .changed = changed, .switch_channel = switched};

static void client_close(void)
{
    if (client.link == LINK_NONE) return;
    qs_session_close(client.session);
    if (client.fd >= 0) {
        /* Let the goodbye reach the phone before closing: stop sending, read what is left for a moment. */
        shutdown(client.fd, SHUT_WR);
        const int64_t until = esp_timer_get_time() + 1000000;
        uint8_t scrap[256];
        struct timeval tv = {.tv_sec = 0, .tv_usec = 200000};
        setsockopt(client.fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        while (esp_timer_get_time() < until && recv(client.fd, scrap, sizeof(scrap), 0) > 0) {}
        close(client.fd);
        client.fd = -1;
    }
    if (client.link == LINK_BLE || client.ble_drop_at) {
        vTaskDelay(pdMS_TO_TICKS(300));
        qs_ble_disconnect();
    }
    qs_weave_free(&client.weave);
    if (client.hotspot) hotspot_stop();
    const qs_state_t end = client.session->state;
    /* A connection that never said it was a phone (say, one left over on the hotspot) is not worth a message
     * over whatever the panel shows. */
    const bool unknown = end == QS_FAILED && !client.session->peer[0];
    if (unknown) ESP_LOGW(TAG, "a connection that was not a phone: %s", client.session->error ? client.session->error : "-");
    else if (end == QS_FAILED || end == QS_REJECTED) set_error(client.session->error ? client.session->error : "TRANSFER FAILED");
    else if (end == QS_FINISHED) set_error("");
    qs_session_free(client.session);
    free(client.frame);
    client.frame = NULL;
    client.link = LINK_NONE;
    client.hotspot = false;
    client.introduced_at = client.ble_drop_at = 0;
    set_link(NULL);
    set_phase(RECEIVE_READY);
}

static void show_connected(void);

static void client_begin(link_t link)
{
    client.link = link;
    client.head_got = 0;
    client.last_heard = esp_timer_get_time();
    client.ble_heard = false;
    qs_session_init(client.session, &callbacks);
    /* Senders that can't read extended advertisements connect over Bluetooth just to read ours and leave:
     * the screen changes only once a Bluetooth visitor actually talks. */
    if (link != LINK_BLE) show_connected();
}

static void show_connected(void)
{
    set_link(client.link == LINK_BLE ? "BLUETOOTH" : "WI-FI");
    set_phase(RECEIVE_CONNECTED);
    update(session_fn, client.session);
}

/* Reads what the TCP connection has; false once the connection should close. */
static bool client_read(void)
{
    for (;;) {
        ssize_t n;
        if (client.head_got < 4) {
            n = recv(client.fd, client.head + client.head_got, 4 - client.head_got, MSG_DONTWAIT);
            if (n > 0) {
                client.head_got += (size_t)n;
                if (client.head_got < 4) continue;
                client.frame_len = (size_t)client.head[0] << 24 | (size_t)client.head[1] << 16 | (size_t)client.head[2] << 8 | client.head[3];
                if (client.frame_len > QS_MAX_FRAME) return false;
                client.frame = malloc(client.frame_len ? client.frame_len : 1);
                client.frame_got = 0;
                if (!client.frame) return false;
            }
        } else {
            n = client.frame_len > client.frame_got
                    ? recv(client.fd, client.frame + client.frame_got, client.frame_len - client.frame_got, MSG_DONTWAIT)
                    : 0;
            if (n > 0) client.frame_got += (size_t)n;
        }
        if (client.head_got == 4 && client.frame_got == client.frame_len) {
            const bool more = qs_session_frame(client.session, client.frame, client.frame_len);
            free(client.frame);
            client.frame = NULL;
            client.head_got = 0;
            if (!more) return false;
            if (client.link != LINK_TCP) return true;
            continue;
        }
        if (n == 0) return false; /* closed by the phone */
        if (n < 0) return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
    }
}

static bool read_exact(int fd, uint8_t *buf, size_t len)
{
    while (len) {
        const ssize_t n = recv(fd, buf, len, 0);
        if (n <= 0) return false;
        buf += n;
        len -= (size_t)n;
    }
    return true;
}

/* A connection to our hotspot while a Bluetooth phone was offered it: it should introduce itself first. */
static void hotspot_connection(int fd)
{
    struct timeval tv = {.tv_sec = 3, .tv_usec = 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    uint8_t head[4], frame[256];
    size_t len = 0;
    bool ok = read_exact(fd, head, 4);
    if (ok) {
        len = (size_t)head[0] << 24 | (size_t)head[1] << 16 | (size_t)head[2] << 8 | head[3];
        ok = len <= sizeof(frame) && read_exact(fd, frame, len);
    }
    tv.tv_sec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    client.fd = fd;
    if (ok && qs_session_upgrade_intro(client.session, frame, len, send_tcp, &client.fd)) {
        ESP_LOGI(TAG, "the phone came over to the hotspot");
        client.introduced_at = esp_timer_get_time();
        return;
    }
    ESP_LOGW(TAG, "a connection on the hotspot that is not our phone");
    client.fd = -1;
    close(fd);
}

/* ---- Bluetooth ---- */

static void bluetooth_event(const qs_ble_event_t *e)
{
    switch (e->type) {
    case QS_BLE_CONNECTED:
        if (client.link != LINK_NONE) { qs_ble_disconnect(); break; } /* busy with another phone */
        client_begin(LINK_BLE);
        {
            const qs_weave_cb_t wcb = {.notify = notify, .frame = weave_frame};
            qs_weave_init(&client.weave, &wcb, QS_WEAVE_MAX_PACKET); /* the packet size is settled on its request */
        }
        client.session->cb.send = qs_weave_send;
        client.session->cb.ctx = &client.weave;
        break;
    case QS_BLE_PACKET:
        if (client.link != LINK_BLE) break; /* after the switch, or from a phone we turned away */
        client.last_heard = esp_timer_get_time();
        if (!client.ble_heard) {
            client.ble_heard = true;
            show_connected();
            /* The hotspot comes up on the first packet (not on connect: Wi-Fi starting while the sender is still
             * discovering our GATT service can starve the Bluetooth link), well before the phone is offered it. */
            qs_hotspot_t h;
            client.hotspot = hotspot_start(&h);
            if (client.hotspot) {
                struct sockaddr_in addr;
                socklen_t addr_len = sizeof(addr);
                if (!getsockname(listener, (struct sockaddr *)&addr, &addr_len)) {
                    h.port = ntohs(addr.sin_port);
                    qs_session_offer_hotspot(client.session, &h);
                }
            }
        }
        client.weave.max_packet = qs_ble_max_packet();
        if (!qs_weave_input(&client.weave, e->data, e->len)) client_close();
        break;
    case QS_BLE_DISCONNECTED:
        if (client.link == LINK_BLE) {
            /* Gone before moving over. Mid-upgrade it may already be on the hotspot: finish moving. */
            if (client.introduced_at) qs_session_upgrade_finish(client.session);
            else if (!client.ble_heard) {
                ESP_LOGI(TAG, "bluetooth visitor left without talking%s", e->len ? " (a PC?)" : "");
                client_close();
                /* Windows Quick Share needs classic Bluetooth or a shared Wi-Fi network to send; this board has
                 * only Bluetooth LE, so say why its send fails instead of nothing. */
                if (e->len) set_error("PC: NEEDS THE SAME WI-FI");
            } else {
                if (!client.session->error && client.session->state < QS_FINISHED)
                    client.session->error = client.weave.closed ? "PHONE CLOSED IT" : "BLUETOOTH LOST";
                if (client.session->state < QS_FINISHED) client.session->state = QS_FAILED;
                client_close();
            }
        }
        client.ble_drop_at = 0;
        break;
    }
}

static int mdns_socket(const uint8_t ip[4])
{
    const int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0) return -1;
    const int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons(QS_MDNS_PORT), .sin_addr.s_addr = htonl(INADDR_ANY)};
    struct ip_mreq group = {0};
    group.imr_multiaddr.s_addr = inet_addr(QS_MDNS_GROUP);
    memcpy(&group.imr_interface.s_addr, ip, 4);
    struct in_addr iface;
    memcpy(&iface.s_addr, ip, 4);
    const uint8_t ttl = 255, loop = 0;
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) || setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &group, sizeof(group)) ||
        setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &iface, sizeof(iface))) {
        ESP_LOGE(TAG, "mdns socket: %d", errno);
        close(fd);
        return -1;
    }
    setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));
    setsockopt(fd, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof(loop));
    return fd;
}

static void mdns_send(int fd, const uint8_t *packet, size_t len, const struct sockaddr_in *to)
{
    struct sockaddr_in group = {.sin_family = AF_INET, .sin_port = htons(QS_MDNS_PORT)};
    group.sin_addr.s_addr = inet_addr(QS_MDNS_GROUP);
    if (len) sendto(fd, packet, len, 0, (const struct sockaddr *)(to ? to : &group), sizeof(group));
}

static void mdns_receive(int fd, const qs_mdns_t *svc, uint8_t *buf, size_t size)
{
    struct sockaddr_in from;
    socklen_t from_len = sizeof(from);
    const ssize_t n = recvfrom(fd, buf, size, MSG_DONTWAIT, (struct sockaddr *)&from, &from_len);
    if (n <= 0) return;
    const bool legacy = ntohs(from.sin_port) != QS_MDNS_PORT;
    uint8_t reply[600];
    const size_t len = qs_mdns_answer(svc, buf, (size_t)n, legacy, reply, sizeof(reply));
    if (len) mdns_send(fd, reply, len, legacy ? &from : NULL);
}

/* ---- The task ---- */

static void set_network_fn(receive_status_t *s, const void *arg)
{
    const uint8_t *ip = arg;
    snprintf(s->ip, sizeof(s->ip), "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
    s->wifi = RECEIVE_WIFI_JOINED;
    s->wifi_error[0] = 0;
}

static void set_ssid_fn(receive_status_t *s, const void *arg)
{
    snprintf(s->ssid, sizeof(s->ssid), "%s", (const char *)arg);
    s->wifi = RECEIVE_WIFI_JOINING;
}

static bool read_wifi_file(char ssid[33], char password[65])
{
    FILE *f = fopen(RECEIVE_WIFI_FILE, "r");
    if (!f) return false;
    char text[512];
    const size_t n = fread(text, 1, sizeof(text) - 1, f);
    fclose(f);
    text[n] = 0;
    return qs_parse_wifi(text, ssid, password);
}

/* Joining the home network runs alongside everything else: Bluetooth works meanwhile. */
typedef struct {
    bool wanted;
    bool joined;
    int attempts;
    int64_t deadline, retry_at;
} join_t;

static void join_step(join_t *j, int *mdns, uint8_t ip[4])
{
    if (!j->wanted) return;
    const EventBits_t bits = xEventGroupGetBits(wifi_events);
    const int64_t now = esp_timer_get_time();
    if (bits & GOT_IP) {
        xEventGroupClearBits(wifi_events, GOT_IP);
        esp_netif_ip_info_t info;
        if (esp_netif_get_ip_info(sta, &info) == ESP_OK) {
            memcpy(ip, &info.ip.addr, 4);
            j->joined = true;
            j->attempts = 0;
            update(set_network_fn, ip);
            if (*mdns < 0) *mdns = mdns_socket(ip);
            ESP_LOGI(TAG, "on the home Wi-Fi as %u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
        }
    }
    if (bits & DISCONNECTED) {
        xEventGroupClearBits(wifi_events, DISCONNECTED);
        ESP_LOGW(TAG, "home Wi-Fi: reason %u", disconnect_reason);
        update(set_wifi_error_fn, reason_text(disconnect_reason));
        if (j->joined) { j->joined = false; j->deadline = now + JOIN_TIMEOUT_US; set_wifi(RECEIVE_WIFI_JOINING); }
        if (*mdns >= 0) { close(*mdns); *mdns = -1; }
        j->retry_at = now + 1000000;
    }
    if (j->retry_at && now >= j->retry_at && !j->joined) {
        j->retry_at = 0;
        if (++j->attempts > JOIN_RETRIES || now > j->deadline) {
            j->wanted = false; /* Bluetooth carries on */
            set_wifi(RECEIVE_WIFI_FAILED);
        } else {
            esp_wifi_connect();
        }
    }
}

static void serve(void)
{
    client.session = heap_caps_calloc(1, sizeof(qs_session_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    uint8_t *udp = malloc(1500);
    int mdns = -1;
    uint8_t ip[4] = {0};
    if (net_init()) listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_ANY)};
    socklen_t addr_len = sizeof(addr);
    if (!client.session || !udp || listener < 0 || bind(listener, (struct sockaddr *)&addr, sizeof(addr)) ||
        listen(listener, 2) || getsockname(listener, (struct sockaddr *)&addr, &addr_len)) {
        ESP_LOGE(TAG, "cannot listen: %d", errno);
        set_error("CANNOT LISTEN");
        set_phase(RECEIVE_FAILED);
        goto out;
    }

    /* Who we are this time: a fresh endpoint id each time the screen opens, as phones expect. The same on
     * Bluetooth and on the Wi-Fi, so a phone that sees both sees one frame. */
    static const char alnum[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    char endpoint[4];
    for (int i = 0; i < 4; ++i) endpoint[i] = alnum[esp_random() % 36];
    uint8_t salt[16], token[2];
    esp_fill_random(salt, sizeof(salt));
    esp_fill_random(token, sizeof(token));
    qs_mdns_t svc = {.port = ntohs(addr.sin_port)};
    qs_service_name(endpoint, svc.instance);
    snprintf(svc.host, sizeof(svc.host), "inkframe-%c%c%c%c", endpoint[0], endpoint[1], endpoint[2], endpoint[3]);
    for (char *c = svc.host; *c; ++c) if (*c >= 'A' && *c <= 'Z') *c = (char)(*c - 'A' + 'a');
    qs_endpoint_info(3, RECEIVE_NAME, salt, svc.txt_n, sizeof(svc.txt_n));

    uint8_t advert[200];
    const size_t advert_len = qs_ble_advertisement(endpoint, 3, RECEIVE_NAME, salt, token, advert, sizeof(advert));
    bool bluetooth = advert_len && qs_ble_start(advert, advert_len);
    update(set_bluetooth_fn, &bluetooth);
    if (!bluetooth) ESP_LOGE(TAG, "no Bluetooth");

    join_t join = {0};
    char ssid[33], password[65];
    if (read_wifi_file(ssid, password)) {
        update(set_ssid_fn, ssid);
        join.wanted = sta_start(ssid, password);
        if (join.wanted) {
            join.deadline = esp_timer_get_time() + JOIN_TIMEOUT_US;
            esp_wifi_connect();
        } else {
            set_wifi(RECEIVE_WIFI_FAILED);
        }
    }
    memset(password, 0, sizeof(password));
    uint64_t card_total, card_free;
    if (esp_vfs_fat_info(STORAGE_ROOT, &card_total, &card_free) != ESP_OK) set_error("NO SD CARD (FAT32)");
    if (!bluetooth && !join.wanted) {
        set_error(bluetooth ? "" : "NO BLUETOOTH");
        set_phase(RECEIVE_FAILED);
    } else {
        set_phase(RECEIVE_READY);
    }
    ESP_LOGI(TAG, "visible as %s, port %u", svc.instance, svc.port);

    /* mDNS: announce as soon as we are on the network, then after 1, 2, 4 ... seconds, then every 30 seconds
     * while nobody is connected: a phone whose share sheet is already open hears about us without asking. */
    int64_t next_announce = 0, next_tick = esp_timer_get_time() + 1000000, gap = 1000000;
    bool announced_on_network = false;
    while (!stopping) {
        join_step(&join, &mdns, ip);
        const int64_t now = esp_timer_get_time();
        if (mdns >= 0 && !announced_on_network) { memcpy(svc.ip, ip, 4); next_announce = 0; gap = 1000000; announced_on_network = true; }
        if (mdns < 0) announced_on_network = false;
        if (mdns >= 0 && now >= next_announce && client.link == LINK_NONE) {
            mdns_send(mdns, udp, qs_mdns_announce(&svc, QS_MDNS_TTL, udp, 1500), NULL);
            next_announce = now + gap;
            gap = gap < 16000000 ? gap * 2 : 30000000;
        }

        qs_ble_event_t e;
        for (int i = 0; i < 32 && qs_ble_next(&e); ++i) {
            bluetooth_event(&e);
            free(e.data);
        }

        if (client.introduced_at && now - client.introduced_at > WIND_DOWN_US) qs_session_upgrade_finish(client.session);
        if (client.ble_drop_at && now >= client.ble_drop_at) { client.ble_drop_at = 0; qs_ble_disconnect(); }
        if (now >= next_tick) {
            next_tick = now + 1000000;
            if (client.link != LINK_NONE && now - client.last_heard > SILENT_PHONE_US) {
                if (!client.session->error) client.session->error = "PHONE STOPPED ANSWERING";
                client.session->state = QS_FAILED;
                client_close();
            } else if (client.link != LINK_NONE && !qs_session_tick(client.session)) {
                client_close();
            }
        }

        fd_set read;
        FD_ZERO(&read);
        FD_SET(listener, &read);
        int top = listener;
        if (mdns >= 0) { FD_SET(mdns, &read); if (mdns > top) top = mdns; }
        if (client.link == LINK_TCP) { FD_SET(client.fd, &read); if (client.fd > top) top = client.fd; }
        /* Bluetooth packets arrive in a queue, not on a socket: look often while a phone is on it. */
        struct timeval tv = {.tv_sec = 0, .tv_usec = client.link == LINK_BLE || qs_ble_connected() ? 10000 : 100000};
        if (select(top + 1, &read, NULL, NULL, &tv) <= 0) continue;
        if (mdns >= 0 && FD_ISSET(mdns, &read)) mdns_receive(mdns, &svc, udp, 1500);
        if (FD_ISSET(listener, &read)) {
            const int fd = accept(listener, NULL, NULL);
            if (fd < 0) {
            } else if (client.link == LINK_BLE && client.session->upgrade == QS_UPGRADE_OFFERED && client.fd < 0) {
                const int yes = 1;
                setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes));
                hotspot_connection(fd);
            } else if (client.link != LINK_NONE) {
                close(fd); /* one phone at a time */
            } else {
                const int yes = 1;
                setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes));
                client.fd = fd;
                client_begin(LINK_TCP);
                client.session->cb.send = send_tcp;
                client.session->cb.ctx = &client.fd;
            }
        }
        if (client.link == LINK_TCP && FD_ISSET(client.fd, &read)) {
            client.last_heard = esp_timer_get_time();
            if (!client_read()) client_close();
        }
    }
    client_close();
    if (mdns >= 0) mdns_send(mdns, udp, qs_mdns_announce(&svc, 0, udp, 1500), NULL); /* goodbye */
    vTaskDelay(pdMS_TO_TICKS(100));
out:
    qs_ble_stop();
    if (listener >= 0) close(listener);
    listener = -1;
    if (mdns >= 0) close(mdns);
    free(udp);
    free(client.session);
    client.session = NULL;
}

static void run(void *arg)
{
    (void)arg;
    if (!qs_crypto_init()) { set_error("NO CRYPTO"); set_phase(RECEIVE_FAILED); }
    else serve();
    wifi_off();
    while (!stopping) vTaskDelay(pdMS_TO_TICKS(100));
    xSemaphoreGive(finished);
    vTaskDelete(NULL);
}

bool receive_start(void)
{
    if (task) return true;
    if (!lock && !(lock = xSemaphoreCreateMutex())) return false;
    if (!finished && !(finished = xSemaphoreCreateBinary())) return false;
    xSemaphoreTake(lock, portMAX_DELAY);
    status = (receive_status_t){.phase = RECEIVE_STARTING, .last_activity = esp_timer_get_time()};
    xSemaphoreGive(lock);
    stopping = false;
    if (xTaskCreate(run, "receive", 16 * 1024, NULL, 5, &task) != pdPASS) { task = NULL; return false; }
    return true;
}

void receive_stop(void)
{
    if (!task) return;
    stopping = true;
    xSemaphoreTake(finished, portMAX_DELAY);
    task = NULL;
    set_phase(RECEIVE_OFF);
}
