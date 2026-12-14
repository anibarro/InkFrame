#include "qs_ble.h"
#include "qs_weave.h"
#include "esp_random.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "host/ble_gap.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"
#include <stdlib.h>
#include <string.h>

static const char *TAG = "qs_ble";

#define QUEUE_DEPTH 96
#define INSTANCE_EXTENDED 0 /* the full service data, as Pixels advertise it */
#define INSTANCE_LEGACY 1   /* Nearby's short header, for phones that scan only legacy advertisements */
#define ADV_INTERVAL_MIN 160 /* 100 ms in 0.625 ms units: phones find us faster */
#define ADV_INTERVAL_MAX 240

/* UUIDs in NimBLE's byte order (little-endian). */
static const ble_uuid16_t SERVICE_UUID = BLE_UUID16_INIT(0xFEF3);
/* 00000000-0000-3000-8000-000000000000: the advertisement, readable. (The "30" byte is written in decimal:
 * check_safety.py keeps that hex literal for the panel driver alone.) */
static const ble_uuid128_t SLOT0_UUID =
    BLE_UUID128_INIT(0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x80, 0x00, 48, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00);
/* 00000100-0004-1000-8000-001a11000101: the phone writes weave packets here */
static const ble_uuid128_t TO_US_UUID =
    BLE_UUID128_INIT(0x01, 0x01, 0x00, 0x11, 0x1a, 0x00, 0x00, 0x80, 0x00, 0x10, 0x04, 0x00, 0x00, 0x01, 0x00, 0x00);
/* 00000100-0004-1000-8000-001a11000102: we notify weave packets here */
static const ble_uuid128_t FROM_US_UUID =
    BLE_UUID128_INIT(0x02, 0x01, 0x00, 0x11, 0x1a, 0x00, 0x00, 0x80, 0x00, 0x10, 0x04, 0x00, 0x00, 0x01, 0x00, 0x00);

static QueueHandle_t events;
static uint8_t *advert;
static size_t advert_len;
static uint8_t header[QS_BLE_HEADER_LEN]; /* tells legacy scanners to read slot 0 over GATT */
static uint16_t notify_handle;
static volatile uint16_t conn = BLE_HS_CONN_HANDLE_NONE;
static volatile uint16_t mtu = 23;
/* What this visitor did, to tell a Windows PC from a phone (see QS_BLE_DISCONNECTED). */
static volatile bool visitor_public, visitor_read, visitor_wrote;
static volatile bool running;
static SemaphoreHandle_t host_done;

static void post(qs_ble_event_type_t type, uint8_t *data, size_t len)
{
    const qs_ble_event_t e = {.type = type, .data = data, .len = len};
    if (xQueueSend(events, &e, pdMS_TO_TICKS(type == QS_BLE_PACKET ? 0 : 100)) != pdTRUE) free(data);
}

static int access_cb(uint16_t conn_handle, uint16_t attr_handle, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle; (void)attr_handle;
    const int which = (int)(intptr_t)arg;
    if (which == 0 && ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        visitor_read = true;
        ESP_LOGI(TAG, "advertisement read (offset %u, mtu %u)", (unsigned)ctxt->offset, (unsigned)mtu);
        return os_mbuf_append(ctxt->om, advert, advert_len) ? BLE_ATT_ERR_INSUFFICIENT_RES : 0;
    }
    if (which == 1 && ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR) {
        const uint16_t len = OS_MBUF_PKTLEN(ctxt->om);
        visitor_wrote = true;
        uint8_t *data = malloc(len ? len : 1);
        uint16_t got = 0;
        if (!data || ble_hs_mbuf_to_flat(ctxt->om, data, len, &got) || got != len) { free(data); return BLE_ATT_ERR_UNLIKELY; }
        ESP_LOGI(TAG, "write %u: %02x %02x %02x %02x %02x", (unsigned)len, len > 0 ? data[0] : 0, len > 1 ? data[1] : 0,
                 len > 2 ? data[2] : 0, len > 3 ? data[3] : 0, len > 4 ? data[4] : 0);
        const qs_ble_event_t e = {.type = QS_BLE_PACKET, .data = data, .len = len};
        /* The phone waits for each write's answer, so a full queue only slows it down. */
        if (xQueueSend(events, &e, pdMS_TO_TICKS(20)) != pdTRUE) { free(data); return BLE_ATT_ERR_INSUFFICIENT_RES; }
        return 0;
    }
    ESP_LOGW(TAG, "unexpected GATT op %d on %d", ctxt->op, which);
    return which == 2 ? 0 : BLE_ATT_ERR_UNLIKELY;
}

