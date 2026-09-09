/*
 * Copyright (C) 2026 Matthias Klumpp <matthias@tenstral.net>
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

/**
 * Weft wire protocol - shared between the Pico firmware and the Syntalos weft-io module.
 *
 * Framing (all integers little-endian):
 *
 *   0x00  [ TYPE u8 | SEQ u8 | PAYLOAD[len] | CRC8 ]  --COBS-->  ...bytes...  0x00
 *
 * The frame body is COBS-encoded (Consistent Overhead Byte Stuffing) and enclosed in
 * zero bytes, so a zero byte is always a frame boundary: a receiver resyncs at the next
 * one after any garbage, and garbage can never merge into the frame that follows it. CRC-8 (poly 0x07, init 0x00)
 * covers TYPE, SEQ and PAYLOAD. The transport (USB CDC-ACM) is reliable; the CRC only guards against stale bytes and
 * programming errors. A lone 0x00 is a harmless "flush" byte.
 *
 * Sessions: STREAM_START opens a session, RESET or stopping all streams closes it.
 * If the host closes the port (DTR drop) while a session is active, the board resets
 * all pins to a safe state. Outside a session, opening/closing the port does nothing,
 * so other programs probing the port cannot disturb a configured board.
 *
 * SEQ is chosen by the host for requests and echoed in ACK/NACK/PONG and other
 * direct replies. Unsolicited device messages carry a rolling device counter.
 *
 * Device timestamps (t_*_us) are microseconds since device boot, taken from the
 * 1 MHz hardware timer, which is derived from the crystal oscillator.
 */

#ifndef WEFT_PROTOCOL_H
#define WEFT_PROTOCOL_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define WEFT_PROTO_VERSION_MAJOR 1
#define WEFT_PROTO_VERSION_MINOR 0

#define WEFT_MAX_PAYLOAD 1024
/* unencoded frame body: TYPE + SEQ + payload + CRC */
#define WEFT_MAX_RAW (WEFT_MAX_PAYLOAD + 3)
/* COBS adds one byte per 254, plus the two delimiter zeros */
#define WEFT_ENCODED_MAX(payload_len) ((payload_len) + 3 + 1 + ((payload_len) + 3) / 254 + 2)
#define WEFT_MAX_FRAME                WEFT_ENCODED_MAX(WEFT_MAX_PAYLOAD)

#define WEFT_USB_VID     0x2E8A
#define WEFT_USB_PID     0x000A
#define WEFT_USB_PRODUCT "Syntalos Weft"

#define WEFT_PACKED __attribute__((packed))

/* Message types */
enum weft_msg_type {
    WEFT_MSG_NONE = 0x00,

    /* host -> device */
    WEFT_MSG_IDENT_REQ = 0x01,
    WEFT_MSG_RESET = 0x02, /* payload: weft_msg_reset */
    WEFT_MSG_SET_PIN_MODE = 0x03,
    WEFT_MSG_SET_ADC = 0x04,
    WEFT_MSG_WRITE_DIGITAL = 0x05,
    WEFT_MSG_WRITE_PWM = 0x06,
    WEFT_MSG_PULSE_DIGITAL = 0x07,
    WEFT_MSG_PULSE_PWM = 0x08,
    WEFT_MSG_READ_ANALOG_ONCE = 0x09,
    WEFT_MSG_PING = 0x0A,
    WEFT_MSG_STREAM_START = 0x0B,
    WEFT_MSG_STREAM_STOP = 0x0C,
    WEFT_MSG_READ_DIGITAL_ONCE = 0x0D,
    WEFT_MSG_REBOOT_BOOTSEL = 0x0E, /* reboot into the USB bootloader (payload: weft_msg_reset) */

    /* device -> host */
    WEFT_MSG_IDENT_REPLY = 0x80,
    WEFT_MSG_ACK = 0x81,
    WEFT_MSG_NACK = 0x82,
    WEFT_MSG_DIGITAL_EVENT = 0x83,
    WEFT_MSG_ADC_BLOCK = 0x84,
    WEFT_MSG_ADC_ONCE = 0x85,
    WEFT_MSG_PONG = 0x86,
    WEFT_MSG_LOG = 0x87,
    WEFT_MSG_EVENT_OVERFLOW = 0x88,
};

enum weft_error {
    WEFT_ERR_OK = 0,
    WEFT_ERR_BAD_PIN = 1,
    WEFT_ERR_BAD_MODE = 2,
    WEFT_ERR_PIN_NOT_OUTPUT = 3,
    WEFT_ERR_PIN_NOT_PWM = 4,
    WEFT_ERR_PIN_NOT_ADC = 5,
    WEFT_ERR_BAD_RATE = 6,
    WEFT_ERR_PWM_SLICE_CONFLICT = 7,
    WEFT_ERR_NO_ALARM_SLOT = 8,
    WEFT_ERR_BAD_LENGTH = 9,
    WEFT_ERR_UNKNOWN_TYPE = 10,
    WEFT_ERR_NOT_SUPPORTED = 11,
    WEFT_ERR_BUSY = 12,
    WEFT_ERR_BAD_VALUE = 13,
};

