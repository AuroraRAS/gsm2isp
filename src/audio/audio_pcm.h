#ifndef GSM2SIP_AUDIO_PCM_H
#define GSM2SIP_AUDIO_PCM_H

#include <stddef.h>
#include <stdint.h>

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

#endif /* GSM2SIP_AUDIO_PCM_H */
