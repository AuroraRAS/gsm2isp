#include "common/build_config.h"
#include "common/config.h"
#include "common/strutil.h"
#if GSM2SIP_HAVE_AUDIO_PCM
#include "audio/audio_pcm.h"
#endif
#if GSM2SIP_HAVE_AUDIO_DIAG
#include "audio/audio_diag.h"
#endif
#if GSM2SIP_HAVE_DUMMY_VOICE
#include "audio/wav_reader.h"
#endif
#if GSM2SIP_ENABLE_MODEM_SERIAL && GSM2SIP_ENABLE_SMS
#include "modem/sms_pdu.h"
#endif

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

#if GSM2SIP_ENABLE_SMS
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

static void test_utf8_and_strbuf(void)
{
    assert(gsm_utf8_validate("", 0) == true);
    assert(gsm_utf8_validate("Hello ASCII!", 12) == true);
    const char *utf8 = "你好世界 € 😀";
    assert(gsm_utf8_validate(utf8, strlen(utf8)) == true);

    /* Reject NULL pointer, embedded NUL, overlong, surrogates, > U+10FFFF, truncated */
    assert(gsm_utf8_validate(NULL, 0) == false);
    assert(gsm_utf8_validate("a\0b", 3) == false);
    assert(gsm_utf8_validate("\xC0\xAF", 2) == false);
    assert(gsm_utf8_validate("\xE0\x80\xAF", 3) == false);
    assert(gsm_utf8_validate("\xED\xA0\x80", 3) == false);
    assert(gsm_utf8_validate("\xF4\x90\x80\x80", 4) == false);
    assert(gsm_utf8_validate("\xE4\xBD", 2) == false);
    assert(gsm_utf8_validate("\x80", 1) == false);

    assert(gsm_hex_val('0') == 0 && gsm_hex_val('9') == 9);
    assert(gsm_hex_val('a') == 10 && gsm_hex_val('F') == 15);
    assert(gsm_hex_val('g') == -1);

    char enc[4];
    assert(gsm_utf8_encode_cp('A', enc) == 1 && enc[0] == 'A');
    assert(gsm_utf8_encode_cp(0x20AC, enc) == 3);
    assert(gsm_utf8_encode_cp(0x1F600, enc) == 4);
    assert(gsm_utf8_encode_cp(0xD800, enc) == 0);
    assert(gsm_utf8_encode_cp(0x110000, enc) == 0);

    struct gsm_strbuf sb;
    gsm_strbuf_init(&sb);
    assert(!sb.failed && sb.data && strcmp(sb.data, "") == 0);
    gsm_strbuf_append(&sb, "prefix-");
    for (int i = 0; i < 20; ++i)
        gsm_strbuf_append_fmt(&sb, "%02d:", i);
    gsm_strbuf_append_c(&sb, 'Z');
    assert(!sb.failed && sb.len == strlen(sb.data));
    assert(strncmp(sb.data, "prefix-00:01:", 13) == 0);
    assert(sb.data[sb.len - 1] == 'Z');
    gsm_strbuf_free(&sb);
    assert(sb.data == NULL && sb.len == 0 && sb.cap == 0);
}
#endif

#if GSM2SIP_ENABLE_MODEM_SERIAL && GSM2SIP_ENABLE_SMS
static void test_sms_pdu_decode(void)
{
    struct sms_deliver out;

    /* Simple GSM-7 SMS-DELIVER: sender +15551234567, text "Hello" */
    assert(sms_pdu_decode_deliver(
        "00040B915155214365F700006221600021000005C8329BFD06",
        24, &out));
    assert(strcmp(out.sender, "+15551234567") == 0);
    assert(strcmp(out.text, "Hello") == 0);
    assert(out.total == 0);

    /* Multipart 16-bit ref UCS-2 SMS-DELIVER part 2/3 */
    assert(sms_pdu_decode_deliver(
        "00440B915155214365F70008622160002100000B060804123403024F60597D",
        30, &out));
    assert(strcmp(out.sender, "+15551234567") == 0);
    assert(strcmp(out.text, "你好") == 0);
    assert(out.reference_bits == 16 && out.reference == 0x1234);
    assert(out.total == 3 && out.sequence == 2);

    /* Invalid hex / truncated */
    assert(!sms_pdu_decode_deliver("ZZZZ", 2, &out));
}
#endif