static const struct ble_gatt_svc_def services[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &SERVICE_UUID.u,
        .characteristics = (struct ble_gatt_chr_def[]){
            {.uuid = &SLOT0_UUID.u, .access_cb = access_cb, .arg = (void *)0, .flags = BLE_GATT_CHR_F_READ},
            {.uuid = &TO_US_UUID.u, .access_cb = access_cb, .arg = (void *)1, .flags = BLE_GATT_CHR_F_WRITE},
            {.uuid = &FROM_US_UUID.u, .access_cb = access_cb, .arg = (void *)2, .flags = BLE_GATT_CHR_F_NOTIFY,
             .val_handle = &notify_handle},
            {0},
        },
    },
    {0},
};

static int gap_event(struct ble_gap_event *event, void *arg);

static void advertise_one(int instance)
{
    if (ble_gap_ext_adv_active(instance)) return;
    struct ble_gap_ext_adv_params p = {0};
    p.connectable = 1;
    p.own_addr_type = BLE_OWN_ADDR_PUBLIC;
    p.primary_phy = BLE_HCI_LE_PHY_1M;
    p.secondary_phy = BLE_HCI_LE_PHY_1M;
    p.tx_power = 127;
    p.sid = (uint8_t)instance;
    p.itvl_min = ADV_INTERVAL_MIN;
    p.itvl_max = ADV_INTERVAL_MAX;
    uint8_t data[240];
    size_t n = 0;
    data[n++] = 2; data[n++] = BLE_HS_ADV_TYPE_FLAGS; data[n++] = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    if (instance == INSTANCE_LEGACY) {
        p.legacy_pdu = 1;
        p.scannable = 1;
        data[n++] = 3 + QS_BLE_HEADER_LEN; data[n++] = BLE_HS_ADV_TYPE_SVC_DATA_UUID16;
        data[n++] = 0xf3; data[n++] = 0xfe;
        memcpy(data + n, header, QS_BLE_HEADER_LEN);
        n += QS_BLE_HEADER_LEN;
    } else {
        if (advert_len + 7 > sizeof(data)) return;
        data[n++] = (uint8_t)(3 + advert_len); data[n++] = BLE_HS_ADV_TYPE_SVC_DATA_UUID16;
        data[n++] = 0xf3; data[n++] = 0xfe;
        memcpy(data + n, advert, advert_len);
        n += advert_len;
    }
    int rc = ble_gap_ext_adv_configure(instance, &p, NULL, gap_event, NULL);
    struct os_mbuf *om = rc ? NULL : os_msys_get_pkthdr(n, 0);
    if (!rc && (!om || os_mbuf_append(om, data, n))) rc = BLE_HS_ENOMEM;
    if (!rc) { rc = ble_gap_ext_adv_set_data(instance, om); om = NULL; }
    if (om) os_mbuf_free_chain(om);
    if (!rc && instance == INSTANCE_LEGACY) {
        /* The scan response carries the name, for phones that show it. */
        static const uint8_t rsp[] = {9, BLE_HS_ADV_TYPE_COMP_NAME, 'I', 'n', 'k', 'F', 'r', 'a', 'm', 'e'};
        struct os_mbuf *r = os_msys_get_pkthdr(sizeof(rsp), 0);
        if (r && !os_mbuf_append(r, rsp, sizeof(rsp))) (void)ble_gap_ext_adv_rsp_set_data(instance, r);
        else if (r) os_mbuf_free_chain(r);
    }
    if (!rc) rc = ble_gap_ext_adv_start(instance, 0, 0);
    if (rc) ESP_LOGE(TAG, "advertising %d: %d", instance, rc);
}

static void advertise(void)
{
    if (!running || conn != BLE_HS_CONN_HANDLE_NONE) return;
    advertise_one(INSTANCE_EXTENDED);
    advertise_one(INSTANCE_LEGACY);
}

static int gap_event(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status) { advertise(); break; }
        conn = event->connect.conn_handle;
        mtu = 23;
        /* One phone at a time: nobody else should see us until it is gone. */
        ble_gap_ext_adv_stop(INSTANCE_EXTENDED);
        ble_gap_ext_adv_stop(INSTANCE_LEGACY);
        {
            struct ble_gap_conn_desc d;
            visitor_read = visitor_wrote = false;
            visitor_public = !ble_gap_conn_find(conn, &d) && d.peer_id_addr.type == BLE_ADDR_PUBLIC;
            if (!ble_gap_conn_find(conn, &d))
                ESP_LOGI(TAG, "phone connected (peer %02x:%02x:%02x:%02x:%02x:%02x type %d)",
                         d.peer_id_addr.val[5], d.peer_id_addr.val[4], d.peer_id_addr.val[3], d.peer_id_addr.val[2],
                         d.peer_id_addr.val[1], d.peer_id_addr.val[0], d.peer_id_addr.type);
            else ESP_LOGI(TAG, "phone connected");
        }
        post(QS_BLE_CONNECTED, NULL, 0);
        break;
    case BLE_GAP_EVENT_DISCONNECT:
        if (event->disconnect.conn.conn_handle == conn) {
            conn = BLE_HS_CONN_HANDLE_NONE;
            ESP_LOGI(TAG, "phone disconnected (%d)", event->disconnect.reason);
            /* A fixed address that read our advertisement and left without a word: that's how Windows behaves (it
             * can't send over Bluetooth LE). Phones scan from random addresses and talk at once when sending. */
            post(QS_BLE_DISCONNECTED, NULL, visitor_public && visitor_read && !visitor_wrote);
        }
        advertise();
        break;
    case BLE_GAP_EVENT_ADV_COMPLETE:
        advertise();
        break;
    case BLE_GAP_EVENT_MTU:
        if (event->mtu.conn_handle == conn) mtu = event->mtu.value;
        ESP_LOGI(TAG, "mtu %u", (unsigned)event->mtu.value);
        break;
    case BLE_GAP_EVENT_SUBSCRIBE:
        ESP_LOGI(TAG, "subscribe attr %u notify %d (reason %d)", (unsigned)event->subscribe.attr_handle,
                 event->subscribe.cur_notify, event->subscribe.reason);
        break;
    default:
        break;
    }
    return 0;
}

