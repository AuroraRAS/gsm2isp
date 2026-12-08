#include "sip/sip_internal.h"
#include "common/log.h"
#include "common/strutil.h"

#include <re.h>
#include <baresip.h>

#include <stdlib.h>
#include <string.h>

struct sip_sms_tx {
    struct sip_strans *st;
    struct sip_msg *msg;
};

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
#if GSM2SIP_ENABLE_SIP_REGISTRAR
    if (!sip_registrar_allows(su->registrar, msg)) {
        char src[64] = {0};
        re_snprintf(src, sizeof(src), "%J", &msg->src);
        LOG_WRN("sip",
                "rejecting SIP MESSAGE from %s (403 Registration Required; client must REGISTER account '%s' over UDP)",
                src, su->cfg.sip_account);
        sip_treply(NULL, uag_sip(), msg, 403, "Registration Required");
        return true;
    }
#endif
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
    if (!gsm_utf8_validate(body, blen)) {
        sip_treply(NULL, uag_sip(), msg, 400, "Bad Request");
        return true;
    }

    char from_uri[160] = {0};
    pl_strcpy(&msg->from.auri, from_uri, sizeof(from_uri));

    /* Resolve destination phone number */
    char dest[64] = {0};
    const char *sms_text = body;

    bool have_dest = sip_ua_msg_destination(su, msg, dest, sizeof(dest));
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

int sip_sms_listen_start(struct sip_ua *su)
{
    int err = sip_listen(&su->msg_lsnr, uag_sip(), true, sip_in_msg_handler, su);
    if (err)
        LOG_ERR("sip", "sip_listen for MESSAGE failed: %d", err);
    return err;
}

void sip_sms_listen_stop(struct sip_ua *su)
{
    su->msg_lsnr = mem_deref(su->msg_lsnr);
}

int sip_ua_send_message(struct sip_ua *su, const char *target_uri,
                        const char *gsm_sender, const char *body, const char *sms_id)
{
    if (!su || !su->ua || !target_uri || !*target_uri || !body)
        return -1;

    char from_buf[512];
    const char *from_uri = sip_ua_gsm_from_uri(su, gsm_sender, from_buf, sizeof(from_buf));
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
        err = sip_auth_alloc(&sms->auth, sip_ua_account_auth_cb, account, true);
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
