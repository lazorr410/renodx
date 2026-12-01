/*
 * Copyright (C) 2026 Carlos Lopez
 * SPDX-License-Identifier: MIT
 */

#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <Windows.h>
#include <compressapi.h>
#include <d3dcompiler.h>
#include <dxcapi.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <include/reshade.hpp>

#include "../../../utils/hash.hpp"
#include "../../../utils/path.hpp"
#include "../shared.h"

namespace renodx::games::ue_extended::baked {

static_assert(
    sizeof(ShaderInjectData) == 35u * sizeof(float),
    "Update baked_config.hlsli generator whenever ShaderInjectData changes.");

inline constexpr std::string_view SWAPCHAIN_PROXY_PS_VIRTUAL_PATH =
    "games/ue-extended/swapchainproxy/swap_chain_proxy_pixel_shader.ps_5_x.hlsl";
inline constexpr std::string_view SWAPCHAIN_PROXY_PS_TARGET = "ps_5_x";
inline constexpr uint32_t MANIFEST_VERSION = 1u;

struct ShaderSourceEntry {
  std::string virtual_path;
  std::string target;
};

struct SourceBundle {
  uint32_t content_crc32 = 0u;
  std::unordered_map<std::string, std::string> virtual_files;
  std::unordered_map<uint32_t, ShaderSourceEntry> shader_entries;
};

struct BakedManifest {
  uint32_t version = MANIFEST_VERSION;
  uint32_t sources_crc32 = 0u;
  reshade::api::device_api device_api = reshade::api::device_api::d3d12;
  bool has_swapchain_proxy = false;
  bool fell_back_vanilla_grain = false;
  ShaderInjectData config = {};
  std::vector<uint32_t> shader_hashes;
};

struct OptimizeSummary {
  bool success = false;
  bool fell_back_vanilla_grain = false;
  size_t compiled_shaders = 0u;
  size_t skipped_noop_shaders = 0u;
  bool compiled_swapchain_proxy = false;
  std::filesystem::path output_dir;
  std::string error_message;
};

namespace compiler_internal {

inline constexpr std::array<uint8_t, 4> BUNDLE_MAGIC = {'R', 'D', 'B', '1'};
inline constexpr size_t BUNDLE_HEADER_SIZE = BUNDLE_MAGIC.size() + sizeof(uint32_t) * 2u;

struct CompilerState {
  std::shared_mutex mutex;
  HMODULE addon_module = nullptr;
  std::optional<SourceBundle> cached_source_bundle;
};

struct CompileWorkerState {
  std::shared_mutex mutex;
  HMODULE fxc_module = nullptr;
  HMODULE dxc_module = nullptr;
};

inline CompilerState state;
inline CompileWorkerState compile_state;
inline std::shared_mutex manifest_mutex;

inline std::string NormalizeVirtualPath(std::string_view raw_path) {
  std::string slashes(raw_path);
  std::ranges::replace(slashes, '\\', '/');
  auto normalized = std::filesystem::path(slashes).lexically_normal().generic_string();
  while (normalized.starts_with("./")) {
    normalized.erase(0u, 2u);
  }
  while (normalized.starts_with('/')) {
    normalized.erase(0u, 1u);
  }
  for (char& ch : normalized) {
    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  }
  return normalized;
}

inline std::span<const uint8_t> LoadEmbeddedResource(HMODULE module, LPCWSTR resource_name) {
  if (module == nullptr) {
    throw std::runtime_error("Addon module handle is not initialized.");
  }
  const HRSRC resource = FindResourceW(module, resource_name, MAKEINTRESOURCEW(10));
  if (resource == nullptr) {
    throw std::runtime_error("Embedded baked resource not found.");
  }
  const DWORD size = SizeofResource(module, resource);
  const HGLOBAL loaded = LoadResource(module, resource);
  if (loaded == nullptr || size == 0u) {
    throw std::runtime_error("Failed to load embedded baked resource.");
  }
  const auto* data = static_cast<const uint8_t*>(LockResource(loaded));
  if (data == nullptr) {
    throw std::runtime_error("Failed to lock embedded baked resource.");
  }
  return {data, static_cast<size_t>(size)};
}

inline std::vector<uint8_t> DecompressBundle(std::span<const uint8_t> compressed_bundle, uint32_t* out_crc32) {
  if (compressed_bundle.size() < BUNDLE_HEADER_SIZE) {
    throw std::runtime_error("Baked resource bundle is truncated.");
  }
  if (std::memcmp(compressed_bundle.data(), BUNDLE_MAGIC.data(), BUNDLE_MAGIC.size()) != 0) {
    throw std::runtime_error("Baked resource bundle has an invalid header.");
  }

  uint32_t uncompressed_size = 0u;
  uint32_t expected_crc32 = 0u;
  std::memcpy(&uncompressed_size, compressed_bundle.data() + 4u, sizeof(uint32_t));
  std::memcpy(&expected_crc32, compressed_bundle.data() + 8u, sizeof(uint32_t));

  DECOMPRESSOR_HANDLE decompressor = nullptr;
  if (!CreateDecompressor(COMPRESS_ALGORITHM_LZMS, nullptr, &decompressor)) {
    throw std::runtime_error(std::format("CreateDecompressor failed ({}).", GetLastError()));
  }

  std::vector<uint8_t> uncompressed(uncompressed_size);
  SIZE_T actual_size = 0u;
  const bool ok = Decompress(
                      decompressor,
                      compressed_bundle.data() + BUNDLE_HEADER_SIZE,
                      compressed_bundle.size() - BUNDLE_HEADER_SIZE,
                      uncompressed.data(),
                      uncompressed.size(),
                      &actual_size)
                  != FALSE;
  const DWORD last_error = GetLastError();
  CloseDecompressor(decompressor);

  if (!ok || actual_size != uncompressed_size) {
    throw std::runtime_error(std::format("Decompress failed ({}).", last_error));
  }

  const uint32_t actual_crc32 = renodx::utils::hash::ComputeCRC32(uncompressed.data(), uncompressed.size());
  if (actual_crc32 != expected_crc32) {
    throw std::runtime_error("Baked resource bundle failed CRC32 verification.");
  }
  if (out_crc32 != nullptr) {
    *out_crc32 = expected_crc32;
  }
  return uncompressed;
}

inline uint32_t ReadU32(std::span<const uint8_t> data, size_t* cursor) {
  if (*cursor + sizeof(uint32_t) > data.size()) {
    throw std::runtime_error("Unexpected end of baked bundle.");
  }
  uint32_t value = 0u;
  std::memcpy(&value, data.data() + *cursor, sizeof(uint32_t));
  *cursor += sizeof(uint32_t);
  return value;
}

inline SourceBundle ParseSourceBundle(std::span<const uint8_t> compressed_bundle) {
  SourceBundle bundle;
  const auto payload = DecompressBundle(compressed_bundle, &bundle.content_crc32);
  size_t cursor = 0u;

  const auto read_string = [&](uint32_t length) -> std::string {
    if (cursor + length > payload.size()) {
      throw std::runtime_error("Unexpected end of baked bundle string.");
    }
    std::string result(reinterpret_cast<const char*>(payload.data() + cursor), length);
    cursor += length;
    return result;
  };

  const uint32_t file_count = ReadU32(payload, &cursor);
  bundle.virtual_files.reserve(file_count);
  for (uint32_t i = 0u; i < file_count; ++i) {
    const uint32_t path_len = ReadU32(payload, &cursor);
    const uint32_t data_len = ReadU32(payload, &cursor);
    const auto path = NormalizeVirtualPath(read_string(path_len));
    auto content = read_string(data_len);
    bundle.virtual_files.emplace(path, std::move(content));
  }

  const uint32_t shader_count = ReadU32(payload, &cursor);
  bundle.shader_entries.reserve(shader_count);
  for (uint32_t i = 0u; i < shader_count; ++i) {
    const uint32_t crc32 = ReadU32(payload, &cursor);
    const uint32_t path_len = ReadU32(payload, &cursor);
    const uint32_t target_len = ReadU32(payload, &cursor);
    auto path = NormalizeVirtualPath(read_string(path_len));
    auto target = read_string(target_len);
    bundle.shader_entries.try_emplace(
        crc32,
        ShaderSourceEntry{
            .virtual_path = std::move(path),
            .target = std::move(target),
        });
  }

  return bundle;
}

class VirtualFxcInclude final : public ID3DInclude {
 public:
  VirtualFxcInclude(
      std::string root_virtual_path,
      const std::unordered_map<std::string, std::string>* virtual_files,
      std::string baked_config_source)
      : root_dir_(std::filesystem::path(root_virtual_path).parent_path().generic_string()),
        virtual_files_(virtual_files),
        baked_config_source_(std::move(baked_config_source)) {}

