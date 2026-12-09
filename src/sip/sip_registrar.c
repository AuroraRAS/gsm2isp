#include "sip/sip_registrar.h"
#include "common/log.h"
#include "common/strutil.h"

#include <re.h>
#include <re_sha.h>

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>

enum {
    DEFAULT_EXPIRES = 600,
    MAX_EXPIRES = 3600,
    NONCE_LIFETIME = 300,
    NONCE_LENGTH = 16 + 64,
    MAX_BINDINGS = 8,
    MAX_NONCE_COUNTS = 2048
};

static const char realm[] = "gsm2sip";

struct binding {
    char contact[256];
    char target[384];
    char call_id[256];
    struct sa source;
    uint64_t expires;
    uint64_t sequence;
    uint32_t cseq;
    bool unreachable;
};

struct nonce_count {
    struct le le;
    char key[NONCE_LENGTH + 1 + 128 + 1];
    uint64_t expires;
    uint32_t count;
};

struct sip_registrar {
    struct sip *sip;
    struct sip_lsnr *listener;
    sip_registrar_registered_h *registered;
    void *arg;
    char username[64];
    uint8_t ha1[MD5_SIZE];
    struct hmac *nonce_mac;
    struct hash *nonce_counts;
    size_t nonce_count_size;
    struct sa allowed_source;
    bool restrict_source;
    struct binding bindings[MAX_BINDINGS];
    uint64_t sequence;
    struct tmr binding_expiry;
};

static bool is_ascii_digit(char c)
{
    return c >= '0' && c <= '9';
}

static bool is_ascii_xdigit(char c)
{
    return (c >= '0' && c <= '9') ||
           (c >= 'a' && c <= 'f') ||
           (c >= 'A' && c <= 'F');
}

static int make_nonce(const struct sip_registrar *r, const struct sa *source,
                      uint64_t issued, char nonce[NONCE_LENGTH + 1])
{
    static const char hex[] = "0123456789abcdef";
    char data[128];
    if (re_snprintf(data, sizeof(data), "%016llx:%J", (unsigned long long)issued, source) < 0)
        return EINVAL;

    uint8_t digest[SHA256_DIGEST_SIZE];
    int err = hmac_digest(r->nonce_mac, digest, sizeof(digest),
                          (const uint8_t *)data, strlen(data));
    if (err)
        return err;

    char mac[SHA256_DIGEST_SIZE * 2 + 1];
    for (size_t i = 0; i < sizeof(digest); ++i) {
        mac[i * 2] = hex[(digest[i] >> 4) & 0xf];
        mac[i * 2 + 1] = hex[digest[i] & 0xf];
    }
    mac[sizeof(digest) * 2] = '\0';

    int n = re_snprintf(nonce, NONCE_LENGTH + 1, "%016llx%s",
                        (unsigned long long)issued, mac);
    return n == NONCE_LENGTH ? 0 : EINVAL;
}

static bool is_hex(const struct pl *value)
{
    if (!pl_isset(value))
        return false;
    for (size_t i = 0; i < value->l; ++i) {
        if (!is_ascii_xdigit(value->p[i]))
            return false;
    }
    return true;
}

static bool nonce_count_match(struct le *le, void *arg)
{
    const struct nonce_count *entry = list_ledata(le);
    return strcmp(entry->key, (const char *)arg) == 0;
}

static void prune_expired_nonce_counts(struct sip_registrar *r, uint64_t now)
{
    if (!r->nonce_counts)
        return;
    uint32_t bsize = hash_bsize(r->nonce_counts);
    for (uint32_t i = 0; i < bsize; ++i) {
        struct list *bucket = hash_list_idx(r->nonce_counts, i);
        struct le *le, *tmp;
        LIST_FOREACH_SAFE(bucket, le, tmp) {
            struct nonce_count *entry = list_ledata(le);
            if (entry->expires <= now) {
                hash_unlink(le);
                free(entry);
                if (r->nonce_count_size > 0)
                    --r->nonce_count_size;
            }
        }
    }
}

