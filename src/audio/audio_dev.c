#include "audio/audio_dev.h"
#include "common/log.h"

#include <stdlib.h>

int audio_stream_open(struct audio_stream **out,
                      struct audio_stream_params *prm)
{
    if (!out || !prm)
        return -1;
    *out = NULL;
    if (prm->backend == AUDIO_BACKEND_ALSA) {
#if GSM2SIP_HAVE_AUDIO_ALSA
        return audio_alsa_open(out, prm);
#else
        LOG_ERR("audio", "ALSA audio backend is not enabled in this build");
        return -1;
#endif
    }
    if (prm->backend == AUDIO_BACKEND_PULSE) {
#if GSM2SIP_HAVE_AUDIO_PULSE
        return audio_pulse_open(out, prm);
#else
        LOG_ERR("audio", "PulseAudio backend is not enabled in this build");
        return -1;
#endif
    }
    LOG_ERR("audio", "audio backend '%s' does not use custom audio_stream",
            audio_backend_str(prm->backend));
    return -1;
}

int audio_stream_read(struct audio_stream *st, int16_t *buf, size_t frames)
{
    if (!st || !st->ops || !st->ops->read)
        return -1;
    return st->ops->read(st->ctx, buf, frames);
}

int audio_stream_write(struct audio_stream *st, const int16_t *buf, size_t frames)
{
    if (!st || !st->ops || !st->ops->write)
        return -1;
    return st->ops->write(st->ctx, buf, frames);
}

void audio_stream_close(struct audio_stream *st)
{
    if (!st)
        return;
    if (st->ops && st->ops->close)
        st->ops->close(st->ctx);
    free(st);
}
