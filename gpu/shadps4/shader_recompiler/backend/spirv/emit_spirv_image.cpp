// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <unordered_set>
#include <boost/container/static_vector.hpp>
#include "shader_recompiler/backend/spirv/emit_spirv_instructions.h"
#include "shader_recompiler/backend/spirv/spirv_emit_context.h"
#include "shader_recompiler/ir/microinstruction.h"

namespace Shader::Backend::SPIRV {

// R of the bindless index when the CPU read it: its bits travel in PushData::xoffset, which only the
// graphics path uses, so compute dispatches can reuse the slot.
static Id EmitBindlessRValue(EmitContext& ctx) {
    const Id f32_ptr = ctx.OpAccessChain(ctx.TypePointer(spv::StorageClass::PushConstant, ctx.F32[1]),
                                         ctx.push_data_block,
                                         ctx.ConstU32(PushData::XOffsetIndex));
    return ctx.OpBitcast(ctx.U32[1], ctx.OpLoad(ctx.F32[1], f32_ptr));
}

// Index of the bindless array for one access: the chain from the IR, computed in the shader.
static Id ComputeBindlessIndex(EmitContext& ctx, const Info::BindlessImageRecipe& recipe,
                                 u32 recipe_idx, bool is_storage) {
    static std::mutex log_mutex;
    static std::unordered_set<u64> logged_pgms;
    {
        std::scoped_lock lock{log_mutex};
        if (logged_pgms.insert(ctx.info.pgm_hash).second) {
            std::printf("SHARP_INDEX pgm=%#018llx m1=%u c2=%u m2=%u s=%u\n",
                        static_cast<unsigned long long>(ctx.info.pgm_hash), recipe.m1, recipe.c2,
                        recipe.m2, recipe.s);
        }
    }
    const Id r_id = recipe.r_from_memory
                        ? EmitBindlessRValue(ctx)
                        : EmitReadConstBuffer(ctx, recipe.r_buffer_handle, ctx.ConstU32(recipe.r_offset));
    const Id w_id = EmitGetAttributeU32(ctx, IR::Attribute::WorkgroupId, recipe.workgroup_comp);
    const Id add1 = ctx.OpIAdd(ctx.U32[1], r_id, w_id);
    const Id mul1 = ctx.OpIMul(ctx.U32[1], add1, ctx.ConstU32(recipe.m1));
    const Id add2 = ctx.OpIAdd(ctx.U32[1], mul1, ctx.ConstU32(recipe.c2));
    const Id mul2 = ctx.OpIMul(ctx.U32[1], add2, ctx.ConstU32(recipe.m2));
    const Id index_id = ctx.OpShiftRightLogical(ctx.U32[1], mul2, ctx.ConstU32(recipe.s));
    const Id local_slot =
        ctx.OpBitwiseAnd(ctx.U32[1], index_id, ctx.ConstU32(Info::BindlessSlotsPerRecipe - 1));
    const u32 base_slot = is_storage ? 0u : recipe_idx * Info::BindlessSlotsPerRecipe;
    const Id slot =
        base_slot > 0 ? ctx.OpIAdd(ctx.U32[1], local_slot, ctx.ConstU32(base_slot)) : local_slot;
    ctx.Decorate(slot, spv::Decoration::NonUniform);
    return slot;
}

// Slot of the bindless array for one access: from the chain (recipe) or from the shader's own value.
// Invalid when the value form has no BindlessImageIndex in front of this access.
static Id BindlessSlot(EmitContext& ctx, const Info::BindlessImageRecipe& recipe, u32 image_idx,
                       bool is_storage) {
    if (!recipe.index_is_value) {
        const s32 found = ctx.info.FindBindlessImageRecipeIndex(image_idx);
        const u32 recipe_idx = found >= 0 ? static_cast<u32>(found) : 0u;
        return ComputeBindlessIndex(ctx, recipe, recipe_idx, is_storage);
    }
    const auto it = ctx.bindless_index_by_image.find(image_idx);
    if (it == ctx.bindless_index_by_image.end()) {
        return {};
    }
    static std::mutex value_log_mutex;
    static std::unordered_set<u64> value_logged_pgms;
    {
        std::scoped_lock lock{value_log_mutex};
        if (value_logged_pgms.insert(ctx.info.pgm_hash).second) {
            std::printf("SHARP_INDEX_VALUE pgm=%#018llx base_dw=%u stride_dw=%u\n",
                        static_cast<unsigned long long>(ctx.info.pgm_hash), recipe.table_base_dw,
                        recipe.table_stride_dw);
        }
    }
    return it->second;
}

void EmitBindlessImageIndex(EmitContext& ctx, u32 image_binding, Id index) {
    if (!Sirit::ValidId(ctx.bindless_images_id) && !Sirit::ValidId(ctx.bindless_storage_id)) {
        return;
    }
    const s32 recipe_idx = ctx.info.FindBindlessImageRecipeIndex(image_binding);
    if (recipe_idx < 0) {
        return;
    }
    const bool is_storage =
        image_binding < ctx.images.size() && ctx.images[image_binding].is_storage;
    // A fresh Id per access, clamped to the partition size, so the NonUniform decoration is not
    // repeated on a value shared by several accesses and a bad slot cannot leave the array.
    const Id local_slot =
        ctx.OpBitwiseAnd(ctx.U32[1], index, ctx.ConstU32(Info::BindlessSlotsPerRecipe - 1));
    const u32 base_slot =
        is_storage ? 0u : static_cast<u32>(recipe_idx) * Info::BindlessSlotsPerRecipe;
    const Id slot =
        base_slot > 0 ? ctx.OpIAdd(ctx.U32[1], local_slot, ctx.ConstU32(base_slot)) : local_slot;
    ctx.Decorate(slot, spv::Decoration::NonUniform);
    ctx.bindless_index_by_image[image_binding] = slot;
}

static Id LoadImage(EmitContext& ctx, u32 handle) {
    const u32 image_idx = handle & 0xFFFF;
    const auto& texture = ctx.images[image_idx];
    if (!texture.is_storage && Sirit::ValidId(ctx.bindless_images_id) &&
        texture.image_type.value == ctx.bindless_image_type.value) {
        if (const auto* recipe = ctx.info.FindBindlessImageRecipe(image_idx)) {
            const Id index_id = BindlessSlot(ctx, *recipe, image_idx, false);
            if (Sirit::ValidId(index_id)) {
                const Id ptr_type =
                    ctx.TypePointer(spv::StorageClass::UniformConstant, texture.image_type);
                const Id img_ptr =
                    ctx.OpAccessChain(ptr_type, ctx.bindless_images_id, std::array{index_id});
                ctx.Decorate(img_ptr, spv::Decoration::NonUniform);
                return ctx.OpLoad(texture.image_type, img_ptr);
            }
        }
    }
    return ctx.OpLoad(texture.image_type, texture.id);
}

// Pointer to the storage-array element for a written image, or an invalid Id when this access keeps
// the existing per-binding path (no recipe, LOD fallback in use, or a different image type).
static Id StorageBindlessPtr(EmitContext& ctx, u32 handle, bool lod_fallback) {
    const u32 image_idx = handle & 0xFFFF;
    const auto& texture = ctx.images[image_idx];
    if (!texture.is_storage || lod_fallback || !Sirit::ValidId(ctx.bindless_storage_id) ||
        texture.image_type.value != ctx.bindless_storage_type.value) {
        return {};
    }
    const Info::BindlessImageRecipe* st_recipe = nullptr;
    for (const auto& r : ctx.info.bindless_image_recipes) {
        if (r.image_binding < ctx.images.size() && ctx.images[r.image_binding].is_storage) {
            st_recipe = &r;
            break;
        }
    }
    if (!st_recipe || st_recipe->image_binding != image_idx) {
        return {};
    }
    const Id index_id = BindlessSlot(ctx, *st_recipe, image_idx, true);
    if (!Sirit::ValidId(index_id)) {
        return {};
    }
    const Id ptr_type = ctx.TypePointer(spv::StorageClass::UniformConstant, texture.image_type);
    const Id img_ptr = ctx.OpAccessChain(ptr_type, ctx.bindless_storage_id, std::array{index_id});
    ctx.Decorate(img_ptr, spv::Decoration::NonUniform);
    return img_ptr;
}

struct ImageOperands {
    void Add(spv::ImageOperandsMask new_mask, Id value) {
        if (!Sirit::ValidId(value)) {
            return;
        }
        mask = static_cast<spv::ImageOperandsMask>(static_cast<u32>(mask) |
                                                   static_cast<u32>(new_mask));
        operands.push_back(value);
    }
    void Add(spv::ImageOperandsMask new_mask, Id value1, Id value2) {
        mask = static_cast<spv::ImageOperandsMask>(static_cast<u32>(mask) |
                                                   static_cast<u32>(new_mask));
        operands.push_back(value1);
        operands.push_back(value2);
    }

