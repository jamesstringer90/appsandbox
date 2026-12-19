#include "video-decoder.h"
#include "../gpu-worker-mac/dxva-av1.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <iterator>

namespace asb {

struct Av1Decoder {
    std::array<Av1ReferenceState, 9> active{};
    std::array<StdVideoDecodeAV1ReferenceInfo, 9> saved{};
    std::array<VkVideoDecodeAV1DpbSlotInfoKHR, 9> metadata{};
    std::array<VkVideoReferenceSlotInfoKHR, 7> bindings{};
    std::vector<std::uint8_t> configuration;
    std::vector<std::uint32_t> offsets, sizes;
    VkVideoDecodeAV1PictureInfoKHR decode{};
    StdVideoAV1ColorConfig color{};
    StdVideoAV1SequenceHeader sequence{};
    StdVideoDecodeAV1PictureInfo picture{};
    StdVideoAV1TileInfo tiles{};
    StdVideoAV1Quantization quantization{};
    StdVideoAV1Segmentation segmentation{};
    StdVideoAV1LoopFilter loop{};
    StdVideoAV1CDEF cdef{};
    StdVideoAV1LoopRestoration restoration{};
    StdVideoAV1GlobalMotion motion{};
    StdVideoAV1FilmGrain grain{};
    std::uint16_t columns[65]{}, rows[65]{}, widths[64]{}, heights[64]{};

    void configure(const DxvaAv1Picture &p, const Av1AccessUnit &unit)
    {
        color = {};
        color.flags.mono_chrome = av1::monochrome(p);
        color.flags.separate_uv_delta_q = !color.flags.mono_chrome;
        color.BitDepth = p.bitDepth;
        color.subsampling_x = color.subsampling_y = 1;
        color.color_primaries = STD_VIDEO_AV1_COLOR_PRIMARIES_UNSPECIFIED;
        color.transfer_characteristics = STD_VIDEO_AV1_TRANSFER_CHARACTERISTICS_UNSPECIFIED;
        color.matrix_coefficients = STD_VIDEO_AV1_MATRIX_COEFFICIENTS_UNSPECIFIED;
        sequence = {};
        sequence.pColorConfig = &color;
        sequence.seq_profile = STD_VIDEO_AV1_PROFILE_MAIN;
        sequence.frame_width_bits_minus_1 = static_cast<std::uint8_t>(unit.widthBits - 1);
        sequence.frame_height_bits_minus_1 = static_cast<std::uint8_t>(unit.heightBits - 1);
        sequence.max_frame_width_minus_1 = static_cast<std::uint16_t>(p.maxWidth - 1);
        sequence.max_frame_height_minus_1 = static_cast<std::uint16_t>(p.maxHeight - 1);
        sequence.seq_force_integer_mv = STD_VIDEO_AV1_SELECT_INTEGER_MV;
        sequence.seq_force_screen_content_tools = STD_VIDEO_AV1_SELECT_SCREEN_CONTENT_TOOLS;
        auto &flags = sequence.flags;
        flags.use_128x128_superblock = av1::tool(p, av1::use128);
        flags.enable_filter_intra = av1::tool(p, av1::filterIntra);
        flags.enable_intra_edge_filter = av1::tool(p, av1::intraEdge);
        flags.enable_interintra_compound = av1::tool(p, av1::interIntra);
        flags.enable_masked_compound = av1::tool(p, av1::maskedCompound);
        flags.enable_warped_motion = 1;
        flags.enable_dual_filter = av1::tool(p, av1::dualFilter);
        if (p.orderHintBits) {
            flags.enable_order_hint = 1;
            flags.enable_jnt_comp = av1::tool(p, av1::jointCompound);
            flags.enable_ref_frame_mvs = av1::tool(p, av1::enableReferenceMvs);
            sequence.order_hint_bits_minus_1 = p.orderHintBits - 1;
        }
        flags.enable_superres = 1;
        flags.enable_cdef = av1::tool(p, av1::cdefEnabled);
        flags.enable_restoration = av1::tool(p, av1::restoration);
        flags.film_grain_params_present = av1::tool(p, av1::grainPresent);
    }

