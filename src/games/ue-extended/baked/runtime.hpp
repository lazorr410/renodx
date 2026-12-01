/*
 * Copyright (C) 2026 Carlos Lopez
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <Windows.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <include/reshade.hpp>

#include "../../../utils/hash.hpp"

namespace renodx::games::ue_extended::baked {

struct CachedPipeline {
  reshade::api::device* device = nullptr;
  reshade::api::pipeline replacement = {0u};
};

inline std::shared_mutex replacements_mutex;
inline std::unordered_map<uint32_t, std::vector<uint8_t>> replacements;
inline std::unordered_set<uint32_t> known_hashes;
inline std::function<std::optional<std::vector<uint8_t>>(reshade::api::device*, uint32_t)> on_missing_shader;

inline std::shared_mutex pipeline_mutex;
inline std::unordered_map<uint64_t, CachedPipeline> cached_pipelines;
inline std::atomic_size_t cached_pipeline_count = 0u;
inline std::atomic_size_t replaced_pipeline_count = 0u;
inline std::atomic_size_t on_demand_compiled_count = 0u;

namespace internal {

inline bool attached = false;
inline thread_local bool creating_fallback = false;
inline thread_local bool replaced_in_create = false;
inline thread_local bool rebinding_pipeline = false;

struct ScopedFlag {
  bool* flag = nullptr;
  explicit ScopedFlag(bool* target) : flag(target) { *flag = true; }
  ~ScopedFlag() { *flag = false; }
  ScopedFlag(const ScopedFlag&) = delete;
  ScopedFlag& operator=(const ScopedFlag&) = delete;
};

inline bool IsTargetShaderSubobject(reshade::api::pipeline_subobject_type type) {
  switch (type) {
    case reshade::api::pipeline_subobject_type::vertex_shader:
    case reshade::api::pipeline_subobject_type::pixel_shader:
    case reshade::api::pipeline_subobject_type::compute_shader:
      return true;
    default:
      return false;
  }
}

inline std::span<const uint8_t> ResolveReplacement(reshade::api::device* device, uint32_t shader_hash) {
  {
    const std::shared_lock lock(replacements_mutex);
    if (const auto it = replacements.find(shader_hash); it != replacements.end()) {
      return {it->second.data(), it->second.size()};
    }
  }

  if (on_missing_shader == nullptr || !known_hashes.contains(shader_hash)) {
    return {};
  }

  auto compiled = on_missing_shader(device, shader_hash);
  if (!compiled.has_value() || compiled->empty()) {
    return {};
  }

  const std::unique_lock lock(replacements_mutex);
  const auto [it, inserted] = replacements.emplace(shader_hash, std::move(*compiled));
  if (inserted) {
    on_demand_compiled_count.fetch_add(1u, std::memory_order_relaxed);
  }
  return {it->second.data(), it->second.size()};
}

inline bool OnCreatePipeline(
    reshade::api::device* device,
    reshade::api::pipeline_layout /*layout*/,
    uint32_t subobject_count,
    const reshade::api::pipeline_subobject* subobjects) {
  replaced_in_create = false;
  if (creating_fallback || subobjects == nullptr) return false;

  bool replaced = false;
  for (uint32_t i = 0u; i < subobject_count; ++i) {
    if (!IsTargetShaderSubobject(subobjects[i].type)) continue;
    auto* desc = static_cast<reshade::api::shader_desc*>(subobjects[i].data);
    if (desc == nullptr || desc->code == nullptr || desc->code_size == 0u) continue;

    const uint32_t shader_hash = renodx::utils::hash::ComputeCRC32(
        static_cast<const uint8_t*>(desc->code),
        desc->code_size);
    const auto replacement = ResolveReplacement(device, shader_hash);
    if (replacement.empty()) continue;

    desc->code = replacement.data();
    desc->code_size = replacement.size();
    desc->entry_point = (device->get_api() == reshade::api::device_api::vulkan ? "main" : nullptr);
    replaced = true;
  }

  if (replaced) {
    replaced_in_create = true;
    replaced_pipeline_count.fetch_add(1u, std::memory_order_relaxed);
  }
  return replaced;
}

