#include "audio/baresip_audrv.h"
#include "audio/audio_dev.h"
#include "audio/wav_reader.h"
#include "common/log.h"
#include "common/strutil.h"

#include <re.h>
#include <rem.h>
#include <baresip.h>

#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static struct gsm2sip_config g_drv_cfg;
static struct ausrc *g_ausrc = NULL;
static struct auplay *g_auplay = NULL;
static struct ausrc *g_dummy_ausrc = NULL;
static atomic_bool g_dummy_voice_active = ATOMIC_VAR_INIT(false);
static char g_dummy_voice_path[PATH_MAX];

struct ausrc_st {
    struct audio_stream *stream;
    pthread_t thread;
    bool thread_started;
    atomic_bool running;
    struct mqueue *errors;
    ausrc_read_h *rh;
    ausrc_error_h *errh;
    void *arg;

    uint32_t srate;
    uint8_t sip_ch;
    uint8_t dev_ch;
    int sel_ch;
    size_t frames_per_pkt;
    enum aufmt fmt;

    int16_t *dev_buf;
    int16_t *mono_buf;
    int16_t *converted;
    void *sampv;
};

struct auplay_st {
    struct audio_stream *stream;
    pthread_t thread;
    bool thread_started;
    atomic_bool running;
    auplay_write_h *wh;
    void *arg;

    uint32_t srate;
    uint8_t sip_ch;
    uint8_t dev_ch;
    int sel_ch;
    size_t frames_per_pkt;
    enum aufmt fmt;

    void *sampv;
    int16_t *mono_buf;
    int16_t *converted;
    int16_t *dev_buf;
};

static void ausrc_destructor(void *arg)
{
    struct ausrc_st *st = arg;
    atomic_store(&st->running, false);
    if (st->thread_started)
        pthread_join(st->thread, NULL);
    mem_deref(st->errors);
    audio_stream_close(st->stream);
    st->stream = NULL;
    mem_deref(st->sampv);
    free(st->dev_buf);
    free(st->mono_buf);
    free(st->converted);
}

static void ausrc_error_on_main(int id, void *data, void *arg)
{
    struct ausrc_st *st = arg;
    st->errh(id, "audio input read error", st->arg);
}

static void pace_audio(struct timespec *next, uint64_t period_ns)
{
    const uint64_t ns_per_second = 1000000000;
    uint64_t deadline = (uint64_t)next->tv_sec * ns_per_second + next->tv_nsec + period_ns;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    uint64_t current = (uint64_t)now.tv_sec * ns_per_second + now.tv_nsec;
    if (deadline < current)
        deadline = current;
    next->tv_sec = (time_t)(deadline / ns_per_second);
    next->tv_nsec = (long)(deadline % ns_per_second);
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, next, NULL) == EINTR) {}
}

static void *ausrc_worker(void *arg)
{
    struct ausrc_st *st = arg;
    uint64_t total_frames = 0;
    uint64_t period_ns = st->frames_per_pkt * UINT64_C(1000000000) / st->srate;
    struct timespec next;
    clock_gettime(CLOCK_MONOTONIC, &next);

    while (atomic_load(&st->running)) {
        if (audio_stream_read(st->stream, st->dev_buf, st->frames_per_pkt) != 0) {
            if (atomic_load(&st->running) && st->errh)
                mqueue_push(st->errors, EIO, NULL);
            break;
        }
        if (!atomic_load(&st->running))
            break;

        audio_extract_channel_s16(st->dev_buf, st->frames_per_pkt,
                                  st->dev_ch, st->sel_ch, st->mono_buf);

        size_t out_sampc = st->frames_per_pkt * st->sip_ch;
        int16_t *interleaved = st->converted ? st->converted : st->sampv;
        audio_insert_channel_s16(st->mono_buf, st->frames_per_pkt,
                                 st->sip_ch, -1, interleaved);
        if (st->converted)
            auconv_from_s16(st->fmt, st->sampv, interleaved, out_sampc);

        struct auframe af;
        auframe_init(&af, st->fmt, st->sampv, out_sampc, st->srate, st->sip_ch);
        af.timestamp = (total_frames * AUDIO_TIMEBASE) / st->srate;
        total_frames += st->frames_per_pkt;

        st->rh(&af, st->arg);
        pace_audio(&next, period_ns);
    }

    return NULL;
}

