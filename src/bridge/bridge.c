#include "bridge/bridge.h"
#include "common/log.h"
#include "common/strutil.h"

#include <re.h>

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum bridge_mq_id {
    MQ_MODEM_STATE = 1,
#if GSM2SIP_ENABLE_VOICE
    MQ_MODEM_CALL_EV,
    MQ_MODEM_DTMF,
#endif
#if GSM2SIP_ENABLE_SMS
    MQ_MODEM_SMS_RX,
    MQ_MODEM_SMS_SENT
#endif
};

#if GSM2SIP_ENABLE_VOICE
enum { SIP_PEER_RESPONSE_TIMEOUT_MS = 5000 };

enum bridge_call_phase {
    PHASE_IDLE = 0,
    PHASE_SIP_TO_GSM_DIALING,
    PHASE_GSM_WAITING_CALLER_ID,
    PHASE_GSM_WAITING_SIP_PEER,
    PHASE_GSM_TO_SIP_RINGING,
    PHASE_ACTIVE,
    PHASE_HANGING_UP
};
#endif

#if GSM2SIP_ENABLE_SMS
struct pending_sms_node {
    struct sip_sms_tx *tx;
    char number[64];
    char text[GSM_SMS_TEXT_CAPACITY];
    struct pending_sms_node *next;
};
#endif

struct bridge {
    struct gsm2sip_config cfg;
    struct sip_ua *sip;
    struct modem *modem;
    struct mqueue *mq;

    pthread_mutex_t event_lock;
    struct list events;
    bool event_wake_pending;
    bool shutting_down;

#if GSM2SIP_ENABLE_VOICE
    enum bridge_call_phase phase;
    struct call *sip_call;
    uint64_t sip_call_registration;
    bool modem_answered;
    char modem_call_id[128];
    char modem_call_number[64];
    time_t incoming_call_time;
    struct tmr caller_id_timeout;
    struct tmr sip_response_timeout;
    struct tmr hangup_timeout;
#endif

#if GSM2SIP_ENABLE_SMS
    struct pending_sms_node *pending_sms;
#if GSM2SIP_ENABLE_SIP_REGISTRAR
    struct list waiting_sms;
#endif
#endif
};

#if GSM2SIP_ENABLE_VOICE
struct mq_dtmf_payload {
    char call_id[128];
    char digit;
};
#endif

struct bridge_event {
    struct le le;
    enum bridge_mq_id id;
#if GSM2SIP_ENABLE_VOICE
    time_t ringing_at;
#endif
    union {
        struct modem_info info;
#if GSM2SIP_ENABLE_VOICE
        struct modem_call_event call;
        struct mq_dtmf_payload dtmf;
#endif
#if GSM2SIP_ENABLE_SMS
        struct modem_sms_event sms;
        struct modem_sms_result result;
#endif
    } data;
    char strings[];
};

static void bridge_event_free(struct bridge_event *event)
{
    list_unlink(&event->le);
    free(event);
}

#if GSM2SIP_ENABLE_VOICE
static struct call *detach_sip_call(struct bridge *br)
{
    struct call *call = br->sip_call;
    br->sip_call = NULL;
    br->sip_call_registration = 0;
    tmr_cancel(&br->sip_response_timeout);
    return call;
}

static void reset_call_state(struct bridge *br)
{
    tmr_cancel(&br->caller_id_timeout);
    tmr_cancel(&br->hangup_timeout);
    br->phase = PHASE_IDLE;
    detach_sip_call(br);
    br->modem_answered = false;
    br->modem_call_id[0] = '\0';
    br->modem_call_number[0] = '\0';
    br->incoming_call_time = (time_t)-1;
    if (br->shutting_down)
        re_cancel();
}

static const char *call_number(const struct bridge *br)
{
    return br->modem_call_number[0] ? br->modem_call_number : "unknown";
}

static const char *modem_end_reason(enum modem_call_reason reason)
{
    switch (reason) {
    case MODEM_CALL_REASON_NORMAL:    return "normal";
    case MODEM_CALL_REASON_BUSY:      return "busy";
    case MODEM_CALL_REASON_NO_ANSWER: return "no answer";
    case MODEM_CALL_REASON_ERROR:     return "modem error";
    default:                         return "unknown";
    }
}

static void hangup_timeout(void *arg)
{
    struct bridge *br = arg;
    LOG_WRN("bridge", "timed out waiting for GSM hangup number='%s' id='%s'",
            call_number(br), br->modem_call_id);
    reset_call_state(br);
}

static void hangup_modem_leg(struct bridge *br)
{
    LOG_INF("bridge", "requesting GSM hangup number='%s' id='%s'",
            call_number(br), br->modem_call_id);
    detach_sip_call(br);
    br->phase = PHASE_HANGING_UP;
    int rc = br->modem_call_id[0]
        ? modem_call_hangup(br->modem, br->modem_call_id)
        : modem_call_hangup_all(br->modem);
    if (rc != 0)
        reset_call_state(br);
    else
        tmr_start(&br->hangup_timeout, 10000, hangup_timeout, br);
}
#endif

