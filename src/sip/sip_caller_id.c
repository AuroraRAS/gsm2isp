#include "sip/sip_caller_id.h"
#include "sip/sip_internal.h"
#include "common/log.h"
#include "common/strutil.h"

#include <re.h>
#include <baresip.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static struct sip_ua *g_trace_su = NULL;

static void out_dlg_reset(struct outgoing_call_dlg *dlg)
{
    tmr_cancel(&dlg->refresh_tmr);
    dlg->req = mem_deref(dlg->req);
    dlg->auth = mem_deref(dlg->auth);
    free(dlg->local_sdp);
    dlg->local_sdp = NULL;
    memset(dlg, 0, sizeof(*dlg));
    tmr_init(&dlg->refresh_tmr);
}

static bool rr_collect_cb(const struct sip_hdr *hdr, const struct sip_msg *msg, void *arg)
{
    (void)msg;
    struct outgoing_call_dlg *dlg = arg;
    if (!hdr || !pl_isset(&hdr->val))
        return false;

    size_t cur = strlen(dlg->route_hdrs);
    int n = re_snprintf(dlg->route_hdrs + cur, sizeof(dlg->route_hdrs) - cur,
                        "Route: %r\r\n", &hdr->val);
    if (n < 0 || (size_t)n >= sizeof(dlg->route_hdrs) - cur) {
        dlg->route_hdrs[cur] = '\0';
        return true;
    }

    if (!dlg->first_route[0]) {
        struct sip_addr addr;
        if (sip_addr_decode(&addr, &hdr->val) == 0 && pl_isset(&addr.auri)) {
            pl_strcpy(&addr.auri, dlg->first_route, sizeof(dlg->first_route));
        } else {
            char tmp[384];
            if (pl_strcpy(&hdr->val, tmp, sizeof(tmp)) == 0) {
                char *comma = strchr(tmp, ',');
                if (comma) *comma = '\0';
                char *lt = strchr(tmp, '<');
                char *gt = lt ? strchr(lt + 1, '>') : NULL;
                if (lt && gt) {
                    *gt = '\0';
                    gsm_strlcpy(dlg->first_route, lt + 1, sizeof(dlg->first_route));
                } else {
                    gsm_strlcpy(dlg->first_route, tmp, sizeof(dlg->first_route));
                }
            }
        }
    }
    return false;
}

static bool resolve_route_uri(const struct sip_ua *su, const struct outgoing_call_dlg *dlg,
                              struct uri *route_out)
{
    const char *raw = dlg->first_route[0] ? dlg->first_route : ua_outbound(su->ua);
    if (!raw || !*raw)
        return false;

    struct pl pl;
    pl_set_str(&pl, raw);
    if (uri_decode(route_out, &pl) == 0)
        return true;

    struct sip_addr addr;
    if (sip_addr_decode(&addr, &pl) == 0 && pl_isset(&addr.auri) &&
        uri_decode(route_out, &addr.auri) == 0)
        return true;

    return false;
}

static int out_dlg_try_refresh(struct sip_ua *su);

static void refresh_tmr_cb(void *arg)
{
    out_dlg_try_refresh((struct sip_ua *)arg);
}

