/*
 * Copyright (C) 2026 Carlos Lopez
 * SPDX-License-Identifier: MIT
 */

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <Windows.h>
#include <compressapi.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "./utils/hash.hpp"

namespace {

constexpr std::array<uint8_t, 4> BUNDLE_MAGIC = {'R', 'D', 'B', '1'};

std::vector<uint8_t> ReadBinaryFile(const std::filesystem::path& path) {
  std::ifstream file(path, std::ios::binary | std::ios::ate);
  if (!file.is_open()) {
    std::cerr << "Failed to open input file: " << path.string() << '\n';
    std::exit(EXIT_FAILURE);
  }
  const auto end_pos = file.tellg();
  if (end_pos <= 0) return {};
  std::vector<uint8_t> data(static_cast<size_t>(end_pos));
  file.seekg(0, std::ios::beg);
  file.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(data.size()));
  return data;
}

void AppendU32(std::vector<uint8_t>* buffer, uint32_t value) {
  const auto offset = buffer->size();
  buffer->resize(offset + sizeof(uint32_t));
  std::memcpy(buffer->data() + offset, &value, sizeof(uint32_t));
}

void AppendBytes(std::vector<uint8_t>* buffer, std::span<const uint8_t> bytes) {
  if (bytes.empty()) return;
  const auto offset = buffer->size();
  buffer->resize(offset + bytes.size());
  std::memcpy(buffer->data() + offset, bytes.data(), bytes.size());
}

