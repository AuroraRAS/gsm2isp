#ifndef GSM2SIP_SIP_CALLER_ID_H
#define GSM2SIP_SIP_CALLER_ID_H

#include <re.h>
#include <stdbool.h>
#include <stdint.h>

struct call;
struct sip_ua;

struct outgoing_call_dlg {
    struct call *call;
    bool capturing_invite;
    bool has_invite;
    bool has_dialog;
    bool confirmed;
    bool allow_seen;
    bool peer_allows_update;
    bool peer_rejects_update;
    bool sent_extra_requests;
    bool in_flight;
    bool sent_reinvite;

    uint32_t invite_cseq;
    uint32_t last_cseq;
    uint32_t req_cseq;

    char callid[256];
    char from_tag[128];
    char to_auri[256];
    char to_tag[128];
    char remote_target[384];
    char local_contact[256];
    char first_route[384];
    char route_hdrs[1024];
    char *local_sdp;

    char pending_number[64];
    char sent_number[64];
    char active_from_uri[512];

    struct sip_request *req;
    struct sip_auth *auth;
    struct sip_loopstate loops;
    struct tmr refresh_tmr;
};

void sip_caller_id_init(struct sip_ua *su);
void sip_caller_id_close(struct sip_ua *su);
void sip_caller_id_trace(struct sip_ua *su, bool tx, const struct sip_msg *msg);
void sip_caller_id_begin_invite(struct sip_ua *su, const char *from_uri);
void sip_caller_id_end_invite(struct sip_ua *su, struct call *call, int err);
void sip_caller_id_on_established(struct sip_ua *su, struct call *call);
void sip_caller_id_on_closed(struct sip_ua *su, struct call *call);
void sip_caller_id_before_hangup(struct sip_ua *su, struct call *call);

#endif /* GSM2SIP_SIP_CALLER_ID_H */
