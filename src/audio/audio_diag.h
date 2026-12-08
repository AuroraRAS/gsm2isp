#ifndef GSM2SIP_AUDIO_DIAG_H
#define GSM2SIP_AUDIO_DIAG_H

#include "common/config.h"

#include <stddef.h>
#include <stdint.h>

/**
 * Compute RMS level in dBFS for `count` 16-bit signed samples.
 * Returns -96.0 for silence or empty buffer.
 */
double audio_calc_rms_dbfs_s16(const int16_t *samples, size_t count);

/**
 * List available PulseAudio/PipeWire and ALSA audio devices to stdout.
 */
int audio_list_devices(void);

/**
 * Run a self-test on the configured audio_in / audio_out devices and channels.
 */
int audio_run_self_test(const struct gsm2sip_config *cfg);

#endif /* GSM2SIP_AUDIO_DIAG_H */
