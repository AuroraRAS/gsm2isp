#include "common/strutil.h"

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

size_t gsm_strlcpy(char *dst, const char *src, size_t dst_sz)
{
    size_t srclen = src ? strlen(src) : 0;
    if (dst && dst_sz > 0) {
        size_t copy = srclen < dst_sz - 1 ? srclen : dst_sz - 1;
        if (copy > 0 && src)
            memcpy(dst, src, copy);
        dst[copy] = '\0';
    }
    return srclen;
}

const char *gsm_strcasestr(const char *haystack, const char *needle)
{
    if (!haystack || !needle)
        return NULL;
    if (!*needle)
        return haystack;

    size_t nlen = strlen(needle);
    for (const char *p = haystack; *p; ++p) {
        if (strncasecmp(p, needle, nlen) == 0)
            return p;
    }
    return NULL;
}

int gsm_normalize_number(const char *raw, char *out, size_t out_sz)
{
    if (!out || out_sz == 0)
        return -1;
    if (!raw || out_sz < 2)
        goto invalid;

    while (*raw && isspace((unsigned char)*raw))
        ++raw;

    size_t pos = 0;
    bool has_digit = false;

    for (const char *p = raw; *p; ++p) {
        unsigned char c = (unsigned char)*p;
        if (c == '+') {
            if (pos != 0)
                goto invalid;
            out[pos++] = '+';
        } else if (isdigit(c) || c == '*' || c == '#') {
            if (pos + 1 >= out_sz)
                goto invalid;
            out[pos++] = (char)c;
            if (isdigit(c))
                has_digit = true;
        } else if (isspace(c) || c == '-' || c == '(' || c == ')' || c == '.') {
            continue;
        } else {
            goto invalid;
        }
    }

    if (!has_digit)
        goto invalid;

    out[pos] = '\0';
    return 0;

invalid:
    out[0] = '\0';
    return -1;
}

int gsm_extract_uri_number(const char *uri, const char *local_user,
                           char *out, size_t out_sz)
{
    if (!uri || !out || out_sz < 2)
        return -1;

    const char *p = uri;
    while (*p && isspace((unsigned char)*p))
        ++p;

    /* Skip optional display name before '<' */
    const char *lt = strchr(p, '<');
    if (lt)
        p = lt + 1;

    bool sip_uri = false;
    if (strncasecmp(p, "sips:", 5) == 0) {
        sip_uri = true;
        p += 5;
    } else if (strncasecmp(p, "sip:", 4) == 0) {
        sip_uri = true;
        p += 4;
    } else if (strncasecmp(p, "tel:", 4) == 0) {
        p += 4;
    }

    /* Extract user part up to '@', ';', '>', '?', or whitespace */
    char raw[128];
    size_t rlen = 0;
    while (*p && *p != '@' && *p != ';' && *p != '>' && *p != '?' &&
           !isspace((unsigned char)*p)) {
        if (rlen + 1 >= sizeof(raw))
            return -1;
        raw[rlen++] = *p++;
    }
    raw[rlen] = '\0';

    if (rlen == 0 || (sip_uri && *p != '@'))
        return -1;

    if (local_user && local_user[0] && strcasecmp(raw, local_user) == 0)
        return -1;

    return gsm_normalize_number(raw, out, out_sz);
}

int gsm_parse_sms_body_target(const char *body, char *num_out, size_t num_sz,
                              const char **text_out)
{
    if (!body || !num_out || num_sz < 2 || !text_out)
        return -1;

    const char *p = body;
    while (*p && isspace((unsigned char)*p))
        ++p;

    char raw_num[64];
    const char *msg = NULL;

    if (*p == '@') {
        ++p;
        size_t n = 0;
        while (*p && !isspace((unsigned char)*p) && *p != ':') {
            if (n + 1 >= sizeof(raw_num))
                return -1;
            raw_num[n++] = *p++;
        }
        raw_num[n] = '\0';
        if (*p == ':')
            ++p;
        msg = p;
    } else if (strncasecmp(p, "to:", 3) == 0) {
        p += 3;
        while (*p && (*p == ' ' || *p == '\t'))
            ++p;
        size_t n = 0;
        while (*p && !isspace((unsigned char)*p)) {
            if (n + 1 >= sizeof(raw_num))
                return -1;
            raw_num[n++] = *p++;
        }
        raw_num[n] = '\0';
        msg = p;
    } else {
        /* "<number>: <text>" */
        const char *colon = strchr(p, ':');
        if (!colon || colon == p || (size_t)(colon - p) >= sizeof(raw_num))
            return -1;
        size_t n = (size_t)(colon - p);
        memcpy(raw_num, p, n);
        raw_num[n] = '\0';
        msg = colon + 1;
    }

    while (*msg && (*msg == ' ' || *msg == '\t' || *msg == '\r' || *msg == '\n'))
        ++msg;

    if (!*msg || gsm_normalize_number(raw_num, num_out, num_sz) != 0)
        return -1;

    *text_out = msg;
    return 0;
}

bool gsm_is_ascii_gsm(const char *s)
{
    if (!s)
        return true;
    for (const unsigned char *p = (const unsigned char *)s; *p; ++p) {
        if (*p > 0x7f)
            return false;
    }
    return true;
}

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

static int emit_ucs2_unit(uint16_t u16, char *hex_out, size_t hex_sz, size_t *pos)
{
    static const char hex[] = "0123456789ABCDEF";
    if (*pos + 5 > hex_sz)
        return -1;
    hex_out[(*pos)++] = hex[(u16 >> 12) & 0xF];
    hex_out[(*pos)++] = hex[(u16 >> 8) & 0xF];
    hex_out[(*pos)++] = hex[(u16 >> 4) & 0xF];
    hex_out[(*pos)++] = hex[u16 & 0xF];
    return 0;
}

