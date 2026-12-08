#include "modem/modem.h"
#include "common/log.h"
#include "common/strutil.h"

#include <libmm-glib.h>

#include <ctype.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

struct mm_priv {
    struct modem *parent;
    pthread_t thread;
    pthread_mutex_t lock;
    pthread_cond_t init_cond;
    bool init_done;
    int init_rc;
    bool started;
    bool stopping;
    bool closing;
    unsigned int pending_ops;

    GMainContext *ctx;
    GMainLoop *loop;
    GCancellable *cancel;
    GDBusConnection *bus;
    MMManager *manager;

    MMObject *obj;
    MMModem *mm_modem;
    MMModem3gpp *mm_3gpp;
#if GSM2SIP_ENABLE_VOICE
    MMModemVoice *mm_voice;
    GHashTable *calls;            /* path -> MMCall* */
    GHashTable *number_polls;     /* path -> struct mm_num_poll* */
    bool dial_in_flight;
    bool cancel_dial_pending;
#endif
#if GSM2SIP_ENABLE_SMS
    MMModemMessaging *mm_msg;
    GHashTable *sms_seen;         /* path -> GINT_TO_POINTER(1) */
    GHashTable *sms_pending;      /* path -> MMSms* */
    GHashTable *sms_number_polls; /* path -> struct mm_sms_num_poll* */
#endif

    struct modem_info info;
};

#if GSM2SIP_ENABLE_VOICE
static enum modem_call_state map_mm_call_state(MMCallState st)
{
    switch (st) {
    case MM_CALL_STATE_DIALING:     return MODEM_CALL_DIALING;
    case MM_CALL_STATE_RINGING_OUT: return MODEM_CALL_RINGING_OUT;
    case MM_CALL_STATE_RINGING_IN:  return MODEM_CALL_RINGING_IN;
    case MM_CALL_STATE_ACTIVE:      return MODEM_CALL_ACTIVE;
    case MM_CALL_STATE_HELD:        return MODEM_CALL_HELD;
    case MM_CALL_STATE_TERMINATED:  return MODEM_CALL_TERMINATED;
    default:                        return MODEM_CALL_UNKNOWN;
    }
}

static enum modem_call_reason map_mm_call_reason(MMCallStateReason r)
{
    switch (r) {
    case MM_CALL_STATE_REASON_TERMINATED:
        return MODEM_CALL_REASON_NORMAL;
    case MM_CALL_STATE_REASON_REFUSED_OR_BUSY:
        return MODEM_CALL_REASON_BUSY;
    case MM_CALL_STATE_REASON_ERROR:
    case MM_CALL_STATE_REASON_AUDIO_SETUP_FAILED:
        return MODEM_CALL_REASON_ERROR;
    default:
        return MODEM_CALL_REASON_UNKNOWN;
    }
}

static enum modem_call_dir map_mm_call_dir(MMCallDirection d)
{
    switch (d) {
    case MM_CALL_DIRECTION_INCOMING: return MODEM_CALL_DIR_INCOMING;
    case MM_CALL_DIRECTION_OUTGOING: return MODEM_CALL_DIR_OUTGOING;
    default:                         return MODEM_CALL_DIR_UNKNOWN;
    }
}
#endif

static bool has_valid_number(const char *num)
{
    char norm[64];
    return num && *num && gsm_normalize_number(num, norm, sizeof(norm)) == 0;
}

static void emit_state(struct mm_priv *p)
{
    struct modem_info snap;
    pthread_mutex_lock(&p->lock);
    snap = p->info;
    pthread_mutex_unlock(&p->lock);

    if (p->parent->cbs.on_state_change)
        p->parent->cbs.on_state_change(&snap, p->parent->cbs.userdata);
}

static void refresh_modem_info(struct mm_priv *p)
{
    pthread_mutex_lock(&p->lock);
    struct modem_info *info = &p->info;
    memset(info, 0, sizeof(*info));
    gsm_strlcpy(info->backend_name, "ModemManager", sizeof(info->backend_name));
    info->signal_quality = -1;

    if (!p->obj || !p->mm_modem) {
        info->state = MODEM_STATE_DISCONNECTED;
        gsm_strlcpy(info->state_detail, "no matching modem attached",
                    sizeof(info->state_detail));
        pthread_mutex_unlock(&p->lock);
        return;
    }

    gsm_strlcpy(info->path_or_port, mm_object_get_path(p->obj),
                sizeof(info->path_or_port));
    const gchar *mfg = mm_modem_get_manufacturer(p->mm_modem);
    const gchar *mdl = mm_modem_get_model(p->mm_modem);
    const gchar *rev = mm_modem_get_revision(p->mm_modem);
    const gchar *eqid = mm_modem_get_equipment_identifier(p->mm_modem);
    if (mfg) gsm_strlcpy(info->manufacturer, mfg, sizeof(info->manufacturer));
    if (mdl) gsm_strlcpy(info->model, mdl, sizeof(info->model));
    if (rev) gsm_strlcpy(info->revision, rev, sizeof(info->revision));
    if (eqid) gsm_strlcpy(info->imei, eqid, sizeof(info->imei));

    const gchar *const *own = mm_modem_get_own_numbers(p->mm_modem);
    if (own && own[0])
        gsm_strlcpy(info->own_number, own[0], sizeof(info->own_number));

    gboolean recent = FALSE;
    guint sig = mm_modem_get_signal_quality(p->mm_modem, &recent);
    if (sig <= 100)
        info->signal_quality = (int)sig;

    if (p->mm_3gpp) {
        const gchar *op = mm_modem_3gpp_get_operator_name(p->mm_3gpp);
        if (op)
            gsm_strlcpy(info->operator_name, op, sizeof(info->operator_name));
    }

#if GSM2SIP_ENABLE_VOICE
    info->has_voice = (p->mm_voice != NULL);
#else
    info->has_voice = false;
#endif
#if GSM2SIP_ENABLE_SMS
    info->has_messaging = (p->mm_msg != NULL);
#else
    info->has_messaging = false;
#endif

    MMModemState mst = mm_modem_get_state(p->mm_modem);
    MMModemStateFailedReason freason = mm_modem_get_state_failed_reason(p->mm_modem);
    const gchar *sim_path = mm_modem_get_sim_path(p->mm_modem);
    bool sim_missing = (!sim_path || !*sim_path || strcmp(sim_path, "/") == 0);

    switch (mst) {
    case MM_MODEM_STATE_FAILED:
        if (freason == MM_MODEM_STATE_FAILED_REASON_SIM_MISSING || sim_missing) {
            info->state = MODEM_STATE_NO_SIM;
            gsm_strlcpy(info->state_detail, "SIM card not inserted",
                        sizeof(info->state_detail));
        } else if (freason == MM_MODEM_STATE_FAILED_REASON_SIM_ERROR) {
            info->state = MODEM_STATE_FAILED;
            gsm_strlcpy(info->state_detail, "SIM error", sizeof(info->state_detail));
        } else {
            info->state = MODEM_STATE_FAILED;
            snprintf(info->state_detail, sizeof(info->state_detail),
                     "modem failed (reason=%d)", (int)freason);
        }
        break;
    case MM_MODEM_STATE_INITIALIZING:
    case MM_MODEM_STATE_ENABLING:
        info->state = MODEM_STATE_INITIALIZING;
        gsm_strlcpy(info->state_detail, mm_modem_state_get_string(mst),
                    sizeof(info->state_detail));
        break;
    case MM_MODEM_STATE_LOCKED:
        info->state = MODEM_STATE_FAILED;
        gsm_strlcpy(info->state_detail, "SIM locked (PIN/PUK required)",
                    sizeof(info->state_detail));
        break;
    case MM_MODEM_STATE_DISABLED:
    case MM_MODEM_STATE_DISABLING:
        info->state = MODEM_STATE_DISABLED;
        gsm_strlcpy(info->state_detail, mm_modem_state_get_string(mst),
                    sizeof(info->state_detail));
        break;
    case MM_MODEM_STATE_ENABLED:
    case MM_MODEM_STATE_SEARCHING:
        info->state = MODEM_STATE_READY;
        gsm_strlcpy(info->state_detail, mm_modem_state_get_string(mst),
                    sizeof(info->state_detail));
        break;
    case MM_MODEM_STATE_REGISTERED:
    case MM_MODEM_STATE_DISCONNECTING:
    case MM_MODEM_STATE_CONNECTING:
    case MM_MODEM_STATE_CONNECTED:
        info->state = MODEM_STATE_REGISTERED;
        gsm_strlcpy(info->state_detail, mm_modem_state_get_string(mst),
                    sizeof(info->state_detail));
        break;
    default:
        info->state = MODEM_STATE_DISCONNECTED;
        gsm_strlcpy(info->state_detail, "unknown", sizeof(info->state_detail));
        break;
    }

    pthread_mutex_unlock(&p->lock);
}