  HRESULT __stdcall Open(
      D3D_INCLUDE_TYPE /*include_type*/,
      LPCSTR file_name,
      LPCVOID parent_data,
      LPCVOID* out_data,
      UINT* out_bytes) noexcept override {
    *out_data = nullptr;
    *out_bytes = 0u;
    if (file_name == nullptr) return E_INVALIDARG;

    std::string base_dir = root_dir_;
    if (parent_data != nullptr) {
      for (auto it = open_files_.rbegin(); it != open_files_.rend(); ++it) {
        if (it->content->data() == parent_data) {
          base_dir = std::filesystem::path(it->virtual_path).parent_path().generic_string();
          break;
        }
      }
    }

    const auto requested = NormalizeVirtualPath(
        base_dir.empty() ? std::string(file_name) : (base_dir + "/" + file_name));

    std::string_view resolved_content;
    if (requested == "baked_config.hlsli" || requested.ends_with("/baked_config.hlsli")) {
      resolved_content = baked_config_source_;
    } else if (const auto it = virtual_files_->find(requested); it != virtual_files_->end()) {
      resolved_content = it->second;
    } else {
      return E_FAIL;
    }

    auto buffer = std::make_unique<std::string>(resolved_content);
    *out_data = buffer->data();
    *out_bytes = static_cast<UINT>(buffer->size());
    open_files_.push_back({.virtual_path = requested, .content = std::move(buffer)});
    return S_OK;
  }

  HRESULT __stdcall Close(LPCVOID data) noexcept override {
    if (data == nullptr) return S_OK;
    for (auto it = open_files_.rbegin(); it != open_files_.rend(); ++it) {
      if (it->content->data() == data) {
        open_files_.erase(std::next(it).base());
        break;
      }
    }
    return S_OK;
  }

 private:
  struct OpenFile {
    std::string virtual_path;
    std::unique_ptr<std::string> content;
  };

  std::string root_dir_;
  const std::unordered_map<std::string, std::string>* virtual_files_ = nullptr;
  std::string baked_config_source_;
  std::vector<OpenFile> open_files_;
};

class VirtualDxcIncludeHandler final : public IDxcIncludeHandler {
 public:
  VirtualDxcIncludeHandler(
      IDxcLibrary* library,
      const std::unordered_map<std::string, std::string>* virtual_files,
      std::string baked_config_source)
      : library_(library),
        virtual_files_(virtual_files),
        baked_config_source_(std::move(baked_config_source)) {}

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) override {
    if (object == nullptr) return E_POINTER;
    if (riid == __uuidof(IUnknown) || riid == __uuidof(IDxcIncludeHandler)) {
      *object = static_cast<IDxcIncludeHandler*>(this);
      AddRef();
      return S_OK;
    }
    *object = nullptr;
    return E_NOINTERFACE;
  }

  ULONG STDMETHODCALLTYPE AddRef() override {
    return ref_count_.fetch_add(1u, std::memory_order_relaxed) + 1u;
  }

  ULONG STDMETHODCALLTYPE Release() override {
    const ULONG remaining = ref_count_.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
    if (remaining == 0u) {
      delete this;
    }
    return remaining;
  }

