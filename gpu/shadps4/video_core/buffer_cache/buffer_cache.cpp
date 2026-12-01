// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <chrono>
#include <array>
#include <map>
#include <unordered_map>
#include <algorithm>
#include <bit>
#include <cstdlib>
#include <magic_enum/magic_enum.hpp>
#include "gow3_copy.h"
#include "gow3_toggles.h"
#include "common/alignment.h"
#include "core/memory.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/buffer_cache/memory_tracker.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/texture_cache.h"

#include <vk_mem_alloc.h>

/* gow3: GPU memory by kind, read by the loader's heartbeat (see gow3gpu_stat). */
extern "C" unsigned long long gow3_stat_buffer_resident;

namespace VideoCore {

static constexpr size_t GDS_BUFFER_SIZE = 64_KB;
static constexpr size_t STREAM_BUFFER_SIZE = 128_MB;

constexpr std::optional<u32> CmaskColorExpandedValue(u32 num_samples) {
    switch (num_samples) {
    case 1:
        return 0xFFFFFFFFu;
    case 2:
        return 0xDDDDDDDDu;
    case 4:
        return 0xEEEEEEEEu;
    case 8:
        return 0xFFFFFFFFu;
    default:
        return std::nullopt;
    }
}
static_assert(CmaskColorExpandedValue(1) == 0xFFFFFFFFu);
static_assert(CmaskColorExpandedValue(2) == 0xDDDDDDDDu);
static_assert(CmaskColorExpandedValue(4) == 0xEEEEEEEEu);
static_assert(CmaskColorExpandedValue(8) == 0xFFFFFFFFu);

static constexpr auto ARENA_USAGE =
    vk::BufferUsageFlagBits::eTransferSrc | vk::BufferUsageFlagBits::eTransferDst |
    vk::BufferUsageFlagBits::eUniformBuffer | vk::BufferUsageFlagBits::eStorageBuffer |
    vk::BufferUsageFlagBits::eIndexBuffer | vk::BufferUsageFlagBits::eVertexBuffer |
    vk::BufferUsageFlagBits::eIndirectBuffer | vk::BufferUsageFlagBits::eShaderDeviceAddress;

std::optional<u32> FindMemoryType(const vk::PhysicalDeviceMemoryProperties& properties,
                                  vk::MemoryPropertyFlags wanted, u32 memory_type_bits) {
    for (u32 i = 0; i < properties.memoryTypeCount; ++i) {
        if (((memory_type_bits >> i) & 1) == 0) {
            continue;
        }
        const auto flags = properties.memoryTypes[i].propertyFlags;
        if ((flags & wanted) == wanted) {
            return i;
        }
    }
    return std::nullopt;
}

BufferCache::BufferCache(const Vulkan::Instance& instance_, Vulkan::Scheduler& scheduler_,
                         Vulkan::Runtime& runtime_, AmdGpu::Liverpool* liverpool_,
                         TextureCache& texture_cache_, PageManager& tracker)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_},
      staging_pool{runtime_.GetStagingPool()}, liverpool{liverpool_},
      memory{Core::Memory::Instance()}, texture_cache{texture_cache_},
      memory_tracker{std::make_unique<MemoryTracker>(tracker)},
      stream_buffer{instance, scheduler, MemoryType::Stream, STREAM_BUFFER_SIZE},
      gds_buffer{instance, 0, GDS_BUFFER_SIZE, MemoryType::Stream, "GDS Buffer"},
      memory_semaphore{instance} {
    while (arena_page_bits > MIN_ARENA_PAGE_BITS &&
           (u64{2} << arena_page_bits) > instance.GetMaxBufferSize()) {
        --arena_page_bits;
    }
    arena_page_size = u64{1} << arena_page_bits;
    num_arena_pages = u64{1} << (ADDRESS_SPACE_BITS - arena_page_bits);
    if (arena_page_bits != MAX_ARENA_PAGE_BITS) {
        LOG_INFO(Render_Vulkan, "Buffer arenas of {} MiB (driver buffer limit {} MiB)",
                 arena_page_size >> 20, instance.GetMaxBufferSize() >> 20);
    }
    // gow3: the arena geometry decides how large a buffer request may be, so keep it visible in
    // the exported log next to the buffer-cache warnings.
    LOG_WARNING(Render, "Buffer arenas: {} MiB pages, {} pages, driver limit {} MiB",
                arena_page_size >> 20, num_arena_pages, instance.GetMaxBufferSize() >> 20);
    const vk::BufferCreateInfo probe_ci = {
        .flags =
            vk::BufferCreateFlagBits::eSparseBinding | vk::BufferCreateFlagBits::eSparseResidency,
        .size = arena_page_size,
        .usage = ARENA_USAGE,
        .sharingMode = vk::SharingMode::eExclusive,
    };
    const vk::DeviceBufferMemoryRequirements req_info = {
        .pCreateInfo = &probe_ci,
    };
    const auto device = instance.GetDevice();
    const auto reqs = device.getBufferMemoryRequirements(req_info).memoryRequirements;
    block_size = Common::AlignUp(std::max<u64>(reqs.alignment, MIN_BLOCK_SIZE), reqs.alignment);
    ASSERT_MSG(std::popcount(block_size) == 1, "Sparse block size {} is not a power of 2",
               block_size);
    block_shift = std::bit_width(block_size) - 1;
    blocks_per_arena_page = arena_page_size / block_size;
    blocks_per_arena_page_shift = arena_page_bits - block_shift;
    arena_memory_type_index =
        FindMemoryType(instance.GetMemoryProperties(), vk::MemoryPropertyFlagBits::eDeviceLocal,
                       reqs.memoryTypeBits)
            .value();

    const u64 bda_pagetable_size =
        (blocks_per_arena_page * num_arena_pages) * sizeof(vk::DeviceAddress);
    fault_manager = std::make_unique<FaultManager>(instance, scheduler, *this, block_shift,
                                                   blocks_per_arena_page * num_arena_pages);
    bda_pagetable_buffer = std::make_unique<Buffer>(
        instance, 0, bda_pagetable_size, MemoryType::DeviceLocal, "BDA Page Table Buffer");
    runtime.FillBuffer(bda_pagetable_buffer.get(), 0u, bda_pagetable_size, 0u);
}

BufferCache::~BufferCache() {
    for (auto& entry : pending_async_downloads) {
        staging_pool.FreeDeferred(entry.staging);
    }
    pending_async_downloads.clear();
}

namespace {
bool AsyncBufferReadbackEnabled() noexcept {
    static const bool enabled = [] {
        if (const char* env = std::getenv("GOW3_ASYNC_BUFFER_READBACK")) {
            return env[0] == '1';
        }
        return std::getenv("GOW3_ANDROID_PORT") != nullptr;
    }();
    return enabled;
}
} // namespace