#if GSM2SIP_ENABLE_SMS
static bool pending_sms_add(struct bridge *br, struct sip_sms_tx *tx,
                            const char *number, const char *text)
{
    struct pending_sms_node *n = calloc(1, sizeof(*n));
    if (!n)
        return false;
    n->tx = tx;
    gsm_strlcpy(n->number, number, sizeof(n->number));
    gsm_strlcpy(n->text, text, sizeof(n->text));
    n->next = br->pending_sms;
    br->pending_sms = n;
    return true;
}

static struct pending_sms_node *pending_sms_take(struct bridge *br, struct sip_sms_tx *tx)
{
    struct pending_sms_node **pp = &br->pending_sms;
    while (*pp) {
        if ((*pp)->tx == tx) {
            struct pending_sms_node *rm = *pp;
            *pp = rm->next;
            return rm;
        }
        pp = &(*pp)->next;
    }
    return NULL;
}
#endif

static void update_default_from_host(struct bridge *br, const struct modem_info *info)
{
    if (!br || !br->sip)
        return;
    if (br->cfg.modem_backend == MODEM_BACKEND_DUMMY) {
        sip_ua_set_default_from_host(br->sip, "dummy");
    } else if (info && info->state != MODEM_STATE_DISCONNECTED && info->imei[0]) {
        sip_ua_set_default_from_host(br->sip, info->imei);
    } else {
        sip_ua_set_default_from_host(br->sip, "");
    }
}

#if GSM2SIP_HAVE_CALLER_ID_REFRESH
static void maybe_refresh_caller_identity(struct bridge *br,
                                          const struct modem_call_event *ev)
{
    if (!br->sip_call || br->modem_call_number[0] || !ev->number[0] ||
        ev->dir != MODEM_CALL_DIR_INCOMING)
        return;

    char normalized[64];
    if (gsm_normalize_number(ev->number, normalized, sizeof(normalized)) != 0)
        return;

    gsm_strlcpy(br->modem_call_number, normalized, sizeof(br->modem_call_number));
    LOG_INF("bridge", "caller number became available ('%s'); refreshing SIP identity",
            normalized);
    sip_ua_refresh_caller_id(br->sip, br->sip_call, normalized);
}
#endif

#if GSM2SIP_ENABLE_VOICE
static void caller_id_timeout_cb(void *arg)
{
    struct bridge *br = arg;
    if (br->phase != PHASE_GSM_WAITING_CALLER_ID)
        return;
    LOG_ERR("bridge",
            "timed out waiting for caller ID on incoming GSM call '%s'; no SIP call sent",
            br->modem_call_id);
    hangup_modem_leg(br);
}

static bool awaiting_sip_response(const struct bridge *br)
{
    return br->phase == PHASE_GSM_TO_SIP_RINGING && br->sip_call_registration &&
           !sip_ua_call_has_response(br->sip, br->sip_call);
}

static void sip_response_timeout_cb(void *arg);

static void route_incoming_gsm_call(struct bridge *br, const char *target, uint64_t registration)
{
#if GSM2SIP_ENABLE_SIP_REGISTRAR
    if (!target && br->cfg.sip_account[0]) {
        tmr_cancel(&br->caller_id_timeout);
        br->phase = PHASE_GSM_WAITING_SIP_PEER;
        LOG_INF("bridge", "waiting for a SIP phone to register for GSM call number='%s' id='%s'",
                call_number(br), br->modem_call_id);
        return;
    }
#endif
    if (br->cfg.wait_caller_id && !br->modem_call_number[0]) {
        br->phase = PHASE_GSM_WAITING_CALLER_ID;
        LOG_INF("bridge",
                "incoming GSM call '%s' has no caller ID yet; waiting before initiating SIP call",
                br->modem_call_id);
        if (br->cfg.wait_caller_id_timeout > 0) {
            tmr_start(&br->caller_id_timeout, br->cfg.wait_caller_id_timeout,
                      caller_id_timeout_cb, br);
        }
        return;
    }

    tmr_cancel(&br->caller_id_timeout);
    if (!target) {
        LOG_WRN("bridge", "incoming GSM call from '%s' has no SIP destination",
                call_number(br));
        hangup_modem_leg(br);
        return;
    }

    struct call *sc = NULL;
    if (sip_ua_place_call(br->sip, br->modem_call_number, target, &sc) != 0) {
        LOG_ERR("bridge", "failed to place SIP call to '%s'", target);
        hangup_modem_leg(br);
        return;
    }

    br->phase = PHASE_GSM_TO_SIP_RINGING;
    br->sip_call = sc;
    br->sip_call_registration = registration;
    if (registration) {
        tmr_start(&br->sip_response_timeout, SIP_PEER_RESPONSE_TIMEOUT_MS,
                  sip_response_timeout_cb, br);
    }
    LOG_INF("bridge", "forwarding incoming GSM call number='%s' id='%s' to SIP peer='%s'",
            call_number(br), br->modem_call_id, target);
}

