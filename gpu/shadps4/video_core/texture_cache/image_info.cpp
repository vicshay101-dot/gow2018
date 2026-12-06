// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include "common/assert.h"
#include "common/logging/log.h"
#include "core/libraries/kernel/process.h"
#include "core/libraries/videoout/buffer.h"
#include "shader_recompiler/resource.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/texture_cache/host_compatibility.h"
#include "video_core/texture_cache/image_info.h"
#include "video_core/texture_cache/tile.h"

namespace VideoCore {

using namespace Vulkan;
using Libraries::VideoOut::TilingMode;
using VideoOutFormat = Libraries::VideoOut::PixelFormat;

namespace {
u64 GuestImageBytes(const Extent3D& size, u32 layers, u32 pitch, u32 num_bits, bool is_block,
                    bool preserve_tiled_pitch) {
    const u64 width = preserve_tiled_pitch ? std::max(size.width, pitch) : size.width;
    if (is_block) {
        // gow3: BC1-BC7 store num_bits per 4x4 texel block, not per texel. Counting texels made a
        // real BC7 4096x4096 surface (16 MiB) look like 320 MiB, so ClampGuestImageSize shrank it
        // to 2048x4096 with half the pitch (stair-stepped water, bright rectangle under the
        // boat). Count blocks instead; formats that are not block-coded keep the texel estimate.
        const u64 blocks = ((width + 3) / 4) * ((size.height + 3) / 4) * size.depth * layers;
        const u64 bytes = blocks * std::max(num_bits, 1u) / 8;
        return bytes + bytes / 4;
    }
    const u64 texels = width * size.height * size.depth * layers;
    const u64 bytes = texels * std::max(num_bits, 1u) / 8;
    return bytes + bytes / 4; // rough mip-chain overhead
}
} // namespace

void ClampGuestImageSize(Extent3D& size, u32& layers, u32& pitch, u32 num_bits, bool is_volume,
                         bool is_block) {
    static const bool preserve_tiled_pitch = [] {
        const char* env = std::getenv("GOW3_PRESERVE_TILED_PITCH");
        return !env || env[0] != '0';
    }();

    const Extent3D original = size;
    const u32 original_layers = layers;
    const u32 original_pitch = pitch;

    const bool corrupt_layers = original_layers > MaxGuestImageLayers;
    const bool corrupt_pitch =
        preserve_tiled_pitch &&
        original_pitch > std::max(original.width * 2, original.width + 256u);
    // gow3: a descriptor that already carries an impossible layer count or row pitch is garbage;
    // keep the conservative per-texel estimate for it so it is still clamped exactly as before.
    // Only a plausible block-coded surface gets the 4x4 block accounting above.
    const bool count_blocks = is_block && !corrupt_layers && !corrupt_pitch;

    size.width = std::clamp(size.width, 1u, MaxGuestImageWidth);
    size.height = std::clamp(size.height, 1u, MaxGuestImageHeight);
    if (is_volume) {
        size.depth = std::clamp(size.depth, 1u, MaxGuestImageDepth);
    }
    layers = (corrupt_layers && corrupt_pitch) ? 1u : std::clamp(layers, 1u, MaxGuestImageLayers);
    pitch = std::clamp(pitch, 1u, MaxGuestImageWidth);
    if (preserve_tiled_pitch && pitch > std::max(size.width * 2, size.width + 256u)) {
        // Reject corrupt pitches (e.g. width 640 with pitch 10494), while preserving legitimate
        // tiled row alignments (e.g. 640->768, 320->384, 80->128).
        pitch = size.width;
    }

    const u64 multi_layer_cap = corrupt_layers ? (16ULL << 20) : (64ULL << 20);
    while (layers > 1 && GuestImageBytes(size, layers, pitch, num_bits, count_blocks,
                                         preserve_tiled_pitch) > multi_layer_cap) {
        layers = std::max(layers / 2, 1u);
    }

    u32 shrinks = 0;
    while (GuestImageBytes(size, layers, pitch, num_bits, count_blocks, preserve_tiled_pitch) >
               MaxGuestImageBytes &&
           shrinks < 20) {
        if (preserve_tiled_pitch && layers > 32) {
            layers = std::max(layers / 2, 1u);
        } else if (preserve_tiled_pitch && size.depth > 128) {
            size.depth = std::max(size.depth / 2, 1u);
        } else if (size.width > 1 && size.width >= size.height && size.width >= size.depth) {
            size.width = std::max(size.width / 2, 1u);
            if (preserve_tiled_pitch) {
                pitch = std::min(pitch, size.width);
            }
        } else if (size.height > 1 && size.height >= size.depth) {
            size.height = std::max(size.height / 2, 1u);
        } else if (size.depth > 1) {
            size.depth = std::max(size.depth / 2, 1u);
        } else if (layers > 1) {
            layers = std::max(layers / 2, 1u);
        } else {
            break;
        }
        ++shrinks;
    }
    if (!preserve_tiled_pitch) {
        // A smaller width needs a smaller row pitch, otherwise the mip layout still describes the
        // full surface.
        pitch = std::min(pitch, std::max(size.width, 1u));
    } else if (size.width < original.width) {
        // Only clamp pitch down when width itself was shrunk; normal tiled surfaces (e.g. 640x360
        // with pitch 768) legitimately have pitch > size.width, and clamping pitch to width
        // corrupts their row stride.
        pitch = std::min(pitch, std::max(size.width, 1u));
    }

    if (size == original && layers == original_layers && pitch == original_pitch) {
        return;
    }
    static std::atomic<u32> reports{0};
    if (reports.fetch_add(1, std::memory_order_relaxed) < 16) {
        LOG_WARNING(Render_Vulkan,
                    "clamping oversized image {}x{}x{} x{} layers, pitch {} to {}x{}x{} x{} "
                    "layers, pitch {}",
                    original.width, original.height, original.depth, original_layers,
                    original_pitch, size.width, size.height, size.depth, layers, pitch);
    }
}

void ClampGuestImageViewRange(SubresourceRange& range) {
    const u32 base = std::min(range.base.layer, MaxGuestImageLayers - 1);
    const u32 layers = std::clamp(range.extent.layers, 1u, MaxGuestImageLayers - base);
    const u32 levels = std::clamp(range.extent.levels, 1u, MaxGuestImageLevels);

    if (base == range.base.layer && layers == range.extent.layers &&
        levels == range.extent.levels) {
        return;
    }
    static std::atomic<u32> reports{0};
    if (reports.fetch_add(1, std::memory_order_relaxed) < 16) {
        LOG_WARNING(Render_Vulkan,
                    "clamping oversized image view base layer {} x{} layers, {} levels to {} x{} "
                    "layers, {} levels",
                    range.base.layer, range.extent.layers, range.extent.levels, base, layers,
                    levels);
    }
    range.base.layer = base;
    range.extent.layers = layers;
    range.extent.levels = levels;
}

void ClampImageSubresourceRange(SubresourceRange& range, const SubresourceExtent& resources) {
    const u32 max_levels = std::max(resources.levels, 1u);
    const u32 max_layers = std::max(resources.layers, 1u);
    const u32 base_level = std::min(range.base.level, max_levels - 1);
    const u32 base_layer = std::min(range.base.layer, max_layers - 1);
    const u32 levels = std::clamp(range.extent.levels, 1u, max_levels - base_level);
    const u32 layers = std::clamp(range.extent.layers, 1u, max_layers - base_layer);

    if (base_level == range.base.level && base_layer == range.base.layer &&
        levels == range.extent.levels && layers == range.extent.layers) {
        return;
    }

    static std::atomic<u32> reports{0};
    if (reports.fetch_add(1, std::memory_order_relaxed) < 16) {
        LOG_WARNING(Render_Vulkan,
                    "clamping image subresource range mip {}+{}, layer {}+{} to image extent "
                    "{} levels x{} layers",
                    range.base.level, range.extent.levels, range.base.layer, range.extent.layers,
                    resources.levels, resources.layers);
    }
    range.base.level = base_level;
    range.base.layer = base_layer;
    range.extent.levels = levels;
    range.extent.layers = layers;
}

static vk::Format ConvertPixelFormat(const VideoOutFormat format) {
    switch (format) {
    case VideoOutFormat::A8B8G8R8Srgb:
    // Remaining formats are mapped to RGBA for internal consistency and changed to BGRA in the
    // frame image view.
    case VideoOutFormat::A8R8G8B8Srgb:
        return vk::Format::eR8G8B8A8Srgb;
    case VideoOutFormat::A2R10G10B10:
    case VideoOutFormat::A2R10G10B10Srgb:
    case VideoOutFormat::A2R10G10B10Bt2020Pq:
        return vk::Format::eA2B10G10R10UnormPack32;
    default:
        break;
    }
    UNREACHABLE_MSG("Unknown format={}", static_cast<u32>(format));
    return {};
}

ImageInfo::ImageInfo(const Libraries::VideoOut::BufferAttributeGroup& group,
                     VAddr cpu_address) noexcept {
    const auto& attrib = group.attrib;
    props.is_tiled = attrib.tiling_mode == TilingMode::Tile;
    tile_mode =
        props.is_tiled ? AmdGpu::TileMode::Display2DThin : AmdGpu::TileMode::DisplayLinearAligned;
    array_mode = AmdGpu::GetArrayMode(tile_mode);
    pixel_format = ConvertPixelFormat(attrib.pixel_format);
    type = AmdGpu::ImageType::Color2D;
    size.width = attrib.width;
    size.height = attrib.height;
    pitch = attrib.tiling_mode == TilingMode::Linear ? size.width : (size.width + 127) & (~127);
    num_bits = attrib.pixel_format != VideoOutFormat::A16R16G16B16Float ? 32 : 64;
    ASSERT(num_bits == 32);

    guest_address = cpu_address;
    UpdateSize();
}

ImageInfo::ImageInfo(const AmdGpu::ColorBuffer& buffer, AmdGpu::CbDbExtent hint) noexcept {
    props.is_tiled = buffer.IsTiled();
    tile_mode = buffer.GetTileMode();
    array_mode = AmdGpu::GetArrayMode(tile_mode);
    pixel_format = LiverpoolToVK::SurfaceFormat(buffer.GetDataFmt(), buffer.GetNumberFmt());
    num_samples = buffer.NumSamples();
    num_bits = NumBitsPerBlock(buffer.GetDataFmt());
    type = AmdGpu::ImageType::Color2D;
    size.width = hint.Valid() ? hint.width : buffer.Pitch();
    size.height = hint.Valid() ? hint.height : buffer.Height();
    size.depth = 1;
    pitch = buffer.Pitch();
    resources.layers = buffer.NumSlices();
    meta_info.cmask_addr = buffer.info.fast_clear ? buffer.CmaskAddress() : 0;
    meta_info.fmask_addr = buffer.info.compression ? buffer.FmaskAddress() : 0;

    guest_address = buffer.Address();
    ClampGuestImageSize(size, resources.layers, pitch, num_bits, false, false);
    if (props.is_tiled) {
        guest_size = buffer.GetColorSliceSize() * resources.layers;
        mips_layout[0] = MipInfo(guest_size, pitch, std::min(buffer.Height(), size.height), 0);
    } else {
        std::tie(std::ignore, std::ignore, guest_size) =
            ImageSizeLinearAligned(pitch, size.height, num_bits, num_samples);
        guest_size *= resources.layers;
        mips_layout[0] = MipInfo(guest_size, pitch, size.height, 0);
    }
    alt_tile = Libraries::Kernel::sceKernelIsNeoMode() && buffer.info.alt_tile_mode;
}

ImageInfo::ImageInfo(const AmdGpu::DepthBuffer& buffer, u32 num_slices, VAddr htile_address,
                     AmdGpu::CbDbExtent hint, bool write_buffer) noexcept {
    tile_mode = buffer.GetTileMode();
    array_mode = AmdGpu::GetArrayMode(tile_mode);
    pixel_format = LiverpoolToVK::DepthFormat(buffer.z_info.format, buffer.stencil_info.format);
    type = AmdGpu::ImageType::Color2D;
    props.is_tiled = buffer.IsTiled();
    props.is_depth = true;
    props.has_stencil = buffer.stencil_info.format != AmdGpu::DepthBuffer::StencilFormat::Invalid;
    num_samples = buffer.NumSamples();
    num_bits = buffer.NumBits();
    size.width = hint.Valid() ? hint.width : buffer.Pitch();
    size.height = hint.Valid() ? hint.height : buffer.Height();
    size.depth = 1;
    pitch = buffer.Pitch();
    resources.layers = num_slices;
    meta_info.htile_addr = buffer.z_info.tile_surface_enable ? htile_address : 0;
    ClampGuestImageSize(size, resources.layers, pitch, num_bits, false, false);

    stencil_addr = write_buffer ? buffer.StencilWriteAddress() : buffer.StencilAddress();
    stencil_size = pitch * size.height * sizeof(u8);

    guest_address = write_buffer ? buffer.DepthWriteAddress() : buffer.DepthAddress();
    if (props.is_tiled) {
        guest_size = buffer.GetDepthSliceSize() * resources.layers;
        mips_layout[0] = MipInfo(guest_size, pitch, std::min(buffer.Height(), size.height), 0);
    } else {
        std::tie(std::ignore, std::ignore, guest_size) =
            ImageSizeLinearAligned(pitch, size.height, num_bits, num_samples);
        guest_size *= resources.layers;
        mips_layout[0] = MipInfo(guest_size, pitch, size.height, 0);
    }
}

ImageInfo::ImageInfo(const AmdGpu::Image& image, const Shader::ImageResource& desc) noexcept {
    tile_mode = image.GetTileMode();
    array_mode = AmdGpu::GetArrayMode(tile_mode);
    pixel_format = LiverpoolToVK::SurfaceFormat(image.GetDataFmt(), image.GetNumberFmt());
    if (desc.is_depth) {
        pixel_format = LiverpoolToVK::PromoteFormatToDepth(pixel_format);
        props.is_depth = true;
    }
    type = image.GetBaseType();
    props.is_tiled = image.IsTiled();
    props.is_volume = type == AmdGpu::ImageType::Color3D;
    props.is_pow2 = image.pow2pad;
    props.is_block = AmdGpu::IsBlockCoded(image.GetDataFmt());
    size.width = image.width + 1;
    size.height = image.height + 1;
    size.depth = props.is_volume ? image.depth + 1 : 1;
    pitch = image.Pitch();
    resources.levels = image.NumLevels();
    resources.layers = image.NumLayers();
    num_samples = image.NumSamples();
    num_bits = NumBitsPerBlock(image.GetDataFmt());
    bank_swizzle = image.GetBankSwizzle();

    const bool corrupt_layers = resources.layers > MaxGuestImageLayers;
    const bool corrupt_pitch = pitch > std::max(size.width * 2, size.width + 256u);
    const bool corrupt_upper_sharp = corrupt_layers && corrupt_pitch;

    guest_address = image.Address();
    ClampGuestImageSize(size, resources.layers, pitch, num_bits, props.is_volume,
                        props.is_block);
    if (corrupt_upper_sharp) {
        resources.levels = 1u;
    }

    // gow3: a corrupted T# (bindless r128 descriptors can be read as 8 dwords, so words 4-7 may
    // hold unrelated SGPR data) carries an arbitrary mip count. A mip chain is never longer than
    // the extent allows, and mips_layout only has MaxGuestImageLevels entries, so clamp before
    // UpdateSize, the Vulkan image and the view clamps index it.
    u32 max_extent = std::max({size.width, size.height, size.depth});
    if (props.is_pow2) {
        max_extent = std::bit_ceil(max_extent);
    }
    const u32 requested_levels = resources.levels;
    const u32 valid_levels = std::min<u32>(MaxGuestImageLevels, std::bit_width(max_extent));
    if (requested_levels > valid_levels) {
        static std::atomic<u32> level_reports{0};
        if (level_reports.fetch_add(1, std::memory_order_relaxed) < 16) {
            LOG_WARNING(Render_Vulkan, "clamping image mip count {} to {} for {}x{}x{}",
                        requested_levels, valid_levels, size.width, size.height, size.depth);
        }
        resources.levels = valid_levels;
    }
    resources.levels = std::max(resources.levels, 1u);
    props.corrupt_descriptor =
        corrupt_layers || corrupt_pitch || resources.levels < requested_levels;

    alt_tile = Libraries::Kernel::sceKernelIsNeoMode() && image.alt_tile_mode;
    UpdateSize();
}

bool ImageInfo::IsCompatible(const ImageInfo& info) const {
    return (IsVulkanFormatCompatible(pixel_format, info.pixel_format) ||
            IsVulkanFormatCompatible(info.pixel_format, pixel_format)) &&
           num_samples == info.num_samples && num_bits == info.num_bits;
}

void ImageInfo::UpdateSize() {
    guest_size = 0;
    // gow3: mips_layout has exactly MaxGuestImageLevels entries. Every descriptor path clamps
    // earlier; keep the loop bounded here too so a future caller cannot write past the array.
    resources.levels = std::clamp(resources.levels, 1u, MaxGuestImageLevels);
    for (s32 mip = 0; mip < resources.levels; ++mip) {
        u32 mip_w = pitch >> mip;
        u32 mip_h = size.height >> mip;
        if (props.is_block) {
            mip_w = (mip_w + 3) / 4;
            mip_h = (mip_h + 3) / 4;
        }
        mip_w = std::max(mip_w, 1u);
        mip_h = std::max(mip_h, 1u);
        u32 mip_d = std::max(size.depth >> mip, 1u);

        if (props.is_pow2) {
            mip_w = std::bit_ceil(mip_w);
            mip_h = std::bit_ceil(mip_h);
            mip_d = std::bit_ceil(mip_d);
        }

        auto& mip_info = mips_layout[mip];
        if (array_mode == AmdGpu::ArrayMode::ArrayLinearAligned ||
            array_mode == AmdGpu::ArrayMode::ArrayLinearGeneral) {
            if (array_mode == AmdGpu::ArrayMode::ArrayLinearGeneral) {
                static std::atomic<u32> linear_warned{0};
                if (linear_warned.fetch_add(1, std::memory_order_relaxed) < 16) {
                    LOG_WARNING(Render_Vulkan,
                                "UpdateSize: ArrayLinearGeneral fallback to ArrayLinearAligned");
                }
            }
            std::tie(mip_info.pitch, mip_info.height, mip_info.size) =
                ImageSizeLinearAligned(mip_w, mip_h, num_bits, num_samples);
        } else {
            // Every tiled array mode (1D/2D/3D, thin/thick/xthick, PRT or not) groups
            // GetMicroTileThickness() consecutive depth slices per tile; round mip_d up
            // to a full group so it's counted correctly in mip_info.size below.
            const u32 thickness = AmdGpu::GetMicroTileThickness(array_mode);
            mip_d += (-mip_d) & (thickness - 1);
            if (AmdGpu::IsMacroTiled(array_mode) && !props.is_block) {
                std::tie(mip_info.pitch, mip_info.height, mip_info.size) = ImageSizeMacroTiled(
                    mip_w, mip_h, thickness, num_bits, num_samples, tile_mode, mip, alt_tile);
            } else {
                if (AmdGpu::IsMacroTiled(array_mode) && props.is_block) {
                    static std::atomic<u32> block_warned{0};
                    if (block_warned.fetch_add(1, std::memory_order_relaxed) < 16) {
                        LOG_WARNING(Render_Vulkan,
                                    "UpdateSize: block-coded macro-tiled descriptor, using micro-tiled");
                    }
                }
                std::tie(mip_info.pitch, mip_info.height, mip_info.size) =
                    ImageSizeMicroTiled(mip_w, mip_h, thickness, num_bits, num_samples);
            }
        }
        if (props.is_block) {
            mip_info.pitch = std::max(mip_info.pitch * 4, 32u);
            mip_info.height = std::max(mip_info.height * 4, 32u);
        }
        mip_info.size *= mip_d * resources.layers;
        mip_info.offset = guest_size;
        guest_size += mip_info.size;
    }

    if (props.is_block) {
        // gow3: BC formats are billed per 4x4 block; if the mip layout ever stops adding up to
        // the tracked guest size, RefreshImage would upload past (or short of) the surface and
        // whole blocks/mips would land wrong. Diagnostic only, enabled with GOW3_IMG_TRACE=1.
        static const bool trace = [] {
            const char* env = std::getenv("GOW3_IMG_TRACE");
            return env && env[0] == '1';
        }();
        if (trace) {
            u64 layout_total = 0;
            for (u32 mip = 0; mip < resources.levels; ++mip) {
                layout_total += mips_layout[mip].size;
            }
            if (layout_total != guest_size) {
                std::fprintf(stderr,
                             "IMG_TRACE layout mismatch %ux%ux%u layers=%u levels=%u block=%d: "
                             "mips_layout total=%llu guest_size=%u\n",
                             size.width, size.height, size.depth, resources.layers,
                             resources.levels, props.is_block ? 1 : 0,
                             static_cast<unsigned long long>(layout_total), guest_size);
            }
        }
    }
}

s32 ImageInfo::MipOf(const ImageInfo& info) const {
    if (!IsCompatible(info)) {
        return -1;
    }

    if (info.array_mode != array_mode) {
        return -1;
    }

    // Currently we expect only one level to be copied.
    if (resources.levels != 1) {
        return -1;
    }

    const auto info_dim = info.props.is_block ? 2 : 0;
    const auto this_dim = props.is_block ? 2 : 0;

    // Find mip
    auto mip = -1;
    for (auto m = 0; m < info.resources.levels; ++m) {
        const auto& [mip_size, mip_pitch, mip_height, mip_ofs] = info.mips_layout[m];
        const VAddr mip_base = info.guest_address + mip_ofs;
        const VAddr mip_end = mip_base + mip_size;
        const u32 slice_size = mip_size / info.resources.layers;
        if (guest_address >= mip_base && guest_address < mip_end &&
            (guest_address - mip_base) % slice_size == 0 &&
            (pitch >> this_dim) == (mip_pitch >> info_dim)) {
            mip = m;
            break;
        }
    }

    if (mip < 0) {
        return -1;
    }

    // 2D block dimensions of both images should be the same.
    const auto mip_w = std::max(info.size.width >> (mip + info_dim), 1u);
    const auto mip_h = std::max(info.size.height >> (mip + info_dim), 1u);
    const auto this_w = std::max(size.width >> this_dim, 1u);
    const auto this_h = std::max(size.height >> this_dim, 1u);
    if ((this_w != mip_w) || (this_h != mip_h)) {
        return -1;
    }

    const auto mip_d = std::max(info.size.depth >> mip, 1u);
    if (info.type == AmdGpu::ImageType::Color3D && type == AmdGpu::ImageType::Color2D) {
        // In case of 2D array to 3D copy, make sure we have proper number of layers.
        if (resources.layers != mip_d) {
            return -1;
        }
    } else {
        if (type != info.type) {
            return -1;
        }
    }

    return mip;
}

s32 ImageInfo::SliceOf(const ImageInfo& info, s32 mip) const {
    if (!IsCompatible(info)) {
        return -1;
    }

    // Array slices should be of the same type.
    if (type != info.type) {
        return -1;
    }

    // 2D block dimensions of both images should be the same.
    const auto info_dim = info.props.is_block ? 2 : 0;
    const auto mip_w = std::max(info.size.width >> (mip + info_dim), 1u);
    const auto mip_h = std::max(info.size.height >> (mip + info_dim), 1u);
    const auto mip_p = std::max(info.mips_layout[mip].pitch >> info_dim, 1u);

    const auto this_dim = props.is_block ? 2 : 0;
    const auto this_w = std::max(size.width >> this_dim, 1u);
    const auto this_h = std::max(size.height >> this_dim, 1u);
    const auto this_p = std::max(pitch >> this_dim, 1u);
    if ((this_w != mip_w) || (this_h != mip_h) || (this_p != mip_p)) {
        return -1;
    }

    // Check for size alignment.
    const u32 slice_size = info.mips_layout[mip].size / info.resources.layers;
    if (guest_size % slice_size != 0) {
        return -1;
    }

    // Ensure that address is aligned too.
    const auto addr_diff = guest_address - (info.guest_address + info.mips_layout[mip].offset);
    if ((addr_diff % guest_size) != 0) {
        return -1;
    }

    return addr_diff / guest_size;
}

} // namespace VideoCore