static void on_modem_enable_done(GObject *src, GAsyncResult *res, gpointer user_data)
{
    struct mm_priv *p = user_data;
    --p->pending_ops;
    GError *err = NULL;
    if (!mm_modem_enable_finish(MM_MODEM(src), res, &err)) {
        LOG_WRN("mm", "auto-enable failed: %s", err ? err->message : "unknown");
        g_clear_error(&err);
    } else {
        LOG_INF("mm", "modem auto-enabled");
    }
    refresh_modem_info(p);
    emit_state(p);
}

static void maybe_auto_enable(struct mm_priv *p)
{
    if (!p->mm_modem || !p->parent->cfg.modem_auto_enable)
        return;
    if (mm_modem_get_state(p->mm_modem) == MM_MODEM_STATE_DISABLED) {
        LOG_INF("mm", "modem is disabled; enabling automatically...");
        ++p->pending_ops;
        mm_modem_enable(p->mm_modem, p->cancel, on_modem_enable_done, p);
    }
}

static void on_mm_state_changed(MmGdbusModem *modem, gint old_st, gint new_st,
                                guint reason, gpointer user_data)
{
    (void)modem;
    (void)old_st;
    (void)reason;
    struct mm_priv *p = user_data;
    refresh_modem_info(p);
    emit_state(p);
    if (new_st == MM_MODEM_STATE_DISABLED)
        maybe_auto_enable(p);
}

static void on_mm_modem_notify(GObject *obj, GParamSpec *pspec, gpointer user_data)
{
    (void)obj;
    struct mm_priv *p = user_data;
    refresh_modem_info(p);
    if (pspec && strcmp(g_param_spec_get_name(pspec), "equipment-identifier") == 0)
        emit_state(p);
}

/* ---- Voice Call Handling ---- */

#if GSM2SIP_ENABLE_VOICE
struct mm_num_poll {
    struct mm_priv *p;
    char path[128];
    GSource *source;
    bool query_in_flight;
    bool stopped;
};

static void emit_mm_call_event_with_number(struct mm_priv *p, MMCall *call,
                                           MMCallState st, MMCallStateReason reason,
                                           const char *number_override)
{
    struct modem_call_event ev;
    memset(&ev, 0, sizeof(ev));

    const gchar *cpath = mm_call_get_path(call);
    const gchar *num = (number_override && *number_override)
        ? number_override : mm_call_get_number(call);
    const gchar *aport = mm_call_get_audio_port(call);

    if (cpath) gsm_strlcpy(ev.call_id, cpath, sizeof(ev.call_id));
    if (num)   gsm_strlcpy(ev.number, num, sizeof(ev.number));
    if (aport) gsm_strlcpy(ev.audio_port, aport, sizeof(ev.audio_port));

    ev.dir = map_mm_call_dir(mm_call_get_direction(call));
    ev.state = map_mm_call_state(st);
    ev.reason = map_mm_call_reason(reason);

    if (p->parent->cbs.on_call_event)
        p->parent->cbs.on_call_event(&ev, p->parent->cbs.userdata);
}

static void emit_mm_call_event(struct mm_priv *p, MMCall *call,
                               MMCallState st, MMCallStateReason reason)
{
    emit_mm_call_event_with_number(p, call, st, reason, NULL);
}

static void dispose_number_poll(struct mm_num_poll *poll)
{
    if (!poll)
        return;
    poll->stopped = true;
    if (poll->source) {
        g_source_destroy(poll->source);
        g_source_unref(poll->source);
        poll->source = NULL;
    }
    if (!poll->query_in_flight)
        free(poll);
}

static void stop_number_poll(struct mm_priv *p, const char *cpath)
{
    if (!p || !p->number_polls || !cpath)
        return;
    struct mm_num_poll *poll = g_hash_table_lookup(p->number_polls, cpath);
    if (!poll)
        return;
    g_hash_table_steal(p->number_polls, cpath);
    dispose_number_poll(poll);
}

static void stop_all_number_polls(struct mm_priv *p)
{
    if (!p || !p->number_polls)
        return;
    GHashTableIter iter;
    gpointer k, v;
    g_hash_table_iter_init(&iter, p->number_polls);
    while (g_hash_table_iter_next(&iter, &k, &v)) {
        g_hash_table_iter_steal(&iter);
        dispose_number_poll((struct mm_num_poll *)v);
    }
}

static void on_call_number_get_done(GObject *src, GAsyncResult *res, gpointer user_data)
{
    struct mm_num_poll *poll = user_data;
    struct mm_priv *p = poll->p;
    --p->pending_ops;
    poll->query_in_flight = false;

    GError *err = NULL;
    GVariant *ret = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
    if (err)
        g_clear_error(&err);

    if (poll->stopped || p->closing) {
        if (ret)
            g_variant_unref(ret);
        free(poll);
        return;
    }

    if (ret) {
        GVariant *inner = NULL;
        g_variant_get(ret, "(v)", &inner);
        if (inner && g_variant_is_of_type(inner, G_VARIANT_TYPE_STRING)) {
            const gchar *num = g_variant_get_string(inner, NULL);
            if (has_valid_number(num)) {
                char num_copy[64];
                gsm_strlcpy(num_copy, num, sizeof(num_copy));
                char cpath[128];
                gsm_strlcpy(cpath, poll->path, sizeof(cpath));
                MMCall *call = g_hash_table_lookup(p->calls, cpath);
                stop_number_poll(p, cpath);
                if (call && mm_call_get_state(call) != MM_CALL_STATE_TERMINATED) {
                    LOG_INF("mm", "call %s number resolved via D-Bus poll: '%s'",
                            cpath, num_copy);
                    emit_mm_call_event_with_number(p, call,
                                                   mm_call_get_state(call),
                                                   mm_call_get_state_reason(call),
                                                   num_copy);
                }
            }
        }
        if (inner)
            g_variant_unref(inner);
        g_variant_unref(ret);
    }
}

static gboolean on_call_number_poll_tick(gpointer user_data)
{
    struct mm_num_poll *poll = user_data;
    struct mm_priv *p = poll->p;
    if (poll->stopped || p->closing)
        return G_SOURCE_REMOVE;

    MMCall *call = g_hash_table_lookup(p->calls, poll->path);
    if (!call || mm_call_get_state(call) == MM_CALL_STATE_TERMINATED) {
        stop_number_poll(p, poll->path);
        return G_SOURCE_REMOVE;
    }

    const gchar *cached = mm_call_get_number(call);
    if (has_valid_number(cached)) {
        MMCallState st = mm_call_get_state(call);
        MMCallStateReason reason = mm_call_get_state_reason(call);
        LOG_INF("mm", "call %s number updated: '%s'", poll->path, cached);
        stop_number_poll(p, poll->path);
        emit_mm_call_event(p, call, st, reason);
        return G_SOURCE_REMOVE;
    }

    if (!poll->query_in_flight && p->bus) {
        poll->query_in_flight = true;
        ++p->pending_ops;
        g_dbus_connection_call(p->bus,
                               "org.freedesktop.ModemManager1",
                               poll->path,
                               "org.freedesktop.DBus.Properties",
                               "Get",
                               g_variant_new("(ss)",
                                             "org.freedesktop.ModemManager1.Call",
                                             "Number"),
                               G_VARIANT_TYPE("(v)"),
                               G_DBUS_CALL_FLAGS_NONE,
                               1000,
                               p->cancel,
                               on_call_number_get_done,
                               poll);
    }

    return G_SOURCE_CONTINUE;
}

static void start_number_poll(struct mm_priv *p, MMCall *call)
{
    const gchar *cpath = mm_call_get_path(call);
    if (!p || !p->ctx || !p->number_polls || !cpath || !*cpath)
        return;
    if (g_hash_table_contains(p->number_polls, cpath))
        return;

    struct mm_num_poll *poll = calloc(1, sizeof(*poll));
    if (!poll)
        return;
    poll->p = p;
    if (gsm_strlcpy(poll->path, cpath, sizeof(poll->path)) >= sizeof(poll->path)) {
        free(poll);
        return;
    }

    poll->source = g_timeout_source_new(200);
    g_source_set_callback(poll->source, on_call_number_poll_tick, poll, NULL);
    g_source_attach(poll->source, p->ctx);
    g_hash_table_insert(p->number_polls, poll->path, poll);
}

