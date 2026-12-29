/*
 * WebRTC for vrec (ROADMAP_SD 5.16). Interface and overall scheme — webrtc.h.
 *
 * Ready-made WebRTC libraries did not fit: go2rtc does not fit into the camera's memory (ROADMAP_SD 5.16), libpeer
 * is designed for the offerer role (PT 96, mid and sendrecv in the answer are hardcoded, it cannot answer a browser offer).
 * The hard parts are taken off the shelf: DTLS — mbedTLS, SRTP — libsrtp (tools/build_webrtc.sh). Here is only what
 * a camera serving a single video on a local network needs:
 *   - ICE-lite (RFC 8445, 2.5): the camera does not check candidates, it only answers the browser's STUN Binding
 *     (MESSAGE-INTEGRITY with ice-pwd, FINGERPRINT). The browser address comes from a request with USE-CANDIDATE (or the first);
 *   - DTLS 1.2, the camera is the server (a=setup:passive). An ECDSA P-256 certificate is created at startup, its SHA-256
 *     goes into the SDP. The browser certificate is checked against the offer's a=fingerprint. SRTP keys — RFC 5764 exporter;
 *   - RTP H.264 (RFC 6184): whole NAL or FU-A, SPS/PPS before IDR if the encoder did not put them. A new client waits
 *     for an IDR, browser PLI/FIR → webrtc_need_idr() → vrec requests an IDR from the encoder. No retransmission (NACK).
 * One UDP socket for everyone: STUN is recognised by the first byte (0–3), DTLS (20–63), RTP/RTCP (128–191) — by address.
 *
 * Audio (ROADMAP_SD 5.20): if audio is enabled in vrec (webrtc_audio) and the offer has PCMA/8000, the answer contains
 * an audio section in the same BUNDLE group (same DTLS and SRTP, its own SSRC). Microphone PCM (16 kHz) comes from
 * the audio thread (webrtc_push_audio): half-band filter and decimation to 8 kHz, G.711 A-law, 20 ms packets
 * to all sessions with audio. The audio RTP timestamp comes from the PCM frame timestamp (µs, same clock as video PTS),
 * and once a second every session stream gets an RTCP SR on one NTP scale (= PTS): the browser uses them to sync A/V.
 * Intercom (ROADMAP_SD 5.21): if the browser sends in the audio section (a=sendrecv/sendonly) and the speaker is on
 * (spk_talk_ok), the answer is sendrecv (or recvonly without camera audio), incoming SRTP with PT PCMA is decrypted
 * (srtp_in, ssrc_any_inbound) and the payload goes to speaker.c (spk_talk): talk handling, buffer and muting of
 * the microphone during a talk are there.
 *
 * Signalling — files in /tmp/webrtc (written and read by cgi-bin/api, httpd with its Basic auth is on the outside):
 *   <id>.offer   first line "src=<stream>", then the browser's SDP offer. id is [0-9A-Za-z], up to 32 characters.
 *                CGI writes a temporary file and renames it, vrec scans the directory every 100 ms
 *                (inotify is disabled in the stock kernel: ENOSYS).
 *   <id>.answer  vrec's reply: "ok <session>" and the SDP answer, or "error <text>". Removed by CGI.
 *   <session>.close  close the session ("stop" button on the page, WHEP DELETE).
 * A session also closes by itself: no STUN from the browser for 30 s (browsers check consent every ~5 s), DTLS
 * close_notify, not connected within 20 s after the answer.
 *
 * Threads: the webrtc thread (socket, signalling directory, handshakes, timeouts) and encoder threads (webrtc_push:
 * packing, SRTP, sendto). Sessions are under g.mtx. srtp_out is touched only by encoder threads, srtp_in and ssl only by webrtc.
 */
#include "webrtc.h"
#include "core/ipcam.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <mbedtls/ctr_drbg.h>
#include <mbedtls/debug.h>
#include <mbedtls/entropy.h>
#include <mbedtls/error.h>
#include <mbedtls/md.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/pk.h>
#include <mbedtls/sha256.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>
#include <psa/crypto.h>
#include <srtp2/srtp.h>

#define MAX_SESSIONS    8               /* for the whole camera (the page is two: main and gun); ~13 KB per session (TLS, SRTP) */
#define DTLS_MTU        1200
#define RTP_PAYLOAD_MAX 1160            /* + 12 header + 10 SRTP tag < DTLS_MTU */
#define CONNECT_TIMEOUT 20.0            /* s from answer to connection */
#define STUN_TIMEOUT    30.0            /* s without STUN from the browser — close the session */
#define SDP_MAX         16384
#define STUN_COOKIE     0x2112A442u

enum { S_FREE, S_ICE, S_DTLS, S_LIVE };

struct session {
    int state, stream;
    char ufrag[9], pwd[25];             /* own ICE credentials */
    char rufrag[64];                    /* browser ufrag (USERNAME is checked) */
    char rfp[100];                      /* browser a=fingerprint (sha-256, "AB:CD:...") */
    int pt;                             /* H.264 payload type from the offer */
    int apt;                            /* PCMA from the offer, -1 — no audio */
    int a_send, a_recv;                 /* camera audio → browser; browser voice → speaker (5.21) */
    unsigned long arecv, arecv_bad;     /* voice packets accepted; dropped (SRTP, wrong PT) */
    uint32_t assrc, ats_base;
    uint16_t aseq;
    unsigned long asent;
    uint32_t voct, aoct;                /* payload bytes — for RTCP SR */
    double v_sr, a_sr;                  /* when the video and audio SR were sent */
    struct sockaddr_in addr;            /* selected browser address */
    int have_addr;
    double created, last_stun;
    mbedtls_ssl_context ssl;
    int ssl_on;
    const uint8_t *in; size_t in_len;   /* datagram for the mbedTLS BIO */
    double t_int, t_fin;                /* DTLS timer: intermediate and final expiry moments */
    unsigned char master[48], randoms[64];
    mbedtls_tls_prf_types prf;
    int have_keys;
    srtp_t srtp_out, srtp_in;
    uint32_t ssrc, ts_base;
    uint16_t seq;
    int wait_key;                       /* video not started yet or broken: wait for IDR */
    unsigned long sent, dropped;
    /* Diagnostics (logged every 10 s on changes, otherwise once a minute): from browser RTCP and own counters. */
    unsigned long frames, nack, nack_pkts, pli, send_err;
    int rr_lost, rr_frac;               /* lost in total, loss fraction over the RR interval (x/256) */
    unsigned rr_jitter;                 /* jitter, 90 kHz units */
    double t_stat;
    unsigned long st_sent, st_frames, st_nack, st_pli, st_err, st_drop;
    int st_lost;
    /* Reassembling ClientHello from fragments (hello_asm): a whole DTLS record for mbedTLS. */
    uint8_t *hello, *hello_got;         /* 13 + 12 + len bytes; marks of received body bytes */
    unsigned hello_len, hello_have;
    int hello_done;
};

struct stream {
    char name[32];
    uint8_t hdr[256]; unsigned hdr_len; /* encoder SPS+PPS (Annex-B) */
    int profile_idc;                    /* from SPS: 66 baseline, 77 main, 100 high */
    volatile int need_idr, clients;
};

static struct {
    int port, fd, wake[2];
    int nstreams;
    struct stream st[WEBRTC_MAX_STREAMS];
    struct session ss[MAX_SESSIONS];
    pthread_mutex_t mtx;
    pthread_t th;
    int running;
    volatile int quit;
    mbedtls_entropy_context ent;
    mbedtls_ctr_drbg_context drbg;
    mbedtls_pk_context key;
    mbedtls_x509_crt crt;
    mbedtls_ssl_config conf;
    char fp[100];                       /* fingerprint of own certificate for SDP */
    /* Audio: only the audio thread (webrtc_push_audio), except audio. */
    int audio;                          /* audio is enabled in vrec */
    int16_t hist[7];                    /* input tail for the 16 → 8 kHz filter */
    int phase;                          /* 0/1: which input sample produces an output one */
    uint8_t apkt[160];                  /* 20 ms of A-law 8 kHz */
    int an;
    uint64_t apts;                      /* timestamp of the packet's first sample, µs */
} g = { .fd = -1, .wake = { -1, -1 }, .mtx = PTHREAD_MUTEX_INITIALIZER };

static void wmsg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void wmsg(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    vmsg("webrtc", fmt, ap);
    va_end(ap);
}

static const char *tls_err(int ret)
{
    static char b[100];

    mbedtls_strerror(ret, b, sizeof(b));
    return b;
}

