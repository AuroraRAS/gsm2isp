#ifndef GSM2SIP_COMMON_STRUTIL_H
#define GSM2SIP_COMMON_STRUTIL_H

#include "common/build_config.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/**
 * Safe bounded string copy; always NUL-terminates if dst_sz > 0.
 * Returns strlen(src).
 */
size_t gsm_strlcpy(char *dst, const char *src, size_t dst_sz);

/**
 * Case-insensitive substring search.
 */
const char *gsm_strcasestr(const char *haystack, const char *needle);

/**
 * Normalize a phone number by stripping whitespace and common punctuation
 * ('-', '(', ')', '.'), preserving an optional leading '+', digits '0'-'9',
 * '*', and '#'.
 * Returns 0 on success (valid non-empty number), -1 on invalid/empty input.
 */
int gsm_normalize_number(const char *raw, char *out, size_t out_sz);

/**
 * Extract a dialable phone number from a SIP or tel URI such as:
 *   "sip:+15551234567@host:5060;transport=udp"
 *   "<sip:10086@example.com>;tag=123"
 *   "tel:+8613800138000"
 * If local_user is non-NULL and the extracted user matches local_user
 * (case-insensitive), returns -1 (indicates URI targets the gateway itself).
 * Returns 0 on success, -1 if no dialable number is present.
 */
int gsm_extract_uri_number(const char *uri, const char *local_user,
                           char *out, size_t out_sz);

#if GSM2SIP_ENABLE_SMS
/**
 * Parse fallback body addressing for SMS when SIP MESSAGE targets the
 * gateway's own AOR rather than a phone-number user:
 *   "@+15551234567 hello world"
 *   "to:+15551234567\nhello world"
 *   "+15551234567: hello world"
 * On success, writes normalized number to num_out, points *text_out inside
 * body (skipping separator whitespace), and returns 0. Returns -1 if no
 * target prefix is recognized or message text is empty.
 */
int gsm_parse_sms_body_target(const char *body, char *num_out, size_t num_sz,
                              const char **text_out);

/**
 * Return true if s contains only printable 7-bit ASCII characters suitable
 * for GSM/ASCII text mode without UCS2 encoding.
 */
bool gsm_is_ascii_gsm(const char *s);

/**
 * Convert UTF-8 string into uppercase UCS-2/UTF-16BE hex string (4 hex chars
 * per BMP code unit; supplementary planes emit surrogate pairs or replacement).
 * Returns 0 on success, -1 if buffer too small or invalid UTF-8.
 */
int gsm_utf8_to_ucs2_hex(const char *utf8, char *hex_out, size_t hex_sz);
#endif

/**
 * Convert uppercase/lowercase UCS-2/UTF-16BE hex string back to UTF-8.
 * Returns 0 on success, -1 on invalid hex or insufficient buffer.
 */
int gsm_ucs2_hex_to_utf8(const char *hex, char *utf8_out, size_t utf8_sz);

/**
 * Decode a single hexadecimal character ('0'-'9', 'a'-'f', 'A'-'F').
 * Returns 0..15 on success, or -1 if `c` is not a hex digit.
 */
int gsm_hex_val(char c);

/**
 * Encode a Unicode scalar value `cp` into `out[4]` as UTF-8.
 * Returns the number of bytes written (1..4), or 0 if `cp` is invalid.
 */
size_t gsm_utf8_encode_cp(uint32_t cp, char out[4]);

#if GSM2SIP_ENABLE_SMS
/**
 * Validate `len` bytes of `str` as strict RFC 3629 UTF-8.
 * Rejects embedded NUL bytes, overlong encodings, UTF-16 surrogates,
 * truncated sequences, and code points above U+10FFFF.
 */
bool gsm_utf8_validate(const char *str, size_t len);

/**
 * Simple growable NUL-terminated string buffer.
 */
struct gsm_strbuf {
    char *data;
    size_t len;
    size_t cap;
    bool failed;
};

void gsm_strbuf_init(struct gsm_strbuf *sb);
void gsm_strbuf_free(struct gsm_strbuf *sb);
void gsm_strbuf_append_c(struct gsm_strbuf *sb, char c);
void gsm_strbuf_append(struct gsm_strbuf *sb, const char *str);
void gsm_strbuf_append_fmt(struct gsm_strbuf *sb, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));
#endif

#endif /* GSM2SIP_COMMON_STRUTIL_H */
