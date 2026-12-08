#define _GNU_SOURCE
#include "modem/modem.h"
#if GSM2SIP_ENABLE_SMS
#include "modem/sms_pdu.h"
#endif
#include "common/log.h"
#include "common/strutil.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

enum ser_cmd_type {
#if GSM2SIP_ENABLE_VOICE
    SER_CMD_DIAL = 1,
    SER_CMD_ACCEPT,
    SER_CMD_HANGUP,
    SER_CMD_DTMF,
#endif
#if GSM2SIP_ENABLE_SMS
    SER_CMD_SMS_SEND = 10,
    SER_CMD_SMS_DELETE,
    SER_CMD_READ_CMGR
#endif
};

struct ser_cmd {
    enum ser_cmd_type type;
    char arg1[128];
    char arg2[GSM_SMS_TEXT_CAPACITY];
    char ch;
    int idx;
    void *tx_ctx;
    struct ser_cmd *next;
};

enum ser_charset {
    CHARSET_GSM = 0,
    CHARSET_UTF8,
    CHARSET_UCS2
};

enum {
    SERIAL_LINE_CAPACITY = GSM_SMS_TEXT_CAPACITY * 4,
#if GSM2SIP_ENABLE_VOICE
    CALL_CLCC_SETUP_GRACE_MS = 5000,
    CALL_CLCC_REPLY_TIMEOUT_MS = 2500,
#endif
#if GSM2SIP_ENABLE_SMS
    SMS_ASSEMBLY_LIMIT = 32,
    SMS_ASSEMBLY_TIMEOUT_MS = 24 * 60 * 60 * 1000,
#endif
};

#if GSM2SIP_ENABLE_SMS
static const char sms_direct_notifications[] = "AT+CNMI=2,2,0,0,0";
static const char sms_stored_notifications[] = "AT+CNMI=2,1,0,0,0";

struct sms_assembly {
    struct sms_assembly *next;
    long long created_ms;
    struct sms_deliver first;
    char **storage_ids;
    size_t storage_id_count;
    size_t storage_id_cap;
    unsigned int received;
    char *parts[];
};
#endif

#if GSM2SIP_ENABLE_VOICE
struct clcc_entry {
    int id;
    int dir;
    int stat;
    int mode;
    int mpty;
    char number[64];
};
#endif

struct ser_priv {
    struct modem *parent;
    int fd;
    int wake_pipe[2];
    pthread_t thread;
    pthread_mutex_t lock;
    pthread_cond_t init_cond;
    bool init_done;
    int init_rc;
    bool started;
    atomic_bool stopping;
    atomic_bool disconnected;

    struct ser_cmd *cmd_head;
    struct ser_cmd *cmd_tail;

    struct modem_info info;
    enum ser_charset charset;
#if GSM2SIP_ENABLE_SMS
    bool cmgs_ascii_addr;
    bool sms_pdu_supported;
    bool sms_pdu_mode;
    const char *sms_notifications;
    const char *sms_receive_notifications;
#endif
    int cs_reg_stat;
    int eps_reg_stat;

#if GSM2SIP_ENABLE_VOICE
    /* Active call tracking */
    bool call_active;
    bool call_emitted;
    unsigned int call_seq;
    int clcc_id;
    bool ring_pending_emit;
    long long ring_seen_ms;
    long long call_start_ms;
    long long last_clcc_ms;
    enum modem_call_dir call_dir;
    enum modem_call_state call_state;
    char call_number[64];
    int clcc_miss_count;
#endif

    /* Pending URC multi-line SMS (+CMT) */
    bool expect_cmt_body;
#if GSM2SIP_ENABLE_SMS
    char cmt_header[512];
    unsigned int sms_seq;
    struct sms_assembly *sms_assemblies;
#endif

    /* SIM recovery & contention tracking */
    bool sim_ready_urc_seen;
    bool sim_reinit_pending;
    long long last_sim_retry_ms;
    long long last_contention_warn_ms;

    /* Line buffer */
    char rxbuf[SERIAL_LINE_CAPACITY];
    size_t rxlen;
    bool after_cr;
    bool rx_overflow;

    /* Synchronous AT transaction capture */
    const char *at_cmd;
    bool waiting_at;
    bool wait_prompt;
    bool at_finished;
    bool at_ok;
    bool at_prompt_seen;
#if GSM2SIP_ENABLE_SMS
    bool at_cmgr_body;
    bool at_cmgr_pdu;
    bool at_cmgr_body_seen;
    char at_sms_text[SERIAL_LINE_CAPACITY];
#endif
    char at_lines[32][512];
    int at_line_count;
};

static speed_t baud_to_speed(uint32_t baud)
{
    switch (baud) {
    case 9600:   return B9600;
    case 19200:  return B19200;
    case 38400:  return B38400;
    case 57600:  return B57600;
    case 115200: return B115200;
    case 230400: return B230400;
    case 460800: return B460800;
    case 921600: return B921600;
    default:     return 0;
    }
}

static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

static int open_serial(const char *path, uint32_t baud)
{
    speed_t speed = baud_to_speed(baud);
    if (!speed) {
        LOG_ERR("serial", "unsupported baud rate %u", baud);
        return -1;
    }
    int fd = open(path, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        LOG_ERR("serial", "open('%s') failed: %s", path, strerror(errno));
        return -1;
    }

    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        if (errno == EWOULDBLOCK || errno == EAGAIN) {
            LOG_ERR("serial",
                    "serial port '%s' is already locked by another process (stop ModemManager or other serial clients first)",
                    path);
            close(fd);
            return -1;
        }
        LOG_WRN("serial", "flock('%s') failed: %s", path, strerror(errno));
    }

    if (ioctl(fd, TIOCEXCL) != 0 && errno != ENOTTY && errno != EINVAL)
        LOG_WRN("serial", "TIOCEXCL on '%s' failed: %s", path, strerror(errno));

    struct termios tio;
    if (tcgetattr(fd, &tio) != 0)
        goto fail;
    cfmakeraw(&tio);
    tio.c_cflag |= CLOCAL | CREAD;
    tio.c_cflag &= ~(PARENB | CSTOPB | CRTSCTS | CSIZE);
    tio.c_cflag |= CS8;
    tio.c_cc[VMIN] = 0;
    tio.c_cc[VTIME] = 0;
    if (cfsetispeed(&tio, speed) || cfsetospeed(&tio, speed) ||
        tcsetattr(fd, TCSAFLUSH, &tio))
        goto fail;
    return fd;

fail:
    LOG_ERR("serial", "cannot configure '%s': %s", path, strerror(errno));
    close(fd);
    return -1;
}

static int serial_write_all(int fd, const void *buf, size_t len)
{
    const uint8_t *p = buf;
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = write(fd, p + sent, len - sent);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                struct pollfd pfd = { .fd = fd, .events = POLLOUT };
                if (poll(&pfd, 1, 1000) <= 0 || !(pfd.revents & POLLOUT))
                    return -1;
                continue;
            }
            return -1;
        }
        if (n == 0)
            return -1;
        sent += (size_t)n;
    }
    return 0;
}

static void emit_state(struct ser_priv *p)
{
    struct modem_info snap;
    pthread_mutex_lock(&p->lock);
    snap = p->info;
    pthread_mutex_unlock(&p->lock);
    if (p->parent->cbs.on_state_change)
        p->parent->cbs.on_state_change(&snap, p->parent->cbs.userdata);
}

#if GSM2SIP_ENABLE_VOICE
static void emit_call(struct ser_priv *p, enum modem_call_state st,
                      enum modem_call_reason reason)
{
    struct modem_call_event ev;
    memset(&ev, 0, sizeof(ev));
    snprintf(ev.call_id, sizeof(ev.call_id), "serial-%u", p->call_seq);
    gsm_strlcpy(ev.number, p->call_number, sizeof(ev.number));
    ev.dir = p->call_dir;
    ev.state = st;
    ev.reason = reason;
    if (p->parent->cbs.on_call_event)
        p->parent->cbs.on_call_event(&ev, p->parent->cbs.userdata);
}
#endif

static void wake_worker(struct ser_priv *p)
{
    uint8_t byte = 1;
    while (write(p->wake_pipe[1], &byte, 1) < 0 && errno == EINTR) {}
}

static int push_cmd(struct ser_priv *p, struct ser_cmd *cmd)
{
    pthread_mutex_lock(&p->lock);
    if (p->stopping || p->disconnected) {
        pthread_mutex_unlock(&p->lock);
        free(cmd);
        return -1;
    }
    if (p->cmd_tail) {
        p->cmd_tail->next = cmd;
        p->cmd_tail = cmd;
    } else {
        p->cmd_head = p->cmd_tail = cmd;
    }
    pthread_mutex_unlock(&p->lock);

    wake_worker(p);
    return 0;
}

static bool is_hex_ucs2_string(const char *s)
{
    size_t len = strlen(s);
    if (len < 4 || (len % 4) != 0)
        return false;
    for (size_t i = 0; i < len; ++i) {
        if (!isxdigit((unsigned char)s[i]))
            return false;
    }
    return true;
}

static bool decode_text_field(const struct ser_priv *p, const char *in,
                              char *out, size_t out_sz)
{
    if (p->charset == CHARSET_UCS2 && is_hex_ucs2_string(in))
        return gsm_ucs2_hex_to_utf8(in, out, out_sz) == 0;
    return gsm_strlcpy(out, in, out_sz) < out_sz;
}

#if GSM2SIP_ENABLE_VOICE
static void decode_call_number(const struct ser_priv *p, const char *raw,
                               char *out, size_t size)
{
    char decoded[64];
    if (decode_text_field(p, raw, decoded, sizeof(decoded)) &&
        gsm_normalize_number(decoded, out, size) == 0)
        return;
    gsm_normalize_number(raw, out, size);
}
#endif

#if GSM2SIP_ENABLE_SMS
static bool decode_sms_sender(const struct ser_priv *p, const char *raw,
                              char *out, size_t out_sz)
{
    char decoded[64];
    bool ok = decode_text_field(p, raw, decoded, sizeof(decoded));
    char norm[64];
    if (p->charset == CHARSET_UCS2 &&
        (!ok || gsm_normalize_number(decoded, norm, sizeof(norm)) != 0) &&
        gsm_normalize_number(raw, norm, sizeof(norm)) == 0) {
        return gsm_strlcpy(out, raw, out_sz) < out_sz;
    }
    if (ok)
        return gsm_strlcpy(out, decoded, out_sz) < out_sz;
    return false;
}
#endif

