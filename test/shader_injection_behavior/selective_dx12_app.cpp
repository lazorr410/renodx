#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <crtdbg.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <array>
#include <bit>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <vector>
#include "selective_fixtures.hpp"

using Microsoft::WRL::ComPtr;
namespace {
void Check(HRESULT result, const char* operation) {
  if (FAILED(result)) {
    std::cerr << operation << " failed: 0x" << std::hex << result << std::dec << '\n';
    throw std::runtime_error(operation);
  }
}
void Require(bool condition, const char* operation) {
  if (!condition) throw std::runtime_error(operation);
}
}

int main() try {
  SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
  _CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
  _CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
  ComPtr<ID3D12Debug> debug;
  Check(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)), "D3D12 debug layer required");
  debug->EnableDebugLayer();
  ComPtr<IDXGIFactory4> factory;
  Check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "factory");
  ComPtr<IDXGIAdapter> warp;
  Check(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp)), "WARP");
  ComPtr<ID3D12Device> device;
  Check(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)), "device");
  const auto module = GetModuleHandleW(L"selective_injection_addon.addon64");
  Require(module != nullptr, "selective addon loaded");
  const auto set_enabled = reinterpret_cast<void (*)(bool)>(GetProcAddress(module, "SetSelectiveTestEnabled"));
  const auto get_metrics = reinterpret_cast<selective_test::Metrics (*)()>(GetProcAddress(module, "GetSelectiveTestMetrics"));
  const auto benchmark_snapshots = reinterpret_cast<void (*)()>(GetProcAddress(module, "BenchmarkSelectiveSnapshots"));
  Require(benchmark_snapshots != nullptr, "snapshot benchmark export");
  const auto set_profiling = reinterpret_cast<void (*)(bool)>(GetProcAddress(module, "SetSelectiveProfiling"));
  Require(set_profiling != nullptr, "profiling export");
  Require(set_enabled && get_metrics, "test exports");
  ComPtr<ID3D12InfoQueue> messages;
  Check(device.As(&messages), "debug messages");

  D3D12_DESCRIPTOR_RANGE range = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 1, 0, 0};
  std::array<D3D12_ROOT_PARAMETER, 6> params = {};
  params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  params[0].Constants = {1, 0, 4};
  params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
  params[1].Descriptor = {0, 0};
  params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
  params[2].Descriptor = {0, 0};
  params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
  params[3].Descriptor = {0, 0};
  params[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  params[4].DescriptorTable = {1, &range};
  params[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  params[5].Constants = {2, 0, 52};
  D3D12_STATIC_SAMPLER_DESC sampler = {};
  sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
  sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
  sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
  sampler.MaxLOD = D3D12_FLOAT32_MAX;
  const auto make_root = [&](UINT count) {
    D3D12_ROOT_SIGNATURE_DESC desc = {count, params.data(), 1, &sampler, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT};
    ComPtr<ID3DBlob> blob;
    ComPtr<ID3DBlob> error;
    Check(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error), "serialize root");
    ComPtr<ID3D12RootSignature> root;
    Check(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)), "original root");
    return root;
  };
  auto root = make_root(5);
  Require(get_metrics().private_layouts == 0, "no clone at original root creation");
  auto overflow_root = make_root(6);
  params[5].Constants = {2, 7, 1};
  auto failure_root = make_root(6);
  const auto compute = selective_test::Compile("CSMain", "cs_5_1", false, "0");
  const auto failure_compute_code = selective_test::Compile("CSMain", "cs_5_1", false, "2");
  const auto unrelated = selective_test::Compile("CSMain", "cs_5_1", false, "1");
  const auto pixel = selective_test::Compile("PSMain", "ps_5_1", false, "0");
  const auto unrelated_pixel = selective_test::Compile("PSMain", "ps_5_1", false, "1");
  const auto vertex = selective_test::Compile("VSMain", "vs_5_1", false, "0");
  const auto make_compute = [&](ID3D12RootSignature* layout, ID3DBlob* code) {
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc = {};
    desc.pRootSignature = layout;
    desc.NodeMask = 1;
    desc.CS = {code->GetBufferPointer(), code->GetBufferSize()};
    ComPtr<ID3D12PipelineState> pipeline;
    Check(device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pipeline)), "original compute PSO");
    return pipeline;
  };
  auto native_compute = make_compute(root.Get(), unrelated.Get());
  Require(get_metrics().private_layouts == 0, "no clone for unrelated PSO");
  auto target_compute = make_compute(root.Get(), compute.Get());
  auto overflow_compute = make_compute(overflow_root.Get(), compute.Get());
  auto failure_compute = make_compute(failure_root.Get(), failure_compute_code.Get());
  const auto make_graphics = [&](ID3DBlob* code) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {};
    desc.pRootSignature = root.Get();
    desc.VS = {vertex->GetBufferPointer(), vertex->GetBufferSize()};
    desc.PS = {code->GetBufferPointer(), code->GetBufferSize()};
    desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    desc.SampleMask = UINT_MAX;
    desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    desc.RasterizerState.DepthClipEnable = TRUE;
    desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.NumRenderTargets = 1;
    desc.RTVFormats[0] = DXGI_FORMAT_R32_FLOAT;
    desc.SampleDesc.Count = 1;
    ComPtr<ID3D12PipelineState> pipeline;
    Check(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipeline)), "original graphics PSO");
    return pipeline;
  };
  auto native_graphics = make_graphics(unrelated_pixel.Get());
  auto target_graphics = make_graphics(pixel.Get());
  Require(get_metrics().private_layouts == 1, "matching graphics/compute PSOs share one private layout");
  Require(get_metrics().blocked_pipelines == 2, "root budget and clone creation failure rejection");

  // ReShade may translate cached-blob creation; this verifies correctness, not cache-hit timing.
  ComPtr<ID3DBlob> cached_blob;
  ComPtr<ID3D12PipelineState> cached_pipeline;
  const bool cached_blob_available = SUCCEEDED(native_compute->GetCachedBlob(&cached_blob));
  if (cached_blob_available) {
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc = {};
    desc.pRootSignature = root.Get();
    desc.CS = {unrelated->GetBufferPointer(), unrelated->GetBufferSize()};
    desc.CachedPSO = {cached_blob->GetBufferPointer(), cached_blob->GetBufferSize()};
    desc.NodeMask = 1;
    Check(device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&cached_pipeline)), "cached original PSO");
  }
  ComPtr<ID3D12Device1> device1;
  ComPtr<ID3D12PipelineLibrary> library;
  ComPtr<ID3D12PipelineState> library_pipeline;
  bool library_available = false;
  if (SUCCEEDED(device.As(&device1)) && SUCCEEDED(device1->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&library)))) {
    library_available = true;
    Check(library->StorePipeline(L"untouched", native_compute.Get()), "store original PSO");
    std::vector<std::byte> bytes(library->GetSerializedSize());
    Check(library->Serialize(bytes.data(), bytes.size()), "serialize pipeline library");
    library.Reset();
    Check(device1->CreatePipelineLibrary(bytes.data(), bytes.size(), IID_PPV_ARGS(&library)), "reopen pipeline library");
    // The observed CreateComputePipelineState call is translated to a stream by
    // ReShade. Load through the same stream API, not a legacy-descriptor cache key.
    struct Stream {
      struct alignas(void*) { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type; ID3D12RootSignature* value; } root;
      struct alignas(void*) { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type; D3D12_SHADER_BYTECODE value; } shader;
      struct alignas(void*) { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type; UINT value; } node;
      struct alignas(void*) { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type; D3D12_PIPELINE_STATE_FLAGS value; } flags;
    } stream = {
        {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, root.Get()},
        {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS, {unrelated->GetBufferPointer(), unrelated->GetBufferSize()}},
        {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK, 1},
        {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS, D3D12_PIPELINE_STATE_FLAG_NONE},
    };
    D3D12_PIPELINE_STATE_STREAM_DESC desc = {sizeof(stream), &stream};
    ComPtr<ID3D12PipelineLibrary1> stream_library;
    Check(library.As(&stream_library), "stream library");
    Check(stream_library->LoadPipeline(L"untouched", &desc, IID_PPV_ARGS(&library_pipeline)), "reload untouched PSO");
    stream_library.Reset();
    library.Reset();
  }

  const auto make_buffer = [&](D3D12_HEAP_TYPE heap, D3D12_RESOURCE_STATES state, D3D12_RESOURCE_FLAGS flags) {
    D3D12_HEAP_PROPERTIES properties = {};
    properties.Type = heap;
    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = 256;
    desc.Height = 1;
    desc.DepthOrArraySize = desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = flags;
    ComPtr<ID3D12Resource> buffer;
    Check(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&buffer)), "buffer");
    return buffer;
  };
  auto constants = make_buffer(D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE);
  auto input = make_buffer(D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE);
  auto table_input = make_buffer(D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE);
  auto indirect = make_buffer(D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE);
  auto indices = make_buffer(D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE);
  auto output = make_buffer(D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  auto readback = make_buffer(D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_NONE);
  for (const auto& [buffer, value] : std::array{std::pair{constants.Get(), 5.f}, std::pair{input.Get(), 7.f}, std::pair{table_input.Get(), 11.f}}) {
    void* data = nullptr;
    Check(buffer->Map(0, nullptr, &data), "map upload");
    *static_cast<float*>(data) = value;
    buffer->Unmap(0, nullptr);
  }
  void* indirect_data = nullptr;
  Check(indirect->Map(0, nullptr, &indirect_data), "map indirect");
  *static_cast<D3D12_DISPATCH_ARGUMENTS*>(indirect_data) = {1, 1, 1};
  indirect->Unmap(0, nullptr);
  void* index_data = nullptr;
  Check(indices->Map(0, nullptr, &index_data), "map indices");
  const std::array<uint16_t, 3> index_values = {0, 1, 2};
  std::memcpy(index_data, index_values.data(), sizeof(index_values));
  indices->Unmap(0, nullptr);
  D3D12_INDIRECT_ARGUMENT_DESC argument = {};
  argument.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
  D3D12_COMMAND_SIGNATURE_DESC signature_desc = {sizeof(D3D12_DISPATCH_ARGUMENTS), 1, &argument, 0};
  ComPtr<ID3D12CommandSignature> signature;
  Check(device->CreateCommandSignature(&signature_desc, nullptr, IID_PPV_ARGS(&signature)), "indirect signature");
  D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
  ComPtr<ID3D12DescriptorHeap> heap;
  Check(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&heap)), "shader heap");
  D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
  srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
  srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  srv.Buffer.NumElements = 1;
  srv.Buffer.StructureByteStride = 4;
  device->CreateShaderResourceView(table_input.Get(), &srv, heap->GetCPUDescriptorHandleForHeapStart());
  heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
  heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
  ComPtr<ID3D12DescriptorHeap> rtv_heap;
  Check(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&rtv_heap)), "RTV heap");
  D3D12_HEAP_PROPERTIES texture_heap = {};
  texture_heap.Type = D3D12_HEAP_TYPE_DEFAULT;
  D3D12_RESOURCE_DESC texture_desc = {};
  texture_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  texture_desc.Width = texture_desc.Height = 1;
  texture_desc.DepthOrArraySize = texture_desc.MipLevels = 1;
  texture_desc.Format = DXGI_FORMAT_R32_FLOAT;
  texture_desc.SampleDesc.Count = 1;
  texture_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  ComPtr<ID3D12Resource> target;
  Check(device->CreateCommittedResource(&texture_heap, D3D12_HEAP_FLAG_NONE, &texture_desc,
                                      D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&target)), "render target");
  device->CreateRenderTargetView(target.Get(), nullptr, rtv_heap->GetCPUDescriptorHandleForHeapStart());
  ComPtr<ID3D12CommandQueue> queue;
  D3D12_COMMAND_QUEUE_DESC queue_desc = {};
  Check(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)), "queue");
  ComPtr<ID3D12CommandAllocator> allocator;
  Check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)), "allocator");
  ComPtr<ID3D12GraphicsCommandList> commands;
  Check(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&commands)), "command list");
  ID3D12DescriptorHeap* heaps[] = {heap.Get()};
  commands->SetDescriptorHeaps(1, heaps);
  const auto bind_roots = [&](bool graphics, ID3D12RootSignature* layout) {
    const std::array<UINT, 4> values = {0, std::bit_cast<UINT>(2.f), std::bit_cast<UINT>(3.f), 0};
    if (graphics) {
      commands->SetGraphicsRootSignature(layout);
      commands->SetGraphicsRoot32BitConstants(0, 4, values.data(), 0);
      commands->SetGraphicsRootConstantBufferView(1, constants->GetGPUVirtualAddress());
      commands->SetGraphicsRootShaderResourceView(2, input->GetGPUVirtualAddress());
      commands->SetGraphicsRootUnorderedAccessView(3, output->GetGPUVirtualAddress());
      commands->SetGraphicsRootDescriptorTable(4, heap->GetGPUDescriptorHandleForHeapStart());
    } else {
      commands->SetComputeRootSignature(layout);
      commands->SetComputeRoot32BitConstants(0, 4, values.data(), 0);
      commands->SetComputeRootConstantBufferView(1, constants->GetGPUVirtualAddress());
      commands->SetComputeRootShaderResourceView(2, input->GetGPUVirtualAddress());
      commands->SetComputeRootUnorderedAccessView(3, output->GetGPUVirtualAddress());
      commands->SetComputeRootDescriptorTable(4, heap->GetGPUDescriptorHandleForHeapStart());
    }
  };
  const auto uav_barrier = [&]() {
    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    barrier.UAV.pResource = output.Get();
    commands->ResourceBarrier(1, &barrier);
  };
  std::vector<float> expected;
  const auto dispatch = [&](ID3D12PipelineState* pipeline, float value, bool indirect_command = false) {
    commands->SetPipelineState(pipeline);
    commands->SetComputeRoot32BitConstant(0, static_cast<UINT>(expected.size()), 0);
    if (indirect_command) commands->ExecuteIndirect(signature.Get(), 1, indirect.Get(), 0, nullptr, 0);
    else commands->Dispatch(1, 1, 1);
    expected.push_back(value);
    uav_barrier();
  };
  bind_roots(false, root.Get());
  dispatch(target_compute.Get(), 128);
  dispatch(native_compute.Get(), 29);
  dispatch(target_compute.Get(), 128);
  set_enabled(false);
  dispatch(target_compute.Get(), 28);
  set_enabled(true);
  dispatch(target_compute.Get(), 28, true);
  dispatch(target_compute.Get(), 128);
  if (library_pipeline) dispatch(library_pipeline.Get(), 29);
  if (cached_pipeline) dispatch(cached_pipeline.Get(), 29);
  bind_roots(true, root.Get());
  const auto rtv = rtv_heap->GetCPUDescriptorHandleForHeapStart();
  commands->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
  const D3D12_VIEWPORT viewport = {0, 0, 1, 1, 0, 1};
  const D3D12_RECT scissor = {0, 0, 1, 1};
  commands->RSSetViewports(1, &viewport);
  commands->RSSetScissorRects(1, &scissor);
  commands->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  benchmark_snapshots();
  for (const auto& [pipeline, value] : std::array{std::pair{target_graphics.Get(), 128.f}, std::pair{native_graphics.Get(), 29.f}, std::pair{target_graphics.Get(), 128.f}}) {
    commands->SetPipelineState(pipeline);
    commands->SetGraphicsRoot32BitConstant(0, static_cast<UINT>(expected.size()), 0);
    commands->DrawInstanced(3, 1, 0, 0);
    expected.push_back(value);
    uav_barrier();
  }
  // Graphics injection must not disturb the previously established compute root state.
  const D3D12_INDEX_BUFFER_VIEW index_view = {indices->GetGPUVirtualAddress(), sizeof(index_values), DXGI_FORMAT_R16_UINT};
  commands->IASetIndexBuffer(&index_view);
  for (const auto& [pipeline, value] : std::array{std::pair{target_graphics.Get(), 128.f}, std::pair{native_graphics.Get(), 29.f}}) {
    commands->SetPipelineState(pipeline);
    commands->SetGraphicsRoot32BitConstant(0, static_cast<UINT>(expected.size()), 0);
    commands->DrawIndexedInstanced(3, 1, 0, 0, 0);
    expected.push_back(value);
    uav_barrier();
  }
  dispatch(target_compute.Get(), 128);
  commands->SetComputeRoot32BitConstant(0, std::bit_cast<UINT>(4.f), 2);
  dispatch(target_compute.Get(), 129);
  dispatch(native_compute.Get(), 30);
  // Record many scoped commands with unchanged arguments, followed by native
  // commands. Timings are CPU recording costs, not GPU or gameplay measurements.
  const auto record_repeated = [&](bool enabled) {
    set_enabled(enabled);
    commands->SetPipelineState(target_compute.Get());
    commands->SetComputeRoot32BitConstant(0, static_cast<UINT>(expected.size()), 0);
    LARGE_INTEGER begin, end, frequency;
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&begin);
    for (unsigned i = 0; i < 2000; ++i) {
      commands->Dispatch(1, 1, 1);
      uav_barrier();
    }
    QueryPerformanceCounter(&end);
    expected.push_back(enabled ? 129.f : 29.f);
    return double(end.QuadPart - begin.QuadPart) * 1e9 / frequency.QuadPart / 2000;
  };
  const auto native_recording_ns = record_repeated(false);
  const auto selective_recording_ns = record_repeated(true);
  dispatch(native_compute.Get(), 30);
  Require(get_metrics().profile_attempts == 0, "profiling disabled by default");
  set_profiling(true);
  dispatch(target_compute.Get(), 129);
  set_enabled(false);
  dispatch(target_compute.Get(), 29);
  set_enabled(true);
  set_profiling(false);
  dispatch(target_compute.Get(), 129);
  bind_roots(false, failure_root.Get());
  dispatch(failure_compute.Get(), 30);
  bind_roots(false, overflow_root.Get());
  dispatch(overflow_compute.Get(), 28);
  D3D12_RESOURCE_BARRIER transition = {};
  transition.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  transition.Transition = {output.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                           D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
  commands->ResourceBarrier(1, &transition);
  commands->CopyResource(readback.Get(), output.Get());
  Check(commands->Close(), "close");
  ID3D12CommandList* lists[] = {commands.Get()};
  queue->ExecuteCommandLists(1, lists);
  ComPtr<ID3D12Fence> fence;
  Check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "fence");
  Check(queue->Signal(fence.Get(), 1), "signal");
  const HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  Check(fence->SetEventOnCompletion(1, event), "fence event");
  const auto wait = WaitForSingleObject(event, 20000);
  CloseHandle(event);
  Require(wait == WAIT_OBJECT_0, "GPU completion");
  void* mapped = nullptr;
  Check(readback->Map(0, nullptr, &mapped), "readback");
  bool pixels_match = true;
  for (size_t i = 0; i < expected.size(); ++i) {
    const auto actual = static_cast<const float*>(mapped)[i];
    std::cout << i << ": " << actual << " expected " << expected[i] << '\n';
    pixels_match &= actual == expected[i];
  }
  readback->Unmap(0, nullptr);
  Require(pixels_match, "GPU values");
  unsigned validation_errors = 0;
  for (UINT64 i = 0; i < messages->GetNumStoredMessages(); ++i) {
    SIZE_T length = 0;
    messages->GetMessage(i, nullptr, &length);
    std::vector<std::byte> storage(length);
    auto* message = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
    Check(messages->GetMessage(i, message, &length), "validation message");
    if (message->Severity <= D3D12_MESSAGE_SEVERITY_ERROR) {
      ++validation_errors;
      std::cerr << message->pDescription << '\n';
    }
  }
  Require(validation_errors == 0, "zero D3D12 validation errors");
  auto before = get_metrics();
  Require(before.profile_attempts == 2 && before.profile_applied == 1
              && before.profile_restores == 1 && before.profile_ticks > 0,
          "live profiling attempts/applied/restores and toggle");
  Require(before.snapshot_iterations == 2000 && before.compact_root_arguments == 5, "compact snapshot capture/deduplication");
  Require(before.original_layout_errors == 0 && before.unrelated_replacements == 0, "untouched originals");
  commands.Reset();
  target_compute.Reset();
  target_graphics.Reset();
  native_compute.Reset();
  native_graphics.Reset();
  overflow_compute.Reset();
  failure_compute.Reset();
  cached_pipeline.Reset();
  library_pipeline.Reset();
  overflow_root.Reset();
  failure_root.Reset();
  root.Reset();
  const auto after = get_metrics();
  Require(after.private_layouts == 0 && after.retained_pipelines == 0, "clone lifetime cleanup");
  wchar_t result_path[32768];
  Require(GetEnvironmentVariableW(L"RENODX_ROOT_SIGNATURE_RESULT", result_path, 32768) != 0, "result path");
  std::ofstream result{std::filesystem::path(result_path)};
  result << "PASS\nselective_gpu_samples=" << expected.size()
         << "\noriginal_layout_rewrites=" << before.original_layout_errors
         << "\nunrelated_replacement_psos=" << before.unrelated_replacements
         << "\nshared_private_layouts=" << before.private_layouts
         << "\nblocked_psos=" << before.blocked_pipelines
         << "\nvalidation_errors=" << validation_errors
         << "\nprofile_attempts=" << before.profile_attempts
         << "\nprofile_applied=" << before.profile_applied
         << "\nprofile_restores=" << before.profile_restores
         << "\nfull_snapshot_ns=" << before.full_snapshot_ns
         << "\nroot_snapshot_ns=" << before.root_snapshot_ns
         << "\nsnapshot_iterations=" << before.snapshot_iterations
         << "\ncompact_root_arguments=" << before.compact_root_arguments
         << "\nnative_recording_ns=" << native_recording_ns
         << "\nselective_recording_ns=" << selective_recording_ns
         << "\npipeline_library=" << (library_available ? "PASS" : "UNSUPPORTED")
         << "\ncached_blob=" << (cached_blob_available ? "PASS (correctness only)" : "UNSUPPORTED")
         << "\nlifetime_cleanup=PASS\n";
  return 0;
} catch (const std::exception& exception) {
  std::cerr << "FAIL: " << exception.what() << '\n';
  return 1;
}