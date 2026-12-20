/*
 * OSD (ROADMAP_SD 5.28): дата, время, свой текст и состояние видео на картинке — регион OVERLAY_RGN MPP
 * на канале кодера.
 *
 * Картинку накладывает кодер (VE) при кодировании кадра, CPU на кадр не тратится: раз в секунду поток OSD
 * рисует строки в буфер ARGB1555 и отдаёт его AW_MPI_RGN_SetBitMap, кодер копирует буфер к себе (cedarc
 * updateOverlayParam). Регион свой на каждый канал (H.264 main и gun, JPEG фото): у каналов разный размер
 * кадра, шрифт под него и свои значения (разрешение, битрейт, файл).
 *
 * Что показывать — osd_items, список через запятую:
 *   time — дата и время (osd_time_fmt, strftime), text — osd_text, res — размер кадра, fps — кадров в секунду
 *   за последнюю секунду, kbps — битрейт за последнюю секунду, rec — запись: REC (пишется файл), WAIT (запись
 *   по событию, людей нет; или запись остановлена, раздел полон), NOREC (запись выключена), file — имя файла.
 * Строка 1 — time и text, строка 2 — остальное. Пустая строка не рисуется.
 *   boxes — рамки людей от NPU (npu.c) на каждом сенсоре: регионы ORL_RGN на его VI (до 8, красные).
 *   Их рисует сам VIPP в свой выходной кадр, поэтому рамки и в H.264, и на фото, и до GDC-зума кодера: рамка
 *   увеличивается вместе с картинкой. Кадр NPU — весь кадр сенсора с тем же поворотом, доли кадра от NPU
 *   переводятся в пиксели основного кадра как есть. Поворот (mirror/flip VIPP) драйвер учитывает сам.
 *   Нет людей — последние рамки держатся BOX_HOLD с (детекция на 3 прогонах в секунду мигает).
 *
 * Настройки свои у каждого сенсора: osd, osd_items, osd_text, osd_time_fmt, osd_pos — основной, те же с gun_ — gun
 * (у gun свои канал H.264 и фото, рамки на его VI). Маски тоже свои: mask, gun_mask.
 * На ходу: строки key=value (те же ключи, маски тоже) в /tmp/vrec.osd — поток читает файл раз в секунду, применяет
 * и удаляет (так делает HTTP API). Регионы сенсора, у которого что-то поменялось, пересоздаются под новый размер.
 * Отладка: boxes_test=x0,y0,x1,y1 (доли кадра) — рамка на 5 с, без NPU.
 *
 * Ограничения MPP (mpi_venc.c checkRegionValidForVenc): размер и позиция региона кратны 16, формат пикселей
 * один на канал. ARGB1555 с mFgAlpha != mBgAlpha — попиксельная альфа: бит 15 = 1 — пиксель виден, 0 — прозрачен.
 * Текст белый с чёрной обводкой в 1 пиксель: читается и на белой стене, и в ИК.
 *
 * Блокировки: os.mtx не держится, пока вызывается vrec_osd_info (та берёт g_smtx из core.h, а status_write
 * под g_smtx зовёт osd_json, которая берёт os.mtx).
 */
#define LOG_TAG "osd"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include <mm_common.h>
#include <mm_comm_region.h>
#include <mpi_region.h>

#include "core/ipcam.h"
#include "osd_font.h"

#define OSD_CMD "/tmp/vrec.osd"
#define OSD_HANDLE_BASE 100             /* регион канала ch — OSD_HANDLE_BASE + ch */
#define OSD_MAX_CH 4
#define OSD_MARGIN 16                   /* отступ от края кадра, кратен 16 */
#define OSD_PAD 2                       /* поле вокруг текста под обводку */
#define OSD_GAP 2                       /* между строками */
#define OSD_LINES 2
#define OSD_LINE_MAX 256                /* байт UTF-8 */
#define OSD_CHARS_MAX 96                /* символов в строке */

#define PX_CLEAR 0x0000                 /* прозрачный */
#define PX_TEXT  0xFFFF                 /* белый, виден */
#define PX_EDGE  0x8000                 /* чёрный, виден */

static const char *const item_names[] = { "time", "text", "res", "fps", "kbps", "rec", "file", "boxes" };
#define NITEMS (sizeof(item_names) / sizeof(item_names[0]))
static const char *const pos_names[] = { "tl", "tr", "bl", "br" };

struct ovl {
    int known, on;                      /* known — канал есть (osd_attach), on — регион создан */
    int ch, src, w, h;                  /* src — конвейер (vrec_osd_info), w x h — кадр */
    int x, y, bw, bh, nch;              /* регион и сколько символов помещается в строку */
    const struct osd_font *f;
    uint16_t *buf;
    char last[OSD_LINES][OSD_LINE_MAX]; /* нарисованные строки: не трогать регион без изменений */
    int zoomed;                         /* канал с GDC-зумом основного сенсора: маски — через кроп */
    int ncov;                           /* создано регионов масок (COVER_RGN, пул) */
    int cshown[48], cx[48], cy[48], cw[48], chh[48];  /* регион i: показан, где (пиксели кадра канала) */
    int cdirty;                         /* регион маски не создан или не переставлен: masks_follow повторит */
    int cfail;                          /* неудачных covers_sync подряд: в лог — первая; после MASK_FAST_TRIES —
                                         * повтор раз в секунду, а не каждые MASK_MOVE_US */
    double ctry_t;                      /* последний covers_sync */
};

#define MASK_MAX 4                      /* фигур на конвейер */
#define MASK_REG 48                     /* регионов масок на канал */
#define SHAPE_PTS 8                     /* вершин многоугольника */
#define MASK_HANDLE_BASE 300            /* регион i масок канала ch — MASK_HANDLE_BASE + ch * MASK_REG + i */
#define MASK_COLOR 0x000000             /* чёрный. Кодер берёт его как RGB: 0x108080 (чёрный в YUV) вышел бирюзовым */

struct shape {
    int n;                              /* вершин; прямоугольник — 4 */
    float p[SHAPE_PTS][2];              /* x, y — доли кадра без зума (при положении головы at_pan, at_tilt) */
    int at, at_pan, at_tilt;            /* at — задано @pan,tilt: маска main едет за сценой при повороте */
};

#define MASK_LAG 0.45                   /* с: запас на ходу = скорость оси × столько (опрос 0.15 + задержка кадра) */
#define MASK_MIN_STEPS 5                /* запас по едущей оси не меньше, шагов */
#define MASK_MOVE_GRACE 0.5             /* с после остановки: запас ещё держится (кадр отстаёт от счётчика) */
#define MASK_FAST_TRIES 5               /* частых повторов неудачного региона, дальше — раз в секунду */
#define MASK_MOVE_US 150000             /* опрос положения головы при масках с @ (начало хода будит раньше: ptz_wait) */
#define MASK_RECOVER 3.0                /* с: положение снова известно — маски с @ за сценой, только если продержалось
                                         * столько подряд: сбои SPI сериями не мигают кадром каждую секунду */

struct maskset {
    int n;
    struct shape s[MASK_MAX];
    char str[384];                      /* как в vrec.conf */
};

#define BOX_HANDLE_BASE 200             /* рамка i конвейера src — BOX_HANDLE_BASE + src * BOX_MAX + i */
#define BOX_MAX 8
#define BOX_HOLD 1.0                    /* с: держать рамки без новых детекций */
#define BOX_COLOR 0xFF2020              /* RGB, драйвер переводит в YUV */

struct boxes {
    int on, src, vipp, w, h;            /* on — регионы созданы на VI; src — конвейер (0 main, 1 gun) */
    int shown[BOX_MAX];                 /* сейчас показана; x, y, bw, bh — где */
    int x[BOX_MAX], y[BOX_MAX], bw[BOX_MAX], bh[BOX_MAX];
    double last_seen;
};

