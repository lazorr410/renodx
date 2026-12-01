#pragma once

#include <d3dcompiler.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstring>
#include <stdexcept>

namespace selective_test {

inline constexpr char SOURCE[] = R"(
cbuffer OriginalConstants : register(b1) { uint destination; float first; float second; float padding; };
cbuffer OriginalBuffer : register(b0) { float buffer_value; };
StructuredBuffer<float> root_input : register(t0);
StructuredBuffer<float> table_input : register(t1);
RWStructuredBuffer<float> output_buffer : register(u0);
#if INJECTED
cbuffer Injected : register(b13, space50) { float addition; float3 unused; };
#endif
float Value() {
  float value = first + second + buffer_value + root_input[0] + table_input[0] + VARIANT;
#if INJECTED
  value += addition;
#endif
  return value;
}
[numthreads(1, 1, 1)] void CSMain() { output_buffer[destination] = Value(); }
float PSMain() : SV_Target { float value = Value(); output_buffer[destination] = value; return value; }
float4 VSMain(uint id : SV_VertexID) : SV_Position {
  return float4(id == 2 ? 3 : -1, id == 1 ? 3 : -1, 0, 1);
}
)";

inline Microsoft::WRL::ComPtr<ID3DBlob> Compile(const char* entry, const char* target, bool injected, const char* variant) {
  const D3D_SHADER_MACRO macros[] = {{"INJECTED", injected ? "1" : "0"}, {"VARIANT", variant}, {nullptr, nullptr}};
  Microsoft::WRL::ComPtr<ID3DBlob> shader;
  Microsoft::WRL::ComPtr<ID3DBlob> errors;
  if (FAILED(D3DCompile(SOURCE, std::strlen(SOURCE), nullptr, macros, nullptr, entry, target,
                       D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &shader, &errors))) {
    if (errors) std::fprintf(stderr, "%s\n", static_cast<const char*>(errors->GetBufferPointer()));
    throw std::runtime_error("fixture compilation failed");
  }
  return shader;
}

struct Metrics {
  unsigned original_layouts = 0;
  unsigned original_layout_errors = 0;
  unsigned unrelated_pipelines = 0;
  unsigned unrelated_replacements = 0;
  unsigned scoped_pipelines = 0;
  unsigned blocked_pipelines = 0;
  unsigned private_layouts = 0;
  unsigned retained_pipelines = 0;
  double full_snapshot_ns = 0;
  double root_snapshot_ns = 0;
  unsigned snapshot_iterations = 0;
  unsigned compact_root_arguments = 0;
  uint64_t profile_attempts = 0;
  uint64_t profile_applied = 0;
  uint64_t profile_restores = 0;
  uint64_t profile_ticks = 0;
};

}  // namespace selective_test