#include "sip/sip_ua.h"
#include "sip/sip_registrar.h"
#include "audio/baresip_audrv.h"
#include "common/config.h"
#include "common/log.h"
#include "common/strutil.h"
#include "modem/modem.h"

#include <re.h>
#include <baresip.h>
#include <glib.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

struct sip_sms_tx {
    struct sip_strans *st;
    struct sip_msg *msg;
};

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

struct sip_ua {
    struct gsm2sip_config cfg;
    struct sip_ua_callbacks cbs;
    struct log log_hook;
    struct ua *ua;
    struct sip_lsnr *msg_lsnr;
    struct sip_registrar *registrar;
    const struct sip_msg *incoming_invite;
    struct call *established_call;
    struct outgoing_call_dlg out_dlg;
    char local_user[256];
    char local_domain[128];
    char default_from_host[254];
    bool audrv_registered;
    bool dummy_voice_registered;
    bool bevent_registered;
    bool ua_inited;
    bool baresip_inited;
    bool conf_inited;
    bool upstream_registered;
};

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

static void ua_exit_cb(void *arg)
{
    struct sip_ua *su = arg;
    LOG_DBG("sip", "UA subsystem exited");
    if (su && su->cbs.on_exit)
        su->cbs.on_exit(su->cbs.userdata);
}

static void extract_aor_parts(const char *aor, char *user_out, size_t user_sz,
                              char *dom_out, size_t dom_sz)
{
    user_out[0] = '\0';
    dom_out[0] = '\0';
    if (!aor)
        return;

    const char *p = aor;
    const char *lt = strchr(p, '<');
    if (lt) p = lt + 1;
    if (strncasecmp(p, "sips:", 5) == 0) p += 5;
    else if (strncasecmp(p, "sip:", 4) == 0) p += 4;

    const char *at = strchr(p, '@');
    if (at) {
        size_t ulen = (size_t)(at - p);
        if (ulen >= user_sz) ulen = user_sz - 1;
        memcpy(user_out, p, ulen);
        user_out[ulen] = '\0';
        p = at + 1;
    }

    size_t dlen = 0;
    while (*p && *p != ';' && *p != '>' && *p != '?' && dlen + 1 < dom_sz)
        dom_out[dlen++] = *p++;
    dom_out[dlen] = '\0';
}

static bool normalize_sip_number(const struct pl *value, const char *local_user,
                                 bool uri_user, char *out, size_t size)
{
    char number[128];
    if (!pl_isset(value))
        return false;
    if (uri_user) {
        int len = re_snprintf(number, sizeof(number), "%H", uri_user_unescape, value);
        if (len < 0 || (size_t)len >= sizeof(number) || (size_t)len != strlen(number))
            return false;
    } else if (pl_strcpy(value, number, sizeof(number))) {
        return false;
    }
    return (!local_user || strcasecmp(number, local_user) != 0) &&
           gsm_normalize_number(number, out, size) == 0;
}

static bool sip_msg_destination(const struct sip_ua *su, const struct sip_msg *msg,
                                char *out, size_t size)
{
    const struct sip_hdr *hdr = sip_msg_xhdr(msg, "X-GSM-To");
    if (hdr)
        return normalize_sip_number(&hdr->val, NULL, false, out, size);

    return normalize_sip_number(&msg->uri.user, su->local_user, true, out, size) ||
           normalize_sip_number(&msg->to.uri.user, su->local_user, true, out, size);
}

/* Baresip passes a formatted errno as the reason for a failed SIP transport. */
static bool is_sip_transport_error(const char *reason)
{
    const int errors[] = {
        ECONNABORTED, ECONNREFUSED, ECONNRESET, EHOSTUNREACH, ENETDOWN,
        ENETRESET, ENETUNREACH, ENOTCONN, EPIPE, ETIMEDOUT
    };
    if (!reason || !*reason)
        return false;
    for (size_t i = 0; i < sizeof(errors) / sizeof(errors[0]); ++i) {
        char error[128];
        if (re_snprintf(error, sizeof(error), "%m", errors[i]) >= 0 &&
            strcmp(reason, error) == 0)
            return true;
    }
    return false;
}

