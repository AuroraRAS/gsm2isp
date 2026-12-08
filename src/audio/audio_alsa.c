#include "audio/audio_dev.h"
#include "common/log.h"
#include "common/strutil.h"

#include <alsa/asoundlib.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static bool is_explicit_alsa_name(const char *s)
{
    if (!s || !*s)
        return true;
    if (strcasecmp(s, "default") == 0 || strcasecmp(s, "pipewire") == 0 ||
        strcasecmp(s, "pulse") == 0)
        return true;
    if (strchr(s, ':') != NULL)
        return true;
    return false;
}

static void resolve_alsa_device(const char *query, bool is_capture,
                                char *out, size_t out_sz)
{
    if (!query || !*query || strcasecmp(query, "default") == 0) {
        gsm_strlcpy(out, "default", out_sz);
        return;
    }
    if (is_explicit_alsa_name(query)) {
        gsm_strlcpy(out, query, out_sz);
        return;
    }

    /* Search ALSA card IDs and names for substring match */
    int card = -1;
    while (snd_card_next(&card) >= 0 && card >= 0) {
        char ctl_name[32];
        snprintf(ctl_name, sizeof(ctl_name), "hw:%d", card);
        snd_ctl_t *ctl = NULL;
        if (snd_ctl_open(&ctl, ctl_name, 0) < 0)
            continue;
        snd_ctl_card_info_t *info = NULL;
        snd_ctl_card_info_alloca(&info);
        if (snd_ctl_card_info(ctl, info) >= 0) {
            const char *id = snd_ctl_card_info_get_id(info);
            const char *name = snd_ctl_card_info_get_name(info);
            const char *longname = snd_ctl_card_info_get_longname(info);
            if (gsm_strcasestr(id, query) || gsm_strcasestr(name, query) ||
                gsm_strcasestr(longname, query) ||
                (gsm_strcasestr(query, "ClearChat") && gsm_strcasestr(name, "Logitech USB Headset"))) {
                /* Verify this card has a PCM device in the desired direction */
                int dev = -1;
                snd_pcm_stream_t dir = is_capture ? SND_PCM_STREAM_CAPTURE : SND_PCM_STREAM_PLAYBACK;
                snd_pcm_info_t *pcminfo = NULL;
                snd_pcm_info_alloca(&pcminfo);
                while (snd_ctl_pcm_next_device(ctl, &dev) >= 0 && dev >= 0) {
                    snd_pcm_info_set_device(pcminfo, (unsigned)dev);
                    snd_pcm_info_set_subdevice(pcminfo, 0);
                    snd_pcm_info_set_stream(pcminfo, dir);
                    if (snd_ctl_pcm_info(ctl, pcminfo) >= 0) {
                        snprintf(out, out_sz, "plughw:CARD=%s,DEV=%d", id, dev);
                        snd_ctl_close(ctl);
                        return;
                    }
                }
            }
        }
        snd_ctl_close(ctl);
    }

    gsm_strlcpy(out, query, out_sz);
}

#if GSM2SIP_HAVE_AUDIO_DIAG
int audio_alsa_list(void)
{
    int card = -1;
    while (snd_card_next(&card) >= 0 && card >= 0) {
        char ctl_name[32];
        snprintf(ctl_name, sizeof(ctl_name), "hw:%d", card);
        snd_ctl_t *ctl = NULL;
        if (snd_ctl_open(&ctl, ctl_name, 0) < 0)
            continue;
        snd_ctl_card_info_t *info = NULL;
        snd_ctl_card_info_alloca(&info);
        if (snd_ctl_card_info(ctl, info) >= 0) {
            printf("  card %d [%s]: %s\n",
                   card,
                   snd_ctl_card_info_get_id(info),
                   snd_ctl_card_info_get_longname(info));

            int dev = -1;
            while (snd_ctl_pcm_next_device(ctl, &dev) >= 0 && dev >= 0) {
                snd_pcm_info_t *pcminfo = NULL;
                snd_pcm_info_alloca(&pcminfo);

                snd_pcm_info_set_device(pcminfo, (unsigned)dev);
                snd_pcm_info_set_subdevice(pcminfo, 0);
                snd_pcm_info_set_stream(pcminfo, SND_PCM_STREAM_PLAYBACK);
                if (snd_ctl_pcm_info(ctl, pcminfo) >= 0) {
                    printf("    playback: plughw:CARD=%s,DEV=%d (%s)\n",
                           snd_ctl_card_info_get_id(info), dev,
                           snd_pcm_info_get_name(pcminfo));
                }

                snd_pcm_info_set_stream(pcminfo, SND_PCM_STREAM_CAPTURE);
                if (snd_ctl_pcm_info(ctl, pcminfo) >= 0) {
                    printf("    capture : plughw:CARD=%s,DEV=%d (%s)\n",
                           snd_ctl_card_info_get_id(info), dev,
                           snd_pcm_info_get_name(pcminfo));
                }
            }
        }
        snd_ctl_close(ctl);
    }
    return 0;
}
#endif

struct alsa_stream_ctx {
    snd_pcm_t *pcm;
    uint8_t channels;
};

