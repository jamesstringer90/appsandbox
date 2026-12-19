#include "dxva-hevc.h"
#include "h26x-rbsp.h"

#include <algorithm>
#include <array>
#include <iterator>
#include <utility>

namespace asb {
namespace {

constexpr std::size_t maxSampleBytes = 64u * 1024 * 1024;
constexpr unsigned subLayersMinus1 = 6;

unsigned codedWidth(const DxvaHevcPicture &picture)
{
    return unsigned(picture.minBlockColumns) << (picture.minBlockLog2Minus3 + 3);
}

unsigned codedHeight(const DxvaHevcPicture &picture)
{
    return unsigned(picture.minBlockRows) << (picture.minBlockLog2Minus3 + 3);
}

unsigned ctbs(unsigned span, const DxvaHevcPicture &picture)
{
    const auto size = 1u << (picture.minBlockLog2Minus3 + picture.largerBlockLog2 + 3);
    return (span + size - 1) / size;
}

unsigned ceilLog2(unsigned value)
{
    unsigned result = 0;
    for (auto left = value - 1; left; left >>= 1) ++result;
    return result;
}

unsigned level(const VideoCodecDescription &desc, const DxvaHevcPicture &picture, std::uint8_t *index = nullptr)
{
    struct Limit { unsigned idc, samples; std::uint64_t rate; };
    constexpr Limit limits[] = {{30, 36864, 552960}, {60, 122880, 3686400}, {63, 245760, 7372800},
        {90, 552960, 16588800}, {93, 983040, 33177600}, {120, 2228224, 66846720}, {123, 2228224, 133693440},
        {150, 8912896, 267386880}, {153, 8912896, 534773760}, {156, 8912896, 1069547520},
        {180, 35651584, 1069547520}, {183, 35651584, 2139095040}, {186, 35651584, 4278190080}};
    const auto w = std::uint64_t(codedWidth(picture)), h = std::uint64_t(codedHeight(picture));
    const auto samples = w * h;
    for (const auto &limit : limits) {
        const auto maximum = std::uint64_t(limit.samples);
        if (samples > maximum || w * w > 8 * maximum || h * h > 8 * maximum ||
            samples * desc.frameRateNumerator > limit.rate * desc.frameRateDenominator) continue;
        const auto dpb = samples * 4 <= maximum ? 16u : samples * 2 <= maximum ? 12u :
            samples * 4 <= 3 * maximum ? 8u : 6u;
        if (picture.maxBufferMinus1 < dpb) {
            if (index) *index = static_cast<std::uint8_t>(&limit - limits);
            return limit.idc;
        }
    }
    return 0;
}

bool flag(std::uint32_t flags, unsigned bit)
{
    return (flags & (1u << bit)) != 0;
}

void profileTierLevel(RbspWriter &bits, unsigned chroma, unsigned depth, unsigned levelId)
{
    const auto profile = chroma != 1 ? 4u : depth ? 2u : 1u;
    bits.bits(profile, 8);
    bits.bits(1u << (31 - profile), 32);
    bits.bits(9, 4);
    if (profile == 4) {
        bits.bits(3, 2);
        bits.flag(chroma == 3 && !depth);
        bits.flag(chroma == 2);
        bits.bits(0, 4);
        bits.flag(true);
        bits.bits(0, 35);
    } else bits.bits(0, 44);
    bits.bits(levelId, 8);
    bits.bits(0, 16);
}

void subLayerOrdering(RbspWriter &bits, const DxvaHevcPicture &picture)
{
    bits.flag(false);
    bits.ue(picture.maxBufferMinus1);
    bits.ue(picture.noReordering ? 0 : picture.maxBufferMinus1);
    bits.ue(0);
}

template<std::size_t N> void scalingMatrix(RbspWriter &bits, const std::uint8_t (&matrix)[N], bool hasDc = false, unsigned dc = 8)
{
    bits.flag(true);
    if (hasDc) bits.se(int(dc) - 8);
    int previous = int(dc);
    for (const auto value : matrix) {
        bits.se(((int(value) - previous + 384) & 255) - 128);
        previous = value;
    }
}

void scalingLists(RbspWriter &bits, const DxvaHevcPicture &picture)
{
    for (const auto &row : picture.scaling4x4) scalingMatrix(bits, row);
    for (const auto &row : picture.scaling8x8) scalingMatrix(bits, row);
    for (unsigned i = 0; i != 6; ++i) scalingMatrix(bits, picture.scaling16x16[i], true, picture.scalingDc16x16[i]);
    for (unsigned i = 0; i != 2; ++i) scalingMatrix(bits, picture.scaling32x32[i], true, picture.scalingDc32x32[i]);
}

void configuration(const VideoCodecDescription &desc, const DxvaHevcPicture &picture,
    const DxvaHevcRangeExtension &extension, unsigned ppsId,
    std::vector<std::uint8_t> &output)
{
    const auto depth = picture.depthMinus8;
    const auto chroma = hevcSurfaceChroma(desc.format);
    const auto levelId = level(desc, picture);
    const auto tool = [&](unsigned bit) { return flag(picture.codingTools, bit); };
    const auto setting = [&](unsigned bit) { return flag(picture.pictureTools, bit); };
    RbspWriter vps;
    vps.bits(0, 4);
    vps.bits(3, 2);
    vps.bits(0, 6);
    vps.bits(subLayersMinus1, 3);
    vps.flag(false);
    vps.bits(0xffff, 16);
    profileTierLevel(vps, chroma, depth, levelId);
    subLayerOrdering(vps, picture);
    vps.bits(0, 6);
    vps.ue(0);
    vps.flag(false);
    vps.flag(false);
    vps.appendNal(output, {0x40, 1});

    RbspWriter sps;
    sps.bits(0, 4);
    sps.bits(subLayersMinus1, 3);
    sps.flag(false);
    profileTierLevel(sps, chroma, depth, levelId);
    sps.ue(0);
    sps.ue(chroma);
    if (chroma == 3) sps.flag(false);
    const auto w = codedWidth(picture), h = codedHeight(picture);
    sps.ue(w);
    sps.ue(h);
    sps.flag(w != desc.width || h != desc.height);
    if (w != desc.width || h != desc.height) {
        sps.ue(0);
        sps.ue((w - desc.width) / (chroma == 3 ? 1 : 2));
        sps.ue(0);
        sps.ue((h - desc.height) / (chroma == 1 ? 2 : 1));
    }
    sps.ue(depth);
    sps.ue(depth);
    sps.ue(picture.pocLsbMinus4);
    subLayerOrdering(sps, picture);
    sps.ue(picture.minBlockLog2Minus3);
    sps.ue(picture.largerBlockLog2);
    sps.ue(picture.minTransformLog2Minus2);
    sps.ue(picture.largerTransformLog2);
    sps.ue(picture.transformDepthInter);
    sps.ue(picture.transformDepthIntra);
    sps.flag(tool(0));
    if (tool(0)) {
        sps.flag(true);
        scalingLists(sps, picture);
    }
    sps.flag(tool(1));
    sps.flag(tool(2));
    sps.flag(tool(3));
    if (tool(3)) {
        sps.bits((picture.codingTools >> 4) & 15, 4);
        sps.bits((picture.codingTools >> 8) & 15, 4);
        sps.ue((picture.codingTools >> 12) & 3);
        sps.ue((picture.codingTools >> 14) & 3);
        sps.flag(tool(16));
    }
    sps.ue(0);
    sps.flag(tool(17));
    if (tool(17)) sps.ue(0);
    sps.flag(tool(18));
    sps.flag(tool(19));
    sps.flag(false);
    const bool spsRange = (extension.flags & 0x1ffu) != 0;
    sps.flag(spsRange);
    if (spsRange) {
        sps.bits(0x80, 8);
        for (unsigned i = 0; i < 9; ++i) sps.flag(flag(extension.flags, i));
    }
    sps.appendNal(output, {0x42, 1});

    RbspWriter pps;
    pps.ue(ppsId);
    pps.ue(0);
    pps.flag(tool(20));
    pps.flag(tool(21));
    pps.bits((picture.codingTools >> 22) & 7, 3);
    pps.flag(tool(25));
    pps.flag(tool(26));
    pps.ue(picture.defaultL0Minus1);
    pps.ue(picture.defaultL1Minus1);
    pps.se(picture.initialQp);
    pps.flag(setting(0));
    pps.flag(setting(1));
    pps.flag(setting(2));
    if (setting(2)) pps.ue(picture.qpDeltaDepth);
    pps.se(picture.cbQp);
    pps.se(picture.crQp);
    for (unsigned bit = 3; bit != 9; ++bit) pps.flag(setting(bit));
    if (setting(7)) {
        pps.ue(picture.columnsMinus1);
        pps.ue(picture.rowsMinus1);
        pps.flag(setting(9));
        if (!setting(9)) {
            for (unsigned i = 0; i != picture.columnsMinus1; ++i) pps.ue(picture.columnWidthsMinus1[i]);
            for (unsigned i = 0; i != picture.rowsMinus1; ++i) pps.ue(picture.rowHeightsMinus1[i]);
        }
        pps.flag(setting(10));
    }
    pps.flag(setting(11));
    pps.flag(true);
    pps.flag(setting(12));
    pps.flag(setting(13));
    if (!setting(13)) {
        pps.se(picture.beta);
        pps.se(picture.tc);
    }
    pps.flag(false);
    pps.flag(setting(14));
    pps.ue(picture.parallelMergeMinus2);
    pps.flag(setting(15));
    const bool ppsRange = (extension.flags & 0x600u) || extension.saoLumaScale || extension.saoChromaScale ||
        (chroma != 1 && setting(1));
    pps.flag(ppsRange);
    if (ppsRange) {
        pps.bits(0x80, 8);
        if (setting(1)) pps.ue(extension.transformSkipLog2Minus2);
        pps.flag(flag(extension.flags, 9));
        const bool chromaList = flag(extension.flags, 10);
        pps.flag(chromaList);
        if (chromaList) {
            pps.ue(extension.chromaQpDepth);
            pps.ue(extension.chromaQpListLengthMinus1);
            for (unsigned i = 0; i <= extension.chromaQpListLengthMinus1; ++i) {
                pps.se(extension.cbQpOffset[i]);
                pps.se(extension.crQpOffset[i]);
            }
        }
        pps.ue(extension.saoLumaScale);
        pps.ue(extension.saoChromaScale);
    }
    pps.appendNal(output, {0x44, 1});
}

bool bitsThrough(RbspReader &reader, std::size_t end, RbspWriter *writer = nullptr)
{
    if (end < reader.position()) return false;
    while (reader.valid() && reader.position() != end) {
        const auto count = static_cast<unsigned>(std::min<std::size_t>(32, end - reader.position()));
        const auto value = reader.bits(count);
        if (writer) writer->bits(value, count);
    }
    return reader.valid();
}

unsigned countReferences(std::uint32_t mask)
{
    unsigned count = 0;
    while (mask) { mask &= mask - 1; ++count; }
    return count;
}

struct ShortTermSet {
    struct Entry { std::int64_t delta; bool used; };
    std::array<Entry, DxvaHevcMaxReferences> entries{};
    std::size_t size = 0, negatives = 0;
    unsigned active = 0, longActive = 0;

