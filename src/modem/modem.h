#ifndef GSM2SIP_MODEM_H
#define GSM2SIP_MODEM_H

#include "common/build_config.h"
#include "common/config.h"

#include <stdbool.h>
#include <stdint.h>

enum modem_state {
    MODEM_STATE_DISCONNECTED = 0,
    MODEM_STATE_INITIALIZING,
    MODEM_STATE_NO_SIM,
    MODEM_STATE_DISABLED,
    MODEM_STATE_READY,       /* Enabled, may still be searching for network */
    MODEM_STATE_REGISTERED,  /* Registered on cellular network */
    MODEM_STATE_FAILED
};

#if GSM2SIP_ENABLE_VOICE
enum modem_call_dir {
    MODEM_CALL_DIR_UNKNOWN = 0,
    MODEM_CALL_DIR_INCOMING,
    MODEM_CALL_DIR_OUTGOING
};

enum modem_call_state {
    MODEM_CALL_UNKNOWN = 0,
    MODEM_CALL_DIALING,
    MODEM_CALL_RINGING_OUT,
    MODEM_CALL_RINGING_IN,
    MODEM_CALL_ACTIVE,
    MODEM_CALL_HELD,
    MODEM_CALL_TERMINATED
};

enum modem_call_reason {
    MODEM_CALL_REASON_UNKNOWN = 0,
    MODEM_CALL_REASON_NORMAL,
    MODEM_CALL_REASON_BUSY,
    MODEM_CALL_REASON_NO_ANSWER,
    MODEM_CALL_REASON_ERROR
};
#endif

struct modem_info {
    char backend_name[32];
    char path_or_port[128];
    char manufacturer[64];
    char model[64];
    char revision[64];
    char imei[32];
    char operator_name[64];
    char own_number[32];
    int signal_quality;      /* 0..100, or -1 if unknown */
    enum modem_state state;
    char state_detail[128];
    bool has_voice;
    bool has_messaging;
};

#if GSM2SIP_ENABLE_VOICE
struct modem_call_event {
    char call_id[128];       /* D-Bus call path or serial call token */
    char number[64];
    char audio_port[64];     /* Optional MM audio port hint */
    enum modem_call_dir dir;
    enum modem_call_state state;
    enum modem_call_reason reason;
};
#endif

#if GSM2SIP_ENABLE_SMS
struct modem_sms_event {
    /* Strings referenced by pointers are valid for the duration of the callback. */
    const char *sms_id;
    char sender[64];
    char timestamp[48];
    const char *text;
};

struct modem_sms_result {
    void *tx_ctx;
    bool success;
    char error_msg[128];
};
#endif

struct modem_callbacks {
    void (*on_state_change)(const struct modem_info *info, void *userdata);
#if GSM2SIP_ENABLE_VOICE
    void (*on_call_event)(const struct modem_call_event *ev, void *userdata);
    void (*on_call_dtmf)(const char *call_id, char digit, void *userdata);
#endif
#if GSM2SIP_ENABLE_SMS
    void (*on_sms_received)(const struct modem_sms_event *sms, void *userdata);
    void (*on_sms_sent)(const struct modem_sms_result *res, void *userdata);
#endif
    void *userdata;
};

struct modem;

struct modem_ops {
    int  (*start)(struct modem *m);
    void (*stop)(struct modem *m);
    void (*destroy)(struct modem *m);
    void (*get_info)(struct modem *m, struct modem_info *out);
#if GSM2SIP_ENABLE_VOICE
    int  (*call_dial)(struct modem *m, const char *number);
    int  (*call_accept)(struct modem *m, const char *call_id);
    int  (*call_hangup)(struct modem *m, const char *call_id);
    int  (*call_hangup_all)(struct modem *m);
    int  (*call_send_dtmf)(struct modem *m, const char *call_id, char digit);
#endif
#if GSM2SIP_ENABLE_SMS
    int  (*sms_send)(struct modem *m, const char *number, const char *text, void *tx_ctx);
    int  (*sms_delete)(struct modem *m, const char *sms_id);
#endif
};

struct modem {
    const struct modem_ops *ops;
    struct gsm2sip_config cfg;
    struct modem_callbacks cbs;
    void *priv;
};

/**
 * Create and start the appropriate modem backend according to cfg->modem_backend:
 *   - MODEM_BACKEND_MM: ModemManager only
 *   - MODEM_BACKEND_SERIAL: Direct AT serial port only
 *   - MODEM_BACKEND_DUMMY: Simulated calls and SMS
 *   - MODEM_BACKEND_AUTO: Try ModemManager first; if D-Bus/ModemManager is
 *     unavailable or no matching modem is found AND serial_port is configured,
 *     automatically fall back to serial AT port.
 */
int modem_create(const struct gsm2sip_config *cfg,
                 const struct modem_callbacks *cbs,
                 struct modem **out);

void modem_destroy(struct modem *m);
void modem_get_info(struct modem *m, struct modem_info *out);

#if GSM2SIP_ENABLE_VOICE
int modem_call_dial(struct modem *m, const char *number);
int modem_call_accept(struct modem *m, const char *call_id);
int modem_call_hangup(struct modem *m, const char *call_id);
int modem_call_hangup_all(struct modem *m);
int modem_call_send_dtmf(struct modem *m, const char *call_id, char digit);
#endif

#if GSM2SIP_ENABLE_SMS
int modem_sms_send(struct modem *m, const char *number, const char *text, void *tx_ctx);
int modem_sms_delete(struct modem *m, const char *sms_id);
#endif

const char *modem_state_str(enum modem_state st);
#if GSM2SIP_ENABLE_VOICE
const char *modem_call_state_str(enum modem_call_state st);
#endif
bool modem_state_is_operational(enum modem_state st);

/* Backend constructors */
#if GSM2SIP_ENABLE_MODEM_MM
struct modem *modem_mm_create(const struct gsm2sip_config *cfg,
                              const struct modem_callbacks *cbs);
#endif
#if GSM2SIP_ENABLE_MODEM_SERIAL
struct modem *modem_serial_create(const struct gsm2sip_config *cfg,
                                  const struct modem_callbacks *cbs);
#endif
#if GSM2SIP_ENABLE_MODEM_DUMMY
struct modem *modem_dummy_create(const struct gsm2sip_config *cfg,
                                 const struct modem_callbacks *cbs);
#endif

#endif /* GSM2SIP_MODEM_H */
