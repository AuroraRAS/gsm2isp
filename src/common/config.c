#include "common/config.h"
#include "common/strutil.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <getopt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#if GSM2SIP_ENABLE_VOICE
static void detect_baresip_module_path(char *out, size_t out_sz)
{
    static const char *candidates[] = {
        "/usr/lib64/baresip/modules",
        "/usr/lib/baresip/modules",
        "/usr/local/lib/baresip/modules",
        "/usr/local/lib64/baresip/modules",
        NULL
    };
    for (int i = 0; candidates[i]; ++i) {
        if (access(candidates[i], R_OK | X_OK) == 0) {
            gsm_strlcpy(out, candidates[i], out_sz);
            return;
        }
    }
    gsm_strlcpy(out, "/usr/lib64/baresip/modules", out_sz);
}
#endif

void config_init_defaults(struct gsm2sip_config *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
#if GSM2SIP_ENABLE_MODEM_MM
    cfg->modem_backend = MODEM_BACKEND_AUTO;
#elif GSM2SIP_ENABLE_MODEM_SERIAL
    cfg->modem_backend = MODEM_BACKEND_SERIAL;
#elif GSM2SIP_ENABLE_MODEM_DUMMY
    cfg->modem_backend = MODEM_BACKEND_DUMMY;
#endif
    gsm_strlcpy(cfg->modem_id, "0", sizeof(cfg->modem_id));
    cfg->modem_auto_enable = true;
    cfg->serial_baud = 115200;
    cfg->delete_forwarded_sms = false;

#if GSM2SIP_ENABLE_VOICE
#if GSM2SIP_HAVE_AUDIO_PULSE
    cfg->audio_backend = AUDIO_BACKEND_PULSE;
#elif GSM2SIP_HAVE_AUDIO_ALSA
    cfg->audio_backend = AUDIO_BACKEND_ALSA;
#elif GSM2SIP_HAVE_AUDIO_PIPEWIRE
    cfg->audio_backend = AUDIO_BACKEND_PIPEWIRE;
#endif
    gsm_strlcpy(cfg->audio_in, "default", sizeof(cfg->audio_in));
    gsm_strlcpy(cfg->audio_out, "default", sizeof(cfg->audio_out));
    cfg->audio_in_channel = -1;
    cfg->audio_out_channel = -1;
    cfg->audio_srate = 0;
#endif

    gsm_strlcpy(cfg->sip_listen, "[::]:5060", sizeof(cfg->sip_listen));
    gsm_strlcpy(cfg->sip_aor, "sip:gsm2sip@localhost", sizeof(cfg->sip_aor));
    cfg->sip_regint = 0;
    cfg->sip_catchall = true;
    cfg->sip_from_caller = -1;
    cfg->wait_caller_id = true;
    cfg->wait_caller_id_timeout = 5000;
#if GSM2SIP_ENABLE_VOICE
    gsm_strlcpy(cfg->sip_codecs, "PCMU/8000/1,PCMA/8000/1",
                sizeof(cfg->sip_codecs));
    detect_baresip_module_path(cfg->sip_module_path, sizeof(cfg->sip_module_path));
#endif
    cfg->sms_prefix_sender = true;
    cfg->early_media = false;

    cfg->action = ACTION_RUN;
    cfg->log_level = GSM_LOG_INFO;
}

int config_parse_channel(const char *str, int *ch_out)
{
    if (!str || !*str || !ch_out)
        return -1;
    if (strcasecmp(str, "all") == 0 || strcasecmp(str, "mix") == 0 ||
        strcmp(str, "-1") == 0) {
        *ch_out = -1;
        return 0;
    }
    if (strcasecmp(str, "left") == 0 || strcasecmp(str, "l") == 0) {
        *ch_out = 0;
        return 0;
    }
    if (strcasecmp(str, "right") == 0 || strcasecmp(str, "r") == 0) {
        *ch_out = 1;
        return 0;
    }
    char *end = NULL;
    long val = strtol(str, &end, 10);
    if (end == str || *end != '\0' || val < 0 || val > 31)
        return -1;
    *ch_out = (int)val;
    return 0;
}

static int parse_bool(const char *val, bool *out)
{
    if (strcasecmp(val, "1") == 0 || strcasecmp(val, "true") == 0 ||
        strcasecmp(val, "yes") == 0 || strcasecmp(val, "on") == 0) {
        *out = true;
        return 0;
    }
    if (strcasecmp(val, "0") == 0 || strcasecmp(val, "false") == 0 ||
        strcasecmp(val, "no") == 0 || strcasecmp(val, "off") == 0) {
        *out = false;
        return 0;
    }
    return -1;
}

static int parse_uint32(const char *val, uint32_t *out)
{
    if (!isdigit((unsigned char)val[0]))
        return -1;

    char *end;
    errno = 0;
    unsigned long number = strtoul(val, &end, 10);
    if (errno == ERANGE || *end || number > UINT32_MAX)
        return -1;
    *out = (uint32_t)number;
    return 0;
}

