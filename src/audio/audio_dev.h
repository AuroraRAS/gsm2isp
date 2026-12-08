#ifndef GSM2SIP_AUDIO_DEV_H
#define GSM2SIP_AUDIO_DEV_H

#include "audio/audio_pcm.h"
#include "common/build_config.h"
#include "common/config.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct audio_stream;

struct audio_stream_params {
    enum audio_backend_type backend;
    bool is_capture;         /* true = capture/in, false = playback/out */
    const char *device;      /* Device name, "default", or substring */
    uint32_t srate;          /* Sample rate in Hz (e.g. 8000, 16000, 48000) */
    uint8_t channels;        /* Requested device channels (0 = backend default) */
    uint32_t frame_ms;       /* Target frame period in ms (e.g. 20) */
    char resolved_name[128]; /* Filled with resolved PA/ALSA device name */
    uint8_t resolved_ch;     /* Native channel count of resolved device */
};

/**
 * Open an audio capture or playback stream.
 */
int audio_stream_open(struct audio_stream **out,
                      struct audio_stream_params *prm);

/**
 * Read `frames` interleaved frames (`frames * channels * sizeof(int16_t)` bytes).
 * Returns 0 on success, -1 on error.
 */
int audio_stream_read(struct audio_stream *st, int16_t *buf, size_t frames);

/**
 * Write `frames` interleaved frames (`frames * channels * sizeof(int16_t)` bytes).
 * Returns 0 on success, -1 on error.
 */
int audio_stream_write(struct audio_stream *st, const int16_t *buf, size_t frames);

/**
 * Close and free an audio stream.
 */
void audio_stream_close(struct audio_stream *st);

/* Backend-specific functions */
#if GSM2SIP_HAVE_AUDIO_PULSE
#if GSM2SIP_HAVE_AUDIO_DIAG
int audio_pulse_list(void);
#endif
int audio_pulse_open(struct audio_stream **out, struct audio_stream_params *prm);
#endif

#if GSM2SIP_HAVE_AUDIO_ALSA
#if GSM2SIP_HAVE_AUDIO_DIAG
int audio_alsa_list(void);
#endif
int audio_alsa_open(struct audio_stream **out, struct audio_stream_params *prm);
#endif

struct audio_stream_ops {
    int  (*read)(void *ctx, int16_t *buf, size_t frames);
    int  (*write)(void *ctx, const int16_t *buf, size_t frames);
    void (*close)(void *ctx);
};

struct audio_stream {
    const struct audio_stream_ops *ops;
    void *ctx;
    uint8_t channels;
};

#endif /* GSM2SIP_AUDIO_DEV_H */
