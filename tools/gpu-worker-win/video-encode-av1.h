#pragma once

#include "video-codec.h"
#include <algorithm>

namespace asb {

struct Av1EncodePicture {
    StdVideoAV1ColorConfig color{};
    StdVideoAV1SequenceHeader sequence{};
    StdVideoEncodeAV1OperatingPointInfo operating{};
    VkVideoEncodeAV1SessionParametersCreateInfoKHR create{VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_SESSION_PARAMETERS_CREATE_INFO_KHR};
    StdVideoAV1TileInfo tiles{};
    StdVideoAV1Quantization quantization{};
    StdVideoAV1LoopFilter filter{};
    StdVideoAV1CDEF cdef{};
    StdVideoAV1GlobalMotion motion{};
    StdVideoAV1LoopRestoration restoration{};
    StdVideoEncodeAV1PictureInfo frame{};
    StdVideoEncodeAV1ReferenceInfo target{}, source{};
    VkVideoEncodeAV1PictureInfoKHR picture{VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_PICTURE_INFO_KHR};
    VkVideoEncodeAV1DpbSlotInfoKHR current{VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_DPB_SLOT_INFO_KHR};
    VkVideoEncodeAV1DpbSlotInfoKHR reference{VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_DPB_SLOT_INFO_KHR};
    unsigned widthBits{}, heightBits{}, hintBits{}, flags{}, width{}, height{};
    bool chooseScreen{}, separateUv{}, sourceWarp{}, sourceRefMv{}, sourceSuperRes{}, sourceRestoration{};

    static bool valid(const EncodeFrameCommand &cmd, const VideoAv1Configuration &config)
    {
        if (cmd.frameBits || cmd.pictureOrder >= (1u << config.orderHintBits) || cmd.refreshFrameFlags > 255 ||
            cmd.referenceIndex > 7 || cmd.primaryRefFrame > 7 || cmd.txMode != STD_VIDEO_AV1_TX_MODE_SELECT ||
            (cmd.flags & ~0x6001u) || ((cmd.flags & 0x2000u) && !(config.flags & 0x400000u)) ||
            ((cmd.flags & 0x4000u) && !(config.flags & 0x800000u))) return false;
        if (cmd.keyFrame) return cmd.refreshFrameFlags == 255 && cmd.primaryRefFrame == STD_VIDEO_AV1_PRIMARY_REF_NONE &&
            !cmd.referenceIndex;
        return !(cmd.flags & 1) && cmd.primaryRefFrame < 7 && cmd.interpolationFilter == STD_VIDEO_AV1_INTERPOLATION_FILTER_SWITCHABLE &&
            bool(cmd.reconstruction) == bool(cmd.refreshFrameFlags);
    }

    void configure(const VideoCodecDescription &desc, const VideoEncoderConfiguration &options)
    {
        *this = {};
        width = desc.width;
        height = desc.height;
        flags = options.av1.flags;
        color.flags.separate_uv_delta_q = 1;
        color.BitDepth = desc.format == DXGI_FORMAT_P010 ? 10 : 8;
        color.subsampling_x = color.subsampling_y = 1;
        color.color_primaries = STD_VIDEO_AV1_COLOR_PRIMARIES_UNSPECIFIED;
        color.transfer_characteristics = STD_VIDEO_AV1_TRANSFER_CHARACTERISTICS_UNSPECIFIED;
        color.matrix_coefficients = STD_VIDEO_AV1_MATRIX_COEFFICIENTS_UNSPECIFIED;
        sequence.seq_profile = STD_VIDEO_AV1_PROFILE_MAIN;
        sequence.pColorConfig = &color;
        sequence.frame_width_bits_minus_1 = sequence.frame_height_bits_minus_1 = 15;
        sequence.max_frame_width_minus_1 = static_cast<std::uint16_t>(width - 1);
        sequence.max_frame_height_minus_1 = static_cast<std::uint16_t>(height - 1);
        sequence.flags.enable_filter_intra = (flags & 2) != 0;
        sequence.flags.enable_intra_edge_filter = (flags & 4) != 0;
        sequence.flags.enable_order_hint = 1;
        sequence.flags.enable_cdef = 1;
        sequence.order_hint_bits_minus_1 = static_cast<std::uint8_t>(options.av1.orderHintBits - 1);
        sequence.seq_force_integer_mv = STD_VIDEO_AV1_SELECT_INTEGER_MV;
        operating.seq_level_idx = static_cast<std::uint8_t>(av1EncodeLevel(desc, options));
        create.pStdSequenceHeader = &sequence;
        create.stdOperatingPointCount = 1;
        create.pStdOperatingPoints = &operating;
        tiles.flags.uniform_tile_spacing_flag = 1;
        tiles.TileCols = tiles.TileRows = 1;
        for (auto &params : motion.gm_params) params[2] = params[5] = 65536;
    }

