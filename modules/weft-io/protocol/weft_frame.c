/*
 * Copyright (C) 2026 Matthias Klumpp <matthias@tenstral.net>
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#include "weft_frame.h"

#include <string.h>

/* CRC-8, polynomial 0x07, init 0x00, no reflection, no final XOR */
static const uint8_t crc8_table[256] = {
    0x00, 0x07, 0x0E, 0x09, 0x1C, 0x1B, 0x12, 0x15, 0x38, 0x3F, 0x36, 0x31,
    0x24, 0x23, 0x2A, 0x2D, 0x70, 0x77, 0x7E, 0x79, 0x6C, 0x6B, 0x62, 0x65,
    0x48, 0x4F, 0x46, 0x41, 0x54, 0x53, 0x5A, 0x5D, 0xE0, 0xE7, 0xEE, 0xE9,
    0xFC, 0xFB, 0xF2, 0xF5, 0xD8, 0xDF, 0xD6, 0xD1, 0xC4, 0xC3, 0xCA, 0xCD,
    0x90, 0x97, 0x9E, 0x99, 0x8C, 0x8B, 0x82, 0x85, 0xA8, 0xAF, 0xA6, 0xA1,
    0xB4, 0xB3, 0xBA, 0xBD, 0xC7, 0xC0, 0xC9, 0xCE, 0xDB, 0xDC, 0xD5, 0xD2,
    0xFF, 0xF8, 0xF1, 0xF6, 0xE3, 0xE4, 0xED, 0xEA, 0xB7, 0xB0, 0xB9, 0xBE,
    0xAB, 0xAC, 0xA5, 0xA2, 0x8F, 0x88, 0x81, 0x86, 0x93, 0x94, 0x9D, 0x9A,
    0x27, 0x20, 0x29, 0x2E, 0x3B, 0x3C, 0x35, 0x32, 0x1F, 0x18, 0x11, 0x16,
    0x03, 0x04, 0x0D, 0x0A, 0x57, 0x50, 0x59, 0x5E, 0x4B, 0x4C, 0x45, 0x42,
    0x6F, 0x68, 0x61, 0x66, 0x73, 0x74, 0x7D, 0x7A, 0x89, 0x8E, 0x87, 0x80,
    0x95, 0x92, 0x9B, 0x9C, 0xB1, 0xB6, 0xBF, 0xB8, 0xAD, 0xAA, 0xA3, 0xA4,
    0xF9, 0xFE, 0xF7, 0xF0, 0xE5, 0xE2, 0xEB, 0xEC, 0xC1, 0xC6, 0xCF, 0xC8,
    0xDD, 0xDA, 0xD3, 0xD4, 0x69, 0x6E, 0x67, 0x60, 0x75, 0x72, 0x7B, 0x7C,
    0x51, 0x56, 0x5F, 0x58, 0x4D, 0x4A, 0x43, 0x44, 0x19, 0x1E, 0x17, 0x10,
    0x05, 0x02, 0x0B, 0x0C, 0x21, 0x26, 0x2F, 0x28, 0x3D, 0x3A, 0x33, 0x34,
    0x4E, 0x49, 0x40, 0x47, 0x52, 0x55, 0x5C, 0x5B, 0x76, 0x71, 0x78, 0x7F,
    0x6A, 0x6D, 0x64, 0x63, 0x3E, 0x39, 0x30, 0x37, 0x22, 0x25, 0x2C, 0x2B,
    0x06, 0x01, 0x08, 0x0F, 0x1A, 0x1D, 0x14, 0x13, 0xAE, 0xA9, 0xA0, 0xA7,
    0xB2, 0xB5, 0xBC, 0xBB, 0x96, 0x91, 0x98, 0x9F, 0x8A, 0x8D, 0x84, 0x83,
    0xDE, 0xD9, 0xD0, 0xD7, 0xC2, 0xC5, 0xCC, 0xCB, 0xE6, 0xE1, 0xE8, 0xEF,
    0xFA, 0xFD, 0xF4, 0xF3};