static int drv_ausrc_alloc(struct ausrc_st **stp, const struct ausrc *ausrc,
                           struct ausrc_prm *prm, const char *device,
                           ausrc_read_h *rh, ausrc_error_h *errh, void *arg)
{
    (void)ausrc;
    if (!stp || !prm || !rh)
        return EINVAL;

    enum audio_backend_type be = g_drv_cfg.audio_backend;
    if (be == AUDIO_BACKEND_PIPEWIRE)
        be = AUDIO_BACKEND_PULSE;

    const char *dev_name = (device && *device && strcmp(device, "in") != 0)
        ? device : g_drv_cfg.audio_in;

    uint32_t srate = g_drv_cfg.audio_srate ? g_drv_cfg.audio_srate : prm->srate;
    if (srate == 0)
        srate = 8000;
    prm->srate = srate;

    uint32_t ptime = prm->ptime ? prm->ptime : 20;

    struct ausrc_st *st = mem_zalloc(sizeof(*st), ausrc_destructor);
    if (!st)
        return ENOMEM;

    atomic_init(&st->running, false);
    st->rh = rh;
    st->errh = errh;
    st->arg = arg;
    st->srate = srate;
    st->sip_ch = prm->ch ? prm->ch : 1;
    st->sel_ch = g_drv_cfg.audio_in_channel;
    st->fmt = (enum aufmt)prm->fmt;
    if (st->fmt != AUFMT_S16LE && st->fmt != AUFMT_FLOAT) {
        st->fmt = AUFMT_S16LE;
        prm->fmt = AUFMT_S16LE;
    }

    struct audio_stream_params aprm = {
        .backend = be,
        .is_capture = true,
        .device = dev_name,
        .srate = srate,
        .frame_ms = ptime
    };
    if (audio_stream_open(&st->stream, &aprm) != 0) {
        mem_deref(st);
        return ENODEV;
    }

    st->dev_ch = aprm.channels;
    st->srate = aprm.srate;
    prm->srate = aprm.srate;
    st->frames_per_pkt = (size_t)(((uint64_t)st->srate * ptime) / 1000);
    if (st->frames_per_pkt == 0)
        st->frames_per_pkt = 160;

    size_t samp_sz = aufmt_sample_size(st->fmt);
    if (samp_sz == 0)
        samp_sz = sizeof(int16_t);

    st->dev_buf = calloc(st->frames_per_pkt * st->dev_ch, sizeof(int16_t));
    st->mono_buf = calloc(st->frames_per_pkt, sizeof(int16_t));
    st->sampv = mem_zalloc(st->frames_per_pkt * st->sip_ch * samp_sz, NULL);
    if (st->fmt != AUFMT_S16LE)
        st->converted = calloc(st->frames_per_pkt * st->sip_ch, sizeof(int16_t));
    if (!st->dev_buf || !st->mono_buf || !st->sampv ||
        (st->fmt != AUFMT_S16LE && !st->converted)) {
        mem_deref(st);
        return ENOMEM;
    }
    if (errh) {
        int err = mqueue_alloc(&st->errors, ausrc_error_on_main, st);
        if (err) {
            mem_deref(st);
            return err;
        }
    }

    atomic_store(&st->running, true);
    if (pthread_create(&st->thread, NULL, ausrc_worker, st) != 0) {
        atomic_store(&st->running, false);
        mem_deref(st);
        return EAGAIN;
    }
    st->thread_started = true;

    LOG_INF("audrv", "started capture '%s' (%u Hz, dev_ch=%u, sel_ch=%d, sip_ch=%u)",
            aprm.resolved_name, st->srate, st->dev_ch, st->sel_ch, st->sip_ch);

    *stp = st;
    return 0;
}

static void auplay_destructor(void *arg)
{
    struct auplay_st *st = arg;
    atomic_store(&st->running, false);
    if (st->thread_started)
        pthread_join(st->thread, NULL);
    audio_stream_close(st->stream);
    st->stream = NULL;
    mem_deref(st->sampv);
    free(st->mono_buf);
    free(st->dev_buf);
    free(st->converted);
}