static int parse_modem_backend(const char *val, enum modem_backend_type *out)
{
    if (strcasecmp(val, "auto") == 0) {
#if GSM2SIP_HAVE_MODEM_AUTO
        *out = MODEM_BACKEND_AUTO;
        return 0;
#else
        return -2;
#endif
    }
    if (strcasecmp(val, "mm") == 0 || strcasecmp(val, "modemmanager") == 0) {
#if GSM2SIP_ENABLE_MODEM_MM
        *out = MODEM_BACKEND_MM;
        return 0;
#else
        return -2;
#endif
    }
    if (strcasecmp(val, "serial") == 0 || strcasecmp(val, "at") == 0) {
#if GSM2SIP_ENABLE_MODEM_SERIAL
        *out = MODEM_BACKEND_SERIAL;
        return 0;
#else
        return -2;
#endif
    }
    if (strcasecmp(val, "dummy") == 0) {
#if GSM2SIP_ENABLE_MODEM_DUMMY
        *out = MODEM_BACKEND_DUMMY;
        return 0;
#else
        return -2;
#endif
    }
    return -1;
}

#if GSM2SIP_ENABLE_VOICE
static int parse_audio_backend(const char *val, enum audio_backend_type *out)
{
    if (strcasecmp(val, "pulse") == 0 || strcasecmp(val, "pulseaudio") == 0) {
#if GSM2SIP_HAVE_AUDIO_PULSE
        *out = AUDIO_BACKEND_PULSE;
        return 0;
#else
        return -2;
#endif
    }
    if (strcasecmp(val, "alsa") == 0) {
#if GSM2SIP_HAVE_AUDIO_ALSA
        *out = AUDIO_BACKEND_ALSA;
        return 0;
#else
        return -2;
#endif
    }
    if (strcasecmp(val, "pipewire") == 0 || strcasecmp(val, "pw") == 0) {
#if GSM2SIP_HAVE_AUDIO_PIPEWIRE
        *out = AUDIO_BACKEND_PIPEWIRE;
        return 0;
#else
        return -2;
#endif
    }
    return -1;
}
#endif

static char *trim_ws(char *s)
{
    while (*s && isspace((unsigned char)*s))
        ++s;
    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1]))
        s[--len] = '\0';
    return s;
}

