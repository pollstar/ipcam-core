/*
 * mux.c — запись сегмента в файл: сырой H.264 или MPEG-TS (ROADMAP_SD 5.12). От MPP не зависит.
 *
 * h264: SPS/PPS в начале файла, дальше кадры кодера как есть (Annex-B). Меток времени нет.
 *
 * ts: MPEG-TS, одна программа, один поток H.264 (PID 0x100, stream_type 0x1B), PMT — PID 0x1000.
 * Пишется потоком, заголовка в конце нет: файл, оборванный отключением питания или ENOSPC, читается до
 * места обрыва. Перед каждым ключевым кадром — PAT и PMT, а в самом кадре — SPS/PPS (если кодер их не
 * положил): файл можно резать и читать с любого ключевого кадра (HLS по кускам файла, 5.24).
 * Кадр — один PES без длины (для видео можно): AUD + [SPS/PPS] + NAL кадра; PTS — PTS кодера (мкс → 90 кГц)
 * от начала файла плюс MUX_DELAY, PCR — в первом пакете каждого кадра, на MUX_DELAY раньше PTS.
 * DTS нет: B-кадров у кодера нет, порядок декодирования = порядку показа.
 * Накладные: 4 байта на 184 (2.2 %) + добивка последнего пакета кадра (в среднем ~92 байта) + PES/AUD,
 * при 2 Мбит/с и 15 fps около 3 %.
 *
 * Звук (ROADMAP_SD 5.20, audio_record=1, кодек AAC): второй поток в PMT — AAC в ADTS (stream_type 0x0F,
 * PID 0x101). Кадр AAC с заголовком ADTS, как отдаёт кодер, — PES целиком (с длиной), PTS — от того же pts0,
 * что у видео. Звук берётся из кольцевого буфера audio.c после каждого кадра видео: всё, что не позже его PTS
 * (audio_rec_drain), поэтому ложится и в предбуфер записи по событию. Звук раньше первого кадра файла — нет.
 */
#include <errno.h>
#include <string.h>

#include "core/ipcam.h"

#define TS_PKT 188
#define PID_PMT 0x1000
#define PID_VID 0x100
#define PID_AUD 0x101
#define MUX_DELAY 63000                 /* 90 кГц: PTS = PCR + 0.7 с (запас буфера декодера) */

const char *mux_ext(int type)
{
    return type == CONT_TS ? ".ts" : ".h264";
}

int mux_parse(const char *s)
{
    return !strcmp(s, "ts") ? CONT_TS : !strcmp(s, "h264") ? CONT_H264 : -1;
}

/* CRC-32/MPEG-2 для секций PSI. */
static uint32_t crc32_mpeg(const uint8_t *p, unsigned n)
{
    uint32_t c = 0xFFFFFFFF;

    while (n--) {
        c ^= (uint32_t)*p++ << 24;
        for (int i = 0; i < 8; i++)
            c = c & 0x80000000 ? (c << 1) ^ 0x04C11DB7 : c << 1;
    }
    return c;
}

static int put(struct mux *m, const void *p, unsigned n)
{
    if (n && fwrite(p, 1, n, m->f) != n)
        return -1;
    m->bytes += n;
    return 0;
}

/* Секция PSI (без CRC в sec, n байт) — в один пакет с pointer_field. */
static int psi_packet(struct mux *m, int pid, uint8_t *cc, const uint8_t *sec, unsigned n)
{
    uint8_t pk[TS_PKT];
    uint32_t crc = crc32_mpeg(sec, n);

    memset(pk, 0xFF, sizeof(pk));
    pk[0] = 0x47;
    pk[1] = 0x40 | pid >> 8;                        /* payload_unit_start */
    pk[2] = pid & 0xFF;
    pk[3] = 0x10 | (*cc & 0x0F);                    /* только payload */
    *cc = (*cc + 1) & 0x0F;
    pk[4] = 0;                                      /* pointer_field */
    memcpy(pk + 5, sec, n);
    pk[5 + n] = crc >> 24;
    pk[6 + n] = crc >> 16;
    pk[7 + n] = crc >> 8;
    pk[8 + n] = crc;
    return put(m, pk, TS_PKT);
}

