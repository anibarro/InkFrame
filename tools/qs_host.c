/* Runs the Quick Share receiver core on the PC for test_quickshare.py: listens on a TCP port, saves the kept
 * files in a folder and prints what the screen would show.
 *
 * qs_host FOLDER PORTFILE           one phone over TCP, as on a Wi-Fi network
 * qs_host FOLDER PORTFILE ble       the first connection stands for the Bluetooth link: each weave packet goes
 *                                   as a 2-byte big-endian length and the packet, both ways (MTU 185). The
 *                                   session offers a "hotspot" at 127.0.0.1 on the same port, and a second
 *                                   connection there is the phone after joining it. */
#include "qs_proto.h"
#include "qs_weave.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static const char *folder;
static FILE *out_file;
static qs_session_t s;
static qs_weave_t weave;
static int link_fd = -1;     /* first connection: TCP, or the Bluetooth stand-in */
static int upgraded_fd = -1; /* the phone on the hotspot */
static int reading_fd = -1;  /* where session frames come from now */

static bool send_fd(int fd, const uint8_t *data, size_t len)
{
    while (len) {
        const ssize_t n = send(fd, data, len, MSG_NOSIGNAL);
        if (n <= 0) return false;
        data += n;
        len -= (size_t)n;
    }
    return true;
}

static bool send_tcp(void *ctx, const uint8_t *data, size_t len) { return send_fd(*(int *)ctx, data, len); }

static bool notify(void *ctx, const uint8_t *packet, size_t len)
{
    (void)ctx;
    const uint8_t head[2] = {(uint8_t)(len >> 8), (uint8_t)len};
    return send_fd(link_fd, head, 2) && send_fd(link_fd, packet, len);
}

static bool weave_frame(void *ctx, const uint8_t *frame, size_t len)
{
    (void)ctx;
    return qs_session_frame(&s, frame, len);
}

static qs_answer_t offer(void *ctx, qs_session_t *session)
{
    (void)ctx;
    bool any = false;
    for (unsigned i = 0; i < session->file_count; ++i) {
        session->files[i].keep = qs_is_photo(&session->files[i]);
        any |= session->files[i].keep;
        printf("OFFER %s %s %lld %s\n", session->files[i].name, session->files[i].mime, (long long)session->files[i].size,
               session->files[i].keep ? "keep" : "skip");
    }
    return any ? QS_ACCEPT : QS_UNSUPPORTED;
}

static bool file_begin(void *ctx, qs_file_t *f)
{
    (void)ctx;
    char name[QS_NAME_BYTES], path[512];
    qs_card_name(f, name, sizeof(name));
    snprintf(path, sizeof(path), "%s/%s", folder, name);
    out_file = fopen(path, "wb");
    printf("BEGIN %s\n", name);
    return out_file != NULL;
}

static bool file_data(void *ctx, qs_file_t *f, const uint8_t *data, size_t len)
{
    (void)ctx; (void)f;
    return fwrite(data, 1, len, out_file) == len;
}

static void file_end(void *ctx, qs_file_t *f, bool complete)
{
    (void)ctx;
    fclose(out_file);
    out_file = NULL;
    printf("END %s %s\n", f->name, complete ? "complete" : "partial");
}

static void changed(void *ctx, const qs_session_t *session)
{
    (void)ctx;
    static int last_state = -1;
    if ((int)session->state != last_state) {
        printf("STATE %d peer=%s pin=%s error=%s\n", session->state, session->peer, session->pin,
               session->error ? session->error : "-");
        last_state = (int)session->state;
    }
    fflush(stdout);
}

static void switched(void *ctx)
{
    reading_fd = *(int *)ctx;
    printf("SWITCHED\n");
    fflush(stdout);
}

static bool read_all(int fd, uint8_t *buf, size_t len)
{
    while (len) {
        const ssize_t n = recv(fd, buf, len, 0);
        if (n <= 0) return false;
        buf += n;
        len -= (size_t)n;
    }
    return true;
}

/* One [4-byte length][message] frame; NULL when the connection closed or the frame is too large. */
static uint8_t *read_frame(int fd, uint32_t *len)
{
    uint8_t prefix[4];
    if (!read_all(fd, prefix, 4)) return NULL;
    *len = (uint32_t)prefix[0] << 24 | (uint32_t)prefix[1] << 16 | (uint32_t)prefix[2] << 8 | prefix[3];
    if (*len > QS_MAX_FRAME) return NULL;
    uint8_t *frame = malloc(*len ? *len : 1);
    if (frame && !read_all(fd, frame, *len)) { free(frame); return NULL; }
    return frame;
}

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + t.tv_nsec / 1e9;
}