    bool prepare(const EncodeFrameCommand &cmd, const EncodeFrameCommand &previous, int slot, unsigned constantQIndex)
    {
        if (!cmd.keyFrame && !(previous.refreshFrameFlags & (1u << cmd.referenceIndex))) return false;
        frame = {};
        frame.frame_type = cmd.keyFrame ? STD_VIDEO_AV1_FRAME_TYPE_KEY : STD_VIDEO_AV1_FRAME_TYPE_INTER;
        frame.flags.show_frame = 1;
        frame.flags.showable_frame = !cmd.keyFrame;
        frame.flags.error_resilient_mode = cmd.keyFrame != 0;
        frame.flags.force_integer_mv = cmd.keyFrame != 0;
        frame.flags.is_filter_switchable = !cmd.keyFrame;
        frame.flags.is_motion_mode_switchable = !cmd.keyFrame && (cmd.flags & 0x2000u);
        frame.flags.allow_high_precision_mv = !cmd.keyFrame && (cmd.flags & 0x4000u);
        frame.order_hint = static_cast<std::uint8_t>(cmd.pictureOrder);
        frame.primary_ref_frame = cmd.keyFrame ? STD_VIDEO_AV1_PRIMARY_REF_NONE : 0;
        frame.refresh_frame_flags = static_cast<std::uint8_t>(cmd.refreshFrameFlags);
        frame.render_width_minus_1 = sequence.max_frame_width_minus_1;
        frame.render_height_minus_1 = sequence.max_frame_height_minus_1;
        frame.interpolation_filter = STD_VIDEO_AV1_INTERPOLATION_FILTER_SWITCHABLE;
        frame.TxMode = STD_VIDEO_AV1_TX_MODE_SELECT;
        frame.pTileInfo = &tiles;
        frame.pQuantization = &quantization;
        frame.pLoopFilter = &filter;
        frame.pCDEF = &cdef;
        frame.pLoopRestoration = &restoration;
        frame.pGlobalMotion = &motion;
        quantization.base_q_idx = static_cast<std::uint8_t>(constantQIndex);
        picture.constantQIndex = constantQIndex;
        picture.pStdPictureInfo = &frame;
        picture.predictionMode = cmd.keyFrame ? VK_VIDEO_ENCODE_AV1_PREDICTION_MODE_INTRA_ONLY_KHR :
            VK_VIDEO_ENCODE_AV1_PREDICTION_MODE_SINGLE_REFERENCE_KHR;
        picture.rateControlGroup = cmd.keyFrame ? VK_VIDEO_ENCODE_AV1_RATE_CONTROL_GROUP_INTRA_KHR :
            VK_VIDEO_ENCODE_AV1_RATE_CONTROL_GROUP_PREDICTIVE_KHR;
        std::fill_n(picture.referenceNameSlotIndices, 7, -1);
        target.frame_type = frame.frame_type;
        target.OrderHint = frame.order_hint;
        if (!cmd.keyFrame) {
            picture.referenceNameSlotIndices[0] = slot;
            std::fill_n(frame.ref_frame_idx, 7, static_cast<std::int8_t>(cmd.referenceIndex));
            source.frame_type = previous.keyFrame ? STD_VIDEO_AV1_FRAME_TYPE_KEY : STD_VIDEO_AV1_FRAME_TYPE_INTER;
            source.OrderHint = static_cast<std::uint8_t>(previous.pictureOrder);
            frame.ref_order_hint[cmd.referenceIndex] = source.OrderHint;
        }
        current.pStdReferenceInfo = &target;
        reference.pStdReferenceInfo = &source;
        return true;
    }

    struct Obu {
        const std::uint8_t *data{};
        std::size_t bytes{};

