#include "audio/baresip_dummy_voice.h"
#include "audio/audio_pace.h"
#include "audio/audio_pcm.h"
#include "audio/wav_reader.h"
#include "common/log.h"
#include "common/strutil.h"

#include <re.h>
#include <rem.h>
#include <baresip.h>

#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static struct ausrc *g_dummy_ausrc = NULL;
static atomic_bool g_dummy_voice_active = ATOMIC_VAR_INIT(false);
static char g_dummy_voice_path[PATH_MAX];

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
        audio_pace_frame(&next, period_ns);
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