uint8_t
weft_crc8(const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    uint8_t crc = 0;
    while (len--)
        crc = crc8_table[crc ^ *p++];
    return crc;
}

size_t
weft_cobs_encode(uint8_t *out, size_t out_cap, const uint8_t *in, size_t len)
{
    if (out_cap < 1)
        return 0;
    size_t write = 1;    /* out[0] is the first code byte */
    size_t code_idx = 0; /* position of the code byte for the current block */
    uint8_t code = 1;

    for (size_t read = 0; read < len; read++) {
        const uint8_t b = in[read];
        if (b == 0) {
            out[code_idx] = code;
            code = 1;
            code_idx = write++;
            if (write > out_cap)
                return 0;
            continue;
        }
        if (write >= out_cap)
            return 0;
        out[write++] = b;
        code++;
        if (code == 0xFF && read + 1 < len) {
            /* 254 non-zero bytes: close the block without an implicit zero and
             * open the next one (only if more input follows) */
            out[code_idx] = code;
            code = 1;
            code_idx = write++;
            if (write > out_cap)
                return 0;
        }
    }
    out[code_idx] = code;
    return write;
}

bool
weft_cobs_decode(
    const uint8_t *in,
    size_t len,
    uint8_t *out,
    size_t out_cap,
    size_t *out_len)
{
    size_t read = 0, write = 0;
    while (read < len) {
        const uint8_t code = in[read++];
        if (code == 0)
            return false;
        for (uint8_t i = 1; i < code; i++) {
            if (read >= len || in[read] == 0 || write >= out_cap)
                return false;
            out[write++] = in[read++];
        }
        if (code != 0xFF && read < len) {
            if (write >= out_cap)
                return false;
            out[write++] = 0;
        }
    }
    *out_len = write;
    return true;
}

size_t
weft_frame_encode(
    uint8_t *out,
    size_t out_cap,
    uint8_t type,
    uint8_t seq,
    const void *payload,
    uint16_t len)
{
    if (len > WEFT_MAX_PAYLOAD)
        return 0;
    if (len > 0 && payload == NULL)
        return 0;
    if (out_cap < 3)
        return 0;

    uint8_t raw[WEFT_MAX_RAW];
    raw[0] = type;
    raw[1] = seq;
    if (len > 0)
        memcpy(&raw[2], payload, len);
    const size_t raw_len = 2u + len;
    raw[raw_len] = weft_crc8(raw, raw_len);

    /* leading delimiter: terminates any garbage that may precede this frame */
    out[0] = 0;
    const size_t n = weft_cobs_encode(&out[1], out_cap - 2, raw, raw_len + 1);
    if (n == 0)
        return 0;
    out[n + 1] = 0; /* trailing delimiter */
    return n + 2;
}

void
weft_decoder_init(weft_decoder *d)
{
    memset(d, 0, sizeof(*d));
}

bool
weft_decoder_push(weft_decoder *d, uint8_t byte)
{
    if (byte != 0) {
        if (d->enc_len < WEFT_MAX_FRAME)
            d->enc[d->enc_len++] = byte;
        else
            d->overflow = true;
        return false;
    }

    /* delimiter: the collected bytes form one frame candidate */
    const uint16_t n = d->enc_len;
    const bool overflow = d->overflow;
    d->enc_len = 0;
    d->overflow = false;

    if (n == 0)
        return false; /* idle delimiter, e.g. a flush byte */
    if (overflow) {
        d->framing_errors++;
        return false;
    }

    size_t raw_len = 0;
    if (!weft_cobs_decode(d->enc, n, d->raw, sizeof(d->raw), &raw_len)
        || raw_len < 3) {
        d->framing_errors++;
        return false;
    }
    if (weft_crc8(d->raw, raw_len - 1) != d->raw[raw_len - 1]) {
        d->crc_errors++;
        return false;
    }

    d->type = d->raw[0];
    d->seq = d->raw[1];
    d->len = (uint16_t)(raw_len - 3);
    d->payload = &d->raw[2];
    d->frames++;
    return true;
}