int config_parse_from_host(const char *host, char *out, size_t size)
{
    if (!host || !out || size == 0)
        return -1;
    if (strchr(host, ':')) {
        size_t len = strlen(host);
        if (host[0] == '[' && host[len - 1] == ']') {
            ++host;
            len -= 2;
        }

        char literal[INET6_ADDRSTRLEN];
        if (len >= sizeof(literal) || len + 3 > size)
            return -1;
        memcpy(literal, host, len);
        literal[len] = '\0';

        struct in6_addr address;
        if (inet_pton(AF_INET6, literal, &address) != 1)
            return -1;
        snprintf(out, size, "[%s]", literal);
        return 0;
    }

    const char *label = host;
    while (*label) {
        size_t len = strspn(label,
                            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-");
        if (!len || len > 63 || label[0] == '-' || label[len - 1] == '-' ||
            (label[len] && label[len] != '.'))
            return -1;
        label += len;
        if (*label)
            ++label;
    }
    return gsm_strlcpy(out, host, size) < size ? 0 : -1;
}

#if GSM2SIP_ENABLE_SIP_REGISTRAR
static int parse_account_ip(const char *ip, char *out, size_t size)
{
    struct in_addr address;
    struct in6_addr address6;
    if (*ip && inet_pton(AF_INET, ip, &address) != 1 &&
        inet_pton(AF_INET6, ip, &address6) != 1)
        return -1;
    return gsm_strlcpy(out, ip, size) < size ? 0 : -1;
}
#endif

static int parse_value(char *s, const char *key)
{
    if (*s == '"' || *s == '\'') {
        for (char *end = strchr(s + 1, *s); end; end = strchr(end + 1, *s)) {
            char *tail = end + 1;
            while (isspace((unsigned char)*tail))
                ++tail;
            if (!*tail || *tail == '#') {
                size_t length = (size_t)(end - s - 1);
                memmove(s, s + 1, length);
                s[length] = '\0';
                return 0;
            }
            if (*tail == '<' && strcasecmp(key, "sip_aor") == 0) {
                char *close = strchr(tail, '>');
                if (close) {
                    char *hash = strchr(close + 1, '#');
                    if (hash)
                        *hash = '\0';
                    trim_ws(s);
                    return 0;
                }
            }
        }
        return -1;
    } else {
        char *hash = strchr(s, '#');
        if (hash)
            *hash = '\0';
        trim_ws(s);
    }
    return 0;
}

static int apply_kv(struct gsm2sip_config *cfg, const char *key, const char *val,
                    int lineno)
{
    if (strcasecmp(key, "modem_backend") == 0) {
        int rc = parse_modem_backend(val, &cfg->modem_backend);
        if (rc == -2) {
            LOG_ERR("config", "line %d: modem backend '%s' is not enabled in this build",
                    lineno, val);
            return -1;
        }
        if (rc != 0)
            goto bad;
#if GSM2SIP_ENABLE_MODEM_MM
    } else if (strcasecmp(key, "modem_id") == 0 || strcasecmp(key, "modem") == 0) {
        if (gsm_strlcpy(cfg->modem_id, val, sizeof(cfg->modem_id)) >= sizeof(cfg->modem_id))
            goto bad;
    } else if (strcasecmp(key, "modem_auto_enable") == 0) {
        if (parse_bool(val, &cfg->modem_auto_enable) != 0)
            goto bad;
#endif
#if GSM2SIP_ENABLE_MODEM_SERIAL
    } else if (strcasecmp(key, "serial_port") == 0) {
        if (gsm_strlcpy(cfg->serial_port, val, sizeof(cfg->serial_port)) >= sizeof(cfg->serial_port))
            goto bad;
    } else if (strcasecmp(key, "serial_baud") == 0) {
        uint32_t baud;
        if (parse_uint32(val, &baud) || baud == 0)
            goto bad;
        cfg->serial_baud = baud;
    } else if (strcasecmp(key, "serial_init_cmd") == 0) {
        if (gsm_strlcpy(cfg->serial_init_cmd, val, sizeof(cfg->serial_init_cmd)) >= sizeof(cfg->serial_init_cmd))
            goto bad;
#endif
#if GSM2SIP_ENABLE_SMS
    } else if (strcasecmp(key, "delete_forwarded_sms") == 0) {
        if (parse_bool(val, &cfg->delete_forwarded_sms) != 0)
            goto bad;
#endif
#if GSM2SIP_ENABLE_VOICE
    } else if (strcasecmp(key, "audio_backend") == 0) {
        int rc = parse_audio_backend(val, &cfg->audio_backend);
        if (rc == -2) {
            LOG_ERR("config", "line %d: audio backend '%s' is not enabled in this build",
                    lineno, val);
            return -1;
        }
        if (rc != 0)
            goto bad;
    } else if (strcasecmp(key, "audio_in") == 0) {
        if (gsm_strlcpy(cfg->audio_in, val, sizeof(cfg->audio_in)) >= sizeof(cfg->audio_in))
            goto bad;
    } else if (strcasecmp(key, "audio_out") == 0) {
        if (gsm_strlcpy(cfg->audio_out, val, sizeof(cfg->audio_out)) >= sizeof(cfg->audio_out))
            goto bad;
    } else if (strcasecmp(key, "audio_in_channel") == 0) {
        if (config_parse_channel(val, &cfg->audio_in_channel) != 0)
            goto bad;
    } else if (strcasecmp(key, "audio_out_channel") == 0) {
        if (config_parse_channel(val, &cfg->audio_out_channel) != 0)
            goto bad;
    } else if (strcasecmp(key, "audio_srate") == 0) {
        if (parse_uint32(val, &cfg->audio_srate))
            goto bad;
#endif
    } else if (strcasecmp(key, "sip_listen") == 0) {
        if (gsm_strlcpy(cfg->sip_listen, val, sizeof(cfg->sip_listen)) >= sizeof(cfg->sip_listen))
            goto bad;
    } else if (strcasecmp(key, "sip_aor") == 0) {
        if (gsm_strlcpy(cfg->sip_aor, val, sizeof(cfg->sip_aor)) >= sizeof(cfg->sip_aor))
            goto bad;
    } else if (strcasecmp(key, "sip_auth_user") == 0) {
        if (gsm_strlcpy(cfg->sip_auth_user, val, sizeof(cfg->sip_auth_user)) >= sizeof(cfg->sip_auth_user))
            goto bad;
    } else if (strcasecmp(key, "sip_auth_pass") == 0) {
        if (gsm_strlcpy(cfg->sip_auth_pass, val, sizeof(cfg->sip_auth_pass)) >= sizeof(cfg->sip_auth_pass))
            goto bad;
    } else if (strcasecmp(key, "sip_outbound") == 0) {
        if (gsm_strlcpy(cfg->sip_outbound, val, sizeof(cfg->sip_outbound)) >= sizeof(cfg->sip_outbound))
            goto bad;
    } else if (strcasecmp(key, "sip_regint") == 0) {
        if (parse_uint32(val, &cfg->sip_regint))
            goto bad;
    } else if (strcasecmp(key, "sip_account") == 0) {
#if GSM2SIP_ENABLE_SIP_REGISTRAR
        if (gsm_strlcpy(cfg->sip_account, val, sizeof(cfg->sip_account)) >= sizeof(cfg->sip_account))
            goto bad;
#else
        if (val[0] != '\0') {
            LOG_ERR("config", "line %d: local SIP registrar is not enabled in this build", lineno);
            return -1;
        }
#endif
    } else if (strcasecmp(key, "sip_account_password") == 0) {
#if GSM2SIP_ENABLE_SIP_REGISTRAR
        if (gsm_strlcpy(cfg->sip_account_password, val, sizeof(cfg->sip_account_password)) >=
            sizeof(cfg->sip_account_password))
            goto bad;
#else
        if (val[0] != '\0') {
            LOG_ERR("config", "line %d: local SIP registrar is not enabled in this build", lineno);
            return -1;
        }
#endif
    } else if (strcasecmp(key, "sip_account_ip") == 0) {
#if GSM2SIP_ENABLE_SIP_REGISTRAR
        if (parse_account_ip(val, cfg->sip_account_ip, sizeof(cfg->sip_account_ip)))
            goto bad;
#else
        if (val[0] != '\0') {
            LOG_ERR("config", "line %d: local SIP registrar is not enabled in this build", lineno);
            return -1;
        }
#endif
    } else if (strcasecmp(key, "sip_peer") == 0) {
        if (gsm_strlcpy(cfg->sip_peer, val, sizeof(cfg->sip_peer)) >= sizeof(cfg->sip_peer))
            goto bad;
    } else if (strcasecmp(key, "sip_catchall") == 0) {
        if (parse_bool(val, &cfg->sip_catchall) != 0)
            goto bad;
    } else if (strcasecmp(key, "sip_from_caller") == 0) {
        if (strcasecmp(val, "auto") == 0) {
            cfg->sip_from_caller = -1;
        } else {
            bool b = false;
            if (parse_bool(val, &b) != 0)
                goto bad;
            cfg->sip_from_caller = b ? 1 : 0;
        }
    } else if (strcasecmp(key, "sip_from_host") == 0) {
        if (config_parse_from_host(val, cfg->sip_from_host, sizeof(cfg->sip_from_host)))
            goto bad;
    } else if (strcasecmp(key, "wait_caller_id") == 0) {
        if (parse_bool(val, &cfg->wait_caller_id) != 0)
            goto bad;
    } else if (strcasecmp(key, "wait_caller_id_timeout") == 0) {
        if (parse_uint32(val, &cfg->wait_caller_id_timeout))
            goto bad;
#if GSM2SIP_ENABLE_VOICE
    } else if (strcasecmp(key, "sip_codecs") == 0) {
        if (gsm_strlcpy(cfg->sip_codecs, val, sizeof(cfg->sip_codecs)) >= sizeof(cfg->sip_codecs))
            goto bad;
    } else if (strcasecmp(key, "sip_module_path") == 0) {
        if (gsm_strlcpy(cfg->sip_module_path, val, sizeof(cfg->sip_module_path)) >= sizeof(cfg->sip_module_path))
            goto bad;
#endif
#if GSM2SIP_ENABLE_SMS
    } else if (strcasecmp(key, "sms_prefix_sender") == 0) {
        if (parse_bool(val, &cfg->sms_prefix_sender) != 0)
            goto bad;
#endif
#if GSM2SIP_ENABLE_VOICE
    } else if (strcasecmp(key, "early_media") == 0) {
        if (parse_bool(val, &cfg->early_media) != 0)
            goto bad;
#endif
    } else if (strcasecmp(key, "log_level") == 0) {
        if (gsm_log_parse_level(val, &cfg->log_level) != 0)
            goto bad;
    } else {
        LOG_WRN("config", "line %d: unknown key '%s'", lineno, key);
    }
    return 0;

bad:
    LOG_ERR("config", "line %d: invalid value for '%s'", lineno, key);
    return -1;
}

int config_load_file(struct gsm2sip_config *cfg, const char *path)
{
    FILE *fp = fopen(path, "r");
    if (!fp) {
        LOG_ERR("config", "cannot open '%s': %s", path, strerror(errno));
        return -1;
    }

    char *line = NULL;
    size_t capacity = 0;
    int lineno = 0;
    int rc = 0;

    while (getline(&line, &capacity, fp) >= 0) {
        ++lineno;
        char *p = trim_ws(line);
        if (*p == '\0' || *p == '#' || *p == ';' || *p == '[')
            continue;

        char *eq = strchr(p, '=');
        if (!eq) {
            LOG_ERR("config", "line %d: expected key = value", lineno);
            rc = -1;
            break;
        }
        *eq = '\0';
        char *key = trim_ws(p);
        char *val = trim_ws(eq + 1);

        if (parse_value(val, key) != 0) {
            LOG_ERR("config", "line %d: invalid quoted value for '%s'", lineno, key);
            rc = -1;
            break;
        }

        if (apply_kv(cfg, key, val, lineno) != 0) {
            rc = -1;
            break;
        }
    }

    if (rc == 0 && !feof(fp)) {
        LOG_ERR("config", "cannot read '%s': %s", path, strerror(errno));
        rc = -1;
    }
    free(line);
    fclose(fp);
    return rc;
}

enum {
    OPT_MODEM_BACKEND = 1000,
    OPT_MODEM_ID,
    OPT_NO_AUTO_ENABLE,
    OPT_SERIAL_PORT,
    OPT_SERIAL_BAUD,
    OPT_SERIAL_INIT_CMD,
    OPT_DELETE_SMS,
    OPT_AUDIO_BACKEND,
    OPT_AUDIO_IN,
    OPT_AUDIO_OUT,
    OPT_AUDIO_IN_CH,
    OPT_AUDIO_OUT_CH,
    OPT_AUDIO_SRATE,
    OPT_SIP_LISTEN,
    OPT_SIP_AOR,
    OPT_SIP_AUTH_USER,
    OPT_SIP_AUTH_PASS,
    OPT_SIP_OUTBOUND,
    OPT_SIP_REGINT,
    OPT_SIP_ACCOUNT,
    OPT_SIP_ACCOUNT_PASSWORD,
    OPT_SIP_ACCOUNT_IP,
    OPT_SIP_PEER,
    OPT_SIP_NO_CATCHALL,
    OPT_SIP_FROM_CALLER,
    OPT_SIP_FROM_HOST,
    OPT_WAIT_CALLER_ID,
    OPT_NO_WAIT_CALLER_ID,
    OPT_WAIT_CALLER_ID_TIMEOUT,
    OPT_SIP_CODECS,
    OPT_SIP_MODULE_PATH,
    OPT_NO_SMS_PREFIX,
    OPT_EARLY_MEDIA,
    OPT_LIST_AUDIO,
    OPT_PROBE_MODEM,
    OPT_TEST_AUDIO,
    OPT_LOG_LEVEL
};

static const struct option long_opts[] = {
    { "config",             required_argument, NULL, 'c' },
    { "modem-backend",      required_argument, NULL, OPT_MODEM_BACKEND },
#if GSM2SIP_ENABLE_MODEM_MM
    { "modem",              required_argument, NULL, OPT_MODEM_ID },
    { "no-auto-enable",     no_argument,       NULL, OPT_NO_AUTO_ENABLE },
#endif
#if GSM2SIP_ENABLE_MODEM_SERIAL
    { "serial-port",        required_argument, NULL, OPT_SERIAL_PORT },
    { "serial-baud",        required_argument, NULL, OPT_SERIAL_BAUD },
    { "serial-init-cmd",    required_argument, NULL, OPT_SERIAL_INIT_CMD },
#endif
#if GSM2SIP_ENABLE_SMS
    { "delete-sms",         no_argument,       NULL, OPT_DELETE_SMS },
#endif
#if GSM2SIP_ENABLE_VOICE
    { "audio-backend",      required_argument, NULL, OPT_AUDIO_BACKEND },
    { "audio-in",           required_argument, NULL, OPT_AUDIO_IN },
    { "audio-out",          required_argument, NULL, OPT_AUDIO_OUT },
    { "audio-in-channel",   required_argument, NULL, OPT_AUDIO_IN_CH },
    { "audio-out-channel",  required_argument, NULL, OPT_AUDIO_OUT_CH },
    { "audio-srate",        required_argument, NULL, OPT_AUDIO_SRATE },
#endif
    { "sip-listen",         required_argument, NULL, OPT_SIP_LISTEN },
    { "sip-aor",            required_argument, NULL, OPT_SIP_AOR },
    { "sip-auth-user",      required_argument, NULL, OPT_SIP_AUTH_USER },
    { "sip-auth-pass",      required_argument, NULL, OPT_SIP_AUTH_PASS },
    { "sip-outbound",       required_argument, NULL, OPT_SIP_OUTBOUND },
    { "sip-regint",         required_argument, NULL, OPT_SIP_REGINT },
#if GSM2SIP_ENABLE_SIP_REGISTRAR
    { "sip-account",        required_argument, NULL, OPT_SIP_ACCOUNT },
    { "sip-account-password", required_argument, NULL, OPT_SIP_ACCOUNT_PASSWORD },
    { "sip-account-ip",      required_argument, NULL, OPT_SIP_ACCOUNT_IP },
#endif
    { "sip-peer",           required_argument, NULL, OPT_SIP_PEER },
    { "sip-no-catchall",    no_argument,       NULL, OPT_SIP_NO_CATCHALL },
    { "sip-from-caller",    required_argument, NULL, OPT_SIP_FROM_CALLER },
    { "sip-from-host",      required_argument, NULL, OPT_SIP_FROM_HOST },
    { "wait-caller-id",     no_argument,       NULL, OPT_WAIT_CALLER_ID },
    { "no-wait-caller-id",  no_argument,       NULL, OPT_NO_WAIT_CALLER_ID },
    { "wait-caller-id-timeout", required_argument, NULL, OPT_WAIT_CALLER_ID_TIMEOUT },
#if GSM2SIP_ENABLE_VOICE
    { "sip-codecs",         required_argument, NULL, OPT_SIP_CODECS },
    { "sip-module-path",    required_argument, NULL, OPT_SIP_MODULE_PATH },
#endif
#if GSM2SIP_ENABLE_SMS
    { "no-sms-prefix",      no_argument,       NULL, OPT_NO_SMS_PREFIX },
#endif
#if GSM2SIP_ENABLE_VOICE
    { "early-media",        no_argument,       NULL, OPT_EARLY_MEDIA },
#endif
#if GSM2SIP_HAVE_AUDIO_DIAG
    { "list-audio",         no_argument,       NULL, OPT_LIST_AUDIO },
#endif
#if GSM2SIP_ENABLE_DIAGNOSTICS
    { "probe-modem",        no_argument,       NULL, OPT_PROBE_MODEM },
#endif
#if GSM2SIP_HAVE_AUDIO_DIAG
    { "test-audio",         no_argument,       NULL, OPT_TEST_AUDIO },
#endif
    { "log-level",          required_argument, NULL, OPT_LOG_LEVEL },
    { "help",               no_argument,       NULL, 'h' },
    { NULL, 0, NULL, 0 }
};

void config_print_usage(const char *progname)
{
    printf(
        "Usage: %s [OPTIONS]\n"
        "\n"
        "Modem <-> SIP Bridge\n"
        "Compiled features:"
#if GSM2SIP_ENABLE_VOICE
        " voice"
#endif
#if GSM2SIP_ENABLE_SMS
        " sms"
#endif
#if GSM2SIP_ENABLE_SIP_REGISTRAR
        " registrar"
#endif
#if GSM2SIP_HAVE_CALLER_ID_REFRESH
        " caller-id-refresh"
#endif
#if GSM2SIP_ENABLE_DIAGNOSTICS
        " diagnostics"
#endif
        " | modem:"
#if GSM2SIP_ENABLE_MODEM_MM
        " mm"
#endif
#if GSM2SIP_ENABLE_MODEM_SERIAL
        " serial"
#endif
#if GSM2SIP_ENABLE_MODEM_DUMMY
        " dummy"
#endif
#if GSM2SIP_ENABLE_VOICE
        " | audio:"
#if GSM2SIP_HAVE_AUDIO_PULSE
        " pulse"
#endif
#if GSM2SIP_HAVE_AUDIO_ALSA
        " alsa"
#endif
#if GSM2SIP_HAVE_AUDIO_PIPEWIRE
        " pipewire"
#endif
#endif
        "\n\n"
        "General:\n"
        "  -c, --config FILE            Load INI configuration file\n"
        "      --log-level LEVEL        error | warn | info | debug (default: info)\n"
#if GSM2SIP_HAVE_AUDIO_DIAG
        "      --list-audio             List enabled audio devices\n"
#endif
#if GSM2SIP_ENABLE_DIAGNOSTICS
        "      --probe-modem            Probe modem backend/state and exit\n"
#endif
#if GSM2SIP_HAVE_AUDIO_DIAG
        "      --test-audio             Run audio capture/playback channel test and exit\n"
#endif
        "  -h, --help                   Show this help message\n"
        "\n"
        "Modem:\n"
        "      --modem-backend TYPE    "
#if GSM2SIP_HAVE_MODEM_AUTO
        " auto"
#endif
#if GSM2SIP_ENABLE_MODEM_MM
        " mm"
#endif
#if GSM2SIP_ENABLE_MODEM_SERIAL
        " serial"
#endif
#if GSM2SIP_ENABLE_MODEM_DUMMY
        " dummy"
#endif
        "\n"
#if GSM2SIP_ENABLE_MODEM_MM
        "      --modem ID               ModemManager index ('0'), path, IMEI, or 'any'\n"
        "      --no-auto-enable         Do not auto-enable DISABLED ModemManager modems\n"
#endif
#if GSM2SIP_ENABLE_MODEM_SERIAL
        "      --serial-port DEV        Direct AT serial port (e.g. /dev/ttyUSB2)\n"
        "      --serial-baud RATE       Serial baud rate (default: 115200)\n"
        "      --serial-init-cmd CMD    Extra AT init command (e.g. AT+QPCMV=1)\n"
#endif
#if GSM2SIP_ENABLE_SMS
        "      --delete-sms             Delete stored SMS after SIP accepts it\n"
#endif
#if GSM2SIP_ENABLE_VOICE
        "\n"
        "Audio:\n"
        "      --audio-backend TYPE     audio backend"
#if GSM2SIP_HAVE_AUDIO_PULSE
        " pulse"
#endif
#if GSM2SIP_HAVE_AUDIO_ALSA
        " alsa"
#endif
#if GSM2SIP_HAVE_AUDIO_PIPEWIRE
        " pipewire"
#endif
        "\n"
        "      --audio-in DEV           Input device name or substring (e.g. \"ClearChat Pro USB\")\n"
        "      --audio-out DEV          Output device name or substring\n"
        "      --audio-in-channel CH    all | left | right | 0..N (default: all)\n"
        "      --audio-out-channel CH   all | left | right | 0..N (default: all)\n"
        "      --audio-srate HZ         Force audio sample rate (0 = follow codec)\n"
#endif
        "\n"
        "SIP:\n"
        "      --sip-listen ADDR:PORT   Local SIP bind address (default: [::]:5060)\n"
        "                              Use [::]:PORT for IPv4 and IPv6\n"
        "      --sip-aor URI            Local SIP AOR (default: sip:gsm2sip@localhost)\n"
        "      --sip-auth-user USER     SIP registration username\n"
        "      --sip-auth-pass PASS     SIP registration password\n"
        "      --sip-outbound URI       SIP registrar/outbound proxy URI\n"
        "      --sip-regint SEC         Upstream SIP registration interval (0 = disabled)\n"
#if GSM2SIP_ENABLE_SIP_REGISTRAR
        "      --sip-account USER       Local SIP account for peer registration over UDP\n"
        "      --sip-account-password PASS  Password for the local SIP account\n"
        "      --sip-account-ip IP     Restrict registration to this IP; password optional\n"
#endif
        "      --sip-peer URI           Fixed destination for GSM calls & SMS (overrides registered Contact)\n"
        "      --sip-no-catchall        Disable SIP catchall user matching\n"
        "      --sip-from-caller VAL    auto | yes | no (GSM caller or sender in From)\n"
        "      --sip-from-host HOST     From hostname or IP for forwarded calls and SMS (default: modem IMEI, or 'dummy' for dummy backend)\n"
        "      --wait-caller-id         Wait for caller/sender ID before SIP forwarding (default: enabled)\n"
        "      --no-wait-caller-id      Do not wait for caller/sender ID; fall back to SIP AOR\n"
        "      --wait-caller-id-timeout MS  Max wait for caller/sender ID in ms (default: 5000, 0 = until call ends)\n"
#if GSM2SIP_ENABLE_VOICE
        "      --sip-codecs LIST        Comma-separated codecs (default: PCMU/8000/1,PCMA/8000/1)\n"
        "      --sip-module-path DIR    baresip module directory\n"
#endif
#if GSM2SIP_ENABLE_SMS
        "      --no-sms-prefix          Do not prefix forwarded SMS body with [sender]\n"
#endif
#if GSM2SIP_ENABLE_VOICE
        "      --early-media            Send 183 Session Progress with early media\n"
#endif
        , progname ? progname : "gsm2sip");
}

int config_parse_args(struct gsm2sip_config *cfg, int argc, char *argv[])
{
    /* First pass: locate -c / --config or --help */
    optind = 0;
    opterr = 0;
    int opt;
    while ((opt = getopt_long(argc, argv, "c:h", long_opts, NULL)) != -1) {
        if (opt == 'h') {
            config_print_usage(argv[0]);
            return 1;
        } else if (opt == 'c') {
            if (gsm_strlcpy(cfg->config_file, optarg, sizeof(cfg->config_file)) >=
                sizeof(cfg->config_file)) {
                fprintf(stderr, "Configuration file path is too long\n");
                return -1;
            }
        }
    }

    if (cfg->config_file[0] != '\0') {
        if (config_load_file(cfg, cfg->config_file) != 0)
            return -1;
    }

    /* Second pass: apply all CLI flags so CLI overrides config file */
    optind = 0;
    opterr = 1;
    int long_index = 0;
    while ((opt = getopt_long(argc, argv, "c:h", long_opts, &long_index)) != -1) {
        switch (opt) {
        case 'c':
            break;
        case 'h':
            config_print_usage(argv[0]);
            return 1;
        case OPT_MODEM_BACKEND: {
            int rc = parse_modem_backend(optarg, &cfg->modem_backend);
            if (rc == -2) {
                fprintf(stderr, "Modem backend '%s' is not enabled in this build\n", optarg);
                return -1;
            }
            if (rc != 0) {
                fprintf(stderr, "Invalid --modem-backend: %s\n", optarg);
                return -1;
            }
            break;
        }
#if GSM2SIP_ENABLE_MODEM_MM
        case OPT_MODEM_ID:
            if (gsm_strlcpy(cfg->modem_id, optarg, sizeof(cfg->modem_id)) >= sizeof(cfg->modem_id))
                goto too_long;
            break;
        case OPT_NO_AUTO_ENABLE:
            cfg->modem_auto_enable = false;
            break;
#endif
#if GSM2SIP_ENABLE_MODEM_SERIAL
        case OPT_SERIAL_PORT:
            if (gsm_strlcpy(cfg->serial_port, optarg, sizeof(cfg->serial_port)) >= sizeof(cfg->serial_port))
                goto too_long;
            break;
        case OPT_SERIAL_BAUD: {
            uint32_t baud;
            if (parse_uint32(optarg, &baud) || baud == 0) {
                fprintf(stderr, "Invalid --serial-baud: %s\n", optarg);
                return -1;
            }
            cfg->serial_baud = baud;
            break;
        }
        case OPT_SERIAL_INIT_CMD:
            if (gsm_strlcpy(cfg->serial_init_cmd, optarg, sizeof(cfg->serial_init_cmd)) >= sizeof(cfg->serial_init_cmd))
                goto too_long;
            break;
#endif
#if GSM2SIP_ENABLE_SMS
        case OPT_DELETE_SMS:
            cfg->delete_forwarded_sms = true;
            break;
#endif
#if GSM2SIP_ENABLE_VOICE
        case OPT_AUDIO_BACKEND: {
            int rc = parse_audio_backend(optarg, &cfg->audio_backend);
            if (rc == -2) {
                fprintf(stderr, "Audio backend '%s' is not enabled in this build\n", optarg);
                return -1;
            }
            if (rc != 0) {
                fprintf(stderr, "Invalid --audio-backend: %s\n", optarg);
                return -1;
            }
            break;
        }
        case OPT_AUDIO_IN:
            if (gsm_strlcpy(cfg->audio_in, optarg, sizeof(cfg->audio_in)) >= sizeof(cfg->audio_in))
                goto too_long;
            break;
        case OPT_AUDIO_OUT:
            if (gsm_strlcpy(cfg->audio_out, optarg, sizeof(cfg->audio_out)) >= sizeof(cfg->audio_out))
                goto too_long;
            break;
        case OPT_AUDIO_IN_CH:
            if (config_parse_channel(optarg, &cfg->audio_in_channel) != 0) {
                fprintf(stderr, "Invalid --audio-in-channel: %s\n", optarg);
                return -1;
            }
            break;
        case OPT_AUDIO_OUT_CH:
            if (config_parse_channel(optarg, &cfg->audio_out_channel) != 0) {
                fprintf(stderr, "Invalid --audio-out-channel: %s\n", optarg);
                return -1;
            }
            break;
        case OPT_AUDIO_SRATE:
            if (parse_uint32(optarg, &cfg->audio_srate)) {
                fprintf(stderr, "Invalid --audio-srate: %s\n", optarg);
                return -1;
            }
            break;
#endif
        case OPT_SIP_LISTEN:
            if (gsm_strlcpy(cfg->sip_listen, optarg, sizeof(cfg->sip_listen)) >= sizeof(cfg->sip_listen))
                goto too_long;
            break;
        case OPT_SIP_AOR:
            if (gsm_strlcpy(cfg->sip_aor, optarg, sizeof(cfg->sip_aor)) >= sizeof(cfg->sip_aor))
                goto too_long;
            break;
        case OPT_SIP_AUTH_USER:
            if (gsm_strlcpy(cfg->sip_auth_user, optarg, sizeof(cfg->sip_auth_user)) >= sizeof(cfg->sip_auth_user))
                goto too_long;
            break;
        case OPT_SIP_AUTH_PASS:
            if (gsm_strlcpy(cfg->sip_auth_pass, optarg, sizeof(cfg->sip_auth_pass)) >= sizeof(cfg->sip_auth_pass))
                goto too_long;
            break;
        case OPT_SIP_OUTBOUND:
            if (gsm_strlcpy(cfg->sip_outbound, optarg, sizeof(cfg->sip_outbound)) >= sizeof(cfg->sip_outbound))
                goto too_long;
            break;
        case OPT_SIP_REGINT:
            if (parse_uint32(optarg, &cfg->sip_regint)) {
                fprintf(stderr, "Invalid --sip-regint: %s\n", optarg);
                return -1;
            }
            break;
#if GSM2SIP_ENABLE_SIP_REGISTRAR
        case OPT_SIP_ACCOUNT:
            if (gsm_strlcpy(cfg->sip_account, optarg, sizeof(cfg->sip_account)) >= sizeof(cfg->sip_account))
                goto too_long;
            break;
        case OPT_SIP_ACCOUNT_PASSWORD:
            if (gsm_strlcpy(cfg->sip_account_password, optarg, sizeof(cfg->sip_account_password)) >=
                sizeof(cfg->sip_account_password))
                goto too_long;
            break;
        case OPT_SIP_ACCOUNT_IP:
            if (parse_account_ip(optarg, cfg->sip_account_ip, sizeof(cfg->sip_account_ip))) {
                fprintf(stderr, "Invalid --sip-account-ip address\n");
                return -1;
            }
            break;
#endif
        case OPT_SIP_PEER:
            if (gsm_strlcpy(cfg->sip_peer, optarg, sizeof(cfg->sip_peer)) >= sizeof(cfg->sip_peer))
                goto too_long;
            break;
        case OPT_SIP_NO_CATCHALL:
            cfg->sip_catchall = false;
            break;
        case OPT_SIP_FROM_CALLER:
            if (strcasecmp(optarg, "auto") == 0) {
                cfg->sip_from_caller = -1;
            } else {
                bool b = false;
                if (parse_bool(optarg, &b) != 0) {
                    fprintf(stderr, "Invalid --sip-from-caller: %s\n", optarg);
                    return -1;
                }
                cfg->sip_from_caller = b ? 1 : 0;
            }
            break;
        case OPT_SIP_FROM_HOST:
            if (config_parse_from_host(optarg, cfg->sip_from_host, sizeof(cfg->sip_from_host))) {
                fprintf(stderr, "Invalid --sip-from-host hostname or IP address\n");
                return -1;
            }
            break;
        case OPT_WAIT_CALLER_ID:
            cfg->wait_caller_id = true;
            break;
        case OPT_NO_WAIT_CALLER_ID:
            cfg->wait_caller_id = false;
            break;
        case OPT_WAIT_CALLER_ID_TIMEOUT:
            if (parse_uint32(optarg, &cfg->wait_caller_id_timeout)) {
                fprintf(stderr, "Invalid --wait-caller-id-timeout: %s\n", optarg);
                return -1;
            }
            break;
#if GSM2SIP_ENABLE_VOICE
        case OPT_SIP_CODECS:
            if (gsm_strlcpy(cfg->sip_codecs, optarg, sizeof(cfg->sip_codecs)) >= sizeof(cfg->sip_codecs))
                goto too_long;
            break;
        case OPT_SIP_MODULE_PATH:
            if (gsm_strlcpy(cfg->sip_module_path, optarg, sizeof(cfg->sip_module_path)) >= sizeof(cfg->sip_module_path))
                goto too_long;
            break;
#endif
#if GSM2SIP_ENABLE_SMS
        case OPT_NO_SMS_PREFIX:
            cfg->sms_prefix_sender = false;
            break;
#endif
#if GSM2SIP_ENABLE_VOICE
        case OPT_EARLY_MEDIA:
            cfg->early_media = true;
            break;
#endif
#if GSM2SIP_HAVE_AUDIO_DIAG
        case OPT_LIST_AUDIO:
            cfg->action = ACTION_LIST_AUDIO;
            break;
#endif
#if GSM2SIP_ENABLE_DIAGNOSTICS
        case OPT_PROBE_MODEM:
            cfg->action = ACTION_PROBE_MODEM;
            break;
#endif
#if GSM2SIP_HAVE_AUDIO_DIAG
        case OPT_TEST_AUDIO:
            cfg->action = ACTION_TEST_AUDIO;
            break;
#endif
        case OPT_LOG_LEVEL:
            if (gsm_log_parse_level(optarg, &cfg->log_level) != 0) {
                fprintf(stderr, "Invalid --log-level: %s\n", optarg);
                return -1;
            }
            break;
        default:
            return -1;
        }
    }

    if (optind < argc) {
        fprintf(stderr, "Unexpected argument: %s\n", argv[optind]);
        return -1;
    }
#if GSM2SIP_ENABLE_SIP_REGISTRAR
    if (!!cfg->sip_account[0] != (cfg->sip_account_password[0] || cfg->sip_account_ip[0])) {
        fprintf(stderr, "Set --sip-account and at least one of --sip-account-password or --sip-account-ip to enable peer registration\n");
        return -1;
    }
    if (cfg->sip_account[strspn(cfg->sip_account,
                               "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.+-")]) {
        fprintf(stderr, "Invalid --sip-account username\n");
        return -1;
    }
#endif
    return 0;

too_long:
    fprintf(stderr, "Value for --%s is too long\n", long_opts[long_index].name);
    return -1;
}

const char *modem_backend_str(enum modem_backend_type t)
{
    switch (t) {
    case MODEM_BACKEND_AUTO:   return "auto";
    case MODEM_BACKEND_MM:     return "mm";
    case MODEM_BACKEND_SERIAL: return "serial";
    case MODEM_BACKEND_DUMMY:  return "dummy";
    default:                   return "unknown";
    }
}

const char *audio_backend_str(enum audio_backend_type t)
{
    switch (t) {
    case AUDIO_BACKEND_PULSE:    return "pulse";
    case AUDIO_BACKEND_ALSA:     return "alsa";
    case AUDIO_BACKEND_PIPEWIRE: return "pipewire";
    default:                     return "unknown";
    }
}