static struct {
    struct osd_cfg c[2];                /* по конвейерам: 0 основной, 1 gun */
    struct ovl ov[OSD_MAX_CH];
    struct boxes bx[2];                 /* по конвейерам */
    struct maskset mk[2];               /* маски по конвейерам (mask, gun_mask) */
    float crop[2][4];                   /* кроп GDC-зума в долях кадра без зума (x0, y0, x1, y1) */
    float kx, ky;                       /* сдвиг сцены в кадре на шаг pan / tilt (доли кадра); 0 — маски не едут */
    int pos_ok, pan, tilt;              /* положение головы для масок main с @ (последнее известное) */
    int moving;                         /* биты осей (1 pan, 2 tilt), что едут или только что встали: запас */
    float mpan, mtilt;                  /* запас этого хода по осям, шагов (по измеренной скорости) */
    double poll_t;                      /* прошлый опрос положения */
    int unknown;                        /* положение неизвестно (старт, хоминг, сбой PTZ на ходу): маски с @ — весь кадр */
    double stop_t;                      /* когда голова встала */
    double unk_move_t;                  /* последний опрос с ходом, пока положение было неизвестно */
    float vmax;                         /* наибольшая скорость оси, шагов/с: запас на первом опросе хода */
    int shift_set;                      /* osd_mask_ptz был: до него mask_shift в vrec.json — null */
    double bad_t;                       /* последний опрос с неизвестным положением (MASK_RECOVER) */
    double unk_log;                     /* лог смены «неизвестно / за сценой» — не чаще раза в 10 с */
    int unk_quiet;                      /* смен без сообщения; 1+ — нынешнее состояние ещё не в логе */
    pthread_mutex_t mtx;
    pthread_t th;
    int th_on;
    volatile int stop;
} os = { .mtx = PTHREAD_MUTEX_INITIALIZER, .crop = { { 0, 0, 1, 1 }, { 0, 0, 1, 1 } } };

static int align16(int v) { return (v + 15) & ~15; }
static int floor16(int v) { return v < 0 ? 0 : v & ~15; }

int osd_pos_parse(const char *s)
{
    for (int i = 0; i < 4; i++)
        if (!strcmp(s, pos_names[i]))
            return i;
    return -1;
}

int osd_items_parse(const char *s)
{
    int bits = 0;

    while (*s) {
        size_t n = strcspn(s, ",");
        unsigned i;

        for (i = 0; i < NITEMS && !(strlen(item_names[i]) == n && !strncmp(s, item_names[i], n)); i++)
            ;
        if (i == NITEMS)
            return -1;
        bits |= 1 << i;
        s += n;
        if (*s == ',')
            s++;
    }
    return bits;
}

/* Следующий символ UTF-8 из *s (сдвигает *s), 0 — конец строки, -1 — неправильная последовательность
 * (*s сдвигается на байт). Только 1..3 байта: в шрифте нет символов дальше U+FFFF. */
static int utf8_next(const char **s)
{
    const unsigned char *p = (const unsigned char *)*s;
    int c, n;

    if (!p[0])
        return 0;
    if (p[0] < 0x80) {
        *s += 1;
        return p[0];
    }
    if ((p[0] & 0xE0) == 0xC0) {
        c = p[0] & 0x1F;
        n = 1;
    } else if ((p[0] & 0xF0) == 0xE0) {
        c = p[0] & 0x0F;
        n = 2;
    } else {
        *s += 1;
        return -1;
    }
    for (int i = 1; i <= n; i++) {
        if ((p[i] & 0xC0) != 0x80) {
            *s += 1;
            return -1;
        }
        c = c << 6 | (p[i] & 0x3F);
    }
    if (c < (n == 1 ? 0x80 : 0x800)) {      /* слишком длинная запись */
        *s += 1;
        return -1;
    }
    *s += n + 1;
    return c;
}

/* Глиф символа c в шрифте или -1 (osd_cp[] по возрастанию). */
static int glyph_index(int c)
{
    int lo = 0, hi = OSD_NGLYPHS - 1;

    while (lo <= hi) {
        int mid = (lo + hi) / 2;

        if (osd_cp[mid] == c)
            return mid;
        if (osd_cp[mid] < c)
            lo = mid + 1;
        else
            hi = mid - 1;
    }
    return -1;
}

static int utf8_len(const char *s)
{
    int n = 0;

    while (utf8_next(&s))
        n++;
    return n;
}

/* UTF-8, только символы из шрифта (ASCII, кириллица, №, °), без " \\ { }. Запрет остался со времён, когда
 * cgi-bin/api доставал объекты из vrec.json sed-ом; сейчас там jsonfilter (ROADMAP_SD 5.46), знаки можно разрешить —
 * вместе с подсказкой на странице и README. */
int osd_text_check(const char *s)
{
    int c;

    while ((c = utf8_next(&s)) != 0)
        if (c < 0x20 || glyph_index(c) < 0 || c == '"' || c == '\\' || c == '{' || c == '}')
            return -1;
    return 0;
}

static void items_str(int bits, char *out, size_t len)
{
    out[0] = '\0';
    for (unsigned i = 0; i < NITEMS; i++)
        if (bits & (1 << i))
            snprintf(out + strlen(out), len - strlen(out), "%s%s", out[0] ? "," : "", item_names[i]);
}

static void add(char *line, const char *s)
{
    size_t n = strlen(line);

    snprintf(line + n, OSD_LINE_MAX - n, "%s%s", n ? "  " : "", s);
}

/* Строки для конвейера src по настройкам c. Без os.mtx (vrec_osd_info берёт g_smtx). */
static void compose(const struct osd_cfg *c, int src, char lines[OSD_LINES][OSD_LINE_MAX])
{
    struct osd_info in;
    char s[OSD_LINE_MAX];
    time_t t = time(NULL);
    struct tm tm;

    lines[0][0] = lines[1][0] = '\0';
    if (c->items & OSD_I_TIME) {
        localtime_r(&t, &tm);
        if (strftime(s, sizeof(s), c->time_fmt, &tm))
            add(lines[0], s);
    }
    if ((c->items & OSD_I_TEXT) && c->text[0])
        add(lines[0], c->text);
    if (!(c->items & (OSD_I_RES | OSD_I_FPS | OSD_I_KBPS | OSD_I_REC | OSD_I_FILE)))
        return;
    memset(&in, 0, sizeof(in));
    vrec_osd_info(src, &in);
    if (c->items & OSD_I_RES) {
        snprintf(s, sizeof(s), "%dx%d", in.w, in.h);
        add(lines[1], s);
    }
    if (c->items & OSD_I_FPS) {
        snprintf(s, sizeof(s), "%dfps", in.fps);
        add(lines[1], s);
    }
    if (c->items & OSD_I_KBPS) {
        snprintf(s, sizeof(s), "%dkbit/s", in.kbps);
        add(lines[1], s);
    }
    if (c->items & OSD_I_REC)
        add(lines[1], in.rec == 2 ? "REC" : in.rec == 1 ? "WAIT" : "NOREC");
    if ((c->items & OSD_I_FILE) && in.file[0])
        add(lines[1], in.file);
}

/* Ширина строки в символах с запасом: строка 2 меняется (битрейт, файл), регион под самое длинное. */
static void max_chars(const struct osd_cfg *c, char lines[OSD_LINES][OSD_LINE_MAX], int n[OSD_LINES])
{
    static const int item_max[] = { 0, 0, 9, 5, 11, 5, 25 };    /* 1920x1080, 15fps, 16384kbit/s, NOREC, 20261118_003956_gun_99.ts */

    n[0] = lines[0][0] ? utf8_len(lines[0]) + 2 : 0;           /* +2: %B, %A и т.п. бывают длиннее */
    n[1] = 0;
    for (unsigned i = 2; i < 7; i++)                            /* res..file; boxes — не текст */
        if (c->items & (1 << i))
            n[1] += (n[1] ? 2 : 0) + item_max[i];
}

/* Строка 1 пустая (time и text не выбраны) — строка 2 рисуется первой. */
static void pack(char lines[OSD_LINES][OSD_LINE_MAX])
{
    if (!lines[0][0]) {
        memcpy(lines[0], lines[1], OSD_LINE_MAX);
        lines[1][0] = '\0';
    }
}

/* Шрифт по высоте кадра: 1080 — 16x32, 576..720 — 12x24, меньше — 8x16. */
static const struct osd_font *pick_font(int h)
{
    int want = h >= 1000 ? 32 : h >= 540 ? 24 : 16;

    for (unsigned i = 0; i < OSD_NFONTS; i++)
        if (osd_fonts[i].h == want)
            return &osd_fonts[i];
    return &osd_fonts[0];
}

