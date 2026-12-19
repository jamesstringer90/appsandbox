#include "dxva-avc.h"
#include "h26x-rbsp.h"

#include <algorithm>
#include <utility>

namespace asb {
namespace {

constexpr std::size_t maxSampleBytes = 64u * 1024 * 1024;

unsigned level(const VideoCodecDescription &desc, const DxvaAvcPicture &picture) noexcept
{
    for (const auto &limit : avcLevels) {
        if (limit.supports(desc, picture.macroblockWidth, picture.macroblockHeight, picture.referenceFrames))
            return limit.idc;
    }
    return 0;
}

bool skipScalingList(RbspReader &bits, unsigned count) noexcept
{
    unsigned last = 8, next = 8;
    for (unsigned i = 0; i < count; ++i) {
        if (next) {
            const auto code = bits.ue();
            const auto delta = (code & 1u) ? std::int64_t(code / 2u) + 1 : -std::int64_t(code / 2u);
            next = static_cast<unsigned>((std::int64_t(last) + delta) % 256 + 256) & 255u;
        }
        if (next) last = next;
    }
    return bits.valid();
}

bool skipHrd(RbspReader &bits) noexcept
{
    const auto entries = bits.ue();
    if (!bits.valid() || entries > 31) return false;
    bits.bits(8);
    for (unsigned i = 0; i <= entries; ++i) {
        bits.ue(); bits.ue(); bits.bits(1);
    }
    bits.bits(20);
    return bits.valid();
}

struct AvcVuiLayout {
    std::size_t vui = 0, aspect = 0, aspectEnd = 0, timing = 0, restrictions = 0, reorder = 0;
    unsigned buffering = 0, frameBits = 0, pocBits = 0, references = 0;
    bool progressive = false;
    bool hasVui = false, hasTiming = false, hasRestrictions = false;
};

bool avcVui(RbspReader &bits, unsigned &depth, AvcVuiLayout *layout) noexcept
{
    if (layout) layout->aspect = bits.position();
    if (bits.bits(1) && bits.bits(8) == 255) bits.bits(32);
    if (layout) layout->aspectEnd = bits.position();
    if (bits.bits(1)) bits.bits(1);
    if (bits.bits(1)) {
        bits.bits(4);
        if (bits.bits(1)) bits.bits(24);
    }
    if (bits.bits(1)) { bits.ue(); bits.ue(); }
    if (layout) layout->timing = bits.position();
    if (bits.bits(1)) {
        if (layout) layout->hasTiming = true;
        bits.bits(32); bits.bits(32); bits.bits(1);
    }
    const bool nal = bits.bits(1) != 0;
    if (nal && !skipHrd(bits)) return false;
    const bool vcl = bits.bits(1) != 0;
    if (vcl && !skipHrd(bits)) return false;
    if (nal || vcl) bits.bits(1);
    bits.bits(1);
    if (layout) layout->restrictions = bits.position();
    if (bits.bits(1)) {
        bits.bits(1);
        bits.ue(); bits.ue(); bits.ue(); bits.ue();
        if (layout) layout->reorder = bits.position();
        const auto reorder = bits.ue();
        const auto buffering = bits.ue();
        if (reorder > buffering || buffering > 16) return false;
        depth = reorder;
        if (layout) {
            layout->hasRestrictions = true;
            layout->buffering = buffering;
        }
    }
    return bits.valid();
}

void scalingList(RbspWriter &bits, const std::uint8_t *values, unsigned count)
{
    bits.flag(true);
    int last = 8;
    for (unsigned i = 0; i < count; ++i) {
        const auto next = int(values[i]);
        bits.se(((next - last + 384) & 255) - 128);
        last = next;
    }
}

void parameterSets(const VideoCodecDescription &desc, const DxvaAvcPicture &picture, unsigned ppsId,
    std::vector<std::uint8_t> &configuration)
{
    RbspWriter sequence;
    const auto has = [&](DxvaAvcFlag flag) { return (picture.flags & flag) != 0; };
    const auto chroma = hevcSurfaceChroma(desc.format), depth = hevcSurfaceDepth(desc.format);
    sequence.bits(chroma == 3 ? 244 : chroma == 2 ? 122 : depth ? 110 : 100, 8);
    sequence.bits(0, 8);
    sequence.bits(level(desc, picture), 8);
    sequence.ue(0);
    sequence.ue(chroma);
    if (chroma == 3) sequence.flag(false);
    sequence.ue(depth);
    sequence.ue(depth);
    sequence.flag(false);
    sequence.flag(false);
    sequence.ue(picture.frameNumberBits - 4);
    sequence.ue(picture.orderCountType);
    if (!picture.orderCountType) sequence.ue(picture.orderCountBits - 4);
    sequence.ue(picture.referenceFrames);
    sequence.flag(true);
    sequence.ue(picture.macroblockWidth - 1);
    sequence.ue(picture.macroblockHeight - 1);
    sequence.flag(true);
    sequence.flag(has(DxvaAvcDirect8x8));
    const auto cropRight = (16u * picture.macroblockWidth - desc.width) / (chroma == 3 ? 1 : 2);
    const auto cropBottom = (16u * picture.macroblockHeight - desc.height) / (chroma == 1 ? 2 : 1);
    sequence.flag(cropRight || cropBottom);
    if (cropRight || cropBottom) {
        sequence.ue(0); sequence.ue(cropRight);
        sequence.ue(0); sequence.ue(cropBottom);
    }
    sequence.flag(false);
    sequence.appendNal(configuration, {0x67});

    RbspWriter pps;
    pps.ue(ppsId);
    pps.ue(0);
    pps.flag(has(DxvaAvcCabac));
    pps.flag(has(DxvaAvcBottomFieldOrder));
    pps.ue(0);
    pps.ue(picture.defaultReferencesL0 - 1);
    pps.ue(picture.defaultReferencesL1 - 1);
    pps.flag(has(DxvaAvcWeightedPrediction));
    pps.bits(picture.weightedBipred, 2);
    pps.se(picture.initialQp);
    pps.se(picture.initialQs);
    pps.se(picture.chromaQpOffset);
    pps.flag(has(DxvaAvcDeblockingControl));
    pps.flag(has(DxvaAvcConstrainedIntra));
    pps.flag(has(DxvaAvcRedundantPicture));
    const auto notFlat = [](const auto &rows) {
        for (const auto &row : rows)
            if (std::any_of(std::begin(row), std::end(row), [](auto value) { return value != 16; })) return true;
        return false;
    };
    const bool transform8x8 = has(DxvaAvcTransform8x8);
    const bool matrix = notFlat(picture.scaling4x4) || (transform8x8 && notFlat(picture.scaling8x8));
    pps.flag(transform8x8);
    pps.flag(matrix);
    if (matrix) {
        for (const auto &row : picture.scaling4x4) scalingList(pps, row, 16);
        if (transform8x8)
            for (const auto &row : picture.scaling8x8) scalingList(pps, row, 64);
    }
    pps.se(picture.secondChromaQpOffset);
    pps.appendNal(configuration, {0x68});
}

bool parseAvcSequenceLayout(const std::uint8_t *nal, std::size_t size, AvcSequence &result, AvcVuiLayout *layout) noexcept
{
    if (!nal || size < 5 || (nal[0] & 0x9fu) != 7u) return false;
    RbspReader bits(nal + 1, size - 1);
    AvcSequence sequence{bits.bits(8), 1, 0, 0, 16};
    const auto constraints = bits.bits(8), levelId = bits.bits(8);
    if (bits.ue() > 31) return false;
    if (sequence.profile == 100 || sequence.profile == 110 || sequence.profile == 122 || sequence.profile == 244) {
        sequence.chroma = bits.ue();
        if (sequence.chroma > 3) return false;
        if (sequence.chroma == 3) bits.bits(1);
        sequence.lumaDepth = bits.ue();
        sequence.chromaDepth = bits.ue();
        if (sequence.lumaDepth > 6 || sequence.chromaDepth > 6) return false;
        bits.bits(1);
        if (bits.bits(1)) {
            const auto lists = sequence.chroma == 3 ? 12u : 8u;
            for (unsigned i = 0; i < lists; ++i)
                if (bits.bits(1) && !skipScalingList(bits, i < 6 ? 16 : 64)) return false;
        }
    } else if (sequence.profile != 66 && sequence.profile != 77 && sequence.profile != 88) return false;
    const auto frameBitsMinus4 = bits.ue();
    if (frameBitsMinus4 > 12) return false;
    if (layout) layout->frameBits = frameBitsMinus4 + 4;
    const auto orderType = bits.ue();
    if (orderType == 0) {
        const auto pocBitsMinus4 = bits.ue();
        if (pocBitsMinus4 > 12) return false;
        if (layout) layout->pocBits = pocBitsMinus4 + 4;
    } else if (orderType == 1) {
        bits.bits(1); bits.ue(); bits.ue();
        const auto count = bits.ue();
        if (count > 255) return false;
        for (unsigned i = 0; i < count; ++i) bits.ue();
    } else if (orderType != 2) return false;
    const auto references = bits.ue();
    if (references > 16) return false;
    if (layout) layout->references = references;
    bits.bits(1);
    const auto width = bits.ue(), height = bits.ue();
    if (width >= 512 || height >= 512) return false;
    const bool frameOnly = bits.bits(1) != 0;
    if (!frameOnly) bits.bits(1);
    bits.bits(1);
    if (bits.bits(1)) { bits.ue(); bits.ue(); bits.ue(); bits.ue(); }
    if (!bits.valid()) return false;
    const auto blocks = (width + 1) * (height + 1) * (frameOnly ? 1 : 2);
    const auto effectiveLevel = (levelId == 9 || (levelId == 11 && (constraints & 16u))) ? 10u : levelId;
    const auto limit = std::find_if(std::begin(avcLevels), std::end(avcLevels), [effectiveLevel](const auto &l) {
        return l.idc == effectiveLevel;
    });
    if (limit != std::end(avcLevels))
        sequence.reorderDepth = std::min(16u, std::max(references, limit->dpb / blocks));
    if (layout) {
        layout->buffering = sequence.reorderDepth;
        layout->progressive = frameOnly && orderType != 1;
        layout->vui = bits.position();
    }
    if (sequence.profile >= 100 && (constraints & 16u)) sequence.reorderDepth = 0;
    if (bits.bits(1)) {
        if (layout) layout->hasVui = true;
        if (!avcVui(bits, sequence.reorderDepth, layout)) return false;
    }
    if (!bits.valid()) return false;
    result = sequence;
    return true;
}
}

bool parseAvcSequence(const std::uint8_t *nal, std::size_t size, AvcSequence &result) noexcept
{
    return parseAvcSequenceLayout(nal, size, result, nullptr);
}

bool encodeAvcSlice(const EncodeFrameCommand &command, const std::uint8_t *sps, std::size_t spsSize,
    const std::uint8_t *pps, std::size_t ppsSize, const std::uint8_t *slice, std::size_t size,
    std::vector<std::uint8_t> &output, std::uint64_t &headerBits, std::uint64_t &qp)
{
    AvcSequence sequence{};
    AvcVuiLayout layout{};
    if (!parseAvcSequenceLayout(sps, spsSize, sequence, &layout) || !layout.progressive || layout.references != 1 ||
        sequence.chroma != 1 || sequence.lumaDepth || sequence.chromaDepth ||
        !pps || ppsSize < 2 || (pps[0] & 31u) != 8 || !slice || size < 2 || size > maxSampleBytes ||
        (slice[0] & 0x9fu) != (command.keyFrame ? 5u : 1u)) return false;
    const bool sourceReference = (slice[0] & 0x60u) != 0;
    const bool reference = command.keyFrame || command.reconstruction;
    if (reference && !sourceReference) return false;
    RbspReader params(pps + 1, ppsSize - 1);
    const auto sourceId = params.ue();
    params.ue();
    const bool cabac = params.bits(1);
    if (cabac != bool(command.flags & EncodeAvcCabac) || params.bits(1) || params.ue() || params.ue() || params.ue() ||
        params.bits(3) || params.ue() || params.ue() || params.ue() || params.bits(3) != 4) return false;
    const bool transform8x8 = sequence.profile == 100 && params.bits(1);
    if (!params.valid() || transform8x8 != bool(command.flags & EncodeAvcTransform8x8)) return false;

    RbspReader source(slice + 1, size - 1);
    if (source.ue()) return false;
    const auto type = source.ue();
    if (type > 9 || type % 5 != (command.keyFrame ? 2u : 0u) || source.ue() != sourceId) return false;
    source.bits(layout.frameBits);
    if (command.keyFrame) source.ue();
    if (layout.pocBits) source.bits(layout.pocBits);
    RbspWriter target;
    target.ue(0);
    target.ue(type);
    target.ue(command.ppsId);
    target.bits(command.frameNumber, command.frameBits);
    if (command.keyFrame) target.ue(command.idrId);
    if (!command.pocType) target.bits(command.pictureOrder, command.pocBits);
    if (command.keyFrame) {
        const auto marking = source.bits(2);
        if (marking & 1u) return false;
        target.bits(marking, 2);
    } else {
        if ((source.bits(1) && source.ue()) || source.bits(1) || (sourceReference && source.bits(1))) return false;
        const bool overrideCount = command.flags & EncodeAvcOverrideReferenceCount;
        target.flag(overrideCount);
        if (overrideCount) target.ue(0);
        target.flag(false);
        if (reference) {
            const bool retirePrevious = command.flags & EncodeAvcRetirePrevious;
            target.flag(retirePrevious);
            if (retirePrevious) {
                target.ue(1);
                target.ue(0);
                target.ue(0);
            }
        }
        if (cabac) {
            const auto init = source.ue();
            if (init > 2) return false;
            target.ue(init);
        }
    }
    const auto delta = source.ue();
    if (delta > 52 || delta == 51 || source.ue() || source.ue() || source.ue() || !source.valid()) return false;
    qp = delta & 1u ? 26u + ((delta + 1) >> 1) : 26u - (delta >> 1);
    target.ue(delta);
    target.bits(7, 3);
    output.assign({0, 0, 0, 1, static_cast<std::uint8_t>(reference ? slice[0] : 1u)});
    if (cabac) {
        while (source.position() & 7u)
            if (!source.bits(1)) return false;
        const auto *payload = source.alignedTail();
        if (!payload || payload >= slice + size) return false;
        while (target.position() & 7u) target.flag(true);
        target.appendEscaped(output);
        headerBits = output.size() * 8;
        output.insert(output.end(), payload, slice + size);
    } else {
        headerBits = output.size() * 8 + target.position();
        unsigned trailing = 0;
        while (source.alignedTail() != slice + size) {
            const bool bit = source.bits(1);
            if (!source.valid()) return false;
            target.flag(bit);
            trailing = bit ? 0 : trailing + 1;
        }
        if (trailing > 7) return false;
        target.appendEscaped(output);
        if (!output.back()) output.pop_back();
    }
    return true;
}

bool avcOrderedSequence(const std::uint8_t *nal, std::size_t bytes, const VideoCodecDescription &description,
    std::uint32_t aspectWidth, std::uint32_t aspectHeight, std::vector<std::uint8_t> &result)
{
    AvcSequence sequence{};
    AvcVuiLayout layout{};
    if (!aspectWidth || !aspectHeight || aspectWidth > UINT16_MAX || aspectHeight > UINT16_MAX ||
        !description.frameRateNumerator || description.frameRateNumerator > UINT32_MAX / 2 ||
        !description.frameRateDenominator || !parseAvcSequenceLayout(nal, bytes, sequence, &layout)) return false;
    RbspReader source(nal + 1, bytes - 1);
    RbspWriter target;
    const auto copyTo = [&](std::size_t end) {
        while (source.position() < end && source.valid()) target.bits(source.bits(1), 1);
        return source.valid() && source.position() == end;
    };
    const auto aspect = [&] {
        target.flag(true);
        if (aspectWidth == aspectHeight) target.bits(1, 8);
        else {
            target.bits(255, 8);
            target.bits(aspectWidth, 16);
            target.bits(aspectHeight, 16);
        }
    };
    const auto timing = [&] {
        target.flag(true);
        target.bits(description.frameRateDenominator, 32);
        target.bits(description.frameRateNumerator * 2, 32);
        target.flag(false);
    };
    if (!layout.hasVui) {
        if (!copyTo(layout.vui)) return false;
        target.flag(true);
        aspect();
        target.flag(false);
        const bool fullRange = description.format == VideoNV12Full;
        target.flag(fullRange);
        if (fullRange) {
            target.bits(5, 3);
            target.flag(true);
            target.flag(false);
        }
        target.flag(false);
        timing();
        target.bits(0, 3);
    } else {
        if (!copyTo(layout.aspect)) return false;
        while (source.position() < layout.aspectEnd && source.valid()) source.bits(1);
        if (!source.valid() || !layout.aspectEnd) return false;
        aspect();
        if (!copyTo(layout.timing)) return false;
        if (!layout.hasTiming) {
            source.bits(1);
            timing();
        }
        if (!copyTo(layout.hasRestrictions ? layout.reorder : layout.restrictions)) return false;
    }
    if (!layout.hasRestrictions) {
        target.flag(true);
        target.flag(true);
        target.ue(2);
        target.ue(1);
        target.ue(16);
        target.ue(16);
    }
    target.ue(0);
    target.ue(layout.buffering);
    result.assign(1, nal[0]);
    target.appendAligned(result);
    return true;
}

bool avcProbeConfiguration(const VideoCodecDescription &desc, std::vector<std::uint8_t> &configuration)
{
    DxvaAvcPicture picture{};
    picture.macroblockWidth = static_cast<std::uint16_t>((desc.width + 15) / 16);
    picture.macroblockHeight = static_cast<std::uint16_t>((desc.height + 15) / 16);
    picture.referenceFrames = 1;
    picture.frameNumberBits = picture.orderCountBits = 4;
    picture.defaultReferencesL0 = picture.defaultReferencesL1 = 1;
    picture.flags = DxvaAvcDirect8x8 | DxvaAvcDeblockingControl;
    for (auto &row : picture.scaling4x4) std::fill(std::begin(row), std::end(row), std::uint8_t{16});
    for (auto &row : picture.scaling8x8) std::fill(std::begin(row), std::end(row), std::uint8_t{16});
    if (!validDxvaAvcPicture(desc, picture)) return false;
    parameterSets(desc, picture, 0, configuration);
    return !configuration.empty();
}

bool validDxvaAvcPicture(const VideoCodecDescription &desc, const DxvaAvcPicture &picture) noexcept
{
    if (desc.direction != VideoDirection::Decode || desc.codec != videoFourcc('a', 'v', 'c', '1') ||
        !desc.width || !desc.height || desc.width > 8192 || desc.height > 8192 || ((desc.width | desc.height) & 1u) ||
        !desc.frameRateNumerator || desc.frameRateNumerator > 1000000 || !desc.frameRateDenominator ||
        picture.macroblockWidth != (desc.width + 15) / 16 || picture.macroblockHeight != (desc.height + 15) / 16 ||
        picture.referenceFrames > 16 || picture.frameNumberBits < 4 || picture.frameNumberBits > 16 ||
        (picture.orderCountType != 0 && picture.orderCountType != 2) ||
        (picture.orderCountType == 0 ? picture.orderCountBits < 4 || picture.orderCountBits > 16 : picture.orderCountBits != 0) ||
        !picture.defaultReferencesL0 || picture.defaultReferencesL0 > 32 ||
        !picture.defaultReferencesL1 || picture.defaultReferencesL1 > 32 || picture.weightedBipred > 2 ||
        picture.initialQp < -26 || picture.initialQp > 25 || picture.initialQs < -26 || picture.initialQs > 25 ||
        picture.chromaQpOffset < -12 || picture.chromaQpOffset > 12 ||
        picture.secondChromaQpOffset < -12 || picture.secondChromaQpOffset > 12 ||
        (picture.flags & ~255u) || picture.reserved || picture.reserved2 || !level(desc, picture)) return false;
    const auto complete = [](const auto &rows) {
        for (const auto &row : rows)
            if (std::find(std::begin(row), std::end(row), 0) != std::end(row)) return false;
        return true;
    };
    return complete(picture.scaling4x4) && (!(picture.flags & DxvaAvcTransform8x8) || complete(picture.scaling8x8));
}

bool DxvaAvcSlices::next(const DxvaAvcPicture &picture, const DxvaSliceRange &slice, const std::uint8_t *data,
    std::size_t bytes) noexcept
{
    if (!data || slice.offset < end || slice.offset > bytes || slice.bytes > bytes - slice.offset || slice.bytes < 5)
        return false;
    const auto *first = data + slice.offset, *last = first + slice.bytes;
    const auto *start = first;
    while (start != last && !*start) ++start;
    if (start - first < 2 || start == last || *start++ != 1 || last - start < 2) return false;
    while (last != start && !last[-1]) --last;
    if (last - start < 2 || (*start & 0x80)) return false;
    const unsigned type = *start & 31u;
    const bool isReference = (*start & 0x60) != 0;
    if ((type != 1 && type != 5) || (type == 5 && !isReference) ||
        (end && ((type == 5) != idr || isReference != reference))) return false;
    for (auto p = start + 1; last - p >= 3; ++p)
        if (!p[0] && !p[1] && p[2] == 1) return false;
    RbspReader prefix(start + 1, static_cast<std::size_t>(last - start - 1));
    std::uint32_t firstBlock = 0, sliceType = 0, ppsId = 0, number = 0, idrId = 0;
    if (!prefix.ue(firstBlock) || firstBlock >= std::uint32_t(picture.macroblockWidth) * picture.macroblockHeight ||
        !prefix.ue(sliceType) || sliceType > 9 || sliceType % 5 > 2 ||
        !prefix.ue(ppsId) || ppsId > 255 || !prefix.bits(picture.frameNumberBits, number) ||
        (type == 5 && (!prefix.ue(idrId) || idrId > UINT16_MAX || sliceType % 5 != 2)) ||
        (end && (pps != ppsId || number != frameNumber || idrId != idrPictureId))) return false;
    pps = static_cast<std::uint8_t>(ppsId);
    idr = type == 5;
    reference = isReference;
    intra = intra && sliceType % 5 == 2;
    frameNumber = static_cast<std::uint16_t>(number);
    idrPictureId = static_cast<std::uint16_t>(idrId);
    nal = start;
    length = static_cast<std::size_t>(last - start);
    end = std::size_t(slice.offset) + slice.bytes;
    return true;
}

bool buildDxvaAvcAccessUnit(const VideoCodecDescription &desc, const DxvaAvcPicture &picture,
    const DxvaSliceRange *slices, std::size_t count, const std::uint8_t *data, std::size_t bytes, DxvaAvcAccessUnit &unit)
{
    if (!slices || !count || !data || bytes > maxSampleBytes ||
        count > std::size_t(picture.macroblockWidth) * picture.macroblockHeight || !validDxvaAvcPicture(desc, picture))
        return false;
    DxvaAvcAccessUnit result;
    DxvaAvcSlices frame;
    for (std::size_t i = 0; i < count; ++i) {
        if (!frame.next(picture, slices[i], data, bytes)) return false;
        const auto length = frame.length;
        if (result.sample.size() > maxSampleBytes - 4 || length > maxSampleBytes - 4 - result.sample.size()) return false;
        result.sample.insert(result.sample.end(), {static_cast<std::uint8_t>(length >> 24),
            static_cast<std::uint8_t>(length >> 16), static_cast<std::uint8_t>(length >> 8), static_cast<std::uint8_t>(length)});
        result.sample.insert(result.sample.end(), frame.nal, frame.nal + length);
    }
    result.idr = frame.idr;
    result.reference = frame.reference;
    result.frameNumber = frame.frameNumber;
    parameterSets(desc, picture, frame.pps, result.configuration);
    unit = std::move(result);
    return true;
}

}
