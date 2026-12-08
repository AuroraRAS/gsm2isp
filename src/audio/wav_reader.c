#define _POSIX_C_SOURCE 200809L

#include "audio/wav_reader.h"
#include "common/strutil.h"

#include <limits.h>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

enum {
    WAV_FMT_PCM = 1,
    WAV_FMT_IEEE_FLOAT = 3,
    WAV_FMT_EXTENSIBLE = 0xFFFE
};

enum {
    WAV_SRC_BUF_CAP = 2048,
    WAV_RAW_CHUNK_FRAMES = 256
};

struct wav_reader {
    FILE *fp;
    struct wav_info info;
    uint16_t block_align;
    uint32_t dst_srate;
    uint64_t data_offset;
    uint64_t data_bytes;
    uint64_t frame_cursor;

    uint8_t *raw_buf;
    size_t raw_buf_frames;

    /* Resampler state */
    double step;
    double cutoff;
    size_t half_taps;
    float src_buf[WAV_SRC_BUF_CAP];
    size_t src_len;
    double src_pos;
};

static uint16_t read_le16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t read_le32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t read_le64(const uint8_t *p)
{
    return (uint64_t)read_le32(p) | ((uint64_t)read_le32(p + 4) << 32);
}

static bool join_path(const char *dir, const char *rel, char *out, size_t out_sz)
{
    int n = snprintf(out, out_sz, "%s/%s", dir, rel);
    return n > 0 && (size_t)n < out_sz;
}

int wav_resolve_path(const char *rel_path, char *out, size_t out_sz)
{
    if (!rel_path || !*rel_path || !out || out_sz == 0)
        return -1;

    if (access(rel_path, R_OK) == 0)
        return gsm_strlcpy(out, rel_path, out_sz) < out_sz ? 0 : -1;

    if (rel_path[0] == '/')
        return -1;

    char exe_path[PATH_MAX];
    ssize_t len = readlink("/proc/self/exe", exe_path, sizeof(exe_path) - 1);
    if (len <= 0)
        return -1;
    exe_path[len] = '\0';

    char *slash = strrchr(exe_path, '/');
    if (!slash)
        return -1;
    *slash = '\0';

    const char *exe_dir = exe_path[0] ? exe_path : "/";
    if (join_path(exe_dir, rel_path, out, out_sz) && access(out, R_OK) == 0)
        return 0;

    char *parent_slash = strrchr(exe_path, '/');
    if (parent_slash) {
        *parent_slash = '\0';
        const char *parent_dir = exe_path[0] ? exe_path : "/";
        if (join_path(parent_dir, rel_path, out, out_sz) && access(out, R_OK) == 0)
            return 0;
    }

    return -1;
}

static int parse_fmt_chunk(const uint8_t *fmt, uint32_t size,
                           struct wav_info *info, uint16_t *block_align)
{
    static const uint8_t guid_tail[14] = {
        0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x80,
        0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71
    };

    if (size < 16)
        return -1;

    uint16_t tag = read_le16(fmt);
    uint16_t ch = read_le16(fmt + 2);
    uint32_t srate = read_le32(fmt + 4);
    uint16_t align = read_le16(fmt + 12);
    uint16_t bps = read_le16(fmt + 14);

    if (tag == WAV_FMT_EXTENSIBLE) {
        if (size < 40)
            return -1;
        if (memcmp(fmt + 26, guid_tail, sizeof(guid_tail)) != 0)
            return -1;
        tag = read_le16(fmt + 24);
    }

    bool ok_fmt = false;
    if (tag == WAV_FMT_PCM && (bps == 8 || bps == 16 || bps == 24 || bps == 32))
        ok_fmt = true;
    else if (tag == WAV_FMT_IEEE_FLOAT && (bps == 32 || bps == 64))
        ok_fmt = true;

    if (!ok_fmt)
        return -1;
    if (ch < 1 || ch > 16 || srate < 1000 || srate > 384000)
        return -1;

    uint16_t expected_align = (uint16_t)(ch * (bps / 8));
    if (align != expected_align)
        return -1;

    info->format_tag = tag;
    info->channels = ch;
    info->srate = srate;
    info->bits_per_sample = bps;
    *block_align = align;
    return 0;
}

static double decode_sample(const uint8_t *p, uint16_t tag, uint16_t bps)
{
    if (tag == WAV_FMT_PCM) {
        switch (bps) {
        case 8:
            return ((double)p[0] - 128.0) / 128.0;
        case 16: {
            int16_t v = (int16_t)read_le16(p);
            return (double)v / 32768.0;
        }
        case 24: {
            uint32_t u = (uint32_t)p[0] |
                         ((uint32_t)p[1] << 8) |
                         ((uint32_t)p[2] << 16);
            if (u & 0x800000U)
                u |= 0xFF000000U;
            int32_t v = (int32_t)u;
            return (double)v / 8388608.0;
        }
        case 32: {
            int32_t v = (int32_t)read_le32(p);
            return (double)v / 2147483648.0;
        }
        default:
            return 0.0;
        }
    }

    if (tag == WAV_FMT_IEEE_FLOAT) {
        if (bps == 32) {
            uint32_t u = read_le32(p);
            float f = 0.0f;
            memcpy(&f, &u, sizeof(f));
            return isfinite(f) ? (double)f : 0.0;
        }
        if (bps == 64) {
            uint64_t u = read_le64(p);
            double d = 0.0;
            memcpy(&d, &u, sizeof(d));
            return isfinite(d) ? d : 0.0;
        }
    }

    return 0.0;
}