static void parse_quoted_field(const char *s, char *out, size_t out_sz,
                               const char **next_out)
{
    while (*s && (*s == ' ' || *s == '\t' || *s == ','))
        ++s;
    if (*s == '"') {
        ++s;
        size_t pos = 0;
        while (*s && *s != '"') {
            if (pos + 1 < out_sz)
                out[pos++] = *s;
            ++s;
        }
        out[pos] = '\0';
        if (*s == '"')
            ++s;
    } else {
        size_t pos = 0;
        while (*s && *s != ',') {
            if (pos + 1 < out_sz)
                out[pos++] = *s;
            ++s;
        }
        out[pos] = '\0';
    }
    if (next_out)
        *next_out = s;
}

#if GSM2SIP_ENABLE_SMS
static bool valid_sms_storage(const char *store)
{
    return strlen(store) == 2 && store[0] >= 'A' && store[0] <= 'Z' &&
           store[1] >= 'A' && store[1] <= 'Z';
}

static void add_sms_storage_id(struct sms_assembly *sms, const char *id)
{
    if (!id || !*id || sms->storage_id_count >= 2U * UINT8_MAX)
        return;
    for (size_t i = 0; i < sms->storage_id_count; ++i) {
        if (strcmp(sms->storage_ids[i], id) == 0)
            return;
    }
    if (sms->storage_id_count >= sms->storage_id_cap) {
        size_t ncap = sms->storage_id_cap ? sms->storage_id_cap * 2 : 8;
        char **narr = realloc(sms->storage_ids, ncap * sizeof(*narr));
        if (!narr)
            return;
        sms->storage_ids = narr;
        sms->storage_id_cap = ncap;
    }
    char *copy = strdup(id);
    if (!copy)
        return;
    sms->storage_ids[sms->storage_id_count++] = copy;
}

static void remove_sms_assembly(struct sms_assembly **link)
{
    struct sms_assembly *sms = *link;
    *link = sms->next;
    for (size_t i = 0; i < sms->first.total; ++i)
        free(sms->parts[i]);
    for (size_t i = 0; i < sms->storage_id_count; ++i)
        free(sms->storage_ids[i]);
    free(sms->storage_ids);
    free(sms);
}

static void expire_sms_assemblies(struct ser_priv *p, long long now)
{
    struct sms_assembly **link = &p->sms_assemblies;
    size_t kept = 0;
    while (*link) {
        if (kept >= SMS_ASSEMBLY_LIMIT || now - (*link)->created_ms >= SMS_ASSEMBLY_TIMEOUT_MS) {
            LOG_WRN("serial", "discarding incomplete multipart SMS from '%s'", (*link)->first.sender);
            remove_sms_assembly(link);
        } else {
            ++kept;
            link = &(*link)->next;
        }
    }
}

static void emit_serial_sms(struct ser_priv *p, const struct modem_sms_event *ev)
{
    LOG_INF("serial", "SMS (%s) from '%s' (%zu bytes)", ev->sms_id, ev->sender, strlen(ev->text));
    if (p->parent->cbs.on_sms_received)
        p->parent->cbs.on_sms_received(ev, p->parent->cbs.userdata);
}

static void receive_sms_part(struct ser_priv *p, const struct sms_deliver *part,
                             struct modem_sms_event *ev, bool stored)
{
    long long now = now_ms();
    expire_sms_assemblies(p, now);
    struct sms_assembly **link = &p->sms_assemblies;
    while (*link) {
        const struct sms_deliver *first = &(*link)->first;
        if (first->reference == part->reference && first->reference_bits == part->reference_bits &&
            first->total == part->total && first->pid == part->pid && first->dcs == part->dcs &&
            strcmp(first->sender, part->sender) == 0)
            break;
        link = &(*link)->next;
    }

    size_t index = part->sequence - 1;
    if (*link && (*link)->parts[index] && strcmp((*link)->parts[index], part->text) != 0) {
        LOG_WRN("serial", "conflicting multipart SMS segments from '%s'", part->sender);
        remove_sms_assembly(link);
        link = NULL;
    }
    if (!link || !*link) {
        struct sms_assembly *sms = calloc(1, sizeof(*sms) + part->total * sizeof(sms->parts[0]));
        if (!sms)
            return;
        sms->created_ms = now;
        sms->first = *part;
        sms->next = p->sms_assemblies;
        p->sms_assemblies = sms;
        expire_sms_assemblies(p, now);
        link = &p->sms_assemblies;
    }

    struct sms_assembly *sms = *link;
    if (stored)
        add_sms_storage_id(sms, ev->sms_id);
    if (sms->parts[index])
        return;
    sms->parts[index] = strdup(part->text);
    if (!sms->parts[index])
        return;
    if (index == 0)
        gsm_strlcpy(sms->first.timestamp, part->timestamp, sizeof(sms->first.timestamp));
    if (++sms->received != part->total)
        return;

    struct gsm_strbuf text;
    gsm_strbuf_init(&text);
    for (size_t i = 0; i < part->total; ++i)
        gsm_strbuf_append(&text, sms->parts[i]);

    /* Keep every stored index with the SIP transaction until its delivery result. */
    struct gsm_strbuf ids;
    gsm_strbuf_init(&ids);
    for (size_t i = 0; i < sms->storage_id_count; ++i) {
        if (ids.len)
            gsm_strbuf_append_c(&ids, ',');
        gsm_strbuf_append(&ids, sms->storage_ids[i]);
    }

    if (!text.failed && text.data && !ids.failed && ids.data) {
        ev->text = text.data;
        gsm_strlcpy(ev->timestamp, sms->first.timestamp, sizeof(ev->timestamp));
        if (ids.len)
            ev->sms_id = ids.data;
        emit_serial_sms(p, ev);
    }
    gsm_strbuf_free(&ids);
    gsm_strbuf_free(&text);
    remove_sms_assembly(link);
}

static bool parse_pdu_header(const char *header, bool stored, size_t *out)
{
    /* PDU mode ends in <length>, with an optional quoted alpha field. */
    const char *last = header;
    unsigned int commas = 0;
    bool quoted = false;
    for (const char *ch = header; *ch; ++ch) {
        if (*ch == '"')
            quoted = !quoted;
        if (*ch == ',' && !quoted) {
            last = ch + 1;
            ++commas;
        }
    }
    if (quoted || commas > (stored ? 2U : 1U) || (stored && !commas))
        return false;
    const char *number = last + strspn(last, " \t");
    if (*number < '0' || *number > '9')
        return false;
    char *end;
    unsigned long len = strtoul(number, &end, 10);
    *out = len <= 255 && !end[strspn(end, " \t")] ? len : 0;
    return true;
}

static void receive_serial_sms(struct ser_priv *p, const char *id, const char *header,
                               const char *body, bool stored)
{
    struct modem_sms_event ev = { .sms_id = id };
    size_t tpdu_len;
    if (parse_pdu_header(header, stored, &tpdu_len)) {
        struct sms_deliver part;
        if (!sms_pdu_decode_deliver(body, tpdu_len, &part)) {
            LOG_WRN("serial", "invalid or unsupported SMS PDU (%s)", id);
            return;
        }
        gsm_strlcpy(ev.sender, part.sender, sizeof(ev.sender));
        gsm_strlcpy(ev.timestamp, part.timestamp, sizeof(ev.timestamp));
        ev.text = part.text;
        if (part.total > 1)
            receive_sms_part(p, &part, &ev, stored);
        else
            emit_serial_sms(p, &ev);
        return;
    }

    char sender[64], ignored[64], text[GSM_SMS_TEXT_CAPACITY];
    if (stored)
        parse_quoted_field(header, ignored, sizeof(ignored), &header);
    parse_quoted_field(header, sender, sizeof(sender), &header);
    parse_quoted_field(header, ignored, sizeof(ignored), &header);
    parse_quoted_field(header, ev.timestamp, sizeof(ev.timestamp), NULL);
    if (!decode_sms_sender(p, sender, ev.sender, sizeof(ev.sender)) ||
        !decode_text_field(p, body, text, sizeof(text))) {
        LOG_WRN("serial", "invalid or oversized text SMS (%s)", id);
        return;
    }
    ev.text = text;
    emit_serial_sms(p, &ev);
}
#endif

static void update_reg_state(struct ser_priv *p, bool is_eps, int stat, bool allow_emit)
{
    if (is_eps)
        p->eps_reg_stat = stat;
    else
        p->cs_reg_stat = stat;

    pthread_mutex_lock(&p->lock);
    enum modem_state prev_state = p->info.state;
    char prev_detail[sizeof(p->info.state_detail)];
    gsm_strlcpy(prev_detail, p->info.state_detail, sizeof(prev_detail));

    if (p->cs_reg_stat == 1 || p->eps_reg_stat == 1) {
        p->info.state = MODEM_STATE_REGISTERED;
        gsm_strlcpy(p->info.state_detail, "registered",
                    sizeof(p->info.state_detail));
    } else if (p->cs_reg_stat == 5 || p->eps_reg_stat == 5) {
        p->info.state = MODEM_STATE_REGISTERED;
        gsm_strlcpy(p->info.state_detail, "roaming",
                    sizeof(p->info.state_detail));
    } else if (p->info.state == MODEM_STATE_REGISTERED) {
        p->info.state = MODEM_STATE_READY;
        gsm_strlcpy(p->info.state_detail, "searching",
                    sizeof(p->info.state_detail));
    }

    bool changed = (p->info.state != prev_state) ||
                   (strcmp(p->info.state_detail, prev_detail) != 0);
    bool should_emit = allow_emit && p->init_done && changed;
    pthread_mutex_unlock(&p->lock);

    if (should_emit)
        emit_state(p);
}