    bool load(std::int32_t poc, const DxvaHevcReference *references, std::size_t count, std::uint32_t flags)
    {
        const auto used = flags & DxvaHevcReferenceMask;
        const auto longTerm = flags >> DxvaHevcMaxReferences;
        active = countReferences(used);
        longActive = countReferences(used & longTerm);
        for (std::size_t i = 0; i < count; ++i) {
            if (longTerm & (1u << i)) continue;
            const auto delta = std::int64_t(references[i].poc) - poc;
            if (!delta) return false;
            entries[size++] = {delta, (used & (1u << i)) != 0};
            if (delta < 0) ++negatives;
        }
        std::sort(entries.begin(), entries.begin() + size, [](const auto &a, const auto &b) {
            if ((a.delta < 0) != (b.delta < 0)) return a.delta < b.delta;
            return a.delta < 0 ? a.delta > b.delta : a.delta < b.delta;
        });
        std::int64_t last = 0;
        for (std::size_t i = 0; i < size; ++i) {
            if (i == negatives) last = 0;
            const auto now = entries[i].delta;
            const auto gap = now < 0 ? last - now : now - last;
            if (gap < 1 || gap > 32768) return false;
            last = now;
        }
        return true;
    }

    void write(RbspWriter &writer) const
    {
        writer.flag(false);
        writer.ue(static_cast<unsigned>(negatives));
        writer.ue(static_cast<unsigned>(size - negatives));
        std::int64_t last = 0;
        for (std::size_t i = 0; i < size; ++i) {
            if (i == negatives) last = 0;
            const auto now = entries[i].delta;
            writer.ue(static_cast<unsigned>((now < 0 ? last - now : now - last) - 1));
            writer.flag(entries[i].used);
            last = now;
        }
    }
};

bool skipOriginalShortTermSet(RbspReader &bits, const DxvaHevcPicture &picture)
{
    if (bits.bits(1)) {
        const auto index = bits.bits(ceilLog2(picture.shortTermSets));
        return bits.valid() && index < picture.shortTermSets;
    }
    if (bits.bits(1)) {
        if (bits.ue() >= picture.shortTermSets) return false;
        bits.bits(1);
        bits.ue();
        for (unsigned i = 0; i <= picture.predictionDeltaPocs; ++i)
            if (!bits.bits(1)) bits.bits(1);
        return bits.valid();
    }
    const auto negatives = bits.ue(), positives = bits.ue();
    if (negatives > DxvaHevcMaxReferences || positives > DxvaHevcMaxReferences - negatives) return false;
    for (unsigned i = 0; i < negatives + positives; ++i) {
        bits.ue();
        bits.bits(1);
    }
    return bits.valid();
}

bool skipPredictionWeights(RbspReader &bits, unsigned l0, unsigned l1)
{
    if (bits.ue() > 7) return false;
    bits.ue();
    for (auto count : {l0, l1}) {
        const auto luma = bits.bits(count), chroma = bits.bits(count);
        for (unsigned i = count; i; --i) {
            const auto bit = 1u << (i - 1);
            if (luma & bit) { bits.ue(); bits.ue(); }
            if (chroma & bit) for (unsigned j = 0; j != 4; ++j) bits.ue();
        }
    }
    return bits.valid();
}

bool skipSliceTail(RbspReader &bits, const DxvaHevcPicture &picture,
    const DxvaHevcRangeExtension &extension, unsigned sliceType,
    unsigned ctbCount, const ShortTermSet &rps)
{
    const auto tool = [&](unsigned n) { return flag(picture.codingTools, n); };
    const auto pps = [&](unsigned n) { return flag(picture.pictureTools, n); };
    unsigned usedLongTerm = 0;
    if (tool(17)) {
        const auto count = bits.ue();
        if (count > DxvaHevcMaxReferences) return false;
        for (unsigned i = 0; i < count; ++i) {
            bits.bits(picture.pocLsbMinus4 + 4);
            usedLongTerm += bits.bits(1);
            if (bits.bits(1)) bits.ue();
        }
    }
    if (usedLongTerm != rps.longActive) return false;
    const bool temporalMvp = tool(18) && bits.bits(1);
    bool sao = false;
    if (tool(2)) sao = bits.bits(2) != 0;
    if (sliceType != 2) {
        const bool b = sliceType == 0;
        auto l0 = unsigned(picture.defaultL0Minus1) + 1;
        auto l1 = b ? unsigned(picture.defaultL1Minus1) + 1 : 0u;
        if (bits.bits(1)) {
            const auto a = bits.ue(), bRefs = b ? bits.ue() : 0;
            if (a >= DxvaHevcMaxReferences || (b && bRefs >= DxvaHevcMaxReferences)) return false;
            l0 = a + 1;
            if (b) l1 = bRefs + 1;
        }
        if (!rps.active) return false;
        if (pps(14) && rps.active > 1) {
            const auto width = ceilLog2(rps.active);
            for (auto count : {l0, l1})
                if (count && bits.bits(1))
                    for (unsigned i = 0; i < count; ++i)
                        if (bits.bits(width) >= rps.active) return false;
        }
        if (b) bits.bits(1);
        if (tool(26)) bits.bits(1);
        if (temporalMvp) {
            const bool fromL0 = !b || bits.bits(1);
            const auto count = fromL0 ? l0 : l1;
            if (count > 1 && bits.ue() >= count) return false;
        }
        if (((!b && pps(4)) || (b && pps(5))) && !skipPredictionWeights(bits, l0, l1)) return false;
        if (bits.ue() > 4) return false;
    }
    bits.ue();
    if (pps(3)) { bits.ue(); bits.ue(); }
    if (flag(extension.flags, 10)) bits.bits(1);
    bool deblockingDisabled = pps(13);
    if (pps(12) && bits.bits(1)) {
        deblockingDisabled = bits.bits(1);
        if (!deblockingDisabled) { bits.ue(); bits.ue(); }
    }
    if (pps(11) && (sao || !deblockingDisabled)) bits.bits(1);
    if (pps(7) || pps(8)) {
        const auto count = bits.ue();
        if (count >= ctbCount) return false;
        if (count) {
            const auto width = bits.ue();
            if (width >= 32 || !bitsThrough(bits, bits.position() + std::size_t(count) * (width + 1))) return false;
        }
    }
    if (pps(15)) {
        const auto length = bits.ue();
        if (length > 256 || !bitsThrough(bits, bits.position() + 8u * length)) return false;
    }
    return bits.valid();
}

bool rewriteShortTermSlice(const std::uint8_t *body, const std::uint8_t *end, RbspReader &bits,
    const DxvaHevcPicture &picture, const DxvaHevcRangeExtension &extension, unsigned sliceType,
    unsigned ctbCount, const ShortTermSet &rps,
    std::vector<std::uint8_t> &output)
{
    const auto beforeRps = bits.position();
    if (!skipOriginalShortTermSet(bits, picture)) return false;
    const auto afterRps = bits.position();
    if (!skipSliceTail(bits, picture, extension, sliceType, ctbCount, rps)) return false;
    const auto headerEnd = bits.position();
    if (!bits.bits(1)) return false;
    if (const auto rest = (8 - (bits.position() & 7)) & 7; rest && bits.bits(static_cast<unsigned>(rest)))
        return false;
    const auto *payload = bits.alignedTail();
    if (!payload || payload >= end) return false;
    RbspReader original(body, static_cast<std::size_t>(end - body));
    RbspWriter rewritten;
    if (!bitsThrough(original, beforeRps, &rewritten) || !bitsThrough(original, afterRps)) return false;
    rps.write(rewritten);
    if (!bitsThrough(original, headerEnd, &rewritten)) return false;
    rewritten.appendAligned(output);
    output.insert(output.end(), payload, end);
    return true;
}

}

bool validDxvaHevcPicture(const VideoCodecDescription &desc, const DxvaHevcPicture &picture,
    const DxvaHevcRangeExtension &extension) noexcept
{
    if (desc.direction != VideoDirection::Decode || desc.codec != videoFourcc('h', 'v', 'c', '1') ||
        !desc.width || !desc.height || desc.width > 8192 || desc.height > 8192 || ((desc.width | desc.height) & 1u) ||
        !desc.frameRateNumerator || desc.frameRateNumerator > 1000000 || !desc.frameRateDenominator ||
        !picture.minBlockColumns || !picture.minBlockRows || picture.minBlockLog2Minus3 > 3 ||
        picture.largerBlockLog2 > 3 || picture.minBlockLog2Minus3 + picture.largerBlockLog2 > 3 ||
        picture.minTransformLog2Minus2 > 3 || picture.largerTransformLog2 > 3 ||
        picture.minTransformLog2Minus2 + picture.largerTransformLog2 > 3 ||
        picture.pocLsbMinus4 > 12 || picture.depthMinus8 != hevcSurfaceDepth(desc.format) ||
        picture.maxBufferMinus1 > 15 || picture.defaultL0Minus1 > 14 || picture.defaultL1Minus1 > 14 ||
        picture.noReordering > 1 || picture.shortTermSets > 64 || picture.longTermSets ||
        picture.predictionDeltaPocs > 16 || (!picture.shortTermSets && picture.predictionDeltaPocs) ||
        picture.cbQp < -12 || picture.cbQp > 12 || picture.crQp < -12 || picture.crQp > 12 ||
        picture.beta < -6 || picture.beta > 6 || picture.tc < -6 || picture.tc > 6 ||
        picture.initialQp < (-26 - 6 * picture.depthMinus8) || picture.initialQp > 25 ||
        (picture.codingTools >> 27) || (picture.pictureTools >> 19)) return false;
    const auto w = codedWidth(picture), h = codedHeight(picture);
    const auto maxBlock = picture.minBlockLog2Minus3 + picture.largerBlockLog2 + 3;
    if (w < desc.width || h < desc.height || w > 8192 || h > 8192 || maxBlock < 4 ||
        picture.transformDepthInter > maxBlock - picture.minTransformLog2Minus2 - 2 ||
        picture.transformDepthIntra > maxBlock - picture.minTransformLog2Minus2 - 2 ||
        picture.qpDeltaDepth > picture.largerBlockLog2 || picture.parallelMergeMinus2 + 2 > maxBlock ||
        !level(desc, picture)) return false;
    if (extension.reserved || extension.flags & ~0x7ffu ||
        extension.saoLumaScale > (picture.depthMinus8 > 2 ? picture.depthMinus8 - 2u : 0u) ||
        extension.saoChromaScale > (picture.depthMinus8 > 2 ? picture.depthMinus8 - 2u : 0u) ||
        (flag(extension.flags, 9) && hevcSurfaceChroma(desc.format) != 3) ||
        (flag(picture.pictureTools, 1) && extension.transformSkipLog2Minus2 >
            picture.minTransformLog2Minus2 + picture.largerTransformLog2)) return false;
    if (flag(extension.flags, 10)) {
        if (extension.chromaQpDepth > picture.largerBlockLog2 || extension.chromaQpListLengthMinus1 >= 6) return false;
        for (unsigned i = 0; i <= extension.chromaQpListLengthMinus1; ++i)
            if (extension.cbQpOffset[i] < -12 || extension.cbQpOffset[i] > 12 ||
                extension.crQpOffset[i] < -12 || extension.crQpOffset[i] > 12) return false;
    }
    if (flag(picture.pictureTools, 7)) {
        const auto columns = ctbs(w, picture), rows = ctbs(h, picture);
        if (picture.columnsMinus1 >= columns || picture.rowsMinus1 >= rows ||
            picture.columnsMinus1 > std::size(picture.columnWidthsMinus1) ||
            picture.rowsMinus1 > std::size(picture.rowHeightsMinus1)) return false;
        if (!flag(picture.pictureTools, 9)) {
            unsigned used = 0;
            for (unsigned i = 0; i < picture.columnsMinus1; ++i) used += 1u + picture.columnWidthsMinus1[i];
            if (used >= columns) return false;
            used = 0;
            for (unsigned i = 0; i < picture.rowsMinus1; ++i) used += 1u + picture.rowHeightsMinus1[i];
            if (used >= rows) return false;
        }
    }
    if (flag(picture.codingTools, 0)) {
        const auto complete = [](const auto &values) {
            return std::all_of(std::begin(values), std::end(values), [](auto value) { return value != 0; });
        };
        const auto completeRows = [&](const auto &rows) {
            return std::all_of(std::begin(rows), std::end(rows), [&](const auto &row) { return complete(row); });
        };
        if (!completeRows(picture.scaling4x4) || !completeRows(picture.scaling8x8) ||
            !completeRows(picture.scaling16x16) || !completeRows(picture.scaling32x32) ||
            !complete(picture.scalingDc16x16) || !complete(picture.scalingDc32x32)) return false;
    }
    return true;
}

bool buildDxvaHevcAccessUnit(const VideoCodecDescription &desc, const DxvaHevcPicture &picture,
    const DxvaHevcRangeExtension &extension, const DxvaSliceRange *slices, std::size_t count, const std::uint8_t *data, std::size_t bytes, std::int32_t poc,
    const DxvaHevcReference *references, std::size_t referenceCount, std::uint32_t referenceFlags,
    DxvaHevcAccessUnit &unit, std::vector<std::uint32_t> *annexBOffsets)
{
    if (!slices || !count || !data || bytes > maxSampleBytes || !validDxvaHevcPicture(desc, picture, extension)) return false;
    const auto ctbCount = ctbs(codedWidth(picture), picture) * ctbs(codedHeight(picture), picture);
    if (count > ctbCount || referenceCount > DxvaHevcMaxReferences || (referenceCount && !references)) return false;
    ShortTermSet shortTerm;
    if (picture.shortTermSets && !shortTerm.load(poc, references, referenceCount, referenceFlags)) return false;
    DxvaHevcAccessUnit result;
    const auto prefix = annexBOffsets ? DxvaHevcAccessUnit::annexBPrefixBytes : 4u;
    if (annexBOffsets) {
        annexBOffsets->resize(count);
        result.sample.swap(unit.sample);
        result.sample.clear();
        result.sample.reserve(bytes);
        level(desc, picture, &result.levelIndex);
    }
    unsigned ppsId = 0, nalType = 0, temporalId = 0;
    std::size_t end = 0;
    for (std::size_t i = 0; i < count; ++i) {
        const auto &range = slices[i];
        if (range.offset < end || range.offset > bytes || range.bytes > bytes - range.offset || range.bytes < 6) return false;
        end = std::size_t(range.offset) + range.bytes;
        const auto *first = data + range.offset, *last = data + end;
        const auto *nal = first;
        while (nal != last && !*nal) ++nal;
        if (nal - first < 2 || nal == last || *nal++ != 1 || last - nal < 3) return false;
        while (last != nal && !last[-1]) --last;
        if (last - nal < 3 || (nal[0] & 0x81) || (nal[1] & 0xf8) || !(nal[1] & 7)) return false;
        const unsigned type = (nal[0] >> 1) & 63, tid = nal[1] & 7;
        const bool irap = type >= 16 && type <= 21;
        const bool idr = type == 19 || type == 20;
        if ((!irap && type > 9) || (irap && tid != 1) ||
            irap != flag(picture.pictureTools, 16) || idr != flag(picture.pictureTools, 17)) return false;
        for (auto p = nal + 2; last - p >= 3; ++p)
            if (!p[0] && !p[1] && p[2] == 1) return false;
        RbspReader bits(nal + 2, static_cast<std::size_t>(last - nal - 2));
        if (bool(bits.bits(1)) != (i == 0)) return false;
        if (irap) bits.bits(1);
        const auto pps = bits.ue();
        if (!bits.valid() || pps > 63 || (i && (pps != ppsId || nalType != type || temporalId != tid))) return false;
        bool dependent = false;
        if (i) {
            dependent = flag(picture.codingTools, 20) && bits.bits(1);
            const auto address = bits.bits(ceilLog2(ctbCount));
            if (!address || address >= ctbCount) return false;
        }
        unsigned sliceType = 0;
        if (!dependent) {
            bits.bits((picture.codingTools >> 22) & 7);
            sliceType = bits.ue();
            if (sliceType > 2) return false;
            if (flag(picture.codingTools, 21)) bits.bits(1);
            if (!idr) {
                const auto width = picture.pocLsbMinus4 + 4;
                if (bits.bits(width) != (static_cast<std::uint32_t>(poc) & ((1u << width) - 1u))) return false;
            } else if (poc) return false;
        }
        if (!bits.valid()) return false;
        if (!i) result.referenceBit = bits.position();
        ppsId = pps;
        nalType = type;
        temporalId = tid;
        result.irap = irap;
        result.resetReferences = type >= 16 && type <= 20;
        result.reference = irap || (type & 1u);
        const auto start = result.sample.size();
        const auto original = static_cast<std::size_t>(last - nal);
        if (start > maxSampleBytes - prefix || original > maxSampleBytes - prefix - start) return false;
        result.sample.resize(start + prefix);
        if (!dependent && !idr && picture.shortTermSets) {
            result.sample.insert(result.sample.end(), nal, nal + 2);
            if (!rewriteShortTermSlice(nal + 2, last, bits, picture, extension, sliceType, ctbCount, shortTerm, result.sample)) return false;
        } else result.sample.insert(result.sample.end(), nal, last);
        if (result.sample.size() > maxSampleBytes) return false;
        if (annexBOffsets) {
            (*annexBOffsets)[i] = static_cast<std::uint32_t>(start);
            result.sample[start + prefix - 1] = 1;
        } else {
            const auto length = result.sample.size() - start - 4;
            for (unsigned j = 0; j < 4; ++j) result.sample[start + j] = static_cast<std::uint8_t>(length >> ((3 - j) * 8));
        }
    }
    result.ppsId = static_cast<std::uint8_t>(ppsId);
    if (!annexBOffsets) configuration(desc, picture, extension, ppsId, result.configuration);
    unit = std::move(result);
    return true;
}

}