static void on_call_number_notify(GObject *obj, GParamSpec *pspec, gpointer user_data)
{
    (void)pspec;
    struct mm_priv *p = user_data;
    MMCall *call = MM_CALL(obj);
    const gchar *cpath = mm_call_get_path(call);
    const gchar *num = mm_call_get_number(call);
    if (!cpath || !has_valid_number(num) || p->closing)
        return;
    if (!g_hash_table_contains(p->calls, cpath))
        return;

    MMCallState st = mm_call_get_state(call);
    if (st == MM_CALL_STATE_TERMINATED)
        return;

    stop_number_poll(p, cpath);
    LOG_INF("mm", "call %s number updated: '%s'", cpath, num);
    emit_mm_call_event(p, call, st, mm_call_get_state_reason(call));
}

static void on_call_delete_done(GObject *src, GAsyncResult *res, gpointer user_data)
{
    (void)user_data;
    GError *err = NULL;
    if (!mm_modem_voice_delete_call_finish(MM_MODEM_VOICE(src), res, &err)) {
        g_clear_error(&err);
    }
}

static void on_call_state_changed(MmGdbusCall *gcall, gint old_st, gint new_st,
                                  guint reason, gpointer user_data)
{
    (void)old_st;
    struct mm_priv *p = user_data;
    MMCall *call = MM_CALL(gcall);
    const gchar *cpath = mm_call_get_path(call);

    LOG_INF("mm", "call %s state: %s -> %s (reason=%u)",
            cpath ? cpath : "?",
            mm_call_state_get_string((MMCallState)old_st),
            mm_call_state_get_string((MMCallState)new_st),
            reason);

    emit_mm_call_event(p, call, (MMCallState)new_st, (MMCallStateReason)reason);

    if (cpath && ((MMCallState)new_st == MM_CALL_STATE_TERMINATED ||
                  has_valid_number(mm_call_get_number(call)))) {
        stop_number_poll(p, cpath);
    }

    if ((MMCallState)new_st == MM_CALL_STATE_TERMINATED && p->mm_voice && cpath) {
        mm_modem_voice_delete_call(p->mm_voice, cpath, NULL, on_call_delete_done, p);
    }
}

static void on_call_dtmf_received(MmGdbusCall *gcall, const gchar *dtmf,
                                  gpointer user_data)
{
    struct mm_priv *p = user_data;
    MMCall *call = MM_CALL(gcall);
    const gchar *cpath = mm_call_get_path(call);
    if (!dtmf || !dtmf[0])
        return;

    LOG_DBG("mm", "call %s DTMF received: '%s'", cpath ? cpath : "?", dtmf);
    if (p->parent->cbs.on_call_dtmf && cpath) {
        for (const char *q = dtmf; *q; ++q)
            p->parent->cbs.on_call_dtmf(cpath, *q, p->parent->cbs.userdata);
    }
}

static void track_mm_call(struct mm_priv *p, MMCall *call, bool emit_initial)
{
    const gchar *cpath = mm_call_get_path(call);
    if (!cpath)
        return;
    if (g_hash_table_contains(p->calls, cpath))
        return;

    MMCallState st = mm_call_get_state(call);
    if (st == MM_CALL_STATE_TERMINATED)
        return;

    g_signal_connect(call, "state-changed",
                     G_CALLBACK(on_call_state_changed), p);
    g_signal_connect(call, "dtmf-received",
                     G_CALLBACK(on_call_dtmf_received), p);
    g_signal_connect(call, "notify::number",
                     G_CALLBACK(on_call_number_notify), p);
    g_hash_table_insert(p->calls, g_strdup(cpath), g_object_ref(call));

    const gchar *num = mm_call_get_number(call);
    LOG_INF("mm", "tracking call %s (dir=%s, num=%s, state=%s, audio_port=%s)",
            cpath,
            mm_call_direction_get_string(mm_call_get_direction(call)),
            num ? num : "",
            mm_call_state_get_string(st),
            mm_call_get_audio_port(call) ? mm_call_get_audio_port(call) : "none");

    if (emit_initial)
        emit_mm_call_event(p, call, st, mm_call_get_state_reason(call));

    if (mm_call_get_direction(call) == MM_CALL_DIRECTION_INCOMING && !has_valid_number(num)) {
        LOG_INF("mm", "incoming call %s has empty number; monitoring for caller ID", cpath);
        start_number_poll(p, call);
    }
}

static void on_voice_list_calls_done(GObject *src, GAsyncResult *res, gpointer user_data)
{
    struct mm_priv *p = user_data;
    --p->pending_ops;
    GError *err = NULL;
    GList *list = mm_modem_voice_list_calls_finish(MM_MODEM_VOICE(src), res, &err);
    if (err) {
        LOG_DBG("mm", "list_calls: %s", err->message);
        g_clear_error(&err);
        return;
    }
    for (GList *l = list; l && !p->closing && src == G_OBJECT(p->mm_voice); l = l->next) {
        MMCall *call = MM_CALL(l->data);
        track_mm_call(p, call, true);
    }
    g_list_free_full(list, g_object_unref);
}

static void list_voice_calls(struct mm_priv *p)
{
    ++p->pending_ops;
    mm_modem_voice_list_calls(p->mm_voice, p->cancel, on_voice_list_calls_done, p);
}

static void on_voice_call_added(MmGdbusModemVoice *voice, const gchar *path,
                                gpointer user_data)
{
    (void)voice;
    struct mm_priv *p = user_data;
    LOG_DBG("mm", "voice call-added: %s", path ? path : "");
    if (p->mm_voice)
        list_voice_calls(p);
}

static void on_voice_call_deleted(MmGdbusModemVoice *voice, const gchar *path,
                                  gpointer user_data)
{
    (void)voice;
    struct mm_priv *p = user_data;
    if (!path)
        return;
    LOG_DBG("mm", "voice call-deleted: %s", path);
    stop_number_poll(p, path);
    MMCall *call = g_hash_table_lookup(p->calls, path);
    if (call) {
        if (mm_call_get_state(call) != MM_CALL_STATE_TERMINATED)
            emit_mm_call_event(p, call, MM_CALL_STATE_TERMINATED,
                               MM_CALL_STATE_REASON_TERMINATED);
        g_signal_handlers_disconnect_by_data(call, p);
        g_hash_table_remove(p->calls, path);
    }
}

#endif /* GSM2SIP_ENABLE_VOICE */

/* ---- Messaging / SMS Handling ---- */

#if GSM2SIP_ENABLE_SMS
struct mm_sms_num_poll {
    struct mm_priv *p;
    MMSms *sms;
    char path[128];
    GSource *source;
    gint64 started_us;
    bool query_in_flight;
    bool stopped;
};

static void dispose_sms_number_poll(struct mm_sms_num_poll *poll)
{
    if (!poll)
        return;
    poll->stopped = true;
    if (poll->source) {
        g_source_destroy(poll->source);
        g_source_unref(poll->source);
        poll->source = NULL;
    }
    if (poll->sms) {
        g_signal_handlers_disconnect_by_data(poll->sms, poll->p);
        g_clear_object(&poll->sms);
    }
    if (!poll->query_in_flight)
        free(poll);
}

static void stop_sms_number_poll(struct mm_priv *p, const char *spath)
{
    if (!p || !p->sms_number_polls || !spath)
        return;
    struct mm_sms_num_poll *poll = g_hash_table_lookup(p->sms_number_polls, spath);
    if (!poll)
        return;
    g_hash_table_steal(p->sms_number_polls, spath);
    dispose_sms_number_poll(poll);
}

static void stop_all_sms_number_polls(struct mm_priv *p)
{
    if (!p || !p->sms_number_polls)
        return;
    GHashTableIter iter;
    gpointer k, v;
    g_hash_table_iter_init(&iter, p->sms_number_polls);
    while (g_hash_table_iter_next(&iter, &k, &v)) {
        g_hash_table_iter_steal(&iter);
        dispose_sms_number_poll((struct mm_sms_num_poll *)v);
    }
}

