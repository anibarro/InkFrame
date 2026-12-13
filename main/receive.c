#include "receive.h"
#include "qs_mdns.h"
#include "qs_proto.h"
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

static SemaphoreHandle_t lock;
static receive_status_t status;
static TaskHandle_t task;
static volatile bool stopping;
static SemaphoreHandle_t finished; /* given by the task as it ends */
static EventGroupHandle_t wifi_events;
#define GOT_IP BIT0
#define DISCONNECTED BIT1
static volatile uint8_t disconnect_reason;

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

void receive_status(receive_status_t *out)
{
    if (!lock) { *out = (receive_status_t){0}; return; }
    xSemaphoreTake(lock, portMAX_DELAY);
    *out = status;
    xSemaphoreGive(lock);
}

/* ---- Wi-Fi ---- */

static void on_wifi(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        disconnect_reason = ((wifi_event_sta_disconnected_t *)data)->reason;
        xEventGroupSetBits(wifi_events, DISCONNECTED);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        xEventGroupSetBits(wifi_events, GOT_IP);
    }
}

static const char *reason_text(uint8_t reason)
{
    switch (reason) {
    case WIFI_REASON_NO_AP_FOUND:
    case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
    case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
    case WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD:
        return "NETWORK NOT FOUND (2.4 GHZ?)";
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_MIC_FAILURE:
        return "WRONG PASSWORD?";
    default:
        return "COULD NOT CONNECT";
    }
}

static esp_netif_t *sta;
static bool wifi_started;

static bool wifi_join(const char *ssid, const char *password, uint8_t ip[4])
{
    static bool once;
    if (!once) {
        esp_err_t e = esp_netif_init();
        if (!e) { e = esp_event_loop_create_default(); if (e == ESP_ERR_INVALID_STATE) e = ESP_OK; }
        if (e || !(sta = esp_netif_create_default_wifi_sta())) { ESP_LOGE(TAG, "netif: %s", esp_err_to_name(e)); return false; }
        esp_netif_set_hostname(sta, "inkframe");
        once = true;
    }
    wifi_events = xEventGroupCreate();
    if (!wifi_events) return false;
    const wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    wifi_config_t config = {0};
    memcpy(config.sta.ssid, ssid, strnlen(ssid, sizeof(config.sta.ssid)));
    memcpy(config.sta.password, password, strnlen(password, sizeof(config.sta.password)));
    config.sta.threshold.authmode = WIFI_AUTH_OPEN;
    config.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
    config.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    config.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    esp_err_t e = esp_wifi_init(&init);
    if (e) { ESP_LOGE(TAG, "wifi init: %s", esp_err_to_name(e)); return false; }
    wifi_started = true;
    esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, on_wifi, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_wifi, NULL);
    if ((e = esp_wifi_set_storage(WIFI_STORAGE_RAM)) || (e = esp_wifi_set_mode(WIFI_MODE_STA)) ||
        (e = esp_wifi_set_config(WIFI_IF_STA, &config)) || (e = esp_wifi_start())) {
        ESP_LOGE(TAG, "wifi start: %s", esp_err_to_name(e));
        return false;
    }
    esp_wifi_set_ps(WIFI_PS_NONE); /* answers the phone at once, and faster transfers */
    const int64_t deadline = esp_timer_get_time() + JOIN_TIMEOUT_US;
    for (int attempt = 0; attempt < JOIN_RETRIES && !stopping && esp_timer_get_time() < deadline; ++attempt) {
        xEventGroupClearBits(wifi_events, GOT_IP | DISCONNECTED);
        esp_wifi_connect();
        EventBits_t bits = 0;
        while (!stopping && !(bits & (GOT_IP | DISCONNECTED)) && esp_timer_get_time() < deadline)
            bits = xEventGroupWaitBits(wifi_events, GOT_IP | DISCONNECTED, pdFALSE, pdFALSE, pdMS_TO_TICKS(250));
        if (bits & GOT_IP) {
            esp_netif_ip_info_t info;
            if (esp_netif_get_ip_info(sta, &info)) return false;
            memcpy(ip, &info.ip.addr, 4);
            return true;
        }
        if (bits & DISCONNECTED) {
            ESP_LOGW(TAG, "join failed, reason %u", disconnect_reason);
            set_error(reason_text(disconnect_reason));
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
    }
    if (!status.error[0]) set_error("COULD NOT CONNECT");
    return false;
}

