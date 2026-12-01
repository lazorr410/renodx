#include "src/games/ue-extended/baked/runtime.hpp"

namespace {
namespace baked = renodx::games::ue_extended::baked;
std::vector<uint8_t> replacement_code;
}

// Test-only quiescent registration: first create/store a native PSO, then enable
// the immutable replacement map before reloading the pipeline library.
extern "C" __declspec(dllexport) void ConfigureBakedTest(const uint8_t* original, size_t original_size,
                                                        const uint8_t* replacement, size_t replacement_size) {
  replacement_code.assign(replacement, replacement + replacement_size);
  baked::replacements.emplace(renodx::utils::hash::ComputeCRC32(original, original_size), replacement_code);
}
extern "C" __declspec(dllexport) size_t BakedFallbackCount() {
  const std::shared_lock lock(baked::pipeline_mutex);
  return baked::cached_pipelines.size();
}
extern "C" __declspec(dllexport) constexpr const char* NAME = "Baked HDR Test";
extern "C" __declspec(dllexport) constexpr const char* DESCRIPTION = "Creation and cached PSO replacement test";
BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH && !reshade::register_addon(module)) return FALSE;
  baked::Use(reason);
  if (reason == DLL_PROCESS_DETACH) reshade::unregister_addon(module);
  return TRUE;
}