static void draw_line(struct ovl *o, const char *s, int top, int right)
{
    const struct osd_font *f = o->f;
    int gi[OSD_CHARS_MAX], n = 0, c, x0, x, y, dx, dy, left;

    while (n < o->nch && n < OSD_CHARS_MAX && (c = utf8_next(&s)) != 0)
        gi[n++] = (c = glyph_index(c)) >= 0 ? c : glyph_index('?');
    left = right ? o->bw - OSD_PAD - n * f->w : OSD_PAD;
    /* Два прохода: сначала обводка вокруг всех точек текста, потом сам текст поверх. */
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < n; i++) {
            const uint16_t *g = f->rows + gi[i] * f->h;

            x0 = left + i * f->w;
            for (y = 0; y < f->h; y++) {
                for (x = 0; x < f->w; x++) {
                    if (!(g[y] & (0x8000 >> x)))
                        continue;
                    if (pass) {
                        o->buf[(top + y) * o->bw + x0 + x] = PX_TEXT;
                        continue;
                    }
                    for (dy = -1; dy <= 1; dy++)
                        for (dx = -1; dx <= 1; dx++)
                            o->buf[(top + y + dy) * o->bw + x0 + x + dx] = PX_EDGE;
                }
            }
        }
    }
}

static int push(struct ovl *o, char lines[OSD_LINES][OSD_LINE_MAX])
{
    BITMAP_S bmp;
    ERRORTYPE ret;
    int top = OSD_PAD;

    for (int i = 0; i < o->bw * o->bh; i++)
        o->buf[i] = PX_CLEAR;
    for (int l = 0; l < OSD_LINES && top + o->f->h + OSD_PAD <= o->bh; l++) {
        draw_line(o, lines[l], top, os.c[o->src].pos & 1);
        top += o->f->h + OSD_GAP;
    }
    memset(&bmp, 0, sizeof(bmp));
    bmp.mPixelFormat = MM_PIXEL_FORMAT_RGB_1555;
    bmp.mWidth = o->bw;
    bmp.mHeight = o->bh;
    bmp.mpData = o->buf;
    ret = AW_MPI_RGN_SetBitMap(OSD_HANDLE_BASE + o->ch, &bmp);
    if (ret != SUCCESS) {
        msg("osd: venc %d: AW_MPI_RGN_SetBitMap failed 0x%x", o->ch, ret);
        return -1;
    }
    memcpy(o->last, lines, sizeof(o->last));
    return 0;
}

static void unbuild(struct ovl *o)
{
    MPP_CHN_S chn = { MOD_ID_VENC, 0, o->ch };

    if (!o->on)
        return;
    AW_MPI_RGN_DetachFromChn(OSD_HANDLE_BASE + o->ch, &chn);
    AW_MPI_RGN_Destroy(OSD_HANDLE_BASE + o->ch);
    free(o->buf);
    o->buf = NULL;
    o->on = 0;
}

/* Создать регион под строки lines (уже посчитаны без os.mtx). Под os.mtx. */
static int build(struct ovl *o, char lines[OSD_LINES][OSD_LINE_MAX])
{
    RGN_ATTR_S ra;
    RGN_CHN_ATTR_S ca;
    MPP_CHN_S chn = { MOD_ID_VENC, 0, o->ch };
    RGN_HANDLE hd = OSD_HANDLE_BASE + o->ch;
    ERRORTYPE ret;
    const struct osd_cfg *c = &os.c[o->src];
    int n[OSD_LINES], nl, wmax;

    if (!c->on || !c->items)
        return 0;
    max_chars(c, lines, n);
    nl = (n[0] > 0) + (n[1] > 0);
    if (!nl)
        return 0;                       /* только text, а он пустой */
    o->f = pick_font(o->h);
    wmax = floor16(o->w - 2 * OSD_MARGIN);
    o->bw = align16((n[0] > n[1] ? n[0] : n[1]) * o->f->w + 2 * OSD_PAD);
    if (o->bw > wmax)
        o->bw = wmax;
    o->nch = (o->bw - 2 * OSD_PAD) / o->f->w;
    o->bh = align16(nl * o->f->h + (nl - 1) * OSD_GAP + 2 * OSD_PAD);
    o->x = c->pos & 1 ? floor16(o->w - o->bw - OSD_MARGIN) : OSD_MARGIN;
    o->y = c->pos & 2 ? floor16(o->h - o->bh - OSD_MARGIN) : OSD_MARGIN;
    o->buf = malloc(o->bw * o->bh * 2);
    if (!o->buf) {
        msg("osd: venc %d: no memory", o->ch);
        return -1;
    }
    pack(lines);
    memset(o->last, 0, sizeof(o->last));

    memset(&ra, 0, sizeof(ra));
    ra.enType = OVERLAY_RGN;
    ra.unAttr.stOverlay.mPixelFmt = MM_PIXEL_FORMAT_RGB_1555;
    ra.unAttr.stOverlay.mSize.Width = o->bw;
    ra.unAttr.stOverlay.mSize.Height = o->bh;
    ret = AW_MPI_RGN_Create(hd, &ra);
    if (ret != SUCCESS) {
        msg("osd: venc %d: AW_MPI_RGN_Create(%u) failed 0x%x", o->ch, hd, ret);
        goto fail;
    }
    if (push(o, lines)) {               /* до attach: без картинки MPP регион не рисует (mbDraw) */
        AW_MPI_RGN_Destroy(hd);
        goto fail;
    }
    memset(&ca, 0, sizeof(ca));
    ca.bShow = TRUE;
    ca.enType = OVERLAY_RGN;
    ca.unChnAttr.stOverlayChn.stPoint.X = o->x;
    ca.unChnAttr.stOverlayChn.stPoint.Y = o->y;
    ca.unChnAttr.stOverlayChn.mLayer = 0;
    ca.unChnAttr.stOverlayChn.mFgAlpha = 0x80;      /* != mBgAlpha: попиксельная альфа (бит 15) */
    ca.unChnAttr.stOverlayChn.mBgAlpha = 0;
    ca.unChnAttr.stOverlayChn.stInvertColor.stInvColArea.Width = 16;
    ca.unChnAttr.stOverlayChn.stInvertColor.stInvColArea.Height = 16;
    ca.unChnAttr.stOverlayChn.stInvertColor.bInvColEn = FALSE;
    ret = AW_MPI_RGN_AttachToChn(hd, &chn, &ca);
    if (ret != SUCCESS) {
        msg("osd: venc %d: AW_MPI_RGN_AttachToChn failed 0x%x", o->ch, ret);
        AW_MPI_RGN_Destroy(hd);
        goto fail;
    }
    o->on = 1;
    if (o->ch < 2)                                  /* канал JPEG создаётся на каждый снимок (до 5 в секунду) */
        msg("osd: venc %d: %dx%d at %d,%d, font %dx%d, %d lines of %d chars", o->ch, o->bw, o->bh, o->x, o->y,
        o->f->w, o->f->h, nl, o->nch);
    return 0;
fail:
    free(o->buf);
    o->buf = NULL;
    return -1;
}

/* ---------- маски приватности: COVER_RGN на канале кодера ---------- */

/* Маска — прямоугольник "x0,y0,x1,y1" или многоугольник "p:x,y,x,y,..." (3..8 вершин), в % кадра без зума;
 * хвост "@pan,tilt" — положение головы (шаги PTZ), при котором маска нарисована: маска main тогда едет за сценой,
 * сдвиг (положение − at) × kx, ky (ptz_pan_shift, ptz_tilt_shift — те же, что у зон, zones.c). На ходу головы такая
 * маска — описанный прямоугольник с запасом по едущей оси: скорость оси (по опросам) × MASK_LAG, не меньше
 * MASK_MIN_STEPS шагов — кадр отстаёт от счётчика шагов, и закрытое не должно мелькнуть; запас держится ещё
 * MASK_MOVE_GRACE с после остановки. Положение неизвестно (до первого от PTZ после старта, хоминг, сбой PTZ на ходу —
 * голова могла уйти куда угодно) — маска с @ закрывает весь кадр: при сломанном PTZ основной поток чёрный, пока
 * PTZ не вернётся (приватность важнее картинки). С @ координаты
 * −100..200 %: поправленная у края маска не обрезается. У gun голова не крутится, @ там не действует. Кодер
 * закрашивает только прямоугольники, кратные 16, поэтому фигура (после кропа зума) режется на горизонтальные полосы:
 * для полосы — x-размах фигуры в ней, наружу до 16. Соседние полосы с тем же размахом сливаются: прямоугольник —
 * один регион. Регионов на канал не больше MASK_REG (у кодера 64 на канал вместе с OSD); не влезло — полосы выше. */

