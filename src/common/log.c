#include "common/log.h"
#include "common/strutil.h"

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

#if GSM2SIP_ENABLE_SMS
static void append_log_string(struct gsm_strbuf *line, const char *value)
{
    gsm_strbuf_append_c(line, '"');
    for (const unsigned char *p = (const unsigned char *)value; *p; ++p) {
        switch (*p) {
        case '\n': gsm_strbuf_append(line, "\\n"); break;
        case '\r': gsm_strbuf_append(line, "\\r"); break;
        case '\t': gsm_strbuf_append(line, "\\t"); break;
        case '"':  gsm_strbuf_append(line, "\\\""); break;
        case '\\': gsm_strbuf_append(line, "\\\\"); break;
        default:
            if (*p < 0x20 || *p == 0x7f)
                gsm_strbuf_append_fmt(line, "\\x%02x", (unsigned int)*p);
            else
                gsm_strbuf_append_c(line, (char)*p);
            break;
        }
    }
    gsm_strbuf_append_c(line, '"');
}

void gsm_log_sms(const char *event, const char *number, const char *sip_peer,
                 const char *body)
{
    if (gsm_log_get_level() < GSM_LOG_INFO)
        return;
    struct gsm_strbuf line;
    gsm_strbuf_init(&line);
    gsm_strbuf_append(&line, event);
    gsm_strbuf_append(&line, " number=");
    append_log_string(&line, number && *number ? number : "unknown");
    if (sip_peer && *sip_peer) {
        gsm_strbuf_append(&line, " sip_peer=");
        append_log_string(&line, sip_peer);
    }
    gsm_strbuf_append(&line, " text=");
    append_log_string(&line, body);
    if (!line.failed && line.data)
        LOG_INF("sms", "%s", line.data);
    gsm_strbuf_free(&line);
}
#endif