    void AddOffset(EmitContext& ctx, const IR::Value& offset,
                   bool can_use_runtime_offsets = false) {
        if (offset.IsEmpty()) {
            return;
        }
        if (offset.IsImmediate()) {
            const s32 operand = offset.U32();
            Add(spv::ImageOperandsMask::ConstOffset, ctx.ConstS32(operand));
            return;
        }
        IR::Inst* const inst{offset.Inst()};
        if (inst->AreAllArgsImmediates()) {
            switch (inst->GetOpcode()) {
            case IR::Opcode::CompositeConstructU32x2:
                Add(spv::ImageOperandsMask::ConstOffset,
                    ctx.ConstS32(static_cast<s32>(inst->Arg(0).U32()),
                                 static_cast<s32>(inst->Arg(1).U32())));
                return;
            case IR::Opcode::CompositeConstructU32x3:
                Add(spv::ImageOperandsMask::ConstOffset,
                    ctx.ConstS32(static_cast<s32>(inst->Arg(0).U32()),
                                 static_cast<s32>(inst->Arg(1).U32()),
                                 static_cast<s32>(inst->Arg(2).U32())));
                return;
            default:
                break;
            }
        }
        if (can_use_runtime_offsets) {
            Add(spv::ImageOperandsMask::Offset, ctx.Def(offset));
        } else {
            LOG_WARNING(Render_Vulkan,
                        "Runtime offset provided to unsupported image sample instruction");
        }
    }

