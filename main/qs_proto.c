#include "qs_proto.h"
#include "pb.h"
#include "psa/crypto.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Field and enum numbers from the .proto files NearDrop collected from Chromium. */
enum { OFFLINE_VERSION = 1, OFFLINE_V1 = 2 };
enum { V1_TYPE = 1, V1_CONNECTION_REQUEST = 2, V1_CONNECTION_RESPONSE = 3, V1_PAYLOAD_TRANSFER = 4,
       V1_BANDWIDTH_UPGRADE = 5, V1_KEEP_ALIVE = 6, V1_DISCONNECTION = 7 };
enum { FRAME_CONNECTION_REQUEST = 1, FRAME_CONNECTION_RESPONSE = 2, FRAME_PAYLOAD_TRANSFER = 3,
       FRAME_BANDWIDTH_UPGRADE = 4, FRAME_KEEP_ALIVE = 5, FRAME_DISCONNECTION = 6 };
enum { REQUEST_ENDPOINT_ID = 1, REQUEST_ENDPOINT_INFO = 6 };
/* Bandwidth upgrade negotiation. */
enum { BWU_EVENT = 1, BWU_PATH_INFO = 2, BWU_CLIENT_INTRODUCTION = 3, BWU_CLIENT_INTRODUCTION_ACK = 4 };
enum { BWU_PATH_AVAILABLE = 1, BWU_LAST_WRITE = 2, BWU_SAFE_TO_CLOSE = 3, BWU_INTRODUCTION = 4, BWU_FAILURE = 5,
       BWU_INTRODUCTION_ACK = 6 };
enum { PATH_MEDIUM = 1, PATH_HOTSPOT = 2, PATH_SUPPORTS_DISABLING_ENCRYPTION = 7, PATH_SUPPORTS_ACK = 9, MEDIUM_WIFI_HOTSPOT = 3 };
enum { HOTSPOT_SSID = 1, HOTSPOT_PASSWORD = 2, HOTSPOT_PORT = 3, HOTSPOT_GATEWAY = 4, HOTSPOT_FREQUENCY = 5 };
enum { INTRODUCTION_ENDPOINT_ID = 1 };
enum { DISCONNECTION_REQUEST_SAFE = 1, DISCONNECTION_ACK_SAFE = 2 };
enum { RESPONSE_STATUS = 1, RESPONSE_RESPONSE = 3, RESPONSE_OS_INFO = 4, RESPONSE_ACCEPT = 1, OS_LINUX = 100 };
enum { PT_PACKET_TYPE = 1, PT_HEADER = 2, PT_CHUNK = 3, PT_CONTROL = 4, PACKET_DATA = 1, PACKET_CONTROL = 2 };
enum { CONTROL_ERROR = 1, CONTROL_CANCELED = 2 };
enum { HEADER_ID = 1, HEADER_TYPE = 2, HEADER_TOTAL_SIZE = 3, HEADER_SENSITIVE = 4, PAYLOAD_BYTES = 1, PAYLOAD_FILE = 2 };
enum { CHUNK_FLAGS = 1, CHUNK_OFFSET = 2, CHUNK_BODY = 3, CHUNK_LAST = 1 };
enum { UKEY_TYPE = 1, UKEY_DATA = 2, UKEY_ALERT = 1, UKEY_CLIENT_INIT = 2, UKEY_SERVER_INIT = 3, UKEY_CLIENT_FINISH = 4 };
enum { INIT_VERSION = 1, INIT_RANDOM = 2, INIT_COMMITMENTS = 3, INIT_NEXT_PROTOCOL = 4, INIT_CIPHER = 3, INIT_PUBLIC_KEY = 4 };
enum { COMMITMENT_CIPHER = 1, COMMITMENT_HASH = 2, P256_SHA512 = 100 };
enum { KEY_TYPE = 1, KEY_EC_P256 = 2, EC_P256 = 1, POINT_X = 1, POINT_Y = 2 };
enum { SECURE_HEADER_AND_BODY = 1, SECURE_SIGNATURE = 2, HB_HEADER = 1, HB_BODY = 2 };
enum { HEADER_SIG_SCHEME = 1, HEADER_ENC_SCHEME = 2, HEADER_IV = 5, HEADER_METADATA = 6, HMAC_SHA256 = 1, AES_256_CBC = 2 };
enum { META_TYPE = 1, META_VERSION = 2, DEVICE_TO_DEVICE_MESSAGE = 13 };
enum { D2D_MESSAGE = 1, D2D_SEQUENCE = 2 };
/* Sharing frames (wire_format.proto). */
enum { SHARE_VERSION = 1, SHARE_V1 = 2, SV1_TYPE = 1, SV1_INTRODUCTION = 2, SV1_RESPONSE = 3, SV1_PAIRED_ENCRYPTION = 4,
       SV1_PAIRED_RESULT = 5 };
enum { SHARE_INTRODUCTION = 1, SHARE_RESPONSE = 2, SHARE_PAIRED_ENCRYPTION = 3, SHARE_PAIRED_RESULT = 4, SHARE_CANCEL = 6 };
enum { INTRO_FILE = 1, FILE_NAME = 1, FILE_PAYLOAD_ID = 3, FILE_SIZE = 4, FILE_MIME = 5 };
enum { PAIRED_SIGNED_DATA = 1, PAIRED_SECRET_ID_HASH = 2, PAIRED_STATUS = 1, PAIRED_UNABLE = 3 };

#define BYTES_PAYLOAD_MAX (1024 * 1024)
#define KEEP_ALIVE_TICKS 10

static const char NEXT_PROTOCOL[] = "AES_256_CBC-HMAC_SHA256";

/* ---- Crypto ---- */

bool qs_crypto_init(void) { return psa_crypto_init() == PSA_SUCCESS; }

static bool hmac(const uint8_t *key, size_t key_len, const uint8_t *a, size_t a_len, const uint8_t *b, size_t b_len,
                 uint8_t out[32])
{
    uint8_t k[64] = {0}, pad[64], inner[32];
    size_t n;
    if (key_len > 64) {
        if (psa_hash_compute(PSA_ALG_SHA_256, key, key_len, k, 32, &n) != PSA_SUCCESS) return false;
    } else if (key_len) {
        memcpy(k, key, key_len);
    }
    for (int pass = 0; pass < 2; ++pass) {
        for (int i = 0; i < 64; ++i) pad[i] = k[i] ^ (pass ? 0x5c : 0x36);
        psa_hash_operation_t op = PSA_HASH_OPERATION_INIT;
        bool ok = psa_hash_setup(&op, PSA_ALG_SHA_256) == PSA_SUCCESS && psa_hash_update(&op, pad, 64) == PSA_SUCCESS;
        if (!pass) ok = ok && psa_hash_update(&op, a, a_len) == PSA_SUCCESS && (!b_len || psa_hash_update(&op, b, b_len) == PSA_SUCCESS);
        else ok = ok && psa_hash_update(&op, inner, 32) == PSA_SUCCESS;
        ok = ok && psa_hash_finish(&op, pass ? out : inner, 32, &n) == PSA_SUCCESS;
        if (!ok) { psa_hash_abort(&op); return false; }
    }
    return true;
}

bool qs_hmac_sha256(const uint8_t key[32], const uint8_t *data, size_t len, uint8_t out[32])
{
    return hmac(key, 32, data, len, NULL, 0, out);
}

bool qs_hkdf(const uint8_t *salt, size_t salt_len, const uint8_t *ikm, size_t ikm_len, const uint8_t *info,
             size_t info_len, uint8_t *out, size_t out_len)
{
    uint8_t prk[32], t[32 + 1], block[32];
    if (out_len > 255 * 32 || !hmac(salt, salt_len, ikm, ikm_len, NULL, 0, prk)) return false;
    size_t done = 0, t_len = 0;
    for (uint8_t i = 1; done < out_len; ++i) {
        /* T(i) = HMAC(PRK, T(i-1) | info | i) */
        uint8_t *msg = malloc(t_len + info_len + 1);
        if (!msg) return false;
        memcpy(msg, t, t_len);
        if (info_len) memcpy(msg + t_len, info, info_len);
        msg[t_len + info_len] = i;
        const bool ok = hmac(prk, 32, msg, t_len + info_len + 1, NULL, 0, block);
        free(msg);
        if (!ok) return false;
        memcpy(t, block, 32);
        t_len = 32;
        const size_t n = out_len - done < 32 ? out_len - done : 32;
        memcpy(out + done, block, n);
        done += n;
    }
    return true;
}

static bool sha256(const void *data, size_t len, uint8_t out[32])
{
    size_t n;
    return psa_hash_compute(PSA_ALG_SHA_256, data, len, out, 32, &n) == PSA_SUCCESS;
}

static bool equal_ct(const uint8_t *a, const uint8_t *b, size_t len)
{
    uint8_t diff = 0;
    for (size_t i = 0; i < len; ++i) diff |= a[i] ^ b[i];
    return !diff;
}

static bool random_bytes(void *out, size_t len) { return psa_generate_random(out, len) == PSA_SUCCESS; }

void qs_pin_from_auth(const uint8_t auth[32], char pin[5])
{
    int hash = 0, multiplier = 1;
    for (int i = 0; i < 32; ++i) {
        hash = (hash + (int8_t)auth[i] * multiplier) % 9973;
        multiplier = multiplier * 31 % 9973;
    }
    snprintf(pin, 5, "%04d", hash < 0 ? -hash : hash);
}

static bool import_aes(const uint8_t key[32], bool encrypt, uint32_t *id)
{
    psa_key_attributes_t a = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&a, PSA_KEY_TYPE_AES);
    psa_set_key_bits(&a, 256);
    psa_set_key_usage_flags(&a, encrypt ? PSA_KEY_USAGE_ENCRYPT : PSA_KEY_USAGE_DECRYPT);
    psa_set_key_algorithm(&a, PSA_ALG_CBC_PKCS7);
    psa_key_id_t k;
    if (psa_import_key(&a, key, 32, &k) != PSA_SUCCESS) return false;
    *id = k;
    return true;
}

/* AES-256-CBC with PKCS#7 padding; out needs len + 32 bytes. */
static bool aes_cbc(uint32_t key, bool encrypt, const uint8_t iv[16], const uint8_t *in, size_t len, uint8_t *out,
                    size_t *out_len)
{
    psa_cipher_operation_t op = PSA_CIPHER_OPERATION_INIT;
    size_t a = 0, b = 0;
    const psa_status_t setup = encrypt ? psa_cipher_encrypt_setup(&op, key, PSA_ALG_CBC_PKCS7)
                                       : psa_cipher_decrypt_setup(&op, key, PSA_ALG_CBC_PKCS7);
    if (setup != PSA_SUCCESS || psa_cipher_set_iv(&op, iv, 16) != PSA_SUCCESS ||
        psa_cipher_update(&op, in, len, out, len + 32, &a) != PSA_SUCCESS ||
        psa_cipher_finish(&op, out + a, len + 32 - a, &b) != PSA_SUCCESS) {
        psa_cipher_abort(&op);
        return false;
    }
    *out_len = a + b;
    return true;
}

/* ---- Advertising names ---- */