static void warn_port_contention(struct ser_priv *p, const char *line)
{
    long long t = now_ms();
    if (p->last_contention_warn_ms != 0 &&
        t - p->last_contention_warn_ms < 30000)
        return;
    p->last_contention_warn_ms = t;
    LOG_WRN("serial",
            "unexpected AT response '%s' on %s (possible delayed modem reply or another process sharing this serial port)",
            line ? line : "", p->info.path_or_port);
}

static bool is_foreign_at_response(const char *line)
{
    return strcmp(line, "OK") == 0 ||
           strcmp(line, "ERROR") == 0 ||
           strncmp(line, "+CME ERROR:", 11) == 0 ||
           strncmp(line, "+CMS ERROR:", 11) == 0 ||
           strncmp(line, "+CFUN:", 6) == 0 ||
           strncmp(line, "+CSIM:", 6) == 0 ||
           strncmp(line, "+CRSM:", 6) == 0 ||
           strncmp(line, "+CLCK:", 6) == 0 ||
           strncmp(line, "+CGDCONT:", 9) == 0 ||
           strncmp(line, "+CESQ:", 6) == 0 ||
           strncmp(line, "+CCLK:", 6) == 0 ||
           strncmp(line, "+CUSD:", 6) == 0 ||
           strncmp(line, "+CEMODE:", 8) == 0 ||
           strncmp(line, "+CLCC: (", 8) == 0;
}

#if GSM2SIP_ENABLE_VOICE
static bool parse_clcc_line(const struct ser_priv *p, const char *line,
                            struct clcc_entry *out)
{
    if (strncmp(line, "+CLCC:", 6) != 0)
        return false;
    memset(out, 0, sizeof(*out));
    int n = sscanf(line + 6, " %d , %d , %d , %d , %d",
                   &out->id, &out->dir, &out->stat, &out->mode, &out->mpty);
    if (n < 4)
        return false;

    const char *q = strchr(line + 6, '"');
    if (q) {
        char raw[64] = {0};
        parse_quoted_field(q, raw, sizeof(raw), NULL);
        decode_call_number(p, raw, out->number, sizeof(out->number));
    }
    return true;
}

static void apply_clcc_update(struct ser_priv *p, const struct clcc_entry *e,
                              bool from_poll)
{
    if (e->mode != 0)
        return;

    if (!p->call_active) {
        if (!from_poll && e->dir == 1 && (e->stat == 4 || e->stat == 5)) {
            ++p->call_seq;
            p->call_active = true;
            p->call_emitted = false;
            p->call_dir = MODEM_CALL_DIR_INCOMING;
            p->call_state = MODEM_CALL_RINGING_IN;
            p->clcc_id = e->id;
            p->clcc_miss_count = 0;
            p->call_start_ms = p->last_clcc_ms = now_ms();
            if (e->number[0]) {
                gsm_strlcpy(p->call_number, e->number, sizeof(p->call_number));
                p->ring_pending_emit = false;
                p->call_emitted = true;
                emit_call(p, MODEM_CALL_RINGING_IN, MODEM_CALL_REASON_UNKNOWN);
            } else {
                p->call_number[0] = '\0';
                p->ring_pending_emit = true;
                p->ring_seen_ms = p->call_start_ms;
            }
        }
        return;
    }

    int expected_dir = (p->call_dir == MODEM_CALL_DIR_INCOMING) ? 1 : 0;
    if (e->dir != expected_dir || (p->clcc_id >= 0 && p->clcc_id != e->id))
        return;

    p->clcc_id = e->id;
    p->clcc_miss_count = 0;
    p->last_clcc_ms = now_ms();

    if (e->stat == 6) {
        if (!p->call_emitted && p->call_dir == MODEM_CALL_DIR_INCOMING &&
            !p->call_number[0] && p->parent->cfg.wait_caller_id) {
            LOG_ERR("serial",
                    "incoming call serial-%u ended before caller ID could be retrieved; no SIP call sent",
                    p->call_seq);
        }
        p->ring_pending_emit = false;
        p->call_active = false;
        p->call_emitted = false;
        p->call_state = MODEM_CALL_TERMINATED;
        emit_call(p, MODEM_CALL_TERMINATED, MODEM_CALL_REASON_NORMAL);
        return;
    }

    bool num_discovered = (e->number[0] && !p->call_number[0]);
    if (num_discovered)
        gsm_strlcpy(p->call_number, e->number, sizeof(p->call_number));

    enum modem_call_state new_st = p->call_state;
    switch (e->stat) {
    case 0: new_st = MODEM_CALL_ACTIVE;      break;
    case 1: new_st = MODEM_CALL_HELD;        break;
    case 2: new_st = MODEM_CALL_DIALING;     break;
    case 3: new_st = MODEM_CALL_RINGING_OUT; break;
    case 4:
    case 5: new_st = MODEM_CALL_RINGING_IN;  break;
    default: break;
    }

    if (p->ring_pending_emit) {
        if (p->call_number[0] || new_st != MODEM_CALL_RINGING_IN)
            p->ring_pending_emit = false;
        else
            return;
    }

    if (new_st != p->call_state || num_discovered || !p->call_emitted) {
        p->call_state = new_st;
        p->call_emitted = true;
        emit_call(p, new_st, MODEM_CALL_REASON_UNKNOWN);
    }
}
#endif

static void handle_urc_line(struct ser_priv *p, const char *line)
{
    if (p->expect_cmt_body) {
        p->expect_cmt_body = false;
#if GSM2SIP_ENABLE_SMS
        char id[32];
        snprintf(id, sizeof(id), "cmt-%u", ++p->sms_seq);
        receive_serial_sms(p, id, p->cmt_header, line, false);
#endif
        return;
    }

    /* The modem can retain direct SMS notifications across gateway restarts.
     * Consume the body even in voice-only builds so it cannot be parsed as AT. */
    if (strncmp(line, "+CMT:", 5) == 0) {
#if GSM2SIP_ENABLE_SMS
        gsm_strlcpy(p->cmt_header, line + 5, sizeof(p->cmt_header));
#endif
        p->expect_cmt_body = true;
        return;
    }

#if GSM2SIP_ENABLE_VOICE
    if (strcmp(line, "RING") == 0 || strncmp(line, "+CRING:", 7) == 0) {
        if (!p->call_active) {
            if (strncmp(line, "+CRING:", 7) == 0 &&
                !gsm_strcasestr(line + 7, "VOICE"))
                return;
            ++p->call_seq;
            p->call_active = true;
            p->call_emitted = false;
            p->call_dir = MODEM_CALL_DIR_INCOMING;
            p->call_state = MODEM_CALL_RINGING_IN;
            p->clcc_id = -1;
            p->call_number[0] = '\0';
            p->clcc_miss_count = 0;
            /* Defer emission briefly so an immediately following +CLIP populates caller ID */
            p->ring_pending_emit = true;
            p->ring_seen_ms = p->call_start_ms = p->last_clcc_ms = now_ms();
        }
        return;
    }

    if (strncmp(line, "+CLIP:", 6) == 0) {
        if (p->call_active && p->call_state != MODEM_CALL_RINGING_IN)
            return;
        if (!p->call_active)
            p->call_number[0] = '\0';
        char raw_num[64] = {0};
        parse_quoted_field(line + 6, raw_num, sizeof(raw_num), NULL);
        char dec_num[64] = {0};
        decode_call_number(p, raw_num, dec_num, sizeof(dec_num));
        bool had_number = p->call_number[0] != '\0';
        if (dec_num[0])
            gsm_strlcpy(p->call_number, dec_num, sizeof(p->call_number));
        if (!p->call_active) {
            ++p->call_seq;
            p->call_active = true;
            p->call_emitted = false;
            p->call_dir = MODEM_CALL_DIR_INCOMING;
            p->call_state = MODEM_CALL_RINGING_IN;
            p->clcc_id = -1;
            p->clcc_miss_count = 0;
            p->ring_pending_emit = true;
            p->ring_seen_ms = p->call_start_ms = p->last_clcc_ms = now_ms();
        }
        if (p->call_number[0] && (p->ring_pending_emit || !had_number)) {
            p->ring_pending_emit = false;
            p->call_emitted = true;
            emit_call(p, p->call_state, MODEM_CALL_REASON_UNKNOWN);
        }
        return;
    }

    if (strncmp(line, "+CLCC:", 6) == 0) {
        struct clcc_entry entry;
        if (parse_clcc_line(p, line, &entry))
            apply_clcc_update(p, &entry, false);
        return;
    }

    if (strcmp(line, "NO CARRIER") == 0 || strcmp(line, "BUSY") == 0 ||
        strcmp(line, "NO ANSWER") == 0 || strcmp(line, "NO DIALTONE") == 0 ||
        strncmp(line, "VOICE CALL: END", 15) == 0 ||
        strncmp(line, "^CEND:", 6) == 0) {
        p->ring_pending_emit = false;
        if (p->call_active) {
            if (!p->call_emitted && p->call_dir == MODEM_CALL_DIR_INCOMING &&
                !p->call_number[0] && p->parent->cfg.wait_caller_id) {
                LOG_ERR("serial",
                        "incoming call serial-%u ended before caller ID could be retrieved; no SIP call sent",
                        p->call_seq);
            }
            enum modem_call_reason reason = MODEM_CALL_REASON_NORMAL;
            if (strcmp(line, "BUSY") == 0)
                reason = MODEM_CALL_REASON_BUSY;
            else if (strcmp(line, "NO ANSWER") == 0)
                reason = MODEM_CALL_REASON_NO_ANSWER;
            else if (strcmp(line, "NO DIALTONE") == 0)
                reason = MODEM_CALL_REASON_ERROR;

            p->call_active = false;
            p->call_emitted = false;
            p->call_state = MODEM_CALL_TERMINATED;
            emit_call(p, MODEM_CALL_TERMINATED, reason);
        }
        return;
    }
#endif

    if (strncmp(line, "+CMTI:", 6) == 0) {
#if GSM2SIP_ENABLE_SMS
        char storage[8];
        const char *comma;
        parse_quoted_field(line + 6, storage, sizeof(storage), &comma);
        if (*comma == ',' && valid_sms_storage(storage)) {
            int idx;
            char extra;
            if (sscanf(comma + 1, " %d %c", &idx, &extra) == 1 && idx >= 0) {
                struct ser_cmd *cmd = calloc(1, sizeof(*cmd));
                if (cmd) {
                    cmd->type = SER_CMD_READ_CMGR;
                    cmd->idx = idx;
                    gsm_strlcpy(cmd->arg1, storage, sizeof(cmd->arg1));
                    push_cmd(p, cmd);
                }
            }
        }
#endif
        return;
    }

    if (strncmp(line, "+CREG:", 6) == 0 || strncmp(line, "+CEREG:", 7) == 0) {
        bool is_eps = (strncmp(line, "+CEREG:", 7) == 0);
        const char *colon = strchr(line, ':');
        if (colon) {
            int a = 0, b = -1;
            if (sscanf(colon + 1, " %d , %d", &a, &b) == 2 ||
                sscanf(colon + 1, " %d", &a) == 1) {
                int stat = (b >= 0) ? b : a;
                update_reg_state(p, is_eps, stat, true);
            }
        }
        return;
    }

    if (strncmp(line, "+CPIN:", 6) == 0) {
        if (strstr(line + 6, "READY")) {
            p->sim_ready_urc_seen = true;
            pthread_mutex_lock(&p->lock);
            enum modem_state st = p->info.state;
            pthread_mutex_unlock(&p->lock);
            if (!modem_state_is_operational(st))
                p->sim_reinit_pending = true;
        } else if (strstr(line + 6, "NOT INSERTED")) {
            pthread_mutex_lock(&p->lock);
            bool was_op = modem_state_is_operational(p->info.state);
            bool do_emit = false;
            if (was_op) {
                p->info.state = MODEM_STATE_NO_SIM;
                gsm_strlcpy(p->info.state_detail, "SIM card removed",
                            sizeof(p->info.state_detail));
                p->cs_reg_stat = 0;
                p->eps_reg_stat = 0;
                do_emit = p->init_done;
            }
            pthread_mutex_unlock(&p->lock);
            if (do_emit)
                emit_state(p);
        }
        return;
    }

    if (!p->waiting_at && is_foreign_at_response(line))
        warn_port_contention(p, line);
}