static void sip_trace_cb(bool tx, enum sip_transp tp,
                         const struct sa *src, const struct sa *dst,
                         const uint8_t *pkt, size_t len, void *arg)
{
    (void)tp;
    (void)src;
    (void)dst;
    (void)arg;
    struct sip_ua *su = g_trace_su;
    if (!su || !pkt || len == 0)
        return;

    struct outgoing_call_dlg *dlg = &su->out_dlg;
    if (!dlg->capturing_invite && !dlg->call)
        return;

    struct mbuf *mb = mbuf_alloc(len);
    if (!mb)
        return;
    if (mbuf_write_mem(mb, pkt, len) != 0) {
        mem_deref(mb);
        return;
    }
    mbuf_set_pos(mb, 0);

    struct sip_msg *msg = NULL;
    int err = sip_msg_decode(&msg, mb);
    mem_deref(mb);
    if (err || !msg) {
        mem_deref(msg);
        return;
    }

    bool match = false;
    if (dlg->capturing_invite && tx && msg->req && pl_strcmp(&msg->met, "INVITE") == 0) {
        match = true;
    } else if (dlg->call) {
        const char *cid = call_id(dlg->call);
        if (cid && *cid && pl_strcmp(&msg->callid, cid) == 0)
            match = true;
        else if (dlg->callid[0] && pl_strcmp(&msg->callid, dlg->callid) == 0)
            match = true;
    }

    if (!match) {
        mem_deref(msg);
        return;
    }

    if (tx && msg->req && pl_strcmp(&msg->met, "INVITE") == 0 && !dlg->sent_extra_requests) {
        pl_strcpy(&msg->callid, dlg->callid, sizeof(dlg->callid));
        pl_strcpy(&msg->from.tag, dlg->from_tag, sizeof(dlg->from_tag));
        pl_strcpy(&msg->to.auri, dlg->to_auri, sizeof(dlg->to_auri));
        pl_strcpy(&msg->ruri, dlg->remote_target, sizeof(dlg->remote_target));
        const struct sip_hdr *chdr = sip_msg_hdr(msg, SIP_HDR_CONTACT);
        if (chdr && pl_isset(&chdr->val)) {
            struct sip_addr caddr;
            if (sip_addr_decode(&caddr, &chdr->val) == 0 && pl_isset(&caddr.auri))
                pl_strcpy(&caddr.auri, dlg->local_contact, sizeof(dlg->local_contact));
        }
        dlg->invite_cseq = msg->cseq.num;
        if (msg->cseq.num > dlg->last_cseq)
            dlg->last_cseq = msg->cseq.num;

        size_t sdp_len = msg->mb ? mbuf_get_left(msg->mb) : 0;
        if (sdp_len > 0) {
            char *sdp = malloc(sdp_len + 1);
            if (sdp) {
                memcpy(sdp, mbuf_buf(msg->mb), sdp_len);
                sdp[sdp_len] = '\0';
                free(dlg->local_sdp);
                dlg->local_sdp = sdp;
            }
        }
        dlg->has_invite = true;
    } else if (!tx && !msg->req &&
               pl_strcmp(&msg->cseq.met, "INVITE") == 0 &&
               msg->cseq.num == dlg->invite_cseq &&
               msg->scode >= 101 && msg->scode < 300 &&
               pl_isset(&msg->to.tag)) {
        pl_strcpy(&msg->to.tag, dlg->to_tag, sizeof(dlg->to_tag));
        const struct sip_hdr *chdr = sip_msg_hdr(msg, SIP_HDR_CONTACT);
        if (chdr && pl_isset(&chdr->val)) {
            struct sip_addr caddr;
            if (sip_addr_decode(&caddr, &chdr->val) == 0 && pl_isset(&caddr.auri))
                pl_strcpy(&caddr.auri, dlg->remote_target, sizeof(dlg->remote_target));
        }
        if (!dlg->route_hdrs[0] || msg->scode >= 200) {
            dlg->route_hdrs[0] = '\0';
            dlg->first_route[0] = '\0';
            sip_msg_hdr_apply(msg, false, SIP_HDR_RECORD_ROUTE, rr_collect_cb, dlg);
        }
        if (sip_msg_hdr(msg, SIP_HDR_ALLOW)) {
            dlg->allow_seen = true;
            dlg->peer_allows_update = sip_msg_hdr_has_value(msg, SIP_HDR_ALLOW, "UPDATE");
        }
        dlg->has_dialog = true;
        if (msg->scode >= 200)
            dlg->confirmed = true;

        if (dlg->pending_number[0] && !dlg->in_flight)
            tmr_start(&dlg->refresh_tmr, 0, refresh_tmr_cb, su);
    }

    mem_deref(msg);
}

static int send_id_refresh_request(struct sip_ua *su, bool is_reinvite, const char *from_uri);

