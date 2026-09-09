/*
 * Copyright (C) 2026 Matthias Klumpp <matthias@tenstral.net>
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

/**
 * ADC timing helpers shared by the firmware and the host, so both sides agree exactly
 * on the sampling period the hardware will actually produce.
 *
 * The RP2040/RP2350 ADC is clocked at 48 MHz and needs 96 cycles per conversion. In
 * free-running mode its 16.8 fixed-point divider sets the conversion period to
 * (INT + FRAC/256 + 1) cycles. Channels are converted round-robin, so the per-channel
 * period is nchan conversions. Below the divider's range the firmware falls back to a
 * timer-driven mode with whole-microsecond periods.
 */

#ifndef WEFT_ADC_H
#define WEFT_ADC_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define WEFT_ADC_CLOCK_HZ            48000000u
#define WEFT_ADC_MIN_CYCLES          96u
#define WEFT_ADC_MAX_DIV_REG         0xFFFFFFu /* INT 0xFFFF, FRAC 0xFF */
#define WEFT_ADC_TIMER_MIN_PERIOD_US 100u

typedef struct {
    bool valid;         /* false if the rate is too high for the ADC */
    bool use_dma;       /* free-running ADC + DMA (true) or timer-paced conversions (false) */
    uint32_t div_reg;   /* ADC divider register value (DMA mode) */
    uint32_t period_us; /* per-row period in µs (timer mode) */
    uint32_t period_ns; /* actual per-channel sampling period in ns */
} weft_adc_timing;

/**
 * Compute the acquisition parameters for a requested per-channel period.
 */
static inline weft_adc_timing weft_adc_timing_for(uint32_t requested_period_ns, unsigned nchan)
{
    weft_adc_timing t = {false, false, 0, 0, 0};
    if (nchan == 0 || requested_period_ns == 0)
        return t;

    /* conversion period in 1/256 cycles: 48e6 * period_ns * 256 / (1e9 * nchan) */
    const uint64_t num = 12288ull * requested_period_ns;
    const uint64_t den = 1000ull * nchan;
    const uint64_t cyc256 = (num + den / 2) / den;
    if (cyc256 < (uint64_t)WEFT_ADC_MIN_CYCLES * 256u)
        return t; /* faster than the ADC can convert */

    if (cyc256 - 256u <= WEFT_ADC_MAX_DIV_REG) {
        t.use_dma = true;
        t.div_reg = (uint32_t)(cyc256 - 256u);
        /* period_ns = cyc256 * nchan * 1000 / 12288, rounded */
        const uint64_t pn = cyc256 * nchan * 1000ull;
        t.period_ns = (uint32_t)((pn + 6144u) / 12288u);
    } else {
        uint32_t period_us = (requested_period_ns + 500u) / 1000u;
        if (period_us < WEFT_ADC_TIMER_MIN_PERIOD_US)
            period_us = WEFT_ADC_TIMER_MIN_PERIOD_US;
        t.use_dma = false;
        t.period_us = period_us;
        t.period_ns = period_us * 1000u;
    }
    t.valid = true;
    return t;
}

#ifdef __cplusplus
}
#endif

#endif /* WEFT_ADC_H */
