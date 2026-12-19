#include "video-decoder.h"

#include <algorithm>
#include <cstring>

namespace asb {
namespace {

struct Vp9Bits {
    const std::uint8_t *data;
    std::size_t bytes;
    std::size_t bit = 0;
    bool valid = true;

    UINT read(UINT count)
    {
        if (count > bytes * 8 - bit) {
            valid = false;
            return 0;
        }
        UINT value = 0;
        for (; count; --count, ++bit)
            value = (value << 1) | ((data[bit / 8] >> (7 - bit % 8)) & 1u);
        return value;
    }

    std::uint8_t field(UINT count) { return static_cast<std::uint8_t>(read(count)); }
    int signedField(UINT count)
    {
        const auto value = static_cast<int>(read(count));
        return read(1) ? -value : value;
    }
    std::int8_t deltaQ() { return read(1) ? static_cast<std::int8_t>(signedField(4)) : 0; }
    std::uint8_t probability() { return read(1) ? field(8) : 255; }
};

struct Vp9Picture {
    VkVideoDecodeVP9PictureInfoKHR info{VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_PICTURE_INFO_KHR};
    StdVideoDecodeVP9PictureInfo picture{};
    StdVideoVP9ColorConfig color{};
    StdVideoVP9LoopFilter filter{};
    StdVideoVP9Segmentation segments{};
    std::array<std::uint8_t, STD_VIDEO_VP9_REFS_PER_FRAME> names{};

    void loopFilter(Vp9Bits &bits)
    {
        filter.loop_filter_level = bits.field(6);
        filter.loop_filter_sharpness = bits.field(3);
        filter.flags.loop_filter_delta_enabled = bits.read(1);
        filter.flags.loop_filter_delta_update = filter.flags.loop_filter_delta_enabled && bits.read(1);
        filter.update_ref_delta = filter.update_mode_delta = 0;
        if (!filter.flags.loop_filter_delta_update) return;
        const auto update = [&](auto &deltas, std::uint8_t &mask) {
            for (UINT i = 0; i < std::size(deltas); ++i) {
                if (!bits.read(1)) continue;
                mask |= static_cast<std::uint8_t>(1u << i);
                deltas[i] = static_cast<std::int8_t>(bits.signedField(6));
            }
        };
        update(filter.loop_filter_ref_deltas, filter.update_ref_delta);
        update(filter.loop_filter_mode_deltas, filter.update_mode_delta);
    }

    void segmentation(Vp9Bits &bits)
    {
        picture.flags.segmentation_enabled = bits.read(1);
        auto &flags = segments.flags;
        flags.segmentation_update_map = picture.flags.segmentation_enabled && bits.read(1);
        flags.segmentation_temporal_update = 0;
        if (flags.segmentation_update_map) {
            for (auto &p : segments.segmentation_tree_probs) p = bits.probability();
            flags.segmentation_temporal_update = bits.read(1);
            for (auto &p : segments.segmentation_pred_prob) p = flags.segmentation_temporal_update ? bits.probability() : 255;
        }
        flags.segmentation_update_data = picture.flags.segmentation_enabled && bits.read(1);
        if (!flags.segmentation_update_data) return;
        flags.segmentation_abs_or_delta_update = bits.read(1);
        constexpr UINT widths[] = {8, 6, 2, 0};
        for (UINT i = 0; i < STD_VIDEO_VP9_MAX_SEGMENTS; ++i) {
            auto &enabled = segments.FeatureEnabled[i];
            enabled = 0;
            for (UINT j = 0; j < STD_VIDEO_VP9_SEG_LVL_MAX; ++j) {
                auto &value = segments.FeatureData[i][j];
                value = 0;
                if (!bits.read(1)) continue;
                enabled |= static_cast<std::uint8_t>(1u << j);
                value = static_cast<std::int16_t>(j < 2 ? bits.signedField(widths[j]) : bits.field(widths[j]));
            }
        }
    }