static bool is_call_final_result(const char *line)
{
    return strcmp(line, "NO CARRIER") == 0 ||
           strcmp(line, "BUSY") == 0 ||
           strcmp(line, "NO ANSWER") == 0 ||
           strcmp(line, "NO DIALTONE") == 0;
}

static bool is_unsolicited_line(const struct ser_priv *p, const char *line)
{
    if (strncmp(line, "+CREG:", 6) == 0)
        return !(p->at_cmd && strncmp(p->at_cmd, "AT+CREG?", 8) == 0);
    if (strncmp(line, "+CEREG:", 7) == 0)
        return !(p->at_cmd && strncmp(p->at_cmd, "AT+CEREG?", 9) == 0);
    if (strncmp(line, "+CLCC:", 6) == 0)
        return !(p->at_cmd && strcmp(p->at_cmd, "AT+CLCC") == 0);
    if (strncmp(line, "+CPIN:", 6) == 0)
        return !(p->at_cmd && strcmp(p->at_cmd, "AT+CPIN?") == 0);

    return strcmp(line, "RING") == 0 ||
           strncmp(line, "+CRING:", 7) == 0 ||
           strncmp(line, "+CLIP:", 6) == 0 ||
           is_call_final_result(line) ||
           strncmp(line, "VOICE CALL: END", 15) == 0 ||
           strncmp(line, "^CEND:", 6) == 0 ||
           strncmp(line, "+CMT:", 5) == 0 ||
           strncmp(line, "+CMTI:", 6) == 0;
}

static bool is_sms_prompt(const char *s)
{
    while (*s == ' ' || *s == '\t')
        ++s;
    if (*s != '>')
        return false;
    ++s;
    while (*s == ' ' || *s == '\t')
        ++s;
    return *s == '\0';
}

static void process_serial_line(struct ser_priv *p, const char *line)
{
    if (!*line && !p->expect_cmt_body
#if GSM2SIP_ENABLE_SMS
        && !p->at_cmgr_body
#endif
    )
        return;

    LOG_DBG("serial", "<< %s", line);

    /* Always deliver +CMT body line first */
    if (p->expect_cmt_body) {
        handle_urc_line(p, line);
        return;
    }

    if (p->waiting_at && !p->at_finished) {
#if GSM2SIP_ENABLE_SMS
        if (p->at_cmgr_body && p->at_cmgr_pdu && is_unsolicited_line(p, line)) {
            handle_urc_line(p, line);
            return;
        }
        if (p->at_cmgr_body) {
            p->at_cmgr_body = false;
            p->at_cmgr_body_seen = true;
            gsm_strlcpy(p->at_sms_text, line, sizeof(p->at_sms_text));
            return;
        }
#endif
        if (p->wait_prompt && is_sms_prompt(line)) {
            p->at_prompt_seen = true;
            p->at_finished = true;
            return;
        }
        if (strcmp(line, "OK") == 0) {
            p->at_ok = true;
            p->at_finished = true;
            return;
        }
        if (strcmp(line, "ERROR") == 0 ||
            strncmp(line, "+CME ERROR:", 11) == 0 ||
            strncmp(line, "+CMS ERROR:", 11) == 0) {
            if (p->at_line_count < 32)
                gsm_strlcpy(p->at_lines[p->at_line_count++], line,
                            sizeof(p->at_lines[0]));
            p->at_ok = false;
            p->at_finished = true;
            return;
        }
        if (is_unsolicited_line(p, line)) {
            handle_urc_line(p, line);
#if GSM2SIP_ENABLE_VOICE
            if (p->at_cmd &&
                (strncmp(p->at_cmd, "ATD", 3) == 0 || strcmp(p->at_cmd, "ATA") == 0) &&
                is_call_final_result(line)) {
                p->at_ok = false;
                p->at_finished = true;
            }
#endif
            return;
        }
#if GSM2SIP_ENABLE_SMS
        p->at_cmgr_body = strncmp(line, "+CMGR:", 6) == 0;
        size_t tpdu_len;
        p->at_cmgr_pdu = p->at_cmgr_body && parse_pdu_header(line + 6, true, &tpdu_len);
#endif
        if (p->at_line_count < 32) {
            gsm_strlcpy(p->at_lines[p->at_line_count++], line,
                        sizeof(p->at_lines[0]));
        }
        return;
    }

    handle_urc_line(p, line);
}

static void drain_serial_bytes(struct ser_priv *p, bool check_prompt)
{
    char tmp[512];
    for (;;) {
        ssize_t n = read(p->fd, tmp, sizeof(tmp));
        if (n <= 0)
            break;
        for (ssize_t i = 0; i < n; ++i) {
            char c = tmp[i];
            bool after_cr = p->after_cr;
            p->after_cr = c == '\r';
            if (c == '\n' && after_cr)
                continue;
            if (c == '\r' || c == '\n') {
                if (p->rx_overflow) {
                    LOG_WRN("serial", "discarded oversized modem line");
                    p->rxlen = 0;
                    p->rx_overflow = false;
                    p->expect_cmt_body = false;
#if GSM2SIP_ENABLE_SMS
                    p->at_cmgr_body = false;
#endif
                } else if (p->rxlen || p->expect_cmt_body
#if GSM2SIP_ENABLE_SMS
                           || p->at_cmgr_body
#endif
                ) {
                    p->rxbuf[p->rxlen] = '\0';
                    p->rxlen = 0;
                    process_serial_line(p, p->rxbuf);
                }
            } else if (p->rxlen + 1 < sizeof(p->rxbuf)) {
                p->rxbuf[p->rxlen++] = c;
            } else {
                p->rx_overflow = true;
            }
        }
    }

    if (check_prompt && p->wait_prompt && !p->at_finished &&
        !p->expect_cmt_body && p->rxlen >= 1) {
        p->rxbuf[p->rxlen] = '\0';
        if (is_sms_prompt(p->rxbuf)) {
            LOG_DBG("serial", "<< >");
            p->rxlen = 0;
            p->at_prompt_seen = true;
            p->at_finished = true;
        }
    }
}

static void drain_serial_quiet(struct ser_priv *p, int quiet_ms, int max_ms)
{
    drain_serial_bytes(p, false);
    long long deadline = now_ms() + max_ms;
    while (!p->stopping && !p->disconnected) {
        long long rem = deadline - now_ms();
        if (rem <= 0)
            break;
        int wait_ms = (rem < quiet_ms) ? (int)rem : quiet_ms;
        struct pollfd pfd = { .fd = p->fd, .events = POLLIN };
        int pr = poll(&pfd, 1, wait_ms);
        if (pr == 0)
            break;
        if (pr > 0 && (pfd.revents & POLLIN)) {
            drain_serial_bytes(p, false);
            continue;
        }
        if ((pr > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) ||
            (pr < 0 && errno != EINTR)) {
            p->disconnected = true;
            break;
        }
    }
}

static int run_at_cmd(struct ser_priv *p, const char *cmd, int timeout_ms,
                      bool expect_prompt)
{
    if (p->fd < 0)
        return -1;

    if (cmd)
        drain_serial_bytes(p, false);

    p->at_cmd = cmd;
    p->waiting_at = true;
    p->wait_prompt = expect_prompt;
    p->at_finished = false;
    p->at_ok = false;
    p->at_prompt_seen = false;
#if GSM2SIP_ENABLE_SMS
    p->at_cmgr_body = false;
    p->at_cmgr_body_seen = false;
#endif
    p->at_line_count = 0;

    if (cmd) {
        LOG_DBG("serial", ">> %s", cmd);
        size_t len = strlen(cmd);
        if (serial_write_all(p->fd, cmd, len) != 0 ||
            serial_write_all(p->fd, "\r", 1) != 0) {
            p->at_cmd = NULL;
            p->waiting_at = false;
            p->wait_prompt = false;
            return -1;
        }
    }

    long long deadline = now_ms() + timeout_ms;
    while (!p->at_finished && !p->stopping && !p->disconnected) {
        long long rem = deadline - now_ms();
        if (rem <= 0)
            break;
        struct pollfd pfd = { .fd = p->fd, .events = POLLIN };
        int pr = poll(&pfd, 1, (int)(rem > 200 ? 200 : rem));
        if (pr > 0 && (pfd.revents & POLLIN))
            drain_serial_bytes(p, expect_prompt);
        if ((pr > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) ||
            (pr < 0 && errno != EINTR)) {
            p->disconnected = true;
            break;
        }
#if GSM2SIP_ENABLE_VOICE
        if (p->call_state == MODEM_CALL_TERMINATED && cmd &&
            (strncmp(cmd, "ATD", 3) == 0 || strcmp(cmd, "ATA") == 0))
            break;
#endif
    }

    p->at_cmd = NULL;
    p->waiting_at = false;
    p->wait_prompt = false;
#if GSM2SIP_ENABLE_SMS
    p->at_cmgr_body = false;
#endif

    if (!p->at_finished) {
        LOG_WRN("serial", "AT timeout on '%s'", cmd ? cmd : "(payload)");
        return -1;
    }
    if (expect_prompt)
        return p->at_prompt_seen ? 0 : -1;
    return p->at_ok ? 0 : -1;
}

