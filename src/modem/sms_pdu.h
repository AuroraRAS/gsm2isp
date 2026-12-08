#ifndef GSM2SIP_SMS_PDU_H
#define GSM2SIP_SMS_PDU_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct sms_deliver {
    char sender[64];
    char timestamp[48];
    char text[160 * 3 + 1];
    uint8_t pid;
    uint8_t dcs;
    uint8_t reference_bits;
    uint16_t reference;
    uint8_t total;
    uint8_t sequence;
};

bool sms_pdu_decode_deliver(const char *hex, size_t tpdu_len, struct sms_deliver *out);

#endif