size_t qs_base64url(const uint8_t *data, size_t len, char *out, size_t size)
{
    static const char abc[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    size_t n = 0;
    for (size_t i = 0; i < len; i += 3) {
        const uint32_t v = (uint32_t)data[i] << 16 | (i + 1 < len ? (uint32_t)data[i + 1] << 8 : 0) | (i + 2 < len ? data[i + 2] : 0);
        const size_t chars = len - i >= 3 ? 4 : len - i + 1;
        for (size_t c = 0; c < chars; ++c)
            if (n + 1 < size) out[n++] = abc[(v >> (18 - 6 * c)) & 63];
    }
    if (size) out[n] = 0;
    return n;
}

void qs_service_name(const char endpoint_id[4], char out[16])
{
    uint8_t raw[10] = {0x23, (uint8_t)endpoint_id[0], (uint8_t)endpoint_id[1], (uint8_t)endpoint_id[2],
                       (uint8_t)endpoint_id[3], 0xfc, 0x9f, 0x5e, 0, 0};
    qs_base64url(raw, sizeof(raw), out, 16);
}

void qs_endpoint_info(uint8_t device_type, const char *name, const uint8_t random16[16], char *out, size_t size)
{
    uint8_t raw[1 + 16 + 1 + 64];
    size_t name_len = strlen(name);
    if (name_len > 64) name_len = 64;
    raw[0] = (uint8_t)((device_type & 7) << 1); /* version 0, visible */
    memcpy(raw + 1, random16, 16);
    raw[17] = (uint8_t)name_len;
    memcpy(raw + 18, name, name_len);
    qs_base64url(raw, 18 + name_len, out, size);
}

/* ---- Sending ---- */

static void fail(qs_session_t *s, const char *why)
{
    if (s->state != QS_FAILED && !s->error) s->error = why;
    s->state = QS_FAILED;
}

static void changed(qs_session_t *s)
{
    if (s->cb.changed) s->cb.changed(s->cb.ctx, s);
}

static bool send_with(bool (*send)(void *, const uint8_t *, size_t), void *ctx, const uint8_t *msg, size_t len)
{
    const uint8_t prefix[4] = {(uint8_t)(len >> 24), (uint8_t)(len >> 16), (uint8_t)(len >> 8), (uint8_t)len};
    return send(ctx, prefix, 4) && send(ctx, msg, len);
}

static bool send_raw(qs_session_t *s, const uint8_t *msg, size_t len)
{
    if (!send_with(s->cb.send, s->cb.ctx, msg, len)) {
        fail(s, "CONNECTION LOST");
        return false;
    }
    s->ticks_since_send = 0;
    return true;
}

/* An offline frame in the clear, whatever the session's state (the upgrade's own messages). False if it could
 * not be sent; the session's state is left alone. */
static bool send_plain(const pb_writer_t *v1, bool (*send)(void *, const uint8_t *, size_t), void *ctx)
{
    uint8_t frame_buf[64];
    pb_writer_t frame = pb_writer(frame_buf, sizeof(frame_buf));
    pb_put_varint(&frame, OFFLINE_VERSION, 1);
    pb_put_message(&frame, OFFLINE_V1, v1);
    return !frame.overflow && send_with(send, ctx, frame.buf, frame.len);
}

/* An offline frame: in the clear during the handshake, else inside a secure message. */
static bool send_offline(qs_session_t *s, const pb_writer_t *v1)
{
    uint8_t frame_buf[1024], d2d_buf[1100], cipher[1100 + 32], hb_buf[1300], header_buf[96], meta_buf[8], msg_buf[1400];
    pb_writer_t frame = pb_writer(frame_buf, sizeof(frame_buf));
    pb_put_varint(&frame, OFFLINE_VERSION, 1);
    pb_put_message(&frame, OFFLINE_V1, v1);
    if (frame.overflow) { fail(s, "FRAME TOO LARGE"); return false; }
    if (!s->encrypted) return send_raw(s, frame.buf, frame.len);

    pb_writer_t d2d = pb_writer(d2d_buf, sizeof(d2d_buf));
    pb_put_bytes(&d2d, D2D_MESSAGE, frame.buf, frame.len);
    pb_put_varint(&d2d, D2D_SEQUENCE, (uint64_t)(int64_t)++s->send_seq);
    uint8_t iv[16];
    size_t cipher_len;
    if (d2d.overflow || !random_bytes(iv, 16) || !aes_cbc(s->encrypt_key, true, iv, d2d.buf, d2d.len, cipher, &cipher_len)) {
        fail(s, "ENCRYPTION FAILED");
        return false;
    }
    pb_writer_t meta = pb_writer(meta_buf, sizeof(meta_buf));
    pb_put_varint(&meta, META_TYPE, DEVICE_TO_DEVICE_MESSAGE);
    pb_put_varint(&meta, META_VERSION, 1);
    pb_writer_t header = pb_writer(header_buf, sizeof(header_buf));
    pb_put_varint(&header, HEADER_SIG_SCHEME, HMAC_SHA256);
    pb_put_varint(&header, HEADER_ENC_SCHEME, AES_256_CBC);
    pb_put_bytes(&header, HEADER_IV, iv, 16);
    pb_put_message(&header, HEADER_METADATA, &meta);
    pb_writer_t hb = pb_writer(hb_buf, sizeof(hb_buf));
    pb_put_message(&hb, HB_HEADER, &header);
    pb_put_bytes(&hb, HB_BODY, cipher, cipher_len);
    uint8_t signature[32];
    if (hb.overflow || !qs_hmac_sha256(s->send_hmac, hb.buf, hb.len, signature)) { fail(s, "ENCRYPTION FAILED"); return false; }
    pb_writer_t msg = pb_writer(msg_buf, sizeof(msg_buf));
    pb_put_message(&msg, SECURE_HEADER_AND_BODY, &hb);
    pb_put_bytes(&msg, SECURE_SIGNATURE, signature, 32);
    if (msg.overflow) { fail(s, "FRAME TOO LARGE"); return false; }
    return send_raw(s, msg.buf, msg.len);
}

static bool send_keep_alive(qs_session_t *s, bool ack)
{
    uint8_t ka_buf[4], v1_buf[16];
    pb_writer_t ka = pb_writer(ka_buf, sizeof(ka_buf));
    pb_put_varint(&ka, 1, ack);
    pb_writer_t v1 = pb_writer(v1_buf, sizeof(v1_buf));
    pb_put_varint(&v1, V1_TYPE, FRAME_KEEP_ALIVE);
    pb_put_message(&v1, V1_KEEP_ALIVE, &ka);
    return send_offline(s, &v1);
}

static bool send_disconnection(qs_session_t *s)
{
    uint8_t v1_buf[8];
    pb_writer_t v1 = pb_writer(v1_buf, sizeof(v1_buf));
    pb_put_varint(&v1, V1_TYPE, FRAME_DISCONNECTION);
    pb_put_bytes(&v1, V1_DISCONNECTION, NULL, 0);
    return send_offline(s, &v1);
}

/* A sharing frame goes as a bytes payload: one chunk with all of it, then an empty last chunk, as Android does. */
static bool send_sharing(qs_session_t *s, const pb_writer_t *v1frame)
{
    uint8_t share_buf[300], header_buf[40], chunk_buf[320], pt_buf[400], v1_buf[420];
    pb_writer_t share = pb_writer(share_buf, sizeof(share_buf));
    pb_put_varint(&share, SHARE_VERSION, 1);
    pb_put_message(&share, SHARE_V1, v1frame);
    int64_t id;
    if (!random_bytes(&id, sizeof(id))) return false;
    id &= INT64_MAX;
    for (int last = 0; last < 2; ++last) {
        pb_writer_t header = pb_writer(header_buf, sizeof(header_buf));
        pb_put_varint(&header, HEADER_ID, (uint64_t)id);
        pb_put_varint(&header, HEADER_TYPE, PAYLOAD_BYTES);
        pb_put_varint(&header, HEADER_TOTAL_SIZE, share.len);
        pb_put_varint(&header, HEADER_SENSITIVE, 0);
        pb_writer_t chunk = pb_writer(chunk_buf, sizeof(chunk_buf));
        pb_put_varint(&chunk, CHUNK_FLAGS, last ? CHUNK_LAST : 0);
        pb_put_varint(&chunk, CHUNK_OFFSET, last ? share.len : 0);
        if (!last) pb_put_bytes(&chunk, CHUNK_BODY, share.buf, share.len);
        pb_writer_t pt = pb_writer(pt_buf, sizeof(pt_buf));
        pb_put_varint(&pt, PT_PACKET_TYPE, PACKET_DATA);
        pb_put_message(&pt, PT_HEADER, &header);
        pb_put_message(&pt, PT_CHUNK, &chunk);
        pb_writer_t v1 = pb_writer(v1_buf, sizeof(v1_buf));
        pb_put_varint(&v1, V1_TYPE, FRAME_PAYLOAD_TRANSFER);
        pb_put_message(&v1, V1_PAYLOAD_TRANSFER, &pt);
        if (share.overflow || v1.overflow) { fail(s, "FRAME TOO LARGE"); return false; }
        if (!send_offline(s, &v1)) return false;
    }
    return true;
}

/* A bandwidth upgrade message with only its event (LAST_WRITE, SAFE_TO_CLOSE), encrypted on the current link. */
static bool send_upgrade_event(qs_session_t *s, int event)
{
    uint8_t b_buf[4], v1_buf[16];
    pb_writer_t b = pb_writer(b_buf, sizeof(b_buf));
    pb_put_varint(&b, BWU_EVENT, (uint64_t)event);
    pb_writer_t v1 = pb_writer(v1_buf, sizeof(v1_buf));
    pb_put_varint(&v1, V1_TYPE, FRAME_BANDWIDTH_UPGRADE);
    pb_put_message(&v1, V1_BANDWIDTH_UPGRADE, &b);
    return send_offline(s, &v1);
}

static bool send_hotspot_offer(qs_session_t *s)
{
    const qs_hotspot_t *h = &s->hotspot;
    uint8_t cred_buf[160], path_buf[200], b_buf[220], v1_buf[240];
    pb_writer_t cred = pb_writer(cred_buf, sizeof(cred_buf));
    pb_put_string(&cred, HOTSPOT_SSID, h->ssid);
    pb_put_string(&cred, HOTSPOT_PASSWORD, h->password);
    pb_put_varint(&cred, HOTSPOT_PORT, (uint64_t)(int64_t)h->port);
    pb_put_string(&cred, HOTSPOT_GATEWAY, h->gateway);
    pb_put_varint(&cred, HOTSPOT_FREQUENCY, (uint64_t)(int64_t)h->frequency);
    pb_writer_t path = pb_writer(path_buf, sizeof(path_buf));
    pb_put_varint(&path, PATH_MEDIUM, MEDIUM_WIFI_HOTSPOT);
    pb_put_message(&path, PATH_HOTSPOT, &cred);
    pb_put_varint(&path, PATH_SUPPORTS_DISABLING_ENCRYPTION, 0);
    pb_put_varint(&path, PATH_SUPPORTS_ACK, 1);
    pb_writer_t b = pb_writer(b_buf, sizeof(b_buf));
    pb_put_varint(&b, BWU_EVENT, BWU_PATH_AVAILABLE);
    pb_put_message(&b, BWU_PATH_INFO, &path);
    pb_writer_t v1 = pb_writer(v1_buf, sizeof(v1_buf));
    pb_put_varint(&v1, V1_TYPE, FRAME_BANDWIDTH_UPGRADE);
    pb_put_message(&v1, V1_BANDWIDTH_UPGRADE, &b);
    if (cred.overflow || path.overflow || b.overflow || v1.overflow) { fail(s, "FRAME TOO LARGE"); return false; }
    return send_offline(s, &v1);
}

static bool send_response(qs_session_t *s, qs_answer_t answer)
{
    uint8_t r_buf[4], v1_buf[16];
    pb_writer_t r = pb_writer(r_buf, sizeof(r_buf));
    pb_put_varint(&r, 1, answer);
    pb_writer_t v1 = pb_writer(v1_buf, sizeof(v1_buf));
    pb_put_varint(&v1, SV1_TYPE, SHARE_RESPONSE);
    pb_put_message(&v1, SV1_RESPONSE, &r);
    return send_sharing(s, &v1);
}

/* ---- Session ---- */

void qs_session_init(qs_session_t *s, const qs_callbacks_t *cb)
{
    memset(s, 0, sizeof(*s));
    s->cb = *cb;
    s->state = QS_WAIT_REQUEST;
}

static void end_open_files(qs_session_t *s)
{
    for (unsigned i = 0; i < s->file_count; ++i)
        if (s->files[i].open) {
            s->files[i].open = false;
            if (s->cb.file_end) s->cb.file_end(s->cb.ctx, &s->files[i], false);
        }
}

void qs_session_close(qs_session_t *s)
{
    if (s->state != QS_FAILED && s->state != QS_FINISHED && s->state != QS_REJECTED && s->state > QS_WAIT_CONNECTION_RESPONSE)
        (void)send_disconnection(s);
    end_open_files(s);
}

void qs_session_free(qs_session_t *s)
{
    end_open_files(s);
    if (s->private_key) psa_destroy_key(s->private_key);
    if (s->encrypt_key) psa_destroy_key(s->encrypt_key);
    if (s->decrypt_key) psa_destroy_key(s->decrypt_key);
    s->private_key = s->encrypt_key = s->decrypt_key = 0;
    free(s->client_init); free(s->server_init);
    s->client_init = s->server_init = NULL;
    for (int i = 0; i < 2; ++i) { free(s->bytes[i].data); s->bytes[i].data = NULL; }
    memset(s->send_hmac, 0, 32); memset(s->recv_hmac, 0, 32);
}

bool qs_session_tick(qs_session_t *s)
{
    if (!s->encrypted || s->state >= QS_FINISHED) return true;
    if (++s->ticks_since_send < KEEP_ALIVE_TICKS) return true;
    return send_keep_alive(s, false);
}

/* ---- Handshake ---- */

static bool on_connection_request(qs_session_t *s, const uint8_t *frame, size_t len)
{
    const uint8_t *v1, *req, *info;
    size_t v1_len, req_len, info_len;
    uint64_t type;
    if (!pb_get_bytes(frame, len, OFFLINE_V1, &v1, &v1_len) || !pb_get_varint(v1, v1_len, V1_TYPE, &type) ||
        type != FRAME_CONNECTION_REQUEST || !pb_get_bytes(v1, v1_len, V1_CONNECTION_REQUEST, &req, &req_len)) {
        fail(s, "NOT A QUICK SHARE PHONE");
        return false;
    }
    /* endpoint info: a flags byte, 16 bytes we do not need, then the name with a length byte. */
    if (pb_get_bytes(req, req_len, REQUEST_ENDPOINT_INFO, &info, &info_len) && info_len > 18) {
        size_t n = info[17];
        if (n > info_len - 18) n = info_len - 18;
        if (n >= sizeof(s->peer)) n = sizeof(s->peer) - 1;
        memcpy(s->peer, info + 18, n);
        s->peer[n] = 0;
    }
    if (!s->peer[0]) snprintf(s->peer, sizeof(s->peer), "PHONE");
    const uint8_t *id;
    size_t id_len;
    if (pb_get_bytes(req, req_len, REQUEST_ENDPOINT_ID, &id, &id_len) && id_len < sizeof(s->peer_id)) {
        memcpy(s->peer_id, id, id_len);
        s->peer_id[id_len] = 0;
    }
    s->state = QS_WAIT_CLIENT_INIT;
    changed(s);
    return true;
}

/* Java's BigInteger.toByteArray, which the phone uses for the point coordinates: big-endian two's
 * complement, as short as possible. */
static void put_signed(pb_writer_t *w, uint32_t number, const uint8_t coord[32])
{
    uint8_t b[33];
    size_t start = 0;
    while (start < 31 && !coord[start] && !(coord[start + 1] & 0x80)) ++start;
    size_t n = 0;
    if (coord[start] & 0x80) b[n++] = 0;
    memcpy(b + n, coord + start, 32 - start);
    pb_put_bytes(w, number, b, n + 32 - start);
}

/* The other way: the last 32 bytes, left-padded when the number is shorter. */
static bool get_coord(const uint8_t *data, size_t len, uint8_t out[32])
{
    if (len > 33 || !len) return false;
    if (len == 33) { if (data[0]) return false; ++data; --len; }
    memset(out, 0, 32);
    memcpy(out + 32 - len, data, len);
    return true;
}

static bool on_client_init(qs_session_t *s, const uint8_t *frame, size_t len)
{
    const uint8_t *data, *random, *proto;
    size_t data_len, random_len, proto_len;
    uint64_t type, version;
    if (!pb_get_varint(frame, len, UKEY_TYPE, &type) || type != UKEY_CLIENT_INIT ||
        !pb_get_bytes(frame, len, UKEY_DATA, &data, &data_len) || !pb_get_varint(data, data_len, INIT_VERSION, &version) ||
        version != 1 || !pb_get_bytes(data, data_len, INIT_RANDOM, &random, &random_len) || random_len != 32 ||
        !pb_get_bytes(data, data_len, INIT_NEXT_PROTOCOL, &proto, &proto_len) || proto_len != strlen(NEXT_PROTOCOL) ||
        memcmp(proto, NEXT_PROTOCOL, proto_len)) {
        fail(s, "KEY EXCHANGE FAILED");
        return false;
    }
    bool found = false;
    pb_reader_t r = pb_reader(data, data_len);
    pb_field_t f;
    while (!found && pb_next(&r, &f)) {
        uint64_t cipher;
        const uint8_t *hash;
        size_t hash_len;
        if (f.number == INIT_COMMITMENTS && f.wire == PB_BYTES && pb_get_varint(f.data, f.len, COMMITMENT_CIPHER, &cipher) &&
            cipher == P256_SHA512 && pb_get_bytes(f.data, f.len, COMMITMENT_HASH, &hash, &hash_len) && hash_len == 64) {
            memcpy(s->commitment, hash, 64);
            found = true;
        }
    }
    if (!found) { fail(s, "KEY EXCHANGE FAILED"); return false; }
    s->client_init = malloc(len);
    if (!s->client_init) { fail(s, "OUT OF MEMORY"); return false; }
    memcpy(s->client_init, frame, len);
    s->client_init_len = len;

    psa_key_attributes_t a = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&a, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1));
    psa_set_key_bits(&a, 256);
    psa_set_key_usage_flags(&a, PSA_KEY_USAGE_DERIVE);
    psa_set_key_algorithm(&a, PSA_ALG_ECDH);
    psa_key_id_t key;
    uint8_t pub[65], server_random[32];
    size_t pub_len;
    if (psa_generate_key(&a, &key) != PSA_SUCCESS) { fail(s, "KEY EXCHANGE FAILED"); return false; }
    s->private_key = key;
    if (psa_export_public_key(key, pub, sizeof(pub), &pub_len) != PSA_SUCCESS || pub_len != 65 ||
        !random_bytes(server_random, 32)) {
        fail(s, "KEY EXCHANGE FAILED");
        return false;
    }
    uint8_t point_buf[80], key_buf[96], init_buf[160], msg_buf[180];
    pb_writer_t point = pb_writer(point_buf, sizeof(point_buf));
    put_signed(&point, POINT_X, pub + 1);
    put_signed(&point, POINT_Y, pub + 33);
    pb_writer_t gkey = pb_writer(key_buf, sizeof(key_buf));
    pb_put_varint(&gkey, KEY_TYPE, EC_P256);
    pb_put_message(&gkey, KEY_EC_P256, &point);
    pb_writer_t init = pb_writer(init_buf, sizeof(init_buf));
    pb_put_varint(&init, INIT_VERSION, 1);
    pb_put_bytes(&init, INIT_RANDOM, server_random, 32);
    pb_put_varint(&init, INIT_CIPHER, P256_SHA512);
    pb_put_message(&init, INIT_PUBLIC_KEY, &gkey);
    pb_writer_t msg = pb_writer(msg_buf, sizeof(msg_buf));
    pb_put_varint(&msg, UKEY_TYPE, UKEY_SERVER_INIT);
    pb_put_message(&msg, UKEY_DATA, &init);
    if (msg.overflow) { fail(s, "KEY EXCHANGE FAILED"); return false; }
    s->server_init = malloc(msg.len);
    if (!s->server_init) { fail(s, "OUT OF MEMORY"); return false; }
    memcpy(s->server_init, msg.buf, msg.len);
    s->server_init_len = msg.len;
    if (!send_raw(s, msg.buf, msg.len)) return false;
    s->state = QS_WAIT_CLIENT_FINISH;
    return true;
}