static void clear_nonce_counts(struct sip_registrar *r)
{
    if (!r->nonce_counts)
        return;
    uint32_t bsize = hash_bsize(r->nonce_counts);
    for (uint32_t i = 0; i < bsize; ++i) {
        struct list *bucket = hash_list_idx(r->nonce_counts, i);
        struct le *le, *tmp;
        LIST_FOREACH_SAFE(bucket, le, tmp) {
            struct nonce_count *entry = list_ledata(le);
            hash_unlink(le);
            free(entry);
        }
    }
    r->nonce_count_size = 0;
    r->nonce_counts = mem_deref(r->nonce_counts);
}

static int check_nonce_count(struct sip_registrar *r, const struct httpauth_digest_resp *resp,
                             uint64_t issued, uint64_t now)
{
    char key[NONCE_LENGTH + 1 + 128 + 1];
    if (re_snprintf(key, sizeof(key), "%r:%r", &resp->nonce, &resp->cnonce) < 0)
        return EINVAL;

    uint32_t nc = pl_x32(&resp->nc);
    if (!nc)
        return EINVAL;

    uint32_t h = hash_joaat_str(key);
    struct le *le = hash_lookup(r->nonce_counts, h, nonce_count_match, key);
    struct nonce_count *entry = list_ledata(le);
    if (entry) {
        if (nc <= entry->count)
            return EACCES;
    } else {
        if (r->nonce_count_size >= MAX_NONCE_COUNTS) {
            prune_expired_nonce_counts(r, now);
            if (r->nonce_count_size >= MAX_NONCE_COUNTS)
                return EBUSY;
        }
        entry = calloc(1, sizeof(*entry));
        if (!entry)
            return ENOMEM;
        gsm_strlcpy(entry->key, key, sizeof(entry->key));
        entry->expires = issued + NONCE_LIFETIME;
        hash_append(r->nonce_counts, h, &entry->le, entry);
        ++r->nonce_count_size;
    }
    entry->count = nc;
    return 0;
}

static int authenticate(struct sip_registrar *r, const struct sip_msg *msg, uint64_t now)
{
    const struct sip_hdr *hdr = sip_msg_hdr(msg, SIP_HDR_AUTHORIZATION);
    if (!hdr)
        return EAUTH;

    struct httpauth_digest_resp resp;
    if (httpauth_digest_response_decode(&resp, &hdr->val) ||
        pl_strcmp(&resp.username, r->username) || pl_strcmp(&resp.realm, realm) ||
        pl_cmp(&resp.uri, &msg->ruri) || pl_strcmp(&resp.qop, "auth") ||
        (pl_isset(&resp.algorithm) && pl_strcasecmp(&resp.algorithm, "MD5")) ||
        !pl_isset(&resp.cnonce) || resp.cnonce.l > 128 ||
        resp.nc.l > 8 || !is_hex(&resp.nc) ||
        resp.response.l != MD5_SIZE * 2 || !is_hex(&resp.response) ||
        resp.nonce.l != NONCE_LENGTH || !is_hex(&resp.nonce))
        return EACCES;

    const struct pl timestamp = { resp.nonce.p, 16 };
    uint64_t issued = pl_x64(&timestamp);
    if (issued > now || now - issued >= NONCE_LIFETIME)
        return ESTALE;

    char nonce[NONCE_LENGTH + 1];
    int err = make_nonce(r, &msg->src, issued, nonce);
    if (err)
        return err;
    if (pl_strcmp(&resp.nonce, nonce))
        return ESTALE;
    if (httpauth_digest_response_auth(&resp, &msg->met, r->ha1))
        return EACCES;

    return check_nonce_count(r, &resp, issued, now);
}

static void challenge(struct sip_registrar *r, const struct sip_msg *msg, uint64_t now,
                      bool stale)
{
    char nonce[NONCE_LENGTH + 1];
    if (make_nonce(r, &msg->src, now, nonce)) {
        sip_treply(NULL, r->sip, msg, 500, "Server Internal Error");
        return;
    }

    sip_treplyf(NULL, NULL, r->sip, msg, false, 401, "Unauthorized",
                "WWW-Authenticate: Digest realm=\"%s\", nonce=\"%s\", "
                "algorithm=MD5, qop=\"auth\"%s\r\nContent-Length: 0\r\n\r\n",
                realm, nonce, stale ? ", stale=true" : "");
}