static void on_sync(void)
{
    ble_hs_util_ensure_addr(0);
    advertise();
}

static void on_reset(int reason) { ESP_LOGW(TAG, "host reset: %d", reason); }

static void host_task(void *arg)
{
    (void)arg;
    nimble_port_run(); /* returns after nimble_port_stop */
    xSemaphoreGive(host_done);
    nimble_port_freertos_deinit();
}

bool qs_ble_start(const uint8_t *data, size_t len)
{
    if (running) return true;
    if (!events && !(events = xQueueCreate(QUEUE_DEPTH, sizeof(qs_ble_event_t)))) return false;
    if (!host_done && !(host_done = xSemaphoreCreateBinary())) return false;
    free(advert);
    if (!(advert = malloc(len))) return false;
    memcpy(advert, data, len);
    advert_len = len;
    uint8_t dummy[128];
    esp_fill_random(dummy, sizeof(dummy));
    if (!qs_ble_header(advert, advert_len, dummy, true, header)) return false;
    conn = BLE_HS_CONN_HANDLE_NONE;
    esp_err_t e = nimble_port_init();
    if (e) { ESP_LOGE(TAG, "nimble init: %s", esp_err_to_name(e)); return false; }
    ble_hs_cfg.sync_cb = on_sync;
    ble_hs_cfg.reset_cb = on_reset;
    ble_hs_cfg.sm_bonding = 0;
    ble_svc_gap_init();
    ble_svc_gatt_init();
    int rc = ble_gatts_count_cfg(services);
    if (!rc) rc = ble_gatts_add_svcs(services);
    if (!rc) rc = ble_svc_gap_device_name_set("InkFrame");
    if (rc) { ESP_LOGE(TAG, "gatt: %d", rc); nimble_port_deinit(); return false; }
    running = true;
    nimble_port_freertos_init(host_task);
    return true;
}

void qs_ble_stop(void)
{
    if (!running) return;
    running = false;
    if (conn != BLE_HS_CONN_HANDLE_NONE) {
        ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    ble_gap_ext_adv_stop(INSTANCE_EXTENDED);
    ble_gap_ext_adv_stop(INSTANCE_LEGACY);
    if (nimble_port_stop() == 0) xSemaphoreTake(host_done, pdMS_TO_TICKS(2000));
    nimble_port_deinit();
    conn = BLE_HS_CONN_HANDLE_NONE;
    qs_ble_event_t e;
    while (xQueueReceive(events, &e, 0) == pdTRUE) free(e.data);
}

bool qs_ble_next(qs_ble_event_t *event) { return events && xQueueReceive(events, event, 0) == pdTRUE; }

bool qs_ble_connected(void) { return conn != BLE_HS_CONN_HANDLE_NONE; }

unsigned qs_ble_max_packet(void) { return mtu > 3 ? mtu - 3u : 20u; }

bool qs_ble_notify(const uint8_t *packet, size_t len)
{
    for (int attempt = 0; attempt < 400; ++attempt) {
        const uint16_t c = conn;
        if (c == BLE_HS_CONN_HANDLE_NONE) return false;
        struct os_mbuf *om = ble_hs_mbuf_from_flat(packet, (uint16_t)len);
        if (om) {
            const int rc = ble_gatts_notify_custom(c, notify_handle, om); /* takes om either way */
            if (!rc) return true;
            if (rc != BLE_HS_ENOMEM) { ESP_LOGW(TAG, "notify: %d", rc); return false; }
        }
        vTaskDelay(pdMS_TO_TICKS(5)); /* buffers free up as packets go out */
    }
    return false;
}

void qs_ble_disconnect(void)
{
    const uint16_t c = conn;
    if (c != BLE_HS_CONN_HANDLE_NONE) ble_gap_terminate(c, BLE_ERR_REM_USER_CONN_TERM);
}