static void emit_received_sms(struct mm_priv *p, MMSms *sms, const char *number_override)
{
    const gchar *spath = mm_sms_get_path(sms);
    if (!spath)
        return;

    g_hash_table_replace(p->sms_seen, g_strdup(spath), GINT_TO_POINTER(1));

    struct modem_sms_event ev = { .sms_id = spath };

    const gchar *num = (number_override && *number_override)
        ? number_override : mm_sms_get_number(sms);
    const gchar *ts = mm_sms_get_timestamp(sms);
    const gchar *txt = mm_sms_get_text(sms);

    if (num) gsm_strlcpy(ev.sender, num, sizeof(ev.sender));
    if (ts)  gsm_strlcpy(ev.timestamp, ts, sizeof(ev.timestamp));

    char binary[GSM_SMS_TEXT_CAPACITY] = "";
    if (!txt || !*txt) {
        gsize dlen = 0;
        const guint8 *data = mm_sms_get_data(sms, &dlen);
        if (data && dlen > 0) {
            size_t pos = 0;
            pos += (size_t)snprintf(binary, sizeof(binary), "[binary %zuB] ", dlen);
            if (dlen > (sizeof(binary) - pos - 1) / 2) {
                LOG_WRN("mm", "stored SMS '%s' exceeds the forwarding size limit", spath);
                return;
            }
            for (gsize i = 0; i < dlen; ++i)
                pos += (size_t)snprintf(binary + pos, sizeof(binary) - pos,
                                        "%02X", data[i]);
        }
        txt = binary;
    }
    ev.text = txt;

    LOG_INF("mm", "SMS received from '%s' (%zu bytes)", ev.sender, strlen(ev.text));
    if (p->parent->cbs.on_sms_received)
        p->parent->cbs.on_sms_received(&ev, p->parent->cbs.userdata);
}

static void on_sms_number_get_done(GObject *src, GAsyncResult *res, gpointer user_data)
{
    struct mm_sms_num_poll *poll = user_data;
    struct mm_priv *p = poll->p;
    --p->pending_ops;
    poll->query_in_flight = false;

    GError *err = NULL;
    GVariant *ret = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
    if (err)
        g_clear_error(&err);

    if (poll->stopped || p->closing) {
        if (ret)
            g_variant_unref(ret);
        free(poll);
        return;
    }

    if (ret) {
        GVariant *inner = NULL;
        g_variant_get(ret, "(v)", &inner);
        if (inner && g_variant_is_of_type(inner, G_VARIANT_TYPE_STRING)) {
            const gchar *num = g_variant_get_string(inner, NULL);
            if (has_valid_number(num)) {
                char num_copy[64];
                gsm_strlcpy(num_copy, num, sizeof(num_copy));
                char spath[128];
                gsm_strlcpy(spath, poll->path, sizeof(spath));
                MMSms *sms = poll->sms ? g_object_ref(poll->sms) : NULL;
                stop_sms_number_poll(p, spath);
                if (sms && !g_hash_table_contains(p->sms_seen, spath)) {
                    LOG_INF("mm", "SMS %s sender number resolved via D-Bus poll: '%s'",
                            spath, num_copy);
                    emit_received_sms(p, sms, num_copy);
                }
                g_clear_object(&sms);
            }
        }
        if (inner)
            g_variant_unref(inner);
        g_variant_unref(ret);
    }
}

static void issue_sms_number_query(struct mm_sms_num_poll *poll)
{
    struct mm_priv *p = poll->p;
    if (!poll->query_in_flight && !poll->stopped && !p->closing && p->bus) {
        poll->query_in_flight = true;
        ++p->pending_ops;
        g_dbus_connection_call(p->bus,
                               "org.freedesktop.ModemManager1",
                               poll->path,
                               "org.freedesktop.DBus.Properties",
                               "Get",
                               g_variant_new("(ss)",
                                             "org.freedesktop.ModemManager1.Sms",
                                             "Number"),
                               G_VARIANT_TYPE("(v)"),
                               G_DBUS_CALL_FLAGS_NONE,
                               1000,
                               p->cancel,
                               on_sms_number_get_done,
                               poll);
    }
}

static gboolean on_sms_number_poll_tick(gpointer user_data)
{
    struct mm_sms_num_poll *poll = user_data;
    struct mm_priv *p = poll->p;
    if (poll->stopped || p->closing)
        return G_SOURCE_REMOVE;

    if (poll->sms) {
        const gchar *cached = mm_sms_get_number(poll->sms);
        if (has_valid_number(cached)) {
            char num_copy[64];
            gsm_strlcpy(num_copy, cached, sizeof(num_copy));
            char spath[128];
            gsm_strlcpy(spath, poll->path, sizeof(spath));
            MMSms *sms = g_object_ref(poll->sms);
            stop_sms_number_poll(p, spath);
            LOG_INF("mm", "SMS %s sender number updated: '%s'", spath, num_copy);
            if (!g_hash_table_contains(p->sms_seen, spath))
                emit_received_sms(p, sms, num_copy);
            g_object_unref(sms);
            return G_SOURCE_REMOVE;
        }
    }

    uint32_t timeout_ms = p->parent->cfg.wait_caller_id_timeout
        ? p->parent->cfg.wait_caller_id_timeout : 5000;
    if ((g_get_monotonic_time() - poll->started_us) >= (gint64)timeout_ms * 1000) {
        char spath[128];
        gsm_strlcpy(spath, poll->path, sizeof(spath));
        g_hash_table_replace(p->sms_seen, g_strdup(spath), GINT_TO_POINTER(1));
        stop_sms_number_poll(p, spath);
        LOG_ERR("mm",
                "timed out waiting for sender number on incoming SMS %s; message not sent to SIP client",
                spath);
        return G_SOURCE_REMOVE;
    }

    issue_sms_number_query(poll);
    return G_SOURCE_CONTINUE;
}

static void on_sms_number_notify(GObject *obj, GParamSpec *pspec, gpointer user_data)
{
    (void)pspec;
    struct mm_priv *p = user_data;
    MMSms *sms = MM_SMS(obj);
    const gchar *spath = mm_sms_get_path(sms);
    const gchar *num = mm_sms_get_number(sms);
    if (!spath || !has_valid_number(num) || p->closing)
        return;
    if (!g_hash_table_contains(p->sms_number_polls, spath))
        return;

    char num_copy[64];
    gsm_strlcpy(num_copy, num, sizeof(num_copy));
    g_object_ref(sms);
    stop_sms_number_poll(p, spath);
    LOG_INF("mm", "SMS %s sender number updated: '%s'", spath, num_copy);
    if (!g_hash_table_contains(p->sms_seen, spath))
        emit_received_sms(p, sms, num_copy);
    g_object_unref(sms);
}

static void start_sms_number_poll(struct mm_priv *p, MMSms *sms)
{
    const gchar *spath = mm_sms_get_path(sms);
    if (!p || !p->ctx || !p->sms_number_polls || !spath || !*spath)
        return;
    if (g_hash_table_contains(p->sms_number_polls, spath))
        return;

    struct mm_sms_num_poll *poll = calloc(1, sizeof(*poll));
    if (!poll)
        return;
    poll->p = p;
    poll->sms = g_object_ref(sms);
    if (gsm_strlcpy(poll->path, spath, sizeof(poll->path)) >= sizeof(poll->path)) {
        g_object_unref(poll->sms);
        free(poll);
        return;
    }
    poll->started_us = g_get_monotonic_time();

    g_signal_connect(sms, "notify::number", G_CALLBACK(on_sms_number_notify), p);
    poll->source = g_timeout_source_new(200);
    g_source_set_callback(poll->source, on_sms_number_poll_tick, poll, NULL);
    g_source_attach(poll->source, p->ctx);
    g_hash_table_insert(p->sms_number_polls, poll->path, poll);

    LOG_INF("mm", "incoming SMS %s has empty sender number; waiting for sender ID", spath);
    issue_sms_number_query(poll);
}

static void forward_received_sms(struct mm_priv *p, MMSms *sms)
{
    const gchar *spath = mm_sms_get_path(sms);
    if (!spath)
        return;
    if (g_hash_table_contains(p->sms_seen, spath))
        return;

    MMSmsState st = mm_sms_get_state(sms);
    /* ModemManager assembles multipart SMS before marking them RECEIVED. */
    if (st != MM_SMS_STATE_RECEIVED)
        return;

    g_object_ref(sms);
    MMSms *pending = g_hash_table_lookup(p->sms_pending, spath);
    if (pending) {
        g_signal_handlers_disconnect_by_data(pending, p);
        g_hash_table_remove(p->sms_pending, spath);
    }

    const gchar *num = mm_sms_get_number(sms);
    if (p->parent->cfg.wait_caller_id && !has_valid_number(num)) {
        start_sms_number_poll(p, sms);
        g_object_unref(sms);
        return;
    }

    emit_received_sms(p, sms, num);
    g_object_unref(sms);
}