static bool parse_expires(const struct pl *value, uint32_t *expires)
{
    struct pl number = *value;
    pl_trim(&number);
    if (!pl_isset(&number))
        return false;

    uint32_t seconds = 0;
    for (size_t i = 0; i < number.l; ++i) {
        if (!is_ascii_digit(number.p[i]))
            return false;
        if (seconds < MAX_EXPIRES)
            seconds = (seconds * 10) + (uint32_t)(number.p[i] - '0');
    }
    *expires = seconds > MAX_EXPIRES ? MAX_EXPIRES : seconds;
    return true;
}

static int print_bindings(struct re_printf *pf, const struct sip_registrar *r)
{
    uint64_t now = tmr_jiffies();
    for (size_t i = 0; i < MAX_BINDINGS; ++i) {
        const struct binding *b = &r->bindings[i];
        if (b->expires > now) {
            unsigned int expires = (unsigned int)((b->expires - now + 999) / 1000);
            int err = re_hprintf(pf, "Contact: <%s>;expires=%u\r\n", b->contact, expires);
            if (err)
                return err;
        }
    }
    return 0;
}

static void expire_bindings(void *arg)
{
    struct sip_registrar *r = arg;
    uint64_t now = tmr_jiffies();
    uint64_t next = 0;
    for (size_t i = 0; i < MAX_BINDINGS; ++i) {
        struct binding *b = &r->bindings[i];
        if (!b->expires)
            continue;
        if (b->expires <= now) {
            LOG_WRN("registrar", "SIP registration expired for account '%s' via %s",
                    r->username, b->target);
            memset(b, 0, sizeof(*b));
        } else if (!next || b->expires < next) {
            next = b->expires;
        }
    }
    if (next)
        tmr_start(&r->binding_expiry, next - now, expire_bindings, r);
    else
        tmr_cancel(&r->binding_expiry);
}

static void unregister_binding(const struct sip_registrar *r, struct binding *b)
{
    LOG_INF("registrar", "SIP phone unregistered account '%s' via %s", r->username, b->target);
    memset(b, 0, sizeof(*b));
}

static uint16_t update_binding(struct sip_registrar *r, const struct sip_msg *msg,
                               bool *registered)
{
    if (!pl_isset(&msg->callid) || pl_strcmp(&msg->cseq.met, "REGISTER") ||
        sip_msg_hdr_count(msg, SIP_HDR_EXPIRES) > 1 ||
        sip_msg_hdr_count(msg, SIP_HDR_CONTACT) > 1)
        return 400;

    const struct sip_hdr *hdr = sip_msg_hdr(msg, SIP_HDR_CONTACT);
    if (!hdr)
        return 200;

    uint32_t expires = DEFAULT_EXPIRES;
    if (sip_msg_hdr(msg, SIP_HDR_EXPIRES) && !parse_expires(&msg->expires, &expires))
        return 400;

    expire_bindings(r);
    struct pl value = hdr->val;
    pl_trim(&value);
    if (pl_strcmp(&value, "*") == 0) {
        if (!pl_isset(&msg->expires) || expires != 0)
            return 400;
        for (size_t i = 0; i < MAX_BINDINGS; ++i) {
            if (r->bindings[i].expires)
                unregister_binding(r, &r->bindings[i]);
        }
        return 200;
    }

    struct sip_addr address;
    struct binding next = { .source = msg->src, .cseq = msg->cseq.num };
    if (sip_addr_decode(&address, &value) || pl_strcasecmp(&address.uri.scheme, "sip") ||
        pl_strcpy(&address.auri, next.contact, sizeof(next.contact)) ||
        strpbrk(next.contact, "<>\r\n") ||
        pl_strcpy(&msg->callid, next.call_id, sizeof(next.call_id)))
        return 400;

    struct pl contact_expires;
    if (msg_param_decode(&address.params, "expires", &contact_expires) == 0 &&
        !parse_expires(&contact_expires, &expires))
        return 400;

    uint64_t now = tmr_jiffies();
    struct binding *found = NULL;
    struct binding *available = NULL;
    for (size_t i = 0; i < MAX_BINDINGS; ++i) {
        struct binding *b = &r->bindings[i];
        if (b->expires <= now) {
            if (!available)
                available = b;
        } else if (strcmp(b->contact, next.contact) == 0) {
            found = b;
            break;
        }
    }
    if (found && strcmp(found->call_id, next.call_id) == 0 && next.cseq <= found->cseq)
        return 500;
    if (!expires) {
        if (found)
            unregister_binding(r, found);
        return 200;
    }

    struct binding *slot = found ? found : available;
    if (!slot)
        return 503;

    /* Route to the registered UDP source, including through address translation. */
    struct pl user = address.uri.user;
    if (!pl_isset(&user))
        pl_set_str(&user, r->username);
    if (re_snprintf(next.target, sizeof(next.target), "sip:%r@%J;transport=udp",
                    &user, &msg->src) < 0)
        return 400;
    next.expires = now + (uint64_t)expires * 1000;
    next.sequence = ++r->sequence;
    *slot = next;
    *registered = true;
    LOG_INF("registrar", "%s SIP account '%s' via %s for %u seconds",
            found ? "refreshed registration for" : "registered", r->username, slot->target, expires);
    return 200;
}

