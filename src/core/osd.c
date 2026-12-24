/*
 * OSD (ROADMAP_SD 5.28): дата, время, свой текст и состояние видео на картинке — наложение на канале кодера
 * (hal_overlay_*).
 *
 * Картинку накладывает кодер (VE) при кодировании кадра, CPU на кадр не тратится: раз в секунду поток OSD
 * рисует строки в буфер ARGB1555 и отдаёт его hal_overlay_update, кодер копирует буфер к себе (на V851SE —
 * updateOverlayParam). Регион свой на каждый канал (H.264 main и gun, JPEG фото): у каналов разный размер
 * кадра, шрифт под него и свои значения (разрешение, битрейт, файл).
 *
 * Что показывать — osd_items, список через запятую:
 *   time — дата и время (osd_time_fmt, strftime), text — osd_text, res — размер кадра, fps — кадров в секунду
 *   за последнюю секунду, kbps — битрейт за последнюю секунду, rec — запись: REC (пишется файл), WAIT (запись
 *   по событию, людей нет; или запись остановлена, раздел полон), NOREC (запись выключена), file — имя файла.
 * Строка 1 — time и text, строка 2 — остальное. Пустая строка не рисуется.
 *   boxes — рамки людей от NPU (npu.c) на каждом сенсоре: контуры на его VI (до BOX_MAX, hal_box_set).
 *   Где платформа умеет контуры (V851SE: ORL_RGN в VIPP), их рисует само железо в выходной кадр VI, поэтому
 *   рамки и в H.264, и на фото, и до GDC-зума кодера: рамка увеличивается вместе с картинкой, а поворот
 *   (mirror/flip) драйвер учитывает сам. Где не умеет (ST426), hal_box_set даёт -1 и рамки рисуются обычным
 *   наложением на канале кодера — тогда они не попадают на фото и не едут за зумом.
 *   Кадр NPU — весь кадр сенсора с тем же поворотом, доли кадра от NPU переводятся в точки кадра VI как есть.
 *   Нет людей — последние рамки держатся BOX_HOLD с (детекция на 3 прогонах в секунду мигает).
 *
 * Настройки свои у каждого сенсора: osd, osd_items, osd_text, osd_time_fmt, osd_pos — основной, те же с gun_ — gun
 * (у gun свои канал H.264 и фото, рамки на его VI). Маски тоже свои: mask, gun_mask.
 * На ходу: строки key=value (те же ключи, маски тоже) в /tmp/vrec.osd — поток читает файл раз в секунду, применяет
 * и удаляет (так делает HTTP API). Регионы сенсора, у которого что-то поменялось, пересоздаются под новый размер.
 * Отладка: boxes_test=x0,y0,x1,y1 (доли кадра) — рамка на 5 с, без NPU.
 *
 * Размер и позиция региона кратны 16 (align16, floor16) — требование платформ, см. hal_overlay.h.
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

#include "core/ipcam.h"
#include "hal/hal_overlay.h"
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

#define MASK_REG 48                     /* прямоугольников маски на канал (предел платформы) */

struct ovl {
    int known, on;                      /* known — канал есть (osd_attach), on — регион создан */
    int hd;                             /* дескриптор наложения от hal_overlay_create; -1 — нет */
    int ch, src, w, h;                  /* src — конвейер (vrec_osd_info), w x h — кадр */
    int x, y, bw, bh, nch;              /* регион и сколько символов помещается в строку */
    const struct osd_font *f;
    uint16_t *buf;
    char last[OSD_LINES][OSD_LINE_MAX]; /* нарисованные строки: не трогать регион без изменений */
    int zoomed;                         /* канал с GDC-зумом основного сенсора: маски — через кроп */
    int ncov;                           /* сколько прямоугольников маски стоит сейчас */
    int cx[MASK_REG], cy[MASK_REG], cw[MASK_REG], chh[MASK_REG];  /* где они (пиксели кадра канала) */
    int cdirty;                         /* маска не поставлена: masks_follow повторит */
    int cfail;                          /* неудачных covers_sync подряд: в лог — первая; после MASK_FAST_TRIES —
                                         * повтор раз в секунду, а не каждые MASK_MOVE_US */
    double ctry_t;                      /* последний covers_sync */
};

#define MASK_MAX 4                      /* фигур на конвейер */
#define SHAPE_PTS 8                     /* вершин многоугольника */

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

#define BOX_MAX 8                       /* рамок на конвейер: больше драйверы не берут, да и сцены такой нет */
#define BOX_HOLD 1.0                    /* с: держать рамки без новых детекций */

struct boxes {
    int on, src, vipp, w, h;            /* on — рамки заведены на VI; src — конвейер (0 main, 1 gun) */
    int hw;                             /* платформа умеет контуры (hal_box_set); 0 — рисуем наложением */
    int n;                              /* сейчас показано рамок; x, y, bw, bh — где (точки кадра VI) */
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
    int top = OSD_PAD;

