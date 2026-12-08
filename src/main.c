#include "audio/audio_dev.h"
#include "bridge/bridge.h"
#include "common/config.h"
#include "common/log.h"
#include "modem/modem.h"
#include "sip/sip_ua.h"

#include <re.h>

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static struct bridge *running_bridge;

static void signal_handler(int sig)
{
    static volatile sig_atomic_t caught = 0;
    if (caught) {
        LOG_WRN("main", "second signal %d received; forcing immediate exit", sig);
        _exit(128 + sig);
    }
    caught = 1;
    LOG_INF("main", "received signal %d; shutting down gracefully...", sig);
    bridge_shutdown(running_bridge);
}

static int run_probe_modem(const struct gsm2sip_config *cfg)
{
    struct modem *m = NULL;
    if (modem_create(cfg, NULL, &m) != 0) {
        fprintf(stderr, "Modem probe failed.\n");
        return 1;
    }

    struct modem_info info;
    modem_get_info(m, &info);
    printf("Modem Probe Result:\n"
           "  Backend      : %s\n"
           "  Device/Path  : %s\n"
           "  Manufacturer : %s\n"
           "  Model        : %s\n"
           "  Revision     : %s\n"
           "  IMEI         : %s\n"
           "  Operator     : %s\n"
           "  Own Number   : %s\n"
           "  Signal       : %d%%\n"
           "  Voice        : %s\n"
           "  Messaging    : %s\n"
           "  State        : %s (%s)\n",
           info.backend_name,
           info.path_or_port[0] ? info.path_or_port : "(none)",
           info.manufacturer[0] ? info.manufacturer : "(unknown)",
           info.model[0] ? info.model : "(unknown)",
           info.revision[0] ? info.revision : "(unknown)",
           info.imei[0] ? info.imei : "(unknown)",
           info.operator_name[0] ? info.operator_name : "(none)",
           info.own_number[0] ? info.own_number : "(none)",
           info.signal_quality >= 0 ? info.signal_quality : 0,
           info.has_voice ? "yes" : "no",
           info.has_messaging ? "yes" : "no",
           modem_state_str(info.state),
           info.state_detail);

    modem_destroy(m);
    return 0;
}

int main(int argc, char *argv[])
{
    struct gsm2sip_config cfg;
    config_init_defaults(&cfg);

    int prc = config_parse_args(&cfg, argc, argv);
    if (prc == 1)
        return 0;
    if (prc < 0)
        return 2;

    gsm_log_set_level(cfg.log_level);

    if (cfg.action == ACTION_LIST_AUDIO)
        return audio_list_devices() == 0 ? 0 : 1;

    if (cfg.action == ACTION_TEST_AUDIO)
        return audio_run_self_test(&cfg) == 0 ? 0 : 1;

    if (cfg.action == ACTION_PROBE_MODEM)
        return run_probe_modem(&cfg);

    LOG_INF("main", "starting gsm2sip (modem=%s:%s, serial=%s, audio=%s in='%s'[ch=%d] out='%s'[ch=%d])",
            modem_backend_str(cfg.modem_backend), cfg.modem_id,
            cfg.serial_port[0] ? cfg.serial_port : "none",
            audio_backend_str(cfg.audio_backend),
            cfg.audio_in, cfg.audio_in_channel,
            cfg.audio_out, cfg.audio_out_channel);

    int err = libre_init();
    if (err) {
        LOG_ERR("main", "libre_init failed: %d", err);
        return 1;
    }

    struct bridge *br = NULL;
    struct sip_ua *sip = NULL;
    struct modem *modem = NULL;
    int exit_code = 1;

    if (bridge_create(&cfg, &br) != 0)
        goto cleanup;

    struct sip_ua_callbacks scbs = bridge_sip_callbacks(br);
    if (sip_ua_create(&cfg, &scbs, &sip) != 0)
        goto cleanup;

    struct modem_callbacks mcbs = bridge_modem_callbacks(br);
    if (modem_create(&cfg, &mcbs, &modem) != 0)
        goto cleanup;

    bridge_attach(br, sip, modem);

    struct modem_info minfo;
    modem_get_info(modem, &minfo);
    LOG_INF("main", "bridge running: modem=%s (%s) state=%s [%s], sip=%s",
            minfo.backend_name,
            minfo.path_or_port[0] ? minfo.path_or_port : "none",
            modem_state_str(minfo.state),
            minfo.state_detail,
            cfg.sip_listen);

    running_bridge = br;
    err = re_main(signal_handler);
    running_bridge = NULL;
    if (err)
        LOG_ERR("main", "event loop failed: %d", err);
    exit_code = (err == 0) ? 0 : 1;

cleanup:
    LOG_INF("main", "cleaning up...");
    modem_destroy(modem);
    bridge_destroy(br);
    sip_ua_destroy(sip);
    re_thread_async_close();
    libre_close();
    return exit_code;
}
