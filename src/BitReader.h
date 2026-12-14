// SPDX-License-Identifier: GPL-3.0-only
// Part of MCU Studio. See LICENSE and THIRD-PARTY-NOTICES.md.

// Reading entropy-coded data bit by bit: Huffman tables, the unstuffed stream
// of a scan, and a reader over it. Internal to the bitstream and progressive
// decoders, which share it.
#pragma once

#include <QByteArray>
#include <QVector>

#include <algorithm>
#include <array>

#include <jpeglib.h>

#include "JpegStructure.h"

namespace bitio {

// ---------------------------------------------------------------------------
// Huffman tables
// ---------------------------------------------------------------------------

struct Huff {
    bool present = false;
    // The classic decoding tables (JPEG Annex F.2.2.3): for each code length,
    // the largest code of that length and where its values start.
    std::array<int, 18> maxcode{};
    std::array<int, 17> valptr{};
    std::array<int, 17> mincode{};
    std::array<quint8, 256> vals{};

    void build(const quint8 bits[17], const quint8 *values, int count)
    {
        present = true;
        int code = 0, k = 0;
        for (int l = 1; l <= 16; ++l) {
            valptr[l] = k;
            mincode[l] = code;
            code += bits[l];
            k += bits[l];
            maxcode[l] = bits[l] ? code - 1 : -1;
            code <<= 1;
        }
        maxcode[17] = 0x7FFFFFFF;
        for (int i = 0; i < count && i < 256; ++i)
            vals[i] = values[i];
    }
};

// Zigzag position -> natural (row-major) index.
inline constexpr int kNatural[64] = {
    0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,
    12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6,  7,  14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};

inline void standardTables(Huff dc[4], Huff ac[4])
{
    // libjpeg's own copy of Annex K's tables, which is what a decoder falls
    // back on when a file (Motion JPEG, mostly) carries none.
    jpeg_compress_struct c;
    jpeg_error_mgr e;
    c.err = jpeg_std_error(&e);
    jpeg_create_compress(&c);
    c.in_color_space = JCS_RGB;
    c.input_components = 3;
    jpeg_set_defaults(&c);
    for (int i = 0; i < 2; ++i) {
        if (const JHUFF_TBL *t = c.dc_huff_tbl_ptrs[i]) {
            int n = 0;
            for (int l = 1; l <= 16; ++l)
                n += t->bits[l];
            dc[i].build(t->bits, t->huffval, n);
        }
        if (const JHUFF_TBL *t = c.ac_huff_tbl_ptrs[i]) {
            int n = 0;
            for (int l = 1; l <= 16; ++l)
                n += t->bits[l];
            ac[i].build(t->bits, t->huffval, n);
        }
    }
    jpeg_destroy_compress(&c);
}

// ---------------------------------------------------------------------------
// The unstuffed stream
// ---------------------------------------------------------------------------

struct Rst {
    qsizetype raw; // raw byte index the marker sits in front of
    int number;
};

struct Raw {
    qsizetype stoppedAt = 0; // file offset where reading stopped
    QByteArray bytes;
    QVector<qsizetype> fileOffset; // per raw byte
    QVector<Rst> rsts;

