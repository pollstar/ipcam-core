/*
 * photo.c — поток фото: JPEG на карту по таймеру, команде (SIGHUP, /tmp/vrec.photo) и событию (люди, зоны);
 * миниатюры записей и фото; снимки по HTTP (/tmp/vrec.snap) без карты — ими же делаются миниатюры пресетов PTZ.
 * Сам кадр в JPEG отдаёт HAL (hal_snap_get).
 */
#define LOG_TAG "vrec"
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "core/core.h"
#include "hal/hal_video.h"

/* Фото: для /tmp/vrec.json, под g_smtx. */
static struct {
    unsigned long count, errors;
    char last[300], error[160];
} ph;

/* Снимки по HTTP: для /tmp/vrec.json, под g_smtx. */
static struct {
    unsigned long count, cached, errors;
    int ms;                             /* сколько шёл последний снимок */
    char error[160];
} snp;

void photo_json(FILE *f)                /* объект "photo" для /tmp/vrec.json; вызывается под g_smtx */
{
    struct json j;

    json_open(&j, f);
    json_obj(&j, NULL);
    json_uint(&j, "count", ph.count);
    json_uint(&j, "errors", ph.errors);
    json_int(&j, "interval", cfg.photo_interval);
    json_str_kv(&j, "last", ph.last);
    json_str_kv(&j, "error", ph.error);
    json_end(&j);
}

void snap_json(FILE *f)                 /* объект "snap" для /tmp/vrec.json; вызывается под g_smtx */
{
    struct json j;

    json_open(&j, f);
    json_obj(&j, NULL);
    json_uint(&j, "count", snp.count);
    json_uint(&j, "cached", snp.cached);
    json_uint(&j, "errors", snp.errors);
    json_int(&j, "ms", snp.ms);
    json_str_kv(&j, "error", snp.error);
    json_end(&j);
}

#define PHOTO_CMD "/tmp/vrec.photo"
#define PHOTO_RESULT "/tmp/vrec.photo.json"

volatile sig_atomic_t g_photo_cmd;
static volatile int g_person_photo;     /* npu.c: появились люди — снять фото (photo_thread), бит — конвейер */
static volatile int g_zone_photo;       /* zones.c: началось событие зоны — снять фото, бит — конвейер */
#define EVENT_PHOTO_GAP 10              /* с между фото по событию */

void vrec_person_event(int src)
{
#if FEAT_NPU && FEAT_GUN
    int on = src ? cfg.gun_npu_photo : cfg.npu_photo;
#elif FEAT_NPU
    int on = cfg.npu_photo;
#else
    int on = 0;
#endif

    if (on)
        __sync_fetch_and_or(&g_person_photo, 1 << (src ? 1 : 0));
}

void vrec_zone_photo(int src)
{
    __sync_fetch_and_or(&g_zone_photo, 1 << (src ? 1 : 0));
}

static pthread_mutex_t g_pmtx = PTHREAD_MUTEX_INITIALIZER;  /* снимок против остановки конвейера (gun) */
static pthread_t photo_th;
static int photo_th_on;

/* ---------- миниатюры ----------
 * Отдельный снимок шириной от THUMB_W в файл <раздел>/thumb/photo/ГГГГММДД/<имя фото> или
 * <раздел>/thumb/video/ГГГГММДД/<имя сегмента>.jpg — список записей на странице показывает их вместо полных файлов.
 * Для сегмента кадр снимается в момент открытия файла. Удаляет их store.c вместе с записью. */
#define THUMB_W 320
#define THUMB_Q 70

static const char *path_base(const char *p)
{
    const char *b = strrchr(p, '/');

    return b ? b + 1 : p;
}

/* <thumb_dir>/video/<день — первые 8 цифр имени>/<имя сегмента без расширения>.jpg */
static void video_thumb_path(const char *video, char *out, size_t len)
{
    const char *b = path_base(video), *dot = strrchr(b, '.');

    snprintf(out, len, "%s/video/%.8s/%.*s.jpg", thumb_dir, b, (int)(dot ? dot - b : (long)strlen(b)), b);
}

/* Миниатюра ta → tb: другой день — другой каталог. */
static void thumb_move(const char *ta, const char *tb)
{
    char dir[300], *sl;

    snprintf(dir, sizeof(dir), "%s", tb);
    if ((sl = strrchr(dir, '/'))) {
        *sl = '\0';
        mkdir_p(dir);
    }
    rename(ta, tb);                                 /* миниатюры может и не быть (thumbs выключены, ошибка) */
    parent_rmdir(ta);                               /* каталог дня 1970 опустел — убрать */
}