    VkDeviceSize layout(const DecodeAv1Command &cmd, const DxvaSliceRange *ranges, const Av1AccessUnit &unit)
    {
        const auto &p = cmd.picture;
        const auto sb = sequence.flags.use_128x128_superblock ? 32u : 16u;
        const auto coded = (p.width * 8 + p.superresDenominator / 2) / p.superresDenominator;
        const auto axis = [&](UINT count, const std::uint16_t *values, UINT pixels, std::uint16_t *starts,
                              std::uint16_t *extents) {
            for (UINT i = 0; i < count; ++i) {
                extents[i] = values[i] - 1;
                starts[i + 1] = static_cast<std::uint16_t>(starts[i] + values[i] * sb);
            }
            starts[count] = static_cast<std::uint16_t>(2 * ((pixels + 7) / 8));
        };
        axis(p.tileColumns, p.tileWidths, coded, columns, widths);
        axis(p.tileRows, p.tileHeights, p.height, rows, heights);
        tiles.flags.uniform_tile_spacing_flag = unit.uniform;
        tiles.TileCols = p.tileColumns;
        tiles.TileRows = p.tileRows;
        tiles.context_update_tile_id = p.contextUpdateTile;
        tiles.tile_size_bytes_minus_1 = static_cast<std::uint8_t>(unit.tileBytes - 1);
        tiles.pMiColStarts = columns;
        tiles.pMiRowStarts = rows;
        tiles.pWidthInSbsMinus1 = widths;
        tiles.pHeightInSbsMinus1 = heights;
        offsets.resize(cmd.tileCount);
        sizes.resize(cmd.tileCount);
        auto offset = static_cast<std::uint32_t>(unit.tileStart);
        for (UINT i = 0; i < cmd.tileCount; ++i) {
            if (i + 1 < cmd.tileCount) offset += unit.tileBytes;
            offsets[i] = offset;
            sizes[i] = ranges[i].bytes;
            offset += sizes[i];
        }
        decode.frameHeaderOffset = static_cast<std::uint32_t>(unit.frameStart);
        decode.tileCount = cmd.tileCount;
        decode.pTileOffsets = offsets.data();
        decode.pTileSizes = sizes.data();
        return offset;
    }

