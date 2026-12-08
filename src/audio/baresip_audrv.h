#ifndef GSM2SIP_BARESIP_AUDRV_H
#define GSM2SIP_BARESIP_AUDRV_H

#include "common/config.h"

/**
 * Register the custom in-process "gsm2sip" baresip ausrc & auplay driver
 * bound to the configured audio backend, devices, and channel selectors.
 */
int baresip_audrv_register(const struct gsm2sip_config *cfg);

/**
 * Unregister the "gsm2sip" ausrc & auplay driver on shutdown.
 */
void baresip_audrv_unregister(void);

/**
 * Register the "gsm2sip_dummy" ausrc driver that streams `voice_path` into
 * active SIP calls once connected (and sends silence before connection).
 */
int baresip_dummy_voice_register(const char *voice_path);

/**
 * Enable or disable playback of the dummy voice test file.
 */
void baresip_dummy_voice_set_active(bool active);

/**
 * Unregister the "gsm2sip_dummy" ausrc driver on shutdown.
 */
void baresip_dummy_voice_unregister(void);

#endif /* GSM2SIP_BARESIP_AUDRV_H */
