/* Application log: one function for all modules, C and C++ (rtsp.cpp). Defined in util.c. */
#ifndef IPCAM_LOG_H
#define IPCAM_LOG_H

#include <stdarg.h>

#ifdef __cplusplus
extern "C" {
#endif

/* A line "[<tag> <time>] <text>\n" as a single write to stderr. */
void vmsg(const char *tag, const char *fmt, va_list ap);

#ifdef __cplusplus
}
#endif

#endif