static void bevent_cb(enum bevent_ev ev, struct bevent *event, void *arg)
{
    struct sip_ua *su = arg;
    struct call *call = bevent_get_call(event);
    const char *txt = bevent_get_text(event);
    const char *aor = su->ua ? account_aor(ua_account(su->ua)) : su->cfg.sip_aor;

    switch (ev) {
    case BEVENT_SIPSESS_CONN: {
        const struct sip_msg *msg = bevent_get_msg(event);
        struct ua *u = msg ? uag_find_msg(msg) : NULL;
        if (u && u == su->ua) {
            if (!sip_registrar_allows(su->registrar, msg)) {
                char src[64] = {0};
                re_snprintf(src, sizeof(src), "%J", &msg->src);
                LOG_WRN("sip",
                        "rejecting SIP INVITE from %s (403 Registration Required; client must REGISTER account '%s' over UDP)",
                        src, su->cfg.sip_account);
                sip_treply(NULL, uag_sip(), msg, 403, "Registration Required");
                break;
            }
            su->incoming_invite = msg;
            int aerr = ua_accept(u, msg);
            su->incoming_invite = NULL;
            if (aerr)
                LOG_WRN("sip", "ua_accept failed: %d", aerr);
        }
        break;
    }
    case BEVENT_REGISTERING:
        LOG_INF("sip", "registering SIP account '%s'", aor);
        break;
    case BEVENT_REGISTER_OK:
        LOG_INF("sip", "SIP registration OK for account '%s' (%s)", aor, txt ? txt : "");
        su->upstream_registered = true;
        break;
    case BEVENT_REGISTER_FAIL:
        if (su->upstream_registered) {
            LOG_WRN("sip", "SIP registration lost for account '%s': %s", aor, txt ? txt : "");
        } else {
            LOG_WRN("sip", "SIP registration failed for account '%s': %s", aor, txt ? txt : "");
        }
        if (is_sip_transport_error(txt))
            LOG_WRN("sip", "SIP connection failed during registration for account '%s': %s", aor, txt);
        su->upstream_registered = false;
        break;
    case BEVENT_UNREGISTERING:
        LOG_INF("sip", "SIP unregistering account '%s'", aor);
        su->upstream_registered = false;
        break;
    case BEVENT_CALL_INCOMING: {
        if (!call)
            break;
        const char *peer = call_peeruri(call);
        const char *local = call_localuri(call);
        char dest[64] = {0};

        if (su->incoming_invite)
            sip_msg_destination(su, su->incoming_invite, dest, sizeof(dest));
        else if (local)
            gsm_extract_uri_number(local, su->local_user, dest, sizeof(dest));

        LOG_INF("sip", "incoming SIP call peer='%s' number='%s' call-id='%s'",
                peer ? peer : "", dest[0] ? dest : "unknown", call_id(call));

        if (su->cbs.on_call_incoming)
            su->cbs.on_call_incoming(call, peer ? peer : "", dest, su->cbs.userdata);
        break;
    }
    case BEVENT_CALL_RINGING:
    case BEVENT_CALL_PROGRESS:
        LOG_INF("sip", "SIP call ringing/progress (%s)",
                call ? call_peeruri(call) : "");
        if (call && su->cbs.on_call_ringing)
            su->cbs.on_call_ringing(call, su->cbs.userdata);
        break;
    case BEVENT_CALL_ANSWERED:
        if (call)
            LOG_INF("sip", "SIP call answered peer='%s' call-id='%s'",
                    call_peeruri(call), call_id(call));
        break;
    case BEVENT_CALL_ESTABLISHED:
        if (call)
            LOG_INF("sip", "SIP call established peer='%s' call-id='%s'",
                    call_peeruri(call), call_id(call));
        if (call && su->dummy_voice_registered) {
            su->established_call = call;
            baresip_dummy_voice_set_active(true);
        }
        if (call && call == su->out_dlg.call) {
            su->out_dlg.confirmed = true;
            if (su->out_dlg.pending_number[0] && !su->out_dlg.in_flight)
                out_dlg_try_refresh(su);
        }
        if (call && su->cbs.on_call_established)
            su->cbs.on_call_established(call, su->cbs.userdata);
        break;
    case BEVENT_CALL_CLOSED:
        if (call) {
            if (is_sip_transport_error(txt))
                LOG_WRN("sip", "SIP connection lost peer='%s' call-id='%s' reason='%s'",
                        call_peeruri(call), call_id(call), txt);
            LOG_INF("sip", "SIP call ended peer='%s' call-id='%s' reason='%s'",
                    call_peeruri(call), call_id(call), txt && *txt ? txt : "session closed");
        }
        if (call && call == su->established_call) {
            su->established_call = NULL;
            baresip_dummy_voice_set_active(false);
        }
        if (call && call == su->out_dlg.call)
            out_dlg_reset(&su->out_dlg);
        if (call && su->cbs.on_call_closed)
            su->cbs.on_call_closed(call, txt ? txt : "", su->cbs.userdata);
        break;
    case BEVENT_CALL_DTMF_START:
        if (call && txt && txt[0]) {
            LOG_DBG("sip", "SIP DTMF received: '%c'", txt[0]);
            if (su->cbs.on_call_dtmf)
                su->cbs.on_call_dtmf(call, txt[0], su->cbs.userdata);
        }
        break;
    case BEVENT_AUDIO_ERROR:
        LOG_ERR("sip", "baresip audio error: %s", txt ? txt : "");
        break;
    default:
        LOG_DBG("sip", "event %s (%s)", bevent_str(ev), txt ? txt : "");
        break;
    }
}

