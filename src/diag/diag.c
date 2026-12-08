#include "diag/diag.h"
#include "common/build_config.h"
#if GSM2SIP_HAVE_AUDIO_DIAG
#include "audio/audio_diag.h"
#endif
#include "modem/modem.h"

#include <stdio.h>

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

int diag_run(const struct gsm2sip_config *cfg)
{
    switch (cfg->action) {
#if GSM2SIP_HAVE_AUDIO_DIAG
    case ACTION_LIST_AUDIO:
        return audio_list_devices() == 0 ? 0 : 1;
    case ACTION_TEST_AUDIO:
        return audio_run_self_test(cfg) == 0 ? 0 : 1;
#endif
    case ACTION_PROBE_MODEM:
        return run_probe_modem(cfg);
    default:
        return 1;
    }
}