static void *auplay_worker(void *arg)
{
    struct auplay_st *st = arg;
    uint64_t total_frames = 0;
    uint64_t period_ns = st->frames_per_pkt * UINT64_C(1000000000) / st->srate;
    struct timespec next;
    clock_gettime(CLOCK_MONOTONIC, &next);

    while (atomic_load(&st->running)) {
        struct auframe af;
        size_t sampc = st->frames_per_pkt * st->sip_ch;
        auframe_init(&af, st->fmt, st->sampv, sampc, st->srate, st->sip_ch);
        af.timestamp = (total_frames * AUDIO_TIMEBASE) / st->srate;
        total_frames += st->frames_per_pkt;

        st->wh(&af, st->arg);
        if (!atomic_load(&st->running))
            break;

        int16_t *interleaved = st->converted ? st->converted : st->sampv;
        if (st->converted)
            auconv_to_s16(interleaved, st->fmt, st->sampv, sampc);
        audio_extract_channel_s16(interleaved, st->frames_per_pkt,
                                  st->sip_ch, -1, st->mono_buf);

        audio_insert_channel_s16(st->mono_buf, st->frames_per_pkt,
                                 st->dev_ch, st->sel_ch, st->dev_buf);

        if (audio_stream_write(st->stream, st->dev_buf, st->frames_per_pkt) != 0) {
            if (atomic_load(&st->running))
                LOG_WRN("audrv", "audio output write error");
            break;
        }
        pace_audio(&next, period_ns);
    }

    return NULL;
}

static int drv_auplay_alloc(struct auplay_st **stp, const struct auplay *ap,
                            struct auplay_prm *prm, const char *device,
                            auplay_write_h *wh, void *arg)
{
    (void)ap;
    if (!stp || !prm || !wh)
        return EINVAL;

    enum audio_backend_type be = g_drv_cfg.audio_backend;
    if (be == AUDIO_BACKEND_PIPEWIRE)
        be = AUDIO_BACKEND_PULSE;

    const char *dev_name = (device && *device && strcmp(device, "out") != 0)
        ? device : g_drv_cfg.audio_out;

    uint32_t srate = g_drv_cfg.audio_srate ? g_drv_cfg.audio_srate : prm->srate;
    if (srate == 0)
        srate = 8000;
    prm->srate = srate;

    uint32_t ptime = prm->ptime ? prm->ptime : 20;

    struct auplay_st *st = mem_zalloc(sizeof(*st), auplay_destructor);
    if (!st)
        return ENOMEM;

    atomic_init(&st->running, false);
    st->wh = wh;
    st->arg = arg;
    st->srate = srate;
    st->sip_ch = prm->ch ? prm->ch : 1;
    st->sel_ch = g_drv_cfg.audio_out_channel;
    st->fmt = (enum aufmt)prm->fmt;
    if (st->fmt != AUFMT_S16LE && st->fmt != AUFMT_FLOAT) {
        st->fmt = AUFMT_S16LE;
        prm->fmt = AUFMT_S16LE;
    }

    struct audio_stream_params aprm = {
        .backend = be,
        .is_capture = false,
        .device = dev_name,
        .srate = srate,
        .frame_ms = ptime
    };
    if (audio_stream_open(&st->stream, &aprm) != 0) {
        mem_deref(st);
        return ENODEV;
    }

    st->dev_ch = aprm.channels;
    st->srate = aprm.srate;
    prm->srate = aprm.srate;
    st->frames_per_pkt = (size_t)(((uint64_t)st->srate * ptime) / 1000);
    if (st->frames_per_pkt == 0)
        st->frames_per_pkt = 160;

    size_t samp_sz = aufmt_sample_size(st->fmt);
    if (samp_sz == 0)
        samp_sz = sizeof(int16_t);

    st->sampv = mem_zalloc(st->frames_per_pkt * st->sip_ch * samp_sz, NULL);
    st->mono_buf = calloc(st->frames_per_pkt, sizeof(int16_t));
    st->dev_buf = calloc(st->frames_per_pkt * st->dev_ch, sizeof(int16_t));
    if (st->fmt != AUFMT_S16LE)
        st->converted = calloc(st->frames_per_pkt * st->sip_ch, sizeof(int16_t));
    if (!st->sampv || !st->mono_buf || !st->dev_buf ||
        (st->fmt != AUFMT_S16LE && !st->converted)) {
        mem_deref(st);
        return ENOMEM;
    }
    atomic_store(&st->running, true);
    if (pthread_create(&st->thread, NULL, auplay_worker, st) != 0) {
        atomic_store(&st->running, false);
        mem_deref(st);
        return EAGAIN;
    }
    st->thread_started = true;

    LOG_INF("audrv", "started playback '%s' (%u Hz, dev_ch=%u, sel_ch=%d, sip_ch=%u)",
            aprm.resolved_name, st->srate, st->dev_ch, st->sel_ch, st->sip_ch);

    *stp = st;
    return 0;
}