static void on_sms_state_notify(GObject *obj, GParamSpec *pspec, gpointer user_data)
{
    (void)pspec;
    struct mm_priv *p = user_data;
    MMSms *sms = MM_SMS(obj);
    if (mm_sms_get_state(sms) == MM_SMS_STATE_RECEIVED) {
        g_object_ref(sms);
        g_signal_handlers_disconnect_by_data(sms, p);
        forward_received_sms(p, sms);
        g_object_unref(sms);
    }
}

static void on_msg_list_done(GObject *src, GAsyncResult *res, gpointer user_data)
{
    struct mm_priv *p = user_data;
    --p->pending_ops;
    GError *err = NULL;
    GList *list = mm_modem_messaging_list_finish(MM_MODEM_MESSAGING(src), res, &err);
    if (err) {
        LOG_DBG("mm", "messaging list: %s", err->message);
        g_clear_error(&err);
        return;
    }

    for (GList *l = list; l && !p->closing && src == G_OBJECT(p->mm_msg); l = l->next) {
        MMSms *sms = MM_SMS(l->data);
        const gchar *spath = mm_sms_get_path(sms);
        if (!spath || g_hash_table_contains(p->sms_seen, spath) ||
            (p->sms_number_polls && g_hash_table_contains(p->sms_number_polls, spath)))
            continue;

        MMSmsPduType ptype = mm_sms_get_pdu_type(sms);
        MMSmsState st = mm_sms_get_state(sms);
        if (ptype == MM_SMS_PDU_TYPE_SUBMIT)
            continue;

        if (st == MM_SMS_STATE_RECEIVED) {
            forward_received_sms(p, sms);
        } else if (st == MM_SMS_STATE_RECEIVING &&
                   !g_hash_table_contains(p->sms_pending, spath)) {
            g_signal_connect(sms, "notify::state",
                             G_CALLBACK(on_sms_state_notify), p);
            g_hash_table_insert(p->sms_pending, g_strdup(spath), g_object_ref(sms));
        }
    }
    g_list_free_full(list, g_object_unref);
}

static void list_messages(struct mm_priv *p)
{
    ++p->pending_ops;
    mm_modem_messaging_list(p->mm_msg, p->cancel, on_msg_list_done, p);
}

static void on_msg_added(MmGdbusModemMessaging *msg, const gchar *path,
                         gboolean received, gpointer user_data)
{
    (void)msg;
    struct mm_priv *p = user_data;
    LOG_DBG("mm", "sms added: %s (received=%d)", path ? path : "", received);
    if (received && p->mm_msg)
        list_messages(p);
}

static void on_msg_deleted(MmGdbusModemMessaging *msg, const gchar *path,
                           gpointer user_data)
{
    (void)msg;
    struct mm_priv *p = user_data;
    if (!path)
        return;
    if (p->sms_number_polls && g_hash_table_contains(p->sms_number_polls, path)) {
        LOG_ERR("mm",
                "incoming SMS %s deleted before sender number could be retrieved; message not sent to SIP client",
                path);
        stop_sms_number_poll(p, path);
    }
    g_hash_table_remove(p->sms_seen, path);
    MMSms *sms = g_hash_table_lookup(p->sms_pending, path);
    if (sms) {
        g_signal_handlers_disconnect_by_data(sms, p);
        g_hash_table_remove(p->sms_pending, path);
    }
}
#endif /* GSM2SIP_ENABLE_SMS */

/* ---- Modem Attachment & Discovery ---- */

#if GSM2SIP_ENABLE_VOICE
static void detach_voice(struct mm_priv *p)
{
    p->dial_in_flight = false;
    p->cancel_dial_pending = false;
    stop_all_number_polls(p);
    if (p->calls) {
        GHashTableIter iter;
        gpointer k, v;
        g_hash_table_iter_init(&iter, p->calls);
        while (g_hash_table_iter_next(&iter, &k, &v))
            g_signal_handlers_disconnect_by_data(v, p);
        g_hash_table_remove_all(p->calls);
    }
    if (p->mm_voice) {
        g_signal_handlers_disconnect_by_data(p->mm_voice, p);
        g_clear_object(&p->mm_voice);
    }
}
#endif

#if GSM2SIP_ENABLE_SMS
static void detach_messaging(struct mm_priv *p)
{
    stop_all_sms_number_polls(p);
    if (p->sms_pending) {
        GHashTableIter iter;
        gpointer k, v;
        g_hash_table_iter_init(&iter, p->sms_pending);
        while (g_hash_table_iter_next(&iter, &k, &v))
            g_signal_handlers_disconnect_by_data(v, p);
        g_hash_table_remove_all(p->sms_pending);
    }
    if (p->sms_seen)
        g_hash_table_remove_all(p->sms_seen);

    if (p->mm_msg) {
        g_signal_handlers_disconnect_by_data(p->mm_msg, p);
        g_clear_object(&p->mm_msg);
    }
}
#endif

static void detach_modem(struct mm_priv *p)
{
#if GSM2SIP_ENABLE_VOICE
    detach_voice(p);
#endif
#if GSM2SIP_ENABLE_SMS
    detach_messaging(p);
#endif
    if (p->mm_3gpp) {
        g_signal_handlers_disconnect_by_data(p->mm_3gpp, p);
        g_clear_object(&p->mm_3gpp);
    }
    if (p->mm_modem) {
        g_signal_handlers_disconnect_by_data(p->mm_modem, p);
        g_clear_object(&p->mm_modem);
    }
    g_clear_object(&p->obj);
}

static bool modem_matches_id(MMObject *obj, const char *want_id)
{
    if (!want_id || !*want_id || strcasecmp(want_id, "any") == 0)
        return true;

    const gchar *path = mm_object_get_path(obj);
    if (!path)
        return false;

    if (strcmp(path, want_id) == 0)
        return true;

    /* Numeric index e.g. "0" matches "/org/freedesktop/ModemManager1/Modem/0" */
    bool is_digits = true;
    for (const char *c = want_id; *c; ++c) {
        if (!isdigit((unsigned char)*c)) {
            is_digits = false;
            break;
        }
    }
    if (is_digits) {
        const char *slash = strrchr(path, '/');
        if (slash && strcmp(slash + 1, want_id) == 0)
            return true;
    }

    MMModem *m = mm_object_peek_modem(obj);
    if (m) {
        const gchar *imei = mm_modem_get_equipment_identifier(m);
        if (imei && strcmp(imei, want_id) == 0)
            return true;
    }
    return false;
}

static void bind_modem_interfaces(struct mm_priv *p)
{
    if (!p->obj)
        return;

    if (!p->mm_modem) {
        p->mm_modem = mm_object_get_modem(p->obj);
        if (p->mm_modem) {
            g_signal_connect(p->mm_modem, "state-changed",
                             G_CALLBACK(on_mm_state_changed), p);
            g_signal_connect(p->mm_modem, "notify::sim",
                             G_CALLBACK(on_mm_modem_notify), p);
            g_signal_connect(p->mm_modem, "notify::signal-quality",
                             G_CALLBACK(on_mm_modem_notify), p);
            g_signal_connect(p->mm_modem, "notify::equipment-identifier",
                             G_CALLBACK(on_mm_modem_notify), p);
        }
    }

    if (!p->mm_3gpp) {
        p->mm_3gpp = mm_object_get_modem_3gpp(p->obj);
        if (p->mm_3gpp) {
            g_signal_connect(p->mm_3gpp, "notify::operator-name",
                             G_CALLBACK(on_mm_modem_notify), p);
        }
    }

#if GSM2SIP_ENABLE_VOICE
    if (!p->mm_voice) {
        p->mm_voice = mm_object_get_modem_voice(p->obj);
        if (p->mm_voice) {
            g_signal_connect(p->mm_voice, "call-added",
                             G_CALLBACK(on_voice_call_added), p);
            g_signal_connect(p->mm_voice, "call-deleted",
                             G_CALLBACK(on_voice_call_deleted), p);
            list_voice_calls(p);
        }
    }
#endif

#if GSM2SIP_ENABLE_SMS
    if (!p->mm_msg) {
        p->mm_msg = mm_object_get_modem_messaging(p->obj);
        if (p->mm_msg) {
            g_signal_connect(p->mm_msg, "added",
                             G_CALLBACK(on_msg_added), p);
            g_signal_connect(p->mm_msg, "deleted",
                             G_CALLBACK(on_msg_deleted), p);
            list_messages(p);
        }
    }
#endif
}