static int parse_shape(const char *s, struct shape *sh, int *len)
{
    const char *p = s;
    int v[2 * SHAPE_PTS], n = 0, k;

    if (p[0] == 'p' && p[1] == ':') {
        p += 2;
        int comma = 0;                  /* запятая в конце: перед концом или «;» — можно (старые vrec.conf), перед @ — нет */

        while (n < 2 * SHAPE_PTS && sscanf(p, "%d%n", &v[n], &k) == 1) {
            n++;
            p += k;
            comma = *p == ',';
            if (!comma)
                break;
            p++;
        }
        if ((comma && *p == '@') || n % 2 || n < 6 || (*p && *p != ';' && *p != '@'))
            return -1;
        sh->n = n / 2;
    } else {
        if (sscanf(p, "%d,%d,%d,%d%n", &v[0], &v[1], &v[2], &v[3], &k) != 4 || (p[k] && p[k] != ';' && p[k] != '@'))
            return -1;
        p += k;
        if (v[2] <= v[0] || v[3] <= v[1])
            return -1;
        /* прямоугольник — 4 вершины по кругу */
        v[4] = v[2], v[5] = v[3], v[6] = v[0], v[7] = v[3], v[2] = v[2], v[3] = v[1];
        n = 8;
        sh->n = 4;
    }
    sh->at = 0;
    if (*p == '@') {                    /* @pan,tilt — положение головы, при котором нарисована: только цифры */
        int a[2] = { 0, 0 };

        p++;
        for (int i = 0; i < 2; i++) {
            const char *d = p;

            while (*p >= '0' && *p <= '9' && p - d < 5)
                a[i] = a[i] * 10 + *p++ - '0';
            if (p == d || a[i] > 8191 || (i == 0 && *p++ != ','))
                return -1;
        }
        if (*p && *p != ';')
            return -1;
        sh->at_pan = a[0];
        sh->at_tilt = a[1];
        sh->at = 1;
    } else if (*p && *p != ';') {
        return -1;
    }
    /* С @ — −100..200 %: маска, частично ушедшая за край при повороте и поправленная там, не обрезается */
    for (int i = 0; i < n; i++)
        if (v[i] < (sh->at ? -100 : 0) || v[i] > (sh->at ? 200 : 100))
            return -1;
    for (int i = 0; i < sh->n; i++) {
        sh->p[i][0] = v[2 * i] / 100.0f;
        sh->p[i][1] = v[2 * i + 1] / 100.0f;
    }
    *len = p - s;
    return 0;
}

static int mask_parse(const char *s, struct maskset *m, int src)
{
    m->n = 0;
    while (*s) {
        int len;

        if (m->n == MASK_MAX || parse_shape(s, &m->s[m->n], &len) || (src && m->s[m->n].at))
            return -1;                  /* gun не крутится: @ у него — опечатка или копия с main */
        m->n++;
        s += len;
        if (*s == ';')
            s++;
    }
    return m->n;
}

int osd_mask_check(const char *s, int src)
{
    struct maskset m;

    return mask_parse(s, &m, src);
}

/* x-размах фигуры (пиксели) в полосе y0..y1: концы рёбер, обрезанных полосой. 0 — фигуры в полосе нет. */
static int slab_span(const float (*pt)[2], int n, float y0, float y1, float *xa, float *xb)
{
    int hit = 0;

    for (int i = 0; i < n; i++) {
        float ax = pt[i][0], ay = pt[i][1], bx = pt[(i + 1) % n][0], by = pt[(i + 1) % n][1];
        float lo = ay < by ? ay : by, hi = ay < by ? by : ay;

        if (hi < y0 || lo > y1)
            continue;
        for (int e = 0; e < 2; e++) {
            float y = e ? (hi > y1 ? y1 : hi) : (lo < y0 ? y0 : lo);
            float x = ay == by ? (e ? (ax > bx ? ax : bx) : (ax < bx ? ax : bx)) : ax + (bx - ax) * (y - ay) / (by - ay);

            if (!hit || x < *xa)
                *xa = x;
            if (!hit || x > *xb)
                *xb = x;
            hit = 1;
        }
    }
    return hit;
}

/* Прямоугольники масок канала o (пиксели кадра канала, кратно 16) → r[], их число. */
static int mask_rects(const struct ovl *o, int r[][4])
{
    const struct maskset *m = &os.mk[o->src];
    float c[4] = { 0, 0, 1, 1 }, pt[SHAPE_PTS][2];
    int W = align16(o->w), H = align16(o->h), n = 0;

    if (o->zoomed)
        memcpy(c, os.crop[o->src], sizeof(c));
    for (int band = 16; band <= 512; band *= 2) {
        n = 0;
        for (int k = 0; k < m->n && n <= MASK_REG; k++) {
            const struct shape *sh = &m->s[k];
            float ymin = 1e9, ymax = -1e9;
            int first = n;

            float sp[SHAPE_PTS][2], ox = 0, oy = 0;
            int np = sh->n;

            if (sh->at && !o->src && os.pos_ok) {
                ox = (os.pan - sh->at_pan) * os.kx;
                oy = (os.tilt - sh->at_tilt) * os.ky;
            }
            for (int i = 0; i < np; i++) {
                sp[i][0] = sh->p[i][0] + ox;
                sp[i][1] = sh->p[i][1] + oy;
            }
            if (sh->at && !o->src && os.unknown) {                     /* где сцена — неизвестно */
                sp[0][0] = 0, sp[0][1] = 0, sp[1][0] = 1, sp[1][1] = 0;
                sp[2][0] = 1, sp[2][1] = 1, sp[3][0] = 0, sp[3][1] = 1;
                np = 4;
            } else if (sh->at && !o->src && os.moving && (os.kx || os.ky)) {   /* на ходу — прямоугольник с запасом */
                float x0 = sp[0][0], y0 = sp[0][1], x1 = x0, y1 = y0;
                float mx = os.moving & 1 ? os.mpan * (os.kx < 0 ? -os.kx : os.kx) : 0;
                float my = os.moving & 2 ? os.mtilt * (os.ky < 0 ? -os.ky : os.ky) : 0;

                for (int i = 1; i < np; i++) {
                    x0 = sp[i][0] < x0 ? sp[i][0] : x0;
                    x1 = sp[i][0] > x1 ? sp[i][0] : x1;
                    y0 = sp[i][1] < y0 ? sp[i][1] : y0;
                    y1 = sp[i][1] > y1 ? sp[i][1] : y1;
                }
                x0 -= mx, x1 += mx, y0 -= my, y1 += my;
                sp[0][0] = x0, sp[0][1] = y0, sp[1][0] = x1, sp[1][1] = y0;
                sp[2][0] = x1, sp[2][1] = y1, sp[3][0] = x0, sp[3][1] = y1;
                np = 4;
            }
            for (int i = 0; i < np; i++) {
                pt[i][0] = (sp[i][0] - c[0]) / (c[2] - c[0]) * o->w;
                pt[i][1] = (sp[i][1] - c[1]) / (c[3] - c[1]) * o->h;
                ymin = pt[i][1] < ymin ? pt[i][1] : ymin;
                ymax = pt[i][1] > ymax ? pt[i][1] : ymax;
            }
            for (int y = floor16(ymin < 0 ? 0 : (int)ymin); y < ymax && y < H; y += band) {
                float xa, xb;
                int a, b;

                if (!slab_span((const float (*)[2])pt, np, y, y + band, &xa, &xb) || xb <= 0 || xa >= o->w)
                    continue;
                a = floor16(xa < 0 ? 0 : (int)xa);
                b = align16((int)(xb + 0.999f));
                b = b > W ? W : b < a + 16 ? a + 16 : b;
                if (n > first && r[n - 1][0] == a && r[n - 1][2] == b && r[n - 1][3] == y) {
                    r[n - 1][3] = y + band > H ? H : y + band;      /* та же ширина — продлить вниз */
                    continue;
                }
                if (n == MASK_REG) {
                    n++;                    /* не влезло: полосы выше */
                    break;
                }
                r[n][0] = a;
                r[n][1] = y;
                r[n][2] = b;
                r[n][3] = y + band > H ? H : y + band;
                n++;
            }
        }
        if (n <= MASK_REG)
            return n;
    }
    return MASK_REG;
}