    void filters(const DxvaAv1Picture &p, bool lossless)
    {
        const auto &q = p.quantization;
        auto &flags = picture.flags;
        flags.delta_q_present = av1::bit(q.flags, 0);
        picture.delta_q_res = (q.flags >> 1) & 3;
        quantization.flags.using_qmatrix = q.matrixY != 255;
        quantization.flags.diff_uv_delta = !av1::monochrome(p) && (q.uDc != q.vDc || q.uAc != q.vAc);
        quantization.base_q_idx = q.base;
        quantization.DeltaQYDc = q.yDc;
        quantization.DeltaQUDc = q.uDc;
        quantization.DeltaQUAc = q.uAc;
        quantization.DeltaQVDc = q.vDc;
        quantization.DeltaQVAc = q.vAc;
        quantization.qm_y = q.matrixY;
        quantization.qm_u = q.matrixU;
        quantization.qm_v = q.matrixV;
        const auto &seg = p.segmentation;
        flags.segmentation_enabled = av1::bit(seg.flags, 0);
        flags.segmentation_update_map = av1::bit(seg.flags, 1);
        flags.segmentation_temporal_update = av1::bit(seg.flags, 3);
        flags.segmentation_update_data = flags.segmentation_enabled;
        std::memcpy(segmentation.FeatureEnabled, seg.masks, sizeof(seg.masks));
        std::memcpy(segmentation.FeatureData, seg.values, sizeof(seg.values));
        flags.delta_lf_present = av1::bit(p.loop.flags, 3);
        flags.delta_lf_multi = av1::bit(p.loop.flags, 2);
        picture.delta_lf_res = p.loop.deltaResolution;
        loop.flags.loop_filter_delta_enabled = av1::bit(p.loop.flags, 0);
        loop.flags.loop_filter_delta_update = loop.flags.loop_filter_delta_enabled;
        loop.update_ref_delta = loop.flags.loop_filter_delta_update ? 255 : 0;
        loop.update_mode_delta = loop.flags.loop_filter_delta_update ? 3 : 0;
        loop.loop_filter_sharpness = p.loop.sharpness;
        std::memcpy(loop.loop_filter_level, p.loop.levels, sizeof(p.loop.levels));
        std::memcpy(loop.loop_filter_ref_deltas, p.loop.referenceDeltas, sizeof(p.loop.referenceDeltas));
        std::memcpy(loop.loop_filter_mode_deltas, p.loop.modeDeltas, sizeof(p.loop.modeDeltas));
        cdef.cdef_damping_minus_3 = p.cdef & 3;
        cdef.cdef_bits = (p.cdef >> 2) & 3;
        for (UINT i = 0; i < 8; ++i) {
            cdef.cdef_y_pri_strength[i] = p.cdefY[i] & 63;
            cdef.cdef_y_sec_strength[i] = p.cdefY[i] >> 6;
            cdef.cdef_uv_pri_strength[i] = p.cdefUV[i] & 63;
            cdef.cdef_uv_sec_strength[i] = p.cdefUV[i] >> 6;
        }
        restoration = {};
        if (sequence.flags.enable_restoration && !flags.allow_intrabc && (!lossless || flags.use_superres)) {
            for (UINT i = 0; i < (av1::monochrome(p) ? 1u : 3u); ++i) {
                const auto type = p.loop.restorationTypes[i];
                if (!type) continue;
                flags.UsesLr = 1;
                if (i) flags.usesChromaLr = 1;
                restoration.FrameRestorationType[i] = static_cast<StdVideoAV1FrameRestorationType>(type);
                restoration.LoopRestorationSize[i] = p.loop.restorationSizes[i] - 5;
            }
        }
    }

    void filmGrain(const DxvaAv1Grain &g)
    {
        grain = {};
        if (!picture.flags.apply_grain) return;
        grain.flags.update_grain = 1;
        grain.flags.chroma_scaling_from_luma = av1::bit(g.flags, 3);
        grain.flags.overlap_flag = av1::bit(g.flags, 10);
        grain.flags.clip_to_restricted_range = av1::bit(g.flags, 11);
        grain.grain_scaling_minus_8 = (g.flags >> 1) & 3;
        grain.ar_coeff_lag = (g.flags >> 4) & 3;
        grain.ar_coeff_shift_minus_6 = (g.flags >> 6) & 3;
        grain.grain_scale_shift = (g.flags >> 8) & 3;
        grain.grain_seed = g.seed;
        grain.num_y_points = g.yCount;
        grain.num_cb_points = g.cbCount;
        grain.num_cr_points = g.crCount;
        const auto points = [](const auto &pairs, auto &values, auto &scales) {
            for (std::size_t i = 0; i < std::size(pairs); ++i) {
                values[i] = pairs[i][0];
                scales[i] = pairs[i][1];
            }
        };
        points(g.y, grain.point_y_value, grain.point_y_scaling);
        points(g.cb, grain.point_cb_value, grain.point_cb_scaling);
        points(g.cr, grain.point_cr_value, grain.point_cr_scaling);
        std::memcpy(grain.ar_coeffs_y_plus_128, g.yCoeff, sizeof(g.yCoeff));
        std::memcpy(grain.ar_coeffs_cb_plus_128, g.cbCoeff, sizeof(g.cbCoeff));
        std::memcpy(grain.ar_coeffs_cr_plus_128, g.crCoeff, sizeof(g.crCoeff));
        grain.cb_mult = g.cbMult;
        grain.cb_luma_mult = g.cbLumaMult;
        grain.cb_offset = static_cast<std::uint16_t>(g.cbOffset);
        grain.cr_mult = g.crMult;
        grain.cr_luma_mult = g.crLumaMult;
        grain.cr_offset = static_cast<std::uint16_t>(g.crOffset);
    }

