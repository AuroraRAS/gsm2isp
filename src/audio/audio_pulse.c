#include "audio/audio_dev.h"
#include "common/log.h"
#include "common/strutil.h"

#include <pulse/pulseaudio.h>
#include <pulse/simple.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

struct pa_dev_entry {
    char name[128];
    char desc[128];
    char product[128];
    char card_name[128];
    uint8_t channels;
    uint32_t srate;
    bool is_monitor;
};

struct pa_enum_ctx {
    pa_threaded_mainloop *ml;
    struct pa_dev_entry *entries;
    size_t count;
    size_t cap;
    bool done;
    int err;
};

struct pa_defaults {
    pa_threaded_mainloop *ml;
    char name[128];
    bool is_capture;
    bool done;
};

static void server_info_cb(pa_context *c, const pa_server_info *info, void *userdata)
{
    struct pa_defaults *defaults = userdata;
    if (info)
        gsm_strlcpy(defaults->name, defaults->is_capture ? info->default_source_name
                   : info->default_sink_name, sizeof(defaults->name));
    defaults->done = true;
    pa_threaded_mainloop_signal(defaults->ml, 0);
}

static void ctx_state_cb(pa_context *c, void *userdata)
{
    (void)c;
    pa_threaded_mainloop *ml = userdata;
    pa_threaded_mainloop_signal(ml, 0);
}

static void add_entry(struct pa_enum_ctx *ec, const char *name, const char *desc,
                      pa_proplist *pl, uint8_t channels, uint32_t srate,
                      bool is_monitor)
{
    if (ec->count >= ec->cap) {
        size_t ncap = ec->cap ? ec->cap * 2 : 16;
        struct pa_dev_entry *n = realloc(ec->entries, ncap * sizeof(*n));
        if (!n) {
            ec->err = -1;
            return;
        }
        ec->entries = n;
        ec->cap = ncap;
    }

    struct pa_dev_entry *e = &ec->entries[ec->count++];
    memset(e, 0, sizeof(*e));
    if (name) gsm_strlcpy(e->name, name, sizeof(e->name));
    if (desc) gsm_strlcpy(e->desc, desc, sizeof(e->desc));
    if (pl) {
        const char *prod = pa_proplist_gets(pl, "device.product.name");
        const char *card = pa_proplist_gets(pl, "alsa.card_name");
        if (prod) gsm_strlcpy(e->product, prod, sizeof(e->product));
        if (card) gsm_strlcpy(e->card_name, card, sizeof(e->card_name));
    }
    e->channels = channels ? channels : 1;
    e->srate = srate ? srate : 48000;
    e->is_monitor = is_monitor;
}

static void sink_info_cb(pa_context *c, const pa_sink_info *i, int eol,
                         void *userdata)
{
    (void)c;
    struct pa_enum_ctx *ec = userdata;
    if (eol > 0) {
        ec->done = true;
        pa_threaded_mainloop_signal(ec->ml, 0);
        return;
    }
    if (eol < 0 || !i) {
        ec->err = -1;
        ec->done = true;
        pa_threaded_mainloop_signal(ec->ml, 0);
        return;
    }
    add_entry(ec, i->name, i->description, i->proplist,
              i->sample_spec.channels, i->sample_spec.rate, false);
}

static void source_info_cb(pa_context *c, const pa_source_info *i, int eol,
                           void *userdata)
{
    (void)c;
    struct pa_enum_ctx *ec = userdata;
    if (eol > 0) {
        ec->done = true;
        pa_threaded_mainloop_signal(ec->ml, 0);
        return;
    }
    if (eol < 0 || !i) {
        ec->err = -1;
        ec->done = true;
        pa_threaded_mainloop_signal(ec->ml, 0);
        return;
    }
    add_entry(ec, i->name, i->description, i->proplist,
              i->sample_spec.channels, i->sample_spec.rate,
              i->monitor_of_sink != PA_INVALID_INDEX);
}