#if GSM2SIP_HAVE_AUDIO_PCM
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

#if GSM2SIP_HAVE_AUDIO_DIAG
    /* RMS dBFS sanity */
    int16_t silence[10] = {0};
    assert(audio_calc_rms_dbfs_s16(silence, 10) <= -95.0);

    int16_t full[4] = { 32767, -32767, 32767, -32767 };
    double db = audio_calc_rms_dbfs_s16(full, 4);
    assert(fabs(db) < 0.1);
#endif
}
#endif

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
#if GSM2SIP_ENABLE_MODEM_MM
            "modem_backend = mm\n"
            "modem_id = 0\n"
#elif GSM2SIP_ENABLE_MODEM_SERIAL
            "modem_backend = serial\n"
#else
            "modem_backend = dummy\n"
#endif
#if GSM2SIP_ENABLE_MODEM_SERIAL
            "serial_port = /dev/ttyUSB9\n"
#endif
#if GSM2SIP_ENABLE_VOICE
            "[audio]\n"
            "audio_in = \"ClearChat Pro USB\" # a \"quoted\" comment\n"
            "audio_out_channel = right\n"
#endif
            "[sip]\n"
            "sip_listen = [::]:5070\n"
#if GSM2SIP_ENABLE_SIP_REGISTRAR
            "sip_account = phone\n"
            "sip_account_password = \"test#password\"\n"
#endif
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
#if GSM2SIP_ENABLE_MODEM_MM
    assert(cfg.modem_backend == MODEM_BACKEND_AUTO);
#elif GSM2SIP_ENABLE_MODEM_SERIAL
    assert(cfg.modem_backend == MODEM_BACKEND_SERIAL);
#else
    assert(cfg.modem_backend == MODEM_BACKEND_DUMMY);
#endif

#if GSM2SIP_HAVE_MODEM_AUTO
    const char *cli_backend = "auto";
    enum modem_backend_type expected_backend = MODEM_BACKEND_AUTO;
#elif GSM2SIP_ENABLE_MODEM_DUMMY
    const char *cli_backend = "dummy";
    enum modem_backend_type expected_backend = MODEM_BACKEND_DUMMY;
#elif GSM2SIP_ENABLE_MODEM_MM
    const char *cli_backend = "mm";
    enum modem_backend_type expected_backend = MODEM_BACKEND_MM;
#else
    const char *cli_backend = "serial";
    enum modem_backend_type expected_backend = MODEM_BACKEND_SERIAL;
#endif

    char *argv[32];
    int argc = 0;
    argv[argc++] = "gsm2sip";
    argv[argc++] = "--config";
    argv[argc++] = tmp_path;
#if GSM2SIP_ENABLE_SIP_REGISTRAR
    argv[argc++] = "--sip-account";
    argv[argc++] = "desk";
#endif
    argv[argc++] = "--sip-from-host";
    argv[argc++] = "cellular.example.net";
    argv[argc++] = "--wait-caller-id";
    argv[argc++] = "--wait-caller-id-timeout";
    argv[argc++] = "1500";
#if GSM2SIP_ENABLE_VOICE
    argv[argc++] = "--audio-out-channel";
    argv[argc++] = "left";
#endif
    argv[argc++] = "--modem-backend";
    argv[argc++] = (char *)cli_backend;

    int rc = config_parse_args(&cfg, argc, argv);
    unlink(tmp_path);

    assert(rc == 0);
    assert(cfg.modem_backend == expected_backend);
#if GSM2SIP_ENABLE_MODEM_SERIAL
    assert(strcmp(cfg.serial_port, "/dev/ttyUSB9") == 0);
#endif
#if GSM2SIP_ENABLE_VOICE
    assert(strcmp(cfg.audio_in, "ClearChat Pro USB") == 0);
    assert(cfg.audio_out_channel == 0);
#endif
    assert(strcmp(cfg.sip_listen, "[::]:5070") == 0);
    assert(strcmp(cfg.sip_peer, "sip:user@10.0.0.2") == 0);
#if GSM2SIP_ENABLE_SIP_REGISTRAR
    assert(strcmp(cfg.sip_account, "desk") == 0);
    assert(strcmp(cfg.sip_account_password, "test#password") == 0);
