#include "modem/modem.h"
#include "common/log.h"
#include "common/strutil.h"

#include <re.h>

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#if GSM2SIP_ENABLE_VOICE
enum { ANSWER_DELAY_MS = 500 };
#endif

struct dummy_modem {
    struct re_fhs *input;
#if GSM2SIP_ENABLE_VOICE
    struct tmr answer_timer;
    struct modem_call_event call;
    unsigned int call_count;
#endif
#if GSM2SIP_ENABLE_SMS
    unsigned int sms_count;
#endif
    char command[GSM_SMS_TEXT_CAPACITY + 128];
    size_t command_length;
    bool discard_command;
};

#if GSM2SIP_ENABLE_VOICE
static void change_call_state(struct modem *m, enum modem_call_state state)
{
    struct dummy_modem *d = m->priv;
    d->call.state = state;
    d->call.reason = state == MODEM_CALL_TERMINATED
        ? MODEM_CALL_REASON_NORMAL : MODEM_CALL_REASON_UNKNOWN;
    if (m->cbs.on_call_event)
        m->cbs.on_call_event(&d->call, m->cbs.userdata);
}

static bool start_call(struct modem *m, const char *number, enum modem_call_dir dir)
{
    struct dummy_modem *d = m->priv;
    if (d->call.call_id[0])
        return false;

    snprintf(d->call.call_id, sizeof(d->call.call_id), "dummy-%u", ++d->call_count);
    gsm_strlcpy(d->call.number, number, sizeof(d->call.number));
    d->call.dir = dir;
    return true;
}

static void answer_outgoing(void *arg)
{
    change_call_state(arg, MODEM_CALL_ACTIVE);
}

static int dummy_dial(struct modem *m, const char *number)
{
    struct dummy_modem *d = m->priv;
    if (!start_call(m, number, MODEM_CALL_DIR_OUTGOING))
        return -1;
    LOG_INF("dummy", "simulating outgoing call to '%s'", number);
    change_call_state(m, MODEM_CALL_DIALING);
    change_call_state(m, MODEM_CALL_RINGING_OUT);
    tmr_start(&d->answer_timer, ANSWER_DELAY_MS, answer_outgoing, m);
    return 0;
}

static int dummy_accept(struct modem *m, const char *call_id)
{
    struct dummy_modem *d = m->priv;
    if (!call_id || strcmp(d->call.call_id, call_id) ||
        d->call.state != MODEM_CALL_RINGING_IN)
        return -1;
    change_call_state(m, MODEM_CALL_ACTIVE);
    return 0;
}

static int dummy_hangup(struct modem *m, const char *call_id)
{
    struct dummy_modem *d = m->priv;
    if (!d->call.call_id[0] || (call_id && strcmp(d->call.call_id, call_id)))
        return -1;
    tmr_cancel(&d->answer_timer);
    change_call_state(m, MODEM_CALL_TERMINATED);
    memset(&d->call, 0, sizeof(d->call));
    return 0;
}

static int dummy_hangup_all(struct modem *m)
{
    return dummy_hangup(m, NULL);
}

static int dummy_dtmf(struct modem *m, const char *call_id, char digit)
{
    struct dummy_modem *d = m->priv;
    if (!call_id || strcmp(d->call.call_id, call_id) || d->call.state != MODEM_CALL_ACTIVE)
        return -1;
    LOG_INF("dummy", "simulating outgoing DTMF '%c'", digit);
    return 0;
}
#endif

#if GSM2SIP_ENABLE_SMS
static int dummy_sms_send(struct modem *m, const char *number, const char *text, void *tx_ctx)
{
    (void)number;
    (void)text;
    struct modem_sms_result result = { .tx_ctx = tx_ctx, .success = true };
    if (m->cbs.on_sms_sent)
        m->cbs.on_sms_sent(&result, m->cbs.userdata);
    return 0;
}

static int dummy_sms_delete(struct modem *m, const char *sms_id)
{
    (void)m;
    LOG_DBG("dummy", "completed forwarding simulated SMS '%s'", sms_id);
    return 0;
}

static void receive_sms(struct modem *m, const char *sender, const char *text)
{
    struct dummy_modem *d = m->priv;
    char sms_id[32];
    struct modem_sms_event sms = { .sms_id = sms_id, .text = text };
    if (gsm_normalize_number(sender, sms.sender, sizeof(sms.sender)) ||
        !text || !*text || strlen(text) >= GSM_SMS_TEXT_CAPACITY ||
        !gsm_utf8_validate(text, strlen(text))) {
        LOG_WRN("dummy", "usage: sms NUMBER TEXT (up to %d UTF-8 bytes)", GSM_SMS_TEXT_CAPACITY - 1);
        return;
    }
    snprintf(sms_id, sizeof(sms_id), "dummy-sms-%u", ++d->sms_count);
    if (m->cbs.on_sms_received)
        m->cbs.on_sms_received(&sms, m->cbs.userdata);
}
#endif