    void AddDerivatives(EmitContext& ctx, Id derivatives_dx, Id derivatives_dy) {
        if (!Sirit::ValidId(derivatives_dx) || !Sirit::ValidId(derivatives_dy)) {
            return;
        }
        Add(spv::ImageOperandsMask::Grad, derivatives_dx, derivatives_dy);
    }

    spv::ImageOperandsMask mask{};
    boost::container::static_vector<Id, 4> operands;
};

Id EmitImageHandle(EmitContext& ctx, Id, Id) {
    UNREACHABLE_MSG("Unreachable instruction");
}

Id EmitImageSampleRaw(EmitContext& ctx, IR::Inst* inst, u32 handle, Id address1, Id address2,
                      Id address3, Id address4) {
    UNREACHABLE_MSG("Unreachable instruction");
}

Id EmitImageSampleImplicitLod(EmitContext& ctx, IR::Inst* inst, u32 handle, Id coords, Id bias,
                              const IR::Value& offset) {
    const auto& texture = ctx.images[handle & 0xFFFF];
    const Id image = LoadImage(ctx, handle);
    const Id result_type = texture.data_types->Get(4);
    const Id sampler = ctx.OpLoad(ctx.sampler_type, ctx.samplers[handle >> 16]);
    const Id sampled_image = ctx.OpSampledImage(texture.sampled_type, image, sampler);
    ImageOperands operands;
    operands.Add(spv::ImageOperandsMask::Bias, bias);
    operands.AddOffset(ctx, offset);
    const Id sample = ctx.OpImageSampleImplicitLod(result_type, sampled_image, coords,
                                                   operands.mask, operands.operands);
    return texture.is_integer ? ctx.OpBitcast(ctx.F32[4], sample) : sample;
}

Id EmitImageSampleExplicitLod(EmitContext& ctx, IR::Inst* inst, u32 handle, Id coords, Id lod,
                              const IR::Value& offset) {
    const auto& texture = ctx.images[handle & 0xFFFF];
    const Id image = LoadImage(ctx, handle);
    const Id result_type = texture.data_types->Get(4);
    const Id sampler = ctx.OpLoad(ctx.sampler_type, ctx.samplers[handle >> 16]);
    const Id sampled_image = ctx.OpSampledImage(texture.sampled_type, image, sampler);
    ImageOperands operands;
    operands.Add(spv::ImageOperandsMask::Lod, lod);
    operands.AddOffset(ctx, offset);
    const Id sample = ctx.OpImageSampleExplicitLod(result_type, sampled_image, coords,
                                                   operands.mask, operands.operands);
    return texture.is_integer ? ctx.OpBitcast(ctx.F32[4], sample) : sample;
}

Id EmitImageSampleDrefImplicitLod(EmitContext& ctx, IR::Inst* inst, u32 handle, Id coords, Id dref,
                                  Id bias, const IR::Value& offset) {
    const auto& texture = ctx.images[handle & 0xFFFF];
    const Id image = LoadImage(ctx, handle);
    const Id result_type = texture.data_types->Get(1);
    const Id sampler = ctx.OpLoad(ctx.sampler_type, ctx.samplers[handle >> 16]);
    const Id sampled_image = ctx.OpSampledImage(texture.sampled_type, image, sampler);
    ImageOperands operands;
    operands.Add(spv::ImageOperandsMask::Bias, bias);
    operands.AddOffset(ctx, offset);
    const Id sample = ctx.OpImageSampleDrefImplicitLod(result_type, sampled_image, coords, dref,
                                                       operands.mask, operands.operands);
    const Id sample_typed = texture.is_integer ? ctx.OpBitcast(ctx.F32[1], sample) : sample;
    return ctx.OpCompositeConstruct(ctx.F32[4], sample_typed, ctx.f32_zero_value,
                                    ctx.f32_zero_value, ctx.f32_zero_value);
}

Id EmitImageSampleDrefExplicitLod(EmitContext& ctx, IR::Inst* inst, u32 handle, Id coords, Id dref,
                                  Id lod, const IR::Value& offset) {
    const auto& texture = ctx.images[handle & 0xFFFF];
    const Id image = LoadImage(ctx, handle);
    const Id result_type = texture.data_types->Get(1);
    const Id sampler = ctx.OpLoad(ctx.sampler_type, ctx.samplers[handle >> 16]);
    const Id sampled_image = ctx.OpSampledImage(texture.sampled_type, image, sampler);
    ImageOperands operands;
    operands.Add(spv::ImageOperandsMask::Lod, lod);
    operands.AddOffset(ctx, offset);
    const Id sample = ctx.OpImageSampleDrefExplicitLod(result_type, sampled_image, coords, dref,
                                                       operands.mask, operands.operands);
    const Id sample_typed = texture.is_integer ? ctx.OpBitcast(ctx.F32[1], sample) : sample;
    return ctx.OpCompositeConstruct(ctx.F32[4], sample_typed, ctx.f32_zero_value,
                                    ctx.f32_zero_value, ctx.f32_zero_value);
}

Id EmitImageGather(EmitContext& ctx, IR::Inst* inst, u32 handle, Id coords,
                   const IR::Value& offset) {
    const auto& texture = ctx.images[handle & 0xFFFF];
    const Id image = LoadImage(ctx, handle);
    const Id result_type = texture.data_types->Get(4);
    const Id sampler = ctx.OpLoad(ctx.sampler_type, ctx.samplers[handle >> 16]);
    const Id sampled_image = ctx.OpSampledImage(texture.sampled_type, image, sampler);
    const u32 comp = inst->Flags<IR::TextureInstInfo>().gather_comp.Value();
    ImageOperands operands;
    operands.AddOffset(ctx, offset, true);
    const Id texels = ctx.OpImageGather(result_type, sampled_image, coords, ctx.ConstU32(comp),
                                        operands.mask, operands.operands);
    return texture.is_integer ? ctx.OpBitcast(ctx.F32[4], texels) : texels;
}

Id EmitImageGatherDref(EmitContext& ctx, IR::Inst* inst, u32 handle, Id coords,
                       const IR::Value& offset, Id dref) {
    const auto& texture = ctx.images[handle & 0xFFFF];
    const Id image = LoadImage(ctx, handle);
    const Id result_type = texture.data_types->Get(4);
    const Id sampler = ctx.OpLoad(ctx.sampler_type, ctx.samplers[handle >> 16]);
    const Id sampled_image = ctx.OpSampledImage(texture.sampled_type, image, sampler);
    ImageOperands operands;
    operands.AddOffset(ctx, offset, true);
    const Id texels = ctx.OpImageDrefGather(result_type, sampled_image, coords, dref, operands.mask,
                                            operands.operands);
    return texture.is_integer ? ctx.OpBitcast(ctx.F32[4], texels) : texels;
}

Id EmitImageQueryDimensions(EmitContext& ctx, IR::Inst* inst, u32 handle, Id lod, bool has_mips) {
    const auto& texture = ctx.images[handle & 0xFFFF];
    const Id image = LoadImage(ctx, handle);
    const auto sharp = ctx.info.images[handle & 0xFFFF].GetSharp(ctx.info);
    const Id zero = ctx.u32_zero_value;
    const auto mips{[&] { return has_mips ? ctx.OpImageQueryLevels(ctx.U32[1], image) : zero; }};
    const bool uses_lod{texture.view_type != AmdGpu::ImageType::Color2DMsaa && !texture.is_storage};
    const auto query{[&](Id type) {
        return uses_lod ? ctx.OpImageQuerySizeLod(type, image, lod)
                        : ctx.OpImageQuerySize(type, image);
    }};
    switch (texture.view_type) {
    case AmdGpu::ImageType::Color1D:
        return ctx.OpCompositeConstruct(ctx.U32[4], query(ctx.U32[1]), zero, zero, mips());
    case AmdGpu::ImageType::Color1DArray:
    case AmdGpu::ImageType::Color2D:
    case AmdGpu::ImageType::Color2DMsaa:
        return ctx.OpCompositeConstruct(ctx.U32[4], query(ctx.U32[2]), zero, mips());
    case AmdGpu::ImageType::Color2DArray:
    case AmdGpu::ImageType::Color3D:
        return ctx.OpCompositeConstruct(ctx.U32[4], query(ctx.U32[3]), mips());
    default:
        UNREACHABLE_MSG("SPIR-V Instruction");
    }
}

Id EmitImageQueryLod(EmitContext& ctx, IR::Inst* inst, u32 handle, Id coords) {
    const auto& texture = ctx.images[handle & 0xFFFF];
    const Id image = LoadImage(ctx, handle);
    const Id sampler = ctx.OpLoad(ctx.sampler_type, ctx.samplers[handle >> 16]);
    const Id sampled_image = ctx.OpSampledImage(texture.sampled_type, image, sampler);
    const Id zero{ctx.f32_zero_value};
    return ctx.OpImageQueryLod(ctx.F32[2], sampled_image, coords);
}

Id EmitImageGradient(EmitContext& ctx, IR::Inst* inst, u32 handle, Id coords, Id derivatives_dx,
                     Id derivatives_dy, const IR::Value& offset, const IR::Value& lod_clamp) {
    const auto& texture = ctx.images[handle & 0xFFFF];
    const Id image = LoadImage(ctx, handle);
    const Id result_type = texture.data_types->Get(4);
    const Id sampler = ctx.OpLoad(ctx.sampler_type, ctx.samplers[handle >> 16]);
    const Id sampled_image = ctx.OpSampledImage(texture.sampled_type, image, sampler);
    ImageOperands operands;
    operands.AddDerivatives(ctx, derivatives_dx, derivatives_dy);
    operands.AddOffset(ctx, offset);
    const Id sample = ctx.OpImageSampleExplicitLod(result_type, sampled_image, coords,
                                                   operands.mask, operands.operands);
    return texture.is_integer ? ctx.OpBitcast(ctx.F32[4], sample) : sample;
}

Id EmitImageRead(EmitContext& ctx, IR::Inst* inst, u32 handle, Id coords, Id lod, Id ms) {
    const auto& texture = ctx.images[handle & 0xFFFF];
    const Id color_type = texture.data_types->Get(4);
    ImageOperands operands;
    Id texel;
    if (!texture.is_storage) {
        const Id image = LoadImage(ctx, handle);
        if (texture.view_type == AmdGpu::ImageType::Color2DMsaa) {
            // GCN hardware wraps out-of-range MSAA sample indices
            if (Sirit::ValidId(ms)) {
                const Id sample_count = ctx.OpImageQuerySamples(ctx.U32[1], image);
                const Id wrapped_ms = ctx.OpUMod(ctx.U32[1], ms, sample_count);
                operands.Add(spv::ImageOperandsMask::Sample, wrapped_ms);
            }
        } else {
            if (Sirit::ValidId(ms)) {
                LOG_ERROR(Render_Recompiler, "image is not MS but ms operand is provided");
            }
            operands.Add(spv::ImageOperandsMask::Lod, lod);
            operands.Add(spv::ImageOperandsMask::Sample, ms);
        }
        texel = ctx.OpImageFetch(color_type, image, coords, operands.mask, operands.operands);
    } else {
        const bool lod_fallback = Sirit::ValidId(lod) && !ctx.profile.supports_image_load_store_lod;
        const Id bindless_ptr = StorageBindlessPtr(ctx, handle, lod_fallback);
        Id image_ptr = Sirit::ValidId(bindless_ptr) ? bindless_ptr : texture.id;
        if (ctx.profile.supports_image_load_store_lod) {
            operands.Add(spv::ImageOperandsMask::Lod, lod);
        } else if (Sirit::ValidId(lod)) {
#if 1
            // It's confusing what interactions will cause this code path so leave it as
            // unreachable until a case is found.
            // Normally IMAGE_LOAD_MIP should translate -> OpImageFetch
            UNREACHABLE_MSG("Unsupported ImageRead with Lod");
#else
            LOG_WARNING(Render, "Fallback for ImageRead with LOD");
            ASSERT(texture.mip_fallback_mode == MipStorageFallbackMode::DynamicIndex);
            const Id single_image_ptr_type =
                ctx.TypePointer(spv::StorageClass::UniformConstant, texture.image_type);
            image_ptr = ctx.OpAccessChain(single_image_ptr_type, image_ptr, std::array{lod});
#endif
        }
        const Id image = ctx.OpLoad(texture.image_type, image_ptr);
        texel = ctx.OpImageRead(color_type, image, coords, operands.mask, operands.operands);
    }
    return texture.is_integer ? ctx.OpBitcast(ctx.F32[4], texel) : texel;
}

void EmitImageWrite(EmitContext& ctx, IR::Inst* inst, u32 handle, Id coords, Id lod, Id ms,
                    Id color) {
    const auto& texture = ctx.images[handle & 0xFFFF];
    const bool lod_fallback = Sirit::ValidId(lod) && !ctx.profile.supports_image_load_store_lod;
    const Id bindless_ptr = StorageBindlessPtr(ctx, handle, lod_fallback);
    Id image_ptr = Sirit::ValidId(bindless_ptr) ? bindless_ptr : texture.id;
    const Id color_type = texture.data_types->Get(4);
    ImageOperands operands;
    operands.Add(spv::ImageOperandsMask::Sample, ms);
    if (ctx.profile.supports_image_load_store_lod) {
        operands.Add(spv::ImageOperandsMask::Lod, lod);
    } else if (Sirit::ValidId(lod)) {
        LOG_WARNING(Render, "Fallback for ImageWrite with LOD");
        ASSERT(texture.mip_fallback_mode == MipStorageFallbackMode::DynamicIndex);
        const u32 max_idx = texture.num_bindings > 0u ? (texture.num_bindings - 1u) : 0u;
        const Id safe_lod = ctx.OpUMin(ctx.U32[1], lod, ctx.ConstU32(max_idx));
        const Id single_image_ptr_type =
            ctx.TypePointer(spv::StorageClass::UniformConstant, texture.image_type);
        image_ptr = ctx.OpAccessChain(single_image_ptr_type, image_ptr, std::array{safe_lod});
    }
    const Id image = ctx.OpLoad(texture.image_type, image_ptr);
    Id texel = texture.is_integer ? ctx.OpBitcast(color_type, color) : color;
    if (!texture.is_integer) {
        static const bool sanitize = [] {
            const char* env = std::getenv("GOW3_IMAGE_WRITE_SANITIZE");
            return !env || env[0] != '0';
        }();
        if (sanitize) {
            const Id f32_min = ctx.ConstF32(-65504.f);
            const Id f32_max = ctx.ConstF32(65504.f);
            const Id f32_zero = ctx.ConstF32(0.f);
            std::array<Id, 4> sanitized{};
            for (u32 i = 0; i < 4; ++i) {
                const Id c = ctx.OpCompositeExtract(ctx.F32[1], color, i);
                const Id is_nan = ctx.OpIsNan(ctx.U1[1], c);
                const Id clamped = ctx.OpFClamp(ctx.F32[1], c, f32_min, f32_max);
                sanitized[i] = ctx.OpSelect(ctx.F32[1], is_nan, f32_zero, clamped);
            }
            texel = ctx.OpCompositeConstruct(ctx.F32[4], sanitized[0], sanitized[1], sanitized[2],
                                             sanitized[3]);
        }
    }
    ctx.OpImageWrite(image, coords, texel, operands.mask, operands.operands);
}

Id EmitCubeFaceIndex(EmitContext& ctx, IR::Inst* inst, Id cube_coords) {
    if (ctx.profile.supports_native_cube_calc) {
        return ctx.OpCubeFaceIndexAMD(ctx.F32[1], cube_coords);
    } else {
        UNREACHABLE_MSG("SPIR-V Instruction");
    }
}

} // namespace Shader::Backend::SPIRV
