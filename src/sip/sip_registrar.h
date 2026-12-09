#ifndef GSM2SIP_SIP_REGISTRAR_H
#define GSM2SIP_SIP_REGISTRAR_H

#include <stdbool.h>
#include <stdint.h>

struct sip;
struct sip_msg;
struct sip_registrar;

/* Called after REGISTER succeeds, with whether a binding was available before it. */
typedef void (sip_registrar_registered_h)(bool had_peer, void *arg);

/* The registrar and its bindings are owned by the SIP event loop. */
int sip_registrar_create(struct sip_registrar **out, struct sip *sip,
                         const char *username, const char *password, const char *allowed_ip,
                         sip_registrar_registered_h *registered, void *arg);
void sip_registrar_destroy(struct sip_registrar *registrar);
bool sip_registrar_allows(const struct sip_registrar *registrar, const struct sip_msg *msg);
const char *sip_registrar_peer(const struct sip_registrar *registrar, uint64_t *registration);
void sip_registrar_mark_unreachable(struct sip_registrar *registrar, uint64_t registration);

#endif