void BufferCache::InvalidateMemory(VAddr device_addr, u64 size, bool assume_locks) {
    memory_tracker->InvalidateRegion(device_addr, size, [this, device_addr, size, assume_locks] {
        ReadMemory(device_addr, size, true, assume_locks);
    });
}

// gow3: the game fills its per-frame buffers (constants, skinning output) sequentially and
// every 4 KiB page cost a protection fault (~110k/s in the test scene, a fifth of each
// render worker's time in the kernel). A fault unprotects the aligned window around it instead;
// pages marked CPU-modified without being written only cost an upload when bound.
// Item: context = BufferCache, source = guest address, destination = host pointer, size,
// extra = the Buffer whose mapping holds the destination (flushed after the copy).
void BufferCache::RunGuestCopy(const Gow3Copy::Item& item) {
    auto* cache = static_cast<BufferCache*>(item.context);
    auto* dst = reinterpret_cast<u8*>(item.destination);
    cache->memory->CopySparseMemory(item.source, dst, item.size);
    auto* buffer = reinterpret_cast<Buffer*>(item.extra);
    buffer->Flush(dst - buffer->mapped_data.data(), item.size);
}

// Small guest copies run on the recording thread when the draw pipe is active; on Android's
// direct path (no DrawPipe), running them inline avoids 90+ cross-thread WaitHostCopies stalls
// and KickRecording flushes per frame on ReleaseMem/WriteData packets.
void BufferCache::SmallGuestCopy(const Gow3Copy::Item& item) {
    static const bool android_direct = std::getenv("GOW3_ANDROID_PORT") != nullptr;
    if (android_direct) {
        item.run(item);
        return;
    }
    if (scheduler.IsRecordingDeferred() && !Gow3Toggle::Disabled(Gow3Toggle::PoolSmallCopies)) {
        scheduler.RecordHostCopy([item] { item.run(item); });
        return;
    }
    Gow3Copy::QueueCopy(item);
}

void BufferCache::ExtendWriteFault(VAddr device_addr) {
    static const u64 window = [] {
        const char* env = std::getenv("GOW3_FAULT_WINDOW");
        // Android: ~1200 write-protection faults/frame (signal delivery = kernel time) were seen
        // with the 256 KiB default, so default to the 1 MiB window already used by the launcher.
        const bool android = std::getenv("GOW3_ANDROID_PORT") != nullptr;
        const u64 kib = env ? std::strtoull(env, nullptr, 10) : (android ? 2048 : 256);
        // gow2018: on Android the signal-based tracker (userfaultfd unavailable) costs heavy
        // kernel time per fault at 1 MiB. Allow a 2 MiB window there so one fault covers twice
        // the pages; desktop keeps the 1 MiB cap.
        return std::bit_ceil(std::clamp<u64>(kib, 4, android ? 2048 : 1024)) * 1024;
    }();
    if (window <= TRACKER_BYTES_PER_PAGE || Gow3Toggle::Disabled(Gow3Toggle::FaultWindow)) {
        return;
    }
    memory_tracker->ExtendWriteFault(Common::AlignDown(device_addr, window), window);
}

void BufferCache::ReadMemory(VAddr device_addr, u64 size, bool is_write, bool assume_locks) {
    size = LimitArenaSpan(device_addr, size, "ReadMemory");
    const auto flush_request = [this, device_addr, size, is_write] {
        const u32 first_block = device_addr >> block_shift;
        const u32 last_block = (device_addr + size - 1) >> block_shift;
        const auto* arena = GetArena(first_block, last_block);
        const VAddr arena_end = arena->cpu_addr + arena->size_bytes;

        if (is_write) {
            // For CPU write faults, only sync the exact 4 KiB page(s) touched if they
            // actually hold GPU-modified data or a pending async readback. Expanding to
            // 512 KiB - 16 MiB drags in unrelated GPU buffers and stalls the GPU.
            const VAddr page_start =
                std::max<VAddr>(Common::AlignDown(device_addr, 4096ULL), arena->cpu_addr);
            const VAddr page_end =
                std::min<VAddr>(Common::AlignUp(device_addr + size, 4096ULL), arena_end);
            const u64 page_size = page_end - page_start;
            if (AsyncBufferReadbackEnabled()) {
                RetireAsyncDownloads();
            }
            bool has_pending = false;
            for (const auto& entry : pending_async_downloads) {
                if (entry.window_start < page_end && page_start < entry.window_end) {
                    for (const auto& copy : entry.copies) {
                        const VAddr copy_start = entry.arena_base + copy.srcOffset;
                        const VAddr copy_end = copy_start + copy.size;
                        if (copy_start < page_end && page_start < copy_end) {
                            has_pending = true;
                            break;
                        }
                    }
                    if (has_pending) {
                        break;
                    }
                }
            }
            if (!has_pending && !gpu_modified_ranges.Intersects(page_start, page_size)) {
                memory_tracker->UnmarkRegionAsGpuModified(device_addr, size);
                memory_tracker->MarkRegionAsCpuModified(device_addr, size);
                return;
            }
            static const u32 write_sync_mode = [] {
                if (const char* env = std::getenv("GOW3_WRITE_FAULT_SYNC")) {
                    return static_cast<u32>(std::strtoul(env, nullptr, 10));
                }
                return 2u;
            }();
            if (write_sync_mode == 0u) {
                static const bool protect_srt_arena = [] {
                    const char* env = std::getenv("GOW3_WRITE_FAULT_SYNC_PROTECT_SRT");
                    return env && env[0] == '1';
                }();
                if (protect_srt_arena && page_start >= 0x1058000000ULL &&
                    page_start < 0x1059000000ULL) {
                    DownloadMemory(arena, page_start, page_size);
                    memory_tracker->MarkRegionAsCpuModified(device_addr, size);
                    return;
                }
                constexpr u64 HotWindow = 1_MB;
                const VAddr win_start =
                    std::max<VAddr>(Common::AlignDown(device_addr, HotWindow), arena->cpu_addr);
                const VAddr win_end = std::min<VAddr>(
                    std::max<VAddr>(win_start + HotWindow, page_end), arena_end);
                bool known_hot = false;
                for (const auto& [ws, we] : hot_readback_windows) {
                    if (ws == win_start && we == win_end) {
                        known_hot = true;
                        break;
                    }
                }
                if (!known_hot) {
                    DownloadMemory(arena, win_start, win_end - win_start);
                    memory_tracker->MarkRegionAsCpuModified(device_addr, size);
                    return;
                }
                gpu_modified_ranges.Subtract(page_start, page_size);
                for (auto& entry : pending_async_downloads) {
                    if (entry.window_start < page_end && page_start < entry.window_end) {
                        decltype(entry.copies) clipped;
                        for (const auto& copy : entry.copies) {
                            const VAddr copy_start = entry.arena_base + copy.srcOffset;
                            const VAddr copy_end = copy_start + copy.size;
                            if (copy_end <= page_start || copy_start >= page_end) {
                                clipped.push_back(copy);
                            } else {
                                if (copy_start < page_start) {
                                    auto left = copy;
                                    left.size = page_start - copy_start;
                                    clipped.push_back(left);
                                }
                                if (copy_end > page_end) {
                                    auto right = copy;
                                    const u64 skip = page_end - copy_start;
                                    right.srcOffset += skip;
                                    right.dstOffset += skip;
                                    right.size = copy_end - page_end;
                                    clipped.push_back(right);
                                }
                            }
                        }
                        entry.copies = std::move(clipped);
                    }
                }
                static u64 skipped_write_syncs = 0;
                if ((++skipped_write_syncs & 255u) == 1u) {
                    std::printf("GOW3_WRITE_FAULT_SYNC: mode=0 skipped=%llu addr=%#llx\n",
                                static_cast<unsigned long long>(skipped_write_syncs),
                                static_cast<unsigned long long>(page_start));
                }
                memory_tracker->UnmarkRegionAsGpuModified(device_addr, size);
                memory_tracker->MarkRegionAsCpuModified(device_addr, size);
                return;
            }
            if (write_sync_mode == 1u) {
                DownloadMemory(arena, page_start, page_size);
                memory_tracker->MarkRegionAsCpuModified(device_addr, size);
                return;
            }
            constexpr u64 WriteWindow = 1_MB;
            const VAddr win_start =
                std::max<VAddr>(Common::AlignDown(device_addr, WriteWindow), arena->cpu_addr);
            const VAddr win_end = std::min<VAddr>(
                std::max<VAddr>(win_start + WriteWindow, page_end), arena_end);
            DownloadMemory(arena, win_start, win_end - win_start);
            memory_tracker->MarkRegionAsCpuModified(device_addr, size);
            return;
        }

        static const u64 WindowSize = [] {
            if (const char* env = std::getenv("GOW3_DOWNLOAD_WINDOW_MB")) {
                const u64 mb = std::strtoull(env, nullptr, 10);
                if (mb > 0) return std::clamp<u64>(mb, 1, 64) * 1_MB;
            }
            if (const char* env = std::getenv("GOW3_DOWNLOAD_WINDOW_KB")) {
                const u64 kb = std::strtoull(env, nullptr, 10);
                if (kb > 0) return kb * 1_KB;
            }
            // gow2018 Android: every GPU-thread read fault downloads and un-protects one window.
            // With 512 KiB windows the same GPU-written regions fault again every frame (~1300
            // SIGSEGV/frame, 90-300 ms of kernel time). 4 MiB windows cut the fault count ~8x;
            // only GPU-modified ranges are copied (ForEachDownloadRange), so bytes stay similar.
            if (std::getenv("GOW3_ANDROID_PORT")) {
                return 4_MB;
            }
            return 512_KB;
        }();
        const VAddr window_start =
            std::max<VAddr>(Common::AlignDown(device_addr, WindowSize), arena->cpu_addr);
        const VAddr window_end = std::min<VAddr>(
            std::max<VAddr>(window_start + WindowSize, device_addr + size), arena_end);
        DownloadMemory(arena, window_start, window_end - window_start);
    };
    if (assume_locks) {
        flush_request();
    } else {
        liverpool->SendCommand<true>(std::move(flush_request));
    }
}

