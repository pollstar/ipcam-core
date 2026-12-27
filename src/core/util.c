/*
 * util.c — общее для модулей vrec: лог, часы, каталоги, память, запись файла через временный.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "core/ipcam.h"

/* Строка лога "[<метка> <время>] <текст>\n" одной записью в stderr: в /tmp/app.log идут и потоки vrec, и stdout
 * библиотек (libISP) — запись по частям они разрывали. Длинное сообщение не обрезается: память под его размер;
 * если её не дали — обрезается до буфера с "..." в конце. */
void vmsg(const char *tag, const char *fmt, va_list ap)
{
    char st[512], *b = st;
    struct timespec ts;
    va_list ap2;
    int k, n;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    k = snprintf(st, sizeof(st), "[%s %ld.%02ld] ", tag, (long)ts.tv_sec, ts.tv_nsec / 10000000);
    va_copy(ap2, ap);
    n = vsnprintf(st + k, sizeof(st) - k, fmt, ap);
    if (n < 0)
        n = 0;
    if (n > (int)sizeof(st) - k - 1) {  /* не поместилось (последний байт — под перевод строки) */
        if ((b = malloc(k + n + 1))) {
            memcpy(b, st, k);
            vsnprintf(b + k, n + 1, fmt, ap2);
        } else {
            b = st;
            n = sizeof(st) - k - 1;
            memcpy(st + sizeof(st) - 4, "...", 3);
        }
    }
    va_end(ap2);
    b[k + n] = '\n';
    fwrite(b, 1, k + n + 1, stderr);    /* stderr без буфера: один системный вызов */
    if (b != st)
        free(b);
}

void msg(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    vmsg("vrec", fmt, ap);
    va_end(ap);
}

/* Закрыть временный файл и поставить на место; после ошибки записи — удалить, старый файл остаётся. Ошибка
 * средней порции буфера до fclose может не дойти, поэтому ещё ferror. 0 — файл на месте, -1 — нет: в errno —
 * причина от fclose или rename, а если упала только средняя порция (её errno уже затёрт) — EIO. */
int file_commit(FILE *f, const char *tmp, const char *path)
{
    int bad = ferror(f), e = 0;

    if (fclose(f))
        e = errno;
    else if (bad)
        e = EIO;
    else if (rename(tmp, path))
        e = errno;
    if (!e)
        return 0;
    unlink(tmp);
    errno = e;
    return -1;
}

/* Сообщение не чаще раза в sec секунд: 1 — пора (время в *last обновлено). *last == 0 — ещё не было: пора сразу,
 * в том числе в первые секунды после загрузки (часы — время от загрузки). */
int msg_due(double *last, double sec)
{
    double t = now_sec();

    if (*last && t - *last < sec)
        return 0;
    *last = t;
    return 1;
}

double now_sec(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

int clock_set(void)
{
    return time(NULL) > CLOCK_SANE;
}

void parent_rmdir(const char *path)
{
    char dir[400], *sl;

    snprintf(dir, sizeof(dir), "%s", path);
    if ((sl = strrchr(dir, '/')) && sl != dir) {
        *sl = '\0';
        rmdir(dir);
    }
}

int mkdir_p(const char *path)
{
    char tmp[320];                      /* вызывающие собирают пути в буферах до 300 байт */
    char *p;

    if (!path[0]) {                     /* цикл ниже начинается со второго байта */
        errno = ENOENT;
        return -1;
    }
    if ((unsigned)snprintf(tmp, sizeof(tmp), "%s", path) >= sizeof(tmp)) {
        errno = ENAMETOOLONG;           /* обрезанный путь — это другой каталог */
        return -1;
    }
    for (p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) && errno != EEXIST)
                return -1;
            *p = '/';
        }
    }
    return mkdir(tmp, 0755) && errno != EEXIST ? -1 : 0;
}

/* Пул ION держит освобождённые страницы прошлых запусков (до ~12 МБ): MemAvailable их не считает, хотя
 * ядро вернёт их по требованию. Сбросить пул, чтобы MemAvailable показал реальный запас (нужен debugfs,
 * его монтирует start.sh; без него проверка только строже). */
#define ION_POOL_SHRINK "/sys/kernel/debug/ion/heaps/sys_user_shrink"

void ion_pool_drop(void)
{
    int fd = open(ION_POOL_SHRINK, O_WRONLY);

    if (fd < 0)
        return;
    if (write(fd, "1000000", 7) < 0) {
        /* не страшно: проверка будет строже */
    }
    close(fd);
}

long mem_available_kb(void)
{
    char line[128];
    long kb = -1;
    FILE *f = fopen("/proc/meminfo", "r");

    if (!f)
        return -1;
    while (fgets(line, sizeof(line), f))
        if (sscanf(line, "MemAvailable: %ld kB", &kb) == 1)
            break;
    fclose(f);
    return kb;
}
