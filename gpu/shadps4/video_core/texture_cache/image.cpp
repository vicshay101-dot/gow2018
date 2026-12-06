// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <atomic>
#include <cstdio>
#include "gow3_toggles.h"
#include <ranges>
#include "common/assert.h"
#include "common/logging/log.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/blit_helper.h"
#include "video_core/texture_cache/image.h"

#include <vk_mem_alloc.h>

/* gow3: GPU memory by kind, read by the loader's heartbeat (see gow3gpu_stat). */
extern "C" unsigned long long gow3_stat_image_bytes;

namespace VideoCore {

using namespace Vulkan;

Common::IncrementalIdProvider<u64> Image::global_image_uid{};

static vk::ImageUsageFlags ImageUsageFlags(const Vulkan::Instance& instance,
                                           const ImageInfo& info) {
    vk::ImageUsageFlags usage = vk::ImageUsageFlagBits::eTransferSrc |
                                vk::ImageUsageFlagBits::eTransferDst |
                                vk::ImageUsageFlagBits::eSampled;
    if (!info.props.is_block) {
        if (info.props.is_depth) {
            usage |= vk::ImageUsageFlagBits::eDepthStencilAttachment;
        } else {
            usage |= vk::ImageUsageFlagBits::eColorAttachment;
            if (instance.IsAttachmentFeedbackLoopLayoutSupported()) {
                usage |= vk::ImageUsageFlagBits::eAttachmentFeedbackLoopEXT;
            }
            // Always create images with storage flag to avoid needing re-creation in case of e.g
            // compute clears. This sacrifices a bit of performance but is less work. ExtendedUsage
            // flag is also used. The exception is multisample images when storage is not supported
            // (shaderStorageImageMultisample): with ExtendedUsage a driver that cannot store to a
            // multisample image may return only one supported sample, losing the MSAA render.
            if (info.num_samples == 1 || instance.IsMultisampleStorageImageSupported())
                usage |= vk::ImageUsageFlagBits::eStorage;
        }
    } else {
        // Similarly to above, we specify storage usage. This is typically not supported by
        // compressed formats, but may be used for uncompressed views. In order to satisfy this,
        // we will also specify the extended usage bit.
        usage |= vk::ImageUsageFlagBits::eStorage;
    }

    return usage;
}

static vk::ImageType ConvertImageType(AmdGpu::ImageType type) noexcept {
    switch (type) {
    case AmdGpu::ImageType::Color1D:
    case AmdGpu::ImageType::Color1DArray:
        return vk::ImageType::e1D;
    case AmdGpu::ImageType::Color2D:
    case AmdGpu::ImageType::Color2DMsaa:
    case AmdGpu::ImageType::Color2DMsaaArray:
    case AmdGpu::ImageType::Color2DArray:
    case AmdGpu::ImageType::Cube:
        return vk::ImageType::e2D;
    case AmdGpu::ImageType::Color3D:
        return vk::ImageType::e3D;
    default: {
        static std::atomic<u32> warned{0};
        if (warned.fetch_add(1, std::memory_order_relaxed) < 16) {
            LOG_WARNING(Render_Vulkan, "ConvertImageType: unknown image type {}, using 2D",
                        static_cast<u32>(type));
        }
        return vk::ImageType::e2D;
    }
    }
}

static vk::FormatFeatureFlags2 FormatFeatureFlags(const vk::ImageUsageFlags usage_flags) {
    vk::FormatFeatureFlags2 feature_flags{};
    if (usage_flags & vk::ImageUsageFlagBits::eTransferSrc) {
        feature_flags |= vk::FormatFeatureFlagBits2::eTransferSrc;
    }
    if (usage_flags & vk::ImageUsageFlagBits::eTransferDst) {
        feature_flags |= vk::FormatFeatureFlagBits2::eTransferDst;
    }
    if (usage_flags & vk::ImageUsageFlagBits::eSampled) {
        feature_flags |= vk::FormatFeatureFlagBits2::eSampledImage;
    }
    if (usage_flags & vk::ImageUsageFlagBits::eColorAttachment) {
        feature_flags |= vk::FormatFeatureFlagBits2::eColorAttachment;
    }
    if (usage_flags & vk::ImageUsageFlagBits::eDepthStencilAttachment) {
        feature_flags |= vk::FormatFeatureFlagBits2::eDepthStencilAttachment;
    }
    // Note: StorageImage is intentionally ignored for now since it is always set, and can mess up
    // compatibility checks.
    return feature_flags;
}

UniqueImage::~UniqueImage() {
    if (image) {
        vmaDestroyImage(allocator, image, allocation);
        __atomic_sub_fetch(&gow3_stat_image_bytes, size_bytes, __ATOMIC_RELAXED);
    }
}

void UniqueImage::Destroy() {
    if (image) {
        vmaDestroyImage(allocator, image, allocation);
        __atomic_sub_fetch(&gow3_stat_image_bytes, size_bytes, __ATOMIC_RELAXED);
        image = vk::Image{};
        allocation = {};
        size_bytes = 0;
    }
}

void UniqueImage::Create(const vk::ImageCreateInfo& image_ci) {
    this->image_ci = image_ci;
    ASSERT(!image);
    const VmaAllocationCreateInfo alloc_ci = {
        .flags = VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT,
        .usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
        .requiredFlags = 0,
        .preferredFlags = 0,
        .pool = VK_NULL_HANDLE,
        .pUserData = nullptr,
    };

    const VkImageCreateInfo image_ci_unsafe = static_cast<VkImageCreateInfo>(image_ci);
    VkImage unsafe_image{};
    VmaAllocationInfo alloc_info{};
    VkResult result = vmaCreateImage(allocator, &image_ci_unsafe, &alloc_ci, &unsafe_image,
                                     &allocation, &alloc_info);
    if (result == VK_ERROR_OUT_OF_DEVICE_MEMORY || result == VK_ERROR_OUT_OF_HOST_MEMORY) {
        // The VMA budget is advisory: the device can still have room while the budget is spent
        // (the device heap is shared with system memory on Adreno). Retry without the budget bit.
        VmaAllocationCreateInfo retry_ci = alloc_ci;
        retry_ci.flags = 0;
        VkImage retry_image{};
        VmaAllocationInfo retry_info{};
        result = vmaCreateImage(allocator, &image_ci_unsafe, &retry_ci, &retry_image,
                                &allocation, &retry_info);
        if (result == VK_ERROR_OUT_OF_DEVICE_MEMORY || result == VK_ERROR_OUT_OF_HOST_MEMORY) {
            retry_ci.usage = VMA_MEMORY_USAGE_AUTO;
            result = vmaCreateImage(allocator, &image_ci_unsafe, &retry_ci, &retry_image,
                                    &allocation, &retry_info);
        }
        if (result == VK_SUCCESS) {
            LOG_WARNING(Render_Vulkan, "Image {}x{} allocated over the reported memory budget",
                        image_ci.extent.width, image_ci.extent.height);
            unsafe_image = retry_image;
            alloc_info = retry_info;
        }
    }
    if (result != VK_SUCCESS) {
        // Log what was requested and per-heap usage/budget so the next run shows whether memory
        // is really exhausted or the descriptor asked for an impossible image.
        LOG_ERROR(Render_Vulkan,
                  "Failed image {}x{}x{} {} with {} mips, {} layers, {} samples",
                  image_ci.extent.width, image_ci.extent.height, image_ci.extent.depth,
                  vk::to_string(image_ci.format), image_ci.mipLevels, image_ci.arrayLayers,
                  vk::to_string(image_ci.samples));
        VmaBudget budgets[VK_MAX_MEMORY_HEAPS]{};
        vmaGetHeapBudgets(allocator, budgets);
        for (uint32_t heap = 0; heap < VK_MAX_MEMORY_HEAPS; ++heap) {
            if (budgets[heap].budget == 0 && budgets[heap].usage == 0 &&
                budgets[heap].statistics.allocationBytes == 0) {
                continue;
            }
            LOG_ERROR(Render_Vulkan,
                      "Heap {}: usage {} MiB, budget {} MiB, allocated {} MiB, blocks {} MiB",
                      heap, budgets[heap].usage >> 20, budgets[heap].budget >> 20,
                      budgets[heap].statistics.allocationBytes >> 20,
                      budgets[heap].statistics.blockBytes >> 20);
        }
    }
    ASSERT_MSG(result == VK_SUCCESS, "Failed allocating image with error {}",
               vk::to_string(vk::Result{result}));
    image = vk::Image{unsafe_image};
    size_bytes = alloc_info.size;
    __atomic_add_fetch(&gow3_stat_image_bytes, size_bytes, __ATOMIC_RELAXED);
}

Image::Image(const Vulkan::Instance& instance, Vulkan::Runtime& runtime_,
             Common::SlotVector<ImageView>& slot_image_views_, std::mutex& image_views_mutex_,
             const ImageInfo& info_)
    : guest_begin{info_.guest_address}, guest_end{info_.guest_address + info_.guest_size},
      info{info_}, runtime{&runtime_}, slot_image_views{&slot_image_views_},
      image_views_mutex{&image_views_mutex_} {
    Gow3Stats::Timer timer{Gow3Stats::t_image_create};
    if (info.pixel_format == vk::Format::eUndefined) {
        return;
    }

    image_uid = global_image_uid.Next();
    mip_hashes.resize(info.resources.levels);
    vk::ImageCreateFlags flags{vk::ImageCreateFlagBits::eMutableFormat |
                               vk::ImageCreateFlagBits::eExtendedUsage};
    if (info.props.is_volume) {
        flags |= vk::ImageCreateFlagBits::e2DArrayCompatible;
        if (instance.Is2dViewOf3dSupported()) {
            flags |= vk::ImageCreateFlagBits::e2DViewCompatibleEXT;
        }
    }
    if (info.props.is_block && instance.IsBlockTexelViewSupported()) {
        flags |= vk::ImageCreateFlagBits::eBlockTexelViewCompatible;
    }

    usage_flags = ImageUsageFlags(instance, info);
    format_features = FormatFeatureFlags(usage_flags);
    if (info.props.is_depth) {
        aspect_mask = vk::ImageAspectFlagBits::eDepth;
        if (info.props.has_stencil) {
            aspect_mask |= vk::ImageAspectFlagBits::eStencil;
        }
    }

    constexpr auto tiling = vk::ImageTiling::eOptimal;
    const auto supported_format = instance.GetSupportedFormat(info.pixel_format, format_features);
    vk::PhysicalDeviceImageFormatInfo2 format_info{
        .format = supported_format,
        .type = ConvertImageType(info.type),
        .tiling = tiling,
        .usage = usage_flags,
        .flags = flags,
    };
    auto image_format_properties =
        instance.GetPhysicalDevice().getImageFormatProperties2(format_info);
    // gow3: storage usage is speculative (see ImageUsageFlags). Drivers that refuse it for a
    // format (AMD's Windows driver for BC6H) get the image without it: creating the unsupported
    // combination anyway loses the device a few frames later.
    if (image_format_properties.result == vk::Result::eErrorFormatNotSupported &&
        (usage_flags & vk::ImageUsageFlagBits::eStorage)) {
        format_info.usage = usage_flags & ~vk::ImageUsageFlagBits::eStorage;
        image_format_properties = instance.GetPhysicalDevice().getImageFormatProperties2(format_info);
        if (image_format_properties.result == vk::Result::eSuccess) {
            usage_flags = format_info.usage;
            format_features = FormatFeatureFlags(usage_flags);
        } else {
            format_info.usage = usage_flags;
        }
    }
    if (image_format_properties.result == vk::Result::eErrorFormatNotSupported) {
        LOG_ERROR(Render_Vulkan, "image format {} type {} is not supported (flags {}, usage {})",
                  vk::to_string(supported_format), vk::to_string(format_info.type),
                  vk::to_string(format_info.flags), vk::to_string(format_info.usage));
    }
    supported_samples = image_format_properties.result == vk::Result::eSuccess
                            ? image_format_properties.value.imageFormatProperties.sampleCounts
                            : vk::SampleCountFlagBits::e1;

    const vk::ImageCreateInfo image_ci = {
        .flags = flags,
        .imageType = ConvertImageType(info.type),
        .format = supported_format,
        .extent{
            .width = info.size.width,
            .height = info.size.height,
            .depth = info.size.depth,
        },
        .mipLevels = static_cast<u32>(info.resources.levels),
        .arrayLayers = static_cast<u32>(info.resources.layers),
        .samples = LiverpoolToVK::NumSamples(info.num_samples, supported_samples),
        .tiling = tiling,
        .usage = usage_flags,
        .initialLayout = vk::ImageLayout::eUndefined,
    };

    backing = &backing_images.emplace_back();
    backing->num_samples = info.num_samples;
    backing->image = UniqueImage{instance.GetDevice(), instance.GetAllocator()};
    backing->image.Create(image_ci);

    Vulkan::SetObjectName(instance.GetDevice(), GetImage(),
                          "Image {}x{}x{} {} {} {:#x}:{:#x} L:{} M:{} S:{}", info.size.width,
                          info.size.height, info.size.depth, AmdGpu::NameOf(info.tile_mode),
                          vk::to_string(info.pixel_format), info.guest_address, info.guest_size,
                          info.resources.layers, info.resources.levels, info.num_samples);
}

Image::~Image() {
    *reinterpret_cast<volatile u32*>(&alive_magic) = 0xDEADDEADu;
}

ImageView& Image::FindView(const ImageViewInfo& view_info, bool ensure_guest_samples,
                           ImageViewId* out_view_id) {
    auto bounded_view_info = view_info;
    ClampImageSubresourceRange(bounded_view_info.range, info.resources);
    if (ensure_guest_samples && backing->num_samples > 1 != info.num_samples > 1) {
        // Outside the lock: the image access hook stops a running texture bind helper.
        runtime->SetBackingSamples(this, info.num_samples);
    }
    std::scoped_lock lock{*image_views_mutex};
    return FindViewLocked(bounded_view_info, out_view_id);
}

ImageView& Image::FindViewLocked(const ImageViewInfo& view_info, ImageViewId* out_view_id) {
    // caller must hold *image_views_mutex; does not take the lock itself.
    auto bounded_view_info = view_info;
    ClampImageSubresourceRange(bounded_view_info.range, info.resources);
    const auto& view_infos = backing->image_view_infos;
    // gow3: sanity/dump para detectar corrupção de heap adjacente ao small_vector.
    static std::atomic<u32> heap_dump_count{0};
    if (!view_infos.empty() && static_cast<u64>(view_infos[0].type) > 15 &&
        heap_dump_count.fetch_add(1, std::memory_order_relaxed) < 8) {
        const u64* base = reinterpret_cast<const u64*>(view_infos.data());
        std::fprintf(stderr,
            "GOW3_HEAP_DUMP this=%p image_uid=%llu guest_address=%#llx size=%ux%ux%u "
            "levels=%u layers=%u pixel_format=%u flags=%u alive_magic=%#x backing=%p "
            "backing_images.size()=%zu view_infos.data()=%p view_infos.size()=%zu "
            "view_infos.capacity()=%zu\n",
            static_cast<const void*>(this), (unsigned long long)image_uid,
            (unsigned long long)info.guest_address, info.size.width, info.size.height,
            info.size.depth, info.resources.levels, info.resources.layers,
            static_cast<u32>(info.pixel_format), static_cast<u32>(flags), alive_magic,
            static_cast<const void*>(backing), backing_images.size(),
            (const void*)view_infos.data(), view_infos.size(),
            view_infos.capacity());
        std::fprintf(stderr, "GOW3_HEAP_DUMP before:");
        if (base != nullptr) {
            for (int i = -16; i < 0; ++i) {
                std::fprintf(stderr, " %#llx", (unsigned long long)base[i]);
            }
        }
        std::fprintf(stderr, "\n");
        std::fprintf(stderr, "GOW3_HEAP_DUMP at:");
        if (base != nullptr) {
            for (int i = 0; i < 8; ++i) {
                std::fprintf(stderr, " %#llx", (unsigned long long)base[i]);
            }
        }
        std::fprintf(stderr, "\n");
        std::fflush(stderr);
    }
    if (backing->last_view < view_infos.size() &&
        view_infos[backing->last_view] == bounded_view_info) {
        const auto view_id = backing->image_view_ids[backing->last_view];
        if (out_view_id) {
            *out_view_id = view_id;
        }
        return (*slot_image_views)[view_id];
    }
    const auto it = std::ranges::find(view_infos, bounded_view_info);
    if (it != view_infos.end()) {
        backing->last_view = static_cast<u32>(std::distance(view_infos.begin(), it));
        const auto view_id = backing->image_view_ids[backing->last_view];
        if (out_view_id) {
            *out_view_id = view_id;
        }
        return (*slot_image_views)[view_id];
    }
    const auto view_id =
        slot_image_views->insert(runtime->GetInstance(), bounded_view_info, *this);
    backing->image_view_infos.emplace_back(bounded_view_info);
    backing->image_view_ids.emplace_back(view_id);
    if (out_view_id) {
        *out_view_id = view_id;
    }
    return (*slot_image_views)[view_id];
}

void Image::GetBarriers(Barriers& barriers, vk::ImageLayout dst_layout, vk::AccessFlags2 dst_mask,
                        vk::PipelineStageFlags2 dst_stage,
                        std::optional<SubresourceRange> subres_range) {
    if (subres_range) {
        ClampImageSubresourceRange(*subres_range, info.resources);
    }
    // gow3: protege backing->state e backing->subresource_states contra escrita concorrente
    // da thread de flip (vk_presenter.cpp::Present -> Transit) e de DrawRec.
    std::scoped_lock lock{*image_views_mutex};
    auto& last_state = backing->state;
    auto& subresource_states = backing->subresource_states;

    const bool needs_partial_transition =
        subres_range &&
        (subres_range->base != SubresourceBase{} || subres_range->extent != info.resources);
    const bool partially_transited = !subresource_states.empty();

    if (needs_partial_transition || partially_transited) {
        if (!partially_transited) {
            subresource_states.resize(info.resources.levels * info.resources.layers);
            std::fill(subresource_states.begin(), subresource_states.end(), last_state);
        }

        // In case of partial transition, we need to change the specified subresources only.
        // Otherwise all subresources need to be set to the same state so we can use a full
        // resource transition for the next time.
        const auto mips =
            needs_partial_transition
                ? std::ranges::views::iota(subres_range->base.level,
                                           subres_range->base.level + subres_range->extent.levels)
                : std::views::iota(0u, info.resources.levels);
        const auto layers =
            needs_partial_transition
                ? std::ranges::views::iota(subres_range->base.layer,
                                           subres_range->base.layer + subres_range->extent.layers)
                : std::views::iota(0u, info.resources.layers);

        for (u32 mip : mips) {
            for (u32 layer : layers) {
                // NOTE: these loops may produce a lot of small barriers.
                // If this becomes a problem, we can optimize it by merging adjacent barriers.
                const auto subres_idx = mip * info.resources.layers + layer;
                // gow3: bound-check real em runtime (ASSERT desabilitado em release);
                // subresource_states pode ter sido esvaziado/resizeado por outra thread.
                if (subres_idx >= subresource_states.size()) {
                    static std::atomic<u32> subres_bad_count{0};
                    if (subres_bad_count.fetch_add(1, std::memory_order_relaxed) < 16) {
                        std::fprintf(stderr,
                            "GOW3_SUBRES_OOR mip=%u layer=%u subres_idx=%u "
                            "levels=%u layers=%u subres_states.size()=%zu\n",
                            mip, layer, subres_idx,
                            info.resources.levels, info.resources.layers,
                            subresource_states.size());
                        std::fflush(stderr);
                    }
                    continue;
                }
                auto& state = subresource_states[subres_idx];

                constexpr auto write_flags = vk::AccessFlagBits2::eTransferWrite |
                                             vk::AccessFlagBits2::eShaderWrite |
                                             vk::AccessFlagBits2::eMemoryWrite;
                const bool is_write = static_cast<bool>(state.access_mask & write_flags);
                if (state.layout != dst_layout || state.access_mask != dst_mask || is_write) {
                    barriers.emplace_back(vk::ImageMemoryBarrier2{
                        .srcStageMask = state.pl_stage,
                        .srcAccessMask = state.access_mask,
                        .dstStageMask = dst_stage,
                        .dstAccessMask = dst_mask,
                        .oldLayout = state.layout,
                        .newLayout = dst_layout,
                        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                        .image = GetImage(),
                        .subresourceRange{
                            .aspectMask = aspect_mask,
                            .baseMipLevel = mip,
                            .levelCount = 1,
                            .baseArrayLayer = layer,
                            .layerCount = 1,
                        },
                    });
                    state.layout = dst_layout;
                    state.access_mask = dst_mask;
                    state.pl_stage = dst_stage;
                }
            }
        }

        if (!needs_partial_transition) {
            subresource_states.clear();
        }
    } else { // Full resource transition
        constexpr auto write_flags = vk::AccessFlagBits2::eTransferWrite |
                                     vk::AccessFlagBits2::eShaderWrite |
                                     vk::AccessFlagBits2::eMemoryWrite;
        const bool is_write = static_cast<bool>(last_state.access_mask & write_flags);
        if (last_state.layout == dst_layout && last_state.access_mask == dst_mask && !is_write) {
            return;
        }

        barriers.emplace_back(vk::ImageMemoryBarrier2{
            .srcStageMask = last_state.pl_stage,
            .srcAccessMask = last_state.access_mask,
            .dstStageMask = dst_stage,
            .dstAccessMask = dst_mask,
            .oldLayout = last_state.layout,
            .newLayout = dst_layout,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = GetImage(),
            .subresourceRange{
                .aspectMask = aspect_mask,
                .baseMipLevel = 0,
                .levelCount = VK_REMAINING_MIP_LEVELS,
                .baseArrayLayer = 0,
                .layerCount = VK_REMAINING_ARRAY_LAYERS,
            },
        });
    }

    last_state.layout = dst_layout;
    last_state.access_mask = dst_mask;
    last_state.pl_stage = dst_stage;
}

} // namespace VideoCore