static void cover_attr(RGN_CHN_ATTR_S *ca, int show, int x, int y, int w, int h)
{
    memset(ca, 0, sizeof(*ca));
    ca->bShow = show ? TRUE : FALSE;
    ca->enType = COVER_RGN;
    ca->unChnAttr.stCoverChn.enCoverType = AREA_RECT;
    ca->unChnAttr.stCoverChn.stRect.X = x;
    ca->unChnAttr.stCoverChn.stRect.Y = y;
    ca->unChnAttr.stCoverChn.stRect.Width = w;
    ca->unChnAttr.stCoverChn.stRect.Height = h;
    ca->unChnAttr.stCoverChn.mColor = MASK_COLOR;
    ca->unChnAttr.stCoverChn.mLayer = 0;
}

/* Привести регионы масок канала к маскам и кропу. Под os.mtx. Регионы — пул: нужно больше — создаются, меньше —
 * лишние прячутся (bShow = FALSE), удаляются только в covers_unbuild. Меняется только то, что изменилось. */
static void covers_sync(struct ovl *o)
{
    MPP_CHN_S chn = { MOD_ID_VENC, 0, o->ch };
    RGN_ATTR_S ra;
    RGN_CHN_ATTR_S ca;
    ERRORTYPE ret;
    int r[MASK_REG + 1][4], n = mask_rects(o, r), bad = 0;
    char why[80] = "";

    for (int i = 0; i < n || i < o->ncov; i++) {
        int hd = MASK_HANDLE_BASE + o->ch * MASK_REG + i, show = i < n;
        int x = show ? r[i][0] : o->cx[i], y = show ? r[i][1] : o->cy[i];
        int w = show ? r[i][2] - r[i][0] : o->cw[i], h = show ? r[i][3] - r[i][1] : o->chh[i];

        if (i >= o->ncov) {             /* новый регион пула */
            memset(&ra, 0, sizeof(ra));
            ra.enType = COVER_RGN;
            if ((ret = AW_MPI_RGN_Create(hd, &ra)) != SUCCESS) {
                snprintf(why, sizeof(why), "region %d: AW_MPI_RGN_Create failed 0x%x", i, ret);
                bad = 1;                    /* часть маски не закрыта: повторить и при стоящей голове */
                break;
            }
            cover_attr(&ca, 1, x, y, w, h);
            if ((ret = AW_MPI_RGN_AttachToChn(hd, &chn, &ca)) != SUCCESS) {
                snprintf(why, sizeof(why), "region %d: AW_MPI_RGN_AttachToChn failed 0x%x", i, ret);
                AW_MPI_RGN_Destroy(hd);
                bad = 1;
                break;
            }
            o->ncov = i + 1;
        } else if (show == o->cshown[i] && (!show || (x == o->cx[i] && y == o->cy[i] && w == o->cw[i] &&
                                                      h == o->chh[i]))) {
            continue;
        } else {
            cover_attr(&ca, show, x, y, w, h);
            if ((ret = AW_MPI_RGN_SetDisplayAttr(hd, &chn, &ca)) != SUCCESS) {
                if (!bad)               /* регион остался на старом месте: повторить (маски едут за головой) */
                    snprintf(why, sizeof(why), "region %d: AW_MPI_RGN_SetDisplayAttr failed 0x%x", i, ret);
                bad = 1;
                continue;
            }
        }
        o->cshown[i] = show;
        o->cx[i] = x;
        o->cy[i] = y;
        o->cw[i] = w;
        o->chh[i] = h;
    }
    /* Неудача — повтор (masks_retry): первые MASK_FAST_TRIES — каждые MASK_MOVE_US, дальше раз в секунду; в лог —
     * первая неудача серии и восстановление. */
    o->cdirty = bad;
    o->ctry_t = now_sec();
    if (bad) {
        if (!o->cfail)
            msg("osd: venc %d: mask %s (will retry)", o->ch, why);
        o->cfail++;
    } else if (o->cfail) {
        msg("osd: venc %d: mask regions in place after %d failed tries", o->ch, o->cfail);
        o->cfail = 0;
    }
}

static void covers_unbuild(struct ovl *o)
{
    MPP_CHN_S chn = { MOD_ID_VENC, 0, o->ch };

    for (int i = 0; i < o->ncov; i++) {
        AW_MPI_RGN_DetachFromChn(MASK_HANDLE_BASE + o->ch * MASK_REG + i, &chn);
        AW_MPI_RGN_Destroy(MASK_HANDLE_BASE + o->ch * MASK_REG + i);
    }
    o->ncov = 0;
}

static void covers_report(const struct ovl *o)
{
    int n = 0;

    for (int i = 0; i < o->ncov; i++)
        n += o->cshown[i];
    if (os.mk[o->src].n)
        msg("osd: venc %d: %d privacy masks -> %d regions%s", o->ch, os.mk[o->src].n, n,
            o->zoomed ? " (follow zoom)" : "");
}

/* До osd_start: маски конвейера src из vrec.conf (проверены osd_mask_check). */
void osd_masks_set(int src, const char *s)
{
    if (src < 0 || src > 1)
        return;
    if (mask_parse(s, &os.mk[src], src) < 0)
        os.mk[src].n = 0;
    snprintf(os.mk[src].str, sizeof(os.mk[src].str), "%s", s);
}

/* zoom.c: кроп GDC конвейера src в долях кадра без зума — сдвинуть маски на каналах с зумом. */
void osd_mask_crop(int src, float x0, float y0, float x1, float y1)
{
    if (src < 0 || src > 1 || x1 <= x0 || y1 <= y0)
        return;
    pthread_mutex_lock(&os.mtx);
    os.crop[src][0] = x0;
    os.crop[src][1] = y0;
    os.crop[src][2] = x1;
    os.crop[src][3] = y1;
    for (int i = 0; i < OSD_MAX_CH; i++)
        if (os.ov[i].known && os.ov[i].src == src && os.ov[i].zoomed)
            covers_sync(&os.ov[i]);
    pthread_mutex_unlock(&os.mtx);
}

void osd_mask_ptz(float kx, float ky, float vmax)
{
    os.kx = kx;
    os.ky = ky;
    os.vmax = vmax;
    os.shift_set = 1;
    os.unknown = kx || ky;              /* до первого известного положения маски с @ закрывают весь кадр */
}

/* Регион маски не создан или не переставлен (MPP отказал) — повторить, на любом сенсоре и без @. 1 — такой канал
 * остался: звать снова через MASK_MOVE_US. */
static int masks_retry(void)
{
    int left = 0;

    pthread_mutex_lock(&os.mtx);
    for (int i = 0; i < OSD_MAX_CH; i++) {
        if (os.ov[i].known && os.ov[i].cdirty &&
            (os.ov[i].cfail < MASK_FAST_TRIES || now_sec() - os.ov[i].ctry_t >= 0.9))   /* 0.9: тик раз в секунду не пропустить */
            covers_sync(&os.ov[i]);
        left |= os.ov[i].known && os.ov[i].cdirty && os.ov[i].cfail < MASK_FAST_TRIES;   /* дальше — раз в секунду */
    }
    pthread_mutex_unlock(&os.mtx);
    return left;
}

/* Поток OSD: маски main с @ — за положением головы. 1 — такие маски есть (или регион ждёт повтора): звать каждые
 * MASK_MOVE_US (ход головы короткий, 40 шагов — 0.6 с, раз в секунду его можно не заметить вовсе). */