static int enumerate_pa_devices(bool is_capture, struct pa_dev_entry **out_list,
                                size_t *out_count, char *default_name)
{
    *out_list = NULL;
    *out_count = 0;

    pa_threaded_mainloop *ml = pa_threaded_mainloop_new();
    if (!ml)
        return -1;

    pa_mainloop_api *api = pa_threaded_mainloop_get_api(ml);
    pa_context *ctx = pa_context_new(api, "gsm2sip-enum");
    if (!ctx) {
        pa_threaded_mainloop_free(ml);
        return -1;
    }

    pa_context_set_state_callback(ctx, ctx_state_cb, ml);

    if (pa_context_connect(ctx, NULL, PA_CONTEXT_NOFLAGS, NULL) < 0) {
        pa_context_unref(ctx);
        pa_threaded_mainloop_free(ml);
        return -1;
    }

    pa_threaded_mainloop_lock(ml);
    if (pa_threaded_mainloop_start(ml) < 0) {
        pa_threaded_mainloop_unlock(ml);
        pa_context_disconnect(ctx);
        pa_context_unref(ctx);
        pa_threaded_mainloop_free(ml);
        return -1;
    }

    for (;;) {
        pa_context_state_t st = pa_context_get_state(ctx);
        if (st == PA_CONTEXT_READY)
            break;
        if (!PA_CONTEXT_IS_GOOD(st)) {
            pa_threaded_mainloop_unlock(ml);
            pa_threaded_mainloop_stop(ml);
            pa_context_disconnect(ctx);
            pa_context_unref(ctx);
            pa_threaded_mainloop_free(ml);
            return -1;
        }
        pa_threaded_mainloop_wait(ml);
    }

    struct pa_enum_ctx ec = { .ml = ml };
    if (default_name) {
        struct pa_defaults defaults = { .ml = ml, .is_capture = is_capture };
        pa_operation *default_op = pa_context_get_server_info(ctx, server_info_cb, &defaults);
        if (default_op) {
            while (!defaults.done && PA_CONTEXT_IS_GOOD(pa_context_get_state(ctx)))
                pa_threaded_mainloop_wait(ml);
            pa_operation_cancel(default_op);
            pa_operation_unref(default_op);
        }
        gsm_strlcpy(default_name, defaults.name, sizeof(defaults.name));
    }
    pa_operation *op = is_capture
        ? pa_context_get_source_info_list(ctx, source_info_cb, &ec)
        : pa_context_get_sink_info_list(ctx, sink_info_cb, &ec);

    if (op) {
        while (!ec.done && PA_CONTEXT_IS_GOOD(pa_context_get_state(ctx)))
            pa_threaded_mainloop_wait(ml);
        pa_operation_cancel(op);
        pa_operation_unref(op);
    }

    pa_threaded_mainloop_unlock(ml);
    pa_threaded_mainloop_stop(ml);
    pa_context_disconnect(ctx);
    pa_context_unref(ctx);
    pa_threaded_mainloop_free(ml);

    if (!ec.done || ec.err) {
        free(ec.entries);
        return -1;
    }
    *out_list = ec.entries;
    *out_count = ec.count;
    return 0;
}

static bool resolve_pa_device(const char *query, bool is_capture,
                              char *resolved_out, size_t resolved_sz,
                              uint8_t *ch_out)
{
    if (ch_out)
        *ch_out = 1;

    bool use_default = !query || !*query || strcasecmp(query, "default") == 0;
    char default_name[128] = {0};
    struct pa_dev_entry *list = NULL;
    size_t count = 0;
    if (enumerate_pa_devices(is_capture, &list, &count,
                             use_default ? default_name : NULL) != 0) {
        if (resolved_out)
            gsm_strlcpy(resolved_out, use_default ? "" : query, resolved_sz);
        return false;
    }

    if (use_default)
        query = default_name;
    bool allow_monitor = !use_default && gsm_strcasestr(query, "monitor") != NULL;
    const struct pa_dev_entry *match = NULL;

    /* Pass 1: exact name match */
    for (size_t i = 0; i < count; ++i) {
        if (use_default && is_capture && list[i].is_monitor)
            continue;
        if (strcmp(list[i].name, query) == 0) {
            match = &list[i];
            break;
        }
    }

    /* Pass 2: case-insensitive substring match against description/product/card/name */
    if (!match) {
        for (size_t i = 0; i < count; ++i) {
            if (is_capture && list[i].is_monitor && !allow_monitor)
                continue;
            if (use_default || gsm_strcasestr(list[i].desc, query) ||
                gsm_strcasestr(list[i].product, query) ||
                gsm_strcasestr(list[i].card_name, query) ||
                gsm_strcasestr(list[i].name, query)) {
                match = &list[i];
                break;
            }
        }
    }

    if (match) {
        if (resolved_out)
            gsm_strlcpy(resolved_out, match->name, resolved_sz);
        if (ch_out)
            *ch_out = match->channels;
        free(list);
        return true;
    }

    if (resolved_out)
        gsm_strlcpy(resolved_out, use_default ? "" : query, resolved_sz);
    free(list);
    return false;
}