static void run_command(struct modem *m, char *line)
{
    char *rest = line;
    char *command = strsep(&rest, " \t");
    if (rest)
        rest += strspn(rest, " \t");

#if GSM2SIP_ENABLE_VOICE
    if (strcmp(command, "call") == 0) {
        char number[64];
        if (gsm_normalize_number(rest, number, sizeof(number))) {
            LOG_WRN("dummy", "usage: call NUMBER");
        } else if (start_call(m, number, MODEM_CALL_DIR_INCOMING)) {
            change_call_state(m, MODEM_CALL_RINGING_IN);
        } else {
            LOG_WRN("dummy", "finish the current call before starting another");
        }
        return;
    }
    if (strcmp(command, "hangup") == 0) {
        if (dummy_hangup_all(m))
            LOG_WRN("dummy", "no call to hang up");
        return;
    }
#endif
#if GSM2SIP_ENABLE_SMS
    if (strcmp(command, "sms") == 0) {
        const char *number = strsep(&rest, " \t");
        if (rest)
            rest += strspn(rest, " \t");
        receive_sms(m, number, rest);
        return;
    }
#endif
    if (*command) {
        LOG_WRN("dummy", "commands:"
#if GSM2SIP_ENABLE_VOICE
                " call NUMBER | hangup"
#endif
#if GSM2SIP_ENABLE_SMS
                " | sms NUMBER TEXT"
#endif
        );
    }
}

static void finish_command(struct modem *m)
{
    struct dummy_modem *d = m->priv;
    if (d->discard_command) {
        LOG_WRN("dummy", "discarded invalid or oversized command");
    } else if (d->command_length) {
        if (d->command[d->command_length - 1] == '\r')
            --d->command_length;
        d->command[d->command_length] = '\0';
        run_command(m, d->command);
    }
    d->command_length = 0;
    d->discard_command = false;
}

static void read_commands(int flags, void *arg)
{
    (void)flags;
    struct modem *m = arg;
    struct dummy_modem *d = m->priv;
    char buf[1024];
    ssize_t count = read(STDIN_FILENO, buf, sizeof(buf));
    if (count <= 0) {
        if (count < 0 && (errno == EINTR || errno == EAGAIN))
            return;
        if (count == 0)
            finish_command(m);
        d->input = fd_close(d->input);
        return;
    }
    for (ssize_t i = 0; i < count; ++i) {
        if (buf[i] == '\n') {
            finish_command(m);
        } else if (!d->discard_command) {
            if (!buf[i] || d->command_length == sizeof(d->command) - 1)
                d->discard_command = true;
            else
                d->command[d->command_length++] = buf[i];
        }
    }
}

static void dummy_info(struct modem *m, struct modem_info *out)
{
    (void)m;
    *out = (struct modem_info) {
        .backend_name = "Dummy",
        .model = "Simulated modem",
        .signal_quality = 100,
        .state = MODEM_STATE_REGISTERED,
        .state_detail = "simulation",
        .has_voice = GSM2SIP_ENABLE_VOICE ? true : false,
        .has_messaging = GSM2SIP_ENABLE_SMS ? true : false
    };
}

static int dummy_start(struct modem *m)
{
    struct dummy_modem *d = m->priv;
    bool watch_stdin = false;
#if GSM2SIP_ENABLE_VOICE
    if (m->cbs.on_call_event)
        watch_stdin = true;
#endif
#if GSM2SIP_ENABLE_SMS
    if (m->cbs.on_sms_received)
        watch_stdin = true;
#endif
    if (watch_stdin) {
        int err = fd_listen(&d->input, STDIN_FILENO, FD_READ, read_commands, m);
        if (err)
            LOG_WRN("dummy", "cannot watch stdin for simulated incoming events: %s", strerror(err));
        else
            LOG_INF("dummy", "stdin commands:"
#if GSM2SIP_ENABLE_VOICE
                    " call NUMBER | hangup"
#endif
#if GSM2SIP_ENABLE_SMS
                    " | sms NUMBER TEXT"
#endif
            );
    }
    return 0;
}

static void dummy_stop(struct modem *m)
{
    struct dummy_modem *d = m->priv;
    if (d->input)
        d->input = fd_close(d->input);
#if GSM2SIP_ENABLE_VOICE
    if (d->call.call_id[0])
        tmr_cancel(&d->answer_timer);
#endif
}

static void dummy_destroy(struct modem *m)
{
    free(m->priv);
    free(m);
}

struct modem *modem_dummy_create(const struct gsm2sip_config *cfg,
                                 const struct modem_callbacks *cbs)
{
    static const struct modem_ops ops = {
        .start = dummy_start,
        .stop = dummy_stop,
        .destroy = dummy_destroy,
        .get_info = dummy_info,
#if GSM2SIP_ENABLE_VOICE
        .call_dial = dummy_dial,
        .call_accept = dummy_accept,
        .call_hangup = dummy_hangup,
        .call_hangup_all = dummy_hangup_all,
        .call_send_dtmf = dummy_dtmf,
#endif
#if GSM2SIP_ENABLE_SMS
        .sms_send = dummy_sms_send,
        .sms_delete = dummy_sms_delete,
#endif
    };
    struct modem *m = calloc(1, sizeof(*m));
    struct dummy_modem *d = calloc(1, sizeof(*d));
    if (!m || !d) {
        free(m);
        free(d);
        return NULL;
    }
#if GSM2SIP_ENABLE_VOICE
    tmr_init(&d->answer_timer);
#endif
    m->ops = &ops;
    m->priv = d;
    m->cfg = *cfg;
    if (cbs)
        m->cbs = *cbs;
    return m;
}