static int masks_follow(void)
{
    int pan, tilt, r, mv, unk, any = 0;
    double t, dt;

    if (!os.kx && !os.ky)
        return masks_retry();
    r = ptz_now(&pan, &tilt);
    t = now_sec();
    pthread_mutex_lock(&os.mtx);
    for (int k = 0; k < os.mk[0].n; k++)
        any |= os.mk[0].s[k].at;
    dt = t - os.poll_t;
    os.poll_t = t;
    if (r < 0)                          /* старт, хоминг, сбой PTZ на ходу: голова могла уйти куда угодно */
        os.bad_t = t;
    unk = r < 0 || (os.unknown && t - os.bad_t < MASK_RECOVER);   /* вернуться — только после MASK_RECOVER подряд */
    if (unk) {
        pan = os.pan;
        tilt = os.tilt;
        mv = 0;
        if (r > 0)                      /* едет, пока ждём MASK_RECOVER: при возврате кадр может быть ещё от хода */
            os.unk_move_t = t;
    } else if (os.unknown && t - os.unk_move_t < MASK_MOVE_GRACE) {
        /* Положение снова известно, а голова ехала меньше MASK_MOVE_GRACE назад: кадр ещё от хода — запас по обеим
         * осям по наибольшей скорости, MASK_MOVE_GRACE от конца хода (как короткий ход между опросами). */
        float m = os.vmax * MASK_LAG;

        os.mpan = os.mtilt = m > MASK_MIN_STEPS ? m : MASK_MIN_STEPS;
        os.stop_t = r > 0 ? t : os.unk_move_t;
        mv = 3;
    } else if (r > 0) {                 /* запас этого хода — по самой большой скорости оси за ход */
        float sp = dt > 0.05 && os.pos_ok ? abs(pan - os.pan) / dt * MASK_LAG : 0;
        float st = dt > 0.05 && os.pos_ok ? abs(tilt - os.tilt) / dt * MASK_LAG : 0;

        if (!os.moving) {               /* первый опрос хода: замер скорости — за неполный интервал, мал; запас —
                                         * по наибольшей скорости оси (дальше — больший из неё и замера) */
            float m = os.vmax * MASK_LAG;

            os.mpan = os.mtilt = m > MASK_MIN_STEPS ? m : MASK_MIN_STEPS;
        }
        os.mpan = sp > os.mpan ? sp : os.mpan;
        os.mtilt = st > os.mtilt ? st : os.mtilt;
        os.stop_t = t;
        mv = os.moving | r;             /* оси, что ехали в этом ходе, держат запас до конца MASK_MOVE_GRACE */
    } else if (os.pos_ok && (pan != os.pan || tilt != os.tilt)) {
        /* Голова стоит, а положение с прошлого опроса другое: конец хода или короткий ход целиком между опросами
         * (поток OSD был занят надписью) — и тогда, когда запас прошлого хода ещё держится. Кадр ещё показывает
         * старую сцену: оси этого хода получают запас не меньше, чем по наибольшей скорости, и MASK_MOVE_GRACE —
         * заново от этого опроса. Оси прошлого хода, если его запас не вышел, держат свой. */
        float m = os.vmax * MASK_LAG;
        int old = t - os.stop_t < MASK_MOVE_GRACE ? os.moving : 0;

        if (m < MASK_MIN_STEPS)
            m = MASK_MIN_STEPS;
        if (!old) {                     /* запас прошлого хода вышел — не тянуть его размер в новый */
            os.mpan = 0;
            os.mtilt = 0;
        }
        os.mpan = m > os.mpan ? m : os.mpan;
        os.mtilt = m > os.mtilt ? m : os.mtilt;
        os.stop_t = t;
        mv = old | (pan != os.pan ? 1 : 0) | (tilt != os.tilt ? 2 : 0);
    } else {
        mv = t - os.stop_t < MASK_MOVE_GRACE ? os.moving : 0;
    }
    if (any && (unk != os.unknown || os.unk_quiet)) {     /* смена — в лог не чаще раза в 10 с, со счётом */
        int n = os.unk_quiet + (unk != os.unknown);

        if (msg_due(&os.unk_log, 10)) {
            char more[48] = "";

            if (n > 1)
                snprintf(more, sizeof(more), " (%d changes since the last message)", n);
            if (unk)
                msg("osd: head position unknown (%s), privacy masks with @ cover the frame%s",
                    r == -2 ? "homing" : r < 0 ? "PTZ not ready or failed" : "waiting for it to stay known", more);
            else
                msg("osd: head at pan %d, tilt %d, privacy masks follow the scene%s", pan, tilt, more);
            os.unk_quiet = 0;
        } else {
            os.unk_quiet = n;
        }
    }
    if (unk != os.unknown || (!unk) != os.pos_ok || pan != os.pan || tilt != os.tilt || mv != os.moving) {
        os.unknown = unk;
        os.pos_ok = !unk;
        os.pan = pan;
        os.tilt = tilt;
        os.moving = mv;
        for (int i = 0; any && i < OSD_MAX_CH; i++)
            if (os.ov[i].known && os.ov[i].src == 0)
                covers_sync(&os.ov[i]);
    }
    pthread_mutex_unlock(&os.mtx);
    return masks_retry() | any;
}

int osd_attach(int ch, int src, int w, int h, int zoomed)
{
    char lines[OSD_LINES][OSD_LINE_MAX];
    struct osd_cfg c;
    struct ovl *o;
    int rc;

    if (ch < 0 || ch >= OSD_MAX_CH || src < 0 || src > 1)
        return -1;
    pthread_mutex_lock(&os.mtx);
    c = os.c[src];
    pthread_mutex_unlock(&os.mtx);
    compose(&c, src, lines);

    pthread_mutex_lock(&os.mtx);
    o = &os.ov[ch];
    unbuild(o);
    covers_unbuild(o);
    memset(o, 0, sizeof(*o));
    o->known = 1;
    o->ch = ch;
    o->src = src;
    o->w = w;
    o->h = h;
    o->zoomed = zoomed;
    covers_sync(o);                     /* маски — и при osd=0: это приватность, не надпись */
    covers_report(o);
    rc = build(o, lines);
    pthread_mutex_unlock(&os.mtx);
    return rc;
}

/* До AW_MPI_VENC_DestroyChn: иначе в MPP остаётся привязка региона к удалённому каналу. */
void osd_detach(int ch)
{
    if (ch < 0 || ch >= OSD_MAX_CH)
        return;
    pthread_mutex_lock(&os.mtx);
    unbuild(&os.ov[ch]);
    covers_unbuild(&os.ov[ch]);
    os.ov[ch].known = 0;
    pthread_mutex_unlock(&os.mtx);
}

/* Канал ch завис (кодер JPEG держит кадр, photo.c): забыть его без вызовов RGN — они могли бы ждать кодер под os.mtx
 * и остановить OSD всех каналов. Регионы остаются в MPP до выхода процесса. */
void osd_forget(int ch)
{
    if (ch < 0 || ch >= OSD_MAX_CH)
        return;
    pthread_mutex_lock(&os.mtx);
    free(os.ov[ch].buf);
    os.ov[ch].buf = NULL;
    os.ov[ch].on = 0;
    os.ov[ch].ncov = 0;
    os.ov[ch].known = 0;
    pthread_mutex_unlock(&os.mtx);
}

/* ---------- рамки людей: ORL_RGN на VI каждого сенсора ---------- */

static int box_handle(const struct boxes *b, int i) { return BOX_HANDLE_BASE + b->src * BOX_MAX + i; }

static void box_attr(RGN_CHN_ATTR_S *ca, int show, int x, int y, int w, int h, int thick)
{
    memset(ca, 0, sizeof(*ca));
    ca->bShow = show ? TRUE : FALSE;
    ca->enType = ORL_RGN;
    ca->unChnAttr.stOrlChn.enAreaType = AREA_RECT;
    ca->unChnAttr.stOrlChn.stRect.X = x;
    ca->unChnAttr.stOrlChn.stRect.Y = y;
    ca->unChnAttr.stOrlChn.stRect.Width = w;
    ca->unChnAttr.stOrlChn.stRect.Height = h;
    ca->unChnAttr.stOrlChn.mColor = BOX_COLOR;
    ca->unChnAttr.stOrlChn.mThick = thick;
    ca->unChnAttr.stOrlChn.mLayer = 0;
}

static int box_thick(int h) { return h >= 1000 ? 2 : 1; }  /* линия в драйвере — 2 * (thick + 1) px */