static void retry_incoming_gsm_call(struct bridge *br, bool call_closed)
{
    struct call *call = detach_sip_call(br);
    if (call && !call_closed)
        sip_ua_hangup_call(br->sip, call, 0, NULL);

    uint64_t registration;
    const char *target = sip_ua_peer(br->sip, &registration);
    route_incoming_gsm_call(br, target, registration);
}

static void sip_response_timeout_cb(void *arg)
{
    struct bridge *br = arg;
    if (!awaiting_sip_response(br))
        return;

    LOG_WRN("bridge", "no SIP response to incoming GSM call '%s'", br->modem_call_id);
    sip_ua_mark_peer_unreachable(br->sip, br->sip_call_registration);
    retry_incoming_gsm_call(br, false);
}

static void update_incoming_caller_id(struct bridge *br, const struct modem_call_event *ev,
                                      const char *target, uint64_t registration)
{
    if (br->phase == PHASE_GSM_WAITING_SIP_PEER || br->phase == PHASE_GSM_WAITING_CALLER_ID) {
        if (!br->modem_call_number[0])
            gsm_normalize_number(ev->number, br->modem_call_number, sizeof(br->modem_call_number));
        if (br->phase == PHASE_GSM_WAITING_CALLER_ID && br->modem_call_number[0]) {
            LOG_INF("bridge", "caller ID '%s' retrieved for GSM call '%s'",
                    br->modem_call_number, br->modem_call_id);
            route_incoming_gsm_call(br, target, registration);
        }
        return;
    }
#if GSM2SIP_HAVE_CALLER_ID_REFRESH
    maybe_refresh_caller_identity(br, ev);
#endif
}

static void queue_missed_call_if_offline(struct bridge *br, const char *number)
{
    if (br->phase != PHASE_GSM_WAITING_SIP_PEER && !awaiting_sip_response(br))
        return;

#if GSM2SIP_ENABLE_SMS && GSM2SIP_ENABLE_SIP_REGISTRAR
    if (!number[0] && br->cfg.wait_caller_id) {
        LOG_WRN("bridge", "missing caller ID for missed GSM call '%s'", br->modem_call_id);
    } else {
        char timestamp[32];
        struct tm utc;
        bool have_time = br->incoming_call_time != (time_t)-1 &&
                         gmtime_r(&br->incoming_call_time, &utc) &&
                         strftime(timestamp, sizeof(timestamp), "%Y-%m-%d %H:%M:%S UTC", &utc);
        char text[96];
        snprintf(text, sizeof(text), "%s at %s",
                 number[0] ? "Missed call" : "Missed call from an unknown number",
                 have_time ? timestamp : "an unknown time");

        size_t text_size = strlen(text) + 1;
        struct bridge_event *event = calloc(1, sizeof(*event) + text_size);
        if (event) {
            event->id = MQ_MODEM_SMS_RX;
            event->data.sms.text = memcpy(event->strings, text, text_size);
            gsm_strlcpy(event->data.sms.sender, number, sizeof(event->data.sms.sender));
            list_append(&br->waiting_sms, &event->le, event);
            LOG_INF("bridge", "queued missed-call SMS for GSM call number='%s' id='%s'",
                    number[0] ? number : "unknown", br->modem_call_id);
        } else {
            LOG_ERR("bridge", "could not queue missed-call SMS for GSM call '%s'", br->modem_call_id);
        }
    }
#endif
}
#endif

/* ---- Modem Event Handlers (running on libre main thread via mqueue) ---- */

static void on_mq_modem_state(struct bridge *br, const struct modem_info *info)
{
    LOG_INF("bridge", "modem state=%s (%s) backend=%s dev=%s",
            modem_state_str(info->state),
            info->state_detail,
            info->backend_name,
            info->path_or_port);

    update_default_from_host(br, info);

#if GSM2SIP_ENABLE_VOICE
    if ((!modem_state_is_operational(info->state) || !info->has_voice) &&
        br->phase != PHASE_IDLE) {
        if (br->phase == PHASE_GSM_WAITING_CALLER_ID) {
            LOG_ERR("bridge",
                    "modem lost while waiting for caller ID on call '%s'; no SIP call sent",
                    br->modem_call_id);
            reset_call_state(br);
            return;
        }
        LOG_WRN("bridge", "modem lost during call number='%s' id='%s'; hanging up SIP leg",
                call_number(br), br->modem_call_id);
        queue_missed_call_if_offline(br, br->modem_call_number);
        struct call *c = br->sip_call;
        reset_call_state(br);
        if (c)
            sip_ua_hangup_call(br->sip, c, 503, "Modem Disconnected");
    }
#endif
}