static void id_refresh_resp_cb(int err, const struct sip_msg *msg, void *arg)
{
    struct sip_ua *su = arg;
    struct outgoing_call_dlg *dlg = &su->out_dlg;
    if (!err && msg && msg->scode < 200)
        return;

    if (!err && msg && !sip_request_loops(&dlg->loops, msg->scode) &&
        (msg->scode == 401 || msg->scode == 407) && dlg->auth) {
        err = sip_auth_authenticate(dlg->auth, msg);
        if (!err) {
            dlg->req = mem_deref(dlg->req);
            if (send_id_refresh_request(su, dlg->sent_reinvite, dlg->active_from_uri) == 0)
                return;
        } else if (err == EAUTH) {
            err = 0;
        }
    }

    dlg->in_flight = false;
    dlg->req = mem_deref(dlg->req);

    if (!dlg->call)
        return;

    if (!err && msg && msg->scode >= 200 && msg->scode < 300) {
        if (dlg->sent_reinvite) {
            struct uri route_uri;
            bool has_route = resolve_route_uri(su, dlg, &route_uri);
            char contact_hdr[320] = {0};
            if (dlg->local_contact[0])
                snprintf(contact_hdr, sizeof(contact_hdr), "Contact: <%s>\r\n", dlg->local_contact);
            sip_requestf(NULL, uag_sip(), false, "ACK", dlg->remote_target,
                         has_route ? &route_uri : NULL, NULL, NULL, NULL, NULL,
                         "%s"
                         "From: <%s>;tag=%s\r\n"
                         "To: <%s>;tag=%s\r\n"
                         "Call-ID: %s\r\n"
                         "CSeq: %u ACK\r\n"
                         "%s"
                         "Content-Length: 0\r\n\r\n",
                         dlg->route_hdrs,
                         dlg->active_from_uri, dlg->from_tag,
                         dlg->to_auri, dlg->to_tag,
                         dlg->callid,
                         dlg->req_cseq,
                         contact_hdr);
        }

        LOG_INF("sip", "refreshed caller identity to '%s' via %s",
                dlg->active_from_uri, dlg->sent_reinvite ? "re-INVITE" : "UPDATE");

        if (strcmp(dlg->pending_number, dlg->sent_number) == 0) {
            dlg->pending_number[0] = '\0';
        } else if (dlg->pending_number[0]) {
            out_dlg_try_refresh(su);
        }
    } else if (!err && msg && !dlg->sent_reinvite &&
               (msg->scode == 405 || msg->scode == 501)) {
        dlg->peer_rejects_update = true;
        LOG_INF("sip", "SIP peer rejected UPDATE (%u); will use re-INVITE", msg->scode);
        if (dlg->confirmed && dlg->pending_number[0])
            out_dlg_try_refresh(su);
    } else {
        if (err) {
            LOG_WRN("sip", "caller identity refresh (%s) transport error: %d",
                    dlg->sent_reinvite ? "re-INVITE" : "UPDATE", err);
        } else if (msg) {
            LOG_WRN("sip", "caller identity refresh (%s) rejected (%u %.*s)",
                    dlg->sent_reinvite ? "re-INVITE" : "UPDATE",
                    msg->scode, (int)msg->reason.l, msg->reason.p ? msg->reason.p : "");
        }
        dlg->pending_number[0] = '\0';
    }
}

static int send_id_refresh_request(struct sip_ua *su, bool is_reinvite, const char *from_uri)
{
    struct outgoing_call_dlg *dlg = &su->out_dlg;
    if (!dlg->auth) {
        int aerr = sip_auth_alloc(&dlg->auth, sip_ua_account_auth_cb, ua_account(su->ua), true);
        if (aerr)
            return aerr;
    }

    struct uri route_uri;
    bool has_route = resolve_route_uri(su, dlg, &route_uri);
    char contact_hdr[320] = {0};
    if (dlg->local_contact[0])
        snprintf(contact_hdr, sizeof(contact_hdr), "Contact: <%s>\r\n", dlg->local_contact);

    const char *method = is_reinvite ? "INVITE" : "UPDATE";
    uint32_t cseq = ++dlg->last_cseq;
    dlg->sent_extra_requests = true;
    dlg->in_flight = true;
    dlg->req_cseq = cseq;
    dlg->sent_reinvite = is_reinvite;
    if (dlg->active_from_uri != from_uri)
        gsm_strlcpy(dlg->active_from_uri, from_uri, sizeof(dlg->active_from_uri));

    int err;
    if (is_reinvite && dlg->local_sdp && dlg->local_sdp[0]) {
        size_t sdp_len = strlen(dlg->local_sdp);
        err = sip_requestf(&dlg->req, uag_sip(), true, method, dlg->remote_target,
                           has_route ? &route_uri : NULL, dlg->auth, NULL,
                           id_refresh_resp_cb, su,
                           "%s"
                           "From: <%s>;tag=%s\r\n"
                           "To: <%s>;tag=%s\r\n"
                           "Call-ID: %s\r\n"
                           "CSeq: %u %s\r\n"
                           "%s"
                           "P-Asserted-Identity: <%s>\r\n"
                           "Remote-Party-ID: <%s>;party=calling;screen=yes;privacy=off\r\n"
                           "Content-Type: application/sdp\r\n"
                           "Content-Length: %zu\r\n\r\n%s",
                           dlg->route_hdrs,
                           from_uri, dlg->from_tag,
                           dlg->to_auri, dlg->to_tag,
                           dlg->callid,
                           cseq, method,
                           contact_hdr,
                           from_uri,
                           from_uri,
                           sdp_len, dlg->local_sdp);
    } else {
        err = sip_requestf(&dlg->req, uag_sip(), true, method, dlg->remote_target,
                           has_route ? &route_uri : NULL, dlg->auth, NULL,
                           id_refresh_resp_cb, su,
                           "%s"
                           "From: <%s>;tag=%s\r\n"
                           "To: <%s>;tag=%s\r\n"
                           "Call-ID: %s\r\n"
                           "CSeq: %u %s\r\n"
                           "%s"
                           "P-Asserted-Identity: <%s>\r\n"
                           "Remote-Party-ID: <%s>;party=calling;screen=yes;privacy=off\r\n"
                           "Content-Length: 0\r\n\r\n",
                           dlg->route_hdrs,
                           from_uri, dlg->from_tag,
                           dlg->to_auri, dlg->to_tag,
                           dlg->callid,
                           cseq, method,
                           contact_hdr,
                           from_uri,
                           from_uri);
    }

    if (err) {
        dlg->in_flight = false;
        dlg->req = mem_deref(dlg->req);
    }
    return err;
}

