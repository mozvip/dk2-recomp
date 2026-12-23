#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    RECOMP_LOG_TRACE = 0,
    RECOMP_LOG_DEBUG = 1,
    RECOMP_LOG_INFO  = 2,
    RECOMP_LOG_WARN  = 3,
    RECOMP_LOG_ERROR = 4,
    RECOMP_LOG_OFF   = 5,
} RecompLogLevel;

extern RecompLogLevel g_recomp_log_min_level;

void recomp_log_set_level(RecompLogLevel level);
RecompLogLevel recomp_log_get_level(void);
bool recomp_log_parse_level(const char *str, RecompLogLevel *out_level);
const char *recomp_log_level_name(RecompLogLevel level);

#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 3, 4)))
#endif
void recomp_log_write(RecompLogLevel level, const char *tag, const char *fmt, ...);

#define RECOMP_LOG(level, tag, ...)                                       \
    do {                                                                  \
        if ((level) >= g_recomp_log_min_level &&                          \
            (level) < RECOMP_LOG_OFF) {                                   \
            recomp_log_write((level), (tag), __VA_ARGS__);                \
        }                                                                 \
    } while (0)

#define LOG_TRACE(tag, ...) RECOMP_LOG(RECOMP_LOG_TRACE, (tag), __VA_ARGS__)
#define LOG_DEBUG(tag, ...) RECOMP_LOG(RECOMP_LOG_DEBUG, (tag), __VA_ARGS__)
#define LOG_INFO(tag, ...)  RECOMP_LOG(RECOMP_LOG_INFO,  (tag), __VA_ARGS__)
#define LOG_WARN(tag, ...)  RECOMP_LOG(RECOMP_LOG_WARN,  (tag), __VA_ARGS__)
#define LOG_ERROR(tag, ...) RECOMP_LOG(RECOMP_LOG_ERROR, (tag), __VA_ARGS__)

#ifdef __cplusplus
}
#endif
