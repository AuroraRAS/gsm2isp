#ifndef GSM2SIP_SIP_UA_H
#define GSM2SIP_SIP_UA_H

#include "common/build_config.h"
#include "common/config.h"

#include <stdbool.h>
#include <stdint.h>

#if GSM2SIP_ENABLE_VOICE
struct call;
#endif
struct sip_ua;
#if GSM2SIP_ENABLE_SMS
struct sip_sms_tx;
#endif

struct sip_ua_callbacks {
#if GSM2SIP_ENABLE_VOICE
    void (*on_call_incoming)(struct call *call, const char *peer_uri,
                             const char *dest_number, void *userdata);
    void (*on_call_ringing)(struct call *call, void *userdata);
    void (*on_call_established)(struct call *call, void *userdata);
    void (*on_call_closed)(struct call *call, const char *reason, bool transport_error,
                            void *userdata);
    void (*on_call_dtmf)(struct call *call, char digit, void *userdata);
#endif
#if GSM2SIP_ENABLE_SMS
    void (*on_sms_incoming)(struct sip_sms_tx *tx, const char *from_uri,
                            const char *dest_number, const char *text,
                            void *userdata);
    void (*on_sms_delivered)(const char *sms_id, void *userdata);
#endif
#if GSM2SIP_ENABLE_SIP_REGISTRAR
    void (*on_peer_registered)(bool had_peer, void *userdata);
#endif
    void (*on_exit)(void *userdata);
    void *userdata;
};

/**
 * Initialize libre/baresip core, audio driver, codecs, UA, and SIP MESSAGE listener.
 * Must be called after libre_init().
 */
int sip_ua_create(const struct gsm2sip_config *cfg,
                  const struct sip_ua_callbacks *cbs,
                  struct sip_ua **out);

/**
 * Stop all active SIP calls and cleanly tear down baresip/UA resources.
 */
void sip_ua_destroy(struct sip_ua *su);

/** Return the configured or most recent reachable peer. Use registration 0 for fixed peers. */
const char *sip_ua_peer(const struct sip_ua *su, uint64_t *registration);

/**
 * Set the default SIP From host used when --sip-from-host is not explicitly
 * configured (e.g. connected modem IMEI or "dummy"). Pass NULL or "" to clear.
 */
void sip_ua_set_default_from_host(struct sip_ua *su, const char *host);

#if GSM2SIP_ENABLE_VOICE
/**
 * Place an outgoing SIP audio call to `target_uri`. If `caller_number` is
 * non-empty and caller-ID From reflection is enabled, sets the From URI/display.
 */
int sip_ua_place_call(struct sip_ua *su, const char *caller_number,
                      const char *target_uri, struct call **call_out);

/** Report whether the outgoing INVITE received a SIP response. */
bool sip_ua_call_has_response(const struct sip_ua *su, const struct call *call);

void sip_ua_mark_peer_unreachable(struct sip_ua *su, uint64_t registration);

#if GSM2SIP_HAVE_CALLER_ID_REFRESH
/**
 * Refresh the caller identity of an outgoing SIP call (incoming GSM call)
 * once the caller number becomes available, using SIP UPDATE (RFC 3311) or
 * re-INVITE (RFC 3261 / RFC 4916).
 */
int sip_ua_refresh_caller_id(struct sip_ua *su, struct call *call,
                             const char *caller_number);
#endif

/**
 * Send 180 Ringing or 183 Session Progress (if early_media) on an incoming call.
 */
int sip_ua_ring_call(struct sip_ua *su, struct call *call, bool early_media);

/**
 * Answer an incoming SIP call with 200 OK (audio only).
 */
int sip_ua_answer_call(struct sip_ua *su, struct call *call);

/**
 * Hang up / reject a SIP call with optional status code (0 for normal BYE).
 */
void sip_ua_hangup_call(struct sip_ua *su, struct call *call,
                        uint16_t scode, const char *reason);

/**
 * Send a DTMF digit over an established SIP call.
 */
int sip_ua_send_dtmf(struct sip_ua *su, struct call *call, char digit);

/**
 * Return true if `call` is currently in the established state.
 */
bool sip_ua_call_is_established(const struct call *call);

/**
 * Return the SIP Call-ID string for `call`, or "" if unavailable.
 */
const char *sip_ua_call_id(const struct call *call);
#endif /* GSM2SIP_ENABLE_VOICE */

#if GSM2SIP_ENABLE_SMS
/**
 * Send an outgoing SIP MESSAGE (GSM -> SIP SMS).
 */
int sip_ua_send_message(struct sip_ua *su, const char *target_uri,
                        const char *gsm_sender, const char *body, const char *sms_id);

/**
 * Complete an incoming SIP MESSAGE server transaction with the given SIP code.
 * Consumes and frees `tx`.
 */
void sip_ua_sms_reply(struct sip_sms_tx *tx, uint16_t scode, const char *reason);

/**
 * Abort/discard an in-flight incoming SIP MESSAGE transaction during shutdown.
 */
void sip_ua_sms_tx_free(struct sip_sms_tx *tx);
#endif /* GSM2SIP_ENABLE_SMS */

#endif /* GSM2SIP_SIP_UA_H */
