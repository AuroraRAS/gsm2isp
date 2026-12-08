#include "audio/audio_dev.h"
#include "audio/wav_reader.h"
#include "common/config.h"
#include "common/strutil.h"

#undef NDEBUG
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static void test_number_normalization(void)
{
    char out[64];

    assert(gsm_normalize_number("+1 (555) 123-4567", out, sizeof(out)) == 0);
    assert(strcmp(out, "+15551234567") == 0);

    assert(gsm_normalize_number("  10086  ", out, sizeof(out)) == 0);
    assert(strcmp(out, "10086") == 0);

    assert(gsm_normalize_number("*#06#", out, sizeof(out)) == 0);
    assert(strcmp(out, "*#06#") == 0);

    assert(gsm_normalize_number("alice", out, sizeof(out)) != 0);
    assert(gsm_normalize_number("123+45", out, sizeof(out)) != 0);
    assert(out[0] == '\0');
    assert(gsm_normalize_number("12345678", out, 4) != 0);
    assert(out[0] == '\0');
    assert(gsm_normalize_number("", out, sizeof(out)) != 0);
}

static void test_uri_extraction(void)
{
    char out[64];

    assert(gsm_extract_uri_number("sip:+15551234567@192.168.1.10:5060;transport=udp",
                                  "gsm2sip", out, sizeof(out)) == 0);
    assert(strcmp(out, "+15551234567") == 0);

    assert(gsm_extract_uri_number("\"Caller\" <sip:10086@example.com>;tag=1",
                                  "gsm2sip", out, sizeof(out)) == 0);
    assert(strcmp(out, "10086") == 0);

    assert(gsm_extract_uri_number("tel:+86-138-0013-8000",
                                  "gsm2sip", out, sizeof(out)) == 0);
    assert(strcmp(out, "+8613800138000") == 0);

    /* Addressing local gateway user itself returns -1 */
    assert(gsm_extract_uri_number("sip:gsm2sip@localhost",
                                  "gsm2sip", out, sizeof(out)) != 0);
    assert(gsm_extract_uri_number("sip:1001@localhost",
                                  "1001", out, sizeof(out)) != 0);
    assert(gsm_extract_uri_number("sip:192.168.1.10",
                                  "gsm2sip", out, sizeof(out)) != 0);
}

static void test_sms_body_target(void)
{
    char num[64];
    const char *txt = NULL;

    assert(gsm_parse_sms_body_target("@+15551234567 Hello there", num, sizeof(num), &txt) == 0);
    assert(strcmp(num, "+15551234567") == 0);
    assert(strcmp(txt, "Hello there") == 0);

    assert(gsm_parse_sms_body_target("to:10086\nCheck balance", num, sizeof(num), &txt) == 0);
    assert(strcmp(num, "10086") == 0);
    assert(strcmp(txt, "Check balance") == 0);

    assert(gsm_parse_sms_body_target("+447700900123: Test msg", num, sizeof(num), &txt) == 0);
    assert(strcmp(num, "+447700900123") == 0);
    assert(strcmp(txt, "Test msg") == 0);

    assert(gsm_parse_sms_body_target("plain text without recipient", num, sizeof(num), &txt) != 0);
    assert(gsm_parse_sms_body_target("@+15551234567   ", num, sizeof(num), &txt) != 0);
}

static void test_ucs2_roundtrip(void)
{
    const char *samples[] = {
        "Hello, GSM!",
        "Hello from SIP! 你好世界",
        "Emoji 😀 test"
    };

    for (size_t i = 0; i < sizeof(samples) / sizeof(samples[0]); ++i) {
        char hex[512];
        char back[256];
        assert(gsm_utf8_to_ucs2_hex(samples[i], hex, sizeof(hex)) == 0);
        assert(gsm_ucs2_hex_to_utf8(hex, back, sizeof(back)) == 0);
        assert(strcmp(samples[i], back) == 0);
    }

    assert(gsm_is_ascii_gsm("Hello 123") == true);
    assert(gsm_is_ascii_gsm("你好") == false);
    char back[16];
    assert(gsm_ucs2_hex_to_utf8("D8000041", back, sizeof(back)) != 0);
    assert(gsm_ucs2_hex_to_utf8("DC00", back, sizeof(back)) != 0);
    assert(gsm_ucs2_hex_to_utf8("004100000042", back, sizeof(back)) != 0);
}