static bool sip_in_msg_handler(const struct sip_msg *msg, void *arg)
{
    struct sip_ua *su = arg;
    if (!msg || !msg->req)
        return false;
    if (pl_strcasecmp(&msg->met, "MESSAGE") != 0)
        return false;
    if (!su->ua || uag_find_msg(msg) != su->ua) {
        sip_treply(NULL, uag_sip(), msg, 404, "Not Found");
        return true;
    }
    if (!sip_registrar_allows(su->registrar, msg)) {
        char src[64] = {0};
        re_snprintf(src, sizeof(src), "%J", &msg->src);
        LOG_WRN("sip",
                "rejecting SIP MESSAGE from %s (403 Registration Required; client must REGISTER account '%s' over UDP)",
                src, su->cfg.sip_account);
        sip_treply(NULL, uag_sip(), msg, 403, "Registration Required");
        return true;
    }
    if (!ua_req_check_origin(su->ua, msg)) {
        sip_treply(NULL, uag_sip(), msg, 403, "Forbidden");
        return true;
    }
    if (pl_isset(&msg->ctyp.type) && !msg_ctype_cmp(&msg->ctyp, "text", "plain")) {
        sip_treply(NULL, uag_sip(), msg, 415, "Unsupported Media Type");
        return true;
    }

    char body[GSM_SMS_TEXT_CAPACITY + 128];
    size_t blen = msg->mb ? mbuf_get_left(msg->mb) : 0;
    if (pl_isset(&msg->clen)) {
        size_t declared = pl_u32(&msg->clen);
        if (declared > blen) {
            sip_treply(NULL, uag_sip(), msg, 400, "Bad Request");
            return true;
        }
        blen = declared;
    }
    if (blen >= sizeof(body)) {
        sip_treply(NULL, uag_sip(), msg, 413, "Message Too Large");
        return true;
    }
    if (msg->mb && blen > 0)
        memcpy(body, mbuf_buf(msg->mb), blen);
    body[blen] = '\0';
    if (!g_utf8_validate(body, (gssize)blen, NULL)) {
        sip_treply(NULL, uag_sip(), msg, 400, "Bad Request");
        return true;
    }

    char from_uri[160] = {0};
    pl_strcpy(&msg->from.auri, from_uri, sizeof(from_uri));

    /* Resolve destination phone number */
    char dest[64] = {0};
    const char *sms_text = body;

    bool have_dest = sip_msg_destination(su, msg, dest, sizeof(dest));
    if (!have_dest && !sip_msg_xhdr(msg, "X-GSM-To"))
        have_dest = gsm_parse_sms_body_target(body, dest, sizeof(dest), &sms_text) == 0;
    if (!have_dest || !*sms_text) {
        LOG_WRN("sip", "rejecting SIP MESSAGE from '%s': missing destination or text",
                from_uri);
        sip_treply(NULL, uag_sip(), msg, 400, "Bad Request");
        return true;
    }
    if (strlen(sms_text) >= GSM_SMS_TEXT_CAPACITY) {
        sip_treply(NULL, uag_sip(), msg, 413, "Message Too Large");
        return true;
    }

    struct sip_sms_tx *tx = calloc(1, sizeof(*tx));
    if (!tx) {
        sip_reply(uag_sip(), msg, 500, "Server Internal Error");
        return true;
    }
    tx->msg = mem_ref((void *)msg);
    int err = sip_strans_alloc(&tx->st, uag_sip(), msg, NULL, NULL);
    if (err) {
        LOG_WRN("sip", "sip_strans_alloc failed (%d)", err);
        sip_reply(uag_sip(), msg, 500, "Server Internal Error");
        sip_ua_sms_tx_free(tx);
        return true;
    }

    if (su->cbs.on_sms_incoming) {
        su->cbs.on_sms_incoming(tx, from_uri, dest, sms_text, su->cbs.userdata);
    } else {
        sip_ua_sms_reply(tx, 503, "Service Unavailable");
    }

    return true;
}