#if GSM2SIP_ENABLE_SMS
static int set_sms_mode(struct ser_priv *p, bool pdu)
{
    if (run_at_cmd(p, pdu ? "AT+CMGF=0" : "AT+CMGF=1", 1000, false) != 0)
        return -1;
    p->sms_pdu_mode = pdu;
    return 0;
}

static int set_sms_notifications(struct ser_priv *p, const char *cmd)
{
    if (run_at_cmd(p, cmd, 1000, false) != 0)
        return -1;
    p->sms_notifications = cmd;
    return 0;
}

static bool restore_sms_reception(struct ser_priv *p)
{
    if (!p->sms_pdu_supported)
        return true;
    if (!p->sms_pdu_mode && set_sms_mode(p, true) != 0) {
        LOG_WRN("serial", "could not restore SMS PDU mode");
        return false;
    }
    if (p->sms_receive_notifications && p->sms_notifications != p->sms_receive_notifications &&
        set_sms_notifications(p, p->sms_receive_notifications) != 0)
        LOG_WRN("serial", "could not restore direct SMS notifications");
    return true;
}
#endif

static const char *first_non_echo_line(const struct ser_priv *p, const char *cmd)
{
    for (int i = 0; i < p->at_line_count; ++i) {
        const char *ln = p->at_lines[i];
        if (!ln[0])
            continue;
        if (cmd && strcasecmp(ln, cmd) == 0)
            continue;
        return ln;
    }
    return NULL;
}

static bool query_sim_state(struct ser_priv *p)
{
    for (int attempt = 0; attempt < 3 && !p->stopping && !p->disconnected; ++attempt) {
        p->sim_ready_urc_seen = false;
        int rc = run_at_cmd(p, "AT+CPIN?", 1500, false);
        if (rc == 0) {
            const char *cpin_line = NULL;
            for (int i = 0; i < p->at_line_count; ++i) {
                if (strncmp(p->at_lines[i], "+CPIN:", 6) == 0) {
                    cpin_line = p->at_lines[i];
                    break;
                }
            }
            if (cpin_line) {
                if (strstr(cpin_line + 6, "READY"))
                    return true;
                bool not_inserted = gsm_strcasestr(cpin_line + 6, "NOT INSERTED") != NULL;
                pthread_mutex_lock(&p->lock);
                p->info.state = not_inserted ? MODEM_STATE_NO_SIM : MODEM_STATE_FAILED;
                gsm_strlcpy(p->info.state_detail,
                            not_inserted ? "SIM card not inserted" : "SIM PIN required or error",
                            sizeof(p->info.state_detail));
                pthread_mutex_unlock(&p->lock);
                return false;
            }

            warn_port_contention(p, "OK (missing +CPIN response)");
            drain_serial_quiet(p, 30, 120);
            if (p->sim_ready_urc_seen)
                return true;
            continue;
        }

        bool sim_busy = false;
        for (int i = 0; i < p->at_line_count; ++i) {
            if (gsm_strcasestr(p->at_lines[i], "busy") ||
                strstr(p->at_lines[i], "+CME ERROR: 14")) {
                sim_busy = true;
                break;
            }
        }
        if (sim_busy && attempt < 2) {
            drain_serial_quiet(p, 100, 100);
            continue;
        }

        pthread_mutex_lock(&p->lock);
        p->info.state = MODEM_STATE_NO_SIM;
        gsm_strlcpy(p->info.state_detail, "SIM card not inserted",
                    sizeof(p->info.state_detail));
        pthread_mutex_unlock(&p->lock);
        return false;
    }

    pthread_mutex_lock(&p->lock);
    p->info.state = MODEM_STATE_FAILED;
    gsm_strlcpy(p->info.state_detail, "no +CPIN response (serial port contested)",
                sizeof(p->info.state_detail));
    pthread_mutex_unlock(&p->lock);
    return false;
}

static bool configure_sim_and_network(struct ser_priv *p, bool emit_on_change)
{
    enum modem_state prev_state;
    char prev_detail[sizeof(p->info.state_detail)];
    pthread_mutex_lock(&p->lock);
    prev_state = p->info.state;
    gsm_strlcpy(prev_detail, p->info.state_detail, sizeof(prev_detail));
    pthread_mutex_unlock(&p->lock);

    if (!query_sim_state(p)) {
        if (emit_on_change) {
            pthread_mutex_lock(&p->lock);
            bool changed = (p->info.state != prev_state) ||
                           (strcmp(p->info.state_detail, prev_detail) != 0);
            pthread_mutex_unlock(&p->lock);
            if (changed)
                emit_state(p);
        }
        return false;
    }

    p->sim_reinit_pending = false;
    p->sim_ready_urc_seen = false;
#if GSM2SIP_ENABLE_SMS
    while (p->sms_assemblies)
        remove_sms_assembly(&p->sms_assemblies);
#endif

    /* Configure voice & SMS */
#if GSM2SIP_ENABLE_VOICE
    run_at_cmd(p, "AT+CLIP=1", 1000, false);
    run_at_cmd(p, "AT+CRC=1", 1000, false);
#endif
#if GSM2SIP_ENABLE_SMS
    bool text_mode = set_sms_mode(p, false) == 0;
#endif

    p->charset = CHARSET_GSM;
#if GSM2SIP_ENABLE_SMS
    p->cmgs_ascii_addr = false;
#endif
    if (run_at_cmd(p, "AT+CSCS=?", 1000, false) == 0) {
        const char *cscs_line = NULL;
        for (int i = 0; i < p->at_line_count; ++i) {
            if (strncmp(p->at_lines[i], "+CSCS:", 6) == 0) {
                cscs_line = p->at_lines[i];
                break;
            }
        }
        if (!cscs_line)
            cscs_line = first_non_echo_line(p, "AT+CSCS=?");
        if (cscs_line) {
            bool supports_ucs2 = strstr(cscs_line, "\"UCS2\"") != NULL;
            bool supports_utf8 = strstr(cscs_line, "\"UTF-8\"") != NULL;
            if (supports_ucs2 &&
                run_at_cmd(p, "AT+CSCS=\"UCS2\"", 1000, false) == 0) {
                p->charset = CHARSET_UCS2;
            } else if (supports_utf8 &&
                       run_at_cmd(p, "AT+CSCS=\"UTF-8\"", 1000, false) == 0) {
                p->charset = CHARSET_UTF8;
            } else {
                run_at_cmd(p, "AT+CSCS=\"GSM\"", 1000, false);
            }
        }
    }

#if GSM2SIP_ENABLE_SMS
    if (text_mode && p->charset == CHARSET_UCS2) {
        if (run_at_cmd(p, "AT+CSMP=17,167,0,8", 1000, false) != 0 &&
            run_at_cmd(p, "AT+CSMP=17,167,0,25", 1000, false) != 0)
            LOG_WRN("serial", "cannot configure UCS2 SMS text mode parameters (AT+CSMP)");
    }

    p->sms_pdu_supported = set_sms_mode(p, true) == 0;
    bool messaging = text_mode || p->sms_pdu_supported;
    p->sms_notifications = NULL;
    if (messaging) {
        if (!p->sms_pdu_supported)
            LOG_WRN("serial", "PDU mode unavailable; using legacy SMS text mode");
        bool prefer_stored = p->parent->cfg.delete_forwarded_sms;
        if (set_sms_notifications(p, prefer_stored ? sms_stored_notifications : sms_direct_notifications) != 0 &&
            set_sms_notifications(p, prefer_stored ? sms_direct_notifications : sms_stored_notifications) != 0)
            LOG_WRN("serial", "cannot configure incoming SMS notifications");
    }
    p->sms_receive_notifications = p->sms_notifications;
#else
    bool messaging = false;
#endif

    if (p->parent->cfg.serial_init_cmd[0])
        run_at_cmd(p, p->parent->cfg.serial_init_cmd, 1500, false);

    pthread_mutex_lock(&p->lock);
    p->info.state = MODEM_STATE_READY;
    p->info.has_messaging = messaging;
    gsm_strlcpy(p->info.state_detail, "ready", sizeof(p->info.state_detail));
    pthread_mutex_unlock(&p->lock);

    /* Query network registration & signal */
    if (run_at_cmd(p, "AT+CREG?", 1000, false) == 0) {
        for (int i = 0; i < p->at_line_count; ++i) {
            int n = 0, stat = 0;
            if (strncmp(p->at_lines[i], "+CREG:", 6) == 0 &&
                sscanf(p->at_lines[i] + 6, " %d , %d", &n, &stat) == 2) {
                update_reg_state(p, false, stat, false);
            }
        }
    }

    if (p->info.state != MODEM_STATE_REGISTERED &&
        run_at_cmd(p, "AT+CEREG?", 1000, false) == 0) {
        for (int i = 0; i < p->at_line_count; ++i) {
            int n = 0, stat = 0;
            if (strncmp(p->at_lines[i], "+CEREG:", 7) == 0 &&
                sscanf(p->at_lines[i] + 7, " %d , %d", &n, &stat) == 2) {
                update_reg_state(p, true, stat, false);
            }
        }
    }

    if (run_at_cmd(p, "AT+CSQ", 1000, false) == 0) {
        for (int i = 0; i < p->at_line_count; ++i) {
            int rssi = 99, ber = 99;
            if (sscanf(p->at_lines[i], "+CSQ: %d,%d", &rssi, &ber) >= 1 &&
                rssi >= 0 && rssi <= 31) {
                pthread_mutex_lock(&p->lock);
                p->info.signal_quality = (rssi * 100) / 31;
                pthread_mutex_unlock(&p->lock);
            }
        }
    }

    if (emit_on_change) {
        struct modem_info snap;
        pthread_mutex_lock(&p->lock);
        snap = p->info;
        pthread_mutex_unlock(&p->lock);
        LOG_INF("serial", "SIM ready on %s; modem configured (state=%s [%s])",
                snap.path_or_port, modem_state_str(snap.state), snap.state_detail);
        emit_state(p);
    }
    return true;
}