    qint64 bits() const { return qint64(bytes.size()) * 8; }
    // Raw byte index of file offset `at`, or -1 if `at` is not a data byte.
    qsizetype rawIndexOf(qsizetype at) const
    {
        auto it = std::lower_bound(fileOffset.begin(), fileOffset.end(), at);
        if (it == fileOffset.end() || *it != at)
            return -1;
        return it - fileOffset.begin();
    }
    int rstAt(qsizetype raw) const
    {
        auto it = std::lower_bound(rsts.begin(), rsts.end(), raw,
                                   [](const Rst &r, qsizetype v) { return r.raw < v; });
        return it != rsts.end() && it->raw == raw ? it->number : -1;
    }
    qsizetype nextRst(qsizetype raw) const
    {
        auto it = std::lower_bound(rsts.begin(), rsts.end(), raw,
                                   [](const Rst &r, qsizetype v) { return r.raw < v; });
        return it == rsts.end() ? -1 : it->raw;
    }
};

// Unstuffs a scan's data. `end` is where to stop: the scan's own end for a
// strict reading, or further for a lenient one, which reads on through bytes
// no encoder writes (taking an FF there as a literal) so that an edit or a
// search can reach past a stretch of garbage to the data behind it.
inline Raw unstuff(const QByteArray &jpeg, qsizetype start, qsizetype end, bool lenient)
{
    Raw out;
    const auto *d = reinterpret_cast<const quint8 *>(jpeg.constData());
    end = qMin(end, jpeg.size());
    out.bytes.reserve(end - start);
    out.fileOffset.reserve(end - start);
    qsizetype p = start;
    for (; p < end; ++p) {
        if (d[p] != 0xFF) {
            out.bytes.append(char(d[p]));
            out.fileOffset.append(p);
            continue;
        }
        if (p + 1 >= end)
            break;
        const quint8 next = d[p + 1];
        if (next == 0x00) {
            out.bytes.append(char(0xFF));
            out.fileOffset.append(p);
            ++p;
        } else if (next >= 0xD0 && next <= 0xD7) {
            out.rsts.append(Rst{out.bytes.size(), next - 0xD0});
            ++p;
        } else if (next == 0xFF) {
            // fill byte: the next FF starts the marker
        } else if (lenient && next != 0xD9) {
            out.bytes.append(char(0xFF));
            out.fileOffset.append(p);
        } else {
            break;
        }
    }
    out.stoppedAt = qMin(p, end);
    return out;
}

inline Raw unstuff(const QByteArray &jpeg, const jpegfile::Scan &scan)
{
    return unstuff(jpeg, scan.dataStart, scan.dataEnd, false);
}

// Reads bits from a Raw, optionally as though `del` bits at `editPos` were
// gone or `ins` zero bits were there.
struct Reader {
    const Raw *raw = nullptr;
    qint64 pos = 0; // logical
    qint64 editPos = -1;
    int del = 0, ins = 0;
    bool overran = false;

    qint64 physical(qint64 l) const
    {
        if (editPos < 0 || l < editPos)
            return l;
        if (l < editPos + ins)
            return -1; // an inserted zero
        return l - ins + del;
    }
    qint64 logicalOf(qint64 p) const
    {
        if (editPos < 0 || p < editPos)
            return p;
        return p + ins - del;
    }
    int bit()
    {
        const qint64 p = physical(pos++);
        if (p < 0)
            return 0;
        if (p >= raw->bits()) {
            overran = true;
            return 0;
        }
        return (quint8(raw->bytes.at(qsizetype(p >> 3))) >> (7 - (p & 7))) & 1;
    }
    int bits(int n)
    {
        unsigned v = 0;
        for (int i = 0; i < n; ++i)
            v = (v << 1) | unsigned(bit());
        return int(v & 0xFFFFu); // callers never ask for more than 16
    }
    int decode(const Huff &h)
    {
        int code = bit();
        int l = 1;
        while (l <= 16 && (h.maxcode[l] < 0 || code > h.maxcode[l])) {
            code = (code << 1) | bit();
            ++l;
        }
        if (l > 16)
            return -1;
        const int idx = h.valptr[l] + code - h.mincode[l];
        return idx >= 0 && idx < 256 ? h.vals[idx] : -1;
    }
};

inline int extend(int v, int t)
{
    return t == 0 ? 0 : (v < (1 << (t - 1)) ? v - (1 << t) + 1 : v);
}

inline qint64 fileBitPos(const Raw &raw, qint64 physicalBit)
{
    const qsizetype byte = qsizetype(physicalBit >> 3);
    if (byte < 0 || byte >= raw.fileOffset.size())
        return raw.fileOffset.isEmpty() ? 0 : qint64(raw.fileOffset.last() + 1) * 8;
    return qint64(raw.fileOffset.at(byte)) * 8 + (physicalBit & 7);
}

} // namespace bitio