/* Регионы рамок на VI vipp (virchn 0) конвейера src, кадр w x h. После AW_MPI_VI_EnableVirChn. */
int osd_attach_vi(int src, int vipp, int w, int h)
{
    struct boxes *b;
    MPP_CHN_S chn = { MOD_ID_VIU, vipp, 0 };
    RGN_ATTR_S ra;
    RGN_CHN_ATTR_S ca;
    ERRORTYPE ret;
    int i;

    if (src < 0 || src > 1)
        return -1;
    b = &os.bx[src];
    pthread_mutex_lock(&os.mtx);
    if (b->on) {
        pthread_mutex_unlock(&os.mtx);
        return 0;
    }
    memset(b, 0, sizeof(*b));
    b->src = src;
    b->vipp = vipp;
    b->w = w;
    b->h = h;
    for (i = 0; i < BOX_MAX; i++) {
        memset(&ra, 0, sizeof(ra));
        ra.enType = ORL_RGN;
        if ((ret = AW_MPI_RGN_Create(box_handle(b, i), &ra)) != SUCCESS) {
            msg("osd: boxes: AW_MPI_RGN_Create(%d) failed 0x%x", box_handle(b, i), ret);
            break;
        }
        box_attr(&ca, 0, 0, 0, 64, 64, box_thick(h));
        if ((ret = AW_MPI_RGN_AttachToChn(box_handle(b, i), &chn, &ca)) != SUCCESS) {
            msg("osd: boxes: vipp %d: AW_MPI_RGN_AttachToChn failed 0x%x", vipp, ret);
            AW_MPI_RGN_Destroy(box_handle(b, i));
            break;
        }
    }
    if (i < BOX_MAX) {                  /* не все: снять созданные */
        while (--i >= 0) {
            AW_MPI_RGN_DetachFromChn(box_handle(b, i), &chn);
            AW_MPI_RGN_Destroy(box_handle(b, i));
        }
        pthread_mutex_unlock(&os.mtx);
        return -1;
    }
    b->on = 1;
    pthread_mutex_unlock(&os.mtx);
    msg("osd: boxes: vipp %d %dx%d, %d ORL regions", vipp, w, h, BOX_MAX);
    return 0;
}

/* До остановки VI конвейера src (vi_stop). */
void osd_detach_vi(int src)
{
    struct boxes *b;

    if (src < 0 || src > 1)
        return;
    b = &os.bx[src];
    pthread_mutex_lock(&os.mtx);
    if (b->on) {
        MPP_CHN_S chn = { MOD_ID_VIU, b->vipp, 0 };

        for (int i = 0; i < BOX_MAX; i++) {
            AW_MPI_RGN_DetachFromChn(box_handle(b, i), &chn);
            AW_MPI_RGN_Destroy(box_handle(b, i));
        }
        b->on = 0;
    }
    pthread_mutex_unlock(&os.mtx);
}

/* Показать n рамок (доли кадра x0, y0, x1, y1), остальные спрятать. Под os.mtx. Меняет только то, что изменилось:
 * каждый SetDisplayAttr — ioctl в VIPP со всеми рамками сразу. */
static void boxes_apply(struct boxes *b, const float (*r)[4], int n)
{
    MPP_CHN_S chn = { MOD_ID_VIU, b->vipp, 0 };
    RGN_CHN_ATTR_S ca;
    int thick = box_thick(b->h), min = 4 * (thick + 1);

    for (int i = 0; i < BOX_MAX; i++) {
        int show = i < n, x = 0, y = 0, w = 0, h = 0;

        if (show) {
            x = (int)(r[i][0] * b->w) & ~1;
            y = (int)(r[i][1] * b->h) & ~1;
            w = ((int)(r[i][2] * b->w) - x) & ~1;
            h = ((int)(r[i][3] * b->h) - y) & ~1;
            if (w < min)                /* драйвер так и так растянет до 2 * толщины */
                w = min;
            if (h < min)
                h = min;
            if (x + w > b->w)
                x = (b->w - w) & ~1;
            if (y + h > b->h)
                y = (b->h - h) & ~1;
        }
        if (show == b->shown[i] && (!show || (x == b->x[i] && y == b->y[i] && w == b->bw[i] && h == b->bh[i])))
            continue;
        box_attr(&ca, show, show ? x : b->x[i], show ? y : b->y[i], show ? w : b->bw[i] ? b->bw[i] : 64,
                 show ? h : b->bh[i] ? b->bh[i] : 64, thick);
        if (AW_MPI_RGN_SetDisplayAttr(box_handle(b, i), &chn, &ca) != SUCCESS)
            continue;
        b->shown[i] = show;
        if (show) {
            b->x[i] = x;
            b->y[i] = y;
            b->bw[i] = w;
            b->bh[i] = h;
        }
    }
}

/* npu.c, после каждого прогона: рамки людей в долях кадра NPU конвейера src (кадр сенсора целиком). */
void osd_boxes(int src, const float (*r)[4], int n)
{
    struct boxes *b;
    double t = now_sec();

    if (src < 0 || src > 1)
        return;
    b = &os.bx[src];
    pthread_mutex_lock(&os.mtx);
    if (!b->on) {
        pthread_mutex_unlock(&os.mtx);
        return;
    }
    if (!os.c[src].on || !(os.c[src].items & OSD_I_BOXES)) {
        boxes_apply(b, NULL, 0);
    } else if (n) {
        b->last_seen = t;
        boxes_apply(b, r, n > BOX_MAX ? BOX_MAX : n);
    } else if (t - b->last_seen >= BOX_HOLD) {
        boxes_apply(b, NULL, 0);
    }
    pthread_mutex_unlock(&os.mtx);
}

static const char *const src_names[] = { "main", "gun" };

/* /tmp/vrec.osd → новые настройки. Итог — биты сенсоров (1 << src), у которых поменялись надписи. */
static int osd_command(void)
{
    char line[600];
    struct osd_cfg c[2];
    FILE *f = fopen(OSD_CMD, "r");
    int v, changed = 0;

    if (!f)
        return 0;
    pthread_mutex_lock(&os.mtx);
    memcpy(c, os.c, sizeof(c));
    pthread_mutex_unlock(&os.mtx);
    while (fgets(line, sizeof(line), f)) {
        char *val = strchr(line, '='), *key = line;
        int src = 0;

        line[strcspn(line, "\r\n")] = '\0';
        if (!val)
            continue;
        *val++ = '\0';
        if (!strncmp(key, "gun_", 4)) {     /* gun_osd..., gun_mask */
            src = 1;
            key += 4;
        }
        if (!strcmp(key, "osd") && (!strcmp(val, "0") || !strcmp(val, "1"))) {
            c[src].on = val[0] == '1';
        } else if (!strcmp(key, "osd_items") && (v = osd_items_parse(val)) >= 0) {
            c[src].items = v;
        } else if (!strcmp(key, "osd_pos") && (v = osd_pos_parse(val)) >= 0) {
            c[src].pos = v;
        } else if (!strcmp(key, "osd_text") && strlen(val) < sizeof(c[src].text) && !osd_text_check(val)) {
            strcpy(c[src].text, val);
        } else if (!strcmp(key, "osd_time_fmt") && strlen(val) < sizeof(c[src].time_fmt) && !osd_text_check(val)) {
            strcpy(c[src].time_fmt, val);
        } else if (!src && !strcmp(key, "boxes_test")) {   /* отладка: рамка x0,y0,x1,y1 (доли кадра) на 5 с */
            float r[1][4];

            if (sscanf(val, "%f,%f,%f,%f", &r[0][0], &r[0][1], &r[0][2], &r[0][3]) == 4) {
                pthread_mutex_lock(&os.mtx);
                if (os.bx[0].on) {
                    boxes_apply(&os.bx[0], (const float (*)[4])r, 1);
                    os.bx[0].last_seen = now_sec() + 4;
                }
                pthread_mutex_unlock(&os.mtx);
                msg("osd: boxes_test %.2f,%.2f,%.2f,%.2f", r[0][0], r[0][1], r[0][2], r[0][3]);
            }
        } else if (!strcmp(key, "mask") && strlen(val) < sizeof(os.mk[0].str)) {
            struct maskset m;

            memset(&m, 0, sizeof(m));
            if (mask_parse(val, &m, src) < 0) {
                msg("osd: %s=%s: need x0,y0,x1,y1 or p:x,y,x,y,... (3..%d points), %% of the frame, up to %d, "
                    "separated by ';', optional @pan,tilt (PTZ steps 0..8191, then %% may be -100..200)", line, val,
                    SHAPE_PTS, MASK_MAX);
                continue;
            }
            strcpy(m.str, val);
            pthread_mutex_lock(&os.mtx);
            if (strcmp(m.str, os.mk[src].str)) {
                os.mk[src] = m;
                for (int i = 0; i < OSD_MAX_CH; i++) {
                    if (os.ov[i].known && os.ov[i].src == src) {
                        covers_sync(&os.ov[i]);
                        covers_report(&os.ov[i]);
                    }
                }
                msg("osd: %s -> %s", line, val[0] ? val : "none");
            }
            pthread_mutex_unlock(&os.mtx);
        } else {
            msg("osd: %s: bad line '%s=%s', ignored", OSD_CMD, line, val);
        }
    }
    fclose(f);
    unlink(OSD_CMD);
    pthread_mutex_lock(&os.mtx);
    for (int k = 0; k < 2; k++) {
        char items[64];

        if (!memcmp(&c[k], &os.c[k], sizeof(c[k])))
            continue;
        os.c[k] = c[k];
        changed |= 1 << k;
        items_str(c[k].items, items, sizeof(items));
        msg("osd: %s -> %s, items %s, pos %s", src_names[k], c[k].on ? "on" : "off", items[0] ? items : "-",
            pos_names[c[k].pos]);
    }
    pthread_mutex_unlock(&os.mtx);
    return changed;
}

