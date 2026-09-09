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

#include <QtTest>
#include <random>

#include "weft_adc.h"
#include "weft_frame.h"
#include "weft_protocol.h"
#include "weftclocksync.h"

using namespace Syntalos;

/**
 * Tests for the host side of the Weft link: the ping/pong clock filter, plus a smoke test of
 * the vendored protocol codec copy in modules/weft-io/protocol/. The codec itself is tested
 * thoroughly in the Weft firmware repository (https://github.com/syntalos/weft, tests/).
 */
class TestWeftProtocol : public QObject
{
    Q_OBJECT
private slots:
    void vendoredCodecRoundTrip()
    {
        // guards against a broken or mismatched vendored copy of the codec
        QCOMPARE(WEFT_PROTO_VERSION_MAJOR, 1);
        QCOMPARE(weft_crc8("123456789", 9), 0xF4);
        QCOMPARE(sizeof(weft_msg_ident_reply), 52u);
        QCOMPARE(sizeof(weft_msg_pong), 24u);

        weft_decoder dec;
        weft_decoder_init(&dec);
        uint8_t frame[WEFT_MAX_FRAME];
        const weft_msg_pong pong{0x1122334455667788ull, 1000, 1003};
        const size_t n = weft_frame_encode(frame, sizeof(frame), WEFT_MSG_PONG, 200, &pong, sizeof(pong));
        QVERIFY(n > 0 && n <= static_cast<size_t>(WEFT_ENCODED_MAX(sizeof(pong))));
        // junk before the frame must not disturb it
        for (auto b : {'A', 'T', '\r', '\n'})
            QVERIFY(!weft_decoder_push(&dec, static_cast<uint8_t>(b)));
        bool done = false;
        for (size_t i = 0; i < n; i++)
            done = weft_decoder_push(&dec, frame[i]);
        QVERIFY(done);
        QCOMPARE(dec.type, WEFT_MSG_PONG);
        QCOMPARE(dec.seq, 200);
        QCOMPARE(dec.len, sizeof(pong));
        weft_msg_pong back;
        memcpy(&back, dec.payload, sizeof(back));
        QCOMPARE(back.t_tx_us, pong.t_tx_us);

        const auto t = weft_adc_timing_for(1000000, 2);
        QVERIFY(t.valid && t.use_dma);
        QCOMPARE(t.period_ns, 1000000u);
    }

    void clockSyncFilter()
    {
        WeftClockSync sync(32);
        QVERIFY(!sync.hasEstimate());

        std::mt19937 rng(7);
        std::normal_distribution<double> jitter(0.0, 20.0);
        const int64_t trueOffset = 123456789; // device - host
        int64_t host = 5000000;
        int accepted = 0;
        for (int i = 0; i < 200; i++) {
            const int64_t oneWay = 200 + static_cast<int64_t>(std::abs(jitter(rng)));
            const int64_t t1 = host;
            const int64_t tRx = t1 + oneWay + trueOffset;
            const int64_t tTx = tRx + 2;
            const int64_t t4 = tTx - trueOffset + oneWay;
            if (sync.addExchange(t1, t4, tRx, tTx).has_value())
                accepted++;
            host += 100000;
        }
        QVERIFY(sync.hasEstimate());
        QVERIFY(accepted > 150);
        QVERIFY2(
            std::abs(sync.offsetUs() - trueOffset) < 40,
            qPrintable(QStringLiteral("offset error %1 µs").arg(sync.offsetUs() - trueOffset)));

        // a congested exchange (much longer RTT, asymmetric) is rejected
        const size_t rejectedBefore = sync.rejectedCount();
        const int64_t t1 = host;
        const int64_t tRx = t1 + 200 + trueOffset;
        const int64_t tTx = tRx + 2;
        const int64_t t4 = tTx - trueOffset + 3000; // 3 ms return path
        QVERIFY(!sync.addExchange(t1, t4, tRx, tTx).has_value());
        QCOMPARE(sync.rejectedCount(), rejectedBefore + 1);

        // negative round trips are impossible and rejected
        QVERIFY(!sync.addExchange(1000, 900, 5, 6).has_value());
    }
};

QTEST_MAIN(TestWeftProtocol)
#include "test-weft-protocol.moc"