#if GSM2SIP_HAVE_AUDIO_DIAG
int audio_pulse_list(void)
{
    struct pa_dev_entry *sinks = NULL, *sources = NULL;
    size_t nsinks = 0, nsources = 0;

    if (enumerate_pa_devices(false, &sinks, &nsinks, NULL) != 0) {
        printf("  (PulseAudio/PipeWire server unavailable)\n");
        return -1;
    }

    printf("Output (Playback / Sinks):\n");
    for (size_t i = 0; i < nsinks; ++i) {
        printf("  - %-58s | %s (%uch, %u Hz)\n",
               sinks[i].name, sinks[i].desc, sinks[i].channels, sinks[i].srate);
    }
    free(sinks);

    if (enumerate_pa_devices(true, &sources, &nsources, NULL) == 0) {
        printf("Input (Capture / Sources):\n");
        for (size_t i = 0; i < nsources; ++i) {
            printf("  - %-58s | %s (%uch, %u Hz)%s\n",
                   sources[i].name, sources[i].desc,
                   sources[i].channels, sources[i].srate,
                   sources[i].is_monitor ? " [monitor]" : "");
        }
        free(sources);
    }
    return 0;
}
#endif

struct pulse_stream_ctx {
    pa_simple *pa;
    uint8_t channels;
};

static int pulse_read_impl(void *vctx, int16_t *buf, size_t frames)
{
    struct pulse_stream_ctx *ctx = vctx;
    int err = 0;
    size_t bytes = frames * ctx->channels * sizeof(int16_t);
    if (pa_simple_read(ctx->pa, buf, bytes, &err) < 0) {
        LOG_ERR("pulse", "pa_simple_read failed: %s", pa_strerror(err));
        return -1;
    }
    return 0;
}

static int pulse_write_impl(void *vctx, const int16_t *buf, size_t frames)
{
    struct pulse_stream_ctx *ctx = vctx;
    int err = 0;
    size_t bytes = frames * ctx->channels * sizeof(int16_t);
    if (pa_simple_write(ctx->pa, buf, bytes, &err) < 0) {
        LOG_ERR("pulse", "pa_simple_write failed: %s", pa_strerror(err));
        return -1;
    }
    return 0;
}

static void pulse_close_impl(void *vctx)
{
    struct pulse_stream_ctx *ctx = vctx;
    if (!ctx)
        return;
    if (ctx->pa)
        pa_simple_free(ctx->pa);
    free(ctx);
}

static const struct audio_stream_ops pulse_ops = {
    .read  = pulse_read_impl,
    .write = pulse_write_impl,
    .close = pulse_close_impl,
};

int audio_pulse_open(struct audio_stream **out, struct audio_stream_params *prm)
{
    char resolved[128] = {0};
    uint8_t native_ch = 1;
    resolve_pa_device(prm->device, prm->is_capture, resolved, sizeof(resolved),
                      &native_ch);
    prm->resolved_ch = native_ch;
    if (!prm->channels)
        prm->channels = native_ch;
    gsm_strlcpy(prm->resolved_name,
                resolved[0] ? resolved : "default",
                sizeof(prm->resolved_name));

    const pa_sample_spec ss = {
        .format = PA_SAMPLE_S16LE,
        .rate = prm->srate,
        .channels = prm->channels
    };

    if (!pa_sample_spec_valid(&ss)) {
        LOG_ERR("pulse", "invalid stream format (%u Hz, %u channels)", ss.rate, ss.channels);
        return -1;
    }
    uint32_t frame_bytes = (uint32_t)((((uint64_t)prm->srate * prm->frame_ms) / 1000) *
                                      prm->channels * sizeof(int16_t));
    if (frame_bytes == 0)
        frame_bytes = 640;

    pa_buffer_attr attr;
    attr.maxlength = (uint32_t)-1;
    attr.tlength   = frame_bytes * 2;
    attr.prebuf    = (uint32_t)-1;
    attr.minreq    = (uint32_t)-1;
    attr.fragsize  = frame_bytes * 2;

    int err = 0;
    pa_simple *pa = pa_simple_new(
        NULL,
        "gsm2sip",
        prm->is_capture ? PA_STREAM_RECORD : PA_STREAM_PLAYBACK,
        resolved[0] ? resolved : NULL,
        prm->is_capture ? "modem-sip-in" : "modem-sip-out",
        &ss,
        NULL,
        &attr,
        &err);

    if (!pa) {
        LOG_ERR("pulse", "pa_simple_new(%s, dev='%s', %uHz, %uch) failed: %s",
                prm->is_capture ? "capture" : "playback",
                resolved[0] ? resolved : "default",
                prm->srate, prm->channels, pa_strerror(err));
        return -1;
    }

    struct pulse_stream_ctx *ctx = calloc(1, sizeof(*ctx));
    struct audio_stream *st = calloc(1, sizeof(*st));
    if (!ctx || !st) {
        free(ctx);
        free(st);
        pa_simple_free(pa);
        return -1;
    }

    ctx->pa = pa;
    ctx->channels = prm->channels;
    st->ops = &pulse_ops;
    st->ctx = ctx;
    st->channels = prm->channels;

    LOG_INF("pulse", "opened %s stream '%s' (%u Hz, %uch)",
            prm->is_capture ? "capture" : "playback",
            prm->resolved_name, prm->srate, prm->channels);

    *out = st;
    return 0;
}
