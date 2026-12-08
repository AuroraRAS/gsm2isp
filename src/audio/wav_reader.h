#ifndef GSM2SIP_WAV_READER_H
#define GSM2SIP_WAV_READER_H

#include <stddef.h>
#include <stdint.h>

struct wav_reader;

struct wav_info {
    uint32_t srate;
    uint16_t channels;
    uint16_t bits_per_sample;
    uint16_t format_tag;
    uint64_t total_frames;
};

/**
 * Resolve a relative audio path against the current working directory, the
 * executable directory, or the executable's parent directory.
 * Returns 0 on success, -1 if no readable file is found.
 */
int wav_resolve_path(const char *rel_path, char *out, size_t out_sz);

/**
 * Open a RIFF WAVE file for streaming mono S16LE playback at `dst_srate`.
 * Supports PCM (8/16/24/32-bit), IEEE float (32/64-bit), and WAVE_FORMAT_EXTENSIBLE.
 * Loops seamlessly back to the start of the audio data on EOF.
 */
int wav_reader_open(const char *path, uint32_t dst_srate, struct wav_reader **out);

void wav_reader_get_info(const struct wav_reader *wr, struct wav_info *out);

/**
 * Rewind playback and resampler state to the beginning of the audio stream.
 */
int wav_reader_rewind(struct wav_reader *wr);

/**
 * Read `frames` mono 16-bit signed PCM samples resampled to `dst_srate`.
 * Returns 0 on success, -1 on I/O error (zero-filling remaining samples).
 */
int wav_reader_read_s16(struct wav_reader *wr, int16_t *out, size_t frames);

void wav_reader_close(struct wav_reader *wr);

#endif /* GSM2SIP_WAV_READER_H */