static bool derive_keys(qs_session_t *s, const uint8_t secret[32])
{
    static const uint8_t d2d_salt[32] = {0x82, 0xAA, 0x55, 0xA0, 0xD3, 0x97, 0xF8, 0x83, 0x46, 0xCA, 0x1C, 0xEE, 0x8D, 0x39, 0x09, 0xB9,
                                         0x5F, 0x13, 0xFA, 0x7D, 0xEB, 0x1D, 0x4A, 0xB3, 0x83, 0x76, 0xB8, 0x25, 0x6D, 0xA8, 0x55, 0x10};
    const size_t info_len = s->client_init_len + s->server_init_len;
    uint8_t *info = malloc(info_len);
    if (!info) return false;
    memcpy(info, s->client_init, s->client_init_len);
    memcpy(info + s->client_init_len, s->server_init, s->server_init_len);
    uint8_t auth[32], next[32], client[32], server[32], sm_salt[32], key[32];
    bool ok = qs_hkdf((const uint8_t *)"UKEY2 v1 auth", 13, secret, 32, info, info_len, auth, 32) &&
              qs_hkdf((const uint8_t *)"UKEY2 v1 next", 13, secret, 32, info, info_len, next, 32);
    free(info);
    ok = ok && qs_hkdf(d2d_salt, 32, next, 32, (const uint8_t *)"client", 6, client, 32) &&
         qs_hkdf(d2d_salt, 32, next, 32, (const uint8_t *)"server", 6, server, 32) && sha256("SecureMessage", 13, sm_salt);
    /* We are the server: we decrypt with the client's keys and encrypt with the server's. */
    ok = ok && qs_hkdf(sm_salt, 32, client, 32, (const uint8_t *)"ENC:2", 5, key, 32) && import_aes(key, false, &s->decrypt_key);
    ok = ok && qs_hkdf(sm_salt, 32, client, 32, (const uint8_t *)"SIG:1", 5, s->recv_hmac, 32);
    ok = ok && qs_hkdf(sm_salt, 32, server, 32, (const uint8_t *)"ENC:2", 5, key, 32) && import_aes(key, true, &s->encrypt_key);
    ok = ok && qs_hkdf(sm_salt, 32, server, 32, (const uint8_t *)"SIG:1", 5, s->send_hmac, 32);
    if (ok) qs_pin_from_auth(auth, s->pin);
    memset(key, 0, 32); memset(next, 0, 32); memset(client, 0, 32); memset(server, 0, 32);
    return ok;
}