static void attach_modem_object(struct mm_priv *p, MMObject *obj)
{
    detach_modem(p);
    p->obj = g_object_ref(obj);
    bind_modem_interfaces(p);
    refresh_modem_info(p);

    struct modem_info snap;
    pthread_mutex_lock(&p->lock);
    snap = p->info;
    pthread_mutex_unlock(&p->lock);

    LOG_INF("mm", "attached %s (%s %s, IMEI=%s, state=%s [%s], voice=%d, sms=%d)",
            snap.path_or_port,
            snap.manufacturer[0] ? snap.manufacturer : "unknown",
            snap.model[0] ? snap.model : "unknown",
            snap.imei[0] ? snap.imei : "unknown",
            modem_state_str(snap.state),
            snap.state_detail,
            snap.has_voice ? 1 : 0,
            snap.has_messaging ? 1 : 0);

    emit_state(p);
    maybe_auto_enable(p);
}

static void scan_existing_modems(struct mm_priv *p)
{
    if (!p->manager || p->obj)
        return;
    GList *objs = g_dbus_object_manager_get_objects(G_DBUS_OBJECT_MANAGER(p->manager));
    for (GList *l = objs; l; l = l->next) {
        if (!MM_IS_OBJECT(l->data))
            continue;
        MMObject *obj = MM_OBJECT(l->data);
        if (mm_object_peek_modem(obj) && modem_matches_id(obj, p->parent->cfg.modem_id)) {
            attach_modem_object(p, obj);
            break;
        }
    }
    g_list_free_full(objs, g_object_unref);
}

static void on_mm_object_added(GDBusObjectManager *mgr, GDBusObject *gobj,
                               gpointer user_data)
{
    (void)mgr;
    struct mm_priv *p = user_data;
    if (p->obj || !MM_IS_OBJECT(gobj))
        return;
    MMObject *obj = MM_OBJECT(gobj);
    if (mm_object_peek_modem(obj) && modem_matches_id(obj, p->parent->cfg.modem_id))
        attach_modem_object(p, obj);
}

static void on_mm_object_removed(GDBusObjectManager *mgr, GDBusObject *gobj,
                                 gpointer user_data)
{
    (void)mgr;
    struct mm_priv *p = user_data;
    if (!p->obj || gobj != G_DBUS_OBJECT(p->obj))
        return;
    LOG_WRN("mm", "modem %s removed", mm_object_get_path(p->obj));
    detach_modem(p);
    refresh_modem_info(p);
    emit_state(p);
    scan_existing_modems(p);
}

static void on_mm_interface_added(GDBusObjectManager *mgr, GDBusObject *gobj,
                                  GDBusInterface *iface, gpointer user_data)
{
    struct mm_priv *p = user_data;
    if (!p->obj) {
        on_mm_object_added(mgr, gobj, p);
    } else if (gobj == G_DBUS_OBJECT(p->obj)) {
        bind_modem_interfaces(p);
        refresh_modem_info(p);
        emit_state(p);
    }
}

static void on_mm_interface_removed(GDBusObjectManager *mgr, GDBusObject *gobj,
                                    GDBusInterface *iface, gpointer user_data)
{
    struct mm_priv *p = user_data;
    if (!p->obj || gobj != G_DBUS_OBJECT(p->obj))
        return;
    if ((void *)iface == p->mm_modem) {
        on_mm_object_removed(mgr, gobj, p);
        return;
    }
#if GSM2SIP_ENABLE_VOICE
    if ((void *)iface == p->mm_voice) {
        detach_voice(p);
    } else
#endif
#if GSM2SIP_ENABLE_SMS
    if ((void *)iface == p->mm_msg) {
        detach_messaging(p);
    } else
#endif
    if ((void *)iface == p->mm_3gpp) {
        g_signal_handlers_disconnect_by_data(p->mm_3gpp, p);
        g_clear_object(&p->mm_3gpp);
    } else {
        return;
    }
    refresh_modem_info(p);
    emit_state(p);
}

/* ---- Async Operations Marshaled to GLib MainContext ---- */

struct mm_op_req {
    struct mm_priv *p;
    char str1[128];
    char str2[GSM_SMS_TEXT_CAPACITY];
    MMModemMessaging *messaging;
    char ch;
    void *tx_ctx;
};

#if GSM2SIP_ENABLE_VOICE
static void emit_synthetic_call_fail(struct mm_priv *p, const char *number)
{
    struct modem_call_event ev;
    memset(&ev, 0, sizeof(ev));
    if (number) gsm_strlcpy(ev.number, number, sizeof(ev.number));
    ev.dir = MODEM_CALL_DIR_OUTGOING;
    ev.state = MODEM_CALL_TERMINATED;
    ev.reason = MODEM_CALL_REASON_ERROR;
    if (p->parent->cbs.on_call_event)
        p->parent->cbs.on_call_event(&ev, p->parent->cbs.userdata);
}

static void on_call_start_done(GObject *src, GAsyncResult *res, gpointer user_data)
{
    struct mm_priv *p = user_data;
    --p->pending_ops;
    MMCall *call = MM_CALL(src);
    GError *err = NULL;
    if (!mm_call_start_finish(call, res, &err)) {
        LOG_ERR("mm", "mm_call_start failed: %s", err ? err->message : "unknown");
        g_clear_error(&err);
        const char *path = mm_call_get_path(call);
        if (p->closing || !path || g_hash_table_lookup(p->calls, path) != call)
            return;
        emit_mm_call_event(p, call, MM_CALL_STATE_TERMINATED, MM_CALL_STATE_REASON_ERROR);
        if (p->mm_voice)
            mm_modem_voice_delete_call(p->mm_voice, mm_call_get_path(call),
                                       NULL, on_call_delete_done, p);
    }
}

static void on_create_call_done(GObject *src, GAsyncResult *res, gpointer user_data)
{
    struct mm_op_req *req = user_data;
    struct mm_priv *p = req->p;
    --p->pending_ops;
    GError *err = NULL;
    MMCall *call = mm_modem_voice_create_call_finish(MM_MODEM_VOICE(src), res, &err);

    if (p->closing || src != G_OBJECT(p->mm_voice)) {
        g_clear_error(&err);
        g_clear_object(&call);
        free(req);
        return;
    }
    p->dial_in_flight = false;

    if (!call) {
        LOG_ERR("mm", "create_call('%s') failed: %s", req->str1,
                err ? err->message : "unknown");
        g_clear_error(&err);
        emit_synthetic_call_fail(p, req->str1);
        p->cancel_dial_pending = false;
        free(req);
        return;
    }

    track_mm_call(p, call, true);

    if (p->cancel_dial_pending) {
        p->cancel_dial_pending = false;
        LOG_INF("mm", "hanging up cancelled outgoing call %s",
                mm_call_get_path(call) ? mm_call_get_path(call) : "");
        mm_call_hangup(call, NULL, NULL, NULL);
        if (p->mm_voice && mm_call_get_path(call))
            mm_modem_voice_delete_call(p->mm_voice, mm_call_get_path(call),
                                       NULL, on_call_delete_done, p);
        g_object_unref(call);
        free(req);
        return;
    }

    const char *path = mm_call_get_path(call);
    MMCall *tracked = path ? g_hash_table_lookup(p->calls, path) : NULL;
    if (tracked) {
        ++p->pending_ops;
        mm_call_start(tracked, p->cancel, on_call_start_done, p);
    } else {
        emit_synthetic_call_fail(p, req->str1);
    }
    g_object_unref(call);
    free(req);
}

static gboolean glib_do_dial(gpointer data)
{
    struct mm_op_req *req = data;
    struct mm_priv *p = req->p;

    if (!p->mm_voice || p->dial_in_flight) {
        LOG_ERR("mm", "cannot dial '%s': %s", req->str1,
                p->mm_voice ? "another call is starting" : "Voice interface unavailable");
        emit_synthetic_call_fail(p, req->str1);
        free(req);
        return G_SOURCE_REMOVE;
    }

    p->dial_in_flight = true;
    p->cancel_dial_pending = false;

    MMCallProperties *props = mm_call_properties_new();
    mm_call_properties_set_number(props, req->str1);
    ++p->pending_ops;
    mm_modem_voice_create_call(p->mm_voice, props, p->cancel, on_create_call_done, req);
    g_object_unref(props);
    return G_SOURCE_REMOVE;
}

