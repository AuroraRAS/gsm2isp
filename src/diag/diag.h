#ifndef GSM2SIP_DIAG_H
#define GSM2SIP_DIAG_H

#include "common/config.h"

/**
 * Execute one-shot diagnostic action specified by cfg->action
 * (ACTION_PROBE_MODEM, ACTION_LIST_AUDIO, ACTION_TEST_AUDIO).
 * Returns process exit status (0 on success, 1 on failure).
 */
int diag_run(const struct gsm2sip_config *cfg);

#endif /* GSM2SIP_DIAG_H */