    void describe(const DxvaAv1Picture &p, const Av1AccessUnit &unit, std::uint8_t refresh, bool apply)
    {
        const bool intra = !(p.format & 1u);
        const bool switchFrame = (p.format & 3u) == 3;
        auto &flags = picture.flags;
        flags.error_resilient_mode = unit.randomAccess || switchFrame;
        flags.disable_cdf_update = av1::tool(p, av1::disableCdf);
        flags.use_superres = av1::tool(p, av1::superres);
        flags.allow_screen_content_tools = av1::tool(p, av1::screenContent);
        flags.is_filter_switchable = p.interpolation == 4;
        flags.force_integer_mv = intra || av1::tool(p, av1::integerMotion);
        flags.frame_size_override_flag = switchFrame || p.width != p.maxWidth || p.height != p.maxHeight;
        flags.allow_intrabc = av1::tool(p, av1::intraBc);
        flags.allow_high_precision_mv = av1::tool(p, av1::highPrecision);
        flags.is_motion_mode_switchable = av1::tool(p, av1::switchableMotion);
        flags.use_ref_frame_mvs = av1::tool(p, av1::useReferenceMvs);
        flags.disable_frame_end_update_cdf = flags.disable_cdf_update || av1::tool(p, av1::disableEndCdf);
        flags.allow_warped_motion = av1::tool(p, av1::warped);
        flags.reduced_tx_set = av1::tool(p, av1::reducedTx);
        flags.reference_select = av1::tool(p, av1::referenceMode);
        flags.skip_mode_present = av1::tool(p, av1::skipMode);
        flags.apply_grain = apply;
        picture.frame_type = unit.randomAccess ? STD_VIDEO_AV1_FRAME_TYPE_KEY :
            intra ? STD_VIDEO_AV1_FRAME_TYPE_INTRA_ONLY : STD_VIDEO_AV1_FRAME_TYPE_INTER;
        picture.OrderHint = unit.reference.orderHint;
        picture.primary_ref_frame = intra || switchFrame ? 7 : p.primaryReference;
        picture.refresh_frame_flags = refresh;
        picture.interpolation_filter = static_cast<StdVideoAV1InterpolationFilter>(p.interpolation);
        picture.TxMode = static_cast<StdVideoAV1TxMode>((p.coding >> 22) & 3);
        std::copy_n(unit.skipFrames, 2, picture.SkipModeFrame);
        if (flags.use_superres) picture.coded_denom = p.superresDenominator - 9;
        motion.gm_params[0][2] = motion.gm_params[0][5] = 65536;
        for (UINT i = 0; i < 7; ++i) {
            motion.GmType[i + 1] = intra ? 0 : (p.motion[i].flags >> 1) & 3;
            std::copy_n(unit.reference.motion[i].begin(), 6, motion.gm_params[i + 1]);
        }
        filters(p, unit.lossless);
        filmGrain(p.grain);
        picture.pTileInfo = &tiles;
        picture.pQuantization = &quantization;
        picture.pSegmentation = &segmentation;
        picture.pLoopFilter = &loop;
        picture.pCDEF = &cdef;
        picture.pLoopRestoration = &restoration;
        picture.pGlobalMotion = &motion;
        picture.pFilmGrain = &grain;
    }
};

HRESULT VideoCodec::decodeAv1(VkCommandBuffer commands, const VideoFrame &frame)
{
    const auto &cmd = *frame.av1;
    const auto &p = cmd.picture;
    if (!validDxvaAv1Picture(description, p) || !cmd.output || p.contextUpdateTile >= cmd.tileCount ||
        p.width < caps.minCodedExtent.width || p.height < caps.minCodedExtent.height ||
        p.width > extent.width || p.height > extent.height) return E_INVALIDARG;
    const bool key = (p.format & 7u) == 4;
    const bool inter = (p.format & 1u) != 0;
    if (!av1Decoder) av1Decoder = std::make_shared<Av1Decoder>();
    auto &state = *av1Decoder;
    bool reset = key || state.configuration.empty();
    if (reset && inter) return E_INVALIDARG;
    state.picture = {};
    state.decode = {VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_PICTURE_INFO_KHR, nullptr, &state.picture};
    std::fill_n(state.decode.referenceNameSlotIndices, 7, -1);
    std::array<Av1ReferenceState, 8> logical{};
    std::array<std::uint8_t, 7> names{};
    std::array<int, 8> physical{};
    physical.fill(-1);
    std::array<bool, 9> retained{}, bound{};
    UINT target = UINT_MAX;
    for (UINT i = 0; i < state.active.size(); ++i) {
        const auto &surface = state.active[i].surface;
        if (surface.texture && !reset) {
            for (UINT j = 0; j < logical.size(); ++j) {
                const auto &ref = cmd.references[j];
                if (surface.texture == ref.texture && surface.slice == ref.slice) {
                    retained[i] = true;
                    logical[j] = state.active[i];
                    physical[j] = int(i);
                }
            }
        }
        if (surface.texture == cmd.output && surface.slice == cmd.outputSlice) {
            if (retained[i]) return E_INVALIDARG;
            target = i;
        } else if (!retained[i] && target == UINT_MAX) target = i;
    }
    if (target == UINT_MAX) return E_INVALIDARG;
    UINT count = 0;
    unsigned used = 0;
    if (inter) {
        for (UINT i = 0; i < names.size(); ++i) {
            const auto index = p.motion[i].index;
            if (index >= physical.size() || physical[index] < 0) return E_INVALIDARG;
            names[i] = index;
            used |= 1u << index;
            const auto slot = physical[index];
            state.decode.referenceNameSlotIndices[i] = slot;
            state.picture.OrderHints[i + 1] = logical[index].orderHint;
            if (!bound[slot]) {
                state.bindings[count++] = {VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR,
                    &state.metadata[slot], slot, &dpb[slot]};
                bound[slot] = true;
            }
        }
    }
    const auto refresh = static_cast<std::uint8_t>(key ? 255u : (~used & (used + 1)));
    Av1AccessUnit unit;
    if (!buildDxvaAv1AccessUnit(description, p, frame.slices, cmd.tileCount, frame.data, cmd.bytes,
            logical, names, refresh, applyGrain, unit, mapped, capacity)) return E_INVALIDARG;
    if (state.configuration != unit.configuration) {
        if (inter) return DXGI_ERROR_UNSUPPORTED;
        state.configure(p, unit);
        const VkVideoDecodeAV1SessionParametersCreateInfoKHR info{
            VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_SESSION_PARAMETERS_CREATE_INFO_KHR, nullptr, &state.sequence};
        const auto hr = setDecodeParameters(&info);
        if (FAILED(hr)) return hr;
        state.configuration = std::move(unit.configuration);
        reset = true;
    }
    state.describe(p, unit, refresh, applyGrain);
    const auto written = state.layout(cmd, frame.slices, unit);
    auto &reference = state.saved[target];
    reference = {};
    reference.flags.disable_frame_end_update_cdf = state.picture.flags.disable_frame_end_update_cdf;
    reference.flags.segmentation_enabled = state.picture.flags.segmentation_enabled;
    reference.frame_type = static_cast<std::uint8_t>(state.picture.frame_type);
    reference.RefFrameSignBias = unit.signBias;
    reference.OrderHint = state.picture.OrderHint;
    std::copy_n(state.picture.OrderHints, 8, reference.SavedOrderHints);
    state.metadata[target] = {VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_DPB_SLOT_INFO_KHR, nullptr, &reference};
    dpb[target].codedExtent = {p.width, p.height};
    const auto hr = recordDecode(commands, &state.decode, written, reset, target, &state.metadata[target],
                                 count, state.bindings.data());
    if (SUCCEEDED(hr)) {
        if (reset) state.active = {};
        unit.reference.surface = {cmd.output, cmd.outputSlice, 0};
        state.active[target] = unit.reference;
    }
    return hr;
}

}