  HRESULT STDMETHODCALLTYPE LoadSource(LPCWSTR filename, IDxcBlob** include_source) override {
    if (filename == nullptr || include_source == nullptr) return E_INVALIDARG;
    *include_source = nullptr;

    const std::wstring_view wide_view(filename);
    std::string utf8;
    if (!wide_view.empty()) {
      const int length = WideCharToMultiByte(
          CP_UTF8, 0, wide_view.data(), static_cast<int>(wide_view.size()), nullptr, 0, nullptr, nullptr);
      if (length > 0) {
        utf8.resize(static_cast<size_t>(length));
        WideCharToMultiByte(
            CP_UTF8, 0, wide_view.data(), static_cast<int>(wide_view.size()), utf8.data(), length, nullptr, nullptr);
      }
    }

    const auto requested = NormalizeVirtualPath(utf8);
    std::string_view resolved_content;
    if (requested == "baked_config.hlsli" || requested.ends_with("/baked_config.hlsli")) {
      resolved_content = baked_config_source_;
    } else if (const auto it = virtual_files_->find(requested); it != virtual_files_->end()) {
      resolved_content = it->second;
    } else {
      return E_FAIL;
    }

    IDxcBlobEncoding* blob = nullptr;
    const HRESULT hr = library_->CreateBlobWithEncodingOnHeapCopy(
        resolved_content.data(),
        static_cast<UINT32>(resolved_content.size()),
        CP_UTF8,
        &blob);
    if (FAILED(hr)) return hr;

    *include_source = blob;
    return S_OK;
  }

 private:
  std::atomic<ULONG> ref_count_ = 1u;
  IDxcLibrary* library_ = nullptr;
  const std::unordered_map<std::string, std::string>* virtual_files_ = nullptr;
  std::string baked_config_source_;
};

inline std::string FormatHlslFloat(float value) {
  if (!std::isfinite(value)) return "0.f";
  if (value == 0.f) return "0.f";
  std::string text = std::format("{:.9g}", value);
  if (text.find('.') == std::string::npos
      && text.find('e') == std::string::npos
      && text.find('E') == std::string::npos) {
    text.push_back('.');
  }
  text.push_back('f');
  return text;
}

}  // namespace compiler_internal

inline void SetAddonModule(HMODULE module) {
  const std::unique_lock lock(compiler_internal::state.mutex);
  compiler_internal::state.addon_module = module;
}

inline std::optional<uint32_t> GetEmbeddedSourcesCrc32() {
  try {
    HMODULE module = nullptr;
    {
      const std::shared_lock lock(compiler_internal::state.mutex);
      module = compiler_internal::state.addon_module;
    }
    const auto raw = compiler_internal::LoadEmbeddedResource(module, L"RENODX_BAKED_SOURCES");
    if (raw.size() < compiler_internal::BUNDLE_HEADER_SIZE) return std::nullopt;
    if (std::memcmp(raw.data(), compiler_internal::BUNDLE_MAGIC.data(), compiler_internal::BUNDLE_MAGIC.size()) != 0) {
      return std::nullopt;
    }
    uint32_t crc32 = 0u;
    std::memcpy(&crc32, raw.data() + 8u, sizeof(uint32_t));
    return crc32;
  } catch (...) {
    return std::nullopt;
  }
}

inline std::filesystem::path GetOptimizedDirectory() {
  return renodx::utils::path::GetReShadeBasePath() / "renodx-optimized";
}

inline bool IsNoOpBakedShader(const ShaderSourceEntry& entry) {
  return entry.virtual_path.find("/postprocesstonemap/") != std::string::npos;
}

inline ShaderInjectData SanitizeBakedConfig(ShaderInjectData config, bool* fell_back_vanilla_grain) {
  const bool grain_was_enabled = (config.custom_grain_type != 0.f && config.custom_grain_strength != 0.f);
  if (fell_back_vanilla_grain != nullptr) {
    *fell_back_vanilla_grain = grain_was_enabled;
  }
  if (grain_was_enabled) {
    config.custom_grain_type = 0.f;
    config.custom_grain_strength = 0.f;
  }
  config.custom_random = 0.f;
  return config;
}

