#include "sip/sip_internal.h"
#if GSM2SIP_HAVE_CUSTOM_AUDRV
#include "audio/baresip_audrv.h"
#endif
#if GSM2SIP_HAVE_DUMMY_VOICE
#include "audio/baresip_dummy_voice.h"
#endif
#include "common/config.h"
#include "common/log.h"
#include "common/strutil.h"

#include <re.h>
#include <baresip.h>

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static void baresip_log_cb(uint32_t baresip_level, const char *msg)
{
    enum gsm_log_level lvl;
    /* baresip enum log_level: 0=DEBUG, 1=INFO, 2=WARN, 3=ERROR */
    switch (baresip_level) {
    case 0:  lvl = GSM_LOG_DEBUG; break;
    case 1:  lvl = GSM_LOG_INFO;  break;
    case 2:  lvl = GSM_LOG_WARN;  break;
    default: lvl = GSM_LOG_ERROR; break;
    }

    if (!msg || !*msg)
        return;

    /* Strip trailing newline if present */
    size_t len = strlen(msg);
    while (len > 0 && (msg[len - 1] == '\n' || msg[len - 1] == '\r'))
        --len;
    if (len == 0)
        return;

    gsm_log(lvl, "baresip", "%.*s", (int)len, msg);
}

#if GSM2SIP_ENABLE_SMS || GSM2SIP_HAVE_CALLER_ID_REFRESH
int sip_ua_account_auth_cb(char **user, char **pass, const char *realm, void *arg)
{
    return account_auth(arg, user, pass, realm);
}
#endif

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

