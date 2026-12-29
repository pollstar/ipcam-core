/*
 * util.c — shared by vrec modules: log, clock, directories, memory, writing a file via a temporary one.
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

/* Log line "[<tag> <time>] <text>\n" as one write to stderr: both vrec threads and the stdout of libraries (libISP)
 * go into /tmp/app.log — they used to tear apart a write done in parts. A long message is not truncated: memory for its size;
 * if it is not given — it is truncated to the buffer with "..." at the end. */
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
    if (n > (int)sizeof(st) - k - 1) {  /* did not fit (the last byte is for the newline) */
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
    fwrite(b, 1, k + n + 1, stderr);    /* stderr is unbuffered: one system call */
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

/* Close the temporary file and put it in place; after a write error — delete it, the old file stays. An error
 * of a middle portion of the buffer may not reach fclose, hence ferror as well. 0 — the file is in place, -1 — not: errno holds
 * the reason from fclose or rename, and if only a middle portion failed (its errno already overwritten) — EIO. */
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

/* A message no more often than once in sec seconds: 1 — time to (the time in *last is updated). *last == 0 — none yet: time to right away,
 * including the first seconds after boot (the clock is time since boot). */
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
    char tmp[320];                      /* callers build paths in buffers of up to 300 bytes */
    char *p;

    if (!path[0]) {                     /* the loop below starts from the second byte */
        errno = ENOENT;
        return -1;
    }
    if ((unsigned)snprintf(tmp, sizeof(tmp), "%s", path) >= sizeof(tmp)) {
        errno = ENAMETOOLONG;           /* a truncated path is a different directory */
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

/* The ION pool holds pages freed by previous runs (up to ~12 MB): MemAvailable does not count them, although
 * the kernel will return them on demand. Drop the pool so that MemAvailable shows the real headroom (needs debugfs,
 * mounted by start.sh; without it the check is only stricter). */
#define ION_POOL_SHRINK "/sys/kernel/debug/ion/heaps/sys_user_shrink"

void ion_pool_drop(void)
{
    int fd = open(ION_POOL_SHRINK, O_WRONLY);

    if (fd < 0)
        return;
    if (write(fd, "1000000", 7) < 0) {
        /* not a problem: the check will be stricter */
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