static int ts_psi(struct mux *m)
{
    static const uint8_t pat[] = {
        0x00, 0xB0, 13,                             /* table_id, section_length = 13 */
        0x00, 0x01, 0xC1, 0x00, 0x00,               /* transport_stream_id 1, version 0, current */
        0x00, 0x01, 0xE0 | PID_PMT >> 8, PID_PMT & 0xFF,    /* программа 1 → PMT */
    };
    static const uint8_t pmt[] = {
        0x02, 0xB0, 18,                             /* table_id, section_length = 18 (23 со звуком) */
        0x00, 0x01, 0xC1, 0x00, 0x00,               /* program_number 1, version 0, current */
        0xE0 | PID_VID >> 8, PID_VID & 0xFF,        /* PCR_PID */
        0xF0, 0x00,                                 /* program_info_length 0 */
        0x1B, 0xE0 | PID_VID >> 8, PID_VID & 0xFF, 0xF0, 0x00,  /* H.264, ES_info_length 0 */
        0x0F, 0xE0 | PID_AUD >> 8, PID_AUD & 0xFF, 0xF0, 0x00,  /* AAC ADTS — только со звуком */
    };
    uint8_t sec[sizeof(pmt)];
    unsigned n = sizeof(pmt) - (m->audio ? 0 : 5);

    memcpy(sec, pmt, sizeof(pmt));
    sec[2] = n + 1;                                 /* section_length: после этого байта + CRC (4) */
    return psi_packet(m, 0, &m->cc_pat, pat, sizeof(pat)) || psi_packet(m, PID_PMT, &m->cc_pmt, sec, n) ? -1 : 0;
}

/* Тип первого NAL куска Annex-B, -1 — нет стартового кода в начале. */
static int first_nal(const uint8_t *p, unsigned n)
{
    if (n >= 5 && !p[0] && !p[1] && !p[2] && p[3] == 1)
        return p[4] & 0x1F;
    if (n >= 4 && !p[0] && !p[1] && p[2] == 1)
        return p[3] & 0x1F;
    return -1;
}

int mux_open(struct mux *m, FILE *f, int type, const void *hdr, unsigned hdr_len, int audio)
{
    memset(m, 0, sizeof(*m));
    m->f = f;
    m->type = type;
    m->audio = type == CONT_TS && audio;
    m->hdr = hdr;
    m->hdr_len = hdr_len;
    if (type == CONT_H264)
        return put(m, hdr, hdr_len);
    return 0;                                       /* ts: PAT/PMT и SPS/PPS — с первым ключевым кадром */
}

/* Куски полезной нагрузки PES подряд. */
struct gather {
    const uint8_t *p[4];
    unsigned len[4];
    int n, i;
    unsigned off;
};

static void gather_copy(struct gather *g, uint8_t *dst, unsigned n)
{
    while (n) {
        unsigned k = g->len[g->i] - g->off;

        if (k > n)
            k = n;
        memcpy(dst, g->p[g->i] + g->off, k);
        dst += k;
        n -= k;
        g->off += k;
        if (g->off == g->len[g->i]) {
            g->i++;
            g->off = 0;
        }
    }
}

static int ts_frame(struct mux *m, const uint8_t *a, unsigned la, const uint8_t *b, unsigned lb, uint64_t pts_us,
                    int key)
{
    static const uint8_t aud[] = { 0, 0, 0, 1, 0x09, 0xF0 };  /* access unit delimiter, любой тип кадра */
    uint8_t pes[14 + sizeof(aud)], pk[TS_PKT];
    struct gather g = { .n = 0 };
    uint64_t pts, pcr;
    unsigned left;
    int nal = first_nal(a, la), first = 1;

    if (!m->based) {
        if (!key)
            return 0;                               /* файл начинается с ключевого кадра */
        m->based = 1;
        m->pts0 = pts_us;
    }
    pcr = pts_us > m->pts0 ? (pts_us - m->pts0) * 9 / 100 : 0;  /* мкс → 90 кГц */
    pts = (pcr + MUX_DELAY) & 0x1FFFFFFFFULL;
    if (key && ts_psi(m))
        return -1;

    pes[0] = 0;
    pes[1] = 0;
    pes[2] = 1;
    pes[3] = 0xE0;                                  /* stream_id: видео */
    pes[4] = pes[5] = 0;                            /* PES_packet_length 0: без длины */
    pes[6] = 0x80;
    pes[7] = 0x80;                                  /* только PTS */
    pes[8] = 5;
    pes[9] = 0x21 | (pts >> 29 & 0x0E);
    pes[10] = pts >> 22;
    pes[11] = 0x01 | (pts >> 14 & 0xFE);
    pes[12] = pts >> 7;
    pes[13] = 0x01 | (pts << 1 & 0xFE);
    left = 14;
    if (nal != 9) {                                 /* AUD, если кодер его не положил */
        memcpy(pes + 14, aud, sizeof(aud));
        left += sizeof(aud);
    }
    g.p[g.n] = pes;
    g.len[g.n++] = left;
    if (key && nal != 7 && nal != 9 && m->hdr_len) {    /* SPS/PPS перед IDR */
        g.p[g.n] = m->hdr;
        g.len[g.n++] = m->hdr_len;
        left += m->hdr_len;
    }
    if (la) {
        g.p[g.n] = a;
        g.len[g.n++] = la;
        left += la;
    }
    if (lb) {
        g.p[g.n] = b;
        g.len[g.n++] = lb;
        left += lb;
    }

    while (left) {
        unsigned af = 0, pos, room;                 /* af — adaptation_field_length; есть ли поле — has_af */
        int has_af = 0;

        pk[0] = 0x47;
        pk[1] = (first ? 0x40 : 0) | PID_VID >> 8;
        pk[2] = PID_VID & 0xFF;
        if (first) {                                /* флаги + PCR */
            has_af = 1;
            af = 7;
            room = TS_PKT - 4 - 1 - af;
            if (left < room)
                af += room - left;
        } else if (left < TS_PKT - 4) {             /* добивка последнего пакета */
            has_af = 1;
            af = TS_PKT - 4 - 1 - left;
        }
        pk[3] = (has_af ? 0x30 : 0x10) | (m->cc_vid & 0x0F);
        m->cc_vid = (m->cc_vid + 1) & 0x0F;
        pos = 4;
        if (has_af) {
            pk[4] = af;
            pos = 5;
            if (af) {
                pk[5] = first ? 0x10 | (key ? 0x40 : 0) : 0;    /* PCR_flag, random_access_indicator */
                pos = 6;
                if (first) {
                    pk[6] = pcr >> 25;
                    pk[7] = pcr >> 17;
                    pk[8] = pcr >> 9;
                    pk[9] = pcr >> 1;
                    pk[10] = (pcr & 1) << 7 | 0x7E;     /* PCR extension 0 */
                    pk[11] = 0;
                    pos = 12;
                }
                memset(pk + pos, 0xFF, 5 + af - pos);
                pos = 5 + af;
            }
        }
        gather_copy(&g, pk + pos, TS_PKT - pos);
        left -= TS_PKT - pos;
        first = 0;
        if (put(m, pk, TS_PKT))
            return -1;
    }
    return 0;
}

