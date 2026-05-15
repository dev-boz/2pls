#include "2pls/log.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static enum twopls_log_level g_log_level = TWOPLS_LOG_INFO;

void twopls_log_set_level(enum twopls_log_level level) {
    g_log_level = level;
}

void twopls_vlog(enum twopls_log_level level, const char *fmt, va_list args) {
    static const char *labels[] = {"DEBUG", "INFO", "WARN", "ERROR"};
    time_t now = time(NULL);
    struct tm tm_now;
    char timestamp[32];

    if (level < g_log_level) {
        return;
    }

    localtime_r(&now, &tm_now);
    strftime(timestamp, sizeof(timestamp), "%H:%M:%S", &tm_now);

    fprintf(stderr, "[%s] %-5s ", timestamp, labels[level]);
    vfprintf(stderr, fmt, args);
    if (fmt[0] == '\0' || fmt[strlen(fmt) - 1] != '\n') {
        fputc('\n', stderr);
    }
}

void twopls_log(enum twopls_log_level level, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    twopls_vlog(level, fmt, args);
    va_end(args);
}
