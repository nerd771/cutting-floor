// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QtGlobal>
#include <array>

namespace cf {

struct HistogramData {
    std::array<quint32, 256> r{};
    std::array<quint32, 256> g{};
    std::array<quint32, 256> b{};
    std::array<quint32, 256> luma{};
    double shadowClipped = 0.0;    // fraction 0..1 of sampled pixels with luma <= 1
    double highlightClipped = 0.0; // fraction 0..1 of sampled pixels with luma >= 254
    quint64 samples = 0;
    bool empty = true;

    void clear()
    {
        r.fill(0);
        g.fill(0);
        b.fill(0);
        luma.fill(0);
        shadowClipped = 0.0;
        highlightClipped = 0.0;
        samples = 0;
        empty = true;
    }
};

} // namespace cf