static MMCall *find_call_or_active(struct mm_priv *p, const char *call_id)
{
    if (call_id && call_id[0]) {
        return g_hash_table_lookup(p->calls, call_id);
    }
    GHashTableIter iter;
    gpointer k, v;
    g_hash_table_iter_init(&iter, p->calls);
    while (g_hash_table_iter_next(&iter, &k, &v)) {
        MMCall *c = MM_CALL(v);
        if (mm_call_get_state(c) != MM_CALL_STATE_TERMINATED)
            return c;
    }
    return NULL;
}

static void on_call_accept_done(GObject *src, GAsyncResult *res, gpointer user_data)
{
    struct mm_priv *p = user_data;
    --p->pending_ops;
    MMCall *call = MM_CALL(src);
    GError *err = NULL;
    if (!mm_call_accept_finish(call, res, &err)) {
        LOG_ERR("mm", "mm_call_accept failed: %s", err ? err->message : "unknown");
        g_clear_error(&err);
        const char *path = mm_call_get_path(call);
        if (!p->closing && path && g_hash_table_lookup(p->calls, path) == call) {
            mm_call_hangup(call, NULL, NULL, NULL);
            emit_mm_call_event(p, call, MM_CALL_STATE_TERMINATED, MM_CALL_STATE_REASON_ERROR);
        }
    }
}

static gboolean glib_do_accept(gpointer data)
{
    struct mm_op_req *req = data;
    struct mm_priv *p = req->p;
    MMCall *call = find_call_or_active(p, req->str1);
    if (!call) {
        LOG_WRN("mm", "accept: no matching call '%s'", req->str1);
        struct modem_call_event event = {
            .dir = MODEM_CALL_DIR_INCOMING, .state = MODEM_CALL_TERMINATED,
            .reason = MODEM_CALL_REASON_ERROR
        };
        gsm_strlcpy(event.call_id, req->str1, sizeof(event.call_id));
        if (p->parent->cbs.on_call_event)
            p->parent->cbs.on_call_event(&event, p->parent->cbs.userdata);
    } else {
        ++p->pending_ops;
        mm_call_accept(call, p->cancel, on_call_accept_done, p);
    }
    free(req);
    return G_SOURCE_REMOVE;
}

static void on_call_hangup_done(GObject *src, GAsyncResult *res, gpointer user_data)
{
    (void)user_data;
    GError *err = NULL;
    if (!mm_call_hangup_finish(MM_CALL(src), res, &err)) {
        LOG_DBG("mm", "mm_call_hangup: %s", err ? err->message : "unknown");
        g_clear_error(&err);
    }
}

static gboolean glib_do_hangup(gpointer data)
{
    struct mm_op_req *req = data;
    struct mm_priv *p = req->p;
    if (p->dial_in_flight && !req->str1[0])
        p->cancel_dial_pending = true;
    MMCall *call = find_call_or_active(p, req->str1);
    if (call)
        mm_call_hangup(call, NULL, on_call_hangup_done, p);
    free(req);
    return G_SOURCE_REMOVE;
}

static gboolean glib_do_hangup_all(gpointer data)
{
    struct mm_op_req *req = data;
    struct mm_priv *p = req->p;
    if (p->dial_in_flight)
        p->cancel_dial_pending = true;
    if (p->mm_voice)
        mm_modem_voice_hangup_all(p->mm_voice, NULL, NULL, NULL);
    free(req);
    return G_SOURCE_REMOVE;
}

static gboolean glib_do_dtmf(gpointer data)
{
    struct mm_op_req *req = data;
    struct mm_priv *p = req->p;
    MMCall *call = find_call_or_active(p, req->str1);
    if (call) {
        char d[2] = { req->ch, '\0' };
        mm_call_send_dtmf(call, d, NULL, NULL, NULL);
    }
    free(req);
    return G_SOURCE_REMOVE;
}
#endif /* GSM2SIP_ENABLE_VOICE */

#if GSM2SIP_ENABLE_SMS
static void emit_sms_sent(struct mm_priv *p, void *tx_ctx, bool ok, const char *err)
{
    struct modem_sms_result res;
    memset(&res, 0, sizeof(res));
    res.tx_ctx = tx_ctx;
    res.success = ok;
    if (err)
        gsm_strlcpy(res.error_msg, err, sizeof(res.error_msg));
    if (p->parent->cbs.on_sms_sent)
        p->parent->cbs.on_sms_sent(&res, p->parent->cbs.userdata);
}

static void on_sms_send_done(GObject *src, GAsyncResult *res, gpointer user_data)
{
    struct mm_op_req *req = user_data;
    struct mm_priv *p = req->p;
    MMSms *sms = MM_SMS(src);
    GError *err = NULL;
    --p->pending_ops;

    if (!mm_sms_send_finish(sms, res, &err)) {
        LOG_ERR("mm", "SMS send to '%s' failed: %s", req->str1,
                err ? err->message : "unknown");
        emit_sms_sent(p, req->tx_ctx, false, err ? err->message : "send failed");
        g_clear_error(&err);
    } else {
        LOG_INF("mm", "SMS sent to '%s'", req->str1);
        emit_sms_sent(p, req->tx_ctx, true, NULL);
    }

    if (mm_sms_get_path(sms))
        mm_modem_messaging_delete(req->messaging, mm_sms_get_path(sms), NULL, NULL, NULL);
    g_object_unref(req->messaging);
    free(req);
}

static void on_sms_create_done(GObject *src, GAsyncResult *res, gpointer user_data)
{
    struct mm_op_req *req = user_data;
    struct mm_priv *p = req->p;
    --p->pending_ops;
    GError *err = NULL;
    MMSms *sms = mm_modem_messaging_create_finish(MM_MODEM_MESSAGING(src), res, &err);
    if (!sms) {
        LOG_ERR("mm", "SMS create for '%s' failed: %s", req->str1,
                err ? err->message : "unknown");
        emit_sms_sent(p, req->tx_ctx, false, err ? err->message : "create failed");
        g_clear_error(&err);
        g_object_unref(req->messaging);
        free(req);
        return;
    }

    if (p->closing || src != G_OBJECT(p->mm_msg)) {
        mm_modem_messaging_delete(req->messaging, mm_sms_get_path(sms), NULL, NULL, NULL);
        emit_sms_sent(p, req->tx_ctx, false, "modem disconnected");
        g_object_unref(req->messaging);
        free(req);
    } else {
        ++p->pending_ops;
        mm_sms_send(sms, p->cancel, on_sms_send_done, req);
    }
    g_object_unref(sms);
}

static gboolean glib_do_sms_send(gpointer data)
{
    struct mm_op_req *req = data;
    struct mm_priv *p = req->p;

    if (!p->mm_msg) {
        LOG_ERR("mm", "cannot send SMS: Messaging interface unavailable");
        emit_sms_sent(p, req->tx_ctx, false, "messaging unavailable");
        free(req);
        return G_SOURCE_REMOVE;
    }

    MMSmsProperties *props = mm_sms_properties_new();
    mm_sms_properties_set_number(props, req->str1);
    mm_sms_properties_set_text(props, req->str2);
    req->messaging = g_object_ref(p->mm_msg);
    ++p->pending_ops;
    mm_modem_messaging_create(p->mm_msg, props, p->cancel, on_sms_create_done, req);
    g_object_unref(props);
    return G_SOURCE_REMOVE;
}

static gboolean glib_do_sms_delete(gpointer data)
{
    struct mm_op_req *req = data;
    struct mm_priv *p = req->p;
    if (p->mm_msg && g_hash_table_contains(p->sms_seen, req->str1))
        mm_modem_messaging_delete(p->mm_msg, req->str1, NULL, NULL, NULL);
    free(req);
    return G_SOURCE_REMOVE;
}
#endif /* GSM2SIP_ENABLE_SMS */

static gboolean glib_do_quit(gpointer data)
{
    struct mm_priv *p = data;
    if (p->loop)
        g_main_loop_quit(p->loop);
    return G_SOURCE_REMOVE;
}

/* ---- GLib Worker Thread ---- */

