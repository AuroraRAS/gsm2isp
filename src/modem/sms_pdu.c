#include "modem/sms_pdu.h"
#include "common/strutil.h"

#include <stdio.h>
#include <string.h>
#include <uchar.h>

enum { SMS_UD_MAX_OCTETS = 140, SMS_UDHI = 0x40 };

static const char32_t gsm7[] =
    U"@£$¥èéùìòÇ\nØø\rÅå"
    U"Δ_ΦΓΛΩΠΨΣΘΞ\x1bÆæßÉ"
    U" !\"#¤%&'()*+,-./"
    U"0123456789:;<=>?"
    U"¡ABCDEFGHIJKLMNO"
    U"PQRSTUVWXYZÄÖÑÜ§"
    U"¿abcdefghijklmno"
    U"pqrstuvwxyzäöñüà";

static const char32_t gsm7_extension[128] = {
    [0x0a] = '\f', [0x14] = '^', [0x28] = '{', [0x29] = '}',
    [0x2f] = '\\', [0x3c] = '[', [0x3d] = '~', [0x3e] = ']',
    [0x40] = '|', [0x65] = U'€',
};

static void decode_gsm7(const uint8_t *data, size_t bit, size_t count, char *out)
{
    bool escaped = false;
    for (size_t i = 0; i < count; ++i, bit += 7) {
        size_t byte = bit / 8;
        unsigned int shift = bit % 8;
        unsigned int code = data[byte] >> shift;
        if (shift > 1)
            code |= (unsigned int)data[byte + 1] << (8 - shift);
        code &= 0x7f;

        if (!escaped && code == 0x1b) {
            escaped = true;
            continue;
        }
        uint32_t cp = escaped && gsm7_extension[code] ? gsm7_extension[code] : gsm7[code];
        size_t n = gsm_utf8_encode_cp(cp == 0x1b ? ' ' : (uint32_t)cp, out);
        out += n;
        escaped = false;
    }
    *out = '\0';
}

static bool decode_address(const uint8_t *addr, uint8_t toa, size_t len, char *out)
{
    if ((toa & 0x70) == 0x50) {
        decode_gsm7(addr, 0, len * 4 / 7, out);
        return true;
    }

    const char digits[] = "0123456789*#abc";
    if ((toa & 0x70) == 0x10)
        *out++ = '+';
    for (size_t i = 0; i < len; ++i) {
        uint8_t digit = (addr[i / 2] >> (i % 2 * 4)) & 0xf;
        if (digit >= sizeof(digits) - 1)
            return false;
        *out++ = digits[digit];
    }
    *out = '\0';
    return true;
}

static void decode_timestamp(const uint8_t *scts, char *out, size_t size)
{
    unsigned int fields[7];
    for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); ++i) {
        uint8_t octet = i == 6 ? scts[i] & ~8 : scts[i];
        unsigned int tens = octet & 0xf;
        unsigned int units = octet >> 4;
        if (tens > 9 || units > 9)
            return;
        fields[i] = tens * 10 + units;
    }
    snprintf(out, size, "%02u/%02u/%02u,%02u:%02u:%02u%c%02u",
             fields[0], fields[1], fields[2], fields[3], fields[4], fields[5],
             scts[6] & 8 ? '-' : '+', fields[6]);
}

static int alphabet(uint8_t dcs)
{
    if ((dcs & 0xc0) == 0x00 || (dcs & 0xc0) == 0x40)
        return (dcs & 0x20) ? -1 : (dcs >> 2) & 3;
    if ((dcs & 0xe0) == 0xc0)
        return 0;
    if ((dcs & 0xf0) == 0xe0)
        return 2;
    if ((dcs & 0xf0) == 0xf0)
        return (dcs >> 2) & 1;
    return -1;
}

static bool decode_udh(const uint8_t *ud, size_t header_bytes, struct sms_deliver *out)
{
    for (size_t pos = 1; pos < header_bytes;) {
        if (header_bytes - pos < 2)
            return false;
        uint8_t ie = ud[pos++];
        uint8_t len = ud[pos++];
        if (len > header_bytes - pos)
            return false;

        if (ie == 0x00 || ie == 0x08) {
            bool wide = ie == 0x08;
            if (out->reference_bits || len != (wide ? 4 : 3))
                return false;
            out->reference_bits = wide ? 16 : 8;
            out->reference = wide ? (ud[pos] << 8) | ud[pos + 1] : ud[pos];
            out->total = ud[pos + len - 2];
            out->sequence = ud[pos + len - 1];
            if (!out->sequence || out->sequence > out->total)
                return false;
        }
        pos += len;
    }
    return true;
}

bool sms_pdu_decode_deliver(const char *hex, size_t tpdu_len, struct sms_deliver *out)
{
    uint8_t pdu[256];
    size_t len = strlen(hex);
    if (len < 2 || len % 2 || len / 2 > sizeof(pdu))
        return false;
    len /= 2;
    for (size_t i = 0; i < len; ++i) {
        int high = gsm_hex_val(hex[2 * i]);
        int low = gsm_hex_val(hex[2 * i + 1]);
        if (high < 0 || low < 0)
            return false;
        pdu[i] = (high << 4) | low;
    }

    size_t start = 1 + pdu[0];
    if (start > len || len - start != tpdu_len || tpdu_len < 13)
        return false;
    const uint8_t *tpdu = pdu + start;
    if ((tpdu[0] & 3) != 0)
        return false;  /* SMS-DELIVER */

    memset(out, 0, sizeof(*out));
    size_t address_len = tpdu[1];
    size_t address_bytes = (address_len + 1) / 2;
    if (!address_len || address_len > 20 || tpdu_len < 13 + address_bytes ||
        !decode_address(tpdu + 3, tpdu[2], address_len, out->sender))
        return false;

    const uint8_t *params = tpdu + 3 + address_bytes;
    out->pid = params[0];
    out->dcs = params[1];
    decode_timestamp(params + 2, out->timestamp, sizeof(out->timestamp));
    size_t udl = params[9];
    const uint8_t *ud = params + 10;
    int coding = alphabet(out->dcs);
    size_t bytes = coding == 0 ? (udl * 7 + 7) / 8 : udl;
    if (bytes != (size_t)(pdu + len - ud) || bytes > SMS_UD_MAX_OCTETS)
        return false;

    size_t header_bytes = 0;
    if (tpdu[0] & SMS_UDHI) {
        if (!bytes)
            return false;
        header_bytes = 1 + ud[0];
        if (header_bytes > bytes || !decode_udh(ud, header_bytes, out))
            return false;
    }

    switch (coding) {
    case 0: {
        size_t header_septets = (header_bytes * 8 + 6) / 7;
        if (header_septets > udl)
            return false;
        decode_gsm7(ud, header_septets * 7, udl - header_septets, out->text);
        return true;
    }
    case 1:
        /* Represent binary user data in hexadecimal. */
        memcpy(out->text, hex + (ud + header_bytes - pdu) * 2, (bytes - header_bytes) * 2);
        return true;
    case 2:
        return gsm_ucs2_hex_to_utf8(hex + (ud + header_bytes - pdu) * 2,
                                   out->text, sizeof(out->text)) == 0;
    default:
        return false;
    }
}