static void *osd_thread(void *arg)
{
    char lines[OSD_MAX_CH][OSD_LINES][OSD_LINE_MAX];
    int src[OSD_MAX_CH], known[OSD_MAX_CH];
    struct osd_cfg c[2];
    struct timeval tv;
    unsigned mseq = 0;

    while (!os.stop) {
        int rebuild = osd_command();    /* биты сенсоров */
        int fast;
        long long left, end;

        pthread_mutex_lock(&os.mtx);
        memcpy(c, os.c, sizeof(c));
        for (int i = 0; i < OSD_MAX_CH; i++) {
            known[i] = os.ov[i].known;
            src[i] = os.ov[i].src;
        }
        pthread_mutex_unlock(&os.mtx);
        /* Срок сна — от секунды, что уйдёт в надпись: опрос головы (masks_follow ждёт поток PTZ — SPI, запись на
         * карту) мог перейти границу секунды, и срок от «после опроса» пропустил бы секунду на экране. */
        gettimeofday(&tv, NULL);
        end = (tv.tv_sec + 1) * 1000000LL + 5000;
        for (int i = 0; i < OSD_MAX_CH; i++)
            if (known[i] && c[src[i]].on)
                compose(&c[src[i]], src[i], lines[i]);

        pthread_mutex_lock(&os.mtx);
        for (int k = 0; k < 2; k++)
            if ((rebuild & (1 << k)) && os.bx[k].on && !(c[k].on && (c[k].items & OSD_I_BOXES)))
                boxes_apply(&os.bx[k], NULL, 0);    /* выключили — сразу, не ждать прогона NPU */
        for (int i = 0; i < OSD_MAX_CH; i++) {
            struct ovl *o = &os.ov[i];

            if (!o->known || o->known != known[i])
                continue;
            if (rebuild & (1 << o->src)) {
                unbuild(o);
                if (c[o->src].on)
                    build(o, lines[i]);
                continue;
            }
            if (!o->on)
                continue;
            pack(lines[i]);
            if (memcmp(lines[i], o->last, sizeof(o->last)))
                push(o, lines[i]);
        }
        pthread_mutex_unlock(&os.mtx);
        fast = masks_follow();          /* после надписи; время — раньше (covers_sync — вызовы MPP) */
        /* Проснуться сразу после смены секунды (срок прошёл — сразу новая надпись); маски с @ — между делом опрашивать
         * голову. Остаток сна — по часам после каждого опроса: вычитание MASK_MOVE_US увело бы надпись за секунду. */
        while (!os.stop) {
            gettimeofday(&tv, NULL);
            left = end - (tv.tv_sec * 1000000LL + tv.tv_usec);
            if (left <= 0)
                break;
            if (left > 1005000) {       /* часы перевели назад: срок — не дальше секунды от «сейчас» */
                end -= left - 1005000;
                left = 1005000;
            }
            if (!fast) {
                usleep(left);
                break;
            }
            /* маски с @: до следующего опроса, но начало хода будит сразу (ptz_wait) — запас без ожидания опроса */
            if (!ptz_wait(&mseq, left < MASK_MOVE_US ? left : MASK_MOVE_US) && left <= MASK_MOVE_US)
                break;
            fast = masks_follow();
        }
    }
    return NULL;
}

/* Объект для /tmp/vrec.json: настройки основного — on, items, text, time_fmt, pos, gun — те же
 * с gun_; regions — регионов надписей на всех каналах, boxes, boxes_gun — показано рамок (-1 — рамок на VI нет). */
void osd_json(FILE *f)
{
    static const char *const keys[2][5] = {
        { "on", "items", "text", "time_fmt", "pos" },
        { "gun_on", "gun_items", "gun_text", "gun_time_fmt", "gun_pos" },
    };
    struct json j;
    char items[64];
    int shown[2], pan = 0, tilt = 0, r = -1;

    if (os.kx || os.ky)                 /* mask_pos — по PTZ сейчас: опрос масок без @ раз в секунду отстал бы */
        r = ptz_now(&pan, &tilt);
    pthread_mutex_lock(&os.mtx);
    json_open(&j, f);
    json_obj(&j, NULL);
    for (int k = 0; k < 2; k++) {
        items_str(os.c[k].items, items, sizeof(items));
        json_int(&j, keys[k][0], os.c[k].on);
        json_str_kv(&j, keys[k][1], items);
        json_str_kv(&j, keys[k][2], os.c[k].text);
        json_str_kv(&j, keys[k][3], os.c[k].time_fmt);
        json_str_kv(&j, keys[k][4], pos_names[os.c[k].pos]);
        shown[k] = os.bx[k].on ? 0 : -1;
        for (int i = 0; os.bx[k].on && i < BOX_MAX; i++)
            shown[k] += os.bx[k].shown[i];
    }
    json_int(&j, "regions", os.ov[0].on + os.ov[1].on + os.ov[2].on + os.ov[3].on);
    json_int(&j, "boxes", shown[0]);
    json_int(&j, "boxes_gun", shown[1]);
    json_str_kv(&j, "mask", os.mk[0].str);
    json_str_kv(&j, "gun_mask", os.mk[1].str);
    if (os.shift_set) {                 /* маски main с @: сдвиг на шаг pan, tilt; положение головы (null — неизвестно) */
        json_arr(&j, "mask_shift");
        json_num(&j, NULL, os.kx, 6);
        json_num(&j, NULL, os.ky, 6);
        json_arr_end(&j);
    } else {                            /* vrec ещё запускается: [0, 0] сошёл бы за «маски не едут» (API, страница) */
        json_null(&j, "mask_shift");
    }
    if (r == 0 && !os.unknown) {        /* маски ещё ждут MASK_RECOVER — и здесь неизвестно, как на кадре */
        json_arr(&j, "mask_pos");
        json_int(&j, NULL, pan);
        json_int(&j, NULL, tilt);
        json_arr_end(&j);
    } else {
        json_null(&j, "mask_pos");
    }
    json_end(&j);
    pthread_mutex_unlock(&os.mtx);
}

int osd_start(const struct osd_cfg c[2])
{
    os.c[0] = c[0];
    os.c[1] = c[1];
    os.stop = 0;
    unlink(OSD_CMD);                    /* старая команда с прошлого запуска */
    if (pthread_create(&os.th, NULL, osd_thread, NULL)) {
        msg("osd: pthread_create failed, no OSD");
        os.c[0].on = os.c[1].on = 0;
        return -1;
    }
    os.th_on = 1;
    return 0;
}
void osd_stop(void)
{
    if (os.th_on) {
        os.stop = 1;
        pthread_join(os.th, NULL);
        os.th_on = 0;
    }
    for (int i = 0; i < OSD_MAX_CH; i++)
        osd_detach(i);
    osd_detach_vi(0);
    osd_detach_vi(1);
}