inline std::string GenerateBakedConfigHlsl(const ShaderInjectData& config) {
  std::ostringstream out;
  out << "// Auto-generated by RenoDX UE Extended (Save & Optimize)\n";
  out << "static const ShaderInjectData shader_injection = {\n";
  out << "  " << compiler_internal::FormatHlslFloat(config.tone_map_type) << ",  // tone_map_type\n";
  out << "  " << compiler_internal::FormatHlslFloat(config.peak_white_nits) << ",  // peak_white_nits\n";
  out << "  " << compiler_internal::FormatHlslFloat(config.diffuse_white_nits) << ",  // diffuse_white_nits\n";
  out << "  " << compiler_internal::FormatHlslFloat(config.graphics_white_nits) << ",  // graphics_white_nits\n";
  out << "  " << compiler_internal::FormatHlslFloat(config.gamma_correction) << ",  // gamma_correction\n";
  out << "  " << compiler_internal::FormatHlslFloat(config.tone_map_exposure) << ",  // tone_map_exposure\n";
  out << "  " << compiler_internal::FormatHlslFloat(config.tone_map_highlights) << ",  // tone_map_highlights\n";
  out << "  " << compiler_internal::FormatHlslFloat(config.tone_map_shadows) << ",  // tone_map_shadows\n";
  out << "  " << compiler_internal::FormatHlslFloat(config.tone_map_contrast) << ",  // tone_map_contrast\n";
  out << "  " << compiler_internal::FormatHlslFloat(config.tone_map_highlight_contrast) << ",  // tone_map_highlight_contrast\n";
  out << "  " << compiler_internal::FormatHlslFloat(config.tone_map_shadow_contrast) << ",  // tone_map_shadow_contrast\n";
  out << "  " << compiler_internal::FormatHlslFloat(config.tone_map_saturation) << ",  // tone_map_saturation\n";
  out << "  " << compiler_internal::FormatHlslFloat(config.tone_map_highlight_saturation) << ",  // tone_map_highlight_saturation\n";
  out << "  " << compiler_internal::FormatHlslFloat(config.tone_map_blowout) << ",  // tone_map_blowout\n";
  out << "  " << compiler_internal::FormatHlslFloat(config.tone_map_flare) << ",  // tone_map_flare\n";
  out << "  " << compiler_internal::FormatHlslFloat(config.custom_lut_strength) << ",  // custom_lut_strength\n";
  out << "  " << compiler_internal::FormatHlslFloat(config.custom_lut_scaling) << ",  // custom_lut_scaling\n";
  out << "  " << compiler_internal::FormatHlslFloat(config.custom_lut_scaling_method) << ",  // custom_lut_scaling_method\n";
  out << "  " << compiler_internal::FormatHlslFloat(config.custom_random) << ",  // custom_random\n";
  out << "  " << compiler_internal::FormatHlslFloat(config.custom_grain_type) << ",  // custom_grain_type\n";
  out << "  " << compiler_internal::FormatHlslFloat(config.custom_grain_strength) << ",  // custom_grain_strength\n";
  out << "  " << compiler_internal::FormatHlslFloat(config.custom_sharpness) << ",  // custom_sharpness\n";
  out << "  " << compiler_internal::FormatHlslFloat(config.custom_hide_ui) << ",  // custom_hide_ui\n";
  out << "  " << compiler_internal::FormatHlslFloat(config.processing_path) << ",  // processing_path\n";
  out << "  " << compiler_internal::FormatHlslFloat(config.processing_use_scrgb) << ",  // processing_use_scrgb\n";
  out << "  " << compiler_internal::FormatHlslFloat(config.tone_map_scaling) << ",  // tone_map_scaling\n";
  out << "  " << compiler_internal::FormatHlslFloat(config.blend_factor) << ",  // blend_factor\n";
  out << "  " << compiler_internal::FormatHlslFloat(config.gamma_correction_working_space) << ",  // gamma_correction_working_space\n";
  out << "  " << compiler_internal::FormatHlslFloat(config.custom_slider_1) << ",  // custom_slider_1\n";
  out << "  " << compiler_internal::FormatHlslFloat(config.custom_slider_2) << ",  // custom_slider_2\n";
  out << "  " << compiler_internal::FormatHlslFloat(config.safe_limit_white_clip) << ",  // safe_limit_white_clip\n";
  out << "  " << compiler_internal::FormatHlslFloat(config.tone_map_hue_correction) << ",  // tone_map_hue_correction\n";
  out << "  " << compiler_internal::FormatHlslFloat(config.tone_map_hue_correction_peak) << ",  // tone_map_hue_correction_peak\n";
  out << "  " << compiler_internal::FormatHlslFloat(config.gamma_correction_ui) << ",  // gamma_correction_ui\n";
  out << "  " << compiler_internal::FormatHlslFloat(config.override_black_clip) << ",  // override_black_clip\n";
  out << "};\n";
  return out.str();
}

inline const SourceBundle& GetEmbeddedSourceBundle() {
  {
    const std::shared_lock lock(compiler_internal::state.mutex);
    if (compiler_internal::state.cached_source_bundle.has_value()) {
      return *compiler_internal::state.cached_source_bundle;
    }
  }

  const std::unique_lock lock(compiler_internal::state.mutex);
  if (!compiler_internal::state.cached_source_bundle.has_value()) {
    const auto raw_resource = compiler_internal::LoadEmbeddedResource(
        compiler_internal::state.addon_module, L"RENODX_BAKED_SOURCES");
    compiler_internal::state.cached_source_bundle = compiler_internal::ParseSourceBundle(raw_resource);
  }
  return *compiler_internal::state.cached_source_bundle;
}

