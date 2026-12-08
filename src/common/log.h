#ifndef GSM2SIP_COMMON_LOG_H
#define GSM2SIP_COMMON_LOG_H

#include <stdint.h>

enum gsm_log_level {
    GSM_LOG_ERROR = 0,
    GSM_LOG_WARN  = 1,
    GSM_LOG_INFO  = 2,
    GSM_LOG_DEBUG = 3
};

/**
 * Set the global minimum log level.
 */
void gsm_log_set_level(enum gsm_log_level level);

/**
 * Get the current global minimum log level.
 */
enum gsm_log_level gsm_log_get_level(void);

/**
 * Parse a log level string ("error", "warn", "info", "debug").
 * Returns 0 on success, -1 on unrecognized input.
 */
int gsm_log_parse_level(const char *str, enum gsm_log_level *out);

/**
 * Emit a thread-safe timestamped log line to stderr.
 */
void gsm_log(enum gsm_log_level level, const char *tag, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

/* Log SMS content as a single line, preserving UTF-8 and escaping controls. */
void gsm_log_sms(const char *event, const char *number, const char *sip_peer,
                 const char *body);

/**
 * Callback suitable for baresip's log_register_handler().
 * Note: baresip's enum log_level orders LEVEL_DEBUG=0..LEVEL_ERROR=3.
 */
void gsm_log_baresip_cb(uint32_t baresip_level, const char *msg);

#define LOG_ERR(tag, fmt, ...) gsm_log(GSM_LOG_ERROR, (tag), fmt, ##__VA_ARGS__)
#define LOG_WRN(tag, fmt, ...) gsm_log(GSM_LOG_WARN,  (tag), fmt, ##__VA_ARGS__)
#define LOG_INF(tag, fmt, ...) gsm_log(GSM_LOG_INFO,  (tag), fmt, ##__VA_ARGS__)
#define LOG_DBG(tag, fmt, ...) gsm_log(GSM_LOG_DEBUG, (tag), fmt, ##__VA_ARGS__)

#endif /* GSM2SIP_COMMON_LOG_H */