static void rnd(void *p, size_t n)
{
    mbedtls_ctr_drbg_random(&g.drbg, p, n);
}

static void rnd_str(char *s, int n)     /* ICE: ufrag/pwd from ice-chars, take only letters and digits */
{
    static const char a[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    uint8_t b[32];
    int i;

    rnd(b, n);
    for (i = 0; i < n; i++)
        s[i] = a[b[i] % (sizeof(a) - 1)];
    s[n] = 0;
}

static void fp_hex(const unsigned char *der, size_t len, char *out)
{
    unsigned char h[32];
    int i;

    mbedtls_sha256(der, len, h, 0);
    for (i = 0; i < 32; i++)
        sprintf(out + 3 * i, "%02X%s", h[i], i < 31 ? ":" : "");
}

/* ---------------------------------------------------------------- certificate and DTLS config */

static void tls_debug(void *ctx, int level, const char *file, int line, const char *str)
{
    wmsg("tls %d %s:%d %s", level, strrchr(file, '/') ? strrchr(file, '/') + 1 : file, line, str);
}

static int cert_verify_any(void *ctx, mbedtls_x509_crt *crt, int depth, uint32_t *flags)
{
    *flags = 0;                         /* the browser certificate is self-signed: verify the fingerprint after the handshake */
    return 0;
}

static int tls_init(void)
{
    static const mbedtls_ssl_srtp_profile prof[] = { MBEDTLS_TLS_SRTP_AES128_CM_HMAC_SHA1_80, MBEDTLS_TLS_SRTP_UNSET };
    mbedtls_x509write_cert w;
    unsigned char der[1024], serial[8];
    int ret, len;

    mbedtls_entropy_init(&g.ent);
    mbedtls_ctr_drbg_init(&g.drbg);
    mbedtls_pk_init(&g.key);
    mbedtls_x509_crt_init(&g.crt);
    mbedtls_ssl_config_init(&g.conf);
    psa_crypto_init();
    if ((ret = mbedtls_ctr_drbg_seed(&g.drbg, mbedtls_entropy_func, &g.ent, (const unsigned char *)"vrec", 4)) ||
        (ret = mbedtls_pk_setup(&g.key, mbedtls_pk_info_from_type(MBEDTLS_PK_ECKEY))) ||
        (ret = mbedtls_ecp_gen_key(MBEDTLS_ECP_DP_SECP256R1, mbedtls_pk_ec(g.key), mbedtls_ctr_drbg_random, &g.drbg))) {
        wmsg("key: %s", tls_err(ret));
        return -1;
    }
    mbedtls_x509write_crt_init(&w);
    mbedtls_x509write_crt_set_version(&w, MBEDTLS_X509_CRT_VERSION_3);
    mbedtls_x509write_crt_set_md_alg(&w, MBEDTLS_MD_SHA256);
    mbedtls_x509write_crt_set_subject_key(&w, &g.key);
    mbedtls_x509write_crt_set_issuer_key(&w, &g.key);
    rnd(serial, sizeof(serial));
    serial[0] &= 0x7f;
    if ((ret = mbedtls_x509write_crt_set_subject_name(&w, "CN=vrec")) ||
        (ret = mbedtls_x509write_crt_set_issuer_name(&w, "CN=vrec")) ||
        (ret = mbedtls_x509write_crt_set_serial_raw(&w, serial, sizeof(serial))) ||
        (ret = mbedtls_x509write_crt_set_validity(&w, "20200101000000", "20491231235959"))) {
        mbedtls_x509write_crt_free(&w);
        wmsg("cert: %s", tls_err(ret));
        return -1;
    }
    len = mbedtls_x509write_crt_der(&w, der, sizeof(der), mbedtls_ctr_drbg_random, &g.drbg);
    mbedtls_x509write_crt_free(&w);
    if (len <= 0 || (ret = mbedtls_x509_crt_parse_der(&g.crt, der + sizeof(der) - len, len))) {
        wmsg("cert: %s", tls_err(len <= 0 ? len : ret));
        return -1;
    }
    fp_hex(der + sizeof(der) - len, len, g.fp);

    if ((ret = mbedtls_ssl_config_defaults(&g.conf, MBEDTLS_SSL_IS_SERVER, MBEDTLS_SSL_TRANSPORT_DATAGRAM,
                                           MBEDTLS_SSL_PRESET_DEFAULT))) {
        wmsg("ssl config: %s", tls_err(ret));
        return -1;
    }
    mbedtls_ssl_conf_rng(&g.conf, mbedtls_ctr_drbg_random, &g.drbg);
    if (getenv("WEBRTC_TLS_DEBUG")) {   /* handshake debugging: WEBRTC_TLS_DEBUG=1..4 in the vrec environment */
        mbedtls_ssl_conf_dbg(&g.conf, tls_debug, NULL);
        mbedtls_debug_set_threshold(atoi(getenv("WEBRTC_TLS_DEBUG")));
    }
    mbedtls_ssl_conf_own_cert(&g.conf, &g.crt, &g.key);
    /* The browser certificate is needed (its fingerprint is in the offer) but it has no chain: OPTIONAL + own "CA",
     * cert_verify_any disables signature verification. */
    mbedtls_ssl_conf_authmode(&g.conf, MBEDTLS_SSL_VERIFY_OPTIONAL);
    mbedtls_ssl_conf_ca_chain(&g.conf, &g.crt, NULL);
    mbedtls_ssl_conf_verify(&g.conf, cert_verify_any, NULL);
    /* No CA list in CertificateRequest: otherwise the client (pion, Go crypto/tls) looks for a certificate under CN=vrec,
     * does not find one and sends an empty Certificate. */
    mbedtls_ssl_conf_cert_req_ca_list(&g.conf, MBEDTLS_SSL_CERT_REQ_CA_LIST_DISABLED);
    /* HelloVerifyRequest is not needed: the browser address is already confirmed by STUN with the ICE password. */
    mbedtls_ssl_conf_dtls_cookies(&g.conf, NULL, NULL, NULL);
    mbedtls_ssl_conf_handshake_timeout(&g.conf, 400, 10000);
    if ((ret = mbedtls_ssl_conf_dtls_srtp_protection_profiles(&g.conf, prof))) {
        wmsg("dtls-srtp: %s", tls_err(ret));
        return -1;
    }
    if (srtp_init() != srtp_err_status_ok) {
        wmsg("srtp_init failed");
        return -1;
    }
    return 0;
}

/* ---------------------------------------------------------------- BIO and timer of mbedTLS */

static double mono(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static int bio_send(void *ctx, const unsigned char *b, size_t n)
{
    struct session *s = ctx;
    ssize_t r = sendto(g.fd, b, n, 0, (struct sockaddr *)&s->addr, sizeof(s->addr));

    if (r < 0)
        return errno == EAGAIN || errno == EWOULDBLOCK || errno == ENOBUFS ? MBEDTLS_ERR_SSL_WANT_WRITE
                                                                           : MBEDTLS_ERR_NET_SEND_FAILED;
    return (int)r;
}

static int bio_recv(void *ctx, unsigned char *b, size_t n)
{
    struct session *s = ctx;

    if (!s->in_len)
        return MBEDTLS_ERR_SSL_WANT_READ;
    if (n > s->in_len)
        n = s->in_len;
    memcpy(b, s->in, n);
    s->in_len = 0;
    return (int)n;
}

static void timer_set(void *ctx, uint32_t int_ms, uint32_t fin_ms)
{
    struct session *s = ctx;
    double t = mono();

    s->t_fin = fin_ms ? t + fin_ms / 1000.0 : 0;
    s->t_int = fin_ms ? t + int_ms / 1000.0 : 0;
}

static int timer_get(void *ctx)
{
    struct session *s = ctx;
    double t = mono();

    if (!s->t_fin)
        return -1;
    return t >= s->t_fin ? 2 : t >= s->t_int ? 1 : 0;
}

static void export_keys(void *ctx, mbedtls_ssl_key_export_type type, const unsigned char *secret, size_t len,
                        const unsigned char crand[32], const unsigned char srand[32], mbedtls_tls_prf_types prf)
{
    struct session *s = ctx;

    if (type != MBEDTLS_SSL_KEY_EXPORT_TLS12_MASTER_SECRET || len != sizeof(s->master))
        return;
    memcpy(s->master, secret, len);
    memcpy(s->randoms, crand, 32);
    memcpy(s->randoms + 32, srand, 32);
    s->prf = prf;
    s->have_keys = 1;
}

/* ---------------------------------------------------------------- sessions */

static void session_close(struct session *s, const char *why)
{
    struct stream *st = &g.st[s->stream];

    if (s->state == S_FREE)
        return;
    wmsg("%s: session %s closed (%s), %lu packets sent, %lu frames dropped", st->name, s->ufrag, why,
         s->sent, s->dropped);
    if (s->a_recv)
        wmsg("%s: session %s: %lu voice packets received, %lu rejected", st->name, s->ufrag, s->arecv, s->arecv_bad);
    if (s->state == S_LIVE) {
        st->clients--;
        mbedtls_ssl_close_notify(&s->ssl);
    }
    if (s->ssl_on)
        mbedtls_ssl_free(&s->ssl);
    if (s->srtp_out)
        srtp_dealloc(s->srtp_out);
    if (s->srtp_in)
        srtp_dealloc(s->srtp_in);
    free(s->hello);
    free(s->hello_got);
    memset(s, 0, sizeof(*s));
}

static struct session *by_ufrag(const char *u, size_t n)
{
    int i;

    for (i = 0; i < MAX_SESSIONS; i++)
        if (g.ss[i].state != S_FREE && strlen(g.ss[i].ufrag) == n && !memcmp(g.ss[i].ufrag, u, n))
            return &g.ss[i];
    return NULL;
}

static struct session *by_addr(const struct sockaddr_in *a)
{
    int i;

    for (i = 0; i < MAX_SESSIONS; i++)
        if (g.ss[i].state != S_FREE && g.ss[i].have_addr && g.ss[i].addr.sin_port == a->sin_port &&
            g.ss[i].addr.sin_addr.s_addr == a->sin_addr.s_addr)
            return &g.ss[i];
    return NULL;
}

static int srtp_make(srtp_t *ctx, const unsigned char *key, const unsigned char *salt, int out)
{
    srtp_policy_t p;
    unsigned char k[30];

    memcpy(k, key, 16);
    memcpy(k + 16, salt, 14);
    memset(&p, 0, sizeof(p));
    srtp_crypto_policy_set_aes_cm_128_hmac_sha1_80(&p.rtp);
    srtp_crypto_policy_set_aes_cm_128_hmac_sha1_80(&p.rtcp);
    p.ssrc.type = out ? ssrc_any_outbound : ssrc_any_inbound;
    p.key = k;
    p.window_size = 1024;
    p.allow_repeat_tx = 1;
    return srtp_create(ctx, &p) == srtp_err_status_ok ? 0 : -1;
}

/* Handshake done: verify the browser certificate, derive SRTP keys (RFC 5764, 4.2). */
static int session_live(struct session *s)
{
    const mbedtls_x509_crt *peer = mbedtls_ssl_get_peer_cert(&s->ssl);
    mbedtls_dtls_srtp_info srtp;
    unsigned char km[60];
    char fp[100];
    struct stream *st = &g.st[s->stream];

    if (!peer) {
        session_close(s, "no browser certificate");
        return -1;
    }
    fp_hex(peer->raw.p, peer->raw.len, fp);
    if (strcasecmp(fp, s->rfp)) {
        session_close(s, "browser certificate does not match a=fingerprint");
        return -1;
    }
    mbedtls_ssl_get_dtls_srtp_negotiation_result(&s->ssl, &srtp);
    if (srtp.MBEDTLS_PRIVATE(chosen_dtls_srtp_profile) != MBEDTLS_TLS_SRTP_AES128_CM_HMAC_SHA1_80 || !s->have_keys) {
        session_close(s, "no SRTP_AES128_CM_HMAC_SHA1_80 in DTLS");
        return -1;
    }
    if (mbedtls_ssl_tls_prf(s->prf, s->master, sizeof(s->master), "EXTRACTOR-dtls_srtp", s->randoms,
                            sizeof(s->randoms), km, sizeof(km))) {
        session_close(s, "SRTP key export failed");
        return -1;
    }
    memset(s->master, 0, sizeof(s->master));
    /* client key, server key, client salt, server salt; the camera is the server */
    if (srtp_make(&s->srtp_out, km + 16, km + 46, 1) || srtp_make(&s->srtp_in, km, km + 32, 0)) {
        session_close(s, "srtp_create failed");
        return -1;
    }
    s->state = S_LIVE;
    s->wait_key = 1;
    st->need_idr = 1;
    st->clients++;
    wmsg("%s: session %s playing to %s:%d (%s), %d clients", st->name, s->ufrag, inet_ntoa(s->addr.sin_addr),
         ntohs(s->addr.sin_port), mbedtls_ssl_get_ciphersuite(&s->ssl), st->clients);
    return 0;
}

static void session_handshake(struct session *s)
{
    int ret = mbedtls_ssl_handshake(&s->ssl);

    if (ret == 0)
        session_live(s);
    else if (ret != MBEDTLS_ERR_SSL_WANT_READ && ret != MBEDTLS_ERR_SSL_WANT_WRITE)
        session_close(s, tls_err(ret));
}

/* ---------------------------------------------------------------- STUN (RFC 5389) */

static uint32_t crc32(const uint8_t *p, size_t n)
{
    uint32_t c = 0xffffffffu;
    int k;

    while (n--) {
        c ^= *p++;
        for (k = 0; k < 8; k++)
            c = c & 1 ? (c >> 1) ^ 0xedb88320u : c >> 1;
    }
    return ~c;
}

static void put16(uint8_t *p, unsigned v) { p[0] = v >> 8; p[1] = v; }
static void put32(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static unsigned get16(const uint8_t *p) { return p[0] << 8 | p[1]; }
static uint32_t get32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

static void hmac_sha1(const char *key, const uint8_t *p, size_t n, uint8_t out[20])
{
    mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA1), (const unsigned char *)key, strlen(key), p, n, out);
}

static void stun_in(uint8_t *b, int n, const struct sockaddr_in *from)
{
    const uint8_t *user = NULL;
    unsigned ulen = 0, off, mi = 0, len;
    int use_cand = 0;
    struct session *s;
    uint8_t h[20], r[128];
    const char *colon;

    if (n < 20 || get16(b) != 0x0001 || get32(b + 4) != STUN_COOKIE || (len = get16(b + 2)) + 20 > (unsigned)n)
        return;                         /* Binding Request only */
    for (off = 20; off + 4 <= 20 + len; off += 4 + ((get16(b + off + 2) + 3) & ~3u)) {
        unsigned t = get16(b + off), l = get16(b + off + 2);

        if (off + 4 + l > 20 + len)
            return;
        if (t == 0x0006) {
            user = b + off + 4;
            ulen = l;
        } else if (t == 0x0008 && l == 20) {
            mi = off;
            break;                      /* after MESSAGE-INTEGRITY only FINGERPRINT */
        }
        if (t == 0x0025)
            use_cand = 1;
    }
    if (!user || !mi || !(colon = memchr(user, ':', ulen)))
        return;
    if (!(s = by_ufrag((const char *)user, colon - (const char *)user)))
        return;
    if (s->rufrag[0] && (strlen(s->rufrag) != ulen - (colon + 1 - (const char *)user) ||
                         memcmp(colon + 1, s->rufrag, strlen(s->rufrag))))
        return;
    put16(b + 2, mi - 20 + 24);         /* length — up to the end of MESSAGE-INTEGRITY */
    hmac_sha1(s->pwd, b, mi, h);
    if (memcmp(h, b + mi + 4, 20))
        return;

    /* reply: XOR-MAPPED-ADDRESS, MESSAGE-INTEGRITY, FINGERPRINT */
    put16(r, 0x0101);
    memcpy(r + 4, b + 4, 16);           /* cookie + transaction id */
    put16(r + 20, 0x0020);
    put16(r + 22, 8);
    r[24] = 0;
    r[25] = 1;
    put16(r + 26, ntohs(from->sin_port) ^ (STUN_COOKIE >> 16));
    put32(r + 28, ntohl(from->sin_addr.s_addr) ^ STUN_COOKIE);
    put16(r + 2, 12 + 24);
    put16(r + 32, 0x0008);
    put16(r + 34, 20);
    hmac_sha1(s->pwd, r, 32, r + 36);
    put16(r + 2, 12 + 24 + 8);
    put16(r + 56, 0x8028);
    put16(r + 58, 4);
    put32(r + 60, crc32(r, 56) ^ 0x5354554eu);
    sendto(g.fd, r, 64, 0, (const struct sockaddr *)from, sizeof(*from));

    s->last_stun = mono();
    /* Browser address: the first verified STUN, and the pair nominated by the browser (USE-CANDIDATE) overrides it —
     * until the handshake ends. After that the address does not change: consent checks come from the same pair. */
    if (s->state != S_LIVE && (!s->have_addr || (use_cand && (s->addr.sin_addr.s_addr != from->sin_addr.s_addr ||
                                                              s->addr.sin_port != from->sin_port)))) {
        s->addr = *from;
        s->have_addr = 1;
        if (s->state == S_ICE)
            s->state = S_DTLS;
        mbedtls_ssl_set_client_transport_id(&s->ssl, (const unsigned char *)&from->sin_addr, 4);
    }
}

/* ---------------------------------------------------------------- voice from the browser (intercom, 5.21) */

static void rtp_in(struct session *s, uint8_t *b, int n)
{
    int h, pl;

    if (s->state != S_LIVE || !s->a_recv)
        return;
    if (srtp_unprotect(s->srtp_in, b, &n) != srtp_err_status_ok || n < 12 || (b[1] & 0x7f) != s->apt) {
        s->arecv_bad++;
        return;
    }
    h = 12 + 4 * (b[0] & 0x0f);
    if ((b[0] & 0x10) && h + 4 <= n)            /* header extension (audio level, mid...) */
        h += 4 + 4 * get16(b + h + 2);
    pl = n - h;
    if ((b[0] & 0x20) && pl > 0)                /* padding */
        pl -= b[n - 1];
    if (pl <= 0)
        return;
    if (!s->arecv++)
        wmsg("session %s: voice from browser (PCMA pt %d) goes to the speaker", s->ufrag, s->apt);
    spk_talk((int)(s - g.ss), b + h, pl);
}

/* ---------------------------------------------------------------- RTCP from the browser */

static void rtcp_in(struct session *s, uint8_t *b, int n)
{
    int off = 0;

    if (s->state != S_LIVE || srtp_unprotect_rtcp(s->srtp_in, b, &n) != srtp_err_status_ok)
        return;
    while (off + 4 <= n) {
        int pt = b[off + 1], fmt = b[off] & 0x1f, l = (get16(b + off + 2) + 1) * 4;

        if (pt == 206 && (fmt == 1 || fmt == 4)) { /* PSFB: PLI, FIR */
            s->wait_key = 1;
            s->pli++;
            g.st[s->stream].need_idr = 1;
        } else if (pt == 205 && fmt == 1) {    /* RTPFB: generic NACK, FCI of 4 bytes each: PID + BLP */
            int k;

            for (k = off + 12; k + 4 <= off + l && k + 4 <= n; k += 4) {
                unsigned blp = get16(b + k + 2);

                s->nack++;
                s->nack_pkts++;
                for (; blp; blp &= blp - 1)
                    s->nack_pkts++;
            }
        } else if ((pt == 201 || pt == 200) && (b[off] & 0x1f) && off + l <= n) {   /* RR/SR: first block */
            const uint8_t *rb = b + off + (pt == 201 ? 8 : 28);

            if (rb + 24 <= b + off + l && get32(rb) == s->ssrc) {
                s->rr_frac = rb[4];
                s->rr_lost = (int32_t)(get32(rb + 4) << 8) >> 8;
                s->rr_jitter = get32(rb + 12);
            }
        }
        off += l;
    }
}

/*
 * ClientHello in parts. mbedTLS reassembles any DTLS handshake message from fragments except ClientHello
 * ("ClientHello fragmentation not supported"), while Chrome with the X25519MLKEM768 exchange sends a ~1.8 KB ClientHello
 * in two or three fragments. Collect the fragments (message 0, type 1) by offset and, once complete, give mbedTLS
 * a single record: record header from the first fragment, offset 0 and full length in the handshake header.
 * Per RFC 6347 (4.2.6) the handshake hash takes the unfragmented form anyway, so nothing is substituted.
 * Returns: 1 — ClientHello assembled (s->in points to the record), 0 — keep waiting, -1 — not a fragmented ClientHello
 * (pass the datagram to mbedTLS as is).
 */
static int hello_asm(struct session *s, const uint8_t *b, int n)
{
    int off = 0, got = 0;

    if (s->hello_done)
        return -1;
    while (off + 25 <= n) {
        const uint8_t *r = b + off, *h = r + 13;
        unsigned rl = get16(r + 11), len = get32(h) & 0xffffff, fo = get32(h + 5) & 0xffffff,
                 fl = get32(h + 8) & 0xffffff, i;

        if (off + 13 + rl > (unsigned)n || r[0] != 22 || h[0] != 1 || get16(h + 4) != 0 || 12 + fl > rl ||
            fo + fl > len || len > 8192)
            return s->hello ? 0 : -1;
        if (fo == 0 && fl == len && !s->hello) {    /* whole in one record — mbedTLS handles it itself */
            s->hello_done = 1;
            return -1;
        }
        if (!s->hello) {
            if (!(s->hello = malloc(25 + len)) || !(s->hello_got = calloc(1, len))) {
                free(s->hello);
                s->hello = NULL;
                return -1;
            }
            memcpy(s->hello, r, 13);                /* type, version, epoch and record number — from the first fragment */
            put16(s->hello + 11, 12 + len);
            memcpy(s->hello + 13, h, 6);            /* type, length, message_seq */
            memset(s->hello + 19, 0, 3);            /* fragment_offset = 0 */
            memcpy(s->hello + 22, h + 1, 3);        /* fragment_length = length */
            s->hello_len = len;
        }
        if (len == s->hello_len) {
            memcpy(s->hello + 25 + fo, h + 12, fl);
            for (i = fo; i < fo + fl; i++)
                if (!s->hello_got[i]) {
                    s->hello_got[i] = 1;
                    s->hello_have++;
                }
            got = 1;
        }
        off += 13 + rl;
    }
    if (!got || s->hello_have < s->hello_len)
        return 0;
    s->hello_done = 1;
    s->in = s->hello;
    s->in_len = 25 + s->hello_len;
    return 1;
}

/* Every 10 s if there were losses, NACK, PLI, send errors or skips; otherwise once a minute. */
static void session_stat(struct session *s, double t)
{
    int bad;

    if (!s->t_stat)
        s->t_stat = t;
    if (t - s->t_stat < 10)
        return;
    bad = s->rr_lost != s->st_lost || s->nack != s->st_nack || s->pli != s->st_pli || s->send_err != s->st_err ||
          s->dropped != s->st_drop;
    if (bad || t - s->t_stat >= 60) {
        wmsg("%s: session %s %.0f s: %lu frames, %lu packets (+%lu audio), browser lost %d (+%d, last RR %d%%), jitter %u ms, "
             "NACK %lu (%lu packets), PLI/FIR %lu, send errors %lu, frames dropped %lu",
             g.st[s->stream].name, s->ufrag, t - s->t_stat, s->frames - s->st_frames, s->sent - s->st_sent, s->asent,
             s->rr_lost, s->rr_lost - s->st_lost, s->rr_frac * 100 / 256, s->rr_jitter / 90,
             s->nack - s->st_nack, s->nack_pkts, s->pli - s->st_pli, s->send_err - s->st_err, s->dropped - s->st_drop);
        s->t_stat = t;
        s->st_sent = s->sent, s->st_frames = s->frames, s->st_nack = s->nack, s->st_pli = s->pli;
        s->st_err = s->send_err, s->st_drop = s->dropped, s->st_lost = s->rr_lost;
    }
}

static void udp_in(void)
{
    uint8_t b[2048];
    struct sockaddr_in a;
    socklen_t al = sizeof(a);
    struct session *s;
    int n;

    while ((n = recvfrom(g.fd, b, sizeof(b), 0, (struct sockaddr *)&a, &al)) > 0) {
        pthread_mutex_lock(&g.mtx);
        if (b[0] < 4) {
            stun_in(b, n, &a);
        } else if ((s = by_addr(&a))) {
            if (b[0] >= 20 && b[0] < 64) {          /* DTLS */
                s->in = b;
                s->in_len = n;
                if (s->state == S_DTLS) {
                    if (hello_asm(s, b, n) != 0)    /* 0 — a ClientHello fragment, waiting for the rest */
                        session_handshake(s);
                } else if (s->state == S_LIVE) {
                    uint8_t t[256];
                    int r = mbedtls_ssl_read(&s->ssl, t, sizeof(t));

                    if (r == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY || r == 0)
                        session_close(s, "DTLS close_notify from browser");
                }
                s->in_len = 0;
            } else if (b[0] >= 128 && b[0] < 192 && n >= 8 && b[1] >= 192 && b[1] <= 223) {
                rtcp_in(s, b, n);
            } else if (b[0] >= 128 && b[0] < 192 && n >= 12) {
                rtp_in(s, b, n);
            }
        }
        pthread_mutex_unlock(&g.mtx);
        al = sizeof(a);
    }
}

/* ---------------------------------------------------------------- SDP */

struct media {
    char mline[200], mid[64];
    char rtpmap[160];                   /* a=rtpmap of the section's first PT: pion needs it in a rejected section */
    int video, audio;
    int pt;                             /* selected H.264 / PCMA */
    int dir;                            /* from the browser side: bit 0 — sends, bit 1 — receives (a=sendrecv = 3) */
};

static const char *skip_val(const char *line, const char *key)
{
    size_t n = strlen(key);

    return strncmp(line, key, n) ? NULL : line + n;
}

static void copy_tok(char *d, size_t dn, const char *s)
{
    size_t i = 0;

    while (*s && !isspace((unsigned char)*s) && i + 1 < dn)
        d[i++] = *s++;
    d[i] = 0;
}

static int first_fmt(const char *mline)   /* "m=audio 9 UDP/TLS/RTP/SAVPF 111 63" → 111, otherwise -1 */
{
    const char *p = mline;
    int i;

    for (i = 0; i < 3 && p; i++)
        if ((p = strchr(p, ' ')))
            p++;
    return p && isdigit((unsigned char)*p) ? atoi(p) : -1;
}

/* H.264 from the offer: packetization-mode=1, profile as the encoder's (otherwise any with mode=1). */
struct h264pt { int pt, mode1, prof; char fmtp[160]; };

static int sdp_answer(struct session *s, struct stream *st, const char *offer, char *ans, size_t an, char *err, size_t en)
{
    struct media m[8];
    struct h264pt hp[24];
    int nm = 0, nh = 0, vi = -1, ai = -1, i, n = 0, best = -1, nc = 0;
    char line[512], ufrag[64] = "", pwd[64] = "", fp[128] = "", setup[16] = "";
    const char *p = offer, *v;
    struct ifaddrs *ifa, *it;

    memset(m, 0, sizeof(m));
    while (*p) {
        size_t l = strcspn(p, "\r\n");

        if (l >= sizeof(line))
            l = sizeof(line) - 1;
        memcpy(line, p, l);
        line[l] = 0;
        p += strcspn(p, "\r\n");
        p += strspn(p, "\r\n");

        if ((v = skip_val(line, "m="))) {
            if (nm == (int)(sizeof(m) / sizeof(m[0])))
                break;
            snprintf(m[nm].mline, sizeof(m[nm].mline), "%s", line);
            m[nm].video = !strncmp(v, "video ", 6);
            m[nm].audio = !strncmp(v, "audio ", 6);
            m[nm].pt = -1;
            m[nm].dir = 3;
            if (m[nm].video && vi < 0)
                vi = nm;
            if (m[nm].audio && ai < 0)
                ai = nm;
            nm++;
        } else if ((v = skip_val(line, "a=ice-ufrag:")) && (!nm || nm - 1 == vi || !ufrag[0])) {
            copy_tok(ufrag, sizeof(ufrag), v);
        } else if ((v = skip_val(line, "a=ice-pwd:")) && (!nm || nm - 1 == vi || !pwd[0])) {
            copy_tok(pwd, sizeof(pwd), v);
        } else if ((v = skip_val(line, "a=fingerprint:")) && (!nm || nm - 1 == vi || !fp[0])) {
            snprintf(fp, sizeof(fp), "%s", v);
        } else if ((v = skip_val(line, "a=setup:")) && (!nm || nm - 1 == vi || !setup[0])) {
            copy_tok(setup, sizeof(setup), v);
        } else if (nm && !strcmp(line, "a=sendrecv")) {
            m[nm - 1].dir = 3;
        } else if (nm && !strcmp(line, "a=sendonly")) {
            m[nm - 1].dir = 1;
        } else if (nm && !strcmp(line, "a=recvonly")) {
            m[nm - 1].dir = 2;
        } else if (nm && !strcmp(line, "a=inactive")) {
            m[nm - 1].dir = 0;
        } else if (nm && (v = skip_val(line, "a=mid:"))) {
            copy_tok(m[nm - 1].mid, sizeof(m[nm - 1].mid), v);
        } else if (nm && nm - 1 == ai && m[ai].pt < 0 && (v = skip_val(line, "a=rtpmap:")) && strchr(v, ' ') &&
                   !strncasecmp(strchr(v, ' ') + 1, "PCMA/8000", 9)) {
            m[ai].pt = atoi(v);
            if (!m[ai].rtpmap[0] && atoi(v) == first_fmt(m[ai].mline))
                snprintf(m[ai].rtpmap, sizeof(m[ai].rtpmap), "%s", line);
        } else if (nm && nm - 1 != vi && !m[nm - 1].rtpmap[0] && (v = skip_val(line, "a=rtpmap:")) &&
                   atoi(v) == first_fmt(m[nm - 1].mline)) {
            snprintf(m[nm - 1].rtpmap, sizeof(m[nm - 1].rtpmap), "%s", line);
        } else if (nm && nm - 1 == vi && (v = skip_val(line, "a=rtpmap:"))) {
            int pt = atoi(v);
            const char *c = strchr(v, ' ');

            if (c && !strncasecmp(c + 1, "H264/90000", 10) && nh < (int)(sizeof(hp) / sizeof(hp[0]))) {
                memset(&hp[nh], 0, sizeof(hp[nh]));
                hp[nh++].pt = pt;
            }
        } else if (nm && nm - 1 == vi && (v = skip_val(line, "a=fmtp:"))) {
            int pt = atoi(v);
            const char *c = strchr(v, ' '), *q;

            for (i = 0; c && i < nh; i++) {
                if (hp[i].pt != pt)
                    continue;
                snprintf(hp[i].fmtp, sizeof(hp[i].fmtp), "%s", c + 1);
                hp[i].mode1 = strstr(c, "packetization-mode=1") != NULL;
                if ((q = strstr(c, "profile-level-id=")))
                    hp[i].prof = (int)(strtoul(q + 17, NULL, 16) >> 16);
            }
        }
    }
    if (vi < 0) {
        snprintf(err, en, "no video in offer");
        return -1;
    }
    if (!ufrag[0] || !pwd[0] || strncasecmp(fp, "sha-256 ", 8)) {
        snprintf(err, en, "offer without ice-ufrag/ice-pwd/sha-256 fingerprint");
        return -1;
    }
    if (setup[0] && strcmp(setup, "actpass") && strcmp(setup, "active")) {
        snprintf(err, en, "a=setup:%s: camera can only be DTLS server", setup);
        return -1;
    }
    for (i = 0; i < nh; i++)
        if (hp[i].mode1 && (best < 0 || (hp[i].prof == st->profile_idc && hp[best].prof != st->profile_idc)))
            best = i;
    if (best < 0) {
        snprintf(err, en, "no H.264 with packetization-mode=1 in offer");
        return -1;
    }
    if (hp[best].prof != st->profile_idc)
        wmsg("%s: browser offers no H.264 profile %d, using %s (it may not decode)", st->name, st->profile_idc,
             hp[best].fmtp);
    m[vi].pt = s->pt = hp[best].pt;
    /* Audio: the camera sends the microphone if audio is enabled in vrec and the browser receives; accepts voice (intercom,
     * 5.21) if the speaker is on and the browser sends. Neither — reject the section. */
    s->a_send = s->a_recv = 0;
    if (ai >= 0 && m[ai].pt >= 0) {
        s->a_send = g.audio && (m[ai].dir & 2);
        s->a_recv = spk_talk_ok() && (m[ai].dir & 1);
    }
    s->apt = s->a_send || s->a_recv ? m[ai].pt : -1;
    if (s->apt < 0)
        ai = -1;                        /* reject the audio section like the others */
    snprintf(s->rufrag, sizeof(s->rufrag), "%s", ufrag);
    snprintf(s->rfp, sizeof(s->rfp), "%s", fp + 8);

#define ADD(...) do { n += snprintf(ans + n, an > (size_t)n ? an - n : 0, __VA_ARGS__); } while (0)
    ADD("v=0\r\no=vrec %u 2 IN IP4 0.0.0.0\r\ns=-\r\nt=0 0\r\na=ice-lite\r\na=group:BUNDLE %s%s%s\r\n"
        "a=msid-semantic: WMS vrec\r\n", s->ssrc, ai >= 0 && ai < vi ? m[ai].mid : m[vi].mid,
        ai >= 0 ? " " : "", ai < 0 ? "" : ai < vi ? m[vi].mid : m[ai].mid);
    for (i = 0; i < nm; i++) {
        if (i == ai) {
            ADD("m=audio 9 UDP/TLS/RTP/SAVPF %d\r\nc=IN IP4 0.0.0.0\r\na=rtcp:9 IN IP4 0.0.0.0\r\n"
                "a=ice-ufrag:%s\r\na=ice-pwd:%s\r\na=fingerprint:sha-256 %s\r\na=setup:passive\r\n"
                "a=mid:%s\r\na=%s\r\na=rtcp-mux\r\na=rtpmap:%d PCMA/8000\r\n",
                s->apt, s->ufrag, s->pwd, g.fp, m[ai].mid,
                s->a_send && s->a_recv ? "sendrecv" : s->a_send ? "sendonly" : "recvonly", s->apt);
            if (s->a_send)
                ADD("a=ssrc:%u cname:vrec\r\na=ssrc:%u msid:vrec %s-audio\r\na=msid:vrec %s-audio\r\n",
                    s->assrc, s->assrc, st->name, st->name);
            if (getifaddrs(&ifa) == 0) {
                int k = 0;

                for (it = ifa; it; it = it->ifa_next) {
                    if (!it->ifa_addr || it->ifa_addr->sa_family != AF_INET || !(it->ifa_flags & IFF_UP) ||
                        (it->ifa_flags & IFF_LOOPBACK))
                        continue;
                    ADD("a=candidate:%d 1 udp %u %s %d typ host\r\n", k + 1, (126u << 24) | ((65535u - k) << 8) | 255,
                        inet_ntoa(((struct sockaddr_in *)it->ifa_addr)->sin_addr), g.port);
                    k++;
                }
                freeifaddrs(ifa);
            }
            ADD("a=end-of-candidates\r\n");
            continue;
        }
        if (i != vi) {                  /* everything else (audio, second video, data channel) — reject: port 0, */
            const char *kind = m[i].mline + 2, *port = strchr(kind, ' '),   /* one format */
                       *proto = port ? strchr(port + 1, ' ') : NULL, *fmt = proto ? strchr(proto + 1, ' ') : NULL;

            if (!fmt)
                continue;
            ADD("m=%.*s 0%.*s\r\nc=IN IP4 0.0.0.0\r\na=mid:%s\r\na=inactive\r\n%s%s", (int)(port - kind), kind,
                (int)(strcspn(fmt + 1, " ") + 1 + (fmt - proto)), proto, m[i].mid, m[i].rtpmap,
                m[i].rtpmap[0] ? "\r\n" : "");
            continue;
        }
        ADD("m=video 9 UDP/TLS/RTP/SAVPF %d\r\nc=IN IP4 0.0.0.0\r\na=rtcp:9 IN IP4 0.0.0.0\r\n"
            "a=ice-ufrag:%s\r\na=ice-pwd:%s\r\na=fingerprint:sha-256 %s\r\na=setup:passive\r\n"
            "a=mid:%s\r\na=sendonly\r\na=rtcp-mux\r\na=rtcp-rsize\r\n"
            "a=rtpmap:%d H264/90000\r\na=rtcp-fb:%d nack pli\r\na=rtcp-fb:%d ccm fir\r\na=fmtp:%d %s\r\n"
            "a=ssrc:%u cname:vrec\r\na=ssrc:%u msid:vrec %s\r\na=msid:vrec %s\r\n",
            s->pt, s->ufrag, s->pwd, g.fp, m[vi].mid, s->pt, s->pt, s->pt, s->pt, hp[best].fmtp,
            s->ssrc, s->ssrc, st->name, st->name);
        if (getifaddrs(&ifa) == 0) {
            for (it = ifa; it; it = it->ifa_next) {
                if (!it->ifa_addr || it->ifa_addr->sa_family != AF_INET || !(it->ifa_flags & IFF_UP) ||
                    (it->ifa_flags & IFF_LOOPBACK))
                    continue;
                ADD("a=candidate:%d 1 udp %u %s %d typ host\r\n", nc + 1, (126u << 24) | ((65535u - nc) << 8) | 255,
                    inet_ntoa(((struct sockaddr_in *)it->ifa_addr)->sin_addr), g.port);
                nc++;
            }
            freeifaddrs(ifa);
        }
        ADD("a=end-of-candidates\r\n");
    }
#undef ADD
    if ((size_t)n >= an) {
        snprintf(err, en, "answer too long");
        return -1;
    }
    if (!nc) {
        snprintf(err, en, "no IPv4 address on interfaces");
        return -1;
    }
    return 0;
}

/* ---------------------------------------------------------------- signalling via /tmp/webrtc */

static int valid_id(const char *s, size_t n)
{
    size_t i;

    if (!n || n > 32)
        return 0;
    for (i = 0; i < n; i++)
        if (!isalnum((unsigned char)s[i]))
            return 0;
    return 1;
}

static void reply(const char *id, const char *status, const char *sdp)
{
    static double wr_log;
    char tmp[96], fn[96];
    FILE *f;

    snprintf(tmp, sizeof(tmp), WEBRTC_DIR "/%s.answer.tmp", id);
    snprintf(fn, sizeof(fn), WEBRTC_DIR "/%s.answer", id);
    if ((f = fopen(tmp, "w"))) {
        fprintf(f, "%s\n%s", status, sdp ? sdp : "");
        if (file_commit(f, tmp, fn) == 0)
            return;
    }
    if (msg_due(&wr_log, 10))           /* the browser will get a timeout: the reason is here; the log is in the same tmpfs — not too often */
        wmsg("cannot write %s (through .tmp): %s", fn, strerror(errno));
}

static void handle_offer(const char *id)
{
    char fn[96], *buf, *sdp, *ans = NULL, err[160], status[64];
    struct session *s = NULL;
    struct stream *st = NULL;
    FILE *f;
    size_t n;
    int i, ret;

    snprintf(fn, sizeof(fn), WEBRTC_DIR "/%s.offer", id);
    if (!(buf = malloc(SDP_MAX + 1)) || !(ans = malloc(SDP_MAX)) || !(f = fopen(fn, "r"))) {
        free(buf);
        free(ans);
        return;
    }
    n = fread(buf, 1, SDP_MAX, f);
    fclose(f);
    unlink(fn);
    buf[n] = 0;
    if (strncmp(buf, "src=", 4) || !(sdp = strchr(buf, '\n'))) {
        reply(id, "error bad request file", NULL);
        goto out;
    }
    *sdp++ = 0;
    for (i = 0; i < g.nstreams; i++)
        if (!strcmp(g.st[i].name, buf + 4))
            st = &g.st[i];
    if (!st) {
        snprintf(err, sizeof(err), "error no stream %.40s", buf + 4);
        reply(id, err, NULL);
        goto out;
    }
    pthread_mutex_lock(&g.mtx);
    for (i = 0; i < MAX_SESSIONS && !s; i++)
        if (g.ss[i].state == S_FREE)
            s = &g.ss[i];
    if (!s) {
        static double full_log;         /* the page retries every 5 s: log no more than once in 30 s */

        pthread_mutex_unlock(&g.mtx);
        if (msg_due(&full_log, 30))
            wmsg("%s: refused: all %d sessions busy (a page takes two: main and gun)", st->name, MAX_SESSIONS);
        reply(id, "error too many WebRTC clients", NULL);
        goto out;
    }
    memset(s, 0, sizeof(*s));
    s->stream = st - g.st;
    rnd_str(s->ufrag, 8);
    rnd_str(s->pwd, 24);
    rnd(&s->ssrc, sizeof(s->ssrc));
    rnd(&s->seq, sizeof(s->seq));
    rnd(&s->ts_base, sizeof(s->ts_base));
    rnd(&s->assrc, sizeof(s->assrc));
    rnd(&s->aseq, sizeof(s->aseq));
    rnd(&s->ats_base, sizeof(s->ats_base));
    if (sdp_answer(s, st, sdp, ans, SDP_MAX, err, sizeof(err))) {
        memset(s, 0, sizeof(*s));
        pthread_mutex_unlock(&g.mtx);
        wmsg("%s: offer %s rejected: %s", st->name, id, err);
        snprintf(ans, SDP_MAX, "error %s", err);
        reply(id, ans, NULL);
        goto out;
    }
    mbedtls_ssl_init(&s->ssl);
    s->ssl_on = 1;
    if ((ret = mbedtls_ssl_setup(&s->ssl, &g.conf))) {
        mbedtls_ssl_free(&s->ssl);
        memset(s, 0, sizeof(*s));
        pthread_mutex_unlock(&g.mtx);
        snprintf(err, sizeof(err), "error DTLS setup: %s", tls_err(ret));
        reply(id, err, NULL);
        goto out;
    }
    mbedtls_ssl_set_bio(&s->ssl, s, bio_send, bio_recv, NULL);
    mbedtls_ssl_set_timer_cb(&s->ssl, s, timer_set, timer_get);
    mbedtls_ssl_set_mtu(&s->ssl, DTLS_MTU);
    mbedtls_ssl_set_export_keys_cb(&s->ssl, export_keys, s);
    s->state = S_ICE;
    s->created = s->last_stun = mono();
    pthread_mutex_unlock(&g.mtx);
    snprintf(status, sizeof(status), "ok %s", s->ufrag);
    reply(id, status, ans);
    if (s->apt >= 0)
        wmsg("%s: session %s answered (H.264 pt %d, PCMA pt %d%s%s)", st->name, s->ufrag, s->pt, s->apt,
             s->a_send ? ", sound to browser" : "", s->a_recv ? ", voice to speaker" : "");
    else
        wmsg("%s: session %s answered (H.264 pt %d%s)", st->name, s->ufrag, s->pt, g.audio ? ", browser offers no PCMA" : "");
out:
    free(buf);
    free(ans);
}

static void handle_close(const char *sess)
{
    char fn[96];
    struct session *s;

    snprintf(fn, sizeof(fn), WEBRTC_DIR "/%s.close", sess);
    unlink(fn);
    pthread_mutex_lock(&g.mtx);
    if ((s = by_ufrag(sess, strlen(sess))))
        session_close(s, "closed by client");
    pthread_mutex_unlock(&g.mtx);
}

static void dir_event(const char *name)
{
    const char *dot = strrchr(name, '.');
    char id[40];

    if (!dot || !valid_id(name, dot - name))
        return;
    snprintf(id, sizeof(id), "%.*s", (int)(dot - name), name);
    if (!strcmp(dot, ".offer"))
        handle_offer(id);
    else if (!strcmp(dot, ".close"))
        handle_close(id);
}

static void dir_scan(void)
{
    DIR *d = opendir(WEBRTC_DIR);
    struct dirent *e;
    char names[8][64];
    int n = 0, i;

    if (!d)
        return;
    while ((e = readdir(d)) && n < 8)   /* collect first: processing removes files from the directory */
        if (strlen(e->d_name) < sizeof(names[0]) &&
            ((strstr(e->d_name, ".offer") && !strstr(e->d_name, ".offer.")) || strstr(e->d_name, ".close")))
            snprintf(names[n++], sizeof(names[0]), "%s", e->d_name);
    closedir(d);
    for (i = 0; i < n; i++)
        dir_event(names[i]);
}

static void dir_clean(void)
{
    DIR *d = opendir(WEBRTC_DIR);
    struct dirent *e;
    char fn[300];

    if (!d)
        return;
    while ((e = readdir(d)))
        if (e->d_name[0] != '.') {
            snprintf(fn, sizeof(fn), WEBRTC_DIR "/%s", e->d_name);
            unlink(fn);
        }
    closedir(d);
}

/* ---------------------------------------------------------------- thread */

static void *loop(void *arg)
{
    double t_scan = 0;

    while (!g.quit) {
        struct pollfd pf[2] = { { g.fd, POLLIN, 0 }, { g.wake[0], POLLIN, 0 } };
        int i, busy = 0;
        double t;

        for (i = 0; i < MAX_SESSIONS; i++)
            busy |= g.ss[i].state == S_DTLS;
        poll(pf, 2, busy ? 50 : 100);
        if (pf[0].revents & POLLIN)
            udp_in();
        t = mono();
        if (t - t_scan >= 0.1) {
            t_scan = t;
            dir_scan();
        }
        pthread_mutex_lock(&g.mtx);
        for (i = 0; i < MAX_SESSIONS; i++) {
            struct session *s = &g.ss[i];

            if (s->state == S_FREE)
                continue;
            if (s->state != S_LIVE && t - s->created > CONNECT_TIMEOUT)
                session_close(s, s->state == S_ICE ? "no STUN from browser" : "DTLS handshake timeout");
            else if (t - s->last_stun > STUN_TIMEOUT)
                session_close(s, "no STUN from browser for 30 s");
            else if (s->state == S_DTLS && timer_get(s) > 0)
                session_handshake(s);   /* timer-driven retransmission of handshake packets */
            else if (s->state == S_LIVE)
                session_stat(s, t);
        }
        pthread_mutex_unlock(&g.mtx);
    }
    return NULL;
}

int webrtc_start(int port)
{
    struct sockaddr_in a;
    int one = 1, sb = 512 * 1024;
    double t = mono();

    g.port = port;
    if (tls_init())
        return -1;
    if ((g.fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0)) < 0)
        return -1;
    setsockopt(g.fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    setsockopt(g.fd, SOL_SOCKET, SO_SNDBUF, &sb, sizeof(sb));
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    if (bind(g.fd, (struct sockaddr *)&a, sizeof(a))) {
        wmsg("UDP port %d: %s", port, strerror(errno));
        close(g.fd);
        g.fd = -1;
        return -1;
    }
    mkdir(WEBRTC_DIR, 0755);
    dir_clean();
    if (pipe(g.wake)) {
        wmsg("pipe: %s", strerror(errno));
        return -1;
    }
    wmsg("UDP port %d, certificate sha-256 %.23s... (%.0f ms)", port, g.fp, (mono() - t) * 1000);
    return 0;
}

int webrtc_add(const char *name, const uint8_t *hdr, unsigned hdr_len)
{
    struct stream *st;
    unsigned i;

    if (g.fd < 0 || g.running || g.nstreams >= WEBRTC_MAX_STREAMS || hdr_len > sizeof(st->hdr))
        return -1;
    st = &g.st[g.nstreams];
    snprintf(st->name, sizeof(st->name), "%s", name);
    memcpy(st->hdr, hdr, hdr_len);
    st->hdr_len = hdr_len;
    for (i = 0; i + 4 < hdr_len; i++)   /* profile_idc — the byte after the SPS NAL header */
        if (hdr[i] == 0 && hdr[i + 1] == 0 && hdr[i + 2] == 1 && (hdr[i + 3] & 0x1f) == 7) {
            st->profile_idc = hdr[i + 4];
            break;
        }
    wmsg("stream %s: H.264 profile %d", st->name, st->profile_idc);
    return g.nstreams++;
}

int webrtc_run(void)
{
    if (g.fd < 0 || pthread_create(&g.th, NULL, loop, NULL))
        return -1;
    g.running = 1;
    return 0;
}

void webrtc_stop(void)
{
    int i;

    if (g.running) {
        g.quit = 1;
        if (write(g.wake[1], "x", 1) < 0) {}
        pthread_join(g.th, NULL);
        g.running = 0;
    }
    pthread_mutex_lock(&g.mtx);
    for (i = 0; i < MAX_SESSIONS; i++)
        session_close(&g.ss[i], "vrec stops");
    pthread_mutex_unlock(&g.mtx);
    if (g.fd >= 0)
        close(g.fd);
    g.fd = -1;
}

int webrtc_need_idr(int id)
{
    if (id < 0 || id >= g.nstreams || !g.st[id].need_idr)
        return 0;
    g.st[id].need_idr = 0;
    return 1;
}

int webrtc_clients(int id)
{
    return id < 0 || id >= g.nstreams ? 0 : g.st[id].clients;
}

/* ---------------------------------------------------------------- RTP H.264 (RFC 6184) */

static int rtp_send(struct session *s, uint32_t ts, int marker, const uint8_t *h, int hl, const uint8_t *p, int pl)
{
    uint8_t b[1500];
    int n = 12 + hl + pl;

    b[0] = 0x80;
    b[1] = (marker ? 0x80 : 0) | s->pt;
    put16(b + 2, s->seq++);
    put32(b + 4, ts);
    put32(b + 8, s->ssrc);
    memcpy(b + 12, h, hl);
    memcpy(b + 12 + hl, p, pl);
    if (srtp_protect(s->srtp_out, b, &n) != srtp_err_status_ok)
        return -1;
    if (sendto(g.fd, b, n, 0, (struct sockaddr *)&s->addr, sizeof(s->addr)) < 0)
        return -1;
    s->sent++;
    s->voct += hl + pl;
    return 0;
}

/* RTCP SR (RFC 3550, 6.4.1): NTP from PTS (µs, monotonic MPP clock), one scale for video and audio. */
static void sr_send(struct session *s, uint32_t ssrc, uint32_t rtp_ts, uint64_t pts_us, uint32_t pkts, uint32_t oct)
{
    uint8_t b[28 + 16 + 4];             /* SR + room for the SRTCP tag and index */
    int n = 28;
    uint64_t sec = pts_us / 1000000, frac = (pts_us % 1000000) * 4294967296ULL / 1000000;

    b[0] = 0x80;
    b[1] = 200;
    put16(b + 2, 6);
    put32(b + 4, ssrc);
    put32(b + 8, (uint32_t)(sec + 2208988800ULL));
    put32(b + 12, (uint32_t)frac);
    put32(b + 16, rtp_ts);
    put32(b + 20, pkts);
    put32(b + 24, oct);
    if (srtp_protect_rtcp(s->srtp_out, b, &n) == srtp_err_status_ok)
        sendto(g.fd, b, n, 0, (struct sockaddr *)&s->addr, sizeof(s->addr));
}

static int nal_send(struct session *s, uint32_t ts, int last, const uint8_t *nal, int len)
{
    uint8_t fu[2];

    if (len <= RTP_PAYLOAD_MAX)
        return rtp_send(s, ts, last, NULL, 0, nal, len);
    fu[0] = (nal[0] & 0xe0) | 28;       /* FU-A */
    fu[1] = 0x80 | (nal[0] & 0x1f);
    nal++, len--;
    while (len > 0) {
        int k = len > RTP_PAYLOAD_MAX - 2 ? RTP_PAYLOAD_MAX - 2 : len;

        if (k == len)
            fu[1] |= 0x40;
        if (rtp_send(s, ts, last && k == len, fu, 2, nal, k))
            return -1;
        fu[1] &= ~0x80;
        nal += k, len -= k;
    }
    return 0;
}

/* Annex-B NAL units: [start, length] without the start code. */
static int nal_split(const uint8_t *b, unsigned n, const uint8_t **np, int *nl, int max)
{
    unsigned i = 0, start = 0;
    int c = 0;

    while (i + 3 <= n) {
        if (b[i] == 0 && b[i + 1] == 0 && b[i + 2] == 1) {
            if (start && c < max) {
                unsigned e = i;

                while (e > start && b[e - 1] == 0)
                    e--;
                np[c] = b + start;
                nl[c++] = e - start;
            }
            i += 3;
            start = i;
        } else {
            i++;
        }
    }
    if (start && start < n && c < max) {
        np[c] = b + start;
        nl[c++] = n - start;
    }
    return c;
}

/* The frame is not copied: NALs are sliced and packetised straight from the caller's memory (frame ring, ring.c). */
void webrtc_push(int id, const uint8_t *p, unsigned len, uint64_t pts_us, int key)
{
    struct stream *st;
    const uint8_t *np[32], *hp[4];
    int nl[32], hl[4], nn, nh = 0, has_sps = 0, i, j, k;
    uint32_t ts;

    if (id < 0 || id >= g.nstreams || !g.st[id].clients)
        return;
    st = &g.st[id];
    pthread_mutex_lock(&g.mtx);
    nn = nal_split(p, len, np, nl, 32);
    for (i = 0; i < nn; i++)
        has_sps |= (np[i][0] & 0x1f) == 7;
    if (key && !has_sps)
        nh = nal_split(st->hdr, st->hdr_len, hp, hl, 4);
    ts = (uint32_t)(pts_us * 9 / 100);

    for (k = 0; k < MAX_SESSIONS; k++) {
        struct session *s = &g.ss[k];
        int fail = 0;

        if (s->state != S_LIVE || s->stream != id)
            continue;
        if (s->wait_key && !key) {
            s->dropped++;
            continue;
        }
        s->wait_key = 0;
        for (j = 0; j < nh && !fail; j++)
            fail = nal_send(s, s->ts_base + ts, 0, hp[j], hl[j]);
        for (i = 0; i < nn && !fail; i++) {
            int t = np[i][0] & 0x1f;

            if (t == 9 && i + 1 < nn)  /* the browser does not need AUD */
                continue;
            fail = nal_send(s, s->ts_base + ts, i == nn - 1, np[i], nl[i]);
        }
        s->frames++;
        if (!fail && mono() - s->v_sr >= 1) {
            s->v_sr = mono();
            sr_send(s, s->ssrc, s->ts_base + ts, pts_us, (uint32_t)s->sent, s->voct);
        }
        if (fail) {                     /* socket is full: from here on only from a keyframe */
            s->send_err++;
            s->wait_key = 1;
            s->dropped++;
            st->need_idr = 1;
        }
    }
    pthread_mutex_unlock(&g.mtx);
}

/* ---------------------------------------------------------------- audio: PCM 16 kHz → PCMA 8 kHz (5.20) */

void webrtc_audio(int on)
{
    g.audio = on;
}

/* G.711 A-law (ITU-T G.711), 16-bit linear input. */
static uint8_t alaw(int16_t pcm)
{
    int v = pcm, sign = 0x80, seg, exp;
    uint8_t a;

    if (v < 0) {
        v = -v - 1;
        sign = 0;
    }
    v >>= 3;                            /* 13 bits */
    if (v > 0xFFF)
        v = 0xFFF;
    for (seg = 0, exp = v >> 5; exp; exp >>= 1)
        seg++;
    if (seg > 7)
        seg = 7;
    a = seg ? (uint8_t)((seg << 4) | ((v >> seg) & 0x0F)) : (uint8_t)(v >> 1);
    return (a | sign) ^ 0x55;
}

static void apkt_send(void)
{
    uint32_t ts = (uint32_t)(g.apts * 8 / 1000);  /* 8 kHz */
    int k;

    for (k = 0; k < MAX_SESSIONS; k++) {
        struct session *s = &g.ss[k];
        uint8_t b[12 + 160 + 16];
        int n = 12 + 160;

        if (s->state != S_LIVE || !s->a_send)
            continue;
        b[0] = 0x80;
        b[1] = s->apt;
        put16(b + 2, s->aseq++);
        put32(b + 4, s->ats_base + ts);
        put32(b + 8, s->assrc);
        memcpy(b + 12, g.apkt, 160);
        if (srtp_protect(s->srtp_out, b, &n) != srtp_err_status_ok ||
            sendto(g.fd, b, n, 0, (struct sockaddr *)&s->addr, sizeof(s->addr)) < 0) {
            s->send_err++;
            continue;
        }
        s->asent++;
        s->aoct += 160;
        if (mono() - s->a_sr >= 1) {
            s->a_sr = mono();
            sr_send(s, s->assrc, s->ats_base + ts, g.apts, (uint32_t)s->asent, s->aoct);
        }
    }
}

void webrtc_push_audio(const int16_t *pcm, unsigned n, uint64_t pts_us, unsigned rate)
{
    /* Half-band FIR, 7 taps (−1 0 9 16 9 0 −1)/32: cutoff ~4 kHz before 2:1 decimation. */
    static const int h[7] = { -1, 0, 9, 16, 9, 0, -1 };
    unsigned i;
    int k, any = 0;

    if (!g.running || !g.audio || (rate != 16000 && rate != 8000))
        return;
    pthread_mutex_lock(&g.mtx);
    for (k = 0; k < MAX_SESSIONS && !any; k++)
        any = g.ss[k].state == S_LIVE && g.ss[k].a_send;
    if (!any) {
        g.an = 0;
        pthread_mutex_unlock(&g.mtx);
        return;
    }
    for (i = 0; i < n; i++) {
        int y;

        if (rate == 16000) {
            memmove(g.hist, g.hist + 1, sizeof(g.hist) - sizeof(g.hist[0]));
            g.hist[6] = pcm[i];
            g.phase ^= 1;
            if (g.phase)
                continue;
            for (y = 0, k = 0; k < 7; k++)
                y += h[k] * g.hist[k];
            y /= 32;
            if (y > 32767)
                y = 32767;
            if (y < -32768)
                y = -32768;
        } else {
            y = pcm[i];
        }
        if (!g.an)                      /* timestamp of the packet's first sample; the filter shifts by 3 samples of 16 kHz */
            g.apts = pts_us + (uint64_t)i * 1000000 / rate - (rate == 16000 ? 187 : 0);
        g.apkt[g.an++] = alaw((int16_t)y);
        if (g.an == 160) {
            apkt_send();
            g.an = 0;
        }
    }
    pthread_mutex_unlock(&g.mtx);
}