static int decode_frames(struct wav_reader *wr, float *out, size_t frames)
{
    size_t done = 0;
    uint16_t bps_bytes = (uint16_t)(wr->info.bits_per_sample / 8);

    while (done < frames) {
        if (wr->frame_cursor >= wr->info.total_frames) {
            if (fseeko(wr->fp, (off_t)wr->data_offset, SEEK_SET) != 0)
                return -1;
            wr->frame_cursor = 0;
        }

        uint64_t avail = wr->info.total_frames - wr->frame_cursor;
        size_t chunk = frames - done;
        if (chunk > wr->raw_buf_frames)
            chunk = wr->raw_buf_frames;
        if ((uint64_t)chunk > avail)
            chunk = (size_t)avail;

        size_t nread = fread(wr->raw_buf, wr->block_align, chunk, wr->fp);
        if (nread != chunk)
            return -1;

        wr->frame_cursor += nread;
        for (size_t i = 0; i < nread; ++i) {
            const uint8_t *frame_p = wr->raw_buf + i * wr->block_align;
            double sum = 0.0;
            for (uint16_t c = 0; c < wr->info.channels; ++c) {
                sum += decode_sample(frame_p + c * bps_bytes,
                                     wr->info.format_tag,
                                     wr->info.bits_per_sample);
            }
            out[done + i] = (float)(sum / (double)wr->info.channels);
        }
        done += nread;
    }

    return 0;
}

static int16_t clamp_s16(double v)
{
    double scaled = v * 32768.0;
    if (scaled >= 32767.0)
        return 32767;
    if (scaled <= -32768.0)
        return -32768;
    return (int16_t)llround(scaled);
}