static void test_audio_channel_routing(void)
{
    /* Stereo interleaved: (L=100, R=-300), (L=200, R=400) */
    const int16_t stereo_in[4] = { 100, -300, 200, 400 };
    int16_t mono[2] = {0};

    audio_extract_channel_s16(stereo_in, 2, 2, 0, mono);
    assert(mono[0] == 100 && mono[1] == 200);

    audio_extract_channel_s16(stereo_in, 2, 2, 1, mono);
    assert(mono[0] == -300 && mono[1] == 400);

    audio_extract_channel_s16(stereo_in, 2, 2, -1, mono);
    assert(mono[0] == -100 && mono[1] == 300);

    /* Insert mono into stereo left/right/all */
    const int16_t src[2] = { 1234, -5678 };
    int16_t out[4];

    audio_insert_channel_s16(src, 2, 2, 0, out);
    assert(out[0] == 1234 && out[1] == 0 && out[2] == -5678 && out[3] == 0);

    audio_insert_channel_s16(src, 2, 2, 1, out);
    assert(out[0] == 0 && out[1] == 1234 && out[2] == 0 && out[3] == -5678);

    audio_insert_channel_s16(src, 2, 2, -1, out);
    assert(out[0] == 1234 && out[1] == 1234 && out[2] == -5678 && out[3] == -5678);

    /* RMS dBFS sanity */
    int16_t silence[10] = {0};
    assert(audio_calc_rms_dbfs_s16(silence, 10) <= -95.0);

    int16_t full[4] = { 32767, -32767, 32767, -32767 };
    double db = audio_calc_rms_dbfs_s16(full, 4);
    assert(fabs(db) < 0.1);
}

