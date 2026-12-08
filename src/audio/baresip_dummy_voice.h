#ifndef GSM2SIP_BARESIP_DUMMY_VOICE_H
#define GSM2SIP_BARESIP_DUMMY_VOICE_H

#include <stdbool.h>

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

#endif /* GSM2SIP_BARESIP_DUMMY_VOICE_H */