enum weft_pin_mode {
    WEFT_PIN_UNUSED = 0,
    WEFT_PIN_DIN = 1,          /* digital input, no pull */
    WEFT_PIN_DIN_PULLUP = 2,   /* digital input with pull-up */
    WEFT_PIN_DIN_PULLDOWN = 3, /* digital input with pull-down */
    WEFT_PIN_DOUT = 4,         /* digital output */
    WEFT_PIN_AIN = 5,          /* analog input (ADC-capable pins only) */
    WEFT_PIN_PWM = 6,          /* PWM output */
    WEFT_PIN_MODE_LAST = WEFT_PIN_PWM
};

/* flags for WEFT_MSG_SET_PIN_MODE (inputs only) */
enum weft_pin_flag {
    WEFT_PINF_REPORT_RISING = 1u << 0,
    WEFT_PINF_REPORT_FALLING = 1u << 1,
    WEFT_PINF_REPORT_INITIAL = 1u << 2, /* emit a snapshot event right after configuration */
};

/* flags in weft_msg_digital_event.flags */
enum weft_event_flag {
    WEFT_EVF_SNAPSHOT = 1u << 0,        /* not an edge, but a requested level snapshot */
    WEFT_EVF_OVERFLOW_BEFORE = 1u << 1, /* events were lost before this one */
};

/* stream selection mask for STREAM_START / STREAM_STOP */
enum weft_stream_mask {
    WEFT_STREAM_DIGITAL = 1u << 0,
    WEFT_STREAM_ADC = 1u << 1,
    WEFT_STREAM_ALL = WEFT_STREAM_DIGITAL | WEFT_STREAM_ADC
};

enum weft_chip {
    WEFT_CHIP_UNKNOWN = 0,
    WEFT_CHIP_RP2040 = 1,
    WEFT_CHIP_RP2350A = 2,
    WEFT_CHIP_RP2350B = 3,
};

enum weft_log_level {
    WEFT_LOG_DEBUG = 0,
    WEFT_LOG_INFO = 1,
    WEFT_LOG_WARNING = 2,
    WEFT_LOG_ERROR = 3,
};

/*
 * Host -> device payloads
 */

typedef struct WEFT_PACKED {
    uint8_t pin;
    uint8_t mode;  /* weft_pin_mode */
    uint8_t flags; /* weft_pin_flag (inputs) */
    uint8_t _pad;
    /* inputs: debounce time in µs (0 = none); PWM: frequency in Hz (0 = default) */
    uint32_t param;
} weft_msg_set_pin_mode;

typedef struct WEFT_PACKED {
    uint16_t channel_mask;  /* ADC channels (bit n = channel n = GPIO adc_base_pin + n) */
    uint16_t block_samples; /* samples per block (all channels), multiple of channel count; 0 = auto */
    uint32_t period_ns;     /* sampling period per channel in ns */
} weft_msg_set_adc;

typedef struct WEFT_PACKED {
    uint8_t pin;
    uint8_t level;
    uint16_t _pad;
    uint64_t exec_at_us; /* device time to execute at; 0 = immediately */
} weft_msg_write_digital;

typedef struct WEFT_PACKED {
    uint8_t pin;
    uint8_t _pad;
    uint16_t duty;    /* 0..65535 */
    uint32_t freq_hz; /* 0 = keep current slice frequency */
    uint64_t exec_at_us;
} weft_msg_write_pwm;

typedef struct WEFT_PACKED {
    uint8_t pin;
    uint8_t level; /* level during the pulse; the inverse is restored afterwards */
    uint16_t _pad;
    uint32_t duration_us;
    uint64_t exec_at_us;
} weft_msg_pulse_digital;

typedef struct WEFT_PACKED {
    uint8_t pin;
    uint8_t _pad;
    uint16_t duty; /* duty during the pulse; previous duty is restored afterwards */
    uint32_t duration_us;
    uint64_t exec_at_us;
} weft_msg_pulse_pwm;

typedef struct WEFT_PACKED {
    uint8_t channel;
} weft_msg_read_analog_once;

typedef struct WEFT_PACKED {
    uint8_t pin;
} weft_msg_read_digital_once;

typedef struct WEFT_PACKED {
    uint64_t t1_host_us; /* opaque host timestamp, echoed in PONG */
} weft_msg_ping;

typedef struct WEFT_PACKED {
    uint8_t mask; /* weft_stream_mask */
} weft_msg_stream;

/*
 * RESET and REBOOT_BOOTSEL have drastic effects, so they carry a magic value in
 * addition to the CRC: a stray frame that happens to decode can never trigger them.
 */
#define WEFT_RESET_MAGIC 0x54464557u /* "WEFT" */