static void probe_modem_identity_and_sim(struct ser_priv *p)
{
    pthread_mutex_lock(&p->lock);
    gsm_strlcpy(p->info.backend_name, "Serial-AT", sizeof(p->info.backend_name));
    gsm_strlcpy(p->info.path_or_port, p->parent->cfg.serial_port,
                sizeof(p->info.path_or_port));
    p->info.state = MODEM_STATE_INITIALIZING;
    p->info.has_voice = GSM2SIP_ENABLE_VOICE ? true : false;
    p->info.has_messaging = GSM2SIP_ENABLE_SMS ? true : false;
    pthread_mutex_unlock(&p->lock);

    /* Basic AT sync */
    int ok = -1;
    for (int i = 0; i < 3 && !p->stopping; ++i) {
        if (run_at_cmd(p, "AT", 1000, false) == 0) {
            ok = 0;
            break;
        }
    }
    if (ok != 0) {
        pthread_mutex_lock(&p->lock);
        p->info.state = MODEM_STATE_FAILED;
        gsm_strlcpy(p->info.state_detail, "modem did not respond to AT",
                    sizeof(p->info.state_detail));
        pthread_mutex_unlock(&p->lock);
        return;
    }

    run_at_cmd(p, "ATE0", 1000, false);
    run_at_cmd(p, "AT+CMEE=2", 1000, false);

    if (run_at_cmd(p, "AT+CGMI", 1000, false) == 0) {
        const char *ln = first_non_echo_line(p, "AT+CGMI");
        if (ln) {
            pthread_mutex_lock(&p->lock);
            gsm_strlcpy(p->info.manufacturer, ln, sizeof(p->info.manufacturer));
            pthread_mutex_unlock(&p->lock);
        }
    }
    if (run_at_cmd(p, "AT+CGMM", 1000, false) == 0) {
        const char *ln = first_non_echo_line(p, "AT+CGMM");
        if (ln) {
            pthread_mutex_lock(&p->lock);
            gsm_strlcpy(p->info.model, ln, sizeof(p->info.model));
            pthread_mutex_unlock(&p->lock);
        }
    }
    if (run_at_cmd(p, "AT+CGMR", 1000, false) == 0) {
        const char *ln = first_non_echo_line(p, "AT+CGMR");
        if (ln) {
            pthread_mutex_lock(&p->lock);
            gsm_strlcpy(p->info.revision, ln, sizeof(p->info.revision));
            pthread_mutex_unlock(&p->lock);
        }
    }
    if (run_at_cmd(p, "AT+CGSN", 1000, false) == 0) {
        const char *line = first_non_echo_line(p, "AT+CGSN");
        if (line) {
            if (strncmp(line, "+CGSN:", 6) == 0)
                line += 6;
            char imei[64] = {0};
            parse_quoted_field(line, imei, sizeof(imei), NULL);
            size_t ilen = strlen(imei);
            while (ilen > 0 && isspace((unsigned char)imei[ilen - 1]))
                imei[--ilen] = '\0';
            pthread_mutex_lock(&p->lock);
            gsm_strlcpy(p->info.imei, imei, sizeof(p->info.imei));
            pthread_mutex_unlock(&p->lock);
        }
    }

    configure_sim_and_network(p, false);
    p->last_sim_retry_ms = now_ms();
}

#if GSM2SIP_ENABLE_VOICE
static void poll_clcc(struct ser_priv *p)
{
    drain_serial_bytes(p, false);
    if (!p->call_active)
        return;

    /* Some modems delay the CLCC reply while delivering SMS notifications.
     * Keep the transaction open so its final OK stays with this poll. */
    int rc = run_at_cmd(p, "AT+CLCC", CALL_CLCC_REPLY_TIMEOUT_MS, false);
    p->last_clcc_ms = now_ms();
    if (rc != 0 || !p->call_active)
        return;

    bool found = false;
    bool saw_foreign = false;
    int matched_id = -1;
    struct clcc_entry last_entry;
    memset(&last_entry, 0, sizeof(last_entry));
    int expected_dir = (p->call_dir == MODEM_CALL_DIR_INCOMING) ? 1 : 0;

    for (int i = 0; i < p->at_line_count; ++i) {
        if (strncmp(p->at_lines[i], "+CLCC:", 6) != 0) {
            saw_foreign = true;
            warn_port_contention(p, p->at_lines[i]);
            continue;
        }
        struct clcc_entry entry;
        if (!parse_clcc_line(p, p->at_lines[i], &entry))
            continue;
        if (entry.mode != 0 || entry.dir != expected_dir)
            continue;
        if (p->clcc_id >= 0) {
            if (entry.id != p->clcc_id)
                continue;
        } else if (found && entry.id != matched_id) {
            continue;
        }

        if (!found) {
            found = true;
            matched_id = entry.id;
            last_entry = entry;
        } else {
            char prev_num[64];
            gsm_strlcpy(prev_num, last_entry.number, sizeof(prev_num));
            last_entry = entry;
            if (!last_entry.number[0] && prev_num[0])
                gsm_strlcpy(last_entry.number, prev_num, sizeof(last_entry.number));
        }
    }

    if (!found) {
        if (saw_foreign)
            return;
        p->clcc_miss_count++;
        bool in_setup_grace = (p->clcc_id < 0 &&
                               (now_ms() - p->call_start_ms) < CALL_CLCC_SETUP_GRACE_MS);
        if (p->clcc_miss_count >= 2 && !in_setup_grace) {
            if (!p->call_emitted && p->call_dir == MODEM_CALL_DIR_INCOMING &&
                !p->call_number[0] && p->parent->cfg.wait_caller_id) {
                LOG_ERR("serial",
                        "incoming call serial-%u ended before caller ID could be retrieved; no SIP call sent",
                        p->call_seq);
            }
            p->ring_pending_emit = false;
            p->call_active = false;
            p->call_emitted = false;
            p->call_state = MODEM_CALL_TERMINATED;
            emit_call(p, MODEM_CALL_TERMINATED, MODEM_CALL_REASON_NORMAL);
        }
        return;
    }

    apply_clcc_update(p, &last_entry, true);
}
#endif

#if GSM2SIP_ENABLE_SMS
static int select_sms_storage(struct ser_priv *p, const char *storage)
{
    char cmd[24];
    snprintf(cmd, sizeof(cmd), "AT+CPMS=\"%.2s\"", storage);
    return run_at_cmd(p, cmd, 2000, false);
}

static void handle_cmgr_cmd(struct ser_priv *p, const char *storage, int idx)
{
    char cmd[32];
    snprintf(cmd, sizeof(cmd), "AT+CMGR=%d", idx);
    if (!restore_sms_reception(p) || select_sms_storage(p, storage) != 0 ||
        run_at_cmd(p, cmd, 3000, false) != 0) {
        LOG_ERR("serial", "failed to read stored SMS %.2s:%d via AT+CMGR", storage, idx);
        return;
    }

    if (!p->at_cmgr_body_seen)
        return;
    for (int i = 0; i < p->at_line_count; ++i) {
        if (strncmp(p->at_lines[i], "+CMGR:", 6) == 0) {
            char id[32];
            snprintf(id, sizeof(id), "%.2s:%d", storage, idx);
            receive_serial_sms(p, id, p->at_lines[i] + 6, p->at_sms_text, true);
            break;
        }
    }
}

static void cancel_sms_prompt(struct ser_priv *p)
{
    uint8_t esc = 0x1B;
    if (serial_write_all(p->fd, &esc, 1) != 0)
        return;

    p->at_cmd = NULL;
    p->waiting_at = true;
    p->wait_prompt = false;
    p->at_finished = false;
    p->at_line_count = 0;

    long long deadline = now_ms() + 300;
    while (!p->at_finished && !p->stopping && !p->disconnected) {
        long long rem = deadline - now_ms();
        if (rem <= 0)
            break;
        struct pollfd pfd = { .fd = p->fd, .events = POLLIN };
        int pr = poll(&pfd, 1, (int)rem);
        if (pr > 0 && (pfd.revents & POLLIN)) {
            drain_serial_bytes(p, false);
        } else if (pr <= 0) {
            if (pr < 0 && errno == EINTR)
                continue;
            if (pr < 0)
                p->disconnected = true;
            break;
        }
    }

    p->waiting_at = false;
}

