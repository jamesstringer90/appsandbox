#include "dxva-av1.h"
#include <algorithm>
#include <cstring>
#include <iterator>

namespace asb {
using namespace av1;
namespace {
unsigned log2Ceil(unsigned value)
{
    unsigned result = 0;
    if (value) for (--value; value; value >>= 1) ++result;
    return result;
}

class Av1Writer {
public:
    void bits(std::uint32_t value, unsigned count)
    {
        if (count > 32 || (count < 32 && (value >> count))) { valid_ = false; return; }
        while (count) {
            if (!(position_ & 7)) data.push_back(0);
            data.back() |= ((value >> --count) & 1u) << (7 - (position_ & 7));
            ++position_;
        }
    }
    void flag(bool value) { bits(value, 1); }
    void signedBits(std::int32_t value, unsigned width)
    {
        if (!width || width > 31 || value < -(1 << (width - 1)) || value >= (1 << (width - 1))) {
            valid_ = false; return;
        }
        bits(static_cast<std::uint32_t>(value) & ((1u << width) - 1), width);
    }
    void ns(unsigned value, unsigned count)
    {
        if (!count || value >= count) { valid_ = false; return; }
        const unsigned w = log2Ceil(count);
        if (!w) return;
        const unsigned m = (1u << w) - count;
        if (value < m) bits(value, w - 1);
        else bits(value + m, w);
    }
    void subexp(unsigned value, unsigned symbols)
    {
        if (value >= symbols) { valid_ = false; return; }
        unsigned i = 0, mk = 0;
        for (;;) {
            const unsigned b = i ? 2 + i : 3, a = 1u << b;
            if (symbols <= mk + 3 * a) { ns(value - mk, symbols - mk); break; }
            const bool more = value >= mk + a;
            flag(more);
            if (!more) { bits(value - mk, b); break; }
            ++i;
            mk += a;
        }
    }
    void subexpReference(int value, int reference, unsigned limit)
    {
        const int low = -static_cast<int>(limit), high = static_cast<int>(limit) + 1;
        if (value < low || value >= high || reference < low || reference >= high) {
            valid_ = false; return;
        }
        const unsigned count = static_cast<unsigned>(high - low);
        unsigned v = static_cast<unsigned>(value - low), r = static_cast<unsigned>(reference - low);
        if (2 * r > count) { v = count - 1 - v; r = count - 1 - r; }
        const unsigned recentered = v > 2 * r ? v : v >= r ? 2 * (v - r) : 2 * (r - v) - 1;
        subexp(recentered, count);
    }
    void align() { if (position_ & 7) bits(0, 8 - (position_ & 7)); }
    void trailing() { flag(true); align(); }
    bool valid() const { return valid_; }
    std::size_t position() const { return position_; }
    std::vector<std::uint8_t> data;
private:
    std::size_t position_ = 0;
    bool valid_ = true;
};

std::size_t appendObu(std::vector<std::uint8_t> &sample, unsigned type, const std::vector<std::uint8_t> &payload,
                      std::size_t extra = 0)
{
    sample.push_back(static_cast<std::uint8_t>((type << 3) | 2));
    auto length = payload.size() + extra;
    do {
        const auto byte = static_cast<std::uint8_t>(length & 127u);
        length >>= 7;
        sample.push_back(byte | (length ? 128u : 0u));
    } while (length);
    const auto start = sample.size();
    sample.insert(sample.end(), payload.begin(), payload.end());
    return start;
}

unsigned widthBits(unsigned size) { return std::max(1u, log2Ceil(size)); }

bool sequenceHeader(const DxvaAv1Picture &p, Av1AccessUnit &unit)
{
    Av1Writer w;
    auto &configuration = unit.configuration;
    const unsigned wb = widthBits(p.maxWidth), hb = widthBits(p.maxHeight);
    unit.widthBits = wb;
    unit.heightBits = hb;
    w.bits(0, 3);
    w.flag(false);
    w.flag(false);
    w.flag(false);
    w.flag(false);
    w.bits(0, 5);
    w.bits(0, 12);
    w.bits(31, 5);
    w.flag(false);
    w.bits(wb - 1, 4);
    w.bits(hb - 1, 4);
    w.bits(p.maxWidth - 1, wb);
    w.bits(p.maxHeight - 1, hb);
    w.flag(false);
    w.flag(tool(p, use128));
    w.flag(tool(p, filterIntra));
    w.flag(tool(p, intraEdge));
    w.flag(tool(p, interIntra));
    w.flag(tool(p, maskedCompound));
    w.flag(true);
    w.flag(tool(p, dualFilter));
    w.flag(p.orderHintBits != 0);
    if (p.orderHintBits) {
        w.flag(tool(p, jointCompound));
        w.flag(tool(p, enableReferenceMvs));
    }
    w.flag(true);
    w.flag(true);
    if (p.orderHintBits) w.bits(p.orderHintBits - 1, 3);
    w.flag(true);
    w.flag(tool(p, cdefEnabled));
    w.flag(tool(p, restoration));
    w.flag(p.bitDepth == 10);
    w.flag(monochrome(p));
    w.flag(false);
    w.flag(false);
    if (!monochrome(p)) {
        w.bits(0, 2);
        w.flag(true);
    }
    w.flag(tool(p, grainPresent));
    w.trailing();
    if (!w.valid()) return false;
    configuration = {0x81, 31, static_cast<std::uint8_t>(0x0c | (p.bitDepth == 10 ? 0x40 : 0) |
        (monochrome(p) ? 0x10 : 0)), 0};
    appendObu(configuration, 1, w.data);
    return true;
}

bool uniformTiles(const std::uint16_t *sizes, unsigned count, unsigned total, unsigned log2)
{
    const auto regular = (total + (1u << log2) - 1) >> log2;
    unsigned offset = 0;
    for (unsigned i = 0; i < count; ++i) {
        if (offset >= total || sizes[i] != std::min(regular, total - offset)) return false;
        offset += sizes[i];
    }
    return offset == total;
}

bool tileInfo(Av1Writer &w, const DxvaAv1Picture &p, unsigned codedWidth, unsigned tileBytes, bool &uniform)
{
    const unsigned sbSize = tool(p, use128) ? 128 : 64;
    const unsigned cols = (codedWidth + sbSize - 1) / sbSize, rows = (p.height + sbSize - 1) / sbSize;
    const unsigned maxWidth = 4096 / sbSize, maxArea = 4096 * 2304 / (sbSize * sbSize);
    const unsigned minCols = log2Ceil((cols + maxWidth - 1) / maxWidth);
    const unsigned minTiles = std::max(minCols, log2Ceil((cols * rows + maxArea - 1) / maxArea));
    const unsigned maxCols = log2Ceil(std::min(cols, 64u)), maxRows = log2Ceil(std::min(rows, 64u));
    unsigned colLog = 0, rowLog = 0;
    uniform = false;
    for (unsigned c = minCols; c <= maxCols && !uniform; ++c) {
        if (!uniformTiles(p.tileWidths, p.tileColumns, cols, c)) continue;
        const unsigned minRows = minTiles > c ? minTiles - c : 0;
        for (unsigned r = minRows; r <= maxRows; ++r) {
            if (uniformTiles(p.tileHeights, p.tileRows, rows, r)) {
                colLog = c; rowLog = r; uniform = true; break;
            }
        }
    }
    w.flag(uniform);
    if (uniform) {
        for (unsigned c = minCols; c < maxCols; ++c) { w.flag(c < colLog); if (c == colLog) break; }
        const unsigned minRows = minTiles > colLog ? minTiles - colLog : 0;
        for (unsigned r = minRows; r < maxRows; ++r) { w.flag(r < rowLog); if (r == rowLog) break; }
    } else {
        unsigned offset = 0, widest = 0;
        for (unsigned i = 0; i < p.tileColumns; ++i) {
            if (offset >= cols || !p.tileWidths[i] || p.tileWidths[i] > std::min(cols - offset, maxWidth)) return false;
            w.ns(p.tileWidths[i] - 1, std::min(cols - offset, maxWidth));
            widest = std::max(widest, unsigned(p.tileWidths[i]));
            offset += p.tileWidths[i];
        }
        if (offset != cols || !widest) return false;
        const unsigned area = minTiles ? (cols * rows) >> (minTiles + 1) : cols * rows;
        const unsigned maxHeight = std::max(area / widest, 1u);
        offset = 0;
        for (unsigned i = 0; i < p.tileRows; ++i) {
            if (offset >= rows || !p.tileHeights[i] || p.tileHeights[i] > std::min(rows - offset, maxHeight)) return false;
            w.ns(p.tileHeights[i] - 1, std::min(rows - offset, maxHeight));
            offset += p.tileHeights[i];
        }
        if (offset != rows) return false;
        colLog = log2Ceil(p.tileColumns);
        rowLog = log2Ceil(p.tileRows);
    }
    if (colLog + rowLog) {
        if (p.contextUpdateTile >= unsigned(p.tileColumns) * p.tileRows || !tileBytes || tileBytes > 4) return false;
        w.bits(p.contextUpdateTile, colLog + rowLog);
        w.bits(tileBytes - 1, 2);
    } else if (p.contextUpdateTile) return false;
    return w.valid();
}

bool quantization(Av1Writer &w, const DxvaAv1Picture &p, unsigned primary, bool &lossless)
{
    const auto &q = p.quantization;
    const auto delta = [&](int value) {
        w.flag(value != 0);
        if (value) w.signedBits(value, 7);
    };
    w.bits(q.base, 8);
    delta(q.yDc);
    if (!monochrome(p)) {
        const bool separate = q.uDc != q.vDc || q.uAc != q.vAc;
        w.flag(separate);
        delta(q.uDc);
        delta(q.uAc);
        if (separate) { delta(q.vDc); delta(q.vAc); }
    }
    const bool matrix = q.matrixY != 255;
    if (!matrix && (q.matrixU != 255 || q.matrixV != 255)) return false;
    w.flag(matrix);
    if (matrix) {
        w.bits(q.matrixY, 4);
        w.bits(q.matrixU, 4);
        if (!monochrome(p)) w.bits(q.matrixV, 4);
    }
    const auto &seg = p.segmentation;
    const bool enabled = bit(seg.flags, 0);
    w.flag(enabled);
    if (enabled) {
        if (primary != 7) {
            w.flag(bit(seg.flags, 1));
            if (bit(seg.flags, 1)) w.flag(bit(seg.flags, 3));
            w.flag(true);
        } else if (!bit(seg.flags, 1) || bit(seg.flags, 3)) return false;
        constexpr unsigned widths[8]{8, 6, 6, 6, 6, 3, 0, 0};
        for (unsigned i = 0; i != 8; ++i)
            for (unsigned j = 0; j != 8; ++j) {
                const bool feature = bit(seg.masks[i], j);
                w.flag(feature);
                if (feature) {
                    if (j < 5) w.signedBits(seg.values[i][j], widths[j] + 1);
                    else w.bits(static_cast<unsigned>(seg.values[i][j]), widths[j]);
                }
            }
    }
    lossless = !q.yDc && (monochrome(p) || (!q.uDc && !q.vDc && !q.uAc && !q.vAc));
    for (unsigned i = 0; i != 8 && lossless; ++i) {
        const int index = int(q.base) + (enabled && bit(seg.masks[i], 0) ? seg.values[i][0] : 0);
        if (std::clamp(index, 0, 255)) lossless = false;
    }
    const bool deltaQ = bit(q.flags, 0);
    if (q.base) w.flag(deltaQ);
    else if (deltaQ) return false;
    if (deltaQ) {
        w.bits((q.flags >> 1) & 3u, 2);
        const bool deltaLf = bit(p.loop.flags, 3);
        if (!tool(p, intraBc)) w.flag(deltaLf);
        else if (deltaLf) return false;
        if (deltaLf) { w.bits(p.loop.deltaResolution, 2); w.flag(bit(p.loop.flags, 2)); }
    } else if (bit(p.loop.flags, 3)) return false;
    return w.valid();
}

bool loopFilters(Av1Writer &w, const DxvaAv1Picture &p, bool lossless)
{
    const auto &loop = p.loop;
    const bool intrabc = tool(p, intraBc);
    if (!lossless && !intrabc) {
        w.bits(loop.levels[0], 6);
        w.bits(loop.levels[1], 6);
        if (!monochrome(p) && (loop.levels[0] || loop.levels[1])) {
            w.bits(loop.levels[2], 6);
            w.bits(loop.levels[3], 6);
        }
        w.bits(loop.sharpness, 3);
        w.flag(bit(loop.flags, 0));
        if (bit(loop.flags, 0)) {
            w.flag(true);
            for (auto value : loop.referenceDeltas) { w.flag(true); w.signedBits(value, 7); }
            for (auto value : loop.modeDeltas) { w.flag(true); w.signedBits(value, 7); }
        }
    }
    if (!lossless && !intrabc && tool(p, cdefEnabled)) {
        const unsigned count = (p.cdef >> 2) & 3u;
        w.bits(p.cdef & 3u, 2);
        w.bits(count, 2);
        for (unsigned i = 0; i < (1u << count); ++i) {
            w.bits(p.cdefY[i] & 63u, 4);
            w.bits(p.cdefY[i] >> 6, 2);
            if (!monochrome(p)) { w.bits(p.cdefUV[i] & 63u, 4); w.bits(p.cdefUV[i] >> 6, 2); }
        }
    }
    if ((!lossless || tool(p, superres)) && !intrabc && tool(p, restoration)) {
        constexpr unsigned mapping[]{0, 2, 3, 1};
        bool used = false, chroma = false;
        for (unsigned i = 0; i < (monochrome(p) ? 1u : 3u); ++i) {
            const unsigned type = loop.restorationTypes[i];
            if (type > 3) return false;
            w.bits(mapping[type], 2);
            used |= type != 0;
            chroma |= i && type;
        }
        if (used) {
            const unsigned size = loop.restorationSizes[0];
            if (size < (tool(p, use128) ? 7u : 6u) || size > 8) return false;
            if (tool(p, use128)) w.flag(size == 8);
            else {
                w.flag(size >= 7);
                if (size >= 7) w.flag(size == 8);
            }
            if (!monochrome(p) && chroma) {
                const unsigned uv = loop.restorationSizes[1];
                if (uv > size || size - uv > 1 || loop.restorationSizes[2] != uv) return false;
                w.flag(size != uv);
            }
        }
    }
    if (!lossless) w.flag(((p.coding >> 22) & 3u) == 2);
    return w.valid();
}

int distance(unsigned a, unsigned b, unsigned bits)
{
    if (!bits) return 0;
    const unsigned half = 1u << (bits - 1), mask = 2 * half - 1;
    const unsigned value = (a - b) & mask;
    return value < half ? static_cast<int>(value) : static_cast<int>(value) - static_cast<int>(2 * half);
}

bool skipAllowed(const DxvaAv1Picture &p, const std::array<Av1ReferenceState, 8> &slots,
    const std::array<std::uint8_t, 7> &refs, Av1AccessUnit &unit)
{
    if (!p.orderHintBits) return false;
    const auto hint = [&](int index) { return slots[refs[index]].orderHint; };
    int forward = -1, backward = -1;
    for (int i = 0; i < 7; ++i) {
        const int relative = distance(hint(i), p.orderHint, p.orderHintBits);
        if (relative > 0) unit.signBias |= static_cast<std::uint8_t>(1u << (i + 1));
        if (relative < 0 && (forward < 0 || distance(hint(i), hint(forward), p.orderHintBits) > 0)) forward = i;
        if (relative > 0 && (backward < 0 || distance(hint(i), hint(backward), p.orderHintBits) < 0)) backward = i;
    }
    if (forward < 0 || !tool(p, referenceMode)) return false;
    if (backward < 0) {
        for (int i = 0; i < 7; ++i) {
            if (distance(hint(i), hint(forward), p.orderHintBits) < 0 &&
                (backward < 0 || distance(hint(i), hint(backward), p.orderHintBits) > 0)) backward = i;
        }
        if (backward < 0) return false;
    }
    unit.skipFrames[0] = static_cast<std::uint8_t>(1 + std::min(forward, backward));
    unit.skipFrames[1] = static_cast<std::uint8_t>(1 + std::max(forward, backward));
    return true;
}

std::array<std::int32_t, 6> identityMotion() { return {0, 0, 65536, 0, 0, 65536}; }

bool globalMotion(Av1Writer &w, const DxvaAv1Picture &p, bool intra,
    const Av1ReferenceState *primary, Av1ReferenceState &current)
{
    for (unsigned i = 0; i != 7; ++i) {
        const auto &m = p.motion[i];
        const unsigned type = intra ? 0 : (m.flags >> 1) & 3u;
        auto &matrix = current.motion[i];
        matrix = identityMotion();
        if (intra) continue;
        w.flag(type != 0);
        if (!type) continue;
        if (bit(m.flags, 0)) return false;
        w.flag(type == 2);
        if (type != 2) w.flag(type == 1);
        const auto previous = primary ? primary->motion[i] : identityMotion();
        std::copy_n(m.matrix, 6, matrix.begin());
        const auto param = [&](unsigned index) {
            const unsigned absBits = index < 2 && type == 1 ? 9u - !tool(p, highPrecision) : 12u;
            const unsigned precBits = index >= 2 ? 15u : type == 1 ? 3u - !tool(p, highPrecision) : 6u;
            const unsigned shift = 16 - precBits;
            const auto divisor = std::int64_t(1) << shift;
            const auto round = index % 3 == 2 ? 65536 : 0;
            const auto sub = index % 3 == 2 ? (1 << precBits) : 0;
            const auto value = std::int64_t(matrix[index]) - round;
            if (value % divisor) return false;
            const auto prev = std::int64_t(previous[index]);
            const auto reference = (prev >= 0 ? prev / divisor : (prev - divisor + 1) / divisor) - sub;
            if (reference < INT32_MIN || reference > INT32_MAX || value / divisor < INT32_MIN || value / divisor > INT32_MAX) return false;
            w.subexpReference(static_cast<int>(value / divisor), static_cast<int>(reference), 1u << absBits);
            return w.valid();
        };
        if (type >= 2) {
            if (!param(2) || !param(3)) return false;
            if (type == 3) { if (!param(4) || !param(5)) return false; }
            else if (std::int64_t(matrix[4]) != -std::int64_t(matrix[3]) || matrix[5] != matrix[2]) return false;
        } else if (matrix[2] != 65536 || matrix[3] || matrix[4] || matrix[5] != 65536) return false;
        if (!param(0) || !param(1)) return false;
    }
    return w.valid();
}

bool filmGrain(Av1Writer &w, const DxvaAv1Picture &p, unsigned frameType, bool grain)
{
    if (!tool(p, grainPresent)) return !grain;
    const auto &g = p.grain;
    w.flag(grain);
    if (!grain) return true;
    if (!bit(g.flags, 0) || bit(g.flags, 12)) return false;
    w.bits(g.seed, 16);
    if (frameType == 1) w.flag(true);
    const auto points = [&](const auto &values, unsigned count) {
        if (count > std::size(values)) return false;
        w.bits(count, 4);
        for (unsigned i = 0; i < count; ++i) {
            if (i && values[i][0] <= values[i-1][0]) return false;
            w.bits(values[i][0], 8);
            w.bits(values[i][1], 8);
        }
        return w.valid();
    };
    if (!points(g.y, g.yCount)) return false;
    const bool fromLuma = !monochrome(p) && bit(g.flags, 3);
    if (!monochrome(p)) w.flag(fromLuma);
    if (!monochrome(p) && !fromLuma && g.yCount) {
        if (!points(g.cb, g.cbCount) || !points(g.cr, g.crCount)) return false;
    } else if (g.cbCount || g.crCount) return false;
    const unsigned lag = (g.flags >> 4) & 3u;
    w.bits((g.flags >> 1) & 3u, 2);
    w.bits(lag, 2);
    const unsigned luma = 2 * lag * (lag + 1), chroma = luma + (g.yCount ? 1u : 0u);
    if (g.yCount) for (unsigned i = 0; i < luma; ++i) w.bits(g.yCoeff[i], 8);
    if (fromLuma || g.cbCount) for (unsigned i = 0; i < chroma; ++i) w.bits(g.cbCoeff[i], 8);
    if (fromLuma || g.crCount) for (unsigned i = 0; i < chroma; ++i) w.bits(g.crCoeff[i], 8);
    w.bits((g.flags >> 6) & 3u, 2);
    w.bits((g.flags >> 8) & 3u, 2);
    if (g.cbCount) { w.bits(g.cbMult, 8); w.bits(g.cbLumaMult, 8); w.bits(static_cast<unsigned>(g.cbOffset), 9); }
    if (g.crCount) { w.bits(g.crMult, 8); w.bits(g.crLumaMult, 8); w.bits(static_cast<unsigned>(g.crOffset), 9); }
    w.flag(bit(g.flags, 10));
    w.flag(bit(g.flags, 11));
    return w.valid();
}
}

bool validDxvaAv1Picture(const VideoCodecDescription &desc, const DxvaAv1Picture &p)
{
    if (desc.direction != VideoDirection::Decode || desc.codec != videoFourcc('a','v','0','1') ||
        (desc.format != 103 && desc.format != 104) || p.profile || p.bitDepth != (desc.format == 104 ? 10 : 8) ||
        !p.width || !p.height || !p.maxWidth || !p.maxHeight || p.width > p.maxWidth || p.height > p.maxHeight ||
        p.maxWidth > desc.width || p.maxHeight > desc.height ||
        (p.format & 0x30u) != 0x30u || (p.format & 0x80u) || p.primaryReference > 7 ||
        p.orderHintBits > 8 || (p.orderHintBits && p.orderHint >= (1u << p.orderHintBits)) ||
        !p.tileColumns || p.tileColumns > 64 || !p.tileRows || p.tileRows > 64 || p.interpolation > 4 ||
        (tool(p, superres) ? p.superresDenominator < 9 || p.superresDenominator > 16 : p.superresDenominator != 8) ||
        (p.coding & 0xf8000000u) || ((p.coding >> 22) & 3u) > 2 || p.reserved2 || p.loop.reserved ||
        p.quantization.reserved || p.grain.reserved || (p.grain.flags & 0xe000u) ||
        std::any_of(std::begin(p.reserved), std::end(p.reserved), [](auto value) { return value != 0; }) ||
        std::any_of(std::begin(p.segmentation.reserved), std::end(p.segmentation.reserved), [](auto value) { return value != 0; }))
        return false;
    return true;
}

bool buildDxvaAv1AccessUnit(const VideoCodecDescription &desc, const DxvaAv1Picture &p,
    const DxvaSliceRange *tiles, std::size_t count, const std::uint8_t *data, std::size_t bytes,
    const std::array<Av1ReferenceState, 8> &slots, const std::array<std::uint8_t, 7> &refs,
    std::uint8_t refresh, bool grain, Av1AccessUnit &unit, std::uint8_t *destination, std::size_t capacity)
{
    unit = {};
    if (!validDxvaAv1Picture(desc, p) || !tiles || !data || count != std::size_t(p.tileColumns) * p.tileRows ||
        !bytes || bytes > 64u * 1024u * 1024u || !sequenceHeader(p, unit)) return false;
    const unsigned sourceType = p.format & 3u;
    const bool key = sourceType == 0 && bit(p.format, 2);
    const bool switchFrame = sourceType == 3;
    const unsigned type = sourceType == 0 && !key ? 2 : switchFrame ? 1 : sourceType;
    const bool intra = type == 0 || type == 2;
    const unsigned primary = intra || switchFrame ? 7 : p.primaryReference;
    if (intra && p.primaryReference != 7) return false;
    if (!intra && std::any_of(refs.begin(), refs.end(), [&](auto ref) { return ref >= 8 || !slots[ref].surface.texture; })) return false;
    if (key && refresh != 255) return false;
    unsigned tileBytes = 1;
    std::size_t payload = 0;
    std::vector<DxvaSliceRange> sorted(tiles, tiles + count);
    std::sort(sorted.begin(), sorted.end(), [](const auto &a, const auto &b) { return a.offset < b.offset; });
    std::size_t tileEnd = 0;
    for (const auto &tile : sorted) {
        if (!tile.bytes || tile.offset < tileEnd || tile.offset > bytes || tile.bytes > bytes - tile.offset) return false;
        tileEnd = std::size_t(tile.offset) + tile.bytes;
        payload += tile.bytes;
    }
    for (std::size_t i = 0; i < count; ++i) {
        if (i + 1 < count) {
            const unsigned needed = std::max(1u, (log2Ceil(tiles[i].bytes) + 7) / 8);
            tileBytes = std::max(tileBytes, needed);
        }
    }
    Av1Writer w;
    w.flag(false);
    w.bits(type, 2);
    w.flag(true);
    const bool resilient = key || switchFrame;
    if (!key) w.flag(resilient);
    w.flag(tool(p, disableCdf));
    w.flag(tool(p, screenContent));
    if (tool(p, screenContent)) w.flag(tool(p, integerMotion));
    const bool overrideSize = switchFrame || p.width != p.maxWidth || p.height != p.maxHeight;
    w.flag(overrideSize);
    w.bits(p.orderHintBits ? p.orderHint : 0, p.orderHintBits);
    if (!intra && !resilient) w.bits(primary, 3);
    if (!key) {
        unit.refreshBit = w.position();
        w.bits(refresh, 8);
    }
    if (!intra && resilient && p.orderHintBits) {
        for (const auto &slot : slots) w.bits(slot.surface.texture ? slot.orderHint : 0, p.orderHintBits);
    }
    if (!intra) {
        if (p.orderHintBits) w.flag(false);
        for (auto ref : refs) w.bits(ref, 3);
        if (overrideSize && !resilient) for (unsigned i = 0; i != 7; ++i) w.flag(false);
    }
    if (overrideSize) {
        w.bits(p.width - 1, widthBits(p.maxWidth));
        w.bits(p.height - 1, widthBits(p.maxHeight));
    }
    w.flag(tool(p, superres));
    if (tool(p, superres)) w.bits(p.superresDenominator - 9, 3);
    w.flag(false);
    if (intra) {
        if (tool(p, screenContent) && !tool(p, superres)) w.flag(tool(p, intraBc));
        else if (tool(p, intraBc)) return false;
    } else {
        if (!tool(p, integerMotion)) w.flag(tool(p, highPrecision));
        else if (tool(p, highPrecision)) return false;
        w.flag(p.interpolation == 4);
        if (p.interpolation < 4) w.bits(p.interpolation, 2);
        w.flag(tool(p, switchableMotion));
        if (!resilient && p.orderHintBits && tool(p, enableReferenceMvs)) w.flag(tool(p, useReferenceMvs));
        else if (tool(p, useReferenceMvs)) return false;
    }
    if (!tool(p, disableCdf)) w.flag(tool(p, disableEndCdf));
    const unsigned codedWidth = (p.width * 8 + p.superresDenominator / 2) / p.superresDenominator;
    if (!tileInfo(w, p, codedWidth, tileBytes, unit.uniform)) return false;
    if (!quantization(w, p, primary, unit.lossless) || !loopFilters(w, p, unit.lossless)) return false;
    if (!intra) w.flag(tool(p, referenceMode));
    if (!intra && skipAllowed(p, slots, refs, unit)) w.flag(tool(p, skipMode));
    else if (tool(p, skipMode)) return false;
    if (!intra && !resilient) w.flag(tool(p, warped));
    else if (tool(p, warped)) return false;
    w.flag(tool(p, reducedTx));
    if (!globalMotion(w, p, intra, primary == 7 ? nullptr : &slots[refs[primary]], unit.reference) ||
        !filmGrain(w, p, type, grain)) return false;
    w.align();
    if (count > 1) { w.flag(false); w.align(); }
    if (!w.valid()) return false;
    unit.sample = {0x12, 0};
    if (key) unit.sample.insert(unit.sample.end(), unit.configuration.begin() + 4, unit.configuration.end());
    payload += tileBytes * (count - 1);
    unit.frameStart = appendObu(unit.sample, 6, w.data, payload);
    unit.tileStart = unit.sample.size();
    unit.tileBytes = tileBytes;
    if (destination) {
        if (unit.tileStart + payload > capacity) return false;
        std::memcpy(destination, unit.sample.data(), unit.tileStart);
    } else {
        unit.sample.resize(unit.tileStart + payload);
        destination = unit.sample.data();
    }
    auto offset = unit.tileStart;
    for (std::size_t i = 0; i < count; ++i) {
        if (i + 1 < count)
            for (unsigned b = 0; b < tileBytes; ++b)
                destination[offset++] = static_cast<std::uint8_t>((tiles[i].bytes - 1) >> (8 * b));
        std::memcpy(destination + offset, data + tiles[i].offset, tiles[i].bytes);
        offset += tiles[i].bytes;
    }
    if (unit.refreshBit != SIZE_MAX) unit.refreshBit += unit.frameStart * 8;
    unit.reference.orderHint = p.orderHintBits ? p.orderHint : 0;
    unit.randomAccess = key;
    unit.refreshAll = key;
    return true;
}

bool setAv1Refresh(Av1AccessUnit &unit, std::uint8_t refresh)
{
    if (unit.refreshAll) return refresh == 255;
    if (unit.refreshBit == SIZE_MAX || unit.refreshBit > unit.sample.size() * 8 ||
        unit.sample.size() * 8 - unit.refreshBit < 8) return false;
    for (unsigned i = 0; i != 8; ++i) {
        const auto position = unit.refreshBit + i;
        const auto mask = static_cast<std::uint8_t>(1u << (7 - position % 8));
        auto &byte = unit.sample[position / 8];
        byte = static_cast<std::uint8_t>((byte & ~mask) | (bit(refresh, 7 - i) ? mask : 0));
    }
    return true;
}

}