static void wifi_leave(void)
{
    if (!wifi_started) return;
    esp_event_handler_unregister(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, on_wifi);
    esp_event_handler_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, on_wifi);
    esp_wifi_disconnect();
    esp_wifi_stop();
    esp_wifi_deinit();
    wifi_started = false;
    if (wifi_events) { vEventGroupDelete(wifi_events); wifi_events = NULL; }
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
    if (esp_vfs_fat_info(STORAGE_ROOT, &total, &free_bytes) == ESP_OK && (uint64_t)wanted + SPACE_MARGIN > free_bytes)
        return QS_NOT_ENOUGH_SPACE;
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

/* ---- Sockets ---- */

typedef struct {
    int fd;
    uint8_t head[4];
    size_t head_got;
    uint8_t *frame;
    size_t frame_len, frame_got;
    int64_t last_heard;  /* esp_timer time of the last bytes from the phone */
    qs_session_t *session;
} client_t;

static bool send_all(void *ctx, const uint8_t *data, size_t len)
{
    const client_t *c = ctx;
    while (len) {
        const ssize_t n = send(c->fd, data, len, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        data += n;
        len -= (size_t)n;
    }
    return true;
}

static void client_close(client_t *c)
{
    if (c->fd < 0) return;
    qs_session_close(c->session);
    /* Let the goodbye reach the phone before closing: stop sending, read what is left for a moment. */
    shutdown(c->fd, SHUT_WR);
    const int64_t until = esp_timer_get_time() + 1000000;
    uint8_t scrap[256];
    struct timeval tv = {.tv_sec = 0, .tv_usec = 200000};
    setsockopt(c->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    while (esp_timer_get_time() < until && recv(c->fd, scrap, sizeof(scrap), 0) > 0) {}
    close(c->fd);
    c->fd = -1;
    const qs_state_t end = c->session->state;
    if (end == QS_FAILED || end == QS_REJECTED) set_error(c->session->error ? c->session->error : "TRANSFER FAILED");
    else if (end == QS_FINISHED) set_error("");
    qs_session_free(c->session);
    free(c->frame);
    c->frame = NULL;
    set_phase(RECEIVE_READY);
}

/* Reads what the socket has; false once the connection should close. */
static bool client_read(client_t *c)
{
    for (;;) {
        ssize_t n;
        if (c->head_got < 4) {
            n = recv(c->fd, c->head + c->head_got, 4 - c->head_got, MSG_DONTWAIT);
            if (n > 0) {
                c->head_got += (size_t)n;
                if (c->head_got < 4) continue;
                c->frame_len = (size_t)c->head[0] << 24 | (size_t)c->head[1] << 16 | (size_t)c->head[2] << 8 | c->head[3];
                if (c->frame_len > QS_MAX_FRAME) return false;
                c->frame = malloc(c->frame_len ? c->frame_len : 1);
                c->frame_got = 0;
                if (!c->frame) return false;
            }
        } else {
            n = c->frame_len > c->frame_got ? recv(c->fd, c->frame + c->frame_got, c->frame_len - c->frame_got, MSG_DONTWAIT) : 0;
            if (n > 0) c->frame_got += (size_t)n;
        }
        if (c->head_got == 4 && c->frame_got == c->frame_len) {
            const bool more = qs_session_frame(c->session, c->frame, c->frame_len);
            free(c->frame);
            c->frame = NULL;
            c->head_got = 0;
            if (!more) return false;
            continue;
        }
        if (n == 0) return false; /* closed by the phone */
        if (n < 0) return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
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
    s->phase = RECEIVE_READY;
    s->error[0] = 0;
    s->last_activity = esp_timer_get_time();
}

static void set_ssid_fn(receive_status_t *s, const void *arg) { snprintf(s->ssid, sizeof(s->ssid), "%s", (const char *)arg); s->phase = RECEIVE_JOINING; }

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

static void serve(const uint8_t ip[4])
{
    static const qs_callbacks_t base = {.send = send_all, .offer = offer, .file_begin = file_begin, .file_data = file_data,
                                        .file_end = file_end, .changed = changed};
    client_t client = {.fd = -1};
    client.session = heap_caps_calloc(1, sizeof(qs_session_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    uint8_t *udp = malloc(1500);
    const int listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_ANY)};
    socklen_t addr_len = sizeof(addr);
    const int mdns = mdns_socket(ip);
    if (!client.session || !udp || listener < 0 || mdns < 0 || bind(listener, (struct sockaddr *)&addr, sizeof(addr)) ||
        listen(listener, 2) || getsockname(listener, (struct sockaddr *)&addr, &addr_len)) {
        ESP_LOGE(TAG, "cannot listen: %d", errno);
        set_error("CANNOT LISTEN");
        set_phase(RECEIVE_FAILED);
        goto out;
    }

    /* Who we are this time: a fresh endpoint id each time the screen opens, as phones expect. */
    static const char alnum[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    char endpoint[4];
    for (int i = 0; i < 4; ++i) endpoint[i] = alnum[esp_random() % 36];
    uint8_t salt[16];
    esp_fill_random(salt, sizeof(salt));
    qs_mdns_t svc = {.port = ntohs(addr.sin_port)};
    memcpy(svc.ip, ip, 4);
    qs_service_name(endpoint, svc.instance);
    snprintf(svc.host, sizeof(svc.host), "inkframe-%c%c%c%c", endpoint[0], endpoint[1], endpoint[2], endpoint[3]);
    for (char *c = svc.host; *c; ++c) if (*c >= 'A' && *c <= 'Z') *c = (char)(*c - 'A' + 'a');
    qs_endpoint_info(3, RECEIVE_NAME, salt, svc.txt_n, sizeof(svc.txt_n));
    ESP_LOGI(TAG, "visible as %s on %u.%u.%u.%u:%u", svc.instance, ip[0], ip[1], ip[2], ip[3], svc.port);

    /* Announce at once, then after 1, 2, 4 ... seconds, then every 30 seconds while nobody is connected:
     * a phone whose share sheet is already open hears about us without asking again. */
    int64_t next_announce = 0, next_tick = esp_timer_get_time() + 1000000;
    int64_t gap = 1000000;
    while (!stopping) {
        const int64_t now = esp_timer_get_time();
        if (now >= next_announce && client.fd < 0) {
            mdns_send(mdns, udp, qs_mdns_announce(&svc, QS_MDNS_TTL, udp, 1500), NULL);
            next_announce = now + gap;
            gap = gap < 16000000 ? gap * 2 : 30000000;
        }
        if (now >= next_tick) {
            next_tick = now + 1000000;
            if (client.fd >= 0 && now - client.last_heard > SILENT_PHONE_US) {
                if (!client.session->error) client.session->error = "PHONE STOPPED ANSWERING";
                client.session->state = QS_FAILED;
                client_close(&client);
            } else if (client.fd >= 0 && !qs_session_tick(client.session)) {
                client_close(&client);
            }
        }
        fd_set read;
        FD_ZERO(&read);
        FD_SET(listener, &read);
        FD_SET(mdns, &read);
        int top = listener > mdns ? listener : mdns;
        if (client.fd >= 0) { FD_SET(client.fd, &read); if (client.fd > top) top = client.fd; }
        struct timeval tv = {.tv_sec = 0, .tv_usec = 250000};
        if (select(top + 1, &read, NULL, NULL, &tv) <= 0) continue;
        if (FD_ISSET(mdns, &read)) mdns_receive(mdns, &svc, udp, 1500);
        if (FD_ISSET(listener, &read)) {
            const int fd = accept(listener, NULL, NULL);
            if (fd >= 0 && client.fd >= 0) close(fd); /* one phone at a time */
            else if (fd >= 0) {
                const int yes = 1;
                setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes));
                client.fd = fd;
                client.head_got = 0;
                client.last_heard = esp_timer_get_time();
                qs_callbacks_t cb = base;
                cb.ctx = &client;
                qs_session_init(client.session, &cb);
                set_error("");
                set_phase(RECEIVE_CONNECTED);
                update(session_fn, client.session);
            }
        }
        if (client.fd >= 0 && FD_ISSET(client.fd, &read)) {
            client.last_heard = esp_timer_get_time();
            if (!client_read(&client)) client_close(&client);
        }
    }
    if (client.fd >= 0) client_close(&client);
    mdns_send(mdns, udp, qs_mdns_announce(&svc, 0, udp, 1500), NULL); /* goodbye */
    vTaskDelay(pdMS_TO_TICKS(100));
out:
    if (listener >= 0) close(listener);
    if (mdns >= 0) close(mdns);
    free(udp);
    free(client.session);
}

static void run(void *arg)
{
    (void)arg;
    char ssid[33], password[65];
    uint8_t ip[4];
    if (!read_wifi_file(ssid, password)) {
        set_phase(RECEIVE_NO_WIFI_FILE);
    } else {
        update(set_ssid_fn, ssid);
        if (!qs_crypto_init()) { set_error("NO CRYPTO"); set_phase(RECEIVE_FAILED); }
        else if (!wifi_join(ssid, password, ip)) { if (!stopping) set_phase(RECEIVE_NO_WIFI); }
        else { update(set_network_fn, ip); serve(ip); }
        memset(password, 0, sizeof(password));
        wifi_leave();
    }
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
    status = (receive_status_t){.phase = RECEIVE_JOINING, .last_activity = esp_timer_get_time()};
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