        bool next(unsigned &type, Obu &payload)
        {
            if (!bytes || (*data & 0x81)) return false;
            const auto header = *data++;
            --bytes;
            type = (header >> 3) & 15u;
            if (header & 4) {
                if (!bytes || *data++) return false;
                --bytes;
            }
            std::uint64_t size = bytes;
            if (header & 2) {
                size = 0;
                for (unsigned shift = 0;; shift += 7) {
                    if (!bytes || shift > 49) return false;
                    const auto byte = *data++;
                    --bytes;
                    size |= std::uint64_t(byte & 127u) << shift;
                    if (!(byte & 128)) break;
                }
                if (size > bytes) return false;
            }
            payload = {data, static_cast<std::size_t>(size)};
            data += payload.bytes;
            bytes -= payload.bytes;
            return true;
        }
    };

    struct Reader {
        Obu obu;
        std::size_t position{};
        bool valid = true;
        unsigned bits(unsigned count)
        {
            if (count > 32 || position + count > obu.bytes * 8) {
                valid = false;
                return 0;
            }
            unsigned value = 0;
            while (count--) {
                value = (value << 1) | ((obu.data[position / 8] >> (7 - (position & 7))) & 1u);
                ++position;
            }
            return value;
        }
        std::uint64_t signedDelta()
        {
            const auto code = bits(7);
            return static_cast<std::uint64_t>(static_cast<int>(code ^ 64u) - 64);
        }
    };

    bool readSequence(const std::uint8_t *data, std::size_t bytes)
    {
        Obu stream{data, bytes}, unit;
        unsigned type = 0;
        while (type != 1) if (!stream.next(type, unit)) return false;
        Reader seq{unit};
        if (seq.bits(5)) return false;
        if (seq.bits(1)) {
            seq.bits(32);
            seq.bits(32);
            if (seq.bits(1)) {
                unsigned zeros = 0;
                while (!seq.bits(1)) if (++zeros > 31) return false;
                seq.bits(zeros);
            }
            if (seq.bits(1)) return false;
        }
        const bool displayDelay = seq.bits(1) != 0;
        if (seq.bits(5)) return false;
        seq.bits(12);
        if (seq.bits(5) > 7) seq.bits(1);
        if (displayDelay && seq.bits(1)) seq.bits(4);
        widthBits = seq.bits(4) + 1;
        heightBits = seq.bits(4) + 1;
        if (seq.bits(widthBits) + 1 != width || seq.bits(heightBits) + 1 != height || seq.bits(2) ||
            seq.bits(1) != sequence.flags.enable_filter_intra || seq.bits(1) != sequence.flags.enable_intra_edge_filter)
            return false;
        seq.bits(2);
        sourceWarp = seq.bits(1) != 0;
        if (seq.bits(1) || !seq.bits(1)) return false;
        seq.bits(1);
        sourceRefMv = seq.bits(1) != 0;
        chooseScreen = seq.bits(1) != 0;
        if (chooseScreen) {
            if (!seq.bits(1)) seq.bits(1);
        } else if (seq.bits(1)) return false;
        hintBits = seq.bits(3) + 1;
        sourceSuperRes = seq.bits(1) != 0;
        if (!seq.bits(1)) return false;
        sourceRestoration = seq.bits(1) != 0;
        if ((seq.bits(1) != 0) != (color.BitDepth == 10) || seq.bits(1)) return false;
        if (seq.bits(1)) seq.bits(24);
        seq.bits(3);
        separateUv = seq.bits(1) != 0;
        return !seq.bits(1) && seq.valid;
    }

    bool readFilters(Reader &bits, NativeEncodeAv1Metadata &metadata) const
    {
        auto &q = metadata.quantization;
        q[0] = bits.bits(8);
        if (!q[0]) return false;
        metadata.base.averageQp = q[0];
        const auto delta = [&]() -> std::uint64_t { return bits.bits(1) ? bits.signedDelta() : 0; };
        q[1] = delta();
        const bool separate = separateUv && bits.bits(1);
        q[2] = delta();
        q[3] = delta();
        q[4] = separate ? delta() : q[2];
        q[5] = separate ? delta() : q[3];
        if (bits.bits(2)) return false;
        if (bits.bits(1)) {
            metadata.quantizationDelta[0] = 1;
            metadata.quantizationDelta[1] = bits.bits(2);
            if (bits.bits(1)) return false;
        }
        auto &lf = metadata.loopFilter;
        lf[0] = bits.bits(6);
        lf[1] = bits.bits(6);
        if (lf[0] || lf[1]) {
            lf[2] = bits.bits(6);
            lf[3] = bits.bits(6);
        }
        lf[4] = bits.bits(3);
        lf[5] = bits.bits(1);
        if (lf[5]) {
            if (!(flags & 0x40000u)) return false;
            if (bits.bits(1)) {
                for (unsigned i = 0; i < 8; ++i) {
                    if (!bits.bits(1)) continue;
                    lf[6] |= 1ull << i;
                    lf[7 + i] = bits.signedDelta();
                }
                for (unsigned i = 0; i < 2; ++i) {
                    if (!bits.bits(1)) continue;
                    lf[15] |= 1ull << i;
                    lf[16 + i] = bits.signedDelta();
                }
            }
        }
        auto &values = metadata.cdef;
        values[1] = bits.bits(2);
        values[0] = bits.bits(2);
        for (unsigned i = 0; i < (1u << values[0]); ++i) {
            values[2 + i] = bits.bits(4);
            values[18 + i] = bits.bits(2);
            values[10 + i] = bits.bits(4);
            values[26 + i] = bits.bits(2);
        }
        return (!sourceRestoration || !bits.bits(6)) && bits.valid;
    }