    bool parse(const VideoCodecDescription &desc, const DecodeVp9Command &cmd, const std::uint8_t *data,
               const Vp9Picture *previous)
    {
        Vp9Bits bits{data, static_cast<std::size_t>(cmd.bytes)};
        if (bits.read(2) != 2) return false;
        const bool ten = desc.format == DXGI_FORMAT_P010;
        if (bits.read(1) || bits.read(1) != UINT(ten) || bits.read(1)) return false;
        picture.profile = ten ? STD_VIDEO_VP9_PROFILE_2 : STD_VIDEO_VP9_PROFILE_0;
        const bool inter = bits.read(1) != 0;
        auto &flags = picture.flags;
        flags.show_frame = bits.read(1);
        flags.error_resilient_mode = bits.read(1);
        flags.intra_only = inter && !flags.show_frame && bits.read(1);
        if (cmd.flags != ((inter ? DxvaVp9Inter : 0) | (flags.show_frame ? DxvaVp9ShowFrame : 0) |
            (flags.intra_only ? DxvaVp9IntraOnly : 0))) return false;
        const bool intra = !inter || flags.intra_only;
        picture.frame_type = inter ? STD_VIDEO_VP9_FRAME_TYPE_NON_KEY : STD_VIDEO_VP9_FRAME_TYPE_KEY;
        if (inter && !flags.error_resilient_mode) picture.reset_frame_context = bits.field(2);
        bool explicitSize = true;
        if (intra) {
            if (bits.read(24) != 0x498342 || (ten && bits.read(1))) return false;
            color.BitDepth = ten ? 10 : 8;
            color.subsampling_x = color.subsampling_y = 1;
            if (ten || !inter) {
                color.color_space = static_cast<StdVideoVP9ColorSpace>(bits.read(3));
                if (color.color_space >= STD_VIDEO_VP9_COLOR_SPACE_RESERVED) return false;
                color.flags.color_range = bits.read(1);
            } else color.color_space = STD_VIDEO_VP9_COLOR_SPACE_BT_601;
            picture.refresh_frame_flags = inter ? bits.field(8) : 0xff;
        } else {
            if (!previous) return false;
            color = previous->color;
            picture.refresh_frame_flags = bits.field(8);
            for (UINT i = 0; i < names.size(); ++i) {
                names[i] = bits.field(3);
                picture.ref_frame_sign_bias_mask |= static_cast<std::uint8_t>(bits.read(1) << (i + 1));
            }
            for (UINT i = 0; i < names.size(); ++i) {
                if (!bits.read(1)) continue;
                explicitSize = false;
                break;
            }
        }
        if (explicitSize && (bits.read(16) + 1 != desc.width || bits.read(16) + 1 != desc.height)) return false;
        if (bits.read(1)) {
            bits.read(16);
            bits.read(16);
        }
        if (!intra) {
            flags.allow_high_precision_mv = bits.read(1);
            constexpr StdVideoVP9InterpolationFilter filters[] = {STD_VIDEO_VP9_INTERPOLATION_FILTER_EIGHTTAP_SMOOTH,
                STD_VIDEO_VP9_INTERPOLATION_FILTER_EIGHTTAP, STD_VIDEO_VP9_INTERPOLATION_FILTER_EIGHTTAP_SHARP,
                STD_VIDEO_VP9_INTERPOLATION_FILTER_BILINEAR};
            picture.interpolation_filter = bits.read(1) ? STD_VIDEO_VP9_INTERPOLATION_FILTER_SWITCHABLE : filters[bits.read(2)];
        }
        flags.refresh_frame_context = !flags.error_resilient_mode && bits.read(1);
        flags.frame_parallel_decoding_mode = flags.error_resilient_mode || bits.read(1);
        picture.frame_context_idx = bits.field(2);
        if (intra || flags.error_resilient_mode) {
            picture.frame_context_idx = 0;
            picture.ref_frame_sign_bias_mask = 0;
            filter.loop_filter_ref_deltas[0] = 1;
            filter.loop_filter_ref_deltas[2] = filter.loop_filter_ref_deltas[3] = -1;
        } else {
            flags.UsePrevFrameMvs = previous->picture.flags.show_frame;
            filter = previous->filter;
            segments = previous->segments;
        }
        loopFilter(bits);
        picture.base_q_idx = bits.field(8);
        picture.delta_q_y_dc = bits.deltaQ();
        picture.delta_q_uv_dc = bits.deltaQ();
        picture.delta_q_uv_ac = bits.deltaQ();
        segmentation(bits);
        const UINT columns = (desc.width + 63u) / 64u;
        UINT log = 0;
        while ((64u << log) < columns) ++log;
        while ((columns >> (log + 1)) >= 4 && bits.read(1)) ++log;
        picture.tile_cols_log2 = static_cast<std::uint8_t>(log);
        picture.tile_rows_log2 = bits.read(1) ? static_cast<std::uint8_t>(1 + bits.read(1)) : 0;
        const auto compressed = bits.read(16);
        if (!bits.valid || !compressed || bits.read(static_cast<UINT>((8 - bits.bit % 8) % 8))) return false;
        info.compressedHeaderOffset = static_cast<UINT>(bits.bit / 8);
        info.tilesOffset = info.compressedHeaderOffset + compressed;
        return info.tilesOffset < cmd.bytes;
    }
};

}

struct Vp9Decoder {
    struct Reference {
        ObjectId texture{};
        UINT slice{}, slot{};
    };
    std::array<Reference, STD_VIDEO_VP9_NUM_REF_FRAMES> references{};
    std::array<VkVideoReferenceSlotInfoKHR, STD_VIDEO_VP9_REFS_PER_FRAME> active{};
    Vp9Picture current{};
};

HRESULT VideoCodec::decodeVp9(VkCommandBuffer commands, const VideoFrame &frame)
{
    if (!frame.vp9 || !frame.data || !mapped || !frame.vp9->bytes || frame.vp9->bytes > capacity ||
        frame.vp9->bytes > 64u * 1024 * 1024 || !frame.vp9->output ||
        description.codec != videoFourcc('v', 'p', '0', '9') ||
        (description.format != DXGI_FORMAT_NV12 && description.format != DXGI_FORMAT_P010) ||
        std::any_of(std::begin(frame.vp9->reserved), std::end(frame.vp9->reserved), [](auto byte) { return byte != 0; }))
        return E_INVALIDARG;
    const auto &cmd = *frame.vp9;
    Vp9Picture next{};
    if (!next.parse(description, cmd, frame.data, vp9Decoder ? &vp9Decoder->current : nullptr)) return E_INVALIDARG;
    const bool key = next.picture.frame_type == STD_VIDEO_VP9_FRAME_TYPE_KEY;
    const bool reset = key || !vp9Decoder;
    auto pending = vp9Decoder ? vp9Decoder : std::make_shared<Vp9Decoder>();
    auto &state = *pending;
    UINT occupied = 0;
    for (UINT i = 0; i < state.references.size(); ++i) {
        const auto &actual = cmd.references[i];
        const auto &known = state.references[i];
        if (actual.reserved || (!actual.texture && actual.slice) || (actual.texture && (key ||
            actual.texture != known.texture || actual.slice != known.slice))) return E_INVALIDARG;
        if (!key && known.texture) occupied |= 1u << known.slot;
    }
    UINT target = 0;
    while (occupied & (1u << target)) ++target;
    if (target >= slots) return DXGI_ERROR_UNSUPPORTED;
    UINT count = 0, used = 0;
    for (UINT i = 0; i < next.names.size(); ++i) {
        auto &index = next.info.referenceNameSlotIndices[i];
        index = -1;
        if (key || next.picture.flags.intra_only) continue;
        const auto &reference = state.references[next.names[i]];
        if (!reference.texture) return E_INVALIDARG;
        index = static_cast<int>(reference.slot);
        if (used & (1u << reference.slot)) continue;
        used |= 1u << reference.slot;
        state.active[count++] = {VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR, nullptr, index, &dpb[reference.slot]};
    }
    if (frame.data != mapped) std::memcpy(mapped, frame.data, static_cast<std::size_t>(cmd.bytes));
    state.current = next;
    auto &current = state.current;
    current.picture.pColorConfig = &current.color;
    current.picture.pLoopFilter = &current.filter;
    current.picture.pSegmentation = current.picture.flags.segmentation_enabled ? &current.segments : nullptr;
    current.info.pStdPictureInfo = &current.picture;
    const auto result = recordDecode(commands, &current.info, cmd.bytes, reset, target, nullptr, count,
        count ? state.active.data() : nullptr);
    if (FAILED(result)) {
        vp9Decoder.reset();
        return result;
    }
    for (UINT i = 0; i < state.references.size(); ++i)
        if (current.picture.refresh_frame_flags & (1u << i)) state.references[i] = {cmd.output, cmd.outputSlice, target};
    vp9Decoder = std::move(pending);
    return S_OK;
}

}