static bool on_client_finish(qs_session_t *s, const uint8_t *frame, size_t len)
{
    uint8_t hash[64];
    size_t n;
    const uint8_t *data, *pubkey, *point, *x, *y;
    size_t data_len, pubkey_len, point_len, x_len, y_len;
    uint64_t type;
    uint8_t peer[65] = {4};
    if (!pb_get_varint(frame, len, UKEY_TYPE, &type) || type != UKEY_CLIENT_FINISH ||
        psa_hash_compute(PSA_ALG_SHA_512, frame, len, hash, sizeof(hash), &n) != PSA_SUCCESS || !equal_ct(hash, s->commitment, 64) ||
        !pb_get_bytes(frame, len, UKEY_DATA, &data, &data_len) || !pb_get_bytes(data, data_len, 1, &pubkey, &pubkey_len) ||
        !pb_get_bytes(pubkey, pubkey_len, KEY_EC_P256, &point, &point_len) || !pb_get_bytes(point, point_len, POINT_X, &x, &x_len) ||
        !pb_get_bytes(point, point_len, POINT_Y, &y, &y_len) || !get_coord(x, x_len, peer + 1) || !get_coord(y, y_len, peer + 33)) {
        fail(s, "KEY EXCHANGE FAILED");
        return false;
    }
    uint8_t shared[32], secret[32];
    if (psa_raw_key_agreement(PSA_ALG_ECDH, s->private_key, peer, sizeof(peer), shared, sizeof(shared), &n) != PSA_SUCCESS ||
        n != 32 || !sha256(shared, 32, secret) || !derive_keys(s, secret)) {
        fail(s, "KEY EXCHANGE FAILED");
        return false;
    }
    memset(shared, 0, 32); memset(secret, 0, 32);
    psa_destroy_key(s->private_key);
    s->private_key = 0;
    s->state = QS_WAIT_CONNECTION_RESPONSE;
    return true;
}

static bool on_connection_response(qs_session_t *s, const uint8_t *frame, size_t len)
{
    const uint8_t *v1;
    size_t v1_len;
    uint64_t type;
    if (!pb_get_bytes(frame, len, OFFLINE_V1, &v1, &v1_len) || !pb_get_varint(v1, v1_len, V1_TYPE, &type)) {
        fail(s, "UNEXPECTED MESSAGE");
        return false;
    }
    if (type == FRAME_KEEP_ALIVE) return true;
    if (type == FRAME_DISCONNECTION) { fail(s, "PHONE CLOSED IT"); return false; }
    if (type != FRAME_CONNECTION_RESPONSE) { fail(s, "UNEXPECTED MESSAGE"); return false; }
    const uint8_t *resp;
    size_t resp_len;
    uint64_t answer;
    if (pb_get_bytes(v1, v1_len, V1_CONNECTION_RESPONSE, &resp, &resp_len) &&
        pb_get_varint(resp, resp_len, RESPONSE_RESPONSE, &answer) && answer != RESPONSE_ACCEPT) {
        fail(s, "PHONE DECLINED");
        return false;
    }
    uint8_t os_buf[8], r_buf[24], out_buf[40];
    pb_writer_t os = pb_writer(os_buf, sizeof(os_buf));
    pb_put_varint(&os, 1, OS_LINUX);
    pb_writer_t r = pb_writer(r_buf, sizeof(r_buf));
    pb_put_varint(&r, RESPONSE_STATUS, 0);
    pb_put_varint(&r, RESPONSE_RESPONSE, RESPONSE_ACCEPT);
    pb_put_message(&r, RESPONSE_OS_INFO, &os);
    pb_writer_t out = pb_writer(out_buf, sizeof(out_buf));
    pb_put_varint(&out, V1_TYPE, FRAME_CONNECTION_RESPONSE);
    pb_put_message(&out, V1_CONNECTION_RESPONSE, &r);
    if (!send_offline(s, &out)) return false;
    s->encrypted = true;

    /* "Paired key encryption": only meaningful with Google's account certificates; random bytes do. */
    uint8_t hash_id[6], signed_data[72], p_buf[96], v1_buf[110];
    if (!random_bytes(hash_id, 6) || !random_bytes(signed_data, 72)) { fail(s, "NO RANDOM NUMBERS"); return false; }
    pb_writer_t p = pb_writer(p_buf, sizeof(p_buf));
    pb_put_bytes(&p, PAIRED_SIGNED_DATA, signed_data, 72);
    pb_put_bytes(&p, PAIRED_SECRET_ID_HASH, hash_id, 6);
    pb_writer_t sv1 = pb_writer(v1_buf, sizeof(v1_buf));
    pb_put_varint(&sv1, SV1_TYPE, SHARE_PAIRED_ENCRYPTION);
    pb_put_message(&sv1, SV1_PAIRED_ENCRYPTION, &p);
    if (!send_sharing(s, &sv1)) return false;
    s->state = QS_WAIT_PAIRED_KEY;
    /* Off Bluetooth as soon as we can: the phone joins our hotspot while the pairing goes on. */
    if (s->offer_hotspot && s->peer_id[0]) {
        if (!send_hotspot_offer(s)) return false;
        s->upgrade = QS_UPGRADE_OFFERED;
    }
    changed(s); /* the PIN */
    return true;
}

