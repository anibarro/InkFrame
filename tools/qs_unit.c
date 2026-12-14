/* Pure parts of the Quick Share receiver for test_quickshare.py: wifi.txt, card names, advertising names,
 * and the mDNS packets (printed as hex for dnspython to check). */
#include "qs_mdns.h"
#include "qs_proto.h"
#include "qs_weave.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static void wifi(const char *text, const char *ssid, const char *password)
{
    char s[33], p[65];
    const bool ok = qs_parse_wifi(text, s, p);
    if (!ssid) { assert(!ok); return; }
    if (!ok || strcmp(s, ssid) || strcmp(p, password)) {
        fprintf(stderr, "wifi.txt %s: got [%s] [%s]\n", text, s, p);
        assert(0);
    }
}

static void card(const char *name, const char *mime, const char *expect, bool photo)
{
    qs_file_t f = {0};
    snprintf(f.name, sizeof(f.name), "%s", name);
    snprintf(f.mime, sizeof(f.mime), "%s", mime);
    char out[QS_NAME_BYTES];
    qs_card_name(&f, out, sizeof(out));
    if (strcmp(out, expect) || qs_is_photo(&f) != photo) {
        fprintf(stderr, "card %s %s: got %s %d\n", name, mime, out, qs_is_photo(&f));
        assert(0);
    }
}

static void hex(const char *label, const uint8_t *data, size_t len)
{
    printf("%s ", label);
    for (size_t i = 0; i < len; ++i) printf("%02x", data[i]);
    printf("\n");
}

int main(void)
{
    wifi("ssid=Home\npassword=secret 123\n", "Home", "secret 123");
    wifi("SSID: Casa Edu\r\nPassword: abc=def\r\n", "Casa Edu", "abc=def");
    wifi("\xef\xbb\xbfMyNet\nhunter2", "MyNet", "hunter2");
    wifi("OpenCafe\n", "OpenCafe", "");
    wifi("# my wifi\nnetwork = Home:5G \npsk=p:w\n", "Home:5G", "p:w");
    wifi("", NULL, NULL);
    wifi("password=only\n", NULL, NULL);

    card("IMG_1.jpg", "image/jpeg", "IMG_1.jpg", true);
    card("IMG_2.JPEG", "image/jpeg", "IMG_2.JPEG", true);
    card("shot.png", "image/png", "shot.png", true);
    card("PXL_123", "image/jpeg", "PXL_123.jpg", true);
    card("a:b?c.jpg", "image/jpeg", "a_b_c.jpg", true);
    card("folder/sub/pic.jpg", "image/jpeg", "pic.jpg", true);
    card(".jpg", "image/jpeg", "photo.jpg", true);
    card("", "image/png", "photo.png", true);
    card("clip.mp4", "video/mp4", "clip.mp4", false);
    card("IMG.heic", "image/heic", "IMG.heic", false);

    char name[16];
    qs_service_name("AbCd", name);
    printf("service %s\n", name);
    const uint8_t salt[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    qs_mdns_t svc = {.ip = {192, 168, 1, 77}, .port = 41234};
    qs_service_name("AbCd", svc.instance);
    snprintf(svc.host, sizeof(svc.host), "inkframe-abcd");
    qs_endpoint_info(3, "InkFrame", salt, svc.txt_n, sizeof(svc.txt_n));
    printf("txt %s\n", svc.txt_n);
    uint8_t out[600];
    hex("announce", out, qs_mdns_announce(&svc, QS_MDNS_TTL, out, sizeof(out)));
    hex("goodbye", out, qs_mdns_announce(&svc, 0, out, sizeof(out)));
    const uint8_t token[2] = {0xab, 0xcd};
    size_t ad_len = qs_ble_advertisement("AbCd", 3, "InkFrame", salt, token, out, sizeof(out));
    hex("advert", out, ad_len);
    uint8_t dummy[128], header[QS_BLE_HEADER_LEN];
    for (int i = 0; i < 128; i++) dummy[i] = (uint8_t)(i * 7);
    if (!qs_crypto_init() || !qs_ble_header(out, ad_len, dummy, true, header)) return 1;
    hex("header", header, sizeof(header));
    /* Queries come from stdin, one hex line each; answers go out the same way. */
    char line[2048];
    while (fgets(line, sizeof(line), stdin)) {
        uint8_t q[1024];
        size_t n = 0;
        for (char *p = line; p[0] && p[1] && p[0] != '\n'; p += 2) { unsigned v; sscanf(p, "%2x", &v); q[n++] = (uint8_t)v; }
        hex("answer", out, qs_mdns_answer(&svc, q, n, false, out, sizeof(out)));
    }
    return 0;
}