int wav_reader_open(const char *path, uint32_t dst_srate, struct wav_reader **out)
{
    if (!path || !*path || !out)
        return -1;
    *out = NULL;

    FILE *fp = fopen(path, "rb");
    if (!fp)
        return -1;

    if (fseeko(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return -1;
    }
    off_t file_end = ftello(fp);
    if (file_end < 44 || fseeko(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        return -1;
    }
    uint64_t file_size = (uint64_t)file_end;

    uint8_t hdr[12];
    if (fread(hdr, 1, sizeof(hdr), fp) != sizeof(hdr) ||
        memcmp(hdr, "RIFF", 4) != 0 ||
        memcmp(hdr + 8, "WAVE", 4) != 0) {
        fclose(fp);
        return -1;
    }

    struct wav_info info = {0};
    uint16_t block_align = 0;
    bool have_fmt = false;
    bool have_data = false;
    uint64_t data_offset = 0;
    uint64_t data_bytes = 0;

    uint64_t pos = 12;
    while (pos + 8 <= file_size) {
        uint8_t chdr[8];
        if (fseeko(fp, (off_t)pos, SEEK_SET) != 0 ||
            fread(chdr, 1, sizeof(chdr), fp) != sizeof(chdr)) {
            fclose(fp);
            return -1;
        }
        uint32_t csize = read_le32(chdr + 4);
        uint64_t payload_pos = pos + 8;
        if (payload_pos > file_size)
            break;

        if (memcmp(chdr, "fmt ", 4) == 0) {
            if (csize < 16 || csize > 4096 || payload_pos + csize > file_size) {
                fclose(fp);
                return -1;
            }
            uint8_t *fmt_buf = malloc(csize);
            if (!fmt_buf) {
                fclose(fp);
                return -1;
            }
            bool ok = fread(fmt_buf, 1, csize, fp) == csize &&
                      parse_fmt_chunk(fmt_buf, csize, &info, &block_align) == 0;
            free(fmt_buf);
            if (!ok) {
                fclose(fp);
                return -1;
            }
            have_fmt = true;
        } else if (memcmp(chdr, "data", 4) == 0) {
            uint64_t avail = file_size - payload_pos;
            data_offset = payload_pos;
            data_bytes = (uint64_t)csize < avail ? (uint64_t)csize : avail;
            have_data = true;
        }

        if (have_fmt && have_data)
            break;

        uint64_t padded = (uint64_t)csize + ((uint64_t)csize & 1ULL);
        if (padded > file_size - payload_pos)
            break;
        pos = payload_pos + padded;
    }

    if (!have_fmt || !have_data || block_align == 0) {
        fclose(fp);
        return -1;
    }

    info.total_frames = data_bytes / block_align;
    if (info.total_frames == 0) {
        fclose(fp);
        return -1;
    }

    struct wav_reader *wr = calloc(1, sizeof(*wr));
    if (!wr) {
        fclose(fp);
        return -1;
    }

    wr->fp = fp;
    wr->info = info;
    wr->block_align = block_align;
    wr->dst_srate = dst_srate ? dst_srate : info.srate;
    wr->data_offset = data_offset;
    wr->data_bytes = info.total_frames * block_align;
    wr->raw_buf_frames = WAV_RAW_CHUNK_FRAMES;
    wr->raw_buf = malloc(wr->raw_buf_frames * block_align);
    if (!wr->raw_buf) {
        wav_reader_close(wr);
        return -1;
    }

    wr->step = (double)wr->info.srate / (double)wr->dst_srate;
    if (wr->info.srate == wr->dst_srate) {
        wr->half_taps = 0;
        wr->cutoff = 0.5;
    } else {
        double scale = (wr->step > 1.0) ? wr->step : 1.0;
        size_t taps = (size_t)ceil(8.0 * scale);
        if (taps < 8)
            taps = 8;
        if (taps > 64)
            taps = 64;
        wr->half_taps = taps;
        wr->cutoff = (wr->dst_srate < wr->info.srate)
            ? (0.45 * (double)wr->dst_srate / (double)wr->info.srate)
            : 0.45;
    }

    if (wav_reader_rewind(wr) != 0) {
        wav_reader_close(wr);
        return -1;
    }

    *out = wr;
    return 0;
}

void wav_reader_get_info(const struct wav_reader *wr, struct wav_info *out)
{
    if (!wr || !out)
        return;
    *out = wr->info;
}

int wav_reader_rewind(struct wav_reader *wr)
{
    if (!wr || !wr->fp)
        return -1;
    if (fseeko(wr->fp, (off_t)wr->data_offset, SEEK_SET) != 0)
        return -1;
    wr->frame_cursor = 0;
    if (wr->half_taps > 0)
        memset(wr->src_buf, 0, wr->half_taps * sizeof(wr->src_buf[0]));
    wr->src_len = wr->half_taps;
    wr->src_pos = (double)wr->half_taps;
    return 0;
}

int wav_reader_read_s16(struct wav_reader *wr, int16_t *out, size_t frames)
{
    if (!wr || (!out && frames > 0))
        return -1;
    if (frames == 0)
        return 0;

    if (wr->half_taps == 0) {
        size_t offset = 0;
        while (offset < frames) {
            size_t n = frames - offset;
            if (n > WAV_SRC_BUF_CAP)
                n = WAV_SRC_BUF_CAP;
            if (decode_frames(wr, wr->src_buf, n) != 0) {
                memset(out + offset, 0, (frames - offset) * sizeof(int16_t));
                return -1;
            }
            for (size_t i = 0; i < n; ++i)
                out[offset + i] = clamp_s16((double)wr->src_buf[i]);
            offset += n;
        }
        return 0;
    }

    for (size_t i = 0; i < frames; ++i) {
        size_t center = (size_t)floor(wr->src_pos);
        if (center + wr->half_taps >= wr->src_len) {
            size_t keep_from = (center > wr->half_taps) ? (center - wr->half_taps) : 0;
            if (keep_from >= wr->src_len) {
                size_t skip = keep_from - wr->src_len;
                while (skip > 0) {
                    size_t chunk = skip > WAV_SRC_BUF_CAP ? WAV_SRC_BUF_CAP : skip;
                    if (decode_frames(wr, wr->src_buf, chunk) != 0) {
                        memset(out + i, 0, (frames - i) * sizeof(int16_t));
                        return -1;
                    }
                    skip -= chunk;
                }
                wr->src_len = 0;
            } else {
                size_t remain = wr->src_len - keep_from;
                if (keep_from > 0 && remain > 0)
                    memmove(wr->src_buf, wr->src_buf + keep_from, remain * sizeof(float));
                wr->src_len = remain;
            }
            wr->src_pos -= (double)keep_from;
            center = (size_t)floor(wr->src_pos);

            size_t need = WAV_SRC_BUF_CAP - wr->src_len;
            if (need > 0) {
                if (decode_frames(wr, wr->src_buf + wr->src_len, need) != 0) {
                    memset(out + i, 0, (frames - i) * sizeof(int16_t));
                    return -1;
                }
                wr->src_len += need;
            }
        }

        double acc = 0.0;
        double wsum = 0.0;
        size_t k_start = center - wr->half_taps + 1;
        size_t k_end = center + wr->half_taps;
        for (size_t k = k_start; k <= k_end; ++k) {
            double dx = wr->src_pos - (double)k;
            double win = 0.5 * (1.0 + cos(M_PI * dx / (double)wr->half_taps));
            double arg = 2.0 * M_PI * wr->cutoff * dx;
            double sinc = (fabs(arg) < 1e-8) ? 1.0 : (sin(arg) / arg);
            double w = win * sinc;
            acc += (double)wr->src_buf[k] * w;
            wsum += w;
        }

        double sample = (wsum > 1e-12) ? (acc / wsum) : 0.0;
        out[i] = clamp_s16(sample);
        wr->src_pos += wr->step;
    }

    return 0;
}

void wav_reader_close(struct wav_reader *wr)
{
    if (!wr)
        return;
    if (wr->fp)
        fclose(wr->fp);
    free(wr->raw_buf);
    free(wr);
}