/* ---- Sharing frames ---- */

static bool on_introduction(qs_session_t *s, const uint8_t *intro, size_t len)
{
    pb_reader_t r = pb_reader(intro, len);
    pb_field_t f;
    s->file_count = 0;
    bool too_many = false;
    while (pb_next(&r, &f)) {
        if (f.number != INTRO_FILE || f.wire != PB_BYTES) continue;
        if (s->file_count == QS_MAX_FILES) { too_many = true; break; }
        qs_file_t *file = &s->files[s->file_count];
        memset(file, 0, sizeof(*file));
        const uint8_t *str;
        size_t str_len;
        uint64_t v;
        if (pb_get_bytes(f.data, f.len, FILE_NAME, &str, &str_len)) {
            if (str_len >= sizeof(file->name)) str_len = sizeof(file->name) - 1;
            memcpy(file->name, str, str_len);
        }
        if (pb_get_bytes(f.data, f.len, FILE_MIME, &str, &str_len)) {
            if (str_len >= sizeof(file->mime)) str_len = sizeof(file->mime) - 1;
            memcpy(file->mime, str, str_len);
        }
        if (!pb_get_varint(f.data, f.len, FILE_PAYLOAD_ID, &v)) continue;
        file->payload_id = (int64_t)v;
        file->size = pb_get_varint(f.data, f.len, FILE_SIZE, &v) ? (int64_t)v : 0;
        if (file->size < 0) continue;
        ++s->file_count;
    }
    if (r.error) { fail(s, "BAD FILE LIST"); return false; }
    qs_answer_t answer = QS_UNSUPPORTED;
    if (too_many) s->error = "TOO MANY FILES";
    else if (!s->file_count) s->error = "ONLY FILES CAN COME";
    else answer = s->cb.offer(s->cb.ctx, s);
    if (answer != QS_ACCEPT) {
        if (!s->error) s->error = answer == QS_NOT_ENOUGH_SPACE ? "SD CARD IS FULL" : "NO JPG OR PNG";
        if (send_response(s, answer)) (void)send_disconnection(s);
        s->state = QS_REJECTED;
        changed(s);
        return false;
    }
    s->bytes_total = s->bytes_done = 0;
    for (unsigned i = 0; i < s->file_count; ++i)
        if (s->files[i].keep) s->bytes_total += s->files[i].size;
    if (!send_response(s, QS_ACCEPT)) return false;
    s->state = QS_RECEIVING;
    changed(s);
    return true;
}

static bool on_sharing_frame(qs_session_t *s, const uint8_t *frame, size_t len)
{
    const uint8_t *v1, *sub;
    size_t v1_len, sub_len;
    uint64_t type;
    if (!pb_get_bytes(frame, len, SHARE_V1, &v1, &v1_len) || !pb_get_varint(v1, v1_len, SV1_TYPE, &type)) {
        fail(s, "UNEXPECTED MESSAGE");
        return false;
    }
    switch (type) {
    case SHARE_PAIRED_ENCRYPTION: {
        if (s->state != QS_WAIT_PAIRED_KEY) return true;
        uint8_t r_buf[4], v1_buf[16];
        pb_writer_t r = pb_writer(r_buf, sizeof(r_buf));
        pb_put_varint(&r, PAIRED_STATUS, PAIRED_UNABLE);
        pb_writer_t out = pb_writer(v1_buf, sizeof(v1_buf));
        pb_put_varint(&out, SV1_TYPE, SHARE_PAIRED_RESULT);
        pb_put_message(&out, SV1_PAIRED_RESULT, &r);
        if (!send_sharing(s, &out)) return false;
        s->state = QS_WAIT_PAIRED_RESULT;
        return true;
    }
    case SHARE_PAIRED_RESULT:
        if (s->state == QS_WAIT_PAIRED_RESULT) s->state = QS_WAIT_INTRODUCTION;
        return true;
    case SHARE_INTRODUCTION:
        if (s->state != QS_WAIT_INTRODUCTION && s->state != QS_WAIT_PAIRED_RESULT) return true;
        if (!pb_get_bytes(v1, v1_len, SV1_INTRODUCTION, &sub, &sub_len)) { sub = NULL; sub_len = 0; }
        return on_introduction(s, sub ? sub : (const uint8_t *)"", sub_len);
    case SHARE_CANCEL:
        fail(s, "CANCELLED ON PHONE");
        return false;
    default:
        return true;
    }
}

static bool all_done(const qs_session_t *s)
{
    for (unsigned i = 0; i < s->file_count; ++i)
        if (!s->files[i].done) return false;
    return true;
}

static bool on_file_chunk(qs_session_t *s, int64_t id, uint64_t flags, uint64_t offset, const uint8_t *body, size_t body_len)
{
    qs_file_t *file = NULL;
    for (unsigned i = 0; i < s->file_count && !file; ++i)
        if (s->files[i].payload_id == id) file = &s->files[i];
    if (!file || s->state != QS_RECEIVING) { fail(s, "UNKNOWN FILE"); return false; }
    if (file->done) return true;
    if ((int64_t)offset != file->received || file->received + (int64_t)body_len > file->size) {
        fail(s, "FILE OUT OF ORDER");
        return false;
    }
    if (file->keep && !file->open) {
        if (!s->cb.file_begin(s->cb.ctx, file)) { fail(s, s->error ? s->error : "CANNOT WRITE CARD"); return false; }
        file->open = true;
    }
    if (body_len && file->keep && !s->cb.file_data(s->cb.ctx, file, body, body_len)) {
        fail(s, s->error ? s->error : "CANNOT WRITE CARD");
        return false;
    }
    file->received += (int64_t)body_len;
    if (file->keep) s->bytes_done += (int64_t)body_len;
    if (flags & CHUNK_LAST) {
        file->done = true;
        if (file->open) {
            file->open = false;
            s->cb.file_end(s->cb.ctx, file, file->received == file->size);
        }
    }
    changed(s);
    if (all_done(s)) {
        (void)send_disconnection(s);
        s->state = QS_FINISHED;
        changed(s);
        return false;
    }
    return true;
}

static bool on_bytes_chunk(qs_session_t *s, int64_t id, uint64_t total, uint64_t flags, uint64_t offset,
                           const uint8_t *body, size_t body_len)
{
    int slot = -1;
    for (int i = 0; i < 2 && slot < 0; ++i)
        if (s->bytes[i].data && s->bytes[i].id == id) slot = i;
    if (slot < 0) {
        for (int i = 0; i < 2 && slot < 0; ++i)
            if (!s->bytes[i].data) slot = i;
        if (slot < 0 || total > BYTES_PAYLOAD_MAX) { fail(s, "MESSAGE TOO LARGE"); return false; }
        s->bytes[slot].data = malloc(total ? total : 1);
        if (!s->bytes[slot].data) { fail(s, "OUT OF MEMORY"); return false; }
        s->bytes[slot].id = id;
        s->bytes[slot].len = 0;
        s->bytes[slot].cap = total;
    }
    qs_bytes_t *b = &s->bytes[slot];
    if (offset != b->len || body_len > b->cap - b->len) { fail(s, "MESSAGE OUT OF ORDER"); return false; }
    if (body_len) memcpy(b->data + b->len, body, body_len);
    b->len += body_len;
    if (!(flags & CHUNK_LAST)) return true;
    uint8_t *data = b->data;
    const size_t len = b->len;
    b->data = NULL;
    const bool ok = on_sharing_frame(s, data, len);
    free(data);
    return ok;
}