inline std::vector<uint8_t> CompileBakedShaderFromBundles(
    const SourceBundle& bundle,
    std::span<const uint8_t> compressed_dxc_bundle,
    std::string_view virtual_path,
    std::string_view target,
    reshade::api::device_api device_api,
    const std::string& baked_config_source) {
  const auto normalized_path = compiler_internal::NormalizeVirtualPath(virtual_path);
  const auto source_it = bundle.virtual_files.find(normalized_path);
  if (source_it == bundle.virtual_files.end()) {
    throw std::runtime_error("Embedded shader source not found: " + normalized_path);
  }

  std::string resolved_target(target);
  if (resolved_target.size() == 6u && resolved_target.ends_with("_x")) {
    resolved_target[5] = (device_api == reshade::api::device_api::d3d11 ? '0' : '1');
  }

  const std::unique_lock lock(compiler_internal::compile_state.mutex);

  if (resolved_target.size() >= 4u && resolved_target[3] >= '6') {
    if (compiler_internal::compile_state.dxc_module == nullptr) {
      uint32_t bundle_crc32 = 0u;
      const auto payload = compiler_internal::DecompressBundle(compressed_dxc_bundle, &bundle_crc32);
      size_t cursor = 0u;
      const uint32_t dxcompiler_size = compiler_internal::ReadU32(payload, &cursor);
      const uint32_t dxil_size = compiler_internal::ReadU32(payload, &cursor);
      if (cursor + dxcompiler_size + dxil_size > payload.size()) {
        throw std::runtime_error("Embedded DXC bundle is corrupted.");
      }

      std::filesystem::path base_cache_dir;
      wchar_t local_app_data[MAX_PATH] = {};
      const DWORD env_len = GetEnvironmentVariableW(L"LOCALAPPDATA", local_app_data, MAX_PATH);
      if (env_len > 0u && env_len < MAX_PATH) {
        base_cache_dir = std::filesystem::path(local_app_data) / L"RenoDX" / L"dxc";
      } else {
        std::error_code ec;
        base_cache_dir = std::filesystem::temp_directory_path(ec) / L"RenoDX" / L"dxc";
      }

      const auto write_atomic = [](const std::filesystem::path& dest_path, std::span<const uint8_t> data) {
        std::error_code ec;
        std::filesystem::create_directories(dest_path.parent_path(), ec);
        if (std::filesystem::exists(dest_path, ec) && !ec) {
          const auto existing_size = std::filesystem::file_size(dest_path, ec);
          if (!ec && existing_size == data.size()) return;
        }
        const auto temp_path = dest_path.parent_path()
                               / (dest_path.filename().wstring() + L".tmp." + std::to_wstring(GetCurrentProcessId()));
        {
          std::ofstream file(temp_path, std::ios::binary | std::ios::trunc);
          if (!file.is_open()) {
            throw std::runtime_error("Failed to create temporary DXC file: " + temp_path.string());
          }
          file.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
          if (!file.good()) {
            throw std::runtime_error("Failed to write temporary DXC file: " + temp_path.string());
          }
        }
        if (MoveFileExW(temp_path.c_str(), dest_path.c_str(), MOVEFILE_REPLACE_EXISTING) == FALSE) {
          std::filesystem::remove(temp_path, ec);
          if (!std::filesystem::exists(dest_path, ec) || ec) {
            throw std::runtime_error("Failed to install extracted DXC file: " + dest_path.string());
          }
        }
      };

      const auto dxc_dir = base_cache_dir / std::format("{:08X}", bundle_crc32);
      const auto dxcompiler_path = dxc_dir / L"dxcompiler.dll";
      const auto dxil_path = dxc_dir / L"dxil.dll";
      write_atomic(dxcompiler_path, {payload.data() + cursor, dxcompiler_size});
      write_atomic(dxil_path, {payload.data() + cursor + dxcompiler_size, dxil_size});

      compiler_internal::compile_state.dxc_module = LoadLibraryExW(
          dxcompiler_path.c_str(),
          nullptr,
          LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
      if (compiler_internal::compile_state.dxc_module == nullptr) {
        throw std::runtime_error(std::format("Failed to load extracted dxcompiler.dll ({}).", GetLastError()));
      }
    }

    const auto create_instance = reinterpret_cast<DxcCreateInstanceProc>(
        GetProcAddress(compiler_internal::compile_state.dxc_module, "DxcCreateInstance"));
    if (create_instance == nullptr) {
      throw std::runtime_error("Could not resolve DxcCreateInstance in dxcompiler.dll.");
    }

    IDxcLibrary* library = nullptr;
    if (FAILED(create_instance(CLSID_DxcLibrary, __uuidof(IDxcLibrary), reinterpret_cast<void**>(&library)))
        || library == nullptr) {
      throw std::runtime_error("Failed to create IDxcLibrary.");
    }
    const auto release_library = std::unique_ptr<IDxcLibrary, void (*)(IDxcLibrary*)>(
        library, [](IDxcLibrary* ptr) { ptr->Release(); });

    IDxcCompiler* compiler = nullptr;
    if (FAILED(create_instance(CLSID_DxcCompiler, __uuidof(IDxcCompiler), reinterpret_cast<void**>(&compiler)))
        || compiler == nullptr) {
      throw std::runtime_error("Failed to create IDxcCompiler.");
    }
    const auto release_compiler = std::unique_ptr<IDxcCompiler, void (*)(IDxcCompiler*)>(
        compiler, [](IDxcCompiler* ptr) { ptr->Release(); });

    IDxcBlobEncoding* source_blob = nullptr;
    if (FAILED(library->CreateBlobWithEncodingFromPinned(
            source_it->second.data(),
            static_cast<UINT32>(source_it->second.size()),
            CP_UTF8,
            &source_blob))
        || source_blob == nullptr) {
      throw std::runtime_error("Failed to wrap shader source for DXC.");
    }
    const auto release_source = std::unique_ptr<IDxcBlobEncoding, void (*)(IDxcBlobEncoding*)>(
        source_blob, [](IDxcBlobEncoding* ptr) { ptr->Release(); });

    auto* include_handler = new compiler_internal::VirtualDxcIncludeHandler(
        library, &bundle.virtual_files, baked_config_source);
    const auto release_include =
        std::unique_ptr<compiler_internal::VirtualDxcIncludeHandler, void (*)(compiler_internal::VirtualDxcIncludeHandler*)>(
            include_handler, [](compiler_internal::VirtualDxcIncludeHandler* ptr) { ptr->Release(); });

    const auto utf8_to_wide = [](std::string_view utf8) -> std::wstring {
      if (utf8.empty()) return {};
      const int length = MultiByteToWideChar(
          CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
      if (length <= 0) return {};
      std::wstring wide(static_cast<size_t>(length), L'\0');
      MultiByteToWideChar(
          CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), wide.data(), length);
      return wide;
    };

    std::vector<LPCWSTR> arguments = {
        L"/HV",
        L"2021",
        L"/O3",
        L"/Qstrip_reflect",
    };
    if (resolved_target.size() >= 6u && resolved_target[5] >= '2') {
      arguments.push_back(L"/enable-16bit-types");
    }

    const DxcDefine defines[] = {
        {.Name = L"RENODX_UE_BAKED_CONFIG", .Value = L"1"},
        {.Name = L"NDEBUG", .Value = L"1"},
    };

    const std::wstring wide_source_name = utf8_to_wide(normalized_path);
    const std::wstring wide_target = utf8_to_wide(resolved_target);

    IDxcOperationResult* result = nullptr;
    const HRESULT compile_hr = compiler->Compile(
        source_blob,
        wide_source_name.c_str(),
        L"main",
        wide_target.c_str(),
        arguments.data(),
        static_cast<UINT32>(arguments.size()),
        defines,
        static_cast<UINT32>(std::size(defines)),
        include_handler,
        &result);
    if (FAILED(compile_hr) || result == nullptr) {
      throw std::runtime_error(std::format("DXC Compile call failed (hr=0x{:08X}).", static_cast<uint32_t>(compile_hr)));
    }
    const auto release_result = std::unique_ptr<IDxcOperationResult, void (*)(IDxcOperationResult*)>(
        result, [](IDxcOperationResult* ptr) { ptr->Release(); });

    HRESULT status = E_FAIL;
    result->GetStatus(&status);
    if (FAILED(status)) {
      std::string message = std::format(
          "DXC compile failed for {} (hr=0x{:08X}).", normalized_path, static_cast<uint32_t>(status));
      IDxcBlobEncoding* error_blob = nullptr;
      if (SUCCEEDED(result->GetErrorBuffer(&error_blob)) && error_blob != nullptr) {
        message.assign(static_cast<const char*>(error_blob->GetBufferPointer()), error_blob->GetBufferSize());
        error_blob->Release();
      }
      throw std::runtime_error(message);
    }

    IDxcBlob* bytecode_blob = nullptr;
    if (FAILED(result->GetResult(&bytecode_blob)) || bytecode_blob == nullptr) {
      throw std::runtime_error("DXC succeeded but returned no bytecode.");
    }
    const auto* begin = static_cast<const uint8_t*>(bytecode_blob->GetBufferPointer());
    std::vector<uint8_t> bytecode(begin, begin + bytecode_blob->GetBufferSize());
    bytecode_blob->Release();
    return bytecode;
  }

  if (compiler_internal::compile_state.fxc_module == nullptr) {
    compiler_internal::compile_state.fxc_module = LoadLibraryW(L"D3DCompiler_47.dll");
  }
  if (compiler_internal::compile_state.fxc_module == nullptr) {
    throw std::runtime_error("Could not load D3DCompiler_47.dll.");
  }

  using D3DCompileFn = HRESULT(WINAPI*)(
      LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);
  const auto compile_fn = reinterpret_cast<D3DCompileFn>(
      GetProcAddress(compiler_internal::compile_state.fxc_module, "D3DCompile"));
  if (compile_fn == nullptr) {
    throw std::runtime_error("Could not resolve D3DCompile in D3DCompiler_47.dll.");
  }

  const char major_version[2] = {resolved_target[3], '\0'};
  const char minor_version[2] = {resolved_target[5], '\0'};
  const D3D_SHADER_MACRO defines[] = {
      {.Name = "RENODX_UE_BAKED_CONFIG", .Definition = "1"},
      {.Name = "NDEBUG", .Definition = "1"},
      {.Name = "__SHADER_TARGET_MAJOR", .Definition = major_version},
      {.Name = "__SHADER_TARGET_MINOR", .Definition = minor_version},
      {.Name = nullptr, .Definition = nullptr},
  };

  UINT flags = D3DCOMPILE_OPTIMIZATION_LEVEL3;
  if (resolved_target[3] <= '4' || (resolved_target[3] == '5' && resolved_target[5] == '0')) {
    flags |= D3DCOMPILE_ENABLE_BACKWARDS_COMPATIBILITY;
  }

  ID3DBlob* out_blob = nullptr;
  ID3DBlob* error_blob = nullptr;
  HRESULT hr = E_FAIL;
  for (const UINT attempt_flags : {flags, flags | D3DCOMPILE_IEEE_STRICTNESS}) {
    if (error_blob != nullptr) {
      error_blob->Release();
      error_blob = nullptr;
    }
    if (out_blob != nullptr) {
      out_blob->Release();
      out_blob = nullptr;
    }
    compiler_internal::VirtualFxcInclude include_handler(
        normalized_path, &bundle.virtual_files, baked_config_source);
    hr = compile_fn(
        source_it->second.data(),
        source_it->second.size(),
        normalized_path.c_str(),
        defines,
        &include_handler,
        "main",
        resolved_target.c_str(),
        attempt_flags,
        0u,
        &out_blob,
        &error_blob);
    if (SUCCEEDED(hr) && out_blob != nullptr) break;
  }

  if (FAILED(hr) || out_blob == nullptr) {
    std::string message = std::format(
        "FXC compile failed for {} (hr=0x{:08X}).", normalized_path, static_cast<uint32_t>(hr));
    if (error_blob != nullptr) {
      message.assign(static_cast<const char*>(error_blob->GetBufferPointer()), error_blob->GetBufferSize());
      error_blob->Release();
    }
    if (out_blob != nullptr) {
      out_blob->Release();
    }
    throw std::runtime_error(message);
  }
  if (error_blob != nullptr) {
    error_blob->Release();
  }

  const auto* begin = static_cast<const uint8_t*>(out_blob->GetBufferPointer());
  std::vector<uint8_t> bytecode(begin, begin + out_blob->GetBufferSize());
  out_blob->Release();
  return bytecode;
}

inline std::vector<uint8_t> CompileBakedShader(
    std::string_view virtual_path,
    std::string_view target,
    reshade::api::device_api device_api,
    const std::string& baked_config_source) {
  const auto& bundle = GetEmbeddedSourceBundle();
  std::span<const uint8_t> dxc_bundle;
  if (target.size() >= 4u && target[3] >= '6') {
    HMODULE module = nullptr;
    {
      const std::shared_lock lock(compiler_internal::state.mutex);
      module = compiler_internal::state.addon_module;
    }
    dxc_bundle = compiler_internal::LoadEmbeddedResource(module, L"RENODX_BAKED_DXC");
  }
  return CompileBakedShaderFromBundles(
      bundle, dxc_bundle, virtual_path, target, device_api, baked_config_source);
}

inline std::optional<BakedManifest> LoadManifest(const std::filesystem::path& output_dir) {
  try {
    const auto manifest_path = output_dir / "manifest.ini";
    std::ifstream input(manifest_path);
    if (!input.is_open()) return std::nullopt;

    BakedManifest manifest;
    bool has_config_hex = false;
    std::string line;
    while (std::getline(input, line)) {
      if (!line.empty() && line.back() == '\r') {
        line.pop_back();
      }
      if (line.empty() || line[0] == '#' || line[0] == ';') continue;
      const auto sep = line.find('=');
      if (sep == std::string::npos) continue;
      const std::string_view key(line.data(), sep);
      const std::string_view value(line.data() + sep + 1u, line.size() - sep - 1u);

      if (key == "version") {
        manifest.version = static_cast<uint32_t>(std::stoul(std::string(value)));
      } else if (key == "sources_crc32") {
        manifest.sources_crc32 = static_cast<uint32_t>(std::stoul(std::string(value), nullptr, 16));
      } else if (key == "device_api") {
        manifest.device_api = static_cast<reshade::api::device_api>(std::stoul(std::string(value)));
      } else if (key == "has_swapchain_proxy") {
        manifest.has_swapchain_proxy = (value == "1");
      } else if (key == "fell_back_vanilla_grain") {
        manifest.fell_back_vanilla_grain = (value == "1");
      } else if (key == "shader") {
        manifest.shader_hashes.push_back(static_cast<uint32_t>(std::stoul(std::string(value), nullptr, 16)));
      } else if (key == "config_hex" && value.size() == sizeof(ShaderInjectData) * 2u) {
        std::array<uint8_t, sizeof(ShaderInjectData)> bytes = {};
        for (size_t i = 0u; i < bytes.size(); ++i) {
          bytes[i] = static_cast<uint8_t>(std::stoul(std::string(value.substr(i * 2u, 2u)), nullptr, 16));
        }
        std::memcpy(&manifest.config, bytes.data(), sizeof(ShaderInjectData));
        has_config_hex = true;
      }
    }

    if (manifest.version != MANIFEST_VERSION || !has_config_hex) {
      return std::nullopt;
    }
    return manifest;
  } catch (...) {
    return std::nullopt;
  }
}

inline void SaveManifest(const std::filesystem::path& output_dir, const BakedManifest& manifest) {
  std::error_code ec;
  std::filesystem::create_directories(output_dir, ec);

  std::array<uint8_t, sizeof(ShaderInjectData)> bytes = {};
  std::memcpy(bytes.data(), &manifest.config, sizeof(ShaderInjectData));
  std::string config_hex;
  config_hex.reserve(bytes.size() * 2u);
  for (const uint8_t byte : bytes) {
    config_hex += std::format("{:02X}", byte);
  }

  std::ostringstream out;
  out << "# RenoDX UE Extended Optimized Shader Manifest\n";
  out << "version=" << manifest.version << '\n';
  out << "sources_crc32=" << std::format("0x{:08X}", manifest.sources_crc32) << '\n';
  out << "device_api=" << static_cast<uint32_t>(manifest.device_api) << '\n';
  out << "has_swapchain_proxy=" << (manifest.has_swapchain_proxy ? 1 : 0) << '\n';
  out << "fell_back_vanilla_grain=" << (manifest.fell_back_vanilla_grain ? 1 : 0) << '\n';
  out << "peak_white_nits=" << compiler_internal::FormatHlslFloat(manifest.config.peak_white_nits) << '\n';
  out << "diffuse_white_nits=" << compiler_internal::FormatHlslFloat(manifest.config.diffuse_white_nits) << '\n';
  out << "graphics_white_nits=" << compiler_internal::FormatHlslFloat(manifest.config.graphics_white_nits) << '\n';
  out << "processing_path=" << compiler_internal::FormatHlslFloat(manifest.config.processing_path) << '\n';
  out << "config_hex=" << config_hex << '\n';
  for (const uint32_t hash : manifest.shader_hashes) {
    out << "shader=" << std::format("0x{:08X}", hash) << '\n';
  }

  std::ofstream file(output_dir / "manifest.ini", std::ios::trunc);
  if (!file.is_open()) {
    throw std::runtime_error("Failed to write optimized shader manifest.");
  }
  file << out.str();
}

inline void WriteConfiguredShaderArtifacts(
    const std::filesystem::path& shaders_dir,
    const std::string& stem,
    const std::string& virtual_path,
    const std::string& target,
    const std::string& source_text,
    std::span<const uint8_t> bytecode) {
  std::error_code ec;
  std::filesystem::create_directories(shaders_dir, ec);

  {
    std::ofstream hlsl_out(shaders_dir / (stem + ".hlsl"), std::ios::trunc);
    if (hlsl_out.is_open()) {
      hlsl_out << "// Configured by RenoDX UE Extended (Save & Optimize)\n";
      hlsl_out << "// Source: " << virtual_path << " (" << target << ")\n";
      hlsl_out << "#define RENODX_UE_BAKED_CONFIG 1\n";
      hlsl_out << source_text;
    }
  }

  std::ofstream cso_out(shaders_dir / (stem + ".cso"), std::ios::binary | std::ios::trunc);
  if (!cso_out.is_open()) {
    throw std::runtime_error("Failed to write compiled shader binary: " + stem + ".cso");
  }
  cso_out.write(reinterpret_cast<const char*>(bytecode.data()), static_cast<std::streamsize>(bytecode.size()));
  if (!cso_out.good()) {
    throw std::runtime_error("Failed writing compiled shader binary: " + stem + ".cso");
  }
}

inline OptimizeSummary BuildOptimizedShaders(
    const std::filesystem::path& output_dir,
    const ShaderInjectData& raw_config,
    reshade::api::device_api device_api,
    const std::vector<uint32_t>& target_shader_hashes,
    const std::function<void(size_t completed, size_t total, std::string_view label)>& progress = nullptr) {
  OptimizeSummary summary = {.output_dir = output_dir};
  try {
    const auto& bundle = GetEmbeddedSourceBundle();
    const auto sanitized = SanitizeBakedConfig(raw_config, &summary.fell_back_vanilla_grain);
    const auto baked_config_hlsl = GenerateBakedConfigHlsl(sanitized);

    std::error_code ec;
    const auto shaders_dir = output_dir / "shaders";
    std::filesystem::remove_all(shaders_dir, ec);
    std::filesystem::create_directories(shaders_dir, ec);

    {
      std::ofstream config_file(output_dir / "baked_config.hlsli", std::ios::trunc);
      if (!config_file.is_open()) {
        throw std::runtime_error("Failed to write baked_config.hlsli.");
      }
      config_file << baked_config_hlsl;
    }

    std::vector<uint32_t> sorted_hashes = target_shader_hashes;
    std::ranges::sort(sorted_hashes);
    sorted_hashes.erase(std::ranges::unique(sorted_hashes).begin(), sorted_hashes.end());

    const bool need_swapchain_proxy = (sanitized.processing_path != 0.f);
    const size_t total_steps = sorted_hashes.size() + (need_swapchain_proxy ? 1u : 0u);
    size_t completed_steps = 0u;

    BakedManifest manifest = {
        .version = MANIFEST_VERSION,
        .sources_crc32 = bundle.content_crc32,
        .device_api = device_api,
        .has_swapchain_proxy = false,
        .fell_back_vanilla_grain = summary.fell_back_vanilla_grain,
        .config = sanitized,
    };

    for (const uint32_t hash : sorted_hashes) {
      const auto entry_it = bundle.shader_entries.find(hash);
      if (entry_it == bundle.shader_entries.end()) {
        ++completed_steps;
        continue;
      }
      if (IsNoOpBakedShader(entry_it->second)) {
        ++summary.skipped_noop_shaders;
        ++completed_steps;
        continue;
      }

      const auto stem = std::format("0x{:08X}", hash);
      if (progress != nullptr) {
        progress(completed_steps, total_steps, stem);
      }

      const auto bytecode = CompileBakedShader(
          entry_it->second.virtual_path,
          entry_it->second.target,
          device_api,
          baked_config_hlsl);

      const auto source_it = bundle.virtual_files.find(entry_it->second.virtual_path);
      WriteConfiguredShaderArtifacts(
          shaders_dir,
          stem,
          entry_it->second.virtual_path,
          entry_it->second.target,
          source_it != bundle.virtual_files.end() ? source_it->second : std::string{},
          bytecode);

      manifest.shader_hashes.push_back(hash);
      ++summary.compiled_shaders;
      ++completed_steps;
    }

    if (need_swapchain_proxy) {
      if (progress != nullptr) {
        progress(completed_steps, total_steps, "swap_chain_proxy_pixel_shader");
      }
      const auto bytecode = CompileBakedShader(
          SWAPCHAIN_PROXY_PS_VIRTUAL_PATH,
          SWAPCHAIN_PROXY_PS_TARGET,
          device_api,
          baked_config_hlsl);
      const auto proxy_key = compiler_internal::NormalizeVirtualPath(SWAPCHAIN_PROXY_PS_VIRTUAL_PATH);
      const auto source_it = bundle.virtual_files.find(proxy_key);
      WriteConfiguredShaderArtifacts(
          shaders_dir,
          "swap_chain_proxy_pixel_shader",
          std::string(SWAPCHAIN_PROXY_PS_VIRTUAL_PATH),
          std::string(SWAPCHAIN_PROXY_PS_TARGET),
          source_it != bundle.virtual_files.end() ? source_it->second : std::string{},
          bytecode);
      manifest.has_swapchain_proxy = true;
      summary.compiled_swapchain_proxy = true;
      ++completed_steps;
    }

    {
      const std::unique_lock lock(compiler_internal::manifest_mutex);
      SaveManifest(output_dir, manifest);
    }
    if (progress != nullptr) {
      progress(total_steps, total_steps, "Done");
    }
    summary.success = true;
  } catch (const std::exception& error) {
    summary.success = false;
    summary.error_message = error.what();
  } catch (...) {
    summary.success = false;
    summary.error_message = "Unknown error while compiling optimized shaders.";
  }
  return summary;
}

inline std::optional<std::vector<uint8_t>> CompileShaderOnDemand(
    const std::filesystem::path& output_dir,
    const BakedManifest& manifest,
    reshade::api::device_api device_api,
    uint32_t shader_hash) {
  // Offload to a dedicated thread so DXC/FXC never runs on a small (64 KiB) game worker stack.
  std::promise<std::optional<std::vector<uint8_t>>> promise;
  auto future = promise.get_future();
  std::thread worker([&output_dir, &manifest, device_api, shader_hash, p = std::move(promise)]() mutable {
    try {
      const auto& bundle = GetEmbeddedSourceBundle();
      const auto entry_it = bundle.shader_entries.find(shader_hash);
      if (entry_it == bundle.shader_entries.end() || IsNoOpBakedShader(entry_it->second)) {
        p.set_value(std::nullopt);
        return;
      }

      const auto baked_config_hlsl = GenerateBakedConfigHlsl(manifest.config);
      auto bytecode = CompileBakedShader(
          entry_it->second.virtual_path,
          entry_it->second.target,
          device_api,
          baked_config_hlsl);

      const auto stem = std::format("0x{:08X}", shader_hash);
      const auto source_it = bundle.virtual_files.find(entry_it->second.virtual_path);
      WriteConfiguredShaderArtifacts(
          output_dir / "shaders",
          stem,
          entry_it->second.virtual_path,
          entry_it->second.target,
          source_it != bundle.virtual_files.end() ? source_it->second : std::string{},
          bytecode);

      {
        const std::unique_lock lock(compiler_internal::manifest_mutex);
        auto updated = LoadManifest(output_dir).value_or(manifest);
        if (std::ranges::find(updated.shader_hashes, shader_hash) == updated.shader_hashes.end()) {
          updated.shader_hashes.push_back(shader_hash);
          SaveManifest(output_dir, updated);
        }
      }

      p.set_value(std::move(bytecode));
    } catch (const std::exception& error) {
      reshade::log::message(
          reshade::log::level::warning,
          std::format("UE Extended baked on-demand compile failed for 0x{:08X}: {}", shader_hash, error.what()).c_str());
      p.set_value(std::nullopt);
    } catch (...) {
      p.set_value(std::nullopt);
    }
  });
  worker.join();
  return future.get();
}

}  // namespace renodx::games::ue_extended::baked