void BufferCache::RetireAsyncDownloads() {
    while (true) {
        AsyncDownload entry;
        {
            std::scoped_lock lk{async_download_mutex};
            if (pending_async_downloads.empty() ||
                !scheduler.IsFree(pending_async_downloads.front().tick)) {
                break;
            }
            entry = std::move(pending_async_downloads.front());
            pending_async_downloads.pop_front();
        }
        entry.staging.Invalidate();
        for (const auto& copy : entry.copies) {
            auto* dst_addr = std::bit_cast<u8*>(entry.arena_base + copy.srcOffset);
            memory->TryWriteBacking(
                dst_addr, entry.staging.mapped + (copy.dstOffset - entry.staging.offset),
                copy.size);
        }
        staging_pool.FreeDeferred(entry.staging);
        bool still_pending = false;
        {
            std::scoped_lock lk{async_download_mutex};
            for (const auto& other : pending_async_downloads) {
                if (other.window_start < entry.window_end &&
                    entry.window_start < other.window_end) {
                    still_pending = true;
                    break;
                }
            }
        }
        const u64 win_size = entry.window_end - entry.window_start;
        if (!still_pending && !gpu_modified_ranges.Intersects(entry.window_start, win_size)) {
            memory_tracker->UnmarkRegionAsGpuModified(entry.window_start, win_size);
        }
    }
}

void BufferCache::SubmitAsyncDownloads() {
    if (!AsyncBufferReadbackEnabled()) {
        return;
    }
    RetireAsyncDownloads();
    std::vector<std::pair<VAddr, VAddr>> windows_snapshot;
    {
        std::scoped_lock lk{async_download_mutex};
        if (hot_readback_windows.empty() || pending_async_downloads.size() >= 64) {
            return;
        }
        windows_snapshot = hot_readback_windows;
    }
    constexpr u64 MaxAsyncBytes = 24_MB;
    for (const auto& [win_start, win_end] : windows_snapshot) {
        {
            std::scoped_lock lk{async_download_mutex};
            if (pending_async_downloads.size() >= 64) {
                break;
            }
        }
        const u64 win_size = win_end - win_start;
        if (!gpu_modified_ranges.Intersects(win_start, win_size)) {
            continue;
        }
        const u32 first_block = win_start >> block_shift;
        const u32 last_block = (win_end - 1) >> block_shift;
        const auto* arena = GetArena(first_block, last_block);
        const VAddr arena_base = arena->cpu_addr;
        boost::container::small_vector<vk::BufferCopy, 4> copies;
        u64 total_size_bytes = 0;
        bool limit_reached = false;
        memory_tracker->ForEachDownloadRange<false>(win_start, win_size, [&](u64 address, u64 size) {
            if (limit_reached) {
                return;
            }
            const auto add_download = [&](VAddr start, VAddr end) {
                if (limit_reached) {
                    return;
                }
                const u64 new_offset = start - arena_base;
                const u64 new_size = end - start;
                constexpr u64 align = 64ULL;
                constexpr u64 mask = ~(align - 1ULL);
                const u64 aligned_size = (new_size + align - 1) & mask;
                if (total_size_bytes + aligned_size > MaxAsyncBytes && !copies.empty()) {
                    limit_reached = true;
                    return;
                }
                copies.push_back(vk::BufferCopy{
                    .srcOffset = new_offset,
                    .dstOffset = total_size_bytes,
                    .size = new_size,
                });
                total_size_bytes += aligned_size;
            };
            gpu_modified_ranges.ForEachInRange(address, size, add_download);
        });
        if (total_size_bytes == 0) {
            continue;
        }
        for (const auto& copy : copies) {
            gpu_modified_ranges.Subtract(arena_base + copy.srcOffset, copy.size);
        }
        const auto download =
            staging_pool.Request(total_size_bytes, VideoCore::MemoryType::HostCached, 0, true);
        for (auto& copy : copies) {
            copy.dstOffset += download.offset;
        }
        runtime.CopyBuffer(arena, download.buffer, copies);
        {
            std::scoped_lock lk{async_download_mutex};
            pending_async_downloads.push_back(AsyncDownload{
                .window_start = win_start,
                .window_end = win_end,
                .arena_base = arena_base,
                .tick = scheduler.CurrentTick(),
                .staging = download,
                .copies = std::move(copies),
            });
        }
    }
}