typedef struct WEFT_PACKED {
    uint32_t magic; /* WEFT_RESET_MAGIC */
} weft_msg_reset;

/*
 * Device -> host payloads
 */

typedef struct WEFT_PACKED {
    uint8_t proto_major;
    uint8_t proto_minor;
    uint8_t fw_major;
    uint8_t fw_minor;
    uint8_t fw_patch;
    uint8_t chip; /* weft_chip */
    uint8_t gpio_count;
    uint8_t adc_channel_count;     /* including the internal temperature channel */
    uint16_t adc_ext_channel_mask; /* channels that map to external pins */
    uint16_t pwm_slices;
    uint16_t max_payload;
    uint8_t adc_base_pin;
    uint8_t _pad;
    uint8_t unique_id[8];
    char board[16]; /* NUL-padded board name, e.g. "pico2" */
    uint32_t sys_clock_hz;
    uint64_t reserved_pin_mask; /* pins the firmware refuses to configure */
} weft_msg_ident_reply;

typedef struct WEFT_PACKED {
    uint8_t req_seq;
    uint8_t req_type;
} weft_msg_ack;

typedef struct WEFT_PACKED {
    uint8_t req_seq;
    uint8_t req_type;
    uint8_t error; /* weft_error */
    uint8_t _pad;
} weft_msg_nack;

typedef struct WEFT_PACKED {
    uint8_t pin;
    uint8_t level;
    uint8_t flags; /* weft_event_flag */
    uint8_t _pad;
    uint64_t t_us;
} weft_msg_digital_event;

/* followed by sample_count × uint16_t, channel-interleaved in ascending channel order */
typedef struct WEFT_PACKED {
    uint16_t channel_mask;
    uint16_t sample_count;
    uint32_t period_ns;      /* actual per-channel sampling period */
    uint64_t t_first_us;     /* device time of the first sample row */
    uint16_t dropped_blocks; /* blocks lost since the previous transmitted block */
    uint16_t _pad;
} weft_msg_adc_block_hdr;

#define WEFT_ADC_MAX_BLOCK_SAMPLES ((WEFT_MAX_PAYLOAD - sizeof(weft_msg_adc_block_hdr)) / 2)

typedef struct WEFT_PACKED {
    uint8_t req_seq;
    uint8_t channel;
    uint16_t value;
    uint64_t t_us;
} weft_msg_adc_once;

typedef struct WEFT_PACKED {
    uint64_t t1_host_us;
    uint64_t t_rx_us; /* device time when the PING was fully received */
    uint64_t t_tx_us; /* device time right before the PONG was sent */
} weft_msg_pong;

/* followed by the message text (not NUL-terminated) */
typedef struct WEFT_PACKED {
    uint8_t level; /* weft_log_level */
} weft_msg_log_hdr;

typedef struct WEFT_PACKED {
    uint32_t lost_count;
} weft_msg_event_overflow;

/* compile-time layout checks */
#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L || defined(__cplusplus)
#ifdef __cplusplus
#define WEFT_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#else
#define WEFT_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#endif
WEFT_STATIC_ASSERT(sizeof(weft_msg_set_pin_mode) == 8, "set_pin_mode size");
WEFT_STATIC_ASSERT(sizeof(weft_msg_set_adc) == 8, "set_adc size");
WEFT_STATIC_ASSERT(sizeof(weft_msg_write_digital) == 12, "write_digital size");
WEFT_STATIC_ASSERT(sizeof(weft_msg_write_pwm) == 16, "write_pwm size");
WEFT_STATIC_ASSERT(sizeof(weft_msg_pulse_digital) == 16, "pulse_digital size");
WEFT_STATIC_ASSERT(sizeof(weft_msg_pulse_pwm) == 16, "pulse_pwm size");
WEFT_STATIC_ASSERT(sizeof(weft_msg_ping) == 8, "ping size");
WEFT_STATIC_ASSERT(sizeof(weft_msg_reset) == 4, "reset size");
WEFT_STATIC_ASSERT(sizeof(weft_msg_ident_reply) == 52, "ident_reply size");
WEFT_STATIC_ASSERT(sizeof(weft_msg_ack) == 2, "ack size");
WEFT_STATIC_ASSERT(sizeof(weft_msg_nack) == 4, "nack size");
WEFT_STATIC_ASSERT(sizeof(weft_msg_digital_event) == 12, "digital_event size");
WEFT_STATIC_ASSERT(sizeof(weft_msg_adc_block_hdr) == 20, "adc_block_hdr size");
WEFT_STATIC_ASSERT(sizeof(weft_msg_adc_once) == 12, "adc_once size");
WEFT_STATIC_ASSERT(sizeof(weft_msg_pong) == 24, "pong size");
WEFT_STATIC_ASSERT(sizeof(weft_msg_event_overflow) == 4, "event_overflow size");
#endif

#ifdef __cplusplus
}
#endif

#endif /* WEFT_PROTOCOL_H */
