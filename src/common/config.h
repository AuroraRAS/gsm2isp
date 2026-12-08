#ifndef GSM2SIP_COMMON_CONFIG_H
#define GSM2SIP_COMMON_CONFIG_H

#include "common/build_config.h"
#include "common/log.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define GSM_SMS_TEXT_CAPACITY 2048

enum modem_backend_type {
    MODEM_BACKEND_AUTO = 0,
    MODEM_BACKEND_MM,
    MODEM_BACKEND_SERIAL,
    MODEM_BACKEND_DUMMY
};

enum audio_backend_type {
    AUDIO_BACKEND_PULSE = 0,
    AUDIO_BACKEND_ALSA,
    AUDIO_BACKEND_PIPEWIRE
};

enum gsm2sip_action {
    ACTION_RUN = 0,
    ACTION_LIST_AUDIO,
    ACTION_PROBE_MODEM,
    ACTION_TEST_AUDIO
};

struct gsm2sip_config {
    /* Modem settings */
    enum modem_backend_type modem_backend;
    char modem_id[128];          /* Index ("0"), D-Bus path, IMEI, or "any" */
    bool modem_auto_enable;      /* Enable modem automatically when DISABLED */
    char serial_port[128];       /* Fallback serial device path */
    uint32_t serial_baud;        /* Serial baud rate (default 115200) */
    char serial_init_cmd[128];   /* Optional extra AT init command */
    bool delete_forwarded_sms;   /* Delete incoming SMS after forwarding */

    /* Audio settings */
    enum audio_backend_type audio_backend;
    char audio_in[128];          /* Input (capture) device name or substring */
    char audio_out[128];         /* Output (playback) device name or substring */
    int audio_in_channel;        /* -1 = all/mix, or 0-based channel index */
    int audio_out_channel;       /* -1 = all channels, or 0-based index */
    uint32_t audio_srate;        /* 0 = follow SIP codec rate */

    /* SIP settings */
    char sip_listen[64];         /* Local SIP listen addr:port */
    char sip_aor[128];           /* Local SIP AOR e.g. sip:gsm2sip@localhost */
    char sip_auth_user[64];
    char sip_auth_pass[64];
    char sip_outbound[128];
    uint32_t sip_regint;         /* 0 = registrar-less P2P mode */
    char sip_account[64];        /* Local registrar username */
    char sip_account_password[128];
    char sip_account_ip[64];     /* Optional IP restriction for local registration */
    char sip_peer[128];          /* Target SIP URI for incoming GSM calls/SMS */
    bool sip_catchall;           /* Accept requests for any dialed user */
    int sip_from_caller;         /* -1 = auto, 0 = false, 1 = true */
    char sip_from_host[254];     /* Host in forwarded caller/sender SIP URI */
    bool wait_caller_id;             /* Wait for caller/sender number before SIP forwarding */
    uint32_t wait_caller_id_timeout; /* Max wait in ms for caller/sender ID (0 = until call ends) */
    char sip_codecs[128];        /* Comma-separated baresip codec list */
    char sip_module_path[256];   /* Path to baresip .so modules */
    bool sms_prefix_sender;      /* Prefix forwarded SMS body with [sender] */
    bool early_media;            /* Send 183 Progress instead of 180 Ringing */

    /* Runtime */
    enum gsm2sip_action action;
    enum gsm_log_level log_level;
    char config_file[256];
};

/**
 * Initialize config struct with safe defaults.
 */
void config_init_defaults(struct gsm2sip_config *cfg);

/**
 * Parse a channel selector string ("all", "mix", "left", "right", "0", "1", ...).
 * Writes -1 for all/mix or 0..N to *ch_out. Returns 0 on success, -1 on error.
 */
int config_parse_channel(const char *str, int *ch_out);

/**
 * Validate and format a hostname or IPv4/IPv6 literal for use in a SIP From URI.
 * Returns 0 on success, -1 on invalid input.
 */
int config_parse_from_host(const char *host, char *out, size_t size);

/**
 * Load key=value / INI configuration file into cfg.
 * Returns 0 on success, -1 on error.
 */
int config_load_file(struct gsm2sip_config *cfg, const char *path);

/**
 * Parse command-line arguments. If -c/--config is passed, loads the file first
 * and then applies CLI flags so CLI always overrides the config file.
 * Returns 0 to continue execution, 1 if --help/--version was printed and
 * program should exit 0, or -1 on invalid arguments.
 */
int config_parse_args(struct gsm2sip_config *cfg, int argc, char *argv[]);

/**
 * Print CLI usage summary.
 */
void config_print_usage(const char *progname);

const char *modem_backend_str(enum modem_backend_type t);
const char *audio_backend_str(enum audio_backend_type t);

#endif /* GSM2SIP_COMMON_CONFIG_H */