static int out_dlg_try_refresh(struct sip_ua *su)
{
    struct outgoing_call_dlg *dlg = &su->out_dlg;
    if (!dlg->call || !dlg->has_invite || !dlg->has_dialog ||
        !dlg->pending_number[0] || dlg->in_flight)
        return 0;

    char from_uri[512];
    if (!sip_ua_gsm_from_uri(su, dlg->pending_number, from_uri, sizeof(from_uri))) {
        dlg->pending_number[0] = '\0';
        return 0;
    }

    bool is_reinvite = false;
    if (!dlg->confirmed) {
        if ((dlg->allow_seen && !dlg->peer_allows_update) || dlg->peer_rejects_update)
            return 0; /* Wait until confirmed dialog to send re-INVITE */
        is_reinvite = false;
    } else {
        if (dlg->allow_seen && dlg->peer_allows_update && !dlg->peer_rejects_update)
            is_reinvite = false;
        else
            is_reinvite = true;
    }

    sip_loopstate_reset(&dlg->loops);
    gsm_strlcpy(dlg->sent_number, dlg->pending_number, sizeof(dlg->sent_number));

    int err = send_id_refresh_request(su, is_reinvite, from_uri);
    if (err) {
        LOG_WRN("sip", "failed to send %s for caller identity refresh: %d",
                is_reinvite ? "re-INVITE" : "UPDATE", err);
        return -1;
    }
    return 0;
}

int sip_ua_refresh_caller_id(struct sip_ua *su, struct call *call,
                             const char *caller_number)
{
    if (!su || !su->ua || !call || !caller_number || !*caller_number)
        return -1;
    if (call != su->out_dlg.call)
        return -1;
    if (!su->cfg.wait_caller_id && su->cfg.sip_from_caller == 0)
        return 0;

    char normalized[64];
    if (gsm_normalize_number(caller_number, normalized, sizeof(normalized)) != 0)
        return -1;

    gsm_strlcpy(su->out_dlg.pending_number, normalized,
                sizeof(su->out_dlg.pending_number));
    return out_dlg_try_refresh(su);
}

struct outgoing_bye {
    struct sip_request *req;
    struct sip_auth *auth;
    struct sip_loopstate loops;
    char target[384];
    char route_uri_str[384];
    char route_hdrs[1024];
    char from_uri[512];
    char from_tag[128];
    char to_auri[256];
    char to_tag[128];
    char callid[256];
    uint32_t cseq;
};

static void outgoing_bye_destroy(void *arg)
{
    struct outgoing_bye *bye = arg;
    bye->req = mem_deref(bye->req);
    bye->auth = mem_deref(bye->auth);
}

static int outgoing_bye_send(struct outgoing_bye *bye);

static void outgoing_bye_resp_cb(int err, const struct sip_msg *msg, void *arg)
{
    struct outgoing_bye *bye = arg;
    if (!err && msg && msg->scode < 200)
        return;
    if (!err && msg && !sip_request_loops(&bye->loops, msg->scode) &&
        (msg->scode == 401 || msg->scode == 407) && bye->auth && uag_sip()) {
        err = sip_auth_authenticate(bye->auth, msg);
        if (!err) {
            bye->req = mem_deref(bye->req);
            bye->cseq++;
            if (outgoing_bye_send(bye) == 0)
                return;
        }
    }
    mem_deref(bye);
}

