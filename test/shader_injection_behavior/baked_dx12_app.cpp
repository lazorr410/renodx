#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <vector>
#include <stdexcept>
using Microsoft::WRL::ComPtr;

namespace {
void Check(HRESULT value) { if (FAILED(value)) throw std::runtime_error("HRESULT " + std::to_string(value)); }
void Require(bool value, const char* message) { if (!value) throw std::runtime_error(message); }
struct Stream {
  struct alignas(void*) { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type; ID3D12RootSignature* value; } root;
  struct alignas(void*) { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type; D3D12_SHADER_BYTECODE value; } shader;
  struct alignas(void*) { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type; UINT value; } node;
  struct alignas(void*) { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type; D3D12_PIPELINE_STATE_FLAGS value; } flags;
};
}

int main() try {
  ComPtr<ID3D12Debug> debug;
  Check(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)));
  debug->EnableDebugLayer();
  ComPtr<IDXGIFactory4> factory;
  Check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)));
  ComPtr<IDXGIAdapter> warp;
  Check(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp)));
  ComPtr<ID3D12Device2> device;
  Check(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  auto module = GetModuleHandleW(L"baked_injection_addon.addon64");
  Require(module != nullptr, "addon loaded");
  auto configure = reinterpret_cast<void (*)(const uint8_t*, size_t, const uint8_t*, size_t)>(GetProcAddress(module, "ConfigureBakedTest"));
  auto count = reinterpret_cast<size_t (*)()>(GetProcAddress(module, "BakedFallbackCount"));
  Require(configure && count, "test exports");
  const auto compile = [](const char* value) {
    std::string source = "RWStructuredBuffer<float> output : register(u0); cbuffer C : register(b0) { uint index; }; [numthreads(1,1,1)] void main() { output[index] = " + std::string(value) + "; }";
    ComPtr<ID3DBlob> code, errors;
    Check(D3DCompile(source.data(), source.size(), nullptr, nullptr, nullptr, "main", "cs_5_1", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors));
    return code;
  };
  auto original = compile("7.0");
  auto baked = compile("42.0");
  auto other = compile("13.0");
  D3D12_ROOT_PARAMETER params[2] = {};
  params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
  params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  params[1].Constants.Num32BitValues = 1;
  D3D12_ROOT_SIGNATURE_DESC root_desc = {2, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
  ComPtr<ID3DBlob> blob;
  Check(D3D12SerializeRootSignature(&root_desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr));
  ComPtr<ID3D12RootSignature> root;
  Check(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)));
  Stream stream = {{D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, root.Get()},
                   {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS, {original->GetBufferPointer(), original->GetBufferSize()}},
                   {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK, 1},
                   {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS, D3D12_PIPELINE_STATE_FLAG_NONE}};
  D3D12_PIPELINE_STATE_STREAM_DESC stream_desc = {sizeof(stream), &stream};
  ComPtr<ID3D12PipelineState> native;
  Check(device->CreatePipelineState(&stream_desc, IID_PPV_ARGS(&native)));
  ComPtr<ID3D12PipelineLibrary1> library;
  Check(device->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&library)));
  Check(library->StorePipeline(L"original", native.Get()));
  std::vector<uint8_t> library_bytes(library->GetSerializedSize());
  Check(library->Serialize(library_bytes.data(), library_bytes.size()));
  library.Reset();
  native.Reset();
  configure(static_cast<const uint8_t*>(original->GetBufferPointer()), original->GetBufferSize(),
            static_cast<const uint8_t*>(baked->GetBufferPointer()), baked->GetBufferSize());
  Check(device->CreatePipelineLibrary(library_bytes.data(), library_bytes.size(), IID_PPV_ARGS(&library)));
  ComPtr<ID3D12PipelineState> cached, fresh, untouched;
  Check(library->LoadPipeline(L"original", &stream_desc, IID_PPV_ARGS(&cached)));
  Require(count() == 1, "cached PSO fallback created");
  Check(device->CreatePipelineState(&stream_desc, IID_PPV_ARGS(&fresh)));
  Require(count() == 1, "fresh replacement needs no fallback");
  stream.shader.value = {other->GetBufferPointer(), other->GetBufferSize()};
  Check(device->CreatePipelineState(&stream_desc, IID_PPV_ARGS(&untouched)));
  Require(count() == 1, "unmatched PSO untouched");
  const auto buffer = [&](D3D12_HEAP_TYPE heap, D3D12_RESOURCE_STATES state, D3D12_RESOURCE_FLAGS flags) {
    D3D12_HEAP_PROPERTIES properties = {}; properties.Type = heap;
    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; desc.Width = 256; desc.Height = 1;
    desc.DepthOrArraySize = desc.MipLevels = 1; desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR; desc.Flags = flags;
    ComPtr<ID3D12Resource> result;
    Check(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&result)));
    return result;
  };
  auto output = buffer(D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  auto readback = buffer(D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_NONE);
  ComPtr<ID3D12CommandAllocator> allocator;
  Check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  ComPtr<ID3D12GraphicsCommandList> commands;
  Check(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&commands)));
  commands->SetComputeRootSignature(root.Get());
  commands->SetComputeRootUnorderedAccessView(0, output->GetGPUVirtualAddress());
  ID3D12PipelineState* pipelines[] = {cached.Get(), untouched.Get(), fresh.Get(), cached.Get()};
  for (UINT i = 0; i < 4; ++i) {
    commands->SetPipelineState(pipelines[i]);
    commands->SetComputeRoot32BitConstant(1, i, 0);
    commands->Dispatch(1, 1, 1);
    D3D12_RESOURCE_BARRIER barrier = {}; barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; barrier.UAV.pResource = output.Get();
    commands->ResourceBarrier(1, &barrier);
  }
  D3D12_RESOURCE_BARRIER barrier = {}; barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  barrier.Transition = {output.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
  commands->ResourceBarrier(1, &barrier); commands->CopyResource(readback.Get(), output.Get());
  Check(commands->Close());
  D3D12_COMMAND_QUEUE_DESC queue_desc = {};
  ComPtr<ID3D12CommandQueue> queue; Check(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  ID3D12CommandList* lists[] = {commands.Get()}; queue->ExecuteCommandLists(1, lists);
  ComPtr<ID3D12Fence> fence; Check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
  Check(queue->Signal(fence.Get(), 1));
  HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  Check(fence->SetEventOnCompletion(1, event));
  DWORD wait = WaitForSingleObject(event, 15000); CloseHandle(event); Require(wait == WAIT_OBJECT_0, "GPU completion");
  void* mapped = nullptr; Check(readback->Map(0, nullptr, &mapped));
  const float* result = static_cast<const float*>(mapped);
  const bool correct = result[0] == 42 && result[1] == 13 && result[2] == 42 && result[3] == 42;
  readback->Unmap(0, nullptr); Require(correct, "GPU cached/fresh/unmatched values");
  ComPtr<ID3D12InfoQueue> messages; Check(device.As(&messages));
  for (UINT64 i = 0; i < messages->GetNumStoredMessages(); ++i) {
    SIZE_T size = 0; messages->GetMessage(i, nullptr, &size);
    std::vector<uint8_t> storage(size); auto* message = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
    Check(messages->GetMessage(i, message, &size));
    if (message->Severity <= D3D12_MESSAGE_SEVERITY_ERROR) {
      std::cerr << message->pDescription << '\n'; throw std::runtime_error("D3D12 validation error");
    }
  }
  commands.Reset(); library.Reset(); cached.Reset();
  Require(count() == 0, "cached fallback cleanup");
  wchar_t path[32768]; Require(GetEnvironmentVariableW(L"RENODX_ROOT_SIGNATURE_RESULT", path, 32768) != 0, "result path");
  std::ofstream report{std::filesystem::path(path)};
  report << "PASS\nbaked_cache_gpu=42,13,42,42\nvalidation_errors=0\nfallback_cleanup=PASS\n";
  return 0;
} catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }