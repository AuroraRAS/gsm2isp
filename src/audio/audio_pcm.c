#include "audio/audio_pcm.h"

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
