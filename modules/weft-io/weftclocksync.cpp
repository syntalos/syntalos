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

#include "weftclocksync.h"

#include <algorithm>

namespace Syntalos
{

// exchanges slower than this are always considered congested
static constexpr int64_t MAX_ACCEPTABLE_RTT_US = 5000;
// slack allowed above the best round trip seen (relative and absolute)
static constexpr int64_t RTT_SLACK_ABS_US = 150;
// the best-RTT reference is allowed to creep up by this much per exchange,
// so a permanent change of link conditions does not reject everything forever
static constexpr int64_t MIN_RTT_DECAY_US = 2;
// accept the first few exchanges unfiltered to seed the estimate
static constexpr size_t SEED_SAMPLES = 3;

WeftClockSync::WeftClockSync(size_t windowSize)
    : m_window(windowSize < 4 ? 4 : windowSize)
{
    m_offsets.reserve(m_window);
}

void WeftClockSync::reset()
{
    m_offsets.clear();
    m_next = 0;
    m_full = false;
    m_minRtt = -1;
    m_accepted = 0;
    m_rejected = 0;
}

std::optional<WeftClockSync::Sample> WeftClockSync::addExchange(
    int64_t t1HostUs,
    int64_t t4HostUs,
    int64_t tRxDevUs,
    int64_t tTxDevUs)
{
    const int64_t turnaround = tTxDevUs - tRxDevUs;
    const int64_t rtt = (t4HostUs - t1HostUs) - turnaround;
    if (rtt < 0 || turnaround < 0 || rtt > MAX_ACCEPTABLE_RTT_US) {
        m_rejected++;
        return std::nullopt;
    }

    if (m_minRtt < 0)
        m_minRtt = rtt;
    else
        m_minRtt = std::min(rtt, m_minRtt + MIN_RTT_DECAY_US);

    if (m_accepted >= SEED_SAMPLES) {
        const int64_t limit = std::max(m_minRtt + m_minRtt / 2, m_minRtt + RTT_SLACK_ABS_US);
        if (rtt > limit) {
            m_rejected++;
            return std::nullopt;
        }
    }

    Sample s;
    s.hostMidUs = t1HostUs + (t4HostUs - t1HostUs) / 2;
    s.devMidUs = tRxDevUs + turnaround / 2;
    s.rttUs = rtt;
    s.offsetUs = s.devMidUs - s.hostMidUs;

    if (m_offsets.size() < m_window) {
        m_offsets.push_back(s.offsetUs);
    } else {
        m_offsets[m_next] = s.offsetUs;
        m_full = true;
    }
    m_next = (m_next + 1) % m_window;
    m_accepted++;
    return s;
}

bool WeftClockSync::hasEstimate() const
{
    return m_accepted >= SEED_SAMPLES;
}

int64_t WeftClockSync::offsetUs() const
{
    if (m_offsets.empty())
        return 0;
    std::vector<int64_t> sorted(m_offsets);
    std::sort(sorted.begin(), sorted.end());
    const size_t n = sorted.size();
    if (n % 2 == 1)
        return sorted[n / 2];
    return (sorted[n / 2 - 1] + sorted[n / 2]) / 2;
}

} // namespace Syntalos