int mux_frame(struct mux *m, const void *a, unsigned la, const void *b, unsigned lb, uint64_t pts_us, int key)
{
    if (m->type == CONT_TS) {
        if (ts_frame(m, a, la, b, lb, pts_us, key))
            return -1;
        return m->audio && m->based ? audio_rec_drain(m, pts_us) : 0;
    }
    return put(m, a, la) || put(m, b, lb) ? -1 : 0;
}

/* Кадр AAC (с ADTS) — один PES на PID звука. Раньше первого кадра видео файла — пропуск. */
int mux_audio(struct mux *m, const uint8_t *p, unsigned len, uint64_t pts_us)
{
    uint8_t pes[14], pk[TS_PKT];
    struct gather g = { .n = 0 };
    uint64_t pts;
    unsigned left;
    int first = 1;

    if (!m->audio || !m->based || pts_us < m->pts0 || len > 0xFFFF - 8)
        return 0;
    pts = ((pts_us - m->pts0) * 9 / 100 + MUX_DELAY) & 0x1FFFFFFFFULL;
    pes[0] = 0;
    pes[1] = 0;
    pes[2] = 1;
    pes[3] = 0xC0;                                  /* stream_id: звук */
    pes[4] = (8 + len) >> 8;                        /* PES_packet_length: флаги (3) + PTS (5) + кадр */
    pes[5] = (8 + len) & 0xFF;
    pes[6] = 0x80;
    pes[7] = 0x80;                                  /* только PTS */
    pes[8] = 5;
    pes[9] = 0x21 | (pts >> 29 & 0x0E);
    pes[10] = pts >> 22;
    pes[11] = 0x01 | (pts >> 14 & 0xFE);
    pes[12] = pts >> 7;
    pes[13] = 0x01 | (pts << 1 & 0xFE);
    g.p[g.n] = pes;
    g.len[g.n++] = sizeof(pes);
    g.p[g.n] = p;
    g.len[g.n++] = len;
    left = sizeof(pes) + len;
    while (left) {
        unsigned pos = 4;

        pk[0] = 0x47;
        pk[1] = (first ? 0x40 : 0) | PID_AUD >> 8;
        pk[2] = PID_AUD & 0xFF;
        if (left < TS_PKT - 4) {                    /* добивка: adaptation field */
            unsigned af = TS_PKT - 4 - 1 - left;

            pk[3] = 0x30 | (m->cc_aud & 0x0F);
            pk[4] = af;
            if (af) {
                pk[5] = 0;
                memset(pk + 6, 0xFF, af - 1);
            }
            pos = 5 + af;
        } else {
            pk[3] = 0x10 | (m->cc_aud & 0x0F);
        }
        m->cc_aud = (m->cc_aud + 1) & 0x0F;
        gather_copy(&g, pk + pos, TS_PKT - pos);
        left -= TS_PKT - pos;
        first = 0;
        if (put(m, pk, TS_PKT))
            return -1;
    }
    return 0;
}