void BufferCache::DownloadMemory(const Buffer* arena, VAddr device_addr, u64 size) {
    const bool async_enabled = AsyncBufferReadbackEnabled();
    const VAddr window_end = device_addr + size;
    if (async_enabled) {
        RetireAsyncDownloads();
        std::scoped_lock lk{async_download_mutex};
        bool known = false;
        for (const auto& [ws, we] : hot_readback_windows) {
            if (ws == device_addr && we == window_end) {
                known = true;
                break;
            }
        }
        if (!known) {
            if (hot_readback_windows.size() >= 256) {
                hot_readback_windows.erase(hot_readback_windows.begin());
            }
            hot_readback_windows.emplace_back(device_addr, window_end);
        }
    }

    u64 pending_tick = 0;
    {
        std::scoped_lock lk{async_download_mutex};
        for (const auto& entry : pending_async_downloads) {
            if (entry.window_start < window_end && device_addr < entry.window_end) {
                for (const auto& copy : entry.copies) {
                    const VAddr copy_start = entry.arena_base + copy.srcOffset;
                    const VAddr copy_end = copy_start + copy.size;
                    if (copy_start < window_end && device_addr < copy_end) {
                        pending_tick = std::max(pending_tick, entry.tick);
                        break;
                    }
                }
            }
        }
    }

    boost::container::small_vector<vk::BufferCopy, 1> copies;
    u64 total_size_bytes = 0;
    const VAddr arena_base = arena->cpu_addr;
    memory_tracker->ForEachDownloadRange<false>(device_addr, size, [&](u64 address, u64 size) {
        const auto add_download = [&](VAddr start, VAddr end) {
            const u64 new_offset = start - arena_base;
            const u64 new_size = end - start;
            copies.push_back(vk::BufferCopy{
                .srcOffset = new_offset,
                .dstOffset = total_size_bytes,
                .size = new_size,
            });
            // Align up to avoid cache conflicts
            constexpr u64 align = 64ULL;
            constexpr u64 mask = ~(align - 1ULL);
            total_size_bytes += (new_size + align - 1) & mask;
        };
        gpu_modified_ranges.ForEachInRange(address, size, add_download);
        gpu_modified_ranges.Subtract(address, size);
    });
    if (total_size_bytes == 0) {
        if (pending_tick != 0) {
            if (!scheduler.IsFree(pending_tick)) {
                scheduler.Wait(pending_tick);
            }
            RetireAsyncDownloads();
        }
        memory_tracker->UnmarkRegionAsGpuModified(device_addr, size);
        return;
    }
    const auto download = staging_pool.Request(total_size_bytes, VideoCore::MemoryType::HostCached);
    for (auto& copy : copies) {
        copy.dstOffset += download.offset;
    }
    runtime.CopyBuffer(arena, download.buffer, copies);
    static std::atomic<u32> menu_sync_log{0};
    if (Gow3Stats::gpu_frames.load(std::memory_order_relaxed) >= 150 &&
        menu_sync_log.load(std::memory_order_relaxed) < 10) {
        const u32 idx = menu_sync_log.fetch_add(1, std::memory_order_relaxed);
        if (idx < 10) {
            std::printf("GOW3_MENU_SYNC_DL #%u addr=%#llx win=%llu bytes=%llu copies=%zu hot=%zu\n",
                        idx + 1, static_cast<unsigned long long>(device_addr),
                        static_cast<unsigned long long>(size),
                        static_cast<unsigned long long>(total_size_bytes),
                        copies.size(), hot_readback_windows.size());
        }
    }
    const u64 copy_tick = scheduler.CurrentTick();
    scheduler.Flush();
    scheduler.Wait(copy_tick);
    RetireAsyncDownloads();

    download.buffer->Invalidate(download.offset, download.size);
    for (const auto& copy : copies) {
        auto* dst_addr = std::bit_cast<u8*>(arena_base + copy.srcOffset);
        memory->TryWriteBacking(dst_addr, download.mapped + (copy.dstOffset - download.offset),
                                copy.size);
    }
    memory_tracker->UnmarkRegionAsGpuModified(device_addr, size);
}

namespace {
// gow3: GOW3_BUFFER_STATS=1 — how buffer bindings reach the GPU, by guest region (256 MiB),
// printed every 5 s: small read-only copies into the stream buffer, arena bindings, and the
// bytes those re-upload after CPU writes. Input for engine-level short paths.
struct BufferStats {
    struct Region {
        u64 stream_count{}, stream_bytes{}, arena_count{}, arena_bytes{}, upload_bytes{};
    };
    std::map<u64, Region> regions;
    /// Hot window: frame of the last binding per 64 KiB block, and the distribution of the
    /// frames between uses (1, 2, 3, 4, 5-8, 9-16, 17+): the ring's reuse distance.
    std::unordered_map<u64, u64> last_use;
    std::array<u64, 7> reuse{};
    std::chrono::steady_clock::time_point window = std::chrono::steady_clock::now();
    u64 calls = 0;
};
/// 256 MiB regions; 1 MiB inside the hot 0x104xxxxxxx window (the engine's frame data).
BufferStats& Stats();
void NoteHotUse(VAddr address, u32 size) {
    if ((address >> 28) != 0x104) {
        return;
    }
    auto& st = Stats();
    const u64 frame = Gow3Stats::gpu_frames.load(std::memory_order_relaxed);
    for (u64 block = address >> 16; block <= (address + size - 1) >> 16; ++block) {
        auto [it, inserted] = st.last_use.try_emplace(block, frame);
        if (!inserted && it->second != frame) {
            const u64 d = frame - it->second;
            ++st.reuse[d <= 4 ? d - 1 : d <= 8 ? 4 : d <= 16 ? 5 : 6];
            it->second = frame;
        }
    }
}
u64 RegionKey(VAddr address) {
    return (address >> 28) == 0x104 ? (address >> 20) | (1ull << 40) : address >> 28;
}
bool BufferStatsEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("GOW3_BUFFER_STATS");
        return value && value[0] == '1';
    }();
    return enabled;
}
BufferStats& Stats() {
    static BufferStats stats;
    return stats;
}
void PrintBufferStats() {
    auto& st = Stats();
    if ((++st.calls & 4095) != 0) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    const double seconds = std::chrono::duration<double>(now - st.window).count();
    if (seconds < 5.0) {
        return;
    }
    std::printf("Buffer stats (%.1f s, per second): region, stream copies/bytes, arena bindings, "
                "re-uploaded bytes\n", seconds);
    std::printf("  hot window reuse distance in frames (1,2,3,4,5-8,9-16,17+): %llu %llu %llu %llu "
                "%llu %llu %llu\n",
                (unsigned long long)st.reuse[0], (unsigned long long)st.reuse[1],
                (unsigned long long)st.reuse[2], (unsigned long long)st.reuse[3],
                (unsigned long long)st.reuse[4], (unsigned long long)st.reuse[5],
                (unsigned long long)st.reuse[6]);
    st.reuse = {};
    for (const auto& [region, r] : st.regions) {
        const u64 base = (region >> 40) ? (region & ((1ull << 40) - 1)) << 20 : region << 28;
        if ((region >> 40) && r.stream_bytes + r.upload_bytes < 1e6 * seconds) {
            continue; // quiet MiB of the hot window
        }
        std::printf("  %#012llx: %8.0f copies %8.2f MB, %8.0f arena %8.2f MB bound, %8.2f MB uploads\n",
                    static_cast<unsigned long long>(base), r.stream_count / seconds,
                    r.stream_bytes / seconds / 1e6, r.arena_count / seconds,
                    r.arena_bytes / seconds / 1e6,
                    r.upload_bytes / seconds / 1e6);
    }
    st.regions.clear();
    st.window = now;
}
} // namespace