struct outgoing_sms {
    struct sip_ua *su;
    struct sip_dialog *dialog;
    struct sip_request *request;
    struct sip_auth *auth;
    struct sip_loopstate loops;
    char *headers;
    char *body;
    char sender[64];
    char *id;
};

static void outgoing_sms_destroy(void *arg)
{
    struct outgoing_sms *sms = arg;
    mem_deref(sms->request);
    mem_deref(sms->dialog);
    mem_deref(sms->auth);
    mem_deref(sms->headers);
    mem_deref(sms->body);
    mem_deref(sms->id);
}

static int outgoing_sms_auth(char **user, char **pass, const char *realm, void *arg)
{
    return account_auth(arg, user, pass, realm);
}

static int outgoing_sms_send(struct outgoing_sms *sms);

static void sip_out_msg_resp_cb(int err, const struct sip_msg *msg, void *arg)
{
    struct outgoing_sms *sms = arg;
    if (!err && msg && msg->scode < 200)
        return;
    if (!err && msg && !sip_request_loops(&sms->loops, msg->scode) &&
        (msg->scode == 401 || msg->scode == 407)) {
        err = sip_auth_authenticate(sms->auth, msg);
        if (!err) {
            err = outgoing_sms_send(sms);
            if (!err)
                return;
        } else if (err == EAUTH) {
            err = 0;
        }
    }
    const char *target = sip_dialog_uri(sms->dialog);
    if (err) {
        LOG_WRN("sip", "outgoing SIP MESSAGE transport error for GSM number='%s' peer='%s': %s (%d)",
                sms->sender, target, strerror(err), err);
    } else if (msg && msg->scode >= 200 && msg->scode < 300) {
        LOG_INF("sip", "outgoing SIP MESSAGE delivered (%u %.*s)",
                msg->scode, (int)msg->reason.l, msg->reason.p ? msg->reason.p : "");
        gsm_log_sms("SMS sent to SIP", sms->sender, target, sms->body);
        if (sms->su->cbs.on_sms_delivered && sms->id && sms->id[0])
            sms->su->cbs.on_sms_delivered(sms->id, sms->su->cbs.userdata);
    } else if (msg) {
        LOG_WRN("sip", "outgoing SIP MESSAGE rejected for GSM number='%s' peer='%s' (%u %.*s)",
                sms->sender, target, msg->scode, (int)msg->reason.l, msg->reason.p ? msg->reason.p : "");
    }
    mem_deref(sms);
}

static int outgoing_sms_send(struct outgoing_sms *sms)
{
    return sip_drequestf(&sms->request, uag_sip(), true, "MESSAGE", sms->dialog,
                         0, sms->auth, NULL, sip_out_msg_resp_cb, sms,
                         "%s%s", sms->headers, sms->body);
}

static int load_module(const char *path, const char *name, bool required)
{
    int err = module_load(path, name);
    if (err) {
        if (required)
            LOG_ERR("sip", "failed to load required baresip module '%s' from '%s' (%d)",
                    name, path, err);
        else
            LOG_DBG("sip", "optional baresip module '%s' not loaded (%d)", name, err);
    }
    return required ? err : 0;
}

struct loopback_discovery {
    struct network *net;
    int error;
};

static bool add_loopback_address(const char *ifname, const struct sa *addr, void *arg)
{
    struct loopback_discovery *discovery = arg;
    if (sa_is_loopback(addr) && net_af_enabled(discovery->net, sa_af(addr)))
        discovery->error = net_add_address_ifname(discovery->net, addr, ifname);
    return discovery->error != 0;
}

int sip_ua_create(const struct gsm2sip_config *cfg,
                  const struct sip_ua_callbacks *cbs,
                  struct sip_ua **out)
{
    if (!cfg || !out)
        return -1;
    *out = NULL;

    const char *listen = cfg->sip_listen;
    struct sa laddr;
    sa_init(&laddr, AF_UNSPEC);
    if (listen[0] && sa_decode(&laddr, listen, strlen(listen)) &&
        sa_set_str(&laddr, listen, 0)) {
        LOG_ERR("sip", "invalid SIP listen address '%s'", cfg->sip_listen);
        return -1;
    }
    bool wildcard = sa_is_any(&laddr);