#if GSM2SIP_ENABLE_VOICE
static void on_mq_modem_call(struct bridge *br, const struct bridge_event *event,
                             const char *target, uint64_t registration)
{
    const struct modem_call_event *ev = &event->data.call;
    LOG_DBG("bridge", "modem call event: id='%s' num='%s' state=%s (bridge phase=%d)",
            ev->call_id, ev->number, modem_call_state_str(ev->state), (int)br->phase);

    if (ev->state == MODEM_CALL_RINGING_IN) {
        if (ev->call_id[0] && strcmp(br->modem_call_id, ev->call_id) == 0) {
            if (br->phase != PHASE_HANGING_UP)
                update_incoming_caller_id(br, ev, target, registration);
            return;
        }

        char normalized[64];
        bool has_num = gsm_normalize_number(ev->number, normalized, sizeof(normalized)) == 0;
        LOG_INF("bridge", "incoming GSM call number='%s' id='%s'",
                has_num ? normalized : "unknown", ev->call_id);
        if (br->phase != PHASE_IDLE || br->shutting_down) {
            LOG_WRN("bridge", "rejecting incoming GSM call number='%s' id='%s' while busy",
                    has_num ? normalized : "unknown", ev->call_id);
            modem_call_hangup(br->modem, ev->call_id);
            return;
        }

        gsm_strlcpy(br->modem_call_id, ev->call_id, sizeof(br->modem_call_id));
        gsm_strlcpy(br->modem_call_number, normalized, sizeof(br->modem_call_number));
        br->incoming_call_time = event->ringing_at;
        route_incoming_gsm_call(br, target, registration);
        return;
    }

    if (br->phase == PHASE_IDLE)
        return;
    if (br->modem_call_id[0]) {
        if (strcmp(br->modem_call_id, ev->call_id) != 0)
            return;
    } else {
        if (ev->dir != MODEM_CALL_DIR_OUTGOING)
            return;
        gsm_strlcpy(br->modem_call_id, ev->call_id, sizeof(br->modem_call_id));
    }
    char normalized[64];
    const char *number = br->modem_call_number;
    if (!br->modem_call_number[0] &&
        gsm_normalize_number(ev->number, normalized, sizeof(normalized)) == 0)
        number = normalized;
    if (ev->state == MODEM_CALL_TERMINATED) {
        LOG_INF("bridge", "GSM call ended number='%s' id='%s' reason='%s'",
                number[0] ? number : "unknown", ev->call_id, modem_end_reason(ev->reason));
    }
    if (br->phase == PHASE_HANGING_UP) {
        if (ev->state == MODEM_CALL_TERMINATED)
            reset_call_state(br);
        return;
    }

    if (ev->state == MODEM_CALL_RINGING_OUT && br->phase == PHASE_SIP_TO_GSM_DIALING) {
        if (br->sip_call)
            sip_ua_ring_call(br->sip, br->sip_call, br->cfg.early_media);
        return;
    }

    if (ev->state == MODEM_CALL_ACTIVE || ev->state == MODEM_CALL_HELD) {
        if (!br->modem_answered) {
            LOG_INF("bridge", "GSM call answered number='%s' id='%s'",
                    number[0] ? number : "unknown", ev->call_id);
        }
        br->modem_answered = true;
        update_incoming_caller_id(br, ev, target, registration);
        if (br->phase == PHASE_GSM_TO_SIP_RINGING && br->sip_call &&
            sip_ua_call_is_established(br->sip_call))
            br->phase = PHASE_ACTIVE;

        if (ev->state == MODEM_CALL_ACTIVE) {
            if (br->phase == PHASE_SIP_TO_GSM_DIALING && br->sip_call) {
                struct call *c = br->sip_call;
                int rc = sip_ua_answer_call(br->sip, c);
                if (br->sip_call != c)
                    return;
                if (rc == 0) {
                    br->phase = PHASE_ACTIVE;
                } else {
                    hangup_modem_leg(br);
                    sip_ua_hangup_call(br->sip, c, 500, "Call Failed");
                }
            }
        }
        return;
    }

    if (ev->state == MODEM_CALL_TERMINATED) {
        if (br->phase == PHASE_GSM_WAITING_CALLER_ID) {
            LOG_ERR("bridge",
                    "incoming GSM call '%s' ended before caller ID could be retrieved; no SIP call sent",
                    br->modem_call_id);
            reset_call_state(br);
            return;
        }
        uint16_t scode = 0;
        const char *reason = NULL;
        if (br->phase == PHASE_SIP_TO_GSM_DIALING) {
            switch (ev->reason) {
            case MODEM_CALL_REASON_BUSY:
                scode = 486; reason = "Busy Here"; break;
            case MODEM_CALL_REASON_NO_ANSWER:
                scode = 480; reason = "Temporarily Unavailable"; break;
            case MODEM_CALL_REASON_ERROR:
                scode = 503; reason = "Service Unavailable"; break;
            default:
                scode = 480; reason = "Call Terminated"; break;
            }
        }

        queue_missed_call_if_offline(br, number);
        struct call *c = br->sip_call;
        reset_call_state(br);
        if (c)
            sip_ua_hangup_call(br->sip, c, scode, reason);
    }
}