static void *mm_thread_main(void *arg)
{
    struct mm_priv *p = arg;
    GError *err = NULL;

    p->ctx = g_main_context_new();
    g_main_context_push_thread_default(p->ctx);
    p->loop = g_main_loop_new(p->ctx, FALSE);
    p->cancel = g_cancellable_new();

#if GSM2SIP_ENABLE_VOICE
    p->calls = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
    p->number_polls = g_hash_table_new(g_str_hash, g_str_equal);
#endif
#if GSM2SIP_ENABLE_SMS
    p->sms_seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    p->sms_pending = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
    p->sms_number_polls = g_hash_table_new(g_str_hash, g_str_equal);
#endif

    p->bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, &err);
    if (!p->bus) {
        LOG_ERR("mm", "cannot connect to system D-Bus: %s",
                err ? err->message : "unknown");
        g_clear_error(&err);
        goto init_fail;
    }

    p->manager = mm_manager_new_sync(p->bus, G_DBUS_OBJECT_MANAGER_CLIENT_FLAGS_NONE,
                                     NULL, &err);
    if (!p->manager) {
        LOG_ERR("mm", "cannot create MMManager: %s",
                err ? err->message : "unknown");
        g_clear_error(&err);
        goto init_fail;
    }

    g_signal_connect(p->manager, "object-added",
                     G_CALLBACK(on_mm_object_added), p);
    g_signal_connect(p->manager, "object-removed",
                     G_CALLBACK(on_mm_object_removed), p);
    g_signal_connect(p->manager, "interface-added",
                     G_CALLBACK(on_mm_interface_added), p);
    g_signal_connect(p->manager, "interface-removed",
                     G_CALLBACK(on_mm_interface_removed), p);

    scan_existing_modems(p);
    if (!p->obj) {
        refresh_modem_info(p);
        LOG_WRN("mm", "connected to ModemManager, but no modem matching '%s' found yet",
                p->parent->cfg.modem_id);
    }

    pthread_mutex_lock(&p->lock);
    p->init_done = true;
    p->init_rc = 0;
    pthread_cond_signal(&p->init_cond);
    pthread_mutex_unlock(&p->lock);

    g_main_loop_run(p->loop);
    goto cleanup;

init_fail:
    pthread_mutex_lock(&p->lock);
    p->init_done = true;
    p->init_rc = -1;
    pthread_cond_signal(&p->init_cond);
    pthread_mutex_unlock(&p->lock);

cleanup:
    p->closing = true;
    detach_modem(p);
    if (p->manager) {
        g_signal_handlers_disconnect_by_data(p->manager, p);
        g_clear_object(&p->manager);
    }
    g_cancellable_cancel(p->cancel);
    while (p->pending_ops)
        g_main_context_iteration(p->ctx, TRUE);
    g_clear_object(&p->cancel);
    g_clear_object(&p->bus);
#if GSM2SIP_ENABLE_VOICE
    if (p->calls) g_hash_table_destroy(p->calls);
    if (p->number_polls) g_hash_table_destroy(p->number_polls);
    p->calls = NULL;
    p->number_polls = NULL;
#endif
#if GSM2SIP_ENABLE_SMS
    if (p->sms_seen) g_hash_table_destroy(p->sms_seen);
    if (p->sms_pending) g_hash_table_destroy(p->sms_pending);
    if (p->sms_number_polls) g_hash_table_destroy(p->sms_number_polls);
    p->sms_seen = NULL;
    p->sms_pending = NULL;
    p->sms_number_polls = NULL;
#endif

    /* GDBus releases signal subscriptions on the subscribing context. */
    while (g_main_context_iteration(p->ctx, FALSE)) {}
    g_main_context_pop_thread_default(p->ctx);
    g_clear_pointer(&p->loop, g_main_loop_unref);
    g_clear_pointer(&p->ctx, g_main_context_unref);
    return NULL;
}

/* ---- Public ModemOps ---- */

static int mm_start(struct modem *m)
{
    struct mm_priv *p = m->priv;
    if (p->started)
        return 0;

    p->init_done = false;
    p->init_rc = -1;
    p->stopping = false;
    p->closing = false;

    if (pthread_create(&p->thread, NULL, mm_thread_main, p) != 0) {
        LOG_ERR("mm", "failed to spawn ModemManager thread");
        return -1;
    }
    p->started = true;

    pthread_mutex_lock(&p->lock);
    while (!p->init_done)
        pthread_cond_wait(&p->init_cond, &p->lock);
    int rc = p->init_rc;
    pthread_mutex_unlock(&p->lock);

    if (rc != 0) {
        pthread_join(p->thread, NULL);
        p->started = false;
    }
    return rc;
}

static void mm_stop(struct modem *m)
{
    struct mm_priv *p = m->priv;
    if (!p || !p->started)
        return;

    p->stopping = true;
    if (p->ctx)
        g_main_context_invoke(p->ctx, glib_do_quit, p);
    pthread_join(p->thread, NULL);
    p->started = false;
}

static void mm_destroy_impl(struct modem *m)
{
    if (!m)
        return;
    struct mm_priv *p = m->priv;
    if (p) {
        pthread_cond_destroy(&p->init_cond);
        pthread_mutex_destroy(&p->lock);
        free(p);
    }
    free(m);
}

static void mm_get_info_impl(struct modem *m, struct modem_info *out)
{
    struct mm_priv *p = m->priv;
    pthread_mutex_lock(&p->lock);
    *out = p->info;
    pthread_mutex_unlock(&p->lock);
}

static int enqueue_req(struct mm_priv *p, GSourceFunc fn, const char *s1,
                       const char *s2, char ch, void *tx_ctx)
{
    if (!p || !p->ctx || p->stopping)
        return -1;
    struct mm_op_req *req = calloc(1, sizeof(*req));
    if (!req)
        return -1;
    req->p = p;
    if (gsm_strlcpy(req->str1, s1, sizeof(req->str1)) >= sizeof(req->str1) ||
        gsm_strlcpy(req->str2, s2, sizeof(req->str2)) >= sizeof(req->str2)) {
        free(req);
        return -1;
    }
    req->ch = ch;
    req->tx_ctx = tx_ctx;
    g_main_context_invoke(p->ctx, fn, req);
    return 0;
}

#if GSM2SIP_ENABLE_VOICE
static int mm_call_dial_impl(struct modem *m, const char *number)
{
    return enqueue_req(m->priv, glib_do_dial, number, NULL, 0, NULL);
}

static int mm_call_accept_impl(struct modem *m, const char *call_id)
{
    return enqueue_req(m->priv, glib_do_accept, call_id, NULL, 0, NULL);
}

static int mm_call_hangup_impl(struct modem *m, const char *call_id)
{
    return enqueue_req(m->priv, glib_do_hangup, call_id, NULL, 0, NULL);
}

static int mm_call_hangup_all_impl(struct modem *m)
{
    return enqueue_req(m->priv, glib_do_hangup_all, NULL, NULL, 0, NULL);
}

static int mm_call_dtmf_impl(struct modem *m, const char *call_id, char digit)
{
    return enqueue_req(m->priv, glib_do_dtmf, call_id, NULL, digit, NULL);
}
#endif

#if GSM2SIP_ENABLE_SMS
static int mm_sms_send_impl(struct modem *m, const char *number,
                            const char *text, void *tx_ctx)
{
    return enqueue_req(m->priv, glib_do_sms_send, number, text, 0, tx_ctx);
}

static int mm_sms_delete_impl(struct modem *m, const char *sms_id)
{
    return enqueue_req(m->priv, glib_do_sms_delete, sms_id, NULL, 0, NULL);
}
#endif

static const struct modem_ops mm_ops = {
    .start          = mm_start,
    .stop           = mm_stop,
    .destroy        = mm_destroy_impl,
    .get_info       = mm_get_info_impl,
#if GSM2SIP_ENABLE_VOICE
    .call_dial      = mm_call_dial_impl,
    .call_accept    = mm_call_accept_impl,
    .call_hangup    = mm_call_hangup_impl,
    .call_hangup_all = mm_call_hangup_all_impl,
    .call_send_dtmf = mm_call_dtmf_impl,
#endif
#if GSM2SIP_ENABLE_SMS
    .sms_send       = mm_sms_send_impl,
    .sms_delete     = mm_sms_delete_impl,
#endif
};

struct modem *modem_mm_create(const struct gsm2sip_config *cfg,
                              const struct modem_callbacks *cbs)
{
    struct modem *m = calloc(1, sizeof(*m));
    struct mm_priv *p = calloc(1, sizeof(*p));
    if (!m || !p) {
        free(m);
        free(p);
        return NULL;
    }

    pthread_mutex_init(&p->lock, NULL);
    pthread_cond_init(&p->init_cond, NULL);
    p->parent = m;
    gsm_strlcpy(p->info.backend_name, "ModemManager", sizeof(p->info.backend_name));
    p->info.signal_quality = -1;
    p->info.state = MODEM_STATE_DISCONNECTED;

    m->ops = &mm_ops;
    m->cfg = *cfg;
    if (cbs)
        m->cbs = *cbs;
    m->priv = p;
    return m;
}