    struct sip_ua *su = calloc(1, sizeof(*su));
    if (!su)
        return -1;
    su->cfg = *cfg;
    if (cbs)
        su->cbs = *cbs;

    extract_aor_parts(cfg->sip_aor,
                      su->local_user, sizeof(su->local_user),
                      su->local_domain, sizeof(su->local_domain));
    if (!su->local_domain[0])
        gsm_strlcpy(su->local_domain, "localhost", sizeof(su->local_domain));
    tmr_init(&su->out_dlg.refresh_tmr);
    if (cfg->modem_backend == MODEM_BACKEND_DUMMY)
        gsm_strlcpy(su->default_from_host, "dummy", sizeof(su->default_from_host));

    /* Build programmatic baresip config buffer */
    char cfgbuf[2048];
    bool dummy_voice = (cfg->modem_backend == MODEM_BACKEND_DUMMY);
    const char *au_mod = (cfg->audio_backend == AUDIO_BACKEND_PIPEWIRE)
        ? "pipewire" : "gsm2sip";
    const char *au_in_mod = dummy_voice ? "gsm2sip_dummy" : au_mod;
    const char *au_in_dev = dummy_voice
        ? "voice"
        : ((cfg->audio_backend == AUDIO_BACKEND_PIPEWIRE) ? cfg->audio_in : "in");
    const char *au_out_dev = (cfg->audio_backend == AUDIO_BACKEND_PIPEWIRE)
        ? cfg->audio_out : "out";

    int n = snprintf(cfgbuf, sizeof(cfgbuf),
                     "sip_listen\t\t%s\n"
                     "call_max_calls\t\t4\n"
                     "call_accept\t\tno\n"
                     "call_hold_other_calls\tno\n"
                     "audio_player\t\t%s,%s\n"
                     "audio_source\t\t%s,%s\n"
                     "audio_alert\t\t%s,%s\n"
                     "ausrc_format\t\ts16\n"
                     "auplay_format\t\ts16\n"
                     "auenc_format\t\ts16\n"
                     "audec_format\t\ts16\n"
                     "audio_buffer\t\t20-160\n"
                     "audio_telev_pt\t\t101\n"
                     "module_path\t\t%s\n",
                     listen,
                     au_mod, au_out_dev,
                     au_in_mod, au_in_dev,
                     au_mod, au_out_dev,
                     cfg->sip_module_path);
    if (n <= 0 || (size_t)n >= sizeof(cfgbuf)) {
        free(su);
        return -1;
    }

    int err = conf_configure_buf((const uint8_t *)cfgbuf, (size_t)n);
    if (err) {
        LOG_ERR("sip", "conf_configure_buf failed: %d", err);
        goto fail;
    }
    su->conf_inited = true;
    conf_config()->audio.srate_src = cfg->audio_srate;
    conf_config()->audio.srate_play = cfg->audio_srate;
    if (wildcard)
        conf_config()->net.af = AF_UNSPEC;

    err = baresip_init(conf_config());
    if (err) {
        LOG_ERR("sip", "baresip_init failed: %d", err);
        goto fail;
    }
    su->baresip_inited = true;

    /* Redirect baresip internal logs into our unified logger */
    log_enable_stdout(false);
    log_level_set(cfg->log_level >= GSM_LOG_DEBUG ? LEVEL_DEBUG : LEVEL_INFO);
    su->log_hook.h = gsm_log_baresip_cb;
    log_register_handler(&su->log_hook);

    /* Register custom audio driver unless using baresip's native pipewire module */
    if (cfg->audio_backend != AUDIO_BACKEND_PIPEWIRE) {
        if (baresip_audrv_register(cfg) != 0)
            goto fail;
        su->audrv_registered = true;
    } else {
        if (load_module(cfg->sip_module_path, "pipewire.so", true))
            goto fail;
    }

    if (dummy_voice) {
        if (baresip_dummy_voice_register("tests/voice.wav") != 0)
            goto fail;
        su->dummy_voice_registered = true;
    }

    /* Load audio codecs & DSP filters */
    if (load_module(cfg->sip_module_path, "g711.so", true) ||
        load_module(cfg->sip_module_path, "auconv.so", true) ||
        load_module(cfg->sip_module_path, "auresamp.so", true))
        goto fail;
    load_module(cfg->sip_module_path, "l16.so", false);
    load_module(cfg->sip_module_path, "in_band_dtmf.so", false);