static void handle_sms_send_cmd(struct ser_priv *p, struct ser_cmd *cmd)
{
    struct modem_sms_result res;
    memset(&res, 0, sizeof(res));
    res.tx_ctx = cmd->tx_ctx;

    char at_cmgs[320];
    char payload[SERIAL_LINE_CAPACITY];

    if (p->charset == CHARSET_UCS2) {
        if (gsm_utf8_to_ucs2_hex(cmd->arg2, payload, sizeof(payload)) != 0) {
            gsm_strlcpy(res.error_msg, "UCS2 encoding failed", sizeof(res.error_msg));
            goto done;
        }
        if (!p->cmgs_ascii_addr) {
            char num_hex[256];
            if (gsm_utf8_to_ucs2_hex(cmd->arg1, num_hex, sizeof(num_hex)) != 0) {
                gsm_strlcpy(res.error_msg, "UCS2 encoding failed", sizeof(res.error_msg));
                goto done;
            }
            snprintf(at_cmgs, sizeof(at_cmgs), "AT+CMGS=\"%s\"", num_hex);
        } else {
            snprintf(at_cmgs, sizeof(at_cmgs), "AT+CMGS=\"%s\"", cmd->arg1);
        }
    } else {
        if (strpbrk(cmd->arg2, "\x1A\x1B")) {
            gsm_strlcpy(res.error_msg, "SMS contains a modem control character",
                        sizeof(res.error_msg));
            goto done;
        }
        snprintf(at_cmgs, sizeof(at_cmgs), "AT+CMGS=\"%s\"", cmd->arg1);
        gsm_strlcpy(payload, cmd->arg2, sizeof(payload));
    }

    if (p->sms_pdu_supported) {
        /* Stored notifications can be read in PDU mode once CMGS finishes. */
        if (p->sms_notifications != sms_stored_notifications &&
            set_sms_notifications(p, sms_stored_notifications) != 0)
            LOG_WRN("serial", "cannot switch to stored SMS notifications during text-mode send");
        if (set_sms_mode(p, false) != 0) {
            gsm_strlcpy(res.error_msg, "could not enable SMS text mode", sizeof(res.error_msg));
            goto done;
        }
    }

    int prompt_rc = run_at_cmd(p, at_cmgs, 5000, true);
    if (prompt_rc != 0 && p->charset == CHARSET_UCS2 &&
        !p->cmgs_ascii_addr && p->at_finished && !p->at_prompt_seen) {
        snprintf(at_cmgs, sizeof(at_cmgs), "AT+CMGS=\"%s\"", cmd->arg1);
        prompt_rc = run_at_cmd(p, at_cmgs, 5000, true);
        if (prompt_rc == 0) {
            p->cmgs_ascii_addr = true;
            LOG_INF("serial", "modem expects ASCII destination address for AT+CMGS in UCS2 mode");
        }
    }
    if (prompt_rc != 0) {
        gsm_strlcpy(res.error_msg,
                    p->at_line_count > 0 ? p->at_lines[0] : "did not receive AT+CMGS prompt",
                    sizeof(res.error_msg));
        if (!p->at_finished)
            cancel_sms_prompt(p);
        LOG_ERR("serial", "SMS send to '%s' failed: %s",
                cmd->arg1, res.error_msg);
        goto done;
    }

    size_t plen = strlen(payload);
    if (serial_write_all(p->fd, payload, plen) != 0 ||
        serial_write_all(p->fd, "\x1A", 1) != 0) {
        gsm_strlcpy(res.error_msg, "serial write failed", sizeof(res.error_msg));
        cancel_sms_prompt(p);
        goto done;
    }

    if (run_at_cmd(p, NULL, 30000, false) == 0) {
        res.success = true;
        LOG_INF("serial", "SMS sent to '%s'", cmd->arg1);
    } else {
        gsm_strlcpy(res.error_msg,
                    p->at_line_count > 0 ? p->at_lines[0] : "AT+CMGS failed",
                    sizeof(res.error_msg));
        LOG_ERR("serial", "SMS send to '%s' failed: %s",
                cmd->arg1, res.error_msg);
    }

done:
    if (!p->stopping && !p->disconnected)
        restore_sms_reception(p);
    if (p->parent->cbs.on_sms_sent)
        p->parent->cbs.on_sms_sent(&res, p->parent->cbs.userdata);
}
#endif

static void exec_cmd(struct ser_priv *p, struct ser_cmd *cmd)
{
#if GSM2SIP_ENABLE_VOICE
    if (cmd->type == SER_CMD_ACCEPT || cmd->type == SER_CMD_HANGUP ||
        cmd->type == SER_CMD_DTMF) {
        char id[32];
        snprintf(id, sizeof(id), "serial-%u", p->call_seq);
        if (!p->call_active || (cmd->arg1[0] && strcmp(id, cmd->arg1) != 0))
            return;
    }
#endif

    switch (cmd->type) {
#if GSM2SIP_ENABLE_VOICE
    case SER_CMD_DIAL: {
        drain_serial_bytes(p, false);
        if (p->call_active) {
            struct modem_call_event ev = {
                .dir = MODEM_CALL_DIR_OUTGOING,
                .state = MODEM_CALL_TERMINATED,
                .reason = MODEM_CALL_REASON_BUSY
            };
            gsm_strlcpy(ev.number, cmd->arg1, sizeof(ev.number));
            if (p->parent->cbs.on_call_event)
                p->parent->cbs.on_call_event(&ev, p->parent->cbs.userdata);
            break;
        }
        char at[160];
        unsigned int seq = ++p->call_seq;
        p->ring_pending_emit = false;
        p->call_active = true;
        p->call_emitted = false;
        p->call_dir = MODEM_CALL_DIR_OUTGOING;
        p->call_state = MODEM_CALL_DIALING;
        p->clcc_id = -1;
        gsm_strlcpy(p->call_number, cmd->arg1, sizeof(p->call_number));
        p->clcc_miss_count = 0;
        p->call_start_ms = p->last_clcc_ms = now_ms();

        snprintf(at, sizeof(at), "ATD%s;", cmd->arg1);
        int rc = run_at_cmd(p, at, 5000, false);
        if (!p->call_active || p->call_seq != seq)
            break;
        if (rc != 0) {
            p->call_active = false;
            p->call_emitted = false;
            p->call_state = MODEM_CALL_TERMINATED;
            emit_call(p, MODEM_CALL_TERMINATED, MODEM_CALL_REASON_ERROR);
        } else {
            p->call_start_ms = p->last_clcc_ms = now_ms();
            if (!p->call_emitted) {
                p->call_emitted = true;
                emit_call(p, p->call_state, MODEM_CALL_REASON_UNKNOWN);
            }
        }
        break;
    }
    case SER_CMD_ACCEPT: {
        if (p->call_state != MODEM_CALL_RINGING_IN)
            break;
        unsigned int seq = p->call_seq;
        p->ring_pending_emit = false;
        int rc = run_at_cmd(p, "ATA", 3000, false);
        if (!p->call_active || p->call_seq != seq ||
            p->call_state == MODEM_CALL_ACTIVE || p->call_state == MODEM_CALL_HELD)
            break;
        if (rc == 0) {
            p->call_state = MODEM_CALL_ACTIVE;
            emit_call(p, MODEM_CALL_ACTIVE, MODEM_CALL_REASON_UNKNOWN);
        } else {
            p->call_active = false;
            p->call_emitted = false;
            p->call_state = MODEM_CALL_TERMINATED;
            emit_call(p, MODEM_CALL_TERMINATED, MODEM_CALL_REASON_ERROR);
        }
        break;
    }
    case SER_CMD_HANGUP: {
        unsigned int seq = p->call_seq;
        int rc = run_at_cmd(p, "AT+CHUP", 2000, false);
        if (rc != 0 && p->call_active && p->call_seq == seq)
            rc = run_at_cmd(p, "ATH", 2000, false);
        if (p->call_active && p->call_seq == seq) {
            if (rc != 0) {
                LOG_WRN("serial", "hangup failed for serial-%u; continuing to monitor call state", seq);
                break;
            }
            p->ring_pending_emit = false;
            p->call_active = false;
            p->call_emitted = false;
            p->call_state = MODEM_CALL_TERMINATED;
            emit_call(p, MODEM_CALL_TERMINATED, MODEM_CALL_REASON_NORMAL);
        }
        break;
    }
    case SER_CMD_DTMF: {
        char at[32];
        snprintf(at, sizeof(at), "AT+VTS=\"%c\"", cmd->ch);
        if (run_at_cmd(p, at, 1500, false) != 0) {
            snprintf(at, sizeof(at), "AT+VTS=%c", cmd->ch);
            run_at_cmd(p, at, 1500, false);
        }
        break;
    }
#endif
#if GSM2SIP_ENABLE_SMS
    case SER_CMD_SMS_SEND:
        handle_sms_send_cmd(p, cmd);
        break;
    case SER_CMD_SMS_DELETE: {
        char at[160];
        if (select_sms_storage(p, cmd->arg1) == 0) {
            snprintf(at, sizeof(at), "AT+CMGD=%s", cmd->arg1 + 3);
            if (run_at_cmd(p, at, 2000, false) != 0)
                LOG_WRN("serial", "failed to delete SMS '%s'", cmd->arg1);
        }
        break;
    }
    case SER_CMD_READ_CMGR:
        handle_cmgr_cmd(p, cmd->arg1, cmd->idx);
        break;
#endif
    }
}

static struct ser_cmd *pop_cmd(struct ser_priv *p)
{
    pthread_mutex_lock(&p->lock);
    struct ser_cmd *cmd = p->cmd_head;
    if (cmd) {
        p->cmd_head = cmd->next;
        if (!p->cmd_head)
            p->cmd_tail = NULL;
    }
    pthread_mutex_unlock(&p->lock);
    return cmd;
}