static int alsa_read_impl(void *vctx, int16_t *buf, size_t frames)
{
    struct alsa_stream_ctx *ctx = vctx;
    size_t done = 0;
    while (done < frames) {
        snd_pcm_sframes_t r = snd_pcm_readi(ctx->pcm,
                                            buf + done * ctx->channels,
                                            frames - done);
        if (r == 0 || r == -EAGAIN) {
            r = snd_pcm_wait(ctx->pcm, 1000);
            if (r > 0)
                continue;
            if (r == 0)
                r = -ETIMEDOUT;
        }
        if (r < 0) {
            r = snd_pcm_recover(ctx->pcm, (int)r, 1);
            if (r < 0) {
                LOG_ERR("alsa", "readi error: %s", snd_strerror((int)r));
                return -1;
            }
            continue;
        }
        done += (size_t)r;
    }
    return 0;
}

static int alsa_write_impl(void *vctx, const int16_t *buf, size_t frames)
{
    struct alsa_stream_ctx *ctx = vctx;
    size_t done = 0;
    while (done < frames) {
        snd_pcm_sframes_t w = snd_pcm_writei(ctx->pcm,
                                             buf + done * ctx->channels,
                                             frames - done);
        if (w == 0 || w == -EAGAIN) {
            w = snd_pcm_wait(ctx->pcm, 1000);
            if (w > 0)
                continue;
            if (w == 0)
                w = -ETIMEDOUT;
        }
        if (w < 0) {
            w = snd_pcm_recover(ctx->pcm, (int)w, 1);
            if (w < 0) {
                LOG_ERR("alsa", "writei error: %s", snd_strerror((int)w));
                return -1;
            }
            continue;
        }
        done += (size_t)w;
    }
    return 0;
}

static void alsa_close_impl(void *vctx)
{
    struct alsa_stream_ctx *ctx = vctx;
    if (!ctx)
        return;
    if (ctx->pcm) {
        snd_pcm_drop(ctx->pcm);
        snd_pcm_close(ctx->pcm);
    }
    free(ctx);
}

static const struct audio_stream_ops alsa_ops = {
    .read  = alsa_read_impl,
    .write = alsa_write_impl,
    .close = alsa_close_impl,
};

int audio_alsa_open(struct audio_stream **out, struct audio_stream_params *prm)
{
    char resolved[128];
    resolve_alsa_device(prm->device, prm->is_capture, resolved, sizeof(resolved));
    gsm_strlcpy(prm->resolved_name, resolved, sizeof(prm->resolved_name));

    snd_pcm_t *pcm = NULL;
    int err = snd_pcm_open(&pcm, resolved,
                           prm->is_capture ? SND_PCM_STREAM_CAPTURE
                                           : SND_PCM_STREAM_PLAYBACK,
                           SND_PCM_NONBLOCK);
    if (err < 0) {
        LOG_ERR("alsa", "snd_pcm_open('%s') failed: %s",
                resolved, snd_strerror(err));
        return -1;
    }

    snd_pcm_hw_params_t *hw = NULL;
    snd_pcm_hw_params_alloca(&hw);
    unsigned int ch = prm->channels ? prm->channels : 2;
    unsigned int rate = prm->srate;
    if ((err = snd_pcm_hw_params_any(pcm, hw)) < 0 ||
        (err = snd_pcm_hw_params_set_access(pcm, hw, SND_PCM_ACCESS_RW_INTERLEAVED)) < 0 ||
        (err = snd_pcm_hw_params_set_format(pcm, hw, SND_PCM_FORMAT_S16_LE)) < 0 ||
        (err = snd_pcm_hw_params_set_channels_near(pcm, hw, &ch)) < 0 ||
        (err = snd_pcm_hw_params_set_rate_near(pcm, hw, &rate, NULL)) < 0) {
        LOG_ERR("alsa", "cannot configure '%s': %s", resolved, snd_strerror(err));
        snd_pcm_close(pcm);
        return -1;
    }
    if (!ch || ch > UINT8_MAX || !rate) {
        LOG_ERR("alsa", "unsupported format for '%s' (%u Hz, %u channels)",
                resolved, rate, ch);
        snd_pcm_close(pcm);
        return -1;
    }

    snd_pcm_uframes_t period = (snd_pcm_uframes_t)(((uint64_t)rate * prm->frame_ms) / 1000);
    if (period == 0)
        period = 160;
    snd_pcm_hw_params_set_period_size_near(pcm, hw, &period, NULL);
    snd_pcm_uframes_t bufsize = period * 4;
    snd_pcm_hw_params_set_buffer_size_near(pcm, hw, &bufsize);

    err = snd_pcm_hw_params(pcm, hw);
    if (err < 0) {
        LOG_ERR("alsa", "hw_params('%s') failed: %s",
                resolved, snd_strerror(err));
        snd_pcm_close(pcm);
        return -1;
    }

    err = snd_pcm_prepare(pcm);
    if (err < 0) {
        LOG_ERR("alsa", "prepare('%s') failed: %s", resolved, snd_strerror(err));
        snd_pcm_close(pcm);
        return -1;
    }

    struct alsa_stream_ctx *ctx = calloc(1, sizeof(*ctx));
    struct audio_stream *st = calloc(1, sizeof(*st));
    if (!ctx || !st) {
        free(ctx);
        free(st);
        snd_pcm_close(pcm);
        return -1;
    }

    prm->channels = (uint8_t)ch;
    prm->resolved_ch = (uint8_t)ch;
    prm->srate = rate;
    ctx->pcm = pcm;
    ctx->channels = prm->channels;
    st->ops = &alsa_ops;
    st->ctx = ctx;
    st->channels = prm->channels;

    LOG_INF("alsa", "opened %s '%s' (%u Hz, %uch)",
            prm->is_capture ? "capture" : "playback",
            resolved, prm->srate, prm->channels);

    *out = st;
    return 0;
}
