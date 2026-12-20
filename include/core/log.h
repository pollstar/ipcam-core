/* Лог приложения: одна функция на все модули, C и C++ (rtsp.cpp). Определена в util.c. */
#ifndef IPCAM_LOG_H
#define IPCAM_LOG_H

#include <stdarg.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Строка "[<метка> <время>] <текст>\n" одной записью в stderr. */
void vmsg(const char *tag, const char *fmt, va_list ap);

#ifdef __cplusplus
}
#endif

#endif