static bool registrar_user_matches(const struct sip_registrar *r, const struct pl *user)
{
    if (pl_strcmp(user, r->username) == 0)
        return true;
    char unescaped[sizeof(r->username)];
    int n = re_snprintf(unescaped, sizeof(unescaped), "%H", uri_user_unescape, user);
    return n >= 0 && (size_t)n < sizeof(unescaped) && strcmp(unescaped, r->username) == 0;
}

static bool register_handler(const struct sip_msg *msg, void *arg)
{
    struct sip_registrar *r = arg;
    if (pl_strcmp(&msg->met, "REGISTER"))
        return false;

    char src[64] = {0};
    re_snprintf(src, sizeof(src), "%J", &msg->src);

    if (msg->tp != SIP_TRANSP_UDP) {
        LOG_WRN("registrar", "rejecting REGISTER for '%.*s' from %s: non-UDP transport",
                (int)msg->to.uri.user.l,
                msg->to.uri.user.p ? msg->to.uri.user.p : "", src);
        sip_treply(NULL, r->sip, msg, 403, "Use UDP for Local Registration");
        return true;
    }
    if (!registrar_user_matches(r, &msg->to.uri.user)) {
        LOG_WRN("registrar", "rejecting REGISTER for '%.*s' from %s: unknown account (expected '%s')",
                (int)msg->to.uri.user.l,
                msg->to.uri.user.p ? msg->to.uri.user.p : "", src, r->username);
        sip_treply(NULL, r->sip, msg, 404, "Not Found");
        return true;
    }
    if (r->restrict_source && !sa_cmp(&msg->src, &r->allowed_source, SA_ADDR)) {
        LOG_WRN("registrar", "rejecting REGISTER for '%s' from %s: source IP not allowed",
                r->username, src);
        sip_treply(NULL, r->sip, msg, 403, "Forbidden");
        return true;
    }

    uint64_t now = tmr_jiffies() / 1000;
    int err = r->nonce_counts ? authenticate(r, msg, now) : 0;
    switch (err) {
    case 0:
        break;
    case EAUTH:
    case ESTALE:
        LOG_DBG("registrar", "challenging REGISTER for '%s' from %s (%s)",
                r->username, src, err == ESTALE ? "stale nonce" : "no auth");
        challenge(r, msg, now, err == ESTALE);
        return true;
    case EACCES:
    case EINVAL:
        LOG_WRN("registrar", "rejecting REGISTER for '%s' from %s: invalid credentials or nonce",
                r->username, src);
        sip_treply(NULL, r->sip, msg, 403, "Forbidden");
        return true;
    case EBUSY:
        LOG_WRN("registrar", "rejecting REGISTER for '%s' from %s: nonce table full (503)",
                r->username, src);
        sip_treply(NULL, r->sip, msg, 503, "Service Unavailable");
        return true;
    default:
        LOG_WRN("registrar", "rejecting REGISTER for '%s' from %s: auth error %d",
                r->username, src, err);
        sip_treply(NULL, r->sip, msg, 500, "Server Internal Error");
        return true;
    }

    bool had_peer = sip_registrar_peer(r, NULL) != NULL;
    bool registered = false;
    switch (update_binding(r, msg, &registered)) {
    case 200:
        expire_bindings(r);
        err = sip_treplyf(NULL, NULL, r->sip, msg, false, 200, "OK",
                         "%HContent-Length: 0\r\n\r\n", print_bindings, r);
        if (!err && registered && r->registered)
            r->registered(had_peer, r->arg);
        break;
    case 400:
        LOG_WRN("registrar", "rejecting REGISTER for '%s' from %s: malformed headers (400)",
                r->username, src);
        sip_treply(NULL, r->sip, msg, 400, "Bad Request");
        break;
    case 503:
        LOG_WRN("registrar", "rejecting REGISTER for '%s' from %s: binding capacity reached (503)",
                r->username, src);
        sip_treply(NULL, r->sip, msg, 503, "Registration Capacity Reached");
        break;
    default:
        LOG_WRN("registrar", "rejecting REGISTER for '%s' from %s: out-of-order CSeq (500)",
                r->username, src);
        sip_treply(NULL, r->sip, msg, 500, "Registration Out of Order");
        break;
    }
    return true;
}