static bool on_payload(qs_session_t *s, const uint8_t *pt, size_t len)
{
    const uint8_t *header, *chunk, *body = NULL;
    size_t header_len, chunk_len, body_len = 0;
    uint64_t packet = PACKET_DATA, id, type, total = 0, flags = 0, offset = 0;
    (void)pb_get_varint(pt, len, PT_PACKET_TYPE, &packet);
    if (!pb_get_bytes(pt, len, PT_HEADER, &header, &header_len) || !pb_get_varint(header, header_len, HEADER_ID, &id) ||
        !pb_get_varint(header, header_len, HEADER_TYPE, &type)) {
        fail(s, "BAD DATA");
        return false;
    }
    if (packet == PACKET_CONTROL) {
        /* Errors and cancels stop the transfer; anything else (acknowledgements) is only news. */
        const uint8_t *control;
        size_t control_len;
        uint64_t event = 0;
        if (pb_get_bytes(pt, len, PT_CONTROL, &control, &control_len)) (void)pb_get_varint(control, control_len, 1, &event);
        if (event == CONTROL_ERROR || event == CONTROL_CANCELED) { fail(s, "CANCELLED ON PHONE"); return false; }
        return true;
    }
    if (packet != PACKET_DATA) return true;
    (void)pb_get_varint(header, header_len, HEADER_TOTAL_SIZE, &total);
    if (!pb_get_bytes(pt, len, PT_CHUNK, &chunk, &chunk_len)) { fail(s, "BAD DATA"); return false; }
    (void)pb_get_varint(chunk, chunk_len, CHUNK_FLAGS, &flags);
    (void)pb_get_varint(chunk, chunk_len, CHUNK_OFFSET, &offset);
    (void)pb_get_bytes(chunk, chunk_len, CHUNK_BODY, &body, &body_len);
    if (type == PAYLOAD_FILE) return on_file_chunk(s, (int64_t)id, flags, offset, body, body_len);
    if (type == PAYLOAD_BYTES) return on_bytes_chunk(s, (int64_t)id, total, flags, offset, body, body_len);
    fail(s, "UNSUPPORTED DATA");
    return false;
}

/* ---- Bandwidth upgrade ---- */

void qs_session_offer_hotspot(qs_session_t *s, const qs_hotspot_t *hotspot)
{
    s->hotspot = *hotspot;
    s->offer_hotspot = true;
}

/* The old link is done: say so in the clear on it, as Nearby does, then move to the new one. */
static bool switch_links(qs_session_t *s)
{
    uint8_t d_buf[8], v1_buf[16];
    pb_writer_t d = pb_writer(d_buf, sizeof(d_buf));
    pb_put_varint(&d, DISCONNECTION_REQUEST_SAFE, 0);
    pb_put_varint(&d, DISCONNECTION_ACK_SAFE, 0);
    pb_writer_t v1 = pb_writer(v1_buf, sizeof(v1_buf));
    pb_put_varint(&v1, V1_TYPE, FRAME_DISCONNECTION);
    pb_put_message(&v1, V1_DISCONNECTION, &d);
    (void)send_plain(&v1, s->cb.send, s->cb.ctx); /* best effort: the old link may be gone already */
    s->cb.send = s->send_new;
    s->cb.ctx = s->send_new_ctx;
    s->upgrade = QS_UPGRADE_DONE;
    s->ticks_since_send = 0;
    if (s->cb.switch_channel) s->cb.switch_channel(s->send_new_ctx);
    return true;
}

static bool on_upgrade_event(qs_session_t *s, int event)
{
    switch (event) {
    case BWU_LAST_WRITE: /* the phone wrote its last on the old link */
        return s->upgrade == QS_UPGRADE_INTRODUCED ? send_upgrade_event(s, BWU_SAFE_TO_CLOSE) : true;
    case BWU_SAFE_TO_CLOSE:
        return s->upgrade == QS_UPGRADE_INTRODUCED ? switch_links(s) : true;
    case BWU_FAILURE: /* the phone could not join: carry on over Bluetooth */
        if (s->upgrade == QS_UPGRADE_OFFERED) s->upgrade = QS_UPGRADE_NONE;
        return true;
    default:
        return true;
    }
}

bool qs_session_upgrade_intro(qs_session_t *s, const uint8_t *frame, size_t len,
                              bool (*send_new)(void *ctx, const uint8_t *data, size_t len), void *new_ctx)
{
    if (s->upgrade != QS_UPGRADE_OFFERED) return false;
    const uint8_t *v1, *b, *intro, *id;
    size_t v1_len, b_len, intro_len, id_len;
    uint64_t type, event;
    if (!pb_get_bytes(frame, len, OFFLINE_V1, &v1, &v1_len) || !pb_get_varint(v1, v1_len, V1_TYPE, &type) ||
        type != FRAME_BANDWIDTH_UPGRADE || !pb_get_bytes(v1, v1_len, V1_BANDWIDTH_UPGRADE, &b, &b_len) ||
        !pb_get_varint(b, b_len, BWU_EVENT, &event) || event != BWU_INTRODUCTION ||
        !pb_get_bytes(b, b_len, BWU_CLIENT_INTRODUCTION, &intro, &intro_len) ||
        !pb_get_bytes(intro, intro_len, INTRODUCTION_ENDPOINT_ID, &id, &id_len) || id_len != strlen(s->peer_id) ||
        memcmp(id, s->peer_id, id_len))
        return false;
    uint8_t b_buf[8], v1_buf[16];
    pb_writer_t ack = pb_writer(b_buf, sizeof(b_buf));
    pb_put_varint(&ack, BWU_EVENT, BWU_INTRODUCTION_ACK);
    pb_put_bytes(&ack, BWU_CLIENT_INTRODUCTION_ACK, NULL, 0);
    pb_writer_t out = pb_writer(v1_buf, sizeof(v1_buf));
    pb_put_varint(&out, V1_TYPE, FRAME_BANDWIDTH_UPGRADE);
    pb_put_message(&out, V1_BANDWIDTH_UPGRADE, &ack);
    if (!send_plain(&out, send_new, new_ctx)) return false;
    s->send_new = send_new;
    s->send_new_ctx = new_ctx;
    s->upgrade = QS_UPGRADE_INTRODUCED;
    /* Our last write on the old link. If that link is already gone, carry straight on over the new one. */
    const qs_state_t state = s->state;
    if (!send_upgrade_event(s, BWU_LAST_WRITE)) {
        s->state = state;
        s->error = NULL;
        (void)switch_links(s);
    }
    return true;
}

void qs_session_upgrade_finish(qs_session_t *s)
{
    if (s->upgrade == QS_UPGRADE_INTRODUCED) (void)switch_links(s);
}