static void on_mq_modem_dtmf(struct bridge *br, const struct mq_dtmf_payload *d)
{
    if (br->phase == PHASE_ACTIVE && br->sip_call &&
        strcmp(br->modem_call_id, d->call_id) == 0) {
        LOG_INF("bridge", "forwarding DTMF '%c' GSM -> SIP", d->digit);
        sip_ua_send_dtmf(br->sip, br->sip_call, d->digit);
    }
}
#endif /* GSM2SIP_ENABLE_VOICE */

#if GSM2SIP_ENABLE_SMS
static void forward_modem_sms(struct bridge *br, const char *target,
                              const struct modem_sms_event *sms)
{
    const char *body = sms->text;
    char *prefixed = NULL;
    if (br->cfg.sms_prefix_sender && sms->sender[0]) {
        if (re_sdprintf(&prefixed, "[%s] %s", sms->sender, sms->text) != 0) {
            LOG_ERR("bridge", "could not allocate forwarded SMS body");
            return;
        }
        body = prefixed;
    }

    LOG_INF("bridge", "forwarding SMS GSM('%s') -> SIP('%s')",
            sms->sender, target);
    sip_ua_send_message(br->sip, target, sms->sender, body,
                        br->cfg.delete_forwarded_sms ? sms->sms_id : NULL);
    mem_deref(prefixed);
}

/* Return true when the event has moved to the queue awaiting registration. */
static bool on_mq_modem_sms_rx(struct bridge *br, struct bridge_event *event,
                               const char *target)
{
    if (br->shutting_down)
        return false;

    const struct modem_sms_event *sms = &event->data.sms;
    gsm_log_sms("SMS received from GSM", sms->sender, NULL, sms->text);
    if (br->cfg.wait_caller_id) {
        char normalized[64];
        if (gsm_normalize_number(sms->sender, normalized, sizeof(normalized)) != 0) {
            LOG_ERR("bridge",
                    "cannot retrieve sender number for incoming SMS '%s' (raw='%s'); message not sent to SIP client",
                    sms->sms_id, sms->sender);
            return false;
        }
    }

    if (target) {
        forward_modem_sms(br, target, sms);
        return false;
    }
#if GSM2SIP_ENABLE_SIP_REGISTRAR
    if (br->cfg.sip_account[0]) {
        LOG_INF("bridge", "queueing SMS from '%s' until a SIP phone registers", sms->sender);
        list_move(&event->le, &br->waiting_sms);
        return true;
    }
#endif
    LOG_WRN("bridge", "SMS received from '%s' has no SIP destination", sms->sender);
    return false;
}

static void on_mq_modem_sms_sent(struct bridge *br, const struct modem_sms_result *res)
{
    struct sip_sms_tx *tx = res->tx_ctx;
    if (!tx)
        return;
    struct pending_sms_node *pending = pending_sms_take(br, tx);
    if (!pending)
        return;

    if (res->success) {
        gsm_log_sms("SMS sent to GSM", pending->number, NULL, pending->text);
        sip_ua_sms_reply(tx, 200, "OK");
    } else {
        LOG_WRN("bridge", "SMS send failed for GSM number='%s': %s",
                pending->number, res->error_msg);
        sip_ua_sms_reply(tx, 503, "Service Unavailable");
    }
    free(pending);
}
#endif /* GSM2SIP_ENABLE_SMS */

static void process_modem_events(struct bridge *br, bool awaiting_registration)
{
    struct list events = LIST_INIT;
    pthread_mutex_lock(&br->event_lock);
    while (list_head(&br->events))
        list_move(list_head(&br->events), &events);
    br->event_wake_pending = false;
    pthread_mutex_unlock(&br->event_lock);

    struct bridge_event *event;
    while ((event = list_ledata(list_head(&events)))) {
        uint64_t registration = 0;
        const char *target = awaiting_registration ? NULL : sip_ua_peer(br->sip, &registration);
        switch (event->id) {
        case MQ_MODEM_STATE:
            on_mq_modem_state(br, &event->data.info);
            break;
#if GSM2SIP_ENABLE_VOICE
        case MQ_MODEM_CALL_EV:
            on_mq_modem_call(br, event, target, registration);
            break;
        case MQ_MODEM_DTMF:
            on_mq_modem_dtmf(br, &event->data.dtmf);
            break;
#endif
#if GSM2SIP_ENABLE_SMS
        case MQ_MODEM_SMS_RX:
            if (on_mq_modem_sms_rx(br, event, target))
                continue;
            break;
        case MQ_MODEM_SMS_SENT:
            on_mq_modem_sms_sent(br, &event->data.result);
            break;
#endif
        }
        bridge_event_free(event);
    }
}

static void bridge_mq_handler(int id, void *data, void *arg)
{
    (void)id;
    (void)data;
    process_modem_events(arg, false);
}