std::pair<const Buffer*, u64> BufferCache::ObtainBuffer(VAddr device_addr, u32 size,
                                                        bool is_written, bool is_texel_buffer) {
    size = static_cast<u32>(LimitArenaSpan(device_addr, size, "ObtainBuffer"));
    texture_cache.ResolveReadbacks(device_addr, size, true, ReadbackSource::BufferObtain);
    const bool stats = BufferStatsEnabled();
    if (stats) {
        PrintBufferStats();
        NoteHotUse(device_addr, size);
    }
    // For read-only buffers use device local stream buffer to reduce renderpass breaks.
    // Metadata surfaces (CMask/HTile) must bypass the stream buffer even when <= STREAM_THRESHOLD
    // (e.g. 768x432 CMask is ~2.5 KiB) so SynchronizeMemoryFromImage fills expanded metadata.
    const bool is_meta = !is_written && texture_cache.GetMetaInfo(device_addr).has_value();
    if (!is_written && !is_meta && size <= STREAM_THRESHOLD &&
        !IsRegionGpuModified(device_addr, size)) {
        bool promote_to_arena = false;
        // If this small read-only buffer is already resident and clean in the GPU arena,
        // bind the arena directly to avoid thousands of redundant CPU memcpy calls per frame
        // without causing any upload or renderpass break.
        if (!is_texel_buffer) {
            const u64 fast_first = device_addr >> block_shift;
            const u64 fast_last = (device_addr + size - 1) >> block_shift;
            if (resident_ranges.Contains(fast_first, fast_last + 1) &&
                !IsRegionCpuModified(device_addr, size)) {
                const auto* fast_arena = GetArena(fast_first, fast_last);
                if (stats) {
                    auto& region = Stats().regions[RegionKey(device_addr)];
                    ++region.arena_count;
                    region.arena_bytes += size;
                }
                return {fast_arena, fast_arena->Offset(device_addr)};
            }
            static const bool promote_static = [] {
                const char* env = std::getenv("GOW3_PROMOTE_STATIC_BUFFERS");
                return !env || env[0] != '0';
            }();
            if (promote_static && size > 0) {
                constexpr u16 PromoteThreshold = 16u;
                constexpr u32 MaxPromotionsPerFrame = 32u;
                const u64 first_page = device_addr >> 12;
                const u64 last_page = (device_addr + size - 1) >> 12;
                bool any_volatile = false;
                bool ready = true;
                for (u64 page = first_page; page <= last_page; ++page) {
                    const size_t idx =
                        static_cast<size_t>((page * 0x9E3779B97F4A7C15ULL) >> 50) &
                        (STATIC_PROMO_SLOTS - 1);
                    auto& slot = static_promo_table[idx];
                    if (slot.page != page) {
                        slot = StaticPromoSlot{.page = page, .hits = 1, .state = 0};
                        ready = false;
                    } else if (slot.state == 2) {
                        any_volatile = true;
                        ready = false;
                    } else if (slot.state == 1) {
                        if (IsRegionCpuModified(page << 12, 4096)) {
                            slot.state = 2;
                            any_volatile = true;
                            ready = false;
                        }
                    } else {
                        if (slot.hits < PromoteThreshold) {
                            ++slot.hits;
                        }
                        if (slot.hits < PromoteThreshold) {
                            ready = false;
                        }
                    }
                }
                if (ready && !any_volatile) {
                    const u64 frame = Gow3Stats::gpu_frames.load(std::memory_order_relaxed);
                    if (frame != promo_frame) {
                        promo_frame = frame;
                        promo_frame_count = 0;
                    }
                    if (promo_frame_count < MaxPromotionsPerFrame) {
                        ++promo_frame_count;
                        for (u64 page = first_page; page <= last_page; ++page) {
                            const size_t idx =
                                static_cast<size_t>((page * 0x9E3779B97F4A7C15ULL) >> 50) &
                                (STATIC_PROMO_SLOTS - 1);
                            static_promo_table[idx].state = 1;
                        }
                        promote_to_arena = true;
                    }
                }
            }
        }
        if (!promote_to_arena) {
            if (stats) {
                auto& region = Stats().regions[RegionKey(device_addr)];
                ++region.stream_count;
                region.stream_bytes += size;
            }
            // gow3: the guest data is copied on a copy thread, started now; submission and
            // guest-visible fences wait for it (Scheduler::WaitHostCopies).
            if (!stream_buffer.mapped_data.empty() &&
                !Gow3Toggle::Disabled(Gow3Toggle::DeferredStreamCopies)) {
                if (const auto offset =
                        stream_buffer.Reserve(size, instance.UniformMinAlignment())) {
                    SmallGuestCopy({
                        .run = &RunGuestCopy,
                        .context = this,
                        .source = device_addr,
                        .destination =
                            reinterpret_cast<u64>(stream_buffer.mapped_data.data() + *offset),
                        .size = size,
                        .extra = reinterpret_cast<u64>(static_cast<Buffer*>(&stream_buffer)),
                        .merge_contiguous = true,
                    });
                    return {&stream_buffer, *offset};
                }
            }
            const auto [data, offset] = stream_buffer.Map(size, instance.UniformMinAlignment());
            memory->CopySparseMemory(device_addr, data, size);
            stream_buffer.Commit();
            return {&stream_buffer, offset};
        }
    }
    const u64 first_block = device_addr >> block_shift;
    const u64 last_block = (device_addr + size - 1) >> block_shift;
    const auto* arena = GetArena(first_block, last_block);
    EnsureResident(arena, first_block, last_block);
    const u64 uploaded_before = Gow3Stats::buffer_upload_bytes.load(std::memory_order_relaxed);
    SynchronizeMemory(arena, device_addr, size, is_written, is_texel_buffer);
    if (stats) {
        auto& region = Stats().regions[RegionKey(device_addr)];
        ++region.arena_count;
        region.arena_bytes += size;
        region.upload_bytes +=
            Gow3Stats::buffer_upload_bytes.load(std::memory_order_relaxed) - uploaded_before;
    }
    if (is_written) {
        gpu_modified_ranges.Add(device_addr, size);
    }
    return {arena, arena->Offset(device_addr)};
}