static void test_config_parsing(void)
{
    int ch = -99;
    assert(config_parse_channel("all", &ch) == 0 && ch == -1);
    assert(config_parse_channel("mix", &ch) == 0 && ch == -1);
    assert(config_parse_channel("left", &ch) == 0 && ch == 0);
    assert(config_parse_channel("right", &ch) == 0 && ch == 1);
    assert(config_parse_channel("3", &ch) == 0 && ch == 3);
    assert(config_parse_channel("bogus", &ch) != 0);

    /* Write temporary config file and verify CLI overrides it */
    char tmp_path[] = "/tmp/gsm2sip_test_XXXXXX";
    int fd = mkstemp(tmp_path);
    assert(fd >= 0);
    FILE *fp = fdopen(fd, "w");
    assert(fp != NULL);
    fprintf(fp,
            "[modem]\n"
            "modem_backend = mm\n"
            "modem_id = 0\n"
            "serial_port = /dev/ttyUSB9\n"
            "[audio]\n"
            "audio_in = \"ClearChat Pro USB\" # a \"quoted\" comment\n"
            "audio_out_channel = right\n"
            "[sip]\n"
            "sip_listen = [::]:5070\n"
            "sip_account = phone\n"
            "sip_account_password = \"test#password\"\n"
            "sip_from_host = gateway.example.net\n"
            "wait_caller_id = false\n"
            "wait_caller_id_timeout = 2500\n"
            "sip_peer = sip:user@10.0.0.2\n");
    fclose(fp);

    struct gsm2sip_config cfg;
    config_init_defaults(&cfg);
    assert(strcmp(cfg.sip_listen, "[::]:5060") == 0);
    assert(cfg.wait_caller_id == true);
    assert(cfg.wait_caller_id_timeout == 5000);

    char *argv[] = {
        "gsm2sip",
        "--config", tmp_path,
        "--sip-account", "desk",
        "--sip-from-host", "cellular.example.net",
        "--wait-caller-id",
        "--wait-caller-id-timeout", "1500",
        "--audio-out-channel", "left",
        "--modem-backend", "auto"
    };
    int rc = config_parse_args(&cfg, (int)(sizeof(argv) / sizeof(argv[0])), argv);
    unlink(tmp_path);

    assert(rc == 0);
    assert(cfg.modem_backend == MODEM_BACKEND_AUTO);
    assert(strcmp(cfg.serial_port, "/dev/ttyUSB9") == 0);
    assert(strcmp(cfg.audio_in, "ClearChat Pro USB") == 0);
    assert(cfg.audio_out_channel == 0);
    assert(strcmp(cfg.sip_listen, "[::]:5070") == 0);
    assert(strcmp(cfg.sip_peer, "sip:user@10.0.0.2") == 0);
    assert(strcmp(cfg.sip_account, "desk") == 0);
    assert(strcmp(cfg.sip_account_password, "test#password") == 0);
    assert(strcmp(cfg.sip_from_host, "cellular.example.net") == 0);
    assert(cfg.wait_caller_id == true);
    assert(cfg.wait_caller_id_timeout == 1500);

    config_init_defaults(&cfg);
    char *no_wait[] = {"gsm2sip", "--no-wait-caller-id"};
    assert(config_parse_args(&cfg, 2, no_wait) == 0);
    assert(cfg.wait_caller_id == false);

    config_init_defaults(&cfg);
    char *invalid_wait_timeout[] = {"gsm2sip", "--wait-caller-id-timeout", "-1"};
    assert(config_parse_args(&cfg, 3, invalid_wait_timeout) == -1);

    config_init_defaults(&cfg);
    char *invalid_baud[] = {"gsm2sip", "--serial-baud", "115200typo"};
    assert(config_parse_args(&cfg, 3, invalid_baud) == -1);
    char *overflow_rate[] = {"gsm2sip", "--audio-srate", "4294967297"};
    assert(config_parse_args(&cfg, 3, overflow_rate) == -1);
    char *negative_regint[] = {"gsm2sip", "--sip-regint", "-1"};
    assert(config_parse_args(&cfg, 3, negative_regint) == -1);
    char *missing_password[] = {"gsm2sip", "--sip-account", "desk"};
    assert(config_parse_args(&cfg, 3, missing_password) == -1);
    config_init_defaults(&cfg);
    char *invalid_host[] = {"gsm2sip", "--sip-from-host", "sip:user@example.net"};
    assert(config_parse_args(&cfg, 3, invalid_host) == -1);
}

static void test_ipv6_from_host(void)
{
    struct gsm2sip_config cfg;
    config_init_defaults(&cfg);
    char *bare_host[] = {"gsm2sip", "--sip-from-host", "::1"};
    assert(config_parse_args(&cfg, 3, bare_host) == 0);
    assert(strcmp(cfg.sip_from_host, "[::1]") == 0);

    char *bracketed_host[] = {"gsm2sip", "--sip-from-host", "[2001:db8::1]"};
    assert(config_parse_args(&cfg, 3, bracketed_host) == 0);
    assert(strcmp(cfg.sip_from_host, "[2001:db8::1]") == 0);

    char *host_with_port[] = {"gsm2sip", "--sip-from-host", "[::1]:5060"};
    assert(config_parse_args(&cfg, 3, host_with_port) == -1);
    char *invalid_ipv6[] = {"gsm2sip", "--sip-from-host", "[2001:db8::xyz]"};
    assert(config_parse_args(&cfg, 3, invalid_ipv6) == -1);

    char out[254];
    assert(config_parse_from_host("864215041234567", out, sizeof(out)) == 0);
    assert(strcmp(out, "864215041234567") == 0);
    assert(config_parse_from_host("dummy", out, sizeof(out)) == 0);
    assert(strcmp(out, "dummy") == 0);
    assert(config_parse_from_host("", out, sizeof(out)) == 0);
    assert(strcmp(out, "") == 0);
    assert(config_parse_from_host("192.0.2.10", out, sizeof(out)) == 0);
    assert(strcmp(out, "192.0.2.10") == 0);
    assert(config_parse_from_host("::1", out, sizeof(out)) == 0);
    assert(strcmp(out, "[::1]") == 0);
    assert(config_parse_from_host("bad host!", out, sizeof(out)) != 0);
}

