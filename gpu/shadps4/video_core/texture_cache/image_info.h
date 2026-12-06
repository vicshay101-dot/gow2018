// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/types.h"
#include "video_core/amdgpu/cb_db_extent.h"
#include "video_core/amdgpu/tiling.h"
#include "video_core/renderer_vulkan/vk_common.h"
#include "video_core/texture_cache/types.h"

namespace AmdGpu {
struct ColorBuffer;
struct DepthBuffer;
struct Image;
enum class ImageType : u64;
} // namespace AmdGpu

namespace Libraries::VideoOut {
struct BufferAttributeGroup;
}

namespace Shader {
struct ImageResource;
}

namespace VideoCore {

// gow3: guest descriptors (T# entries, CB/DB extent hints, PM4 payloads) can hold garbage that
// describes an image no phone can allocate: 16k x 16k surfaces, thousands of array layers,
// 8192-slice volumes. Creating one used to end the run with ErrorOutOfDeviceMemory on the GPU
// thread. Legit GOW3 textures are far below these bounds, so oversized descriptors are clamped
// (and logged), and the draw continues with a smaller, wrong-looking image. Image views clamp
// their layer/level range the same way so the pair stays valid.
inline constexpr u32 MaxGuestImageWidth = 16384;
inline constexpr u32 MaxGuestImageHeight = 16384;
inline constexpr u32 MaxGuestImageDepth = 2048;
inline constexpr u32 MaxGuestImageLayers = 1024;
inline constexpr u32 MaxGuestImageLevels = 16;
inline constexpr u64 MaxGuestImageBytes = u64{256} << 20;

void ClampGuestImageSize(Extent3D& size, u32& layers, u32& pitch, u32 num_bits, bool is_volume,
                         bool is_block);
void ClampGuestImageViewRange(SubresourceRange& range);
void ClampImageSubresourceRange(SubresourceRange& range, const SubresourceExtent& resources);

struct ImageProperties {
    u32 is_volume : 1;
    u32 is_tiled : 1;
    u32 is_pow2 : 1;
    u32 is_block : 1;
    u32 is_depth : 1;
    u32 has_stencil : 1;
    // gow3: the guest descriptor was nonsense (impossible layer count, row pitch far beyond the
    // width, or more mips than the extent allows) and had to be clamped. FindImage uses this to
    // keep a live render target instead of creating a new black image for that draw.
    u32 corrupt_descriptor : 1;
};

struct ImageInfo {
    ImageInfo() = default;
    ImageInfo(const Libraries::VideoOut::BufferAttributeGroup& group, VAddr cpu_address) noexcept;
    ImageInfo(const AmdGpu::ColorBuffer& buffer, AmdGpu::CbDbExtent hint) noexcept;
    ImageInfo(const AmdGpu::DepthBuffer& buffer, u32 num_slices, VAddr htile_address,
              AmdGpu::CbDbExtent hint, bool write_buffer = false) noexcept;
    ImageInfo(const AmdGpu::Image& image, const Shader::ImageResource& desc) noexcept;

    bool IsTiled() const {
        return tile_mode != AmdGpu::TileMode::DisplayLinearAligned;
    }

    Extent2D BlockDim() const {
        const auto dim = props.is_block ? 2 : 0;
        return Extent2D{pitch >> dim, size.height >> dim};
    }

    s32 MipOf(const ImageInfo& info) const;
    s32 SliceOf(const ImageInfo& info, s32 mip) const;

    bool IsCompatible(const ImageInfo& info) const;
    void UpdateSize();

    struct {
        VAddr cmask_addr;
        VAddr fmask_addr;
        VAddr htile_addr;
        s32 htile_clear_mask = -1;
    } meta_info{};

    ImageProperties props{};
    vk::Format pixel_format = vk::Format::eUndefined;
    AmdGpu::ImageType type;
    SubresourceExtent resources;
    Extent3D size{1, 1, 1};
    u32 num_bits{};
    u32 num_samples = 1;
    u32 pitch{};
    AmdGpu::TileMode tile_mode = AmdGpu::TileMode::DisplayLinearAligned;
    AmdGpu::ArrayMode array_mode = AmdGpu::ArrayMode::ArrayLinearAligned;
    struct MipInfo {
        u32 size;
        u32 pitch;
        u32 height;
        u32 offset;
    };
    std::array<MipInfo, 16> mips_layout;
    VAddr guest_address{};
    u32 guest_size{};
    u8 bank_swizzle{};
    bool alt_tile{};

    VAddr stencil_addr{};
    u32 stencil_size{};
};

} // namespace VideoCore
