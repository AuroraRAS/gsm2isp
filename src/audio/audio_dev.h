#ifndef GSM2SIP_AUDIO_DEV_H
#define GSM2SIP_AUDIO_DEV_H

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
 * Pure DSP helpers for multi-channel routing (16-bit signed PCM interleaved):
 *
 * audio_extract_channel_s16:
 *   Extract mono channel `sel_ch` (0..dev_ch-1) from interleaved `in`
 *   (`frames * dev_ch` samples) into `out_mono` (`frames` samples).
 *   If `sel_ch < 0`, averages all `dev_ch` channels into mono.
 *   If `sel_ch >= dev_ch`, clamps to `sel_ch % dev_ch`.
 */
void audio_extract_channel_s16(const int16_t *in, size_t frames,
                               uint8_t dev_ch, int sel_ch,
                               int16_t *out_mono);

/**
 * audio_insert_channel_s16:
 *   Insert mono `in_mono` (`frames` samples) into interleaved `out`
 *   (`frames * dev_ch` samples).
 *   If `sel_ch < 0`, duplicates mono into all `dev_ch` channels.
 *   If `sel_ch >= 0`, writes mono into channel `sel_ch % dev_ch` and zeros all
 *   other channels.
 */
void audio_insert_channel_s16(const int16_t *in_mono, size_t frames,
                              uint8_t dev_ch, int sel_ch,
                              int16_t *out);

/**
 * Compute RMS level in dBFS for `count` 16-bit signed samples.
 * Returns -96.0 for silence or empty buffer.
 */
double audio_calc_rms_dbfs_s16(const int16_t *samples, size_t count);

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

/**
 * List available PulseAudio/PipeWire and ALSA audio devices to stdout.
 */
int audio_list_devices(void);

/**
 * Run a self-test on the configured audio_in / audio_out devices and channels.
 */
int audio_run_self_test(const struct gsm2sip_config *cfg);

/* Backend-specific functions */
int audio_pulse_list(void);
int audio_pulse_open(struct audio_stream **out, struct audio_stream_params *prm);

int audio_alsa_list(void);
int audio_alsa_open(struct audio_stream **out, struct audio_stream_params *prm);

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
