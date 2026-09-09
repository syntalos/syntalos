/*
 * Copyright (C) 2026 Matthias Klumpp <matthias@tenstral.net>
 *
 * Licensed under the GNU Lesser General Public License Version 3
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published by
 * the Free Software Foundation, either version 3 of the license, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace Syntalos
{

/**
 * @brief NTP-style filter for Weft ping/pong exchanges.
 *
 * Every exchange yields the host send time t1, the host receive time t4 and the device
 * receive/transmit times. The round-trip time (minus the device turnaround) tells how
 * congested the USB link was; exchanges that took much longer than the best ones seen
 * recently are rejected, since their midpoint estimate is biased by asymmetric delays.
 *
 * Accepted samples provide a robust estimate of the device->host clock offset used until
 * the SecondaryClockSynchronizer has finished its calibration.
 * Host times are opaque: use the same clock consistently (absolute or run-relative).
 */
class WeftClockSync
{
public:
    struct Sample {
        int64_t hostMidUs; /// (t1 + t4) / 2
        int64_t devMidUs;  /// (t_rx + t_tx) / 2
        int64_t rttUs;     /// round trip without the device turnaround
        int64_t offsetUs;  /// devMidUs - hostMidUs
    };

    explicit WeftClockSync(size_t windowSize = 64);

    void reset();

    /**
     * @brief Evaluate one exchange.
     * @return The sample if it passed the congestion filter, or nothing if it was rejected.
     */
    std::optional<Sample> addExchange(int64_t t1HostUs, int64_t t4HostUs, int64_t tRxDevUs, int64_t tTxDevUs);

    /** True once enough samples were accepted for offsetUs() to be meaningful. */
    bool hasEstimate() const;

    /** Median device→host offset (device time minus host time) of the accepted window. */
    int64_t offsetUs() const;

    int64_t minRttUs() const
    {
        return m_minRtt;
    }
    size_t acceptedCount() const
    {
        return m_accepted;
    }
    size_t rejectedCount() const
    {
        return m_rejected;
    }

private:
    size_t m_window;
    std::vector<int64_t> m_offsets;
    size_t m_next{0};
    bool m_full{false};
    int64_t m_minRtt{-1};
    size_t m_accepted{0};
    size_t m_rejected{0};
};

} // namespace Syntalos