/* ---- Modem Thread Callbacks (marshal to libre thread via mqueue) ---- */

static void queue_modem_event(struct bridge *br, enum bridge_mq_id id,
                              const void *data, size_t size)
{
    if (!data)
        return;

    size_t id_size = 0;
    size_t text_size = 0;
#if GSM2SIP_ENABLE_SMS
    const struct modem_sms_event *sms = id == MQ_MODEM_SMS_RX ? data : NULL;
    if (sms) {
        id_size = strlen(sms->sms_id) + 1;
        text_size = strlen(sms->text) + 1;
    }
#endif
    struct bridge_event *event = calloc(1, sizeof(*event) + id_size + text_size);
    if (!event)
        return;
    event->id = id;
    memcpy(&event->data, data, size);
#if GSM2SIP_ENABLE_VOICE
    if (id == MQ_MODEM_CALL_EV && event->data.call.state == MODEM_CALL_RINGING_IN)
        event->ringing_at = time(NULL);
#endif
#if GSM2SIP_ENABLE_SMS
    if (sms) {
        event->data.sms.sms_id = memcpy(event->strings, sms->sms_id, id_size);
        event->data.sms.text = memcpy(event->strings + id_size, sms->text, text_size);
    }
#endif

    pthread_mutex_lock(&br->event_lock);
    list_append(&br->events, &event->le, event);
    if (!br->event_wake_pending) {
        int err = mqueue_push(br->mq, 0, NULL);
        if (err == 0) {
            br->event_wake_pending = true;
        } else {
            LOG_ERR("bridge", "unable to wake SIP event loop: %d", err);
        }
    }
    pthread_mutex_unlock(&br->event_lock);
}

static void cb_modem_state(const struct modem_info *info, void *userdata)
{
    queue_modem_event(userdata, MQ_MODEM_STATE, info, sizeof(*info));
}

#if GSM2SIP_ENABLE_VOICE
static void cb_modem_call(const struct modem_call_event *ev, void *userdata)
{
    queue_modem_event(userdata, MQ_MODEM_CALL_EV, ev, sizeof(*ev));
}

static void cb_modem_dtmf(const char *call_id, char digit, void *userdata)
{
    struct mq_dtmf_payload event = { .digit = digit };
    gsm_strlcpy(event.call_id, call_id, sizeof(event.call_id));
    queue_modem_event(userdata, MQ_MODEM_DTMF, &event, sizeof(event));
}
#endif

#if GSM2SIP_ENABLE_SMS
static void cb_modem_sms_rx(const struct modem_sms_event *sms, void *userdata)
{
    queue_modem_event(userdata, MQ_MODEM_SMS_RX, sms, sizeof(*sms));
}

static void cb_modem_sms_sent(const struct modem_sms_result *res, void *userdata)
{
    queue_modem_event(userdata, MQ_MODEM_SMS_SENT, res, sizeof(*res));
}
#endif

/* ---- SIP Callbacks (already on libre main thread) ---- */

#if GSM2SIP_ENABLE_VOICE
static void cb_sip_call_incoming(struct call *call, const char *peer_uri,
                                 const char *dest_number, void *userdata)
{
    struct bridge *br = userdata;

    if (br->shutting_down) {
        sip_ua_hangup_call(br->sip, call, 503, "Service Unavailable");
        return;
    }
    if (!dest_number || !dest_number[0]) {
        LOG_WRN("bridge", "SIP INVITE missing dialable GSM destination");
        sip_ua_hangup_call(br->sip, call, 484, "Address Incomplete");
        return;
    }

    struct modem_info minfo;
    modem_get_info(br->modem, &minfo);
    if (!modem_state_is_operational(minfo.state) || !minfo.has_voice) {
        LOG_WRN("bridge", "rejecting SIP INVITE to '%s': modem state=%s (%s)",
                dest_number, modem_state_str(minfo.state), minfo.state_detail);
        sip_ua_hangup_call(br->sip, call, 503, "Service Unavailable");
        return;
    }

    if (br->phase != PHASE_IDLE) {
        LOG_WRN("bridge", "rejecting SIP INVITE to '%s': bridge busy", dest_number);
        sip_ua_hangup_call(br->sip, call, 486, "Busy Here");
        return;
    }

    br->phase = PHASE_SIP_TO_GSM_DIALING;
    br->sip_call = call;
    br->modem_call_id[0] = '\0';
    gsm_strlcpy(br->modem_call_number, dest_number, sizeof(br->modem_call_number));

    sip_ua_ring_call(br->sip, call, br->cfg.early_media);
    if (br->sip_call != call)
        return;

    LOG_INF("bridge", "outgoing GSM call number='%s' SIP peer='%s' call-id='%s'",
            dest_number, peer_uri, sip_ua_call_id(call));
    if (modem_call_dial(br->modem, dest_number) != 0) {
        LOG_ERR("bridge", "modem_call_dial('%s') failed", dest_number);
        reset_call_state(br);
        sip_ua_hangup_call(br->sip, call, 503, "Service Unavailable");
    }
}

