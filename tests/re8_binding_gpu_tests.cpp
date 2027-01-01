#include "re8_compute_bindings.h"
#include "bridge_fallback.h"
#include "mv_convert.h"

#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <windows.h>
#include <wrl/client.h>
#include <cstdio>
#include <vector>

using Microsoft::WRL::ComPtr;
using namespace bridge::re8;

#define REQUIRE(expr) do { if (!(expr)) { std::fprintf(stderr, "Failed: %s (line %d)\n", #expr, __LINE__); return 1; } } while (false)

// Forward restoration to the real command list while recording call order.
struct ObservedList
{
    ID3D12GraphicsCommandList* list;
    std::vector<int> calls;
    void SetDescriptorHeaps(UINT n, ID3D12DescriptorHeap* const* h) { calls.push_back(1); list->SetDescriptorHeaps(n, h); }
    void SetComputeRootSignature(ID3D12RootSignature* s) { calls.push_back(2); list->SetComputeRootSignature(s); }
    void SetPipelineState(ID3D12PipelineState* p) { calls.push_back(3); list->SetPipelineState(p); }
    void SetComputeRootDescriptorTable(UINT i, D3D12_GPU_DESCRIPTOR_HANDLE h) { calls.push_back(4); list->SetComputeRootDescriptorTable(i, h); }
    void SetComputeRoot32BitConstants(UINT i, UINT n, const void* p, UINT o) { calls.push_back(5); list->SetComputeRoot32BitConstants(i, n, p, o); }
    void SetComputeRootConstantBufferView(UINT i, UINT64 a) { calls.push_back(6); list->SetComputeRootConstantBufferView(i, a); }
    void SetComputeRootShaderResourceView(UINT i, UINT64 a) { calls.push_back(7); list->SetComputeRootShaderResourceView(i, a); }
    void SetComputeRootUnorderedAccessView(UINT i, UINT64 a) { calls.push_back(8); list->SetComputeRootUnorderedAccessView(i, a); }
};

