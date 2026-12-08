#include "modem/modem.h"
#include "common/log.h"
#include "common/strutil.h"

#include <stdlib.h>
#include <string.h>

const char *modem_state_str(enum modem_state st)
{
    switch (st) {
    case MODEM_STATE_DISCONNECTED: return "disconnected";
    case MODEM_STATE_INITIALIZING: return "initializing";
    case MODEM_STATE_NO_SIM:       return "no-sim";
    case MODEM_STATE_DISABLED:     return "disabled";
    case MODEM_STATE_READY:        return "ready";
    case MODEM_STATE_REGISTERED:   return "registered";
    case MODEM_STATE_FAILED:       return "failed";
    default:                       return "unknown";
    }
}

#if GSM2SIP_ENABLE_VOICE
const char *modem_call_state_str(enum modem_call_state st)
{
    switch (st) {
    case MODEM_CALL_UNKNOWN:     return "unknown";
    case MODEM_CALL_DIALING:     return "dialing";
    case MODEM_CALL_RINGING_OUT: return "ringing-out";
    case MODEM_CALL_RINGING_IN:  return "ringing-in";
    case MODEM_CALL_ACTIVE:      return "active";
    case MODEM_CALL_HELD:        return "held";
    case MODEM_CALL_TERMINATED:  return "terminated";
    default:                     return "unknown";
    }
}
#endif

bool modem_state_is_operational(enum modem_state st)
{
    return st == MODEM_STATE_READY || st == MODEM_STATE_REGISTERED;
}

static int start_backend(struct modem *m, struct modem **out)
{
    if (!m)
        return -1;
    if (m->ops->start(m) != 0) {
        m->ops->destroy(m);
        return -1;
    }
    *out = m;
    return 0;
}

int modem_create(const struct gsm2sip_config *cfg,
                 const struct modem_callbacks *cbs,
                 struct modem **out)
{
    if (!cfg || !out)
        return -1;
    *out = NULL;

    if (cfg->modem_backend == MODEM_BACKEND_DUMMY) {
#if GSM2SIP_ENABLE_MODEM_DUMMY
        return start_backend(modem_dummy_create(cfg, cbs), out);
#else
        LOG_ERR("modem", "dummy modem backend is not enabled in this build");
        return -1;
#endif
    }

    if (cfg->modem_backend == MODEM_BACKEND_SERIAL) {
#if GSM2SIP_ENABLE_MODEM_SERIAL
        if (cfg->serial_port[0] == '\0') {
            LOG_ERR("modem", "serial backend selected but --serial-port is not set");
            return -1;
        }
        return start_backend(modem_serial_create(cfg, cbs), out);
#else
        LOG_ERR("modem", "serial modem backend is not enabled in this build");
        return -1;
#endif
    }

    if (cfg->modem_backend == MODEM_BACKEND_MM) {
#if GSM2SIP_ENABLE_MODEM_MM
        return start_backend(modem_mm_create(cfg, cbs), out);
#else
        LOG_ERR("modem", "ModemManager backend is not enabled in this build");
        return -1;
#endif
    }

    /* MODEM_BACKEND_AUTO: try ModemManager first, fallback to serial if configured */
#if GSM2SIP_ENABLE_MODEM_MM
    struct modem *mm = modem_mm_create(cfg, cbs);
    if (mm) {
        int rc = mm->ops->start(mm);
        if (rc == 0) {
            struct modem_info info;
            mm->ops->get_info(mm, &info);
#if GSM2SIP_ENABLE_MODEM_SERIAL
            if (info.path_or_port[0] != '\0' || cfg->serial_port[0] == '\0') {
                *out = mm;
                return 0;
            }
            LOG_WRN("modem",
                    "ModemManager found no matching modem for '%s'; "
                    "falling back to serial port '%s'",
                    cfg->modem_id, cfg->serial_port);
#else
            *out = mm;
            return 0;
#endif
        } else {
#if GSM2SIP_ENABLE_MODEM_SERIAL
            LOG_WRN("modem",
                    "ModemManager unavailable; %s",
                    cfg->serial_port[0]
                        ? "falling back to direct AT serial port"
                        : "no serial_port configured");
#else
            LOG_ERR("modem", "ModemManager unavailable");
#endif
        }
        mm->ops->stop(mm);
        mm->ops->destroy(mm);
    }
#endif

#if GSM2SIP_ENABLE_MODEM_SERIAL
    if (cfg->serial_port[0] == '\0') {
#if GSM2SIP_ENABLE_MODEM_MM
        LOG_ERR("modem", "ModemManager failed and no --serial-port fallback specified");
#else
        LOG_ERR("modem", "auto modem selection requires --serial-port in this build");
#endif
        return -1;
    }
    return start_backend(modem_serial_create(cfg, cbs), out);
#else
    return -1;
#endif
}

void modem_destroy(struct modem *m)
{
    if (!m)
        return;
    if (m->ops && m->ops->stop)
        m->ops->stop(m);
    if (m->ops && m->ops->destroy)
        m->ops->destroy(m);
}

void modem_get_info(struct modem *m, struct modem_info *out)
{
    if (!out)
        return;
    memset(out, 0, sizeof(*out));
    out->signal_quality = -1;
    if (m && m->ops && m->ops->get_info)
        m->ops->get_info(m, out);
}

#if GSM2SIP_ENABLE_VOICE
int modem_call_dial(struct modem *m, const char *number)
{
    char normalized[64];
    if (!m || !m->ops || !m->ops->call_dial ||
        gsm_normalize_number(number, normalized, sizeof(normalized)) != 0)
        return -1;
    return m->ops->call_dial(m, normalized);
}

int modem_call_accept(struct modem *m, const char *call_id)
{
    if (!m || !m->ops || !m->ops->call_accept)
        return -1;
    return m->ops->call_accept(m, call_id);
}

int modem_call_hangup(struct modem *m, const char *call_id)
{
    if (!m || !m->ops || !m->ops->call_hangup)
        return -1;
    return m->ops->call_hangup(m, call_id);
}

int modem_call_hangup_all(struct modem *m)
{
    if (!m || !m->ops || !m->ops->call_hangup_all)
        return -1;
    return m->ops->call_hangup_all(m);
}

int modem_call_send_dtmf(struct modem *m, const char *call_id, char digit)
{
    if (!m || !m->ops || !m->ops->call_send_dtmf || !digit ||
        !strchr("0123456789*#ABCDabcd", digit))
        return -1;
    return m->ops->call_send_dtmf(m, call_id, digit);
}
#endif

#if GSM2SIP_ENABLE_SMS
int modem_sms_send(struct modem *m, const char *number, const char *text, void *tx_ctx)
{
    char normalized[64];
    if (!m || !m->ops || !m->ops->sms_send || !text ||
        gsm_normalize_number(number, normalized, sizeof(normalized)) != 0)
        return -1;
    return m->ops->sms_send(m, normalized, text, tx_ctx);
}

int modem_sms_delete(struct modem *m, const char *sms_id)
{
    if (!m || !m->ops || !m->ops->sms_delete || !sms_id)
        return -1;
    return m->ops->sms_delete(m, sms_id);
}
#endif