/* Миниатюра сегмента from — к сегменту to (переименован, когда выставились часы). */
static void video_thumb_move(const char *from, const char *to)
{
    char ta[300], tb[300];

    video_thumb_path(from, ta, sizeof(ta));
    video_thumb_path(to, tb, sizeof(tb));
    thumb_move(ta, tb);
}

/* Снимок в файл через .new: читатель не увидит половину. sn (может быть NULL) — что получилось. */
struct snap_out {
    int w, h;
    unsigned bytes;
};

static int shot_save(struct pipe *p, int width, int quality, const char *path, struct snap_out *sn, char *err,
                     size_t elen)
{
    struct hal_snap s;
    char tmp[310];
    FILE *f;
    int e = 0;

    if (!pipe_running(p)) {
        snprintf(err, elen, "%s: pipeline is not running", pipe_name(p));
        return -1;
    }
    if (hal_snap_get(p, width, quality, &s)) {
        snprintf(err, elen, "%s: no JPEG from encoder", pipe_name(p));
        return -1;
    }
    snprintf(tmp, sizeof(tmp), "%s.new", path);
    errno = 0;
    f = fopen(tmp, "wb");
    if (f && fwrite(s.data, 1, s.len, f) != s.len)
        e = errno ? errno : EIO;
    if (sn) {
        sn->w = s.w;
        sn->h = s.h;
        sn->bytes = s.len;
    }
    hal_snap_release(p, &s);                        /* до закрытия файла: кодер ждать карту не должен */
    if (!f)
        e = errno ? errno : EIO;
    else if (fclose(f) && !e)
        e = errno ? errno : EIO;
    if (!e && rename(tmp, path))
        e = errno;
    if (e) {
        snprintf(err, elen, "write %s: %s", path, strerror(e));
        unlink(tmp);
        errno = e;
        return -1;
    }
    errno = 0;
    return 0;
}

static int thumb_take(struct pipe *p, const char *path, char *err, size_t elen)
{
    char dir[300];
    const char *sl = strrchr(path, '/');

    snprintf(dir, sizeof(dir), "%.*s", sl ? (int)(sl - path) : 0, path);
    if (dir[0] && mkdir_p(dir)) {
        snprintf(err, elen, "mkdir %s: %s", dir, strerror(errno));
        return -1;
    }
    return shot_save(p, THUMB_W, THUMB_Q, path, NULL, err, elen);
}

/* Миниатюра сегмента video. */
static int video_thumb(struct pipe *p, const char *video, char *err, size_t elen)
{
    char path[300];

    if (store_full()) {
        snprintf(err, elen, "recordings partition full");
        return -1;
    }
    video_thumb_path(video, path, sizeof(path));
    return thumb_take(p, path, err, elen);
}

/* Имя фото по времени t: день и <photo_dir>/<день>/ччммсс<suffix>[_N].jpg, N — если такой файл уже есть. Каталог дня
 * создаётся здесь; -1 и errno — не создался. */