    struct network *net = baresip_network();
    if (sa_isset(&laddr, SA_ADDR)) {
        /* Baresip's discovery omits loopback. Include any explicit bind address. */
        sa_set_port(&laddr, 0);
        err = net_add_address_ifname(net, &laddr, sa_is_loopback(&laddr) ? "lo" : "eth");
        if (err) {
            LOG_ERR("sip", "could not add SIP listen address '%s': %d", cfg->sip_listen, err);
            goto fail;
        }
    } else if (wildcard) {
        /* The network address list initially excludes loopback interfaces. */
        struct loopback_discovery discovery = { .net = net };
        err = net_if_apply(add_loopback_address, &discovery);
        if (err || discovery.error) {
            LOG_ERR("sip", "could not add loopback SIP addresses: %d", err ? err : discovery.error);
            goto fail;
        }
        if (!net_laddr_af(net, AF_INET) && !net_laddr_af(net, AF_INET6)) {
            LOG_ERR("sip", "no local addresses available for '%s'", cfg->sip_listen);
            goto fail;
        }
    }

    err = ua_init("gsm2sip/1.0 (baresip " BARESIP_VERSION ")", true, true, false);
    if (err) {
        LOG_ERR("sip", "ua_init failed: %d", err);
        goto fail;
    }
    su->ua_inited = true;

    g_trace_su = su;
    sip_set_trace_handler(uag_sip(), sip_trace_cb);

    uag_set_exit_handler(ua_exit_cb, su);

    err = bevent_register(bevent_cb, su);
    if (err) {
        LOG_ERR("sip", "bevent_register failed: %d", err);
        goto fail;
    }
    su->bevent_registered = true;

    /* Build full baresip account AOR line */
    char *aor_line = NULL;
    bool wrapped = strchr(cfg->sip_aor, '<') != NULL;
    err = re_sdprintf(&aor_line, "%s%s%s;regint=%u;answermode=manual"
                       "%s%s%s%s%s",
                       wrapped ? "" : "<", cfg->sip_aor, wrapped ? "" : ">",
                       cfg->sip_regint,
                       cfg->sip_outbound[0] ? ";outbound=\"" : "", cfg->sip_outbound,
                       cfg->sip_outbound[0] ? "\"" : "",
                       cfg->sip_codecs[0] ? ";audio_codecs=" : "", cfg->sip_codecs);
    if (err)
        goto fail;
    err = ua_alloc(&su->ua, aor_line);
    mem_deref(aor_line);
    if (err || !su->ua) {
        LOG_ERR("sip", "ua_alloc failed: %d", err);
        goto fail;
    }

    struct account *account = ua_account(su->ua);
    if ((cfg->sip_auth_user[0] && account_set_auth_user(account, cfg->sip_auth_user)) ||
        (cfg->sip_auth_pass[0] && account_set_auth_pass(account, cfg->sip_auth_pass))) {
        LOG_ERR("sip", "could not configure SIP authentication");
        goto fail;
    }
    ua_set_catchall(su->ua, cfg->sip_catchall);
    account_set_catchall(account, cfg->sip_catchall);

    err = sip_listen(&su->msg_lsnr, uag_sip(), true, sip_in_msg_handler, su);
    if (err) {
        LOG_ERR("sip", "sip_listen for MESSAGE failed: %d", err);
        goto fail;
    }
    if (cfg->sip_account[0]) {
        err = sip_registrar_create(&su->registrar, uag_sip(), cfg->sip_account,
                                  cfg->sip_account_password, cfg->sip_account_ip,
                                  su->cbs.on_peer_registered, su->cbs.userdata);
        if (err) {
            LOG_ERR("sip", "could not initialize the local SIP registrar: %d", err);
            goto fail;
        }
    }
    if (cfg->sip_regint && (err = ua_register(su->ua)) != 0) {
        LOG_ERR("sip", "could not start SIP registration: %d", err);
        goto fail;
    }

    LOG_INF("sip", "SIP UA ready: listen=%s aor=%s catchall=%s peer=%s",
            cfg->sip_listen, cfg->sip_aor,
            cfg->sip_catchall ? "yes" : "no",
            cfg->sip_peer[0] ? cfg->sip_peer : "(none)");

    *out = su;
    return 0;

fail:
    sip_ua_destroy(su);
    return -1;
}