#endif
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

#if GSM2SIP_ENABLE_MODEM_SERIAL
    config_init_defaults(&cfg);
    char *invalid_baud[] = {"gsm2sip", "--serial-baud", "115200typo"};
    assert(config_parse_args(&cfg, 3, invalid_baud) == -1);
#endif
#if GSM2SIP_ENABLE_VOICE
    config_init_defaults(&cfg);
    char *overflow_rate[] = {"gsm2sip", "--audio-srate", "4294967297"};
    assert(config_parse_args(&cfg, 3, overflow_rate) == -1);
#endif
    config_init_defaults(&cfg);
    char *negative_regint[] = {"gsm2sip", "--sip-regint", "-1"};
    assert(config_parse_args(&cfg, 3, negative_regint) == -1);
#if GSM2SIP_ENABLE_SIP_REGISTRAR
    config_init_defaults(&cfg);
    char *missing_password[] = {"gsm2sip", "--sip-account", "desk"};
    assert(config_parse_args(&cfg, 3, missing_password) == -1);
#else
    /* Trimmed registrar must fail closed when config file specifies sip_account */
    char reg_path[] = "/tmp/gsm2sip_reg_test_XXXXXX";
    int rfd = mkstemp(reg_path);
    assert(rfd >= 0);
    FILE *rfp = fdopen(rfd, "w");
    assert(rfp != NULL);
    fprintf(rfp, "sip_account = desk\nsip_account_password = secret\n");
    fclose(rfp);
    config_init_defaults(&cfg);
    assert(config_load_file(&cfg, reg_path) == -1);
    unlink(reg_path);
#endif
#if !GSM2SIP_ENABLE_MODEM_MM
    config_init_defaults(&cfg);
    char *disabled_mm[] = {"gsm2sip", "--modem-backend", "mm"};
    assert(config_parse_args(&cfg, 3, disabled_mm) == -1);
#endif
#if !GSM2SIP_ENABLE_MODEM_DUMMY
    config_init_defaults(&cfg);
    char *disabled_dummy[] = {"gsm2sip", "--modem-backend", "dummy"};
    assert(config_parse_args(&cfg, 3, disabled_dummy) == -1);
#endif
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

#if GSM2SIP_HAVE_DUMMY_VOICE
static double test_rms_dbfs_s16(const int16_t *samples, size_t count)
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
    assert(info.srate >= 1000);
    assert(info.channels >= 1);
    assert(info.bits_per_sample >= 8);
    assert(info.format_tag == 1 || info.format_tag == 3);
    assert(info.total_frames > 0);

    int16_t *voice_samples = calloc(24000, sizeof(int16_t));
    assert(voice_samples != NULL);
    assert(wav_reader_read_s16(wr, voice_samples, 24000) == 0);

    double speech_dbfs = test_rms_dbfs_s16(voice_samples + 16000, 8000);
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
    double pcm_db = test_rms_dbfs_s16(pcm_out + 100, 2200);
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
    double flt_8k_db = test_rms_dbfs_s16(flt_8k + 80, 640);
    assert(flt_8k_db > -12.0 && flt_8k_db < -7.0);
    wav_reader_close(wr);

    assert(wav_reader_open(flt_path, 48000, &wr) == 0);
    int16_t flt_48k[4800];
    assert(wav_reader_read_s16(wr, flt_48k, 4800) == 0);
    double flt_48k_db = test_rms_dbfs_s16(flt_48k + 480, 3840);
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
#endif /* GSM2SIP_HAVE_DUMMY_VOICE */

int main(void)
{
    test_number_normalization();
    test_uri_extraction();
#if GSM2SIP_ENABLE_SMS
    test_sms_body_target();
    test_ucs2_roundtrip();
    test_utf8_and_strbuf();
#endif
#if GSM2SIP_ENABLE_MODEM_SERIAL && GSM2SIP_ENABLE_SMS
    test_sms_pdu_decode();
#endif
#if GSM2SIP_HAVE_AUDIO_PCM
    test_audio_channel_routing();
#endif
    test_config_parsing();
    test_ipv6_from_host();
#if GSM2SIP_HAVE_DUMMY_VOICE
    test_wav_reader();
#endif
    printf("All gsm2sip C unit tests passed!\n");
    return 0;
}
