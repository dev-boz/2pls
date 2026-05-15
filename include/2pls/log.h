#ifndef TWOPLS_LOG_H
#define TWOPLS_LOG_H

#include <stdarg.h>

enum twopls_log_level {
    TWOPLS_LOG_DEBUG = 0,
    TWOPLS_LOG_INFO = 1,
    TWOPLS_LOG_WARN = 2,
    TWOPLS_LOG_ERROR = 3,
};

void twopls_log_set_level(enum twopls_log_level level);
void twopls_log(enum twopls_log_level level, const char *fmt, ...);
void twopls_vlog(enum twopls_log_level level, const char *fmt, va_list args);

#endif