    bool readHeader(Reader &bits, const EncodeFrameCommand &cmd, NativeEncodeAv1Metadata &metadata) const
    {
        if (bits.bits(1) || bits.bits(2) != (cmd.keyFrame ? 0u : 1u) || !bits.bits(1) ||
            (!cmd.keyFrame && bits.bits(1)) || bits.bits(1) || (chooseScreen && bits.bits(1))) return false;
        const bool overrideSize = bits.bits(1) != 0;
        if (bits.bits(hintBits) != (cmd.pictureOrder & ((1u << hintBits) - 1))) return false;
        metadata.primaryRefFrame = cmd.keyFrame ? STD_VIDEO_AV1_PRIMARY_REF_NONE : bits.bits(3);
        bool inheritedSize = false;
        if (!cmd.keyFrame) {
            if ((metadata.primaryRefFrame != STD_VIDEO_AV1_PRIMARY_REF_NONE && metadata.primaryRefFrame != 0) ||
                bits.bits(8) != cmd.refreshFrameFlags || bits.bits(1)) return false;
            for (auto &index : metadata.referenceIndices) {
                bits.bits(3);
                index = cmd.referenceIndex;
            }
            if (overrideSize) {
                for (unsigned i = 0; i < 7 && !inheritedSize; ++i) inheritedSize = bits.bits(1) != 0;
            }
        }
        if (!inheritedSize && overrideSize && (bits.bits(widthBits) + 1 != width || bits.bits(heightBits) + 1 != height))
            return false;
        if ((sourceSuperRes && bits.bits(1)) || (!inheritedSize && bits.bits(1))) return false;
        if (!cmd.keyFrame && (bits.bits(1) != frame.flags.allow_high_precision_mv ||
            !bits.bits(1) || bits.bits(1) != frame.flags.is_motion_mode_switchable || (sourceRefMv && bits.bits(1)))) return false;
        if (bits.bits(1) || !bits.bits(1) || (width > 64 && bits.bits(1)) || (height > 64 && bits.bits(1))) return false;
        metadata.cols = metadata.rows = 1;
        metadata.widths[0] = (width + 63) / 64;
        metadata.heights[0] = (height + 63) / 64;
        if (!readFilters(bits, metadata) || !bits.bits(1)) return false;
        if (!cmd.keyFrame && (bits.bits(1) || (sourceWarp && bits.bits(1)))) return false;
        if (bits.bits(1) || (!cmd.keyFrame && bits.bits(7))) return false;
        return bits.valid;
    }

    bool extract(const std::uint8_t *data, std::size_t bytes, const EncodeFrameCommand &cmd,
                 NativeEncodeAv1Metadata &metadata, Obu &tile) const
    {
        Obu stream{data, bytes}, unit;
        unsigned type = 0;
        bool header = false;
        while (stream.bytes) {
            if (!stream.next(type, unit)) return false;
            if (type == 3 || type == 6) {
                if (header) return false;
                Reader bits{unit};
                if (!readHeader(bits, cmd, metadata)) return false;
                header = true;
                if (type == 3 && !bits.bits(1)) return false;
                if ((bits.position & 7) && bits.bits(static_cast<unsigned>(8 - (bits.position & 7)))) return false;
                const auto offset = bits.position / 8;
                if (!bits.valid || (type == 3 && offset != unit.bytes)) return false;
                if (type == 6) tile = {unit.data + offset, unit.bytes - offset};
            } else if (type == 4) {
                if (!header || tile.data) return false;
                tile = unit;
            } else if (type != 1 && type != 2 && type != 5 && type != 15) return false;
        }
        return header && tile.data && tile.bytes;
    }
};

}