std::pair<const Buffer*, u64> BufferCache::ObtainBufferRanges(
    VAddr device_addr, u32 size, std::span<const CopyRange> requested, bool is_written) {
    size = static_cast<u32>(LimitArenaSpan(device_addr, size, "ObtainBufferRanges"));
    const auto normalized = NormalizeCopyRanges(size, requested);
    if (!normalized || normalized->empty()) {
        return ObtainBuffer(device_addr, size, is_written);
    }
    // Resolve pending image downloads before acquiring any page-tracker locks.
    for (auto [offset, length] : *normalized) {
        texture_cache.ResolveReadbacks(device_addr + offset, length, true, ReadbackSource::BufferObtain);
    }
    const auto* arena = GetArena(device_addr >> block_shift, (device_addr + size - 1) >> block_shift);
    for (auto [offset, length] : *normalized) {
        EnsureResident(arena, (device_addr + offset) >> block_shift,
                       (device_addr + offset + length - 1) >> block_shift);
    }
    boost::container::small_vector<vk::BufferCopy, 4> copies;
    size_t bytes = 0;
    const Buffer* staging = nullptr;
    memory_tracker->ForEachUploadRanges(device_addr, *normalized, is_written,
        [&](u64 address, u64 length) {
            copies.emplace_back(bytes, address, length);
            bytes += length;
        }, [&] { staging = UploadCopies(arena, copies, bytes); });
    if (staging) runtime.CopyBuffer(staging, arena, copies);
    if (is_written) {
        for (auto [offset, length] : *normalized) gpu_modified_ranges.Add(device_addr + offset, length);
    }
    return {arena, arena->Offset(device_addr)};
}

std::pair<const Buffer*, u64> BufferCache::ObtainBufferForImage(VAddr device_addr, u32 size) {
    size = static_cast<u32>(LimitArenaSpan(device_addr, size, "ObtainBufferForImage"));
    texture_cache.ResolveReadbacks(device_addr, size, true, ReadbackSource::BufferForImage);
    if (IsRegionGpuModified(device_addr, size)) {
        return ObtainBuffer(device_addr, size, false);
    }
    const auto staging = staging_pool.Request(size, VideoCore::MemoryType::HostUncached,
                                              instance.StorageMinAlignment());
    if (!Gow3Toggle::Disabled(Gow3Toggle::DeferredUploads)) {
        // gow3: texture data is copied on the copy threads (streaming: 100+ MB per frame);
        // the upload reads the staging only after submission, which waits for the copies.
        constexpr u64 Chunk = 1_MB;
        for (u64 offset = 0; offset < staging.size; offset += Chunk) {
            const Gow3Copy::Item item{
                .run = &RunGuestCopy,
                .context = this,
                .source = device_addr + offset,
                .destination = reinterpret_cast<u64>(staging.mapped + offset),
                .size = std::min(Chunk, staging.size - offset),
                .extra = reinterpret_cast<u64>(staging.buffer),
            };
            if (staging.size < Chunk) {
                SmallGuestCopy(item);
            } else {
                Gow3Copy::Async([item] { item.run(item); });
            }
        }
        return {staging.buffer, staging.offset};
    }
    memory->CopySparseMemory(device_addr, staging.mapped, staging.size);
    staging.Flush();
    return {staging.buffer, staging.offset};
}

bool BufferCache::IsRegionCpuModified(VAddr addr, size_t size) {
    return memory_tracker->IsRegionCpuModified(addr, size);
}

bool BufferCache::IsRegionGpuModified(VAddr addr, size_t size) {
    return memory_tracker->IsRegionGpuModified(addr, size);
}

void BufferCache::ProcessFaultBuffer() {
    fault_manager->ProcessFaultBuffer();
}

void BufferCache::SynchronizeDmaBuffers() {
    for (const auto& range : resident_ranges) {
        const u64 page = range.start >> (arena_page_bits - block_shift);
        const VAddr device_addr = range.start << block_shift;
        const u64 size = (range.end - range.start) << block_shift;
        SynchronizeMemory(address_space[page], device_addr, size, false, false);
    }
}

// gow3: around scene changes the guest sometimes submits absurd ranges (a count register with
// leftover garbage in it), e.g. an index buffer of ~4 GiB. A sparse arena spans at most two VA
// pages - and the driver's buffer limit keeps pages small - so such a request can neither be
// bound nor copied. Serve only the part that fits in the two pages following the first address
// and report it; the draw reads garbage either way, but the GPU thread no longer dies.
u64 BufferCache::LimitArenaSpan(VAddr device_addr, u64 size, const char* what) const {
    const VAddr page_base = device_addr & ~(arena_page_size - 1);
    const u64 room = page_base + 2 * arena_page_size - device_addr;
    if (size <= room) {
        return size;
    }
    static std::atomic<u32> reports{0};
    if (reports.fetch_add(1, std::memory_order_relaxed) < 16) {
        LOG_WARNING(Render,
                    "{}: clamping {:#x} byte request at {:#x} to {:#x} (arena pages of {} MiB)",
                    what, size, device_addr, room, arena_page_size >> 20);
    }
    return room;
}