static bool on_secure_message(qs_session_t *s, const uint8_t *frame, size_t len)
{
    const uint8_t *hb, *sig, *header, *body, *iv;
    size_t hb_len, sig_len, header_len, body_len, iv_len;
    uint8_t mac[32];
    if (!pb_get_bytes(frame, len, SECURE_HEADER_AND_BODY, &hb, &hb_len) || !pb_get_bytes(frame, len, SECURE_SIGNATURE, &sig, &sig_len) ||
        sig_len != 32 || !qs_hmac_sha256(s->recv_hmac, hb, hb_len, mac) || !equal_ct(mac, sig, 32)) {
        fail(s, "BAD SIGNATURE");
        return false;
    }
    if (!pb_get_bytes(hb, hb_len, HB_HEADER, &header, &header_len) || !pb_get_bytes(hb, hb_len, HB_BODY, &body, &body_len) ||
        !pb_get_bytes(header, header_len, HEADER_IV, &iv, &iv_len) || iv_len != 16 || body_len % 16) {
        fail(s, "BAD DATA");
        return false;
    }
    uint8_t *plain = malloc(body_len + 32);
    size_t plain_len;
    if (!plain) { fail(s, "OUT OF MEMORY"); return false; }
    if (!aes_cbc(s->decrypt_key, false, iv, body, body_len, plain, &plain_len)) {
        free(plain);
        fail(s, "CANNOT DECRYPT");
        return false;
    }
    const uint8_t *msg, *v1;
    size_t msg_len, v1_len;
    uint64_t seq, type;
    bool ok = false;
    if (!pb_get_bytes(plain, plain_len, D2D_MESSAGE, &msg, &msg_len) || !pb_get_varint(plain, plain_len, D2D_SEQUENCE, &seq)) {
        fail(s, "BAD DATA");
    } else if ((int32_t)seq != ++s->recv_seq) {
        fail(s, "MESSAGE OUT OF ORDER");
    } else if (!pb_get_bytes(msg, msg_len, OFFLINE_V1, &v1, &v1_len) || !pb_get_varint(v1, v1_len, V1_TYPE, &type)) {
        fail(s, "BAD DATA");
    } else {
        const uint8_t *sub;
        size_t sub_len;
        switch (type) {
        case FRAME_PAYLOAD_TRANSFER:
            if (pb_get_bytes(v1, v1_len, V1_PAYLOAD_TRANSFER, &sub, &sub_len)) ok = on_payload(s, sub, sub_len);
            else fail(s, "BAD DATA");
            break;
        case FRAME_KEEP_ALIVE: {
            uint64_t ack = 0;
            if (pb_get_bytes(v1, v1_len, V1_KEEP_ALIVE, &sub, &sub_len)) (void)pb_get_varint(sub, sub_len, 1, &ack);
            ok = ack ? true : send_keep_alive(s, true);
            break;
        }
        case FRAME_DISCONNECTION:
            if (s->state == QS_RECEIVING && all_done(s)) s->state = QS_FINISHED;
            else fail(s, s->state == QS_RECEIVING ? "PHONE STOPPED SENDING" : "PHONE CLOSED IT");
            changed(s);
            break;
        case FRAME_BANDWIDTH_UPGRADE: {
            uint64_t event = 0;
            if (pb_get_bytes(v1, v1_len, V1_BANDWIDTH_UPGRADE, &sub, &sub_len)) (void)pb_get_varint(sub, sub_len, BWU_EVENT, &event);
            ok = on_upgrade_event(s, (int)event);
            break;
        }
        default:
            ok = true; /* anything newer: ignored */
            break;
        }
    }
    free(plain);
    return ok;
}

bool qs_session_frame(qs_session_t *s, const uint8_t *frame, size_t len)
{
    const qs_state_t before = s->state;
    bool ok;
    switch (s->state) {
    case QS_WAIT_REQUEST: ok = on_connection_request(s, frame, len); break;
    case QS_WAIT_CLIENT_INIT: ok = on_client_init(s, frame, len); break;
    case QS_WAIT_CLIENT_FINISH: ok = on_client_finish(s, frame, len); break;
    case QS_WAIT_CONNECTION_RESPONSE: ok = on_connection_response(s, frame, len); break;
    case QS_FINISHED: case QS_REJECTED: case QS_FAILED: return false;
    default: ok = on_secure_message(s, frame, len); break;
    }
    if (!ok && s->state != QS_FINISHED && s->state != QS_REJECTED) fail(s, "PROTOCOL ERROR");
    if (s->state != before) changed(s);
    return ok;
}

/* ---- Files ---- */

static bool ends_with(const char *s, const char *suffix)
{
    const size_t n = strlen(s), m = strlen(suffix);
    if (n < m) return false;
    for (size_t i = 0; i < m; ++i) {
        char c = s[n - m + i];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if (c != suffix[i]) return false;
    }
    return true;
}

static const char *photo_ext(const qs_file_t *file)
{
    if (ends_with(file->name, ".jpg") || ends_with(file->name, ".jpeg")) return NULL; /* already right */
    if (ends_with(file->name, ".png")) return NULL;
    if (!strcmp(file->mime, "image/jpeg") || !strcmp(file->mime, "image/jpg")) return ".jpg";
    if (!strcmp(file->mime, "image/png")) return ".png";
    return "";
}

bool qs_is_photo(const qs_file_t *file)
{
    const char *ext = photo_ext(file);
    return !ext || *ext;
}

void qs_card_name(const qs_file_t *file, char *out, size_t size)
{
    const char *base = file->name;
    for (const char *p = file->name; *p; ++p)
        if (*p == '/' || *p == '\\') base = p + 1;
    const char *ext = photo_ext(file);
    if (!ext) ext = "";
    const size_t ext_len = strlen(ext);
    size_t n = 0;
    for (const char *p = base; *p && n + ext_len + 1 < size; ++p) {
        const unsigned char c = (unsigned char)*p;
        out[n++] = c < 32 || strchr("\\/:*?\"<>|", c) ? '_' : (char)c;
    }
    while (n && (out[n - 1] == ' ' || out[n - 1] == '.') && !ext_len) --n; /* FAT drops trailing dots and spaces */
    if (!n || out[0] == '.') { /* nothing usable: "photo" with the right extension */
        const bool png = ends_with(file->name, ".png") || !strcmp(file->mime, "image/png");
        snprintf(out, size, "photo%s", png ? ".png" : ".jpg");
        return;
    }
    if (n + ext_len < size) { memcpy(out + n, ext, ext_len); n += ext_len; }
    out[n < size ? n : size - 1] = 0;
}

/* ---- wifi.txt ---- */

static void trimmed(const char *s, size_t n, char *out, size_t size)
{
    while (n && (*s == ' ' || *s == '\t')) { ++s; --n; }
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r')) --n;
    if (n >= size) n = size - 1;
    memcpy(out, s, n);
    out[n] = 0;
}

static bool key_is(const char *line, size_t n, const char *const *keys)
{
    char key[16];
    trimmed(line, n, key, sizeof(key));
    for (char *c = key; *c; ++c) if (*c >= 'A' && *c <= 'Z') *c = (char)(*c - 'A' + 'a');
    for (; *keys; ++keys) if (!strcmp(key, *keys)) return true;
    return false;
}

bool qs_parse_wifi(const char *text, char ssid[33], char password[65])
{
    static const char *const ssid_keys[] = {"ssid", "name", "network", "wifi", NULL};
    static const char *const pass_keys[] = {"password", "pass", "psk", "key", NULL};
    char plain[2][65] = {{0}};
    unsigned plain_count = 0;
    bool keyed = false;
    ssid[0] = password[0] = 0;
    if (text[0] == '\xef' && text[1] == '\xbb' && text[2] == '\xbf') text += 3; /* a BOM from Notepad */
    while (*text) {
        const char *end = strchr(text, '\n');
        const size_t n = end ? (size_t)(end - text) : strlen(text);
        const char *sep = NULL;
        for (size_t i = 0; i < n && !sep; ++i) if (text[i] == '=' || text[i] == ':') sep = text + i;
        if (sep && key_is(text, (size_t)(sep - text), ssid_keys)) {
            trimmed(sep + 1, n - (size_t)(sep + 1 - text), ssid, 33);
            keyed = true;
        } else if (sep && key_is(text, (size_t)(sep - text), pass_keys)) {
            trimmed(sep + 1, n - (size_t)(sep + 1 - text), password, 65);
            keyed = true;
        } else if (plain_count < 2) {
            char line[65];
            trimmed(text, n, line, sizeof(line));
            if (line[0] && line[0] != '#') memcpy(plain[plain_count++], line, sizeof(line));
        }
        text += n + (end ? 1 : 0);
    }
    if (!keyed && plain_count) {
        trimmed(plain[0], strlen(plain[0]), ssid, 33);
        trimmed(plain[1], strlen(plain[1]), password, 65);
    }
    return ssid[0] != 0;
}