static void *serial_thread_main(void *arg)
{
    struct ser_priv *p = arg;

    probe_modem_identity_and_sim(p);

    struct modem_info snap;
    pthread_mutex_lock(&p->lock);
    snap = p->info;
    p->init_done = true;
    p->init_rc = (p->disconnected || (snap.state == MODEM_STATE_FAILED &&
                  snap.model[0] == '\0' && snap.imei[0] == '\0')) ? -1 : 0;
    pthread_cond_signal(&p->init_cond);
    pthread_mutex_unlock(&p->lock);

    if (p->init_rc != 0)
        return NULL;

    LOG_INF("serial", "attached %s (%s %s, IMEI=%s, state=%s [%s])",
            snap.path_or_port,
            snap.manufacturer[0] ? snap.manufacturer : "unknown",
            snap.model[0] ? snap.model : "unknown",
            snap.imei[0] ? snap.imei : "unknown",
            modem_state_str(snap.state),
            snap.state_detail);
    emit_state(p);

    while (!p->stopping && !p->disconnected) {
        struct pollfd pfds[2] = {
            { .fd = p->fd,           .events = POLLIN },
            { .fd = p->wake_pipe[0], .events = POLLIN }
        };
#if GSM2SIP_ENABLE_VOICE
        int timeout = p->ring_pending_emit ? 40 : (p->call_active ? 200 : 1000);
#else
        int timeout = 1000;
#endif
        int pr = poll(pfds, 2, timeout);
        if (pr < 0) {
            if (errno == EINTR)
                continue;
            p->disconnected = true;
            break;
        }

        if (pfds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
            p->disconnected = true;
            break;
        }

        if (pfds[1].revents & POLLIN) {
            uint8_t drain[64];
            while (read(p->wake_pipe[0], drain, sizeof(drain)) > 0) {}
        }

        if (pfds[0].revents & POLLIN)
            drain_serial_bytes(p, false);

#if GSM2SIP_ENABLE_SMS
        expire_sms_assemblies(p, now_ms());
#endif

#if GSM2SIP_ENABLE_VOICE
        if (p->ring_pending_emit && now_ms() - p->ring_seen_ms >= 150) {
            p->ring_pending_emit = false;
            if (p->call_active) {
                poll_clcc(p);
                if (p->call_active && !p->call_emitted) {
                    p->call_emitted = true;
                    emit_call(p, p->call_state, MODEM_CALL_REASON_UNKNOWN);
                }
            }
        }
#endif

        struct ser_cmd *cmd;
        while (!p->stopping && !p->disconnected && (cmd = pop_cmd(p)) != NULL) {
            exec_cmd(p, cmd);
            free(cmd);
        }

        if (!p->stopping && !p->disconnected
#if GSM2SIP_ENABLE_VOICE
            && !p->call_active
#endif
        ) {
            pthread_mutex_lock(&p->lock);
            enum modem_state cur_state = p->info.state;
            pthread_mutex_unlock(&p->lock);
            if (p->sim_reinit_pending ||
                (!modem_state_is_operational(cur_state) &&
                 now_ms() - p->last_sim_retry_ms >= 5000)) {
                p->sim_reinit_pending = false;
                p->last_sim_retry_ms = now_ms();
                configure_sim_and_network(p, true);
            }
        }

#if GSM2SIP_ENABLE_VOICE
        if (!p->stopping && !p->disconnected && p->call_active && !p->ring_pending_emit) {
            long long clcc_interval = (p->call_dir == MODEM_CALL_DIR_INCOMING && !p->call_number[0])
                ? 250 : 350;
            if (now_ms() - p->last_clcc_ms >= clcc_interval)
                poll_clcc(p);
        }
#endif
    }

    if (p->disconnected) {
        pthread_mutex_lock(&p->lock);
        p->info.state = MODEM_STATE_DISCONNECTED;
        gsm_strlcpy(p->info.state_detail, "serial port disconnected",
                    sizeof(p->info.state_detail));
        pthread_mutex_unlock(&p->lock);
        emit_state(p);

        struct ser_cmd *cmd;
        while ((cmd = pop_cmd(p))) {
#if GSM2SIP_ENABLE_SMS
            if (cmd->type == SER_CMD_SMS_SEND && p->parent->cbs.on_sms_sent) {
                struct modem_sms_result res = {
                    .tx_ctx = cmd->tx_ctx, .error_msg = "serial port disconnected"
                };
                p->parent->cbs.on_sms_sent(&res, p->parent->cbs.userdata);
            }
#endif
            free(cmd);
        }
    }

    return NULL;
}

static int serial_start(struct modem *m)
{
    struct ser_priv *p = m->priv;
    if (p->started)
        return 0;

    p->fd = open_serial(m->cfg.serial_port, m->cfg.serial_baud);
    if (p->fd < 0)
        return -1;

    if (pipe2(p->wake_pipe, O_NONBLOCK | O_CLOEXEC) != 0) {
        close(p->fd);
        p->fd = -1;
        return -1;
    }

    p->init_done = false;
    p->init_rc = -1;
    p->stopping = false;
    p->disconnected = false;

    if (pthread_create(&p->thread, NULL, serial_thread_main, p) != 0) {
        close(p->wake_pipe[0]);
        close(p->wake_pipe[1]);
        close(p->fd);
        p->fd = -1;
        return -1;
    }
    p->started = true;

    pthread_mutex_lock(&p->lock);
    while (!p->init_done)
        pthread_cond_wait(&p->init_cond, &p->lock);
    int rc = p->init_rc;
    pthread_mutex_unlock(&p->lock);

    if (rc != 0) {
        p->stopping = true;
        pthread_join(p->thread, NULL);
        p->started = false;
        close(p->wake_pipe[0]);
        close(p->wake_pipe[1]);
        close(p->fd);
        p->fd = -1;
    }
    return rc;
}

static void serial_stop(struct modem *m)
{
    struct ser_priv *p = m->priv;
    if (!p || !p->started)
        return;

    p->stopping = true;
    wake_worker(p);
    pthread_join(p->thread, NULL);
    p->started = false;

    if (p->wake_pipe[0] >= 0) close(p->wake_pipe[0]);
    if (p->wake_pipe[1] >= 0) close(p->wake_pipe[1]);
    if (p->fd >= 0) close(p->fd);
    p->wake_pipe[0] = p->wake_pipe[1] = p->fd = -1;

    struct ser_cmd *c;
    while ((c = pop_cmd(p)) != NULL)
        free(c);
}

static void serial_destroy_impl(struct modem *m)
{
    if (!m)
        return;
    struct ser_priv *p = m->priv;
    if (p) {
#if GSM2SIP_ENABLE_SMS
        while (p->sms_assemblies)
            remove_sms_assembly(&p->sms_assemblies);
#endif
        pthread_cond_destroy(&p->init_cond);
        pthread_mutex_destroy(&p->lock);
        free(p);
    }
    free(m);
}

static void serial_get_info_impl(struct modem *m, struct modem_info *out)
{
    struct ser_priv *p = m->priv;
    pthread_mutex_lock(&p->lock);
    *out = p->info;
    pthread_mutex_unlock(&p->lock);
}

static int queue_simple(struct modem *m, enum ser_cmd_type t,
                        const char *a1, const char *a2, char ch, void *tx_ctx)
{
    struct ser_priv *p = m->priv;
    if (!p || !p->started || p->stopping || p->disconnected)
        return -1;
    struct ser_cmd *cmd = calloc(1, sizeof(*cmd));
    if (!cmd)
        return -1;
    cmd->type = t;
    if (gsm_strlcpy(cmd->arg1, a1, sizeof(cmd->arg1)) >= sizeof(cmd->arg1) ||
        gsm_strlcpy(cmd->arg2, a2, sizeof(cmd->arg2)) >= sizeof(cmd->arg2)) {
        free(cmd);
        return -1;
    }
    cmd->ch = ch;
    cmd->tx_ctx = tx_ctx;
    return push_cmd(p, cmd);
}

#if GSM2SIP_ENABLE_VOICE
static int serial_dial_impl(struct modem *m, const char *number)
{
    return queue_simple(m, SER_CMD_DIAL, number, NULL, 0, NULL);
}

static int serial_accept_impl(struct modem *m, const char *call_id)
{
    return queue_simple(m, SER_CMD_ACCEPT, call_id, NULL, 0, NULL);
}

static int serial_hangup_impl(struct modem *m, const char *call_id)
{
    return queue_simple(m, SER_CMD_HANGUP, call_id, NULL, 0, NULL);
}

static int serial_hangup_all_impl(struct modem *m)
{
    return serial_hangup_impl(m, NULL);
}

static int serial_dtmf_impl(struct modem *m, const char *call_id, char digit)
{
    return queue_simple(m, SER_CMD_DTMF, call_id, NULL, digit, NULL);
}
#endif

#if GSM2SIP_ENABLE_SMS
static int serial_sms_send_impl(struct modem *m, const char *number,
                                const char *text, void *tx_ctx)
{
    return queue_simple(m, SER_CMD_SMS_SEND, number, text, 0, tx_ctx);
}

static int serial_sms_delete_impl(struct modem *m, const char *sms_id)
{
    if (strncmp(sms_id, "cmt-", 4) == 0)
        return 0; /* Direct-delivery SMS has no storage index. */
    int err = 0;
    const char *next;
    do {
        next = strchr(sms_id, ',');
        size_t len = next ? (size_t)(next - sms_id) : strlen(sms_id);
        char id[32];
        if (len < 4 || len >= sizeof(id))
            return -1;
        memcpy(id, sms_id, len);
        id[len] = '\0';
        const char storage[] = { id[0], id[1], '\0' };
        if (!valid_sms_storage(storage) || id[2] != ':' || id[3 + strspn(id + 3, "0123456789")])
            return -1;
        if (queue_simple(m, SER_CMD_SMS_DELETE, id, NULL, 0, NULL) != 0)
            err = -1;
        if (next)
            sms_id = next + 1;
    } while (next);
    return err;
}
#endif

static const struct modem_ops serial_ops = {
    .start           = serial_start,
    .stop            = serial_stop,
    .destroy         = serial_destroy_impl,
    .get_info        = serial_get_info_impl,
#if GSM2SIP_ENABLE_VOICE
    .call_dial       = serial_dial_impl,
    .call_accept     = serial_accept_impl,
    .call_hangup     = serial_hangup_impl,
    .call_hangup_all = serial_hangup_all_impl,
    .call_send_dtmf  = serial_dtmf_impl,
#endif
#if GSM2SIP_ENABLE_SMS
    .sms_send        = serial_sms_send_impl,
    .sms_delete      = serial_sms_delete_impl,
#endif
};

struct modem *modem_serial_create(const struct gsm2sip_config *cfg,
                                  const struct modem_callbacks *cbs)
{
    struct modem *m = calloc(1, sizeof(*m));
    struct ser_priv *p = calloc(1, sizeof(*p));
    if (!m || !p) {
        free(m);
        free(p);
        return NULL;
    }

    pthread_mutex_init(&p->lock, NULL);
    pthread_cond_init(&p->init_cond, NULL);
    atomic_init(&p->stopping, false);
    atomic_init(&p->disconnected, false);
    p->parent = m;
    p->fd = -1;
    p->wake_pipe[0] = p->wake_pipe[1] = -1;
    gsm_strlcpy(p->info.backend_name, "Serial-AT", sizeof(p->info.backend_name));
    gsm_strlcpy(p->info.path_or_port, cfg->serial_port,
                sizeof(p->info.path_or_port));
    p->info.signal_quality = -1;
    p->info.state = MODEM_STATE_DISCONNECTED;

    m->ops = &serial_ops;
    m->cfg = *cfg;
    if (cbs)
        m->cbs = *cbs;
    m->priv = p;
    return m;
}