const Buffer* BufferCache::GetArena(u64 first_block, u64 last_block) {
    const u64 first_page = first_block >> blocks_per_arena_page_shift;
    u64 last_page = std::max(first_page, last_block >> blocks_per_arena_page_shift);
    if (last_page - first_page > 1) {
        // Requests are clamped by LimitArenaSpan; anything reaching here from another path is
        // still served from the first two pages rather than aborting the process.
        LOG_ERROR(Render, "Buffer request {:#x}-{:#x} spans {} arena pages, using two",
                  first_block << block_shift, ((last_block + 1) << block_shift) - 1,
                  last_page - first_page + 1);
        last_page = first_page + 1;
    }

    const auto* first_arena = address_space[first_page];
    const auto* last_arena = address_space[last_page];
    if (first_arena == last_arena) {
        if (!first_arena) {
            const u64 base_block = Common::AlignDownPow2<u64>(first_block, blocks_per_arena_page);
            const u64 num_pages = last_page - first_page + 1;
            const auto* new_arena =
                &arenas.emplace_back(instance, base_block << block_shift,
                                     num_pages << arena_page_bits, MemoryType::Sparse);
            address_space[first_page] = new_arena;
            address_space[last_page] = new_arena;
        }
        return address_space[first_page];
    }

    LOG_WARNING(Render, "Migrating arena");

    const u64 first_addr = first_arena ? first_arena->cpu_addr : (first_page << arena_page_bits);
    const u64 first_size = first_arena ? first_arena->size_bytes : arena_page_size;
    const u64 last_size = last_arena ? last_arena->size_bytes : arena_page_size;

    const u64 base_block = first_addr >> block_shift;
    const u64 total_size = first_size + last_size;
    const u64 end_block = (first_addr + total_size) >> block_shift;
    auto* new_arena = &arenas.emplace_back(instance, first_addr, total_size, MemoryType::Sparse);
    auto* bind = BindsForArena(new_arena);
    resident_ranges.ForEachInRange(base_block, end_block, [&](const Backing& backing) {
        const u64 start = std::max(base_block, backing.start);
        const u64 end = std::min(end_block, backing.end);
        bind->binds.push_back(vk::SparseMemoryBind{
            .resourceOffset = (start - base_block) << block_shift,
            .size = (end - start) << block_shift,
            .memory = backing.memory,
            .memoryOffset = backing.offset + ((start - backing.start) << block_shift),
        });
    });

    u64 base_page = first_addr >> arena_page_bits;
    for (u32 page = 0; page < (first_size >> arena_page_bits); ++page) {
        address_space[base_page + page] = new_arena;
    }
    base_page = last_page;
    for (u32 page = 0; page < (last_size >> arena_page_bits); ++page) {
        address_space[base_page + page] = new_arena;
    }
    return new_arena;
}

void BufferCache::EnsureResident(const Buffer* arena, u64 first_block, u64 last_block) {
    u32 resident_blocks{};
    IntervalList bind_ranges;
    resident_ranges.ForEachGap(first_block, last_block + 1, [&](u64 start, u64 end) {
        resident_blocks += end - start;
        bind_ranges.Add({start, end});
    });

    if (bind_ranges.Empty()) {
        return;
    }
    Gow3Stats::Timer timer{Gow3Stats::t_resident};

    const vk::MemoryAllocateInfo alloc_info = {
        .allocationSize = resident_blocks << block_shift,
        .memoryTypeIndex = arena_memory_type_index,
    };
    const auto device_memory = Vulkan::Check(instance.GetDevice().allocateMemory(alloc_info));
    __atomic_add_fetch(&gow3_stat_buffer_resident, alloc_info.allocationSize, __ATOMIC_RELAXED);

    boost::container::small_vector<vk::BufferCopy, 8> copies;
    const auto staging =
        staging_pool.Request(resident_blocks * sizeof(vk::DeviceAddress), MemoryType::HostUncached);

    u64 memory_offset{};
    ArenaBinds* binds = BindsForArena(arena);
    auto* bda_addrs = reinterpret_cast<vk::DeviceAddress*>(staging.mapped);
    u64 offset = staging.offset;
    for (const auto& range : bind_ranges) {
        Backing backing;
        backing.start = range.start;
        backing.end = range.end;
        backing.memory = device_memory;
        backing.offset = memory_offset;
        resident_ranges.Add(backing);

        LOG_INFO(Render, "Making range start={}, end={} resident", backing.start, backing.end);

        const auto& bind = binds->binds.emplace_back(vk::SparseMemoryBind{
            .resourceOffset = (range.start << block_shift) - arena->cpu_addr,
            .size = (range.end - range.start) << block_shift,
            .memory = device_memory,
            .memoryOffset = memory_offset,
        });
        memory_offset += bind.size;

        for (u32 block = 0; block < bind.size; block += block_size) {
            *(bda_addrs++) = arena->BufferDeviceAddress() + bind.resourceOffset + block;
        }
        const u64 copy_size = (backing.end - backing.start) * sizeof(vk::DeviceAddress);
        copies.emplace_back(offset, backing.start * sizeof(vk::DeviceAddress), copy_size);
        offset += copy_size;
    }

    staging.Flush();
    runtime.CopyBuffer(staging.buffer, bda_pagetable_buffer.get(), copies);
}

bool BufferCache::SynchronizeMemory(const Buffer* arena, VAddr device_addr, u32 size,
                                    bool is_written, bool is_texel_buffer) {
    boost::container::small_vector<vk::BufferCopy, 4> copies;
    size_t total_size_bytes{};
    const Buffer* src_buffer{};
    memory_tracker->ForEachUploadRange(
        device_addr, size, is_written,
        [&](u64 addr, u64 size) {
            copies.emplace_back(total_size_bytes, addr, size);
            total_size_bytes += size;
        },
        [&] { src_buffer = UploadCopies(arena, copies, total_size_bytes); });

    if (src_buffer) {
        runtime.CopyBuffer(src_buffer, arena, copies);
    }
    if (!is_written && (is_texel_buffer || texture_cache.GetMetaInfo(device_addr).has_value())) {
        return SynchronizeMemoryFromImage(arena, device_addr, size, is_texel_buffer);
    }
    return false;
}

const Buffer* BufferCache::UploadCopies(const Buffer* arena, std::span<vk::BufferCopy> copies,
                                        size_t total_size_bytes) {
    if (copies.empty()) {
        return nullptr;
    }
    // Resolve before launching host copies: a copy-thread fault could deadlock submission.
    for (const auto& copy : copies) {
        texture_cache.ResolveReadbacks(copy.dstOffset, copy.size, true, ReadbackSource::BufferUpload);
    }
    Gow3Stats::buffer_upload_bytes.fetch_add(total_size_bytes, std::memory_order_relaxed);
    const auto staging = staging_pool.Request(total_size_bytes, MemoryType::HostUncached);
    // gow3: the guest memory is copied into staging on the copy threads, started now in
    // groups of about 1 MiB; submission and guest-visible fences wait for them
    // (Scheduler::WaitHostCopies).
    if (!Gow3Toggle::Disabled(Gow3Toggle::DeferredUploads) && total_size_bytes < 1_MB) {
        // Small uploads join the calling thread's batch.
        for (auto& copy : copies) {
            SmallGuestCopy({
                .run = &RunGuestCopy,
                .context = this,
                .source = copy.dstOffset,
                .destination = reinterpret_cast<u64>(staging.mapped + copy.srcOffset),
                .size = copy.size,
                .extra = reinterpret_cast<u64>(staging.buffer),
                .merge_contiguous = true,
            });
            copy.srcOffset += staging.offset;
            copy.dstOffset -= arena->cpu_addr;
        }
        return staging.buffer;
    }
    if (!Gow3Toggle::Disabled(Gow3Toggle::DeferredUploads)) {
        struct HostCopy {
            VAddr source;
            u8* destination;
            u64 size;
        };
        using Group = boost::container::small_vector<HostCopy, 8>;
        auto group = std::make_shared<Group>();
        u64 group_bytes = 0;
        const auto launch = [&] {
            Gow3Copy::Async([group, memory = memory, staging] {
                for (const auto& copy : *group) {
                    memory->CopySparseMemory(copy.source, copy.destination, copy.size);
                }
                staging.Flush();
            });
        };
        for (auto& copy : copies) {
            group->push_back({copy.dstOffset, staging.mapped + copy.srcOffset, copy.size});
            group_bytes += copy.size;
            copy.srcOffset += staging.offset;
            copy.dstOffset -= arena->cpu_addr;
            if (group_bytes >= 1_MB) {
                launch();
                group = std::make_shared<Group>();
                group_bytes = 0;
            }
        }
        if (!group->empty()) {
            launch();
        }
        return staging.buffer;
    }
    const auto copy = [&](std::size_t i) {
        memory->CopySparseMemory(copies[i].dstOffset, staging.mapped + copies[i].srcOffset,
                                 copies[i].size);
    };
    if (total_size_bytes >= 2_MB && copies.size() > 1) {
        Gow3Copy::ParallelFor(copies.size(), copy);
    } else {
        for (std::size_t i = 0; i < copies.size(); ++i) {
            copy(i);
        }
    }
    for (auto& copy : copies) {
        copy.srcOffset += staging.offset;
        copy.dstOffset -= arena->cpu_addr;
    }
    staging.Flush();
    return staging.buffer;
}

