/* Runs the Quick Share receiver core on the PC for test_quickshare.py: listens on a TCP port, takes one
 * connection, saves the kept files in a folder and prints what the screen would show. */
#include "qs_proto.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int conn = -1;
static const char *folder;
static FILE *out_file;

static bool send_all(void *ctx, const uint8_t *data, size_t len)
{
    (void)ctx;
    while (len) {
        const ssize_t n = send(conn, data, len, MSG_NOSIGNAL);
        if (n <= 0) return false;
        data += n;
        len -= (size_t)n;
    }
    return true;
}

static qs_answer_t offer(void *ctx, qs_session_t *s)
{
    (void)ctx;
    bool any = false;
    for (unsigned i = 0; i < s->file_count; ++i) {
        s->files[i].keep = qs_is_photo(&s->files[i]);
        any |= s->files[i].keep;
        printf("OFFER %s %s %lld %s\n", s->files[i].name, s->files[i].mime, (long long)s->files[i].size,
               s->files[i].keep ? "keep" : "skip");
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

static void changed(void *ctx, const qs_session_t *s)
{
    (void)ctx;
    static int last_state = -1;
    if ((int)s->state != last_state) {
        printf("STATE %d peer=%s pin=%s error=%s\n", s->state, s->peer, s->pin, s->error ? s->error : "-");
        last_state = (int)s->state;
    }
    fflush(stdout);
}

static bool read_all(uint8_t *buf, size_t len)
{
    while (len) {
        const ssize_t n = recv(conn, buf, len, 0);
        if (n <= 0) return false;
        buf += n;
        len -= (size_t)n;
    }
    return true;
}

int main(int argc, char **argv)
{
    if (argc != 3) { fprintf(stderr, "usage: qs_host FOLDER PORTFILE\n"); return 2; }
    folder = argv[1];
    if (!qs_crypto_init()) return 1;
    const int server = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t addr_len = sizeof(addr);
    if (bind(server, (struct sockaddr *)&addr, sizeof(addr)) || listen(server, 1) ||
        getsockname(server, (struct sockaddr *)&addr, &addr_len)) return 1;
    FILE *port = fopen(argv[2], "w");
    fprintf(port, "%d\n", ntohs(addr.sin_port));
    fclose(port);
    conn = accept(server, NULL, NULL);
    const qs_callbacks_t cb = {.send = send_all, .offer = offer, .file_begin = file_begin, .file_data = file_data,
                               .file_end = file_end, .changed = changed};
    static qs_session_t s;
    qs_session_init(&s, &cb);
    for (;;) {
        struct pollfd p = {.fd = conn, .events = POLLIN};
        if (poll(&p, 1, 1000) == 0) { if (!qs_session_tick(&s)) break; continue; }
        uint8_t prefix[4];
        if (!read_all(prefix, 4)) { printf("CLOSED\n"); break; }
        const uint32_t len = (uint32_t)prefix[0] << 24 | (uint32_t)prefix[1] << 16 | (uint32_t)prefix[2] << 8 | prefix[3];
        if (len > QS_MAX_FRAME) { printf("TOO LARGE\n"); break; }
        uint8_t *frame = malloc(len ? len : 1);
        if (!frame || !read_all(frame, len)) { free(frame); printf("CLOSED\n"); break; }
        const bool more = qs_session_frame(&s, frame, len);
        free(frame);
        if (!more) break;
    }
    qs_session_close(&s);
    printf("FINAL %d error=%s bytes=%lld/%lld\n", s.state, s.error ? s.error : "-", (long long)s.bytes_done,
           (long long)s.bytes_total);
    qs_session_free(&s);
    close(conn);
    close(server);
    return 0;
}