static int photo_path(const char *suffix, time_t t, char *day, size_t dlen, char *path, size_t plen)
{
    char ts[12];
    struct tm tm;
    int n;

    localtime_r(&t, &tm);
    snprintf(day, dlen, "%04d%02d%02d", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
    snprintf(ts, sizeof(ts), "%02d%02d%02d", tm.tm_hour, tm.tm_min, tm.tm_sec);
    snprintf(path, plen, "%s/%s", photo_dir, day);
    if (mkdir_p(path))
        return -1;
    snprintf(path, plen, "%s/%s/%s%s.jpg", photo_dir, day, ts, suffix);
    for (n = 2; n < 100 && access(path, F_OK) == 0; n++)
        snprintf(path, plen, "%s/%s/%s%s_%d.jpg", photo_dir, day, ts, suffix, n);
    return 0;
}

/* Фото, снятые до установки часов (имена 1970): когда часы встанут, photo_nosync_fix даст им настоящее время, как
 * record.c — сегментам. Только поток фото. Без сети часы не встанут никогда — список ограничен, лишние остаются в 1970. */
#define NOSYNC_MAX 256
static struct {
    char name[32];                      /* <день>/<файл> */
    const char *suffix;
    double t;                           /* now_sec() снимка */
} nosync[NOSYNC_MAX];
static int nosync_n;

static void photo_nosync_add(const struct pipe *p, const char *day, const char *path, double t)
{
    if (nosync_n == NOSYNC_MAX) {
        msg("photo: clock is not set, over %d photos: %s and later keep 1970 names", NOSYNC_MAX, path);
        nosync_n++;                     /* сказать один раз */
    }
    if (nosync_n > NOSYNC_MAX)
        return;
    snprintf(nosync[nosync_n].name, sizeof(nosync[0].name), "%s/%s", day, path_base(path));
    nosync[nosync_n].suffix = p->suffix;
    nosync[nosync_n++].t = t;
}

static void photo_nosync_fix(void)
{
    char from[300], to[300], ta[300], tb[300], day[12];
    int n = nosync_n < NOSYNC_MAX ? nosync_n : NOSYNC_MAX;

    for (int i = 0; i < n; i++) {
        time_t t = time(NULL) - (time_t)(now_sec() - nosync[i].t + 0.5);

        snprintf(from, sizeof(from), "%s/%s", photo_dir, nosync[i].name);
        if (access(from, F_OK))                     /* уже удалено: место или руками */
            continue;
        if (photo_path(nosync[i].suffix, t, day, sizeof(day), to, sizeof(to)) || access(to, F_OK) == 0 ||
            rename(from, to)) {
            msg("photo: %s not renamed to %s: %s", from, to, strerror(errno));
            continue;
        }
        msg("photo %s renamed to %s (clock set)", from, to);
        snprintf(ta, sizeof(ta), "%s/photo/%s", thumb_dir, nosync[i].name);
        snprintf(tb, sizeof(tb), "%s/photo/%s/%s", thumb_dir, day, path_base(to));
        thumb_move(ta, tb);
        parent_rmdir(from);
        store_photo_renamed(from, to);
#if FEAT_MOTION
        zones_photo_renamed(from, to);
#endif
        pthread_mutex_lock(&g_smtx);
        if (!strcmp(ph.last, from))
            snprintf(ph.last, sizeof(ph.last), "%s", to);
        pthread_mutex_unlock(&g_smtx);
    }
    nosync_n = 0;
    status_write(NULL);
}

/* Фото с конвейера p в <photo_dir>/ГГГГММДД/ччммсс<suffix>.jpg и миниатюра к нему. */
static int photo_take(struct pipe *p, char *path, size_t plen, char *err, size_t elen)
{
    char day[12], tpath[300], terr[160];
    double t0 = now_sec();
    struct snap_out sn;
    time_t t = time(NULL);
    int synced = t > CLOCK_SANE;                    /* по тому же t, что в имени: часы могут встать сейчас */

    path[0] = '\0';
    if (!cfg.rec) {
        snprintf(err, elen, "photos need record=1 (they go to the recordings partition)");
        return -1;
    }
    if (store_full()) {
        snprintf(err, elen, "recordings partition full");
        return -1;
    }
    if (photo_path(p->suffix, t, day, sizeof(day), path, plen)) {
        snprintf(err, elen, "mkdir %s: %s", path, strerror(errno));
        store_kick(errno == ENOSPC);
        path[0] = '\0';
        return -1;
    }
    errno = 0;
    if (shot_save(p, 0, cfg.photo_quality, path, &sn, err, elen)) {
        if (errno)                                  /* не записалось; без errno — не дал кадра кодер */
            store_kick(errno == ENOSPC);
        path[0] = '\0';
        return -1;
    }
    snprintf(tpath, sizeof(tpath), "%s/photo/%s/%s", thumb_dir, day, path_base(path));
    if (thumb_take(p, tpath, terr, sizeof(terr)))   /* без миниатюры страница покажет само фото */
        msg("photo: thumbnail: %s", terr);
    if (!synced)
        photo_nosync_add(p, day, path, t0);
    msg("photo %s: %dx%d, %u KiB, %.0f ms", path, sn.w, sn.h, sn.bytes / 1024, (now_sec() - t0) * 1000);
    return 0;
}

/* Миниатюры сегментов: поток кодера открыл файл — запрос в photo_thread (снимок там идёт ~0.1–0.3 с). */
static pthread_mutex_t g_tmtx = PTHREAD_MUTEX_INITIALIZER;
static char thumb_cur[2][300], thumb_to[2][300];   /* под g_tmtx: сегмент, чья миниатюра снимается, и его новое имя */
/* Под g_tmtx: очередь запросов по конвейерам, "" — пусто. Два места: когда часы выставились, поток кодера за один
 * кадр закрывает сегмент 1970 (его запрос переименовывается) и открывает следующий — оба должны дождаться потока фото. */
#define THUMB_REQS 2
static char thumb_req[2][THUMB_REQS][300];
static volatile int g_thumb_want;

void video_thumb_request(const struct pipe *p, const char *video)
{
    char (*q)[300] = thumb_req[p->id ? 1 : 0];
    int k;

    pthread_mutex_lock(&g_tmtx);
    for (k = 0; k < THUMB_REQS && q[k][0]; k++)
        ;
    if (k == THUMB_REQS) {                             /* поток фото не успевает: теряется самый старый запрос */
        memmove(q[0], q[1], (THUMB_REQS - 1) * sizeof(q[0]));
        k = THUMB_REQS - 1;
    }
    snprintf(q[k], sizeof(q[0]), "%s", video);
    g_thumb_want = 1;
    pthread_mutex_unlock(&g_tmtx);
}

/* record.c: сегмент from переименован в to (часы выставлены). Миниатюра уже есть — переименовать; ещё в очереди —
 * поправить имя в запросе; снимается сейчас — переименует video_thumbs, когда закончит. */
void video_thumb_renamed(const struct pipe *p, const char *from, const char *to)
{
    int i = p->id ? 1 : 0, k;

    pthread_mutex_lock(&g_tmtx);
    for (k = 0; k < THUMB_REQS && strcmp(thumb_req[i][k], from); k++)
        ;
    if (k < THUMB_REQS) {
        snprintf(thumb_req[i][k], sizeof(thumb_req[0][0]), "%s", to);
    } else if (!strcmp(thumb_cur[i], from)) {
        snprintf(thumb_to[i], sizeof(thumb_to[0]), "%s", to);
    } else {
        video_thumb_move(from, to);
    }
    pthread_mutex_unlock(&g_tmtx);
}

static void video_thumbs(void)
{
    char video[300], e[160];

    g_thumb_want = 0;                               /* запрос, пришедший позже, выставит снова */
    for (int i = 0; i < npipes && i < 2; i++) {
        for (;;) {
            pthread_mutex_lock(&g_tmtx);            /* первый в очереди — в работу */
            snprintf(video, sizeof(video), "%s", thumb_req[i][0]);
            memmove(thumb_req[i][0], thumb_req[i][1], (THUMB_REQS - 1) * sizeof(thumb_req[0][0]));
            thumb_req[i][THUMB_REQS - 1][0] = '\0';
            snprintf(thumb_cur[i], sizeof(thumb_cur[0]), "%s", video);
            pthread_mutex_unlock(&g_tmtx);
            if (!video[0])
                break;
            pthread_mutex_lock(&g_pmtx);
            if (video_thumb(&pipes[i], video, e, sizeof(e)))
                msg("thumb %s: %s", path_base(video), e);
            pthread_mutex_unlock(&g_pmtx);
            pthread_mutex_lock(&g_tmtx);
            if (thumb_to[i][0])                     /* сегмент переименован, пока снималась миниатюра */
                video_thumb_move(video, thumb_to[i]);
            thumb_cur[i][0] = thumb_to[i][0] = '\0';
            pthread_mutex_unlock(&g_tmtx);
        }
    }
}

/* Снимки с конвейеров из mask (бит 0 — основной, 1 — gun). files — JSON-массив путей. Возвращает число снимков. */
static int photo_shoot(int mask, int quiet_missing, char *files, size_t flen, char *err, size_t elen)
{
    char path[300], e[160];
    struct json j;
    FILE *ff = fmemopen(files, flen, "w");      /* массив путей — в строку: она идёт и в ответ, и в лог */
    int ok = 0;

    files[0] = '\0';
    if (ff) {
        json_open(&j, ff);
        json_arr(&j, NULL);
    }
    err[0] = '\0';
    for (int i = 0; i < npipes; i++) {
        if (!(mask & (1 << i)))
            continue;
        pthread_mutex_lock(&g_pmtx);
        if (quiet_missing && !pipe_running(&pipes[i])) {
            pthread_mutex_unlock(&g_pmtx);
            continue;
        }
        if (photo_take(&pipes[i], path, sizeof(path), e, sizeof(e)) == 0) {
            pthread_mutex_unlock(&g_pmtx);
            store_photo_saved(path);
            if (ff)
                json_str_kv(&j, NULL, path);
            ok++;
            pthread_mutex_lock(&g_smtx);
            ph.count++;
            snprintf(ph.last, sizeof(ph.last), "%s", path);
            pthread_mutex_unlock(&g_smtx);
        } else {
            pthread_mutex_unlock(&g_pmtx);
            msg("photo %s: %s", pipe_name(&pipes[i]), e);
            snprintf(err + strlen(err), elen - strlen(err), "%s%s: %s", err[0] ? "; " : "", pipe_name(&pipes[i]), e);
            pthread_mutex_lock(&g_smtx);
            ph.errors++;
            snprintf(ph.error, sizeof(ph.error), "%s: %s", pipe_name(&pipes[i]), e);
            pthread_mutex_unlock(&g_smtx);
        }
    }
    if (ff)
        json_arr_end(&j);
    if (!ff || (ferror(ff) | fclose(ff)))       /* не поместилось: пустой массив лучше обрезанного */
        snprintf(files, flen, "[]");
    return ok;
}

/* Команда из /tmp/vrec.photo: "<id> main|gun|all". Ответ — /tmp/vrec.photo.json с тем же id. */
static void photo_command(void)
{
    char line[64] = "", id[32] = "", src[16] = "", files[700], err[400];
    int mask = 0, ok;
    FILE *f;

    g_photo_cmd = 0;
    if ((f = fopen(PHOTO_CMD, "r"))) {
        if (!fgets(line, sizeof(line), f))
            line[0] = '\0';
        fclose(f);
    }
    if (sscanf(line, "%31[A-Za-z0-9_.-] %15s", id, src) != 2) {
        msg("photo: bad command '%.*s' in %s, need \"<id> main|gun|all\"", (int)strcspn(line, "\n"), line, PHOTO_CMD);
        return;
    }
    if (!strcmp(src, "main"))
        mask = 1;
    else if (!strcmp(src, "gun"))
        mask = 2;
    else if (!strcmp(src, "all"))
        mask = npipes < 2 ? 1 : 3;                  /* gun выключен — all это основной */
    if (mask & 2 && npipes < 2) {
        snprintf(err, sizeof(err), "gun is off (gun=0)");
        ok = 0;
        snprintf(files, sizeof(files), "[]");
    } else if (!mask) {
        snprintf(err, sizeof(err), "source must be main, gun or all");
        ok = 0;
        snprintf(files, sizeof(files), "[]");
    } else {
        ok = photo_shoot(mask, 0, files, sizeof(files), err, sizeof(err));
    }
    if ((f = fopen(PHOTO_RESULT ".tmp", "w"))) {
        struct json j;

        json_open(&j, f);
        json_obj(&j, NULL);
        json_str_kv(&j, "id", id);
        json_bool(&j, "ok", ok);
        fputs(files, json_raw(&j, "files"));        /* готовый массив путей из photo_shoot: он же идёт в лог */
        json_str_kv(&j, "error", err);
        json_end(&j);
        fputc('\n', f);
        if (file_commit(f, PHOTO_RESULT ".tmp", PHOTO_RESULT))
            f = NULL;
    }
    if (!f)                                         /* иначе API молча ждёт 10 с, а в логе — успешное фото */
        msg("photo: cannot write reply %s (through .tmp): %s", PHOTO_RESULT, strerror(errno));
    status_write(NULL);
}

/* ---------- снимок по HTTP ----------
 * Запрос — файл SNAP_REQ (основной сенсор) или SNAP_REQ "_gun": строка "<id> [ширина [макс. возраст, мс]]".
 * Ответ — JPEG в <запрос>.jpg и затем <запрос>.json с тем же id ("ok", "file", "w", "h", "bytes", "age_ms",
 * "ms", "error"); файл запроса удаляется. Так делает GET /cgi-bin/api/snap и mjpeg. На карту ничего не пишется,
 * record=1 не нужен. Кадр кодируется не чаще раза в SNAP_AGE_DEF мс на сенсор (в запросе можно меньше, до
 * SNAP_AGE_MIN — для MJPEG): более частый запрос с той же шириной получает прошлый кадр. Поток фото смотрит
 * запросы раз в 50 мс. */
#define SNAP_REQ "/tmp/vrec.snap"
#define SNAP_AGE_DEF 1000
#define SNAP_AGE_MIN 150
#define SNAP_W_MIN 160

static void snap_poll(void)
{
    static const char *const req[2] = { SNAP_REQ, SNAP_REQ "_gun" };
    static struct {
        double t;                       /* когда снят кадр в <запрос>.jpg, 0 — нет */
        int width, w, h;
        unsigned bytes;
    } last[2];
    static double err_log, wr_log;

    for (int i = 0; i < 2; i++) {
        char line[64] = "", id[32] = "", file[40], tmp[48], path[40], err[200] = "";
        int width = 0, age = SNAP_AGE_DEF, ok = 0, cached = 0, ms = 0;
        struct snap_out sn;
        double t0;
        FILE *f;
        struct json j;

        if (!(f = fopen(req[i], "r")))
            continue;
        if (!fgets(line, sizeof(line), f))
            line[0] = '\0';
        fclose(f);
        unlink(req[i]);
        snprintf(file, sizeof(file), "%s.jpg", req[i]);
        if (sscanf(line, "%31[A-Za-z0-9_.-] %d %d", id, &width, &age) < 1) {
            id[0] = '\0';                           /* ответ с ошибкой и пустым id, а не молчание */
            snprintf(err, sizeof(err), "bad request, need \"<id> [width [max age, ms]]\"");
            if (msg_due(&err_log, 10))
                msg("snap: bad request '%.*s' in %s", (int)strcspn(line, "\n"), line, req[i]);
        } else if (i >= npipes) {
            snprintf(err, sizeof(err), "gun is off (gun=0)");
        } else {
            struct pipe *p = &pipes[i];

            width = width <= 0 || width >= p->width ? 0 : (width < SNAP_W_MIN ? SNAP_W_MIN : width) / 16 * 16;
            if (age < SNAP_AGE_MIN)
                age = SNAP_AGE_MIN;
            t0 = now_sec();
            if (last[i].t && last[i].width == width && (t0 - last[i].t) * 1000 < age && access(file, R_OK) == 0) {
                ok = cached = 1;
            } else {
                memset(&sn, 0, sizeof(sn));
                pthread_mutex_lock(&g_pmtx);
                ok = shot_save(p, width, cfg.photo_quality, file, &sn, err, sizeof(err)) == 0;
                pthread_mutex_unlock(&g_pmtx);
                ms = (int)((now_sec() - t0) * 1000);
                if (ok) {
                    last[i].t = t0;
                    last[i].width = width;
                    last[i].w = sn.w;
                    last[i].h = sn.h;
                    last[i].bytes = sn.bytes;
                } else if (msg_due(&err_log, 10)) {         /* MJPEG спрашивает до 5 раз в секунду */
                    msg("snap %s: %s", pipe_name(p), err);
                }
            }
        }
        pthread_mutex_lock(&g_smtx);
        if (cached) {
            snp.cached++;
        } else if (ok) {
            snp.count++;
            snp.ms = ms;
        } else {
            snp.errors++;
            snprintf(snp.error, sizeof(snp.error), "%s", err);
        }
        pthread_mutex_unlock(&g_smtx);
        snprintf(path, sizeof(path), "%s.json", req[i]);
        snprintf(tmp, sizeof(tmp), "%s.json.tmp", req[i]);
        if ((f = fopen(tmp, "w"))) {
            json_open(&j, f);
            json_obj(&j, NULL);
            json_str_kv(&j, "id", id);
            json_bool(&j, "ok", ok);
            json_str_kv(&j, "file", ok ? file : "");
            json_int(&j, "w", ok ? last[i].w : 0);
            json_int(&j, "h", ok ? last[i].h : 0);
            json_uint(&j, "bytes", ok ? last[i].bytes : 0);
            json_int(&j, "age_ms", ok ? (int)((now_sec() - last[i].t) * 1000) : 0);
            json_int(&j, "ms", ms);
            json_str_kv(&j, "error", err);
            json_end(&j);
            fputc('\n', f);
            if (file_commit(f, tmp, path))
                f = NULL;
        }
        if (!f && msg_due(&wr_log, 10))             /* иначе API молча ждёт 4 с; MJPEG просит до 5 раз в секунду */
            msg("snap: cannot write reply %s (through .tmp): %s", path, strerror(errno));
    }
}

#if FEAT_GUN
#define TIMER_MASK (1 | (cfg.photo_gun ? 2 : 0))
#else
#define TIMER_MASK 1
#endif

/* Поток фото: команды (SIGHUP) и таймер photo_interval. Снимок идёт ~0.1–0.3 с — потоки кодера H.264 не ждут. */
static void *photo_thread(void *arg)
{
    double next = cfg.photo_interval ? now_sec() + cfg.photo_interval : 0, last_person[2] = { 0, 0 }, last_zone[2] = { 0, 0 };
    char files[700], err[400];

    (void)arg;
    while (!g_stop) {
        snap_poll();
        if (nosync_n && clock_set())
            photo_nosync_fix();
        if (g_photo_cmd)
            photo_command();
        if (g_thumb_want)
            video_thumbs();
        if (g_person_photo) {
            int want = __sync_fetch_and_and(&g_person_photo, 0), mask = 0;

            for (int i = 0; i < 2; i++)     /* у каждого сенсора свой интервал */
                if (want & (1 << i) && now_sec() - last_person[i] >= EVENT_PHOTO_GAP)
                    mask |= 1 << i;
            if (mask && cfg.rec && !store_full()) {
                int n = photo_shoot(mask, 1, files, sizeof(files), err, sizeof(err));
                int gun_ok = n && strstr(files, "_gun.") != NULL;

                /* Пауза до следующего фото — только у сенсора, с которого фото снято: неудача (мало памяти)
                 * не должна оставить без фото следующее появление. */
                if (n - gun_ok > 0)
                    last_person[0] = now_sec();
                if (gun_ok)
                    last_person[1] = now_sec();
                if (n)
                    msg("person%s: photo %s", mask == 2 ? " (gun)" : "", files);
                status_write(NULL);
            }
        }
        if (g_zone_photo) {                         /* каждый сенсор отдельно — путь фото идёт в его событие */
            int want = __sync_fetch_and_and(&g_zone_photo, 0);

            for (int i = 0; i < 2; i++)
                if (want & (1 << i) && now_sec() - last_zone[i] >= EVENT_PHOTO_GAP && cfg.rec && !store_full()) {
#if FEAT_MOTION
                    char *q;

#endif
                    if (!photo_shoot(1 << i, 1, files, sizeof(files), err, sizeof(err)))
                        continue;
                    last_zone[i] = now_sec();       /* пауза — только после снятого фото */
                    msg("zone%s: photo %s", i ? " (gun)" : "", files);
#if FEAT_MOTION
                    if ((q = strchr(files, '"')) && strchr(q + 1, '"')) {   /* ["путь"] → путь */
                        *strchr(q + 1, '"') = '\0';
                        zones_photo_done(i, q + 1);
                    }
#endif
                    status_write(NULL);
                }
        }
        if (next && now_sec() >= next) {
            next += cfg.photo_interval;
            if (next <= now_sec())
                next = now_sec() + cfg.photo_interval;
            if (!store_full()) {                    /* full_policy=stop: по таймеру молча не снимаем */
                photo_shoot(TIMER_MASK, 1, files, sizeof(files), err, sizeof(err));
                status_write(NULL);
            }
        }
        usleep(50000);
    }
    return NULL;
}

/* Поток фото. Запускается после конвейеров: и без record=1 — снимки по HTTP на карту не пишутся. */
int photo_start(void)
{
    if (pthread_create(&photo_th, NULL, photo_thread, NULL))
        return -1;
    photo_th_on = 1;
    return 0;
}

void photo_stop(void)                   /* после g_stop: дождаться потока; повторный вызов безвреден */
{
    if (photo_th_on) {
        pthread_join(photo_th, NULL);
        photo_th_on = 0;
    }
}

/* Кадр захвата кодер JPEG здесь не держит (hal_snap_get отвечает всегда), поэтому зависнуть нечему. У V851SE держал:
 * сторож остался в его копии, см. src/plat-pending/README.md. */
int photo_stuck(void)
{
    return 0;
}

int photo_exit_claim(void)
{
    return 1;
}

/* Остановка конвейера на ходу (gun при нехватке памяти) — под этим замком: снимок с него мог идти прямо сейчас. */
void photo_lock(void)
{
    pthread_mutex_lock(&g_pmtx);
}

int photo_trylock(void)
{
    return pthread_mutex_trylock(&g_pmtx) == 0;
}

void photo_unlock(void)
{
    pthread_mutex_unlock(&g_pmtx);
}
