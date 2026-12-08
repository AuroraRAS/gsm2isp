#include "bridge/bridge.h"
#include "common/build_config.h"
#include "common/config.h"
#include "common/log.h"
#if GSM2SIP_ENABLE_DIAGNOSTICS
#include "diag/diag.h"
#endif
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

#if GSM2SIP_ENABLE_DIAGNOSTICS
    if (cfg.action != ACTION_RUN)
        return diag_run(&cfg);
#endif

    LOG_INF("main", "starting gsm2sip (modem=%s:%s"
#if GSM2SIP_ENABLE_MODEM_SERIAL
            ", serial=%s"
#endif
#if GSM2SIP_ENABLE_VOICE
            ", audio=%s in='%s'[ch=%d] out='%s'[ch=%d]"
#endif
            ")",
            modem_backend_str(cfg.modem_backend), cfg.modem_id
#if GSM2SIP_ENABLE_MODEM_SERIAL
            , cfg.serial_port[0] ? cfg.serial_port : "none"
#endif
#if GSM2SIP_ENABLE_VOICE
            , audio_backend_str(cfg.audio_backend),
            cfg.audio_in, cfg.audio_in_channel,
            cfg.audio_out, cfg.audio_out_channel
#endif
    );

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