int main(int argc, char **argv)
{
    if (argc != 3 && argc != 4) { fprintf(stderr, "usage: qs_host FOLDER PORTFILE [ble]\n"); return 2; }
    folder = argv[1];
    const bool ble = argc == 4 && !strcmp(argv[3], "ble");
    if (!qs_crypto_init()) return 1;
    const int server = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t addr_len = sizeof(addr);
    if (bind(server, (struct sockaddr *)&addr, sizeof(addr)) || listen(server, 2) ||
        getsockname(server, (struct sockaddr *)&addr, &addr_len)) return 1;
    FILE *port = fopen(argv[2], "w");
    fprintf(port, "%d\n", ntohs(addr.sin_port));
    fclose(port);
    link_fd = accept(server, NULL, NULL);
    qs_callbacks_t cb = {.send = send_tcp, .ctx = &link_fd, .offer = offer, .file_begin = file_begin,
                         .file_data = file_data, .file_end = file_end, .changed = changed, .switch_channel = switched};
    qs_session_init(&s, &cb);
    if (ble) {
        const qs_weave_cb_t wcb = {.notify = notify, .frame = weave_frame};
        qs_weave_init(&weave, &wcb, 185 - 3);
        s.cb.send = qs_weave_send;
        s.cb.ctx = &weave;
        qs_hotspot_t h = {.port = ntohs(addr.sin_port), .frequency = 2437};
        snprintf(h.ssid, sizeof(h.ssid), "DIRECT-zz-InkFrame");
        snprintf(h.password, sizeof(h.password), "secret-pass");
        snprintf(h.gateway, sizeof(h.gateway), "127.0.0.1");
        qs_session_offer_hotspot(&s, &h);
    }
    reading_fd = link_fd;
    bool more = true;
    double introduced_at = 0;
    while (more) {
        /* The link while it is the way in; the listener while an upgrade is offered. */
        struct pollfd p[2] = {{.fd = reading_fd, .events = POLLIN}, {.fd = server, .events = POLLIN}};
        const int count = s.upgrade == QS_UPGRADE_OFFERED && upgraded_fd < 0 ? 2 : 1;
        const int ready = poll(p, (nfds_t)count, 1000);
        if (s.upgrade == QS_UPGRADE_INTRODUCED && now() - introduced_at > 5) qs_session_upgrade_finish(&s);
        if (ready == 0) { if (!qs_session_tick(&s)) break; continue; }
        if (count == 2 && (p[1].revents & POLLIN)) {
            upgraded_fd = accept(server, NULL, NULL);
            uint32_t len;
            uint8_t *frame = read_frame(upgraded_fd, &len);
            const bool ours = frame && qs_session_upgrade_intro(&s, frame, len, send_tcp, &upgraded_fd);
            free(frame);
            printf("INTRO %s\n", ours ? "accepted" : "refused");
            fflush(stdout);
            if (!ours) { close(upgraded_fd); upgraded_fd = -1; }
            else introduced_at = now();
            if (s.state == QS_FAILED) break;
            continue;
        }
        if (!(p[0].revents & (POLLIN | POLLHUP))) continue;
        if (ble && reading_fd == link_fd) {
            uint8_t head[2], packet[600];
            if (!read_all(link_fd, head, 2)) { printf("CLOSED\n"); break; }
            const size_t n = (size_t)head[0] << 8 | head[1];
            if (n > sizeof(packet) || !read_all(link_fd, packet, n)) { printf("CLOSED\n"); break; }
            more = qs_weave_input(&weave, packet, n);
            if (!more && weave.closed) printf("SOCKET CLOSED\n");
            /* The Bluetooth link closing after the switch is expected. */
            if (!more && s.upgrade == QS_UPGRADE_DONE && s.state != QS_FAILED) more = true;
        } else {
            uint32_t len;
            uint8_t *frame = read_frame(reading_fd, &len);
            if (!frame) { printf("CLOSED\n"); break; }
            more = qs_session_frame(&s, frame, len);
            free(frame);
        }
    }
    qs_session_close(&s);
    printf("FINAL %d error=%s bytes=%lld/%lld upgrade=%d\n", s.state, s.error ? s.error : "-", (long long)s.bytes_done,
           (long long)s.bytes_total, s.upgrade);
    qs_session_free(&s);
    qs_weave_free(&weave);
    if (upgraded_fd >= 0) close(upgraded_fd);
    close(link_fd);
    close(server);
    return 0;
}