int gsm_utf8_to_ucs2_hex(const char *utf8, char *hex_out, size_t hex_sz)
{
    if (!utf8 || !hex_out || hex_sz == 0)
        return -1;

    size_t pos = 0;
    const unsigned char *p = (const unsigned char *)utf8;

    while (*p) {
        uint32_t cp = 0;
        if (*p < 0x80) {
            cp = *p++;
        } else if ((*p & 0xE0) == 0xC0) {
            if ((p[1] & 0xC0) != 0x80)
                return -1;
            cp = ((uint32_t)(p[0] & 0x1F) << 6) | (uint32_t)(p[1] & 0x3F);
            if (cp < 0x80)
                return -1;
            p += 2;
        } else if ((*p & 0xF0) == 0xE0) {
            if ((p[1] & 0xC0) != 0x80 || (p[2] & 0xC0) != 0x80)
                return -1;
            cp = ((uint32_t)(p[0] & 0x0F) << 12) |
                 ((uint32_t)(p[1] & 0x3F) << 6) |
                 (uint32_t)(p[2] & 0x3F);
            if (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF))
                return -1;
            p += 3;
        } else if ((*p & 0xF8) == 0xF0) {
            if ((p[1] & 0xC0) != 0x80 || (p[2] & 0xC0) != 0x80 ||
                (p[3] & 0xC0) != 0x80)
                return -1;
            cp = ((uint32_t)(p[0] & 0x07) << 18) |
                 ((uint32_t)(p[1] & 0x3F) << 12) |
                 ((uint32_t)(p[2] & 0x3F) << 6) |
                 (uint32_t)(p[3] & 0x3F);
            if (cp < 0x10000 || cp > 0x10FFFF)
                return -1;
            p += 4;
        } else {
            return -1;
        }

        if (cp <= 0xFFFF) {
            if (emit_ucs2_unit((uint16_t)cp, hex_out, hex_sz, &pos) != 0)
                return -1;
        } else {
            /* Encode UTF-16 surrogate pair */
            uint32_t v = cp - 0x10000;
            uint16_t hi = (uint16_t)(0xD800 + (v >> 10));
            uint16_t lo = (uint16_t)(0xDC00 + (v & 0x3FF));
            if (emit_ucs2_unit(hi, hex_out, hex_sz, &pos) != 0 ||
                emit_ucs2_unit(lo, hex_out, hex_sz, &pos) != 0)
                return -1;
        }
    }

    hex_out[pos] = '\0';
    return 0;
}

static int emit_utf8_cp(uint32_t cp, char *out, size_t out_sz, size_t *pos)
{
    if (cp < 0x80) {
        if (*pos + 2 > out_sz) return -1;
        out[(*pos)++] = (char)cp;
    } else if (cp < 0x800) {
        if (*pos + 3 > out_sz) return -1;
        out[(*pos)++] = (char)(0xC0 | (cp >> 6));
        out[(*pos)++] = (char)(0x80 | (cp & 0x3F));
    } else if (cp <= 0xFFFF) {
        if (*pos + 4 > out_sz) return -1;
        out[(*pos)++] = (char)(0xE0 | (cp >> 12));
        out[(*pos)++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[(*pos)++] = (char)(0x80 | (cp & 0x3F));
    } else if (cp <= 0x10FFFF) {
        if (*pos + 5 > out_sz) return -1;
        out[(*pos)++] = (char)(0xF0 | (cp >> 18));
        out[(*pos)++] = (char)(0x80 | ((cp >> 12) & 0x3F));
        out[(*pos)++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[(*pos)++] = (char)(0x80 | (cp & 0x3F));
    } else {
        return -1;
    }
    return 0;
}

int gsm_ucs2_hex_to_utf8(const char *hex, char *utf8_out, size_t utf8_sz)
{
    if (!hex || !utf8_out || utf8_sz == 0)
        return -1;

    size_t len = strlen(hex);
    if ((len % 4) != 0)
        return -1;

    size_t pos = 0;
    for (size_t i = 0; i < len; i += 4) {
        int d0 = hex_val(hex[i]);
        int d1 = hex_val(hex[i + 1]);
        int d2 = hex_val(hex[i + 2]);
        int d3 = hex_val(hex[i + 3]);
        if (d0 < 0 || d1 < 0 || d2 < 0 || d3 < 0)
            return -1;

        uint16_t u16 = (uint16_t)((d0 << 12) | (d1 << 8) | (d2 << 4) | d3);
        uint32_t cp = u16;

        if (u16 >= 0xD800 && u16 <= 0xDBFF) {
            if (i + 8 <= len) {
                int s0 = hex_val(hex[i + 4]);
                int s1 = hex_val(hex[i + 5]);
                int s2 = hex_val(hex[i + 6]);
                int s3 = hex_val(hex[i + 7]);
                if (s0 >= 0 && s1 >= 0 && s2 >= 0 && s3 >= 0) {
                    uint16_t lo = (uint16_t)((s0 << 12) | (s1 << 8) | (s2 << 4) | s3);
                    if (lo >= 0xDC00 && lo <= 0xDFFF) {
                        cp = 0x10000 + (((uint32_t)(u16 - 0xD800) << 10) |
                                        (uint32_t)(lo - 0xDC00));
                        i += 4;
                    }
                }
            }
        }

        if (cp == 0 || (cp >= 0xD800 && cp <= 0xDFFF) ||
            emit_utf8_cp(cp, utf8_out, utf8_sz, &pos) != 0)
            return -1;
    }

    utf8_out[pos] = '\0';
    return 0;
}