int sip_registrar_create(struct sip_registrar **out, struct sip *sip,
                         const char *username, const char *password, const char *allowed_ip,
                         sip_registrar_registered_h *registered, void *arg)
{
    if (!*password && !*allowed_ip)
        return EINVAL;

    struct sip_registrar *r = calloc(1, sizeof(*r));
    if (!r)
        return ENOMEM;
    tmr_init(&r->binding_expiry);
    r->sip = sip;
    r->registered = registered;
    r->arg = arg;
    gsm_strlcpy(r->username, username, sizeof(r->username));
    r->restrict_source = *allowed_ip != '\0';
    int err = r->restrict_source ? sa_set_str(&r->allowed_source, allowed_ip, 0) : 0;

    if (!err && *password) {
        err = hash_alloc(&r->nonce_counts, 512);
        if (!err) {
            uint8_t nonce_key[32];
            ssize_t bytes;
            do {
                bytes = getrandom(nonce_key, sizeof(nonce_key), 0);
            } while (bytes < 0 && errno == EINTR);
            err = bytes == sizeof(nonce_key)
                ? hmac_create(&r->nonce_mac, HMAC_HASH_SHA256, nonce_key, sizeof(nonce_key))
                : EIO;
        }
        if (!err)
            err = md5_printf(r->ha1, "%s:%s:%s", username, realm, password);
    }

    if (!err)
        err = sip_listen(&r->listener, sip, true, register_handler, r);
    if (err) {
        sip_registrar_destroy(r);
        return err;
    }
    *out = r;
    if (r->restrict_source)
        LOG_INF("registrar", "accepting UDP registrations for account '%s' from %s", username, allowed_ip);
    else
        LOG_INF("registrar", "accepting UDP registrations for SIP account '%s'", username);
    return 0;
}

void sip_registrar_destroy(struct sip_registrar *r)
{
    if (!r)
        return;
    tmr_cancel(&r->binding_expiry);
    mem_deref(r->listener);
    mem_deref(r->nonce_mac);
    clear_nonce_counts(r);
    free(r);
}

bool sip_registrar_allows(const struct sip_registrar *r, const struct sip_msg *msg)
{
    if (!r)
        return true;
    if (msg->tp != SIP_TRANSP_UDP)
        return false;

    uint64_t now = tmr_jiffies();
    for (size_t i = 0; i < MAX_BINDINGS; ++i) {
        const struct binding *b = &r->bindings[i];
        if (b->expires > now && sa_cmp(&b->source, &msg->src, SA_ALL))
            return true;
    }
    return false;
}

const char *sip_registrar_peer(const struct sip_registrar *r, uint64_t *registration)
{
    if (!r)
        return NULL;

    uint64_t now = tmr_jiffies();
    const struct binding *latest = NULL;
    for (size_t i = 0; i < MAX_BINDINGS; ++i) {
        const struct binding *b = &r->bindings[i];
        if (!b->unreachable && b->expires > now && (!latest || b->sequence > latest->sequence))
            latest = b;
    }
    if (latest && registration)
        *registration = latest->sequence;
    return latest ? latest->target : NULL;
}

void sip_registrar_mark_unreachable(struct sip_registrar *r, uint64_t registration)
{
    if (!r || !registration)
        return;

    for (size_t i = 0; i < MAX_BINDINGS; ++i) {
        struct binding *b = &r->bindings[i];
        if (b->sequence != registration || b->unreachable)
            continue;

        b->unreachable = true;
        LOG_WRN("registrar", "SIP phone unreachable for account '%s' via %s",
                r->username, b->target);
        return;
    }
}