    for (int i = 0; i < o->bw * o->bh; i++)
        o->buf[i] = PX_CLEAR;
    for (int l = 0; l < OSD_LINES && top + o->f->h + OSD_PAD <= o->bh; l++) {
        draw_line(o, lines[l], top, os.c[o->src].pos & 1);
        top += o->f->h + OSD_GAP;
    }
    if (hal_overlay_update(o->hd, o->buf, o->bw, o->bh)) {
        msg("osd: venc %d: hal_overlay_update failed", o->ch);
        return -1;
    }
    memcpy(o->last, lines, sizeof(o->last));
    return 0;
}

static void unbuild(struct ovl *o)
{
    if (!o->on)
        return;
    hal_overlay_destroy(o->hd);
    o->hd = -1;
    free(o->buf);
    o->buf = NULL;
    o->on = 0;
}

/* Создать регион под строки lines (уже посчитаны без os.mtx). Под os.mtx. */
static int build(struct ovl *o, char lines[OSD_LINES][OSD_LINE_MAX])
{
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

    o->hd = hal_overlay_create(HAL_OVL_VENC, o->ch, o->x, o->y, o->bw, o->bh);
    if (o->hd < 0) {
        msg("osd: venc %d: hal_overlay_create(%dx%d at %d,%d) failed", o->ch, o->bw, o->bh, o->x, o->y);
        goto fail;
    }
    /* Картинку класть сразу после заведения: пустой регион платформа может не рисовать вовсе
     * (у MPP Allwinner это mbDraw — attach без SetBitMap даёт пустое место, а не прозрачность). */
    if (push(o, lines)) {
        hal_overlay_destroy(o->hd);
        o->hd = -1;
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

/* Привести маски канала к маскам и кропу. Под os.mtx.
 *
 * Весь список уходит одним hal_mask_set: пул регионов, который был здесь раньше (создать,
 * спрятать лишние, переставить изменившиеся), — особенность MPP Allwinner, где каждый
 * прямоугольник отдельный COVER_RGN. У HAL это один вызов, поэтому пул выродился в сравнение
 * «список не изменился — не дёргать платформу». */
static void covers_sync(struct ovl *o)
{
    int r[MASK_REG + 1][4], n = mask_rects(o, r), bad = 0;
    int rects[MASK_REG * 4];
    int same = (n == o->ncov);

    for (int i = 0; i < n; i++) {
        int x = r[i][0], y = r[i][1], w = r[i][2] - r[i][0], h = r[i][3] - r[i][1];

        if (same && (x != o->cx[i] || y != o->cy[i] || w != o->cw[i] || h != o->chh[i]))
            same = 0;
        rects[i * 4] = x;
        rects[i * 4 + 1] = y;
        rects[i * 4 + 2] = w;
        rects[i * 4 + 3] = h;
    }
    if (same && !o->cdirty)
        return;                         /* ничего не поменялось: платформу не трогаем */

    if (hal_mask_set(o->ch, rects, n)) {
        bad = 1;                        /* часть маски не закрыта: повторить и при стоящей голове */
    } else {
        for (int i = 0; i < n; i++) {
            o->cx[i] = rects[i * 4];
            o->cy[i] = rects[i * 4 + 1];
            o->cw[i] = rects[i * 4 + 2];
            o->chh[i] = rects[i * 4 + 3];
        }
        o->ncov = n;
    }
    /* Неудача — повтор (masks_retry): первые MASK_FAST_TRIES — каждые MASK_MOVE_US, дальше раз в секунду; в лог —
     * первая неудача серии и восстановление. */
    o->cdirty = bad;
    o->ctry_t = now_sec();
    if (bad) {
        if (!o->cfail)
            msg("osd: venc %d: hal_mask_set(%d rects) failed (will retry)", o->ch, n);
        o->cfail++;
    } else if (o->cfail) {
        msg("osd: venc %d: mask in place after %d failed tries", o->ch, o->cfail);
        o->cfail = 0;
    }
}

static void covers_unbuild(struct ovl *o)
{
    if (o->ncov)
        hal_mask_set(o->ch, NULL, 0);   /* n == 0 — снять все */
    o->ncov = 0;
}

static void covers_report(const struct ovl *o)
{
    int n = o->ncov;                    /* поставленные прямоугольники: пряток больше нет, список атомарный */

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

/* Маска не поставлена (платформа отказала) — повторить, на любом сенсоре и без @. 1 — такой канал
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
    o->hd = -1;                         /* 0 — годный дескриптор, пустым он быть не может */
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

/* До удаления канала кодера: иначе у платформы остаётся привязка наложения к несуществующему каналу. */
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

/* Канал ch завис (кодер JPEG держит кадр, photo.c): забыть его, ничего на платформе не вызывая (hal_overlay_forget) —
 * вызов мог бы ждать кодер под os.mtx и остановить OSD всех каналов. Регион живёт до выхода процесса. */
void osd_forget(int ch)
{
    if (ch < 0 || ch >= OSD_MAX_CH)
        return;
    pthread_mutex_lock(&os.mtx);
    if (os.ov[ch].hd >= 0)
        hal_overlay_forget(os.ov[ch].hd);   /* платформу не зовём: только отпускаем дескриптор */
    os.ov[ch].hd = -1;
    free(os.ov[ch].buf);
    os.ov[ch].buf = NULL;
    os.ov[ch].on = 0;
    os.ov[ch].ncov = 0;
    os.ov[ch].known = 0;
    pthread_mutex_unlock(&os.mtx);
}

/* ---------- рамки людей: контуры на VI каждого сенсора ---------- */

/* Толщина линии. V851SE: драйвер рисует 2 * (thick + 1) пикселя, то есть 1 -> 4 px, 2 -> 6 px; на кадре ниже
 * 1000 строк четырёх пикселей довольно. Платформы без контурного примитива рисуют ровно столько пикселей,
 * сколько просили, поэтому тонкая рамка на большом кадре не теряется. */
static int box_thick(int h) { return h >= 1000 ? 2 : 1; }

/* Завести рамки на VI vipp (virchn 0) конвейера src, кадр w x h. Зовётся после включения виртуального канала VI.
 *
 * hal_box_set здесь нужен только чтобы узнать, умеет ли платформа контуры: пустой список (n == 0) ничего не
 * рисует, но платформа, у которой примитива нет, сразу вернёт -1. Ответ запоминаем в b->hw: платформа своего
 * мнения по ходу не меняет, спрашивать её на каждом прогоне NPU незачем.
 *
 * -1 от hal_box_set — не ошибка заведения: рамки тогда рисует общий код обычным наложением (как маски на
 * платформах без COVER_RGN), поэтому возвращаем 0 и в обоих случаях. */
int osd_attach_vi(int src, int vipp, int w, int h)
{
    struct boxes *b;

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
    b->hw = hal_box_set(HAL_OVL_VI, vipp, NULL, 0, box_thick(h)) == 0;
    b->on = 1;
    pthread_mutex_unlock(&os.mtx);
    msg("osd: boxes: vipp %d %dx%d, up to %d boxes, %s", vipp, w, h, BOX_MAX,
        b->hw ? "drawn by hardware" : "no contour primitive, overlay fallback");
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
        if (b->hw)
            hal_box_set(HAL_OVL_VI, b->vipp, NULL, 0, box_thick(b->h));
        b->on = 0;
    }
    pthread_mutex_unlock(&os.mtx);
}

/* Показать n рамок (доли кадра x0, y0, x1, y1), остальные снять. Под os.mtx.
 *
 * Весь список уходит одним hal_box_set — как и маски. Пересчёт долей в точки остаётся здесь: NPU отдаёт доли
 * своего кадра, а кадр VI может быть другого размера, и округление до чётных координат — требование железа
 * (нечётная координата в YUV420 попадает между точками цветности).
 *
 * Если прошлый список совпадает с новым, платформу не трогаем: NPU зовёт нас на каждом прогоне, а рамки
 * стоящего человека не меняются. */
static void boxes_apply(struct boxes *b, const float (*r)[4], int n)
{
    int rects[BOX_MAX * 4];
    int thick = box_thick(b->h), min = 4 * (thick + 1);
    int same = (n == b->n);

    for (int i = 0; i < n; i++) {
        int x = (int)(r[i][0] * b->w) & ~1;
        int y = (int)(r[i][1] * b->h) & ~1;
        int w = ((int)(r[i][2] * b->w) - x) & ~1;
        int h = ((int)(r[i][3] * b->h) - y) & ~1;

        if (w < min)                    /* рамка тоньше собственной линии не видна */
            w = min;
        if (h < min)
            h = min;
        if (x + w > b->w)               /* край кадра: двигаем, а не режем, иначе рамка станет уголком */
            x = (b->w - w) & ~1;
        if (y + h > b->h)
            y = (b->h - h) & ~1;
        if (same && (x != b->x[i] || y != b->y[i] || w != b->bw[i] || h != b->bh[i]))
            same = 0;
        rects[i * 4] = x;
        rects[i * 4 + 1] = y;
        rects[i * 4 + 2] = w;
        rects[i * 4 + 3] = h;
    }
    if (same)
        return;

    if (b->hw && hal_box_set(HAL_OVL_VI, b->vipp, rects, n, thick))
        return;                         /* не приняла: список в b не трогаем, следующий прогон повторит */
    for (int i = 0; i < n; i++) {
        b->x[i] = rects[i * 4];
        b->y[i] = rects[i * 4 + 1];
        b->bw[i] = rects[i * 4 + 2];
        b->bh[i] = rects[i * 4 + 3];
    }
    b->n = n;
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
        fast = masks_follow();          /* после надписи; время — раньше (covers_sync идёт в платформу) */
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
        shown[k] = os.bx[k].on ? os.bx[k].n : -1;   /* -1 — рамки на этом конвейере не заведены */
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