int baresip_audrv_register(const struct gsm2sip_config *cfg)
{
    g_drv_cfg = *cfg;

    int err = ausrc_register(&g_ausrc, baresip_ausrcl(), "gsm2sip", drv_ausrc_alloc);
    if (err) {
        LOG_ERR("audrv", "ausrc_register failed: %d", err);
        return -1;
    }

    err = auplay_register(&g_auplay, baresip_auplayl(), "gsm2sip", drv_auplay_alloc);
    if (err) {
        LOG_ERR("audrv", "auplay_register failed: %d", err);
        g_ausrc = mem_deref(g_ausrc);
        return -1;
    }

    return 0;
}

void baresip_audrv_unregister(void)
{
    g_ausrc = mem_deref(g_ausrc);
    g_auplay = mem_deref(g_auplay);
}

struct dummy_ausrc_st {
    struct wav_reader *wav;
    char resolved_path[PATH_MAX];
    pthread_t thread;
    bool thread_started;
    atomic_bool running;
    ausrc_read_h *rh;
    void *arg;

    uint32_t srate;
    uint8_t sip_ch;
    size_t frames_per_pkt;
    enum aufmt fmt;

    int16_t *mono_buf;
    int16_t *converted;
    void *sampv;
};

static void dummy_ausrc_destructor(void *arg)
{
    struct dummy_ausrc_st *st = arg;
    atomic_store(&st->running, false);
    if (st->thread_started)
        pthread_join(st->thread, NULL);
    wav_reader_close(st->wav);
    st->wav = NULL;
    mem_deref(st->sampv);
    free(st->mono_buf);
    free(st->converted);
}

static void *dummy_ausrc_worker(void *arg)
{
    struct dummy_ausrc_st *st = arg;
    uint64_t total_frames = 0;
    uint64_t period_ns = st->frames_per_pkt * UINT64_C(1000000000) / st->srate;
    struct timespec next;
    clock_gettime(CLOCK_MONOTONIC, &next);

    bool playing = false;
    bool read_failed = false;

    while (atomic_load(&st->running)) {
        if (atomic_load(&g_dummy_voice_active) && st->wav && !read_failed) {
            if (!playing) {
                struct wav_info info = {0};
                wav_reader_get_info(st->wav, &info);
                playing = true;
                LOG_INF("dummy", "playing voice test '%s' (%u Hz -> %u Hz) into SIP stream",
                        st->resolved_path, info.srate, st->srate);
            }
            if (wav_reader_read_s16(st->wav, st->mono_buf, st->frames_per_pkt) != 0) {
                LOG_WRN("dummy", "failed reading voice test '%s'; sending silence",
                        st->resolved_path);
                read_failed = true;
            }
        } else {
            if (playing) {
                playing = false;
                if (st->wav)
                    wav_reader_rewind(st->wav);
            }
            memset(st->mono_buf, 0, st->frames_per_pkt * sizeof(int16_t));
        }

        if (!atomic_load(&st->running))
            break;

        size_t out_sampc = st->frames_per_pkt * st->sip_ch;
        int16_t *interleaved = st->converted ? st->converted : st->sampv;
        audio_insert_channel_s16(st->mono_buf, st->frames_per_pkt,
                                 st->sip_ch, -1, interleaved);
        if (st->converted)
            auconv_from_s16(st->fmt, st->sampv, interleaved, out_sampc);

        struct auframe af;
        auframe_init(&af, st->fmt, st->sampv, out_sampc, st->srate, st->sip_ch);
        af.timestamp = (total_frames * AUDIO_TIMEBASE) / st->srate;
        total_frames += st->frames_per_pkt;

        st->rh(&af, st->arg);
        pace_audio(&next, period_ns);
    }

    return NULL;
}

