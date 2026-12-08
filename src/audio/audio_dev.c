#include "audio/audio_dev.h"
#include "common/log.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void audio_extract_channel_s16(const int16_t *in, size_t frames,
                               uint8_t dev_ch, int sel_ch,
                               int16_t *out_mono)
{
    if (!in || !out_mono || frames == 0 || dev_ch == 0)
        return;

    if (dev_ch == 1) {
        memcpy(out_mono, in, frames * sizeof(int16_t));
        return;
    }

    if (sel_ch < 0) {
        for (size_t i = 0; i < frames; ++i) {
            int32_t sum = 0;
            for (uint8_t c = 0; c < dev_ch; ++c)
                sum += in[i * dev_ch + c];
            out_mono[i] = (int16_t)(sum / dev_ch);
        }
        return;
    }

    uint8_t ch = (uint8_t)(sel_ch % dev_ch);
    for (size_t i = 0; i < frames; ++i)
        out_mono[i] = in[i * dev_ch + ch];
}

void audio_insert_channel_s16(const int16_t *in_mono, size_t frames,
                              uint8_t dev_ch, int sel_ch,
                              int16_t *out)
{
    if (!in_mono || !out || frames == 0 || dev_ch == 0)
        return;

    if (dev_ch == 1) {
        memcpy(out, in_mono, frames * sizeof(int16_t));
        return;
    }

    if (sel_ch < 0) {
        for (size_t i = 0; i < frames; ++i) {
            int16_t s = in_mono[i];
            for (uint8_t c = 0; c < dev_ch; ++c)
                out[i * dev_ch + c] = s;
        }
        return;
    }

    uint8_t ch = (uint8_t)(sel_ch % dev_ch);
    memset(out, 0, frames * dev_ch * sizeof(int16_t));
    for (size_t i = 0; i < frames; ++i)
        out[i * dev_ch + ch] = in_mono[i];
}

double audio_calc_rms_dbfs_s16(const int16_t *samples, size_t count)
{
    if (!samples || count == 0)
        return -96.0;

    double sum_sq = 0.0;
    for (size_t i = 0; i < count; ++i) {
        double v = (double)samples[i] / 32768.0;
        sum_sq += v * v;
    }
    double rms = sqrt(sum_sq / (double)count);
    if (rms < 1e-5)
        return -96.0;
    return 20.0 * log10(rms);
}

int audio_stream_open(struct audio_stream **out,
                      struct audio_stream_params *prm)
{
    if (!out || !prm)
        return -1;
    *out = NULL;
    if (prm->backend == AUDIO_BACKEND_ALSA)
        return audio_alsa_open(out, prm);
    return audio_pulse_open(out, prm);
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

int audio_list_devices(void)
{
    printf("=== PulseAudio / PipeWire Devices ===\n");
    int prc = audio_pulse_list();
    printf("\n=== ALSA Devices ===\n");
    int arc = audio_alsa_list();
    return (prc == 0 || arc == 0) ? 0 : -1;
}

int audio_run_self_test(const struct gsm2sip_config *cfg)
{
    enum audio_backend_type be = cfg->audio_backend;
    if (be == AUDIO_BACKEND_PIPEWIRE)
        be = AUDIO_BACKEND_PULSE;

    uint32_t srate = cfg->audio_srate ? cfg->audio_srate : 48000;
    uint32_t frame_ms = 20;
    int iterations = 20; /* 400 ms */

    struct audio_stream_params in_prm = {
        .backend = be,
        .is_capture = true,
        .device = cfg->audio_in,
        .srate = srate,
        .frame_ms = frame_ms
    };
    struct audio_stream_params out_prm = {
        .backend = be,
        .is_capture = false,
        .device = cfg->audio_out,
        .srate = srate,
        .frame_ms = frame_ms
    };

    struct audio_stream *in_st = NULL;
    struct audio_stream *out_st = NULL;

    if (audio_stream_open(&in_st, &in_prm) != 0) {
        LOG_ERR("audio", "failed to open input '%s'", cfg->audio_in);
        return -1;
    }
    if (audio_stream_open(&out_st, &out_prm) != 0) {
        LOG_ERR("audio", "failed to open output '%s'", cfg->audio_out);
        audio_stream_close(in_st);
        return -1;
    }

    size_t in_frames = (size_t)(((uint64_t)in_prm.srate * frame_ms) / 1000);
    size_t out_frames = (size_t)(((uint64_t)out_prm.srate * frame_ms) / 1000);
    int16_t *in_buf = calloc(in_frames * in_prm.channels, sizeof(int16_t));
    int16_t *in_mono = calloc(in_frames, sizeof(int16_t));
    int16_t *tone_mono = calloc(out_frames, sizeof(int16_t));
    int16_t *out_buf = calloc(out_frames * out_prm.channels, sizeof(int16_t));

    if (!in_frames || !out_frames || !in_buf || !in_mono || !tone_mono || !out_buf) {
        free(in_buf); free(in_mono); free(tone_mono); free(out_buf);
        audio_stream_close(in_st);
        audio_stream_close(out_st);
        return -1;
    }

    double phase = 0.0;
    const double phase_inc = 2.0 * 3.14159265358979323846 * 440.0 / out_prm.srate;
    const double amp = 2000.0; /* gentle ~-24 dBFS tone */
    double peak_dbfs = -96.0;
    size_t total_in_frames = 0;
    size_t total_out_frames = 0;

    for (int it = 0; it < iterations; ++it) {
        for (size_t i = 0; i < out_frames; ++i) {
            tone_mono[i] = (int16_t)(amp * sin(phase));
            phase += phase_inc;
        }
        audio_insert_channel_s16(tone_mono, out_frames,
                                 out_prm.channels, cfg->audio_out_channel, out_buf);
        if (audio_stream_write(out_st, out_buf, out_frames) != 0) {
            LOG_ERR("audio", "write failed on iteration %d", it);
            break;
        }
        total_out_frames += out_frames;

        if (audio_stream_read(in_st, in_buf, in_frames) != 0) {
            LOG_ERR("audio", "read failed on iteration %d", it);
            break;
        }
        total_in_frames += in_frames;

        audio_extract_channel_s16(in_buf, in_frames,
                                  in_prm.channels, cfg->audio_in_channel, in_mono);
        double lvl = audio_calc_rms_dbfs_s16(in_mono, in_frames);
        if (lvl > peak_dbfs)
            peak_dbfs = lvl;
    }

    printf("Audio self-test complete:\n"
           "  Backend    : %s\n"
           "  Input      : %s (opened %u ch, selected ch=%d, captured %zu frames, peak %.1f dBFS)\n"
           "  Output     : %s (opened %u ch, selected ch=%d, played %zu frames @ %u Hz)\n",
           audio_backend_str(be),
           in_prm.resolved_name[0] ? in_prm.resolved_name : cfg->audio_in,
           in_prm.channels, cfg->audio_in_channel, total_in_frames, peak_dbfs,
           out_prm.resolved_name[0] ? out_prm.resolved_name : cfg->audio_out,
           out_prm.channels, cfg->audio_out_channel, total_out_frames, out_prm.srate);

    free(in_buf);
    free(in_mono);
    free(tone_mono);
    free(out_buf);
    audio_stream_close(in_st);
    audio_stream_close(out_st);

    return (total_in_frames == in_frames * (size_t)iterations &&
            total_out_frames == out_frames * (size_t)iterations) ? 0 : -1;
}