bool BufferCache::SynchronizeMemoryFromImage(const Buffer* arena, VAddr device_addr, u32 size,
                                             bool is_texel_buffer) {
    if (const auto meta = texture_cache.GetMetaInfo(device_addr)) {
        const u32 fill_size = size & ~3u;
        if (meta->type == TextureCache::MetaType::HTile) {
            static constexpr u32 ZmaskUncompressed = 0xf;
            if (fill_size > 0) {
                runtime.FillBuffer(arena, arena->Offset(device_addr), fill_size, ZmaskUncompressed);
            }
            return true;
        } else if (meta->type == TextureCache::MetaType::CMask) {
            const auto expanded_value = CmaskColorExpandedValue(meta->num_samples);
            if (!expanded_value) {
                LOG_WARNING(Render_Vulkan,
                            "Unsupported CMask sample count: address={:#x}, size={:#x}, "
                            "samples={}, owner={}:{}",
                            device_addr, size, meta->num_samples, meta->owner_id.index,
                            meta->owner_uid);
                return false;
            }
            if (fill_size > 0) {
                runtime.FillBuffer(arena, arena->Offset(device_addr), fill_size, *expanded_value);
            }
            return true;
        } else {
            static std::atomic<u32> meta_logged{0};
            if (meta_logged.fetch_add(1, std::memory_order_relaxed) < 8) {
                LOG_WARNING(Render_Vulkan, "Unhandled metadata type {}",
                            magic_enum::enum_name(meta->type));
            }
        }
    }
    if (!is_texel_buffer) {
        return false;
    }
    // gow3: most texel buffers alias no image; remember misses until images change.
    const u64 generation = texture_cache.RegistryGeneration();
    auto& miss = image_miss_cache[((device_addr >> 6) ^ size * 0x9E3779B1u) % image_miss_cache.size()];
    if (miss.address == device_addr && miss.size == size && miss.generation == generation &&
        !Gow3Toggle::Disabled(Gow3Toggle::TextureBindingMemo)) {
        return false;
    }
    const ImageId image_id = texture_cache.FindImageFromRange(device_addr, size);
    if (!image_id) {
        miss = {device_addr, size, generation};
        return false;
    }
    // gow3: the lookups above only read what the texture binding helper leaves alone; the
    // copy below changes image state, so the helper finishes first.
    runtime.BeforeImageAccess();
    Image& image = texture_cache.GetImage(image_id);
    ASSERT_MSG(device_addr == image.info.guest_address,
               "Texel buffer aliases image subresources {:x} : {:x}", device_addr,
               image.info.guest_address);
    const u64 arena_offset = arena->Offset(device_addr);
    boost::container::small_vector<vk::BufferImageCopy, 8> buffer_copies;
    for (u32 mip = 0; mip < image.info.resources.levels; mip++) {
        const auto& mip_info = image.info.mips_layout[mip];
        const u32 width = std::max(image.info.size.width >> mip, 1u);
        const u32 height = std::max(image.info.size.height >> mip, 1u);
        const u32 depth = std::max(image.info.size.depth >> mip, 1u);
        if (arena_offset + mip_info.offset + mip_info.size > arena->size_bytes) {
            break;
        }
        buffer_copies.push_back(vk::BufferImageCopy{
            .bufferOffset = mip_info.offset,
            .bufferRowLength = mip_info.pitch,
            .bufferImageHeight = mip_info.height,
            .imageSubresource{
                .aspectMask = image.aspect_mask & ~vk::ImageAspectFlagBits::eStencil,
                .mipLevel = mip,
                .baseArrayLayer = 0,
                .layerCount = image.info.resources.layers,
            },
            .imageOffset = {0, 0, 0},
            .imageExtent = {width, height, depth},
        });
    }
    if (buffer_copies.empty()) {
        return false;
    }
    auto& tile_manager = texture_cache.GetTileManager();
    tile_manager.TileImage(image, buffer_copies, arena, arena_offset);
    return true;
}

void BufferCache::SubmitPendingArenaBinds(Vulkan::SubmitInfo& info) {
    if (pending_binds.empty()) {
        return;
    }

    std::vector<vk::SparseBufferMemoryBindInfo> buffer_binds;
    buffer_binds.reserve(pending_binds.size());

    for (const auto& binds : pending_binds) {
        buffer_binds.emplace_back(vk::SparseBufferMemoryBindInfo{
            .buffer = binds.arena->Handle(),
            .bindCount = static_cast<u32>(binds.binds.size()),
            .pBinds = binds.binds.data(),
        });
    }

    const u64 signal_tick = memory_semaphore.NextTick();
    const auto signal_sema = memory_semaphore.Handle();

    const vk::TimelineSemaphoreSubmitInfo timeline_si = {
        .signalSemaphoreValueCount = 1u,
        .pSignalSemaphoreValues = &signal_tick,
    };

    const vk::BindSparseInfo sparse_info = {
        .pNext = &timeline_si,
        .bufferBindCount = static_cast<u32>(buffer_binds.size()),
        .pBufferBinds = buffer_binds.data(),
        .signalSemaphoreCount = 1u,
        .pSignalSemaphores = &signal_sema,
    };

    info.AddWait(signal_sema, signal_tick);
    auto submit_result = instance.GetSparseQueue().bindSparse(sparse_info);
    ASSERT_MSG(submit_result != vk::Result::eErrorDeviceLost, "Device lost during submit");

    pending_binds.clear();
}

} // namespace VideoCore
