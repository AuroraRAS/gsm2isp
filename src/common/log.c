#include "common/log.h"

#include <glib.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <time.h>

static pthread_mutex_t g_log_lock = PTHREAD_MUTEX_INITIALIZER;
static enum gsm_log_level g_log_level = GSM_LOG_INFO;

void gsm_log_set_level(enum gsm_log_level level)
{
    pthread_mutex_lock(&g_log_lock);
    g_log_level = level;
    pthread_mutex_unlock(&g_log_lock);
}

enum gsm_log_level gsm_log_get_level(void)
{
    pthread_mutex_lock(&g_log_lock);
    enum gsm_log_level lvl = g_log_level;
    pthread_mutex_unlock(&g_log_lock);
    return lvl;
}

int gsm_log_parse_level(const char *str, enum gsm_log_level *out)
{
    if (!str || !out)
        return -1;
    if (strcasecmp(str, "error") == 0 || strcasecmp(str, "err") == 0) {
        *out = GSM_LOG_ERROR;
        return 0;
    }
    if (strcasecmp(str, "warn") == 0 || strcasecmp(str, "warning") == 0) {
        *out = GSM_LOG_WARN;
        return 0;
    }
    if (strcasecmp(str, "info") == 0) {
        *out = GSM_LOG_INFO;
        return 0;
    }
    if (strcasecmp(str, "debug") == 0 || strcasecmp(str, "dbg") == 0) {
        *out = GSM_LOG_DEBUG;
        return 0;
    }
    return -1;
}

static const char *level_str(enum gsm_log_level lvl)
{
    switch (lvl) {
    case GSM_LOG_ERROR: return "ERR";
    case GSM_LOG_WARN:  return "WRN";
    case GSM_LOG_INFO:  return "INF";
    case GSM_LOG_DEBUG: return "DBG";
    default:            return "LOG";
    }
}

void gsm_log(enum gsm_log_level level, const char *tag, const char *fmt, ...)
{
    struct timespec ts;
    struct tm tm_now;
    char tbuf[32];
    va_list ap;

    if (level > gsm_log_get_level())
        return;

    clock_gettime(CLOCK_REALTIME, &ts);
    localtime_r(&ts.tv_sec, &tm_now);
    snprintf(tbuf, sizeof(tbuf), "%02d:%02d:%02d.%03ld",
             tm_now.tm_hour, tm_now.tm_min, tm_now.tm_sec,
             ts.tv_nsec / 1000000L);

    pthread_mutex_lock(&g_log_lock);
    fprintf(stderr, "%s [%s] [%-7s] ", tbuf, level_str(level),
            tag ? tag : "app");
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);

    size_t flen = strlen(fmt);
    if (flen == 0 || fmt[flen - 1] != '\n')
        fputc('\n', stderr);
    fflush(stderr);
    pthread_mutex_unlock(&g_log_lock);
}

static void append_log_string(GString *line, const char *value)
{
    g_string_append_c(line, '"');
    for (const unsigned char *p = (const unsigned char *)value; *p; ++p) {
        switch (*p) {
        case '\n': g_string_append(line, "\\n"); break;
        case '\r': g_string_append(line, "\\r"); break;
        case '\t': g_string_append(line, "\\t"); break;
        case '"':  g_string_append(line, "\\\""); break;
        case '\\': g_string_append(line, "\\\\"); break;
        default:
            if (*p < 0x20 || *p == 0x7f)
                g_string_append_printf(line, "\\x%02x", (unsigned int)*p);
            else
                g_string_append_c(line, (char)*p);
            break;
        }
    }
    g_string_append_c(line, '"');
}

void gsm_log_sms(const char *event, const char *number, const char *sip_peer,
                 const char *body)
{
    if (gsm_log_get_level() < GSM_LOG_INFO)
        return;
    GString *line = g_string_new(event);
    g_string_append(line, " number=");
    append_log_string(line, number && *number ? number : "unknown");
    if (sip_peer && *sip_peer) {
        g_string_append(line, " sip_peer=");
        append_log_string(line, sip_peer);
    }
    g_string_append(line, " text=");
    append_log_string(line, body);
    LOG_INF("sms", "%s", line->str);
    g_string_free(line, TRUE);
}

void gsm_log_baresip_cb(uint32_t baresip_level, const char *msg)
{
    enum gsm_log_level lvl;
    /* baresip enum log_level: 0=DEBUG, 1=INFO, 2=WARN, 3=ERROR */
    switch (baresip_level) {
    case 0:  lvl = GSM_LOG_DEBUG; break;
    case 1:  lvl = GSM_LOG_INFO;  break;
    case 2:  lvl = GSM_LOG_WARN;  break;
    default: lvl = GSM_LOG_ERROR; break;
    }

    if (!msg || !*msg)
        return;

    /* Strip trailing newline if present */
    size_t len = strlen(msg);
    while (len > 0 && (msg[len - 1] == '\n' || msg[len - 1] == '\r'))
        --len;
    if (len == 0)
        return;

    gsm_log(lvl, "baresip", "%.*s", (int)len, msg);
}