static int outgoing_bye_send(struct outgoing_bye *bye)
{
    if (!uag_sip())
        return EINVAL;

    struct uri route_uri;
    bool has_route = false;
    if (bye->route_uri_str[0]) {
        struct pl pl;
        pl_set_str(&pl, bye->route_uri_str);
        has_route = uri_decode(&route_uri, &pl) == 0;
    }

    return sip_requestf(&bye->req, uag_sip(), true, "BYE", bye->target,
                        has_route ? &route_uri : NULL, bye->auth, NULL,
                        outgoing_bye_resp_cb, bye,
                        "%s"
                        "From: <%s>;tag=%s\r\n"
                        "To: <%s>;tag=%s\r\n"
                        "Call-ID: %s\r\n"
                        "CSeq: %u BYE\r\n"
                        "Content-Length: 0\r\n\r\n",
                        bye->route_hdrs,
                        bye->from_uri, bye->from_tag,
                        bye->to_auri, bye->to_tag,
                        bye->callid,
                        bye->cseq);
}

static void send_in_dialog_bye(struct sip_ua *su)
{
    struct outgoing_call_dlg *dlg = &su->out_dlg;
    struct outgoing_bye *bye = mem_zalloc(sizeof(*bye), outgoing_bye_destroy);
    if (!bye)
        return;

    if (sip_auth_alloc(&bye->auth, sip_ua_account_auth_cb, ua_account(su->ua), true) != 0) {
        mem_deref(bye);
        return;
    }

    gsm_strlcpy(bye->target, dlg->remote_target, sizeof(bye->target));
    const char *raw_route = dlg->first_route[0] ? dlg->first_route : ua_outbound(su->ua);
    if (raw_route)
        gsm_strlcpy(bye->route_uri_str, raw_route, sizeof(bye->route_uri_str));
    gsm_strlcpy(bye->route_hdrs, dlg->route_hdrs, sizeof(bye->route_hdrs));
    if (dlg->active_from_uri[0])
        gsm_strlcpy(bye->from_uri, dlg->active_from_uri, sizeof(bye->from_uri));
    else
        gsm_strlcpy(bye->from_uri, account_aor(ua_account(su->ua)), sizeof(bye->from_uri));
    gsm_strlcpy(bye->from_tag, dlg->from_tag, sizeof(bye->from_tag));
    gsm_strlcpy(bye->to_auri, dlg->to_auri, sizeof(bye->to_auri));
    gsm_strlcpy(bye->to_tag, dlg->to_tag, sizeof(bye->to_tag));
    gsm_strlcpy(bye->callid, dlg->callid, sizeof(bye->callid));
    bye->cseq = ++dlg->last_cseq;

    if (outgoing_bye_send(bye) != 0)
        mem_deref(bye);
}

void sip_caller_id_init(struct sip_ua *su)
{
    tmr_init(&su->out_dlg.refresh_tmr);
    g_trace_su = su;
    sip_set_trace_handler(uag_sip(), sip_trace_cb);
}

void sip_caller_id_close(struct sip_ua *su)
{
    out_dlg_reset(&su->out_dlg);
    if (g_trace_su == su)
        g_trace_su = NULL;
    sip_set_trace_handler(uag_sip(), NULL);
}

void sip_caller_id_begin_invite(struct sip_ua *su, const char *from_uri)
{
    out_dlg_reset(&su->out_dlg);
    su->out_dlg.capturing_invite = true;
    if (from_uri)
        gsm_strlcpy(su->out_dlg.active_from_uri, from_uri, sizeof(su->out_dlg.active_from_uri));
}

void sip_caller_id_end_invite(struct sip_ua *su, struct call *call, int err)
{
    su->out_dlg.capturing_invite = false;
    if (err) {
        out_dlg_reset(&su->out_dlg);
        return;
    }
    su->out_dlg.call = call;
}

void sip_caller_id_on_established(struct sip_ua *su, struct call *call)
{
    if (call && call == su->out_dlg.call) {
        su->out_dlg.confirmed = true;
        if (su->out_dlg.pending_number[0] && !su->out_dlg.in_flight)
            out_dlg_try_refresh(su);
    }
}

void sip_caller_id_on_closed(struct sip_ua *su, struct call *call)
{
    if (call && call == su->out_dlg.call)
        out_dlg_reset(&su->out_dlg);
}

void sip_caller_id_before_hangup(struct sip_ua *su, struct call *call)
{
    if (call && call == su->out_dlg.call) {
        if (su->out_dlg.has_dialog && su->out_dlg.sent_extra_requests &&
            call_state(call) == CALL_STATE_ESTABLISHED) {
            send_in_dialog_bye(su);
        }
        out_dlg_reset(&su->out_dlg);
    }
}
