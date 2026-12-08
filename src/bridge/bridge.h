#ifndef GSM2SIP_BRIDGE_H
#define GSM2SIP_BRIDGE_H

#include "common/config.h"
#include "modem/modem.h"
#include "sip/sip_ua.h"

struct bridge;

/**
 * Create the bridge that connects SIP and Modem events safely across threads
 * using libre's mqueue on the main event loop.
 */
int bridge_create(const struct gsm2sip_config *cfg, struct bridge **out);

/**
 * Bind initialized SIP UA and Modem instances to the bridge.
 * Obtain callback tables via bridge_modem_callbacks() and bridge_sip_callbacks()
 * before creating modem/sip_ua.
 */
void bridge_attach(struct bridge *br, struct sip_ua *sip, struct modem *modem);

struct modem_callbacks bridge_modem_callbacks(struct bridge *br);
struct sip_ua_callbacks bridge_sip_callbacks(struct bridge *br);

/**
 * Cleanly cancel pending transactions and free bridge resources.
 * Call after modem is stopped and before libre_close().
 */
void bridge_destroy(struct bridge *br);
void bridge_shutdown(struct bridge *br);

#endif /* GSM2SIP_BRIDGE_H */