inline void OnInitPipeline(
    reshade::api::device* device,
    reshade::api::pipeline_layout layout,
    uint32_t subobject_count,
    const reshade::api::pipeline_subobject* subobjects,
    reshade::api::pipeline pipeline) {
  if (creating_fallback || subobjects == nullptr || pipeline.handle == 0u) return;
  if (replaced_in_create) {
    replaced_in_create = false;
    return;
  }

  std::vector<std::pair<uint32_t, std::span<const uint8_t>>> matches;
  for (uint32_t i = 0u; i < subobject_count; ++i) {
    if (!IsTargetShaderSubobject(subobjects[i].type)) continue;
    const auto* desc = static_cast<const reshade::api::shader_desc*>(subobjects[i].data);
    if (desc == nullptr || desc->code == nullptr || desc->code_size == 0u) continue;

    const uint32_t shader_hash = renodx::utils::hash::ComputeCRC32(
        static_cast<const uint8_t*>(desc->code),
        desc->code_size);
    const auto replacement = ResolveReplacement(device, shader_hash);
    if (replacement.empty()) continue;

    matches.emplace_back(i, replacement);
  }

  if (matches.empty()) return;

  std::vector<reshade::api::pipeline_subobject> cloned_subobjects(subobjects, subobjects + subobject_count);
  std::vector<reshade::api::shader_desc> cloned_descs;
  cloned_descs.reserve(matches.size());
  for (const auto& [index, replacement] : matches) {
    auto desc = *static_cast<const reshade::api::shader_desc*>(subobjects[index].data);
    desc.code = replacement.data();
    desc.code_size = replacement.size();
    desc.entry_point = (device->get_api() == reshade::api::device_api::vulkan ? "main" : nullptr);
    cloned_descs.push_back(desc);
    cloned_subobjects[index].data = &cloned_descs.back();
  }

  reshade::api::pipeline replacement_pipeline = {0u};
  {
    const ScopedFlag guard(&creating_fallback);
    if (!device->create_pipeline(layout, subobject_count, cloned_subobjects.data(), &replacement_pipeline)
        || replacement_pipeline.handle == 0u) {
      return;
    }
  }

  {
    const std::unique_lock lock(pipeline_mutex);
    cached_pipelines[pipeline.handle] = {
        .device = device,
        .replacement = replacement_pipeline,
    };
    cached_pipeline_count.store(cached_pipelines.size(), std::memory_order_release);
  }
  replaced_pipeline_count.fetch_add(1u, std::memory_order_relaxed);
}

inline void OnBindPipeline(
    reshade::api::command_list* cmd_list,
    reshade::api::pipeline_stage stages,
    reshade::api::pipeline pipeline) {
  if (cached_pipeline_count.load(std::memory_order_acquire) == 0u) return;
  if (rebinding_pipeline || pipeline.handle == 0u) return;

  reshade::api::pipeline replacement = {0u};
  {
    const std::shared_lock lock(pipeline_mutex);
    if (const auto it = cached_pipelines.find(pipeline.handle); it != cached_pipelines.end()) {
      replacement = it->second.replacement;
    }
  }
  if (replacement.handle == 0u) return;

  const ScopedFlag guard(&rebinding_pipeline);
  cmd_list->bind_pipeline(stages, replacement);
}

inline void OnDestroyPipeline(reshade::api::device* device, reshade::api::pipeline pipeline) {
  if (cached_pipeline_count.load(std::memory_order_acquire) == 0u) return;
  if (pipeline.handle == 0u) return;

  reshade::api::pipeline replacement = {0u};
  {
    const std::unique_lock lock(pipeline_mutex);
    if (const auto it = cached_pipelines.find(pipeline.handle); it != cached_pipelines.end()) {
      replacement = it->second.replacement;
      cached_pipelines.erase(it);
      cached_pipeline_count.store(cached_pipelines.size(), std::memory_order_release);
    }
  }
  if (replacement.handle != 0u) {
    device->destroy_pipeline(replacement);
  }
}

inline void OnDestroyDevice(reshade::api::device* device) {
  if (cached_pipeline_count.load(std::memory_order_acquire) == 0u) return;

  std::vector<reshade::api::pipeline> stale_replacements;
  {
    const std::unique_lock lock(pipeline_mutex);
    for (auto it = cached_pipelines.begin(); it != cached_pipelines.end();) {
      const auto& [handle, entry] = *it;
      (void)handle;
      if (entry.device == device) {
        stale_replacements.push_back(entry.replacement);
        it = cached_pipelines.erase(it);
      } else {
        ++it;
      }
    }
    cached_pipeline_count.store(cached_pipelines.size(), std::memory_order_release);
  }
  for (const auto replacement : stale_replacements) {
    if (replacement.handle != 0u) {
      device->destroy_pipeline(replacement);
    }
  }
}

}  // namespace internal

inline void Use(DWORD fdw_reason) {
  switch (fdw_reason) {
    case DLL_PROCESS_ATTACH:
      if (internal::attached) return;
      internal::attached = true;
      reshade::register_event<reshade::addon_event::create_pipeline>(internal::OnCreatePipeline);
      reshade::register_event<reshade::addon_event::init_pipeline>(internal::OnInitPipeline);
      reshade::register_event<reshade::addon_event::bind_pipeline>(internal::OnBindPipeline);
      reshade::register_event<reshade::addon_event::destroy_pipeline>(internal::OnDestroyPipeline);
      reshade::register_event<reshade::addon_event::destroy_device>(internal::OnDestroyDevice);
      break;
    case DLL_PROCESS_DETACH:
      if (!internal::attached) return;
      internal::attached = false;
      reshade::unregister_event<reshade::addon_event::create_pipeline>(internal::OnCreatePipeline);
      reshade::unregister_event<reshade::addon_event::init_pipeline>(internal::OnInitPipeline);
      reshade::unregister_event<reshade::addon_event::bind_pipeline>(internal::OnBindPipeline);
      reshade::unregister_event<reshade::addon_event::destroy_pipeline>(internal::OnDestroyPipeline);
      reshade::unregister_event<reshade::addon_event::destroy_device>(internal::OnDestroyDevice);
      break;
  }
}

}  // namespace renodx::games::ue_extended::baked