static void cb_sip_call_ringing(struct call *call, void *userdata)
{
    struct bridge *br = userdata;
    if (call == br->sip_call)
        tmr_cancel(&br->sip_response_timeout);
}

static void cb_sip_call_established(struct call *call, void *userdata)
{
    struct bridge *br = userdata;
    if (call != br->sip_call)
        return;

    tmr_cancel(&br->sip_response_timeout);
    if (br->phase == PHASE_GSM_TO_SIP_RINGING) {
        if (br->modem_answered) {
            br->phase = PHASE_ACTIVE;
            return;
        }
        LOG_INF("bridge", "SIP peer answered; accepting GSM call number='%s' id='%s'",
                call_number(br), br->modem_call_id);
        if (modem_call_accept(br->modem, br->modem_call_id) != 0) {
            hangup_modem_leg(br);
            sip_ua_hangup_call(br->sip, call, 0, NULL);
        }
    }
}

static void cb_sip_call_closed(struct call *call, const char *reason, bool transport_error,
                               void *userdata)
{
    struct bridge *br = userdata;
    if (call != br->sip_call)
        return;

    LOG_INF("bridge", "SIP call closed for GSM number='%s' id='%s' reason='%s'",
            call_number(br), br->modem_call_id, reason);
    if (transport_error && awaiting_sip_response(br)) {
        sip_ua_mark_peer_unreachable(br->sip, br->sip_call_registration);
        retry_incoming_gsm_call(br, true);
        return;
    }
    hangup_modem_leg(br);
}

static void cb_sip_call_dtmf(struct call *call, char digit, void *userdata)
{
    struct bridge *br = userdata;
    if (call != br->sip_call || br->phase != PHASE_ACTIVE)
        return;

    LOG_INF("bridge", "forwarding DTMF '%c' SIP -> GSM", digit);
    modem_call_send_dtmf(br->modem, br->modem_call_id, digit);
}
#endif /* GSM2SIP_ENABLE_VOICE */

#if GSM2SIP_ENABLE_SMS
static void cb_sip_sms_incoming(struct sip_sms_tx *tx, const char *from_uri,
                                const char *dest_number, const char *text,
                                void *userdata)
{
    struct bridge *br = userdata;
    gsm_log_sms("SMS received from SIP", dest_number, from_uri, text);

    if (br->shutting_down) {
        sip_ua_sms_reply(tx, 503, "Service Unavailable");
        return;
    }
    struct modem_info minfo;
    modem_get_info(br->modem, &minfo);
    if (!modem_state_is_operational(minfo.state) || !minfo.has_messaging) {
        LOG_WRN("bridge", "rejecting SIP SMS to '%s': modem state=%s (%s), messaging=%d",
                dest_number, modem_state_str(minfo.state), minfo.state_detail,
                minfo.has_messaging ? 1 : 0);
        sip_ua_sms_reply(tx, 503, "Service Unavailable");
        return;
    }

    if (!pending_sms_add(br, tx, dest_number, text)) {
        sip_ua_sms_reply(tx, 503, "Service Unavailable");
        return;
    }
    LOG_INF("bridge", "forwarding SMS SIP -> GSM('%s')", dest_number);
    if (modem_sms_send(br->modem, dest_number, text, tx) != 0) {
        free(pending_sms_take(br, tx));
        LOG_WRN("bridge", "could not submit SMS to GSM number='%s'", dest_number);
        sip_ua_sms_reply(tx, 503, "Service Unavailable");
    }
}

static void cb_sip_sms_delivered(const char *sms_id, void *userdata)
{
    struct bridge *br = userdata;
    if (modem_sms_delete(br->modem, sms_id) != 0)
        LOG_WRN("bridge", "could not delete forwarded SMS '%s'", sms_id);
}
#endif /* GSM2SIP_ENABLE_SMS */

static void cb_sip_exit(void *userdata)
{
    (void)userdata;
    re_cancel();
}

#if GSM2SIP_ENABLE_SIP_REGISTRAR
static void cb_sip_peer_registered(bool had_peer, void *userdata)
{
    struct bridge *br = userdata;
    if (br->shutting_down)
        return;

    /* Handle any queued modem hangup before trying a newly registered contact. */
    bool process_pending = !had_peer && !br->cfg.sip_peer[0];
#if GSM2SIP_ENABLE_VOICE
    process_pending = process_pending || awaiting_sip_response(br);
#endif
    if (process_pending)
        process_modem_events(br, !had_peer);

    uint64_t registration;
    const char *target = sip_ua_peer(br->sip, &registration);
    if (!target)
        return;

#if GSM2SIP_ENABLE_VOICE
    if (br->phase == PHASE_GSM_WAITING_SIP_PEER)
        route_incoming_gsm_call(br, target, registration);
    else if (awaiting_sip_response(br) && br->sip_call_registration != registration)
        retry_incoming_gsm_call(br, false);
#endif

#if GSM2SIP_ENABLE_SMS
    struct bridge_event *event;
    while ((event = list_ledata(list_head(&br->waiting_sms)))) {
        forward_modem_sms(br, target, &event->data.sms);
        bridge_event_free(event);
    }
#endif
}
#endif