void sip_ua_destroy(struct sip_ua *su)
{
    if (!su)
        return;

    memset(&su->cbs, 0, sizeof(su->cbs));
    su->msg_lsnr = mem_deref(su->msg_lsnr);
    sip_registrar_destroy(su->registrar);

    if (su->bevent_registered) {
        bevent_unregister(bevent_cb);
        su->bevent_registered = false;
    }

    if (su->ua_inited) {
        su->established_call = NULL;
        out_dlg_reset(&su->out_dlg);
        if (g_trace_su == su)
            g_trace_su = NULL;
        sip_set_trace_handler(uag_sip(), NULL);
        if (su->dummy_voice_registered)
            baresip_dummy_voice_set_active(false);
        if (su->upstream_registered)
            LOG_INF("sip", "stopping SIP registration for account '%s'",
                    account_aor(ua_account(su->ua)));
        ua_stop_all(true);
        ua_close();
        su->ua = NULL;
        su->ua_inited = false;
    }

    if (su->dummy_voice_registered) {
        baresip_dummy_voice_unregister();
        su->dummy_voice_registered = false;
    }

    if (su->audrv_registered) {
        baresip_audrv_unregister();
        su->audrv_registered = false;
    }

    if (su->baresip_inited) {
        log_unregister_handler(&su->log_hook);
    }

    if (su->conf_inited) {
        conf_close();
        su->conf_inited = false;
    }

    if (su->baresip_inited) {
        baresip_close();
        su->baresip_inited = false;
    }

    mod_close();
    free(su);
}

const char *sip_ua_peer(const struct sip_ua *su)
{
    if (!su)
        return NULL;
    if (su->cfg.sip_peer[0])
        return su->cfg.sip_peer;
    return sip_registrar_peer(su->registrar);
}

static const char *gsm_from_uri(const struct sip_ua *su, const char *number,
                                char *uri, size_t size)
{
    char normalized[64];
    if ((!su->cfg.wait_caller_id && su->cfg.sip_from_caller == 0) ||
        gsm_normalize_number(number, normalized, sizeof(normalized)))
        return NULL;

    const char *host = su->cfg.sip_from_host[0]
        ? su->cfg.sip_from_host
        : (su->default_from_host[0] ? su->default_from_host : su->local_domain);
    struct pl user;
    pl_set_str(&user, normalized);
    return re_snprintf(uri, size, "sip:%H@%s", uri_user_escape, &user, host) < 0
        ? NULL : uri;
}