static int drv_dummy_ausrc_alloc(struct ausrc_st **stp, const struct ausrc *ausrc,
                                 struct ausrc_prm *prm, const char *device,
                                 ausrc_read_h *rh, ausrc_error_h *errh, void *arg)
{
    (void)ausrc;
    (void)device;
    (void)errh;
    if (!stp || !prm || !rh)
        return EINVAL;

    uint32_t srate = prm->srate ? prm->srate : 8000;
    prm->srate = srate;
    uint32_t ptime = prm->ptime ? prm->ptime : 20;

    struct dummy_ausrc_st *st = mem_zalloc(sizeof(*st), dummy_ausrc_destructor);
    if (!st)
        return ENOMEM;

    atomic_init(&st->running, false);
    st->rh = rh;
    st->arg = arg;
    st->srate = srate;
    st->sip_ch = prm->ch ? prm->ch : 1;
    st->fmt = (enum aufmt)prm->fmt;
    if (st->fmt != AUFMT_S16LE && st->fmt != AUFMT_FLOAT) {
        st->fmt = AUFMT_S16LE;
        prm->fmt = AUFMT_S16LE;
    }

    st->frames_per_pkt = (size_t)(((uint64_t)st->srate * ptime) / 1000);
    if (st->frames_per_pkt == 0)
        st->frames_per_pkt = 160;

    size_t samp_sz = aufmt_sample_size(st->fmt);
    if (samp_sz == 0)
        samp_sz = sizeof(int16_t);

    st->mono_buf = calloc(st->frames_per_pkt, sizeof(int16_t));
    st->sampv = mem_zalloc(st->frames_per_pkt * st->sip_ch * samp_sz, NULL);
    if (st->fmt != AUFMT_S16LE)
        st->converted = calloc(st->frames_per_pkt * st->sip_ch, sizeof(int16_t));
    if (!st->mono_buf || !st->sampv ||
        (st->fmt != AUFMT_S16LE && !st->converted)) {
        mem_deref(st);
        return ENOMEM;
    }

    if (!g_dummy_voice_path[0] ||
        wav_reader_open(g_dummy_voice_path, st->srate, &st->wav) != 0) {
        LOG_WRN("dummy", "could not open voice test file '%s'; sending silence",
                g_dummy_voice_path);
    } else {
        gsm_strlcpy(st->resolved_path, g_dummy_voice_path, sizeof(st->resolved_path));
    }

    atomic_store(&st->running, true);
    if (pthread_create(&st->thread, NULL, dummy_ausrc_worker, st) != 0) {
        atomic_store(&st->running, false);
        mem_deref(st);
        return EAGAIN;
    }
    st->thread_started = true;

    *stp = (struct ausrc_st *)st;
    return 0;
}

int baresip_dummy_voice_register(const char *voice_path)
{
    if (!voice_path || !*voice_path || strlen(voice_path) >= sizeof(g_dummy_voice_path)) {
        LOG_ERR("audrv", "invalid dummy voice path");
        return -1;
    }
    if (wav_resolve_path(voice_path, g_dummy_voice_path, sizeof(g_dummy_voice_path)) != 0 &&
        wav_resolve_path(GSM2SIP_VOICE_INSTALL_PATH, g_dummy_voice_path,
                         sizeof(g_dummy_voice_path)) != 0)
        gsm_strlcpy(g_dummy_voice_path, voice_path, sizeof(g_dummy_voice_path));

    atomic_store(&g_dummy_voice_active, false);
    int err = ausrc_register(&g_dummy_ausrc, baresip_ausrcl(),
                             "gsm2sip_dummy", drv_dummy_ausrc_alloc);
    if (err) {
        LOG_ERR("audrv", "ausrc_register(gsm2sip_dummy) failed: %d", err);
        return -1;
    }

    return 0;
}

void baresip_dummy_voice_set_active(bool active)
{
    atomic_store(&g_dummy_voice_active, active);
}

void baresip_dummy_voice_unregister(void)
{
    atomic_store(&g_dummy_voice_active, false);
    g_dummy_ausrc = mem_deref(g_dummy_ausrc);
    g_dummy_voice_path[0] = '\0';
}