/* ---- Bridge Lifecycle ---- */

int bridge_create(const struct gsm2sip_config *cfg, struct bridge **out)
{
    if (!cfg || !out)
        return -1;
    *out = NULL;

    struct bridge *br = calloc(1, sizeof(*br));
    if (!br)
        return -1;
    br->cfg = *cfg;

    int err = pthread_mutex_init(&br->event_lock, NULL);
    if (err) {
        free(br);
        return -1;
    }
#if GSM2SIP_ENABLE_VOICE
    tmr_init(&br->caller_id_timeout);
    tmr_init(&br->sip_response_timeout);
    tmr_init(&br->hangup_timeout);
#endif
    err = mqueue_alloc(&br->mq, bridge_mq_handler, br);
    if (err) {
        LOG_ERR("bridge", "mqueue_alloc failed: %d", err);
        pthread_mutex_destroy(&br->event_lock);
        free(br);
        return -1;
    }

    *out = br;
    return 0;
}

void bridge_attach(struct bridge *br, struct sip_ua *sip, struct modem *modem)
{
    if (!br)
        return;
    br->sip = sip;
    br->modem = modem;
    if (modem) {
        struct modem_info info;
        modem_get_info(modem, &info);
        update_default_from_host(br, &info);
    } else {
        update_default_from_host(br, NULL);
    }
}

void bridge_shutdown(struct bridge *br)
{
    if (!br)
        return;
    br->shutting_down = true;
#if GSM2SIP_ENABLE_VOICE
    if (br->phase == PHASE_IDLE) {
        reset_call_state(br);
        return;
    }
    if (br->phase != PHASE_HANGING_UP) {
        struct call *call = br->sip_call;
        hangup_modem_leg(br);
        if (call)
            sip_ua_hangup_call(br->sip, call, 503, "Service Unavailable");
    }
    if (br->phase == PHASE_HANGING_UP)
        tmr_start(&br->hangup_timeout, 4000, hangup_timeout, br);
#else
    re_cancel();
#endif
}

struct modem_callbacks bridge_modem_callbacks(struct bridge *br)
{
    struct modem_callbacks cbs = {
        .on_state_change = cb_modem_state,
#if GSM2SIP_ENABLE_VOICE
        .on_call_event   = cb_modem_call,
        .on_call_dtmf    = cb_modem_dtmf,
#endif
#if GSM2SIP_ENABLE_SMS
        .on_sms_received = cb_modem_sms_rx,
        .on_sms_sent     = cb_modem_sms_sent,
#endif
        .userdata        = br
    };
    return cbs;
}

struct sip_ua_callbacks bridge_sip_callbacks(struct bridge *br)
{
    struct sip_ua_callbacks cbs = {
#if GSM2SIP_ENABLE_VOICE
        .on_call_incoming    = cb_sip_call_incoming,
        .on_call_ringing     = cb_sip_call_ringing,
        .on_call_established = cb_sip_call_established,
        .on_call_closed      = cb_sip_call_closed,
        .on_call_dtmf        = cb_sip_call_dtmf,
#endif
#if GSM2SIP_ENABLE_SMS
        .on_sms_incoming     = cb_sip_sms_incoming,
        .on_sms_delivered    = cb_sip_sms_delivered,
#endif
#if GSM2SIP_ENABLE_SIP_REGISTRAR
        .on_peer_registered  = cb_sip_peer_registered,
#endif
        .on_exit             = cb_sip_exit,
        .userdata            = br
    };
    return cbs;
}

void bridge_destroy(struct bridge *br)
{
    if (!br)
        return;

#if GSM2SIP_ENABLE_SMS
    /* Clean up any in-flight SIP SMS transactions */
    while (br->pending_sms) {
        struct pending_sms_node *n = br->pending_sms;
        br->pending_sms = n->next;
        sip_ua_sms_tx_free(n->tx);
        free(n);
    }
#endif

    br->mq = mem_deref(br->mq);
#if GSM2SIP_ENABLE_VOICE
    tmr_cancel(&br->caller_id_timeout);
    tmr_cancel(&br->sip_response_timeout);
    tmr_cancel(&br->hangup_timeout);
#endif
    struct bridge_event *event;
    while ((event = list_ledata(list_head(&br->events))))
        bridge_event_free(event);
#if GSM2SIP_ENABLE_SMS && GSM2SIP_ENABLE_SIP_REGISTRAR
    while ((event = list_ledata(list_head(&br->waiting_sms))))
        bridge_event_free(event);
#endif
    pthread_mutex_destroy(&br->event_lock);
    free(br);
}