void sip_ua_set_default_from_host(struct sip_ua *su, const char *host)
{
    if (!su)
        return;
    if (!host || !*host) {
        su->default_from_host[0] = '\0';
        return;
    }
    char formatted[254];
    if (config_parse_from_host(host, formatted, sizeof(formatted)) != 0) {
        LOG_WRN("sip", "ignoring invalid default From host '%s'", host);
        su->default_from_host[0] = '\0';
        return;
    }
    gsm_strlcpy(su->default_from_host, formatted, sizeof(su->default_from_host));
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
        int aerr = sip_auth_alloc(&dlg->auth, outgoing_sms_auth, ua_account(su->ua), true);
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
    if (!gsm_from_uri(su, dlg->pending_number, from_uri, sizeof(from_uri))) {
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

    if (sip_auth_alloc(&bye->auth, outgoing_sms_auth, ua_account(su->ua), true) != 0) {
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

int sip_ua_place_call(struct sip_ua *su, const char *caller_number,
                      const char *target_uri, struct call **call_out)
{
    if (!su || !su->ua || !target_uri || !*target_uri)
        return -1;

    char from_buf[512];
    const char *from_uri = gsm_from_uri(su, caller_number, from_buf, sizeof(from_buf));
    if (su->cfg.wait_caller_id && !from_uri) {
        LOG_ERR("sip", "cannot place SIP call: caller number unavailable (caller ID waiting enabled)");
        return -1;
    }

    out_dlg_reset(&su->out_dlg);
    su->out_dlg.capturing_invite = true;
    if (from_uri)
        gsm_strlcpy(su->out_dlg.active_from_uri, from_uri, sizeof(su->out_dlg.active_from_uri));

    struct call *call = NULL;
    int err = ua_connect(su->ua, &call, from_uri, target_uri, VIDMODE_OFF);
    su->out_dlg.capturing_invite = false;
    if (err) {
        out_dlg_reset(&su->out_dlg);
        LOG_ERR("sip", "ua_connect('%s') failed: %d", target_uri, err);
        return -1;
    }

    su->out_dlg.call = call;
    LOG_INF("sip", "outgoing SIP call peer='%s' call-id='%s'", target_uri, call_id(call));
    if (call_out)
        *call_out = call;
    return 0;
}

int sip_ua_ring_call(struct sip_ua *su, struct call *call, bool early_media)
{
    (void)su;
    if (!call)
        return -1;
    if (early_media)
        return call_progress(call) == 0 ? 0 : -1;
    /* ua_accept() already transmits 180 Ringing */
    return 0;
}

int sip_ua_answer_call(struct sip_ua *su, struct call *call)
{
    if (!su || !su->ua || !call)
        return -1;
    int err = ua_answer(su->ua, call, VIDMODE_OFF);
    if (err) {
        LOG_ERR("sip", "ua_answer failed: %d", err);
        return -1;
    }
    return 0;
}

void sip_ua_hangup_call(struct sip_ua *su, struct call *call,
                        uint16_t scode, const char *reason)
{
    if (!su || !su->ua || !call)
        return;
    if (call == su->established_call) {
        su->established_call = NULL;
        baresip_dummy_voice_set_active(false);
    }
    if (call == su->out_dlg.call) {
        if (su->out_dlg.has_dialog && su->out_dlg.sent_extra_requests &&
            call_state(call) == CALL_STATE_ESTABLISHED) {
            send_in_dialog_bye(su);
        }
        out_dlg_reset(&su->out_dlg);
    }
    ua_hangup(su->ua, call, scode, reason);
}

int sip_ua_send_dtmf(struct sip_ua *su, struct call *call, char digit)
{
    (void)su;
    if (!call)
        return -1;
    int err = call_send_digit(call, digit);
    if (err)
        return -1;
    call_send_digit(call, KEYCODE_REL);
    return 0;
}

int sip_ua_send_message(struct sip_ua *su, const char *target_uri,
                        const char *gsm_sender, const char *body, const char *sms_id)
{
    if (!su || !su->ua || !target_uri || !*target_uri || !body)
        return -1;

    char from_buf[512];
    const char *from_uri = gsm_from_uri(su, gsm_sender, from_buf, sizeof(from_buf));
    if (su->cfg.wait_caller_id && !from_uri) {
        LOG_ERR("sip", "cannot send SIP MESSAGE: sender number unavailable (caller ID waiting enabled)");
        return -1;
    }

    struct outgoing_sms *sms = mem_zalloc(sizeof(*sms), outgoing_sms_destroy);
    if (!sms)
        return -1;
    sms->su = su;
    gsm_strlcpy(sms->sender, gsm_sender, sizeof(sms->sender));
    struct account *account = ua_account(su->ua);
    const char *route[] = { ua_outbound(su->ua) };
    int err = sip_dialog_alloc(&sms->dialog, target_uri, target_uri, NULL,
                               from_uri ? from_uri : account_aor(account),
                               route[0] ? route : NULL, route[0] ? 1 : 0);
    if (!err)
        err = sip_auth_alloc(&sms->auth, outgoing_sms_auth, account, true);
    if (!err)
        err = str_dup(&sms->body, body);
    if (!err && sms_id && *sms_id)
        err = str_dup(&sms->id, sms_id);
    bool sender_header = gsm_sender && gsm_sender[0] && !strpbrk(gsm_sender, "\r\n");
    if (!err)
        err = re_sdprintf(&sms->headers,
                          "%s%s%sContent-Type: text/plain; charset=UTF-8\r\n"
                          "Content-Length: %zu\r\n\r\n",
                          sender_header ? "X-GSM-Sender: " : "",
                          sender_header ? gsm_sender : "", sender_header ? "\r\n" : "",
                          strlen(body));
    if (!err)
        err = outgoing_sms_send(sms);

    if (err) {
        mem_deref(sms);
        LOG_ERR("sip", "sending MESSAGE to '%s' failed: %d", target_uri, err);
        return -1;
    }
    return 0;
}

void sip_ua_sms_reply(struct sip_sms_tx *tx, uint16_t scode, const char *reason)
{
    if (!tx)
        return;
    if (tx->st && uag_sip()) {
        int err = sip_treply(&tx->st, uag_sip(), tx->msg, scode, reason);
        if (err)
            LOG_WRN("sip", "SIP MESSAGE reply %u failed: %d", scode, err);
    }
    sip_ua_sms_tx_free(tx);
}

void sip_ua_sms_tx_free(struct sip_sms_tx *tx)
{
    if (!tx)
        return;
    tx->st = mem_deref(tx->st);
    tx->msg = mem_deref(tx->msg);
    free(tx);
}