bool sip_ua_msg_destination(const struct sip_ua *su, const struct sip_msg *msg,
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

#if GSM2SIP_ENABLE_VOICE && (GSM2SIP_ENABLE_SIP_REGISTRAR || GSM2SIP_HAVE_CALLER_ID_REFRESH)
static struct sip_ua *trace_ua;

static void sip_trace_cb(bool tx, enum sip_transp tp, const struct sa *src,
                         const struct sa *dst, const uint8_t *pkt, size_t len, void *arg)
{
    struct sip_ua *su = trace_ua;
    if (!su || !pkt || !len)
        return;

    bool trace_invite = false;
    bool trace_caller_id = false;
#if GSM2SIP_ENABLE_SIP_REGISTRAR
    struct sip_invite_attempt *attempt = &su->invite_attempt;
    trace_invite = attempt->starting || (attempt->call && !attempt->responded);
#endif
#if GSM2SIP_HAVE_CALLER_ID_REFRESH
    trace_caller_id = su->out_dlg.capturing_invite || su->out_dlg.call;
#endif
    if (!trace_invite && !trace_caller_id)
        return;

    struct mbuf *mb = mbuf_alloc(len);
    if (!mb)
        return;
    struct sip_msg *msg = NULL;
    int err = mbuf_write_mem(mb, pkt, len);
    if (!err) {
        mbuf_set_pos(mb, 0);
        err = sip_msg_decode(&msg, mb);
    }
    mem_deref(mb);
    if (err || !msg) {
        mem_deref(msg);
        return;
    }

#if GSM2SIP_ENABLE_SIP_REGISTRAR
    /* The SIP session layer consumes 100 Trying without reporting call progress. */
    if (trace_invite && !pl_strcmp(&msg->cseq.met, "INVITE")) {
        if (tx && msg->req &&
            (attempt->starting || !pl_strcmp(&msg->callid, sip_ua_call_id(attempt->call)))) {
            if (pl_strcpy(&msg->via.branch, attempt->branch, sizeof(attempt->branch)))
                attempt->branch[0] = '\0';
            attempt->destination = *dst;
        } else if (!tx && !msg->req && msg->scode >= 100 && msg->scode <= 699 &&
                   attempt->branch[0] && !pl_strcmp(&msg->via.branch, attempt->branch) &&
                   sa_cmp(src, &attempt->destination, SA_ALL)) {
            attempt->responded = true;
            LOG_DBG("sip", "received SIP response %u to outgoing INVITE", msg->scode);
        }
    }
#endif
#if GSM2SIP_HAVE_CALLER_ID_REFRESH
    if (trace_caller_id)
        sip_caller_id_trace(su, tx, msg);
#endif
    mem_deref(msg);
}
#endif

static void bevent_cb(enum bevent_ev ev, struct bevent *event, void *arg)
{
    struct sip_ua *su = arg;
#if GSM2SIP_ENABLE_VOICE
    struct call *call = bevent_get_call(event);
#endif
    const char *txt = bevent_get_text(event);
    const char *aor = su->ua ? account_aor(ua_account(su->ua)) : su->cfg.sip_aor;

    switch (ev) {
    case BEVENT_SIPSESS_CONN: {
        const struct sip_msg *msg = bevent_get_msg(event);
        struct ua *u = msg ? uag_find_msg(msg) : NULL;
        if (u && u == su->ua) {
#if GSM2SIP_ENABLE_VOICE
#if GSM2SIP_ENABLE_SIP_REGISTRAR
            if (!sip_registrar_allows(su->registrar, msg)) {
                char src[64] = {0};
                re_snprintf(src, sizeof(src), "%J", &msg->src);
                LOG_WRN("sip",
                        "rejecting SIP INVITE from %s (403 Registration Required; client must REGISTER account '%s' over UDP)",
                        src, su->cfg.sip_account);
                sip_treply(NULL, uag_sip(), msg, 403, "Registration Required");
                break;
            }
#endif
            su->incoming_invite = msg;
            int aerr = ua_accept(u, msg);
            su->incoming_invite = NULL;
            if (aerr)
                LOG_WRN("sip", "ua_accept failed: %d", aerr);
#else
            sip_treply(NULL, uag_sip(), msg, 405, "Method Not Allowed");
#endif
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
#if GSM2SIP_ENABLE_VOICE
    case BEVENT_CALL_INCOMING: {
        if (!call)
            break;
        const char *peer = call_peeruri(call);
        const char *local = call_localuri(call);
        char dest[64] = {0};

        if (su->incoming_invite)
            sip_ua_msg_destination(su, su->incoming_invite, dest, sizeof(dest));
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
#if GSM2SIP_HAVE_DUMMY_VOICE
        if (call && su->dummy_voice_registered) {
            su->established_call = call;
            baresip_dummy_voice_set_active(true);
        }
#endif
#if GSM2SIP_HAVE_CALLER_ID_REFRESH
        sip_caller_id_on_established(su, call);
#endif
        if (call && su->cbs.on_call_established)
            su->cbs.on_call_established(call, su->cbs.userdata);
        break;
    case BEVENT_CALL_CLOSED: {
        bool transport_error = is_sip_transport_error(txt);
        if (call) {
            if (transport_error)
                LOG_WRN("sip", "SIP connection lost peer='%s' call-id='%s' reason='%s'",
                        call_peeruri(call), call_id(call), txt);
            LOG_INF("sip", "SIP call ended peer='%s' call-id='%s' reason='%s'",
                    call_peeruri(call), call_id(call), txt && *txt ? txt : "session closed");
        }
#if GSM2SIP_HAVE_DUMMY_VOICE
        if (call && call == su->established_call) {
            su->established_call = NULL;
            baresip_dummy_voice_set_active(false);
        }
#endif
#if GSM2SIP_HAVE_CALLER_ID_REFRESH
        sip_caller_id_on_closed(su, call);
#endif
        if (call && su->cbs.on_call_closed)
            su->cbs.on_call_closed(call, txt ? txt : "", transport_error, su->cbs.userdata);
#if GSM2SIP_ENABLE_SIP_REGISTRAR
        if (su->invite_attempt.call == call)
            memset(&su->invite_attempt, 0, sizeof(su->invite_attempt));
#endif
        break;
    }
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
#endif /* GSM2SIP_ENABLE_VOICE */
    default:
        LOG_DBG("sip", "event %s (%s)", bevent_str(ev), txt ? txt : "");
        break;
    }
}

#if GSM2SIP_ENABLE_VOICE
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
#endif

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
    if (cfg->modem_backend == MODEM_BACKEND_DUMMY)
        gsm_strlcpy(su->default_from_host, "dummy", sizeof(su->default_from_host));

    /* Build programmatic baresip config buffer */
    char cfgbuf[2048];
#if GSM2SIP_ENABLE_VOICE
    bool dummy_voice = false;
#if GSM2SIP_HAVE_DUMMY_VOICE
    dummy_voice = (cfg->modem_backend == MODEM_BACKEND_DUMMY);
#endif
    bool use_pipewire = false;
#if GSM2SIP_HAVE_AUDIO_PIPEWIRE
    use_pipewire = (cfg->audio_backend == AUDIO_BACKEND_PIPEWIRE);
#endif
    const char *au_mod = use_pipewire ? "pipewire" : "gsm2sip";
    const char *au_in_mod = dummy_voice ? "gsm2sip_dummy" : au_mod;
    const char *au_in_dev = dummy_voice
        ? "voice"
        : (use_pipewire ? cfg->audio_in : "in");
    const char *au_out_dev = use_pipewire ? cfg->audio_out : "out";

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
#else
    int n = snprintf(cfgbuf, sizeof(cfgbuf), "sip_listen\t\t%s\n", listen);
#endif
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
#if GSM2SIP_ENABLE_VOICE
    conf_config()->audio.srate_src = cfg->audio_srate;
    conf_config()->audio.srate_play = cfg->audio_srate;
#endif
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
    su->log_hook.h = baresip_log_cb;
    log_register_handler(&su->log_hook);

#if GSM2SIP_ENABLE_VOICE
    /* Register custom audio driver unless using baresip's native pipewire module */
    if (!use_pipewire) {
#if GSM2SIP_HAVE_CUSTOM_AUDRV
        if (baresip_audrv_register(cfg) != 0)
            goto fail;
        su->audrv_registered = true;
#else
        LOG_ERR("sip", "custom audio driver is not enabled in this build");
        goto fail;
#endif
    } else {
#if GSM2SIP_HAVE_AUDIO_PIPEWIRE
        if (load_module(cfg->sip_module_path, "pipewire.so", true))
            goto fail;
#else
        LOG_ERR("sip", "PipeWire audio backend is not enabled in this build");
        goto fail;
#endif
    }

#if GSM2SIP_HAVE_DUMMY_VOICE
    if (dummy_voice) {
        if (baresip_dummy_voice_register("tests/voice.wav") != 0)
            goto fail;
        su->dummy_voice_registered = true;
    }
#endif

    /* Load audio codecs & DSP filters */
    if (load_module(cfg->sip_module_path, "g711.so", true) ||
        load_module(cfg->sip_module_path, "auconv.so", true) ||
        load_module(cfg->sip_module_path, "auresamp.so", true))
        goto fail;
    load_module(cfg->sip_module_path, "l16.so", false);
    load_module(cfg->sip_module_path, "in_band_dtmf.so", false);
#endif /* GSM2SIP_ENABLE_VOICE */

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

#if GSM2SIP_ENABLE_VOICE && (GSM2SIP_ENABLE_SIP_REGISTRAR || GSM2SIP_HAVE_CALLER_ID_REFRESH)
    if (GSM2SIP_HAVE_CALLER_ID_REFRESH || (cfg->sip_account[0] && !cfg->sip_peer[0])) {
        trace_ua = su;
        sip_set_trace_handler(uag_sip(), sip_trace_cb);
    }
#endif
#if GSM2SIP_HAVE_CALLER_ID_REFRESH
    sip_caller_id_init(su);
#endif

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
#if GSM2SIP_ENABLE_VOICE
    err = re_sdprintf(&aor_line, "%s%s%s;regint=%u;answermode=manual"
                       "%s%s%s%s%s",
                       wrapped ? "" : "<", cfg->sip_aor, wrapped ? "" : ">",
                       cfg->sip_regint,
                       cfg->sip_outbound[0] ? ";outbound=\"" : "", cfg->sip_outbound,
                       cfg->sip_outbound[0] ? "\"" : "",
                       cfg->sip_codecs[0] ? ";audio_codecs=" : "", cfg->sip_codecs);
#else
    err = re_sdprintf(&aor_line, "%s%s%s;regint=%u;answermode=manual%s%s%s",
                       wrapped ? "" : "<", cfg->sip_aor, wrapped ? "" : ">",
                       cfg->sip_regint,
                       cfg->sip_outbound[0] ? ";outbound=\"" : "", cfg->sip_outbound,
                       cfg->sip_outbound[0] ? "\"" : "");
#endif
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

#if GSM2SIP_ENABLE_SMS
    err = sip_sms_listen_start(su);
    if (err)
        goto fail;
#endif
#if GSM2SIP_ENABLE_SIP_REGISTRAR
    if (cfg->sip_account[0]) {
        err = sip_registrar_create(&su->registrar, uag_sip(), cfg->sip_account,
                                   cfg->sip_account_password, cfg->sip_account_ip,
                                   su->cbs.on_peer_registered, su->cbs.userdata);
        if (err) {
            LOG_ERR("sip", "could not initialize the local SIP registrar: %d", err);
            goto fail;
        }
    }
#endif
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
#if GSM2SIP_ENABLE_SMS
    sip_sms_listen_stop(su);
#endif
#if GSM2SIP_ENABLE_SIP_REGISTRAR
    sip_registrar_destroy(su->registrar);
    su->registrar = NULL;
#endif

    if (su->bevent_registered) {
        bevent_unregister(bevent_cb);
        su->bevent_registered = false;
    }

    if (su->ua_inited) {
#if GSM2SIP_ENABLE_VOICE && (GSM2SIP_ENABLE_SIP_REGISTRAR || GSM2SIP_HAVE_CALLER_ID_REFRESH)
        if (trace_ua == su) {
            sip_set_trace_handler(uag_sip(), NULL);
            trace_ua = NULL;
        }
#endif
#if GSM2SIP_HAVE_DUMMY_VOICE
        su->established_call = NULL;
        if (su->dummy_voice_registered)
            baresip_dummy_voice_set_active(false);
#endif
#if GSM2SIP_HAVE_CALLER_ID_REFRESH
        sip_caller_id_close(su);
#endif
        if (su->upstream_registered)
            LOG_INF("sip", "stopping SIP registration for account '%s'",
                    account_aor(ua_account(su->ua)));
        ua_stop_all(true);
        ua_close();
        su->ua = NULL;
        su->ua_inited = false;
    }

#if GSM2SIP_HAVE_DUMMY_VOICE
    if (su->dummy_voice_registered) {
        baresip_dummy_voice_unregister();
        su->dummy_voice_registered = false;
    }
#endif

#if GSM2SIP_HAVE_CUSTOM_AUDRV
    if (su->audrv_registered) {
        baresip_audrv_unregister();
        su->audrv_registered = false;
    }
#endif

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

const char *sip_ua_peer(const struct sip_ua *su, uint64_t *registration)
{
    if (registration)
        *registration = 0;
    if (!su)
        return NULL;
    if (su->cfg.sip_peer[0])
        return su->cfg.sip_peer;
#if GSM2SIP_ENABLE_SIP_REGISTRAR
    return sip_registrar_peer(su->registrar, registration);
#else
    return NULL;
#endif
}

const char *sip_ua_gsm_from_uri(const struct sip_ua *su, const char *number,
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

#if GSM2SIP_ENABLE_VOICE
bool sip_ua_call_has_response(const struct sip_ua *su, const struct call *call)
{
#if GSM2SIP_ENABLE_SIP_REGISTRAR
    if (call && su->invite_attempt.call == call && su->invite_attempt.responded)
        return true;
#endif
    struct sa source;
    uint16_t code = call_scode(call);
    return (code >= 100 && code <= 699) ||
           (!call_msg_src(call, &source) && sa_isset(&source, SA_ADDR));
}

void sip_ua_mark_peer_unreachable(struct sip_ua *su, uint64_t registration)
{
#if GSM2SIP_ENABLE_SIP_REGISTRAR
    sip_registrar_mark_unreachable(su->registrar, registration);
#endif
}

int sip_ua_place_call(struct sip_ua *su, const char *caller_number,
                      const char *target_uri, struct call **call_out)
{
    if (!su || !su->ua || !target_uri || !*target_uri)
        return -1;

    char from_buf[512];
    const char *from_uri = sip_ua_gsm_from_uri(su, caller_number, from_buf, sizeof(from_buf));
    if (su->cfg.wait_caller_id && !from_uri) {
        LOG_ERR("sip", "cannot place SIP call: caller number unavailable (caller ID waiting enabled)");
        return -1;
    }

#if GSM2SIP_HAVE_CALLER_ID_REFRESH
    sip_caller_id_begin_invite(su, from_uri);
#endif
#if GSM2SIP_ENABLE_SIP_REGISTRAR
    struct sip_invite_attempt *attempt = &su->invite_attempt;
    *attempt = (struct sip_invite_attempt){ .starting = su->registrar && !su->cfg.sip_peer[0] };
#endif

    struct call *call = NULL;
    int err = ua_connect(su->ua, &call, from_uri, target_uri, VIDMODE_OFF);
#if GSM2SIP_ENABLE_SIP_REGISTRAR
    if (attempt->starting && !err)
        attempt->call = call;
    attempt->starting = false;
#endif
#if GSM2SIP_HAVE_CALLER_ID_REFRESH
    sip_caller_id_end_invite(su, call, err);
#endif
    if (err) {
        LOG_ERR("sip", "ua_connect('%s') failed: %d", target_uri, err);
        return -1;
    }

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
#if GSM2SIP_HAVE_DUMMY_VOICE
    if (call == su->established_call) {
        su->established_call = NULL;
        baresip_dummy_voice_set_active(false);
    }
#endif
#if GSM2SIP_HAVE_CALLER_ID_REFRESH
    sip_caller_id_before_hangup(su, call);
#endif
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

bool sip_ua_call_is_established(const struct call *call)
{
    return call && call_state(call) == CALL_STATE_ESTABLISHED;
}

const char *sip_ua_call_id(const struct call *call)
{
    const char *id = call ? call_id(call) : NULL;
    return id ? id : "";
}
#endif /* GSM2SIP_ENABLE_VOICE */