void WriteCompressedBundle(const std::filesystem::path& output_path, std::span<const uint8_t> uncompressed) {
  COMPRESSOR_HANDLE compressor = nullptr;
  if (!CreateCompressor(COMPRESS_ALGORITHM_LZMS, nullptr, &compressor)) {
    std::cerr << "CreateCompressor failed with error " << GetLastError() << '\n';
    std::exit(EXIT_FAILURE);
  }

  SIZE_T compressed_size = 0;
  if (!Compress(compressor, uncompressed.data(), uncompressed.size(), nullptr, 0, &compressed_size)
      && GetLastError() != ERROR_INSUFFICIENT_BUFFER) {
    CloseCompressor(compressor);
    std::cerr << "Compress size query failed with error " << GetLastError() << '\n';
    std::exit(EXIT_FAILURE);
  }

  std::vector<uint8_t> compressed(compressed_size);
  SIZE_T final_compressed_size = 0;
  if (!Compress(
          compressor,
          uncompressed.data(),
          uncompressed.size(),
          compressed.data(),
          compressed.size(),
          &final_compressed_size)) {
    CloseCompressor(compressor);
    std::cerr << "Compress failed with error " << GetLastError() << '\n';
    std::exit(EXIT_FAILURE);
  }
  CloseCompressor(compressor);
  compressed.resize(final_compressed_size);

  const uint32_t uncompressed_size = static_cast<uint32_t>(uncompressed.size());
  const uint32_t content_crc32 = renodx::utils::hash::ComputeCRC32(uncompressed.data(), uncompressed.size());

  std::vector<uint8_t> bundle;
  bundle.reserve(BUNDLE_MAGIC.size() + sizeof(uint32_t) * 2u + compressed.size());
  AppendBytes(&bundle, BUNDLE_MAGIC);
  AppendU32(&bundle, uncompressed_size);
  AppendU32(&bundle, content_crc32);
  AppendBytes(&bundle, compressed);

  std::filesystem::create_directories(output_path.parent_path());
  std::ofstream output(output_path, std::ios::binary | std::ios::trunc);
  if (!output.is_open()) {
    std::cerr << "Failed to open output file: " << output_path.string() << '\n';
    std::exit(EXIT_FAILURE);
  }
  output.write(reinterpret_cast<const char*>(bundle.data()), static_cast<std::streamsize>(bundle.size()));
  if (!output.good()) {
    std::cerr << "Failed writing output file: " << output_path.string() << '\n';
    std::exit(EXIT_FAILURE);
  }
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::cerr << "USAGE:\n"
              << "  " << argv[0] << " sources <src_root> <addon_rel_dir> <output_bin> <depfile>\n"
              << "  " << argv[0] << " dxc <dxcompiler_dll> <dxil_dll> <output_bin>\n";
    return EXIT_FAILURE;
  }

  const std::string_view mode = argv[1];
  if (mode == "dxc") {
    if (argc != 5) {
      std::cerr << "Expected: dxc <dxcompiler_dll> <dxil_dll> <output_bin>\n";
      return EXIT_FAILURE;
    }
    const auto dxcompiler = ReadBinaryFile(argv[2]);
    const auto dxil = ReadBinaryFile(argv[3]);

    std::vector<uint8_t> payload;
    payload.reserve(sizeof(uint32_t) * 2u + dxcompiler.size() + dxil.size());
    AppendU32(&payload, static_cast<uint32_t>(dxcompiler.size()));
    AppendU32(&payload, static_cast<uint32_t>(dxil.size()));
    AppendBytes(&payload, dxcompiler);
    AppendBytes(&payload, dxil);

    WriteCompressedBundle(argv[4], payload);
    return EXIT_SUCCESS;
  }

  if (mode != "sources" || argc != 6) {
    std::cerr << "Expected: sources <src_root> <addon_rel_dir> <output_bin> <depfile>\n";
    return EXIT_FAILURE;
  }

  const std::filesystem::path src_root = std::filesystem::weakly_canonical(argv[2]);
  const std::filesystem::path addon_dir = src_root / argv[3];
  const std::filesystem::path shaders_dir = src_root / "shaders";
  const std::filesystem::path output_bin = argv[4];
  const std::filesystem::path depfile_path = argv[5];

  struct PackedFile {
    std::string virtual_path;
    std::filesystem::path disk_path;
  };
  struct ShaderEntry {
    uint32_t crc32 = 0u;
    std::string virtual_path;
    std::string target;
  };

  std::vector<PackedFile> files;
  std::vector<ShaderEntry> shader_entries;

  const auto collect_dir = [&](const std::filesystem::path& root_dir, bool scan_shader_entries) {
    for (std::filesystem::recursive_directory_iterator it(root_dir), end; it != end; ++it) {
      const auto& entry_path = it->path();
      if (it->is_directory()) {
        const auto dir_name = entry_path.filename().string();
        if (dir_name.starts_with(".") || dir_name == "__pycache__") {
          it.disable_recursion_pending();
        }
        continue;
      }
      if (!it->is_regular_file()) continue;

      const auto filename = entry_path.filename().string();
      const auto ext = entry_path.extension().string();
      const bool include_file = (ext == ".hlsl" || ext == ".hlsli" || filename == "shared.h");
      if (!include_file) continue;

      const auto rel = std::filesystem::relative(entry_path, src_root).generic_string();
      files.push_back({.virtual_path = rel, .disk_path = entry_path});

      if (!scan_shader_entries || ext != ".hlsl") continue;

      // Match "<prefix><0xXXXXXXXX>.<[pcv]s_[0-9]_[0-9x]>.hlsl"
      const std::string_view name_view = filename;
      constexpr std::string_view HLSL_SUFFIX = ".hlsl";
      if (name_view.size() <= HLSL_SUFFIX.size() + 7u) continue;
      const auto without_hlsl = name_view.substr(0, name_view.size() - HLSL_SUFFIX.size());
      const auto target_dot = without_hlsl.rfind('.');
      if (target_dot == std::string_view::npos) continue;
      const auto target = without_hlsl.substr(target_dot + 1u);
      const bool valid_target = target.size() == 6u
                                && (target[0] == 'p' || target[0] == 'c' || target[0] == 'v')
                                && target[1] == 's'
                                && target[2] == '_'
                                && std::isdigit(static_cast<unsigned char>(target[3])) != 0
                                && target[4] == '_'
                                && (std::isdigit(static_cast<unsigned char>(target[5])) != 0 || target[5] == 'x');
      if (!valid_target) continue;

      const auto stem = without_hlsl.substr(0, target_dot);
      if (stem.size() < 10u) continue;
      const auto hash_part = stem.substr(stem.size() - 10u);
      if (hash_part[0] != '0' || (hash_part[1] != 'x' && hash_part[1] != 'X')) continue;
      bool all_hex = true;
      for (size_t i = 2u; i < hash_part.size(); ++i) {
        if (std::isxdigit(static_cast<unsigned char>(hash_part[i])) == 0) {
          all_hex = false;
          break;
        }
      }
      if (!all_hex) continue;

      const uint32_t crc32 = static_cast<uint32_t>(std::stoul(std::string(hash_part.substr(2u)), nullptr, 16));
      shader_entries.push_back({
          .crc32 = crc32,
          .virtual_path = rel,
          .target = std::string(target),
      });
    }
  };

  collect_dir(addon_dir, true);
  collect_dir(shaders_dir, false);

  std::ranges::sort(files, [](const PackedFile& lhs, const PackedFile& rhs) {
    return lhs.virtual_path < rhs.virtual_path;
  });
  std::ranges::sort(shader_entries, [](const ShaderEntry& lhs, const ShaderEntry& rhs) {
    if (lhs.crc32 != rhs.crc32) return lhs.crc32 < rhs.crc32;
    return lhs.virtual_path < rhs.virtual_path;
  });

  std::vector<uint8_t> payload;
  payload.reserve(24u * 1024u * 1024u);
  AppendU32(&payload, static_cast<uint32_t>(files.size()));
  for (const auto& file : files) {
    const auto data = ReadBinaryFile(file.disk_path);
    AppendU32(&payload, static_cast<uint32_t>(file.virtual_path.size()));
    AppendU32(&payload, static_cast<uint32_t>(data.size()));
    AppendBytes(
        &payload,
        {reinterpret_cast<const uint8_t*>(file.virtual_path.data()), file.virtual_path.size()});
    AppendBytes(&payload, data);
  }

  AppendU32(&payload, static_cast<uint32_t>(shader_entries.size()));
  for (const auto& entry : shader_entries) {
    AppendU32(&payload, entry.crc32);
    AppendU32(&payload, static_cast<uint32_t>(entry.virtual_path.size()));
    AppendU32(&payload, static_cast<uint32_t>(entry.target.size()));
    AppendBytes(
        &payload,
        {reinterpret_cast<const uint8_t*>(entry.virtual_path.data()), entry.virtual_path.size()});
    AppendBytes(
        &payload,
        {reinterpret_cast<const uint8_t*>(entry.target.data()), entry.target.size()});
  }

  WriteCompressedBundle(output_bin, payload);

  std::filesystem::create_directories(depfile_path.parent_path());
  std::ofstream depfile(depfile_path, std::ios::trunc);
  if (!depfile.is_open()) {
    std::cerr << "Failed to open depfile: " << depfile_path.string() << '\n';
    return EXIT_FAILURE;
  }
  const auto escape_dep = [](std::string path) {
    std::string escaped;
    escaped.reserve(path.size());
    for (const char ch : path) {
      if (ch == ' ') {
        escaped += "\\ ";
      } else {
        escaped.push_back(ch);
      }
    }
    return escaped;
  };
  depfile << escape_dep(output_bin.generic_string()) << ":";
  for (const auto& file : files) {
    depfile << " \\\n  " << escape_dep(file.disk_path.generic_string());
  }
  depfile << '\n';
  return EXIT_SUCCESS;
}