int main()
{
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> warp;
    ComPtr<ID3D12Device> device;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) ||
        FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))) ||
        FAILED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))))
    {
        std::puts("SKIP: D3D12 WARP unavailable");
        return 77;
    }

    D3D12_DESCRIPTOR_RANGE range {};
    range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    range.NumDescriptors = 1;
    D3D12_ROOT_PARAMETER params[5] {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[0].DescriptorTable = { 1, &range };
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[1].Constants = { 0, 0, 3 };
    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[2].Descriptor.ShaderRegister = 1;
    params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    params[3].Descriptor.ShaderRegister = 1;
    params[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    D3D12_ROOT_SIGNATURE_DESC rootDesc { 5, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
    ComPtr<ID3DBlob> rootBlob, errors;
    REQUIRE(SUCCEEDED(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rootBlob, &errors)));
    ComPtr<ID3D12RootSignature> root;
    REQUIRE(SUCCEEDED(device->CreateRootSignature(0, rootBlob->GetBufferPointer(), rootBlob->GetBufferSize(), IID_PPV_ARGS(&root))));
    const char shader[] = "[numthreads(1,1,1)] void main(uint3 id : SV_DispatchThreadID) {}";
    ComPtr<ID3DBlob> cs;
    REQUIRE(SUCCEEDED(D3DCompile(shader, sizeof(shader), nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &cs, &errors)));
    D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc {};
    psoDesc.pRootSignature = root.Get();
    psoDesc.CS = { cs->GetBufferPointer(), cs->GetBufferSize() };
    ComPtr<ID3D12PipelineState> pso;
    REQUIRE(SUCCEEDED(device->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&pso))));

    D3D12_HEAP_PROPERTIES properties {};
    properties.Type = D3D12_HEAP_TYPE_DEFAULT;
    properties.CreationNodeMask = properties.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC texture {};
    texture.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    texture.Width = texture.Height = 8;
    texture.DepthOrArraySize = texture.MipLevels = 1;
    texture.Format = DXGI_FORMAT_R16G16B16A16_SNORM;
    texture.SampleDesc.Count = 1;
    ComPtr<ID3D12Resource> velocity;
    REQUIRE(SUCCEEDED(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &texture,
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&velocity))));
    D3D12_RESOURCE_DESC buffer {};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = 256;
    buffer.Height = buffer.DepthOrArraySize = buffer.MipLevels = buffer.SampleDesc.Count = 1;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    buffer.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ComPtr<ID3D12Resource> data;
    REQUIRE(SUCCEEDED(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &buffer,
        D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&data))));
    D3D12_DESCRIPTOR_HEAP_DESC heapDesc { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
    ComPtr<ID3D12DescriptorHeap> heap;
    REQUIRE(SUCCEEDED(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&heap))));
    device->CreateShaderResourceView(velocity.Get(), nullptr, heap->GetCPUDescriptorHandleForHeapStart());

    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    REQUIRE(SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))));
    REQUIRE(SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), pso.Get(), IID_PPV_ARGS(&list))));
    RootLayout layout {};
    layout.count = 5;
    for (UINT i = 0; i < 5; ++i) layout.parameters[i].type = params[i].ParameterType;
    layout.parameters[1].count = 3;
    ComputeBindings bindings;
    bindings.SetLayout(&layout);
    bindings.SetTable(0, heap->GetGPUDescriptorHandleForHeapStart());
    const UINT constants[] = { 7, 8, 9 };
    bindings.SetConstants(1, 3, constants, 0);
    const auto address = data->GetGPUVirtualAddress();
    bindings.SetDescriptor(2, D3D12_ROOT_PARAMETER_TYPE_CBV, address);
    bindings.SetDescriptor(3, D3D12_ROOT_PARAMETER_TYPE_SRV, address);
    bindings.SetDescriptor(4, D3D12_ROOT_PARAMETER_TYPE_UAV, address);
    REQUIRE(bindings.Complete(true));
    ID3D12DescriptorHeap* heaps[] = { heap.Get() };
    RestoreComputeBindings(list.Get(), 1, heaps, root.Get(), pso.Get(), bindings);

    ObservedList observed { list.Get(), {} };
    bool converted = false;
    const bool replaced = EvaluateWithRestoredBindings(&observed, 1, heaps, root.Get(), pso.Get(), bindings, [&] {
        converted = bridge::mv::ConvertVelocityToR16G16Float(device.Get(), list.Get(), velocity.Get(), 0, 0) != nullptr;
        return false; // Inject replacement failure after the real MV dispatch.
    });
    REQUIRE(converted && !replaced);
    int nativeCalls = 0;
    bridge::RunNativeUnlessReplaced(replaced, [&] { ++nativeCalls; list->Dispatch(1, 1, 1); });
    REQUIRE(nativeCalls == 1);
    REQUIRE(observed.calls == std::vector<int>({ 1, 2, 3, 4, 5, 6, 7, 8 }));
    REQUIRE(SUCCEEDED(list->Close()));

    D3D12_COMMAND_QUEUE_DESC queueDesc {};
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Fence> fence;
    REQUIRE(SUCCEEDED(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue))));
    REQUIRE(SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))));
    ID3D12CommandList* lists[] = { list.Get() };
    queue->ExecuteCommandLists(1, lists);
    REQUIRE(SUCCEEDED(queue->Signal(fence.Get(), 1)));
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    REQUIRE(event != nullptr);
    REQUIRE(SUCCEEDED(fence->SetEventOnCompletion(1, event)));
    const DWORD wait = WaitForSingleObject(event, 30000);
    CloseHandle(event);
    REQUIRE(wait == WAIT_OBJECT_0 && fence->GetCompletedValue() == 1);
    bridge::mv::ShutdownMvConverter();
    std::puts("PASS: real WARP MV conversion, forced failure, RCAS binding replay and native dispatch");
    return 0;
}