static void write_le16_test(FILE *fp, uint16_t v)
{
    uint8_t b[2] = { (uint8_t)(v & 0xFF), (uint8_t)((v >> 8) & 0xFF) };
    assert(fwrite(b, 1, sizeof(b), fp) == sizeof(b));
}

static void write_le32_test(FILE *fp, uint32_t v)
{
    uint8_t b[4] = {
        (uint8_t)(v & 0xFF),
        (uint8_t)((v >> 8) & 0xFF),
        (uint8_t)((v >> 16) & 0xFF),
        (uint8_t)((v >> 24) & 0xFF)
    };
    assert(fwrite(b, 1, sizeof(b), fp) == sizeof(b));
}

static void test_wav_reader(void)
{
    char resolved[1024];
    assert(wav_resolve_path("tests/voice.wav", resolved, sizeof(resolved)) == 0);

    struct wav_reader *wr = NULL;
    assert(wav_reader_open(resolved, 8000, &wr) == 0);

    struct wav_info info = {0};
    wav_reader_get_info(wr, &info);
    assert(info.srate == 22050);
    assert(info.channels == 1);
    assert(info.bits_per_sample == 32);
    assert(info.format_tag == 3);
    assert(info.total_frames == 4917048);

    int16_t *voice_samples = calloc(24000, sizeof(int16_t));
    assert(voice_samples != NULL);
    assert(wav_reader_read_s16(wr, voice_samples, 24000) == 0);

    double lead_dbfs = audio_calc_rms_dbfs_s16(voice_samples, 4000);
    double speech_dbfs = audio_calc_rms_dbfs_s16(voice_samples + 16000, 8000);
    assert(lead_dbfs <= -70.0);
    assert(speech_dbfs > -25.0);

    /* Rewind must reproduce identical samples */
    int16_t *voice_again = calloc(24000, sizeof(int16_t));
    assert(voice_again != NULL);
    assert(wav_reader_rewind(wr) == 0);
    assert(wav_reader_read_s16(wr, voice_again, 24000) == 0);
    assert(memcmp(voice_samples, voice_again, 24000 * sizeof(int16_t)) == 0);

    free(voice_samples);
    free(voice_again);
    wav_reader_close(wr);

    /* Synthetic stereo 16-bit PCM @ 16000 Hz -> 8000 Hz, looped 3x */
    char pcm_path[] = "/tmp/gsm2sip_wav_pcm_XXXXXX";
    int pcm_fd = mkstemp(pcm_path);
    assert(pcm_fd >= 0);
    FILE *fp = fdopen(pcm_fd, "wb");
    assert(fp != NULL);
    const uint32_t pcm_frames = 1600; /* 100 ms */
    const uint32_t pcm_data_bytes = pcm_frames * 4;
    assert(fwrite("RIFF", 1, 4, fp) == 4);
    write_le32_test(fp, 36 + pcm_data_bytes);
    assert(fwrite("WAVEfmt ", 1, 8, fp) == 8);
    write_le32_test(fp, 16);
    write_le16_test(fp, 1); /* PCM */
    write_le16_test(fp, 2); /* stereo */
    write_le32_test(fp, 16000);
    write_le32_test(fp, 16000 * 4);
    write_le16_test(fp, 4);
    write_le16_test(fp, 16);
    assert(fwrite("data", 1, 4, fp) == 4);
    write_le32_test(fp, pcm_data_bytes);
    for (uint32_t i = 0; i < pcm_frames; ++i) {
        int16_t s = (int16_t)llround(16000.0 * sin(2.0 * M_PI * 500.0 * (double)i / 16000.0));
        if (i == 0)
            s = INT16_MIN;
        else if (i == 1)
            s = INT16_MAX;
        write_le16_test(fp, (uint16_t)s);
        write_le16_test(fp, (uint16_t)s);
    }
    fclose(fp);

    assert(wav_reader_open(pcm_path, 16000, &wr) == 0);
    int16_t limits[2];
    assert(wav_reader_read_s16(wr, limits, 2) == 0);
    assert(limits[0] == INT16_MIN && limits[1] == INT16_MAX);
    wav_reader_close(wr);

    assert(wav_reader_open(pcm_path, 8000, &wr) == 0);
    wav_reader_get_info(wr, &info);
    assert(info.srate == 16000 && info.channels == 2 &&
           info.bits_per_sample == 16 && info.total_frames == pcm_frames);
    int16_t pcm_out[2400]; /* 300 ms @ 8 kHz = 3x file length */
    assert(wav_reader_read_s16(wr, pcm_out, 2400) == 0);
    double pcm_db = audio_calc_rms_dbfs_s16(pcm_out + 100, 2200);
    assert(pcm_db > -12.0 && pcm_db < -7.0);
    wav_reader_close(wr);
    unlink(pcm_path);

    /* Synthetic 32-bit IEEE float mono @ 22050 Hz with a fact chunk -> 8000 & 48000 Hz */
    char flt_path[] = "/tmp/gsm2sip_wav_flt_XXXXXX";
    int flt_fd = mkstemp(flt_path);
    assert(flt_fd >= 0);
    fp = fdopen(flt_fd, "wb");
    assert(fp != NULL);
    const uint32_t flt_frames = 2205; /* 100 ms */
    const uint32_t flt_data_bytes = flt_frames * 4;
    assert(fwrite("RIFF", 1, 4, fp) == 4);
    write_le32_test(fp, 4 + 24 + 12 + 8 + flt_data_bytes);
    assert(fwrite("WAVEfmt ", 1, 8, fp) == 8);
    write_le32_test(fp, 16);
    write_le16_test(fp, 3); /* IEEE float */
    write_le16_test(fp, 1);
    write_le32_test(fp, 22050);
    write_le32_test(fp, 22050 * 4);
    write_le16_test(fp, 4);
    write_le16_test(fp, 32);
    assert(fwrite("fact", 1, 4, fp) == 4);
    write_le32_test(fp, 4);
    write_le32_test(fp, flt_frames);
    assert(fwrite("data", 1, 4, fp) == 4);
    write_le32_test(fp, flt_data_bytes);
    for (uint32_t i = 0; i < flt_frames; ++i) {
        float f = 0.5f * sinf(2.0f * (float)M_PI * 440.0f * (float)i / 22050.0f);
        uint32_t u = 0;
        memcpy(&u, &f, sizeof(u));
        write_le32_test(fp, u);
    }
    fclose(fp);

    assert(wav_reader_open(flt_path, 8000, &wr) == 0);
    int16_t flt_8k[800];
    assert(wav_reader_read_s16(wr, flt_8k, 800) == 0);
    double flt_8k_db = audio_calc_rms_dbfs_s16(flt_8k + 80, 640);
    assert(flt_8k_db > -12.0 && flt_8k_db < -7.0);
    wav_reader_close(wr);

    assert(wav_reader_open(flt_path, 48000, &wr) == 0);
    int16_t flt_48k[4800];
    assert(wav_reader_read_s16(wr, flt_48k, 4800) == 0);
    double flt_48k_db = audio_calc_rms_dbfs_s16(flt_48k + 480, 3840);
    assert(flt_48k_db > -12.0 && flt_48k_db < -7.0);
    wav_reader_close(wr);
    unlink(flt_path);

    /* Invalid / truncated WAV must fail */
    char bad_path[] = "/tmp/gsm2sip_wav_bad_XXXXXX";
    int bad_fd = mkstemp(bad_path);
    assert(bad_fd >= 0);
    fp = fdopen(bad_fd, "wb");
    assert(fp != NULL);
    assert(fwrite("NOTAWAV", 1, 7, fp) == 7);
    fclose(fp);
    assert(wav_reader_open(bad_path, 8000, &wr) != 0);
    assert(wr == NULL);
    unlink(bad_path);
}

int main(void)
{
    test_number_normalization();
    test_uri_extraction();
    test_sms_body_target();
    test_ucs2_roundtrip();
    test_audio_channel_routing();
    test_config_parsing();
    test_ipv6_from_host();
    test_wav_reader();
    printf("All gsm2sip C unit tests passed!\n");
    return 0;
}
