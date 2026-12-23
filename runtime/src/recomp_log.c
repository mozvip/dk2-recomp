#include "recomp_log.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#define strcasecmp _stricmp
static SRWLOCK g_log_lock = SRWLOCK_INIT;
#define LOG_LOCK()   AcquireSRWLockExclusive(&g_log_lock)
#define LOG_UNLOCK() ReleaseSRWLockExclusive(&g_log_lock)
#else
#include <pthread.h>
#include <strings.h>
static pthread_mutex_t g_log_lock = PTHREAD_MUTEX_INITIALIZER;
#define LOG_LOCK()   pthread_mutex_lock(&g_log_lock)
#define LOG_UNLOCK() pthread_mutex_unlock(&g_log_lock)
#endif

RecompLogLevel g_recomp_log_min_level = RECOMP_LOG_INFO;

void recomp_log_set_level(RecompLogLevel level) {
    if (level < RECOMP_LOG_TRACE) level = RECOMP_LOG_TRACE;
    if (level > RECOMP_LOG_OFF)   level = RECOMP_LOG_OFF;
    g_recomp_log_min_level = level;
}

RecompLogLevel recomp_log_get_level(void) {
    return g_recomp_log_min_level;
}

const char *recomp_log_level_name(RecompLogLevel level) {
    switch (level) {
        case RECOMP_LOG_TRACE: return "TRACE";
        case RECOMP_LOG_DEBUG: return "DEBUG";
        case RECOMP_LOG_INFO:  return "INFO";
        case RECOMP_LOG_WARN:  return "WARN";
        case RECOMP_LOG_ERROR: return "ERROR";
        case RECOMP_LOG_OFF:   return "OFF";
        default:               return "INFO";
    }
}

bool recomp_log_parse_level(const char *str, RecompLogLevel *out_level) {
    if (!str || !str[0] || !out_level) return false;
    if (strcasecmp(str, "trace") == 0) {
        *out_level = RECOMP_LOG_TRACE;
        return true;
    }
    if (strcasecmp(str, "debug") == 0) {
        *out_level = RECOMP_LOG_DEBUG;
        return true;
    }
    if (strcasecmp(str, "info") == 0) {
        *out_level = RECOMP_LOG_INFO;
        return true;
    }
    if (strcasecmp(str, "warn") == 0 || strcasecmp(str, "warning") == 0) {
        *out_level = RECOMP_LOG_WARN;
        return true;
    }
    if (strcasecmp(str, "error") == 0 || strcasecmp(str, "err") == 0) {
        *out_level = RECOMP_LOG_ERROR;
        return true;
    }
    if (strcasecmp(str, "off") == 0 || strcasecmp(str, "none") == 0) {
        *out_level = RECOMP_LOG_OFF;
        return true;
    }
    return false;
}

void recomp_log_write(RecompLogLevel level, const char *tag, const char *fmt, ...) {
    if (level < g_recomp_log_min_level || level >= RECOMP_LOG_OFF || !fmt) return;

    char stack_buf[2048];
    char *buf = stack_buf;
    size_t cap = sizeof(stack_buf);

    int prefix_len = (tag && tag[0])
        ? snprintf(buf, cap, "[%s] [%s] ", recomp_log_level_name(level), tag)
        : snprintf(buf, cap, "[%s] ", recomp_log_level_name(level));
    if (prefix_len < 0) return;

    va_list ap;
    va_start(ap, fmt);
    va_list ap_copy;
    va_copy(ap_copy, ap);
    int msg_len = vsnprintf(buf + prefix_len,
                            (size_t)prefix_len < cap ? cap - (size_t)prefix_len : 0u,
                            fmt, ap);
    va_end(ap);

    if (msg_len < 0) {
        va_end(ap_copy);
        return;
    }

    size_t total = (size_t)prefix_len + (size_t)msg_len;
    if (total + 2u > cap) {
        size_t need = total + 2u;
        char *heap_buf = (char *)malloc(need);
        if (heap_buf) {
            memcpy(heap_buf, stack_buf, (size_t)prefix_len);
            vsnprintf(heap_buf + prefix_len, need - (size_t)prefix_len, fmt, ap_copy);
            buf = heap_buf;
            cap = need;
        } else {
            total = cap - 2u;
        }
    }
    va_end(ap_copy);

    while (total > (size_t)prefix_len &&
           (buf[total - 1u] == '\n' || buf[total - 1u] == '\r')) {
        total--;
    }
    buf[total++] = '\n';

    FILE *stream = (level >= RECOMP_LOG_WARN) ? stderr : stdout;
    LOG_LOCK();
    fwrite(buf, 1, total, stream);
    fflush(stream);
    LOG_UNLOCK();

    if (buf != stack_buf) {
        free(buf);
    }
}
