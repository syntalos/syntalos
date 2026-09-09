/*
 * Copyright (C) 2026 Matthias Klumpp <matthias@tenstral.net>
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

/**
 * Weft frame codec: COBS framing, CRC-8 and an incremental decoder.
 * Plain C without dynamic allocation, shared by the firmware and the host module.
 *
 * A frame is [TYPE, SEQ, PAYLOAD..., CRC8] encoded with COBS (Consistent Overhead Byte
 * Stuffing) and delimited by 0x00 bytes before and after. Since no byte inside a frame can
 * be zero, any zero byte is an unambiguous frame boundary: a receiver that starts listening
 * in the middle of a stream, or after garbage, is in sync again at the next zero byte, and
 * the leading delimiter makes sure preceding garbage never merges into a frame.
 */

#ifndef WEFT_FRAME_H
#define WEFT_FRAME_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "weft_protocol.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * CRC-8 with polynomial 0x07 and initial value 0x00 (CRC-8/SMBUS style, no reflection).
 */
uint8_t weft_crc8(const void *data, size_t len);

/**
 * COBS-encode @p len bytes from @p in into @p out (without the terminating zero).
 * @return the number of bytes written, or 0 if @p out is too small.
 */
size_t weft_cobs_encode(uint8_t *out, size_t out_cap, const uint8_t *in, size_t len);

/**
 * COBS-decode @p len bytes (without the terminating zero).
 * @return true on success with the decoded length in @p out_len; false on malformed input.
 */
bool weft_cobs_decode(const uint8_t *in, size_t len, uint8_t *out, size_t out_cap, size_t *out_len);

/**
 * Encode a complete frame (including both delimiter bytes) into @p out.
 *
 * @return the number of bytes written, or 0 if the output buffer is too small or the
 *         payload exceeds WEFT_MAX_PAYLOAD. WEFT_ENCODED_MAX(len) bytes always suffice.
 */
size_t weft_frame_encode(uint8_t *out, size_t out_cap, uint8_t type, uint8_t seq, const void *payload, uint16_t len);

/**
 * Incremental frame decoder.
 *
 * Feed bytes one at a time with weft_decoder_push(). When it returns true, a complete
 * frame with a valid CRC is available in type/seq/len/payload until the next push.
 * Malformed or oversized frames are counted and dropped; the next zero byte resyncs.
 */
typedef struct weft_decoder {
    uint8_t type;
    uint8_t seq;
    uint16_t len;
    const uint8_t *payload; /* points into raw[] */

    uint32_t frames;
    uint32_t crc_errors;
    uint32_t framing_errors;

    /* private */
    uint16_t enc_len;
    bool overflow;
    uint8_t enc[WEFT_MAX_FRAME];
    uint8_t raw[WEFT_MAX_RAW];
} weft_decoder;

void weft_decoder_init(weft_decoder *d);
bool weft_decoder_push(weft_decoder *d, uint8_t byte);

#ifdef __cplusplus
}
#endif

#endif /* WEFT_FRAME_H */
