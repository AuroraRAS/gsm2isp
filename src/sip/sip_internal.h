#ifndef GSM2SIP_SIP_INTERNAL_H
#define GSM2SIP_SIP_INTERNAL_H

#include "sip/sip_ua.h"

#if GSM2SIP_HAVE_CALLER_ID_REFRESH
#include "sip/sip_caller_id.h"
#endif

#if GSM2SIP_ENABLE_SIP_REGISTRAR
#include "sip/sip_registrar.h"
#endif

#include <re.h>
#include <baresip.h>

#if GSM2SIP_ENABLE_VOICE && GSM2SIP_ENABLE_SIP_REGISTRAR
struct sip_invite_attempt {
    struct call *call;
    struct sa destination;
    char branch[128];
    bool starting;
    bool responded;
};
#endif

struct sip_ua {
    struct gsm2sip_config cfg;
    struct sip_ua_callbacks cbs;
    struct log log_hook;
    struct ua *ua;
#if GSM2SIP_ENABLE_SMS
    struct sip_lsnr *msg_lsnr;
#endif
#if GSM2SIP_ENABLE_SIP_REGISTRAR
    struct sip_registrar *registrar;
#endif
#if GSM2SIP_ENABLE_VOICE
    const struct sip_msg *incoming_invite;
#endif
#if GSM2SIP_ENABLE_VOICE && GSM2SIP_ENABLE_SIP_REGISTRAR
    struct sip_invite_attempt invite_attempt;
#endif
#if GSM2SIP_HAVE_DUMMY_VOICE
    struct call *established_call;
    bool dummy_voice_registered;
#endif
#if GSM2SIP_HAVE_CALLER_ID_REFRESH
    struct outgoing_call_dlg out_dlg;
#endif
    char local_user[256];
    char local_domain[128];
    char default_from_host[254];
#if GSM2SIP_HAVE_CUSTOM_AUDRV
    bool audrv_registered;
#endif
    bool bevent_registered;
    bool ua_inited;
    bool baresip_inited;
    bool conf_inited;
    bool upstream_registered;
};

const char *sip_ua_gsm_from_uri(const struct sip_ua *su, const char *number,
                                char *uri, size_t size);

bool sip_ua_msg_destination(const struct sip_ua *su, const struct sip_msg *msg,
                            char *out, size_t size);

#if GSM2SIP_ENABLE_SMS || GSM2SIP_HAVE_CALLER_ID_REFRESH
int sip_ua_account_auth_cb(char **user, char **pass, const char *realm, void *arg);
#endif

#if GSM2SIP_ENABLE_SMS
int sip_sms_listen_start(struct sip_ua *su);
void sip_sms_listen_stop(struct sip_ua *su);
#endif

#endif /* GSM2SIP_SIP_INTERNAL_H */
