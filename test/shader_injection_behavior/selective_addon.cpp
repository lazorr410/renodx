#include "src/mods/shader.hpp"
#include "selective_fixtures.hpp"

namespace {
namespace shader = renodx::mods::shader;
std::vector<Microsoft::WRL::ComPtr<ID3DBlob>> bytecode;
shader::CustomShaders replacements;
std::array<float, 4> injection = {100.f, 0.f, 0.f, 0.f};
selective_test::Metrics metrics;
bool benchmark_requested = false;

void InspectPipeline(renodx::utils::pipeline::PipelineInfo* info, uint32_t, const reshade::api::pipeline_subobject*) {
  if (info->details.command_scoped) {
    ++metrics.scoped_pipelines;
    metrics.blocked_pipelines += info->details.replacement_blocked;
  } else {
    ++metrics.unrelated_pipelines;
    metrics.unrelated_replacements += info->details.replacement_pipeline.handle != 0;
  }
}

void InspectLayout(reshade::api::device*, uint32_t count, const reshade::api::pipeline_layout_param* params, reshade::api::pipeline_layout) {
  ++metrics.original_layouts;
  for (uint32_t i = 0; i < count; ++i) {
    if (params[i].type == reshade::api::pipeline_layout_param_type::push_constants
        && params[i].push_constants.dx_register_space == 50) ++metrics.original_layout_errors;
  }
}

bool BenchmarkSnapshots(reshade::api::command_list* command_list) {
  if (!benchmark_requested) return true;
  benchmark_requested = false;
  const auto pipeline = renodx::utils::state::GetBoundShaderPipeline(command_list, reshade::api::pipeline_stage::pixel_shader);
  reshade::api::pipeline_layout layout = {};
  renodx::utils::pipeline::GetPipelineInfo(pipeline, [&](const auto& info) { layout = info.layout; });
  LARGE_INTEGER frequency, begin, end;
  QueryPerformanceFrequency(&frequency);
  constexpr unsigned iterations = 2000;
  volatile unsigned successes = 0;
  QueryPerformanceCounter(&begin);
  for (unsigned i = 0; i < iterations; ++i) {
    auto snapshot = renodx::utils::state::GetSnapshot(command_list);
    successes = successes + snapshot.has_value();
  }
  QueryPerformanceCounter(&end);
  metrics.full_snapshot_ns = double(end.QuadPart - begin.QuadPart) * 1e9 / frequency.QuadPart / iterations;
  renodx::utils::state::D3D12RootSnapshot snapshot;
  QueryPerformanceCounter(&begin);
  for (unsigned i = 0; i < iterations; ++i) {
    successes = successes + renodx::utils::state::CaptureD3D12RootSnapshot(command_list, layout, pipeline, false, &snapshot);
  }
  QueryPerformanceCounter(&end);
  metrics.root_snapshot_ns = double(end.QuadPart - begin.QuadPart) * 1e9 / frequency.QuadPart / iterations;
  metrics.snapshot_iterations = (successes == iterations * 2 ? iterations : 0);
  metrics.compact_root_arguments = std::popcount(snapshot.known_arguments);
  return true;
}
}  // namespace

extern "C" __declspec(dllexport) void SetSelectiveTestEnabled(bool value) {
  for (const auto& [hash, replacement] : replacements) {
    shader::custom_shaders.modify_if(hash, [&](auto& entry) {
      if (value) entry.second.on_replace = nullptr;
      else entry.second.on_replace = [](reshade::api::command_list*) { return false; };
    });
  }
}
extern "C" __declspec(dllexport) void BenchmarkSelectiveSnapshots() { benchmark_requested = true; }
extern "C" __declspec(dllexport) void SetSelectiveProfiling(bool enabled) {
  shader::profile_selective_pipeline_injection.store(enabled);
}
extern "C" __declspec(dllexport) selective_test::Metrics GetSelectiveTestMetrics() {
  auto result = metrics;
  shader::selective_layouts.for_each([&](const auto& entry) { result.private_layouts += entry.second->layout.handle != 0; });
  result.retained_pipelines = static_cast<unsigned>(shader::selective_pipeline_layouts.size());
  {
    const std::shared_lock lock(shader::selective_profile_mutex);
    for (const auto& [device, window] : shader::selective_profile_windows) {
      for (size_t index = 0; index <= window.shader_count; ++index) {
        const auto& sample = (index == window.shader_count ? window.overflow : window.shaders[index]);
        result.profile_attempts += sample.attempts;
        result.profile_applied += sample.applied;
        result.profile_restores += sample.restores;
        result.profile_ticks += sample.prepare_ticks + sample.restore_ticks;
      }
    }
  }
  return result;
}
extern "C" __declspec(dllexport) constexpr const char* NAME = "RenoDX Selective Injection Test";
extern "C" __declspec(dllexport) constexpr const char* DESCRIPTION = "Private DX12 layout GPU regression test";

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH) {
    if (!reshade::register_addon(module)) return FALSE;
    for (const auto* stage : {"cs_5_1", "ps_5_1"}) {
      const auto* entry = (stage[0] == 'c' ? "CSMain" : "PSMain");
      for (const auto* variant : {"0", "2"}) {
        auto original = selective_test::Compile(entry, stage, false, variant);
        auto replacement = selective_test::Compile(entry, stage, true, variant);
        const auto hash = renodx::utils::hash::ComputeCRC32(
            static_cast<const uint8_t*>(original->GetBufferPointer()), original->GetBufferSize());
        replacements.emplace(hash, shader::CustomShader{
            .crc32 = hash,
            .code = {static_cast<const uint8_t*>(replacement->GetBufferPointer()), replacement->GetBufferSize()},
          .on_draw = BenchmarkSnapshots,
        });
        bytecode.push_back(std::move(replacement));
      }
    }
    shader::use_selective_pipeline_injection = true;
    shader::allow_multiple_push_constants = true;
    shader::expected_constant_buffer_index = 13;
    shader::expected_constant_buffer_space = 50;
    shader::on_create_pipeline_layout = [](auto*, auto params) {
      if (params.size() >= 20) return false;
      // Fault injection: only the private owned copy gets an overlapping SRV.
      // The application root signature remains legal and must keep working.
      if (params.size() > 5 && params[5].type == reshade::api::pipeline_layout_param_type::push_constants
          && params[5].push_constants.dx_register_space == 7) {
        params[2].push_descriptors.dx_register_index = 1;
      }
      return true;
    };
    renodx::utils::state::use_snapshot = true;
    shader::Use(reason, replacements, &injection);
    renodx::utils::pipeline::RegisterOnInitCallback(InspectPipeline);
    reshade::register_event<reshade::addon_event::init_pipeline_layout>(InspectLayout);
  } else if (reason == DLL_PROCESS_DETACH) {
    reshade::unregister_event<reshade::addon_event::init_pipeline_layout>(InspectLayout);
    renodx::utils::pipeline::UnregisterOnInitCallback(InspectPipeline);
    shader::Use(reason, replacements, &injection);
    reshade::unregister_addon(module);
  }
  return TRUE;
}