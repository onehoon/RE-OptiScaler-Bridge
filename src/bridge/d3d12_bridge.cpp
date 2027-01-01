#include "d3d12_bridge.h"

#include "fsr2_client.h"
#include "log.h"
#include "re4_engine.h"

#include <detours.h>
#include <wrl/client.h>
#ifdef RE_BRIDGE_UNIVERSAL
#include <intrin.h>
#endif

#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <vector>

namespace bridge::d3d12
{
using Microsoft::WRL::ComPtr;

namespace
{
template <typename T>
struct alignas(void*) StreamSubobject
{
    D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type;
    T inner;
};

size_t SubobjectStepSize(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type)
{
    switch (type)
    {
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE:
        return sizeof(StreamSubobject<ID3D12RootSignature*>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS:
        return sizeof(StreamSubobject<D3D12_SHADER_BYTECODE>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT:
        return sizeof(StreamSubobject<D3D12_STREAM_OUTPUT_DESC>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND:
        return sizeof(StreamSubobject<D3D12_BLEND_DESC>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK:
        return sizeof(StreamSubobject<UINT>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER:
        return sizeof(StreamSubobject<D3D12_RASTERIZER_DESC>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL:
        return sizeof(StreamSubobject<D3D12_DEPTH_STENCIL_DESC>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT:
        return sizeof(StreamSubobject<D3D12_INPUT_LAYOUT_DESC>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE:
        return sizeof(StreamSubobject<D3D12_INDEX_BUFFER_STRIP_CUT_VALUE>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY:
        return sizeof(StreamSubobject<D3D12_PRIMITIVE_TOPOLOGY_TYPE>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS:
        return sizeof(StreamSubobject<D3D12_RT_FORMAT_ARRAY>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT:
        return sizeof(StreamSubobject<DXGI_FORMAT>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC:
        return sizeof(StreamSubobject<DXGI_SAMPLE_DESC>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK:
        return sizeof(StreamSubobject<UINT>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO:
        return sizeof(StreamSubobject<D3D12_CACHED_PIPELINE_STATE>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS:
        return sizeof(StreamSubobject<D3D12_PIPELINE_STATE_FLAGS>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1:
        return sizeof(StreamSubobject<D3D12_DEPTH_STENCIL_DESC1>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING:
        return sizeof(StreamSubobject<D3D12_VIEW_INSTANCING_DESC>);
    default:
        return 0;
    }
}
} // namespace

bool ParseComputePipelineStream(const D3D12_PIPELINE_STATE_STREAM_DESC* desc, D3D12_SHADER_BYTECODE& outCs,
                                ID3D12RootSignature*& outRoot)
{
    outCs = {};
    outRoot = nullptr;
    if (desc == nullptr || desc->pPipelineStateSubobjectStream == nullptr || desc->SizeInBytes < sizeof(void*))
        return false;

    const auto* cursor = static_cast<const uint8_t*>(desc->pPipelineStateSubobjectStream);
    const auto* end = cursor + desc->SizeInBytes;
    bool foundCs = false;

    while (cursor + sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE) <= end)
    {
        const auto type = *reinterpret_cast<const D3D12_PIPELINE_STATE_SUBOBJECT_TYPE*>(cursor);
        const size_t step = SubobjectStepSize(type);
        if (step == 0 || cursor + step > end)
            break;

        if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS)
        {
            outCs = reinterpret_cast<const StreamSubobject<D3D12_SHADER_BYTECODE>*>(cursor)->inner;
            foundCs = true;
        }
        else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE)
        {
            outRoot = reinterpret_cast<const StreamSubobject<ID3D12RootSignature*>*>(cursor)->inner;
        }

        cursor += step;
    }
    return foundCs;
}

namespace
{
enum class Pass : UINT
{
    None,
    PrepareColor,
    ReconstructDepth,
    Accumulate,
    Sharpen,
};

struct KnownShader
{
    Pass pass;
    const char* name;
    size_t bytecodeLength;
    std::array<unsigned char, 16> containerId;
};

// DXBC container IDs from RE4 Remake Steam build 22377325.
constexpr KnownShader kKnownShaders[] = {
    { Pass::PrepareColor,
      "prepare color",
      6784,
      { 0x1f, 0x60, 0x37, 0x39, 0x29, 0xc7, 0xe9, 0xf8, 0x1f, 0x0e, 0x67, 0x75, 0x7f, 0xc9, 0x0f, 0x41 } },
    { Pass::ReconstructDepth,
      "reconstruct depth and motion",
      8640,
      { 0x46, 0xa7, 0xdd, 0xe6, 0xb2, 0x91, 0x57, 0x2f, 0x35, 0x1b, 0xa3, 0x80, 0xa7, 0xae, 0x51, 0x80 } },
    { Pass::Accumulate,
      "accumulate",
      16316,
      { 0x0a, 0x82, 0x8d, 0x5a, 0x32, 0x9f, 0xd2, 0x66, 0x43, 0xf5, 0xb7, 0x97, 0x3c, 0x63, 0x85, 0xa3 } },
    { Pass::Sharpen,
      "RCAS",
      11640,
      { 0xf7, 0x0b, 0xf9, 0x76, 0x79, 0x8a, 0xba, 0x9c, 0x7b, 0xba, 0xf6, 0x70, 0x10, 0x19, 0x84, 0x49 } },
};

constexpr GUID kPassTag { 0x63a21e11, 0x4b09, 0x48b1, { 0xa2, 0x94, 0x3d, 0x12, 0x71, 0xe8, 0x55, 0x10 } };
constexpr GUID kRootTag { 0x63a21e12, 0x4b09, 0x48b1, { 0xa2, 0x94, 0x3d, 0x12, 0x71, 0xe8, 0x55, 0x10 } };
constexpr GUID kAllocatorTag { 0x63a21e13, 0x4b09, 0x48b1, { 0xa2, 0x94, 0x3d, 0x12, 0x71, 0xe8, 0x55, 0x10 } };
constexpr GUID kPredicateBufTag { 0x63a21e14, 0x4b09, 0x48b1, { 0xa2, 0x94, 0x3d, 0x12, 0x71, 0xe8, 0x55, 0x10 } };
constexpr GUID kPredicateSlotTag { 0x63a21e15, 0x4b09, 0x48b1, { 0xa2, 0x94, 0x3d, 0x12, 0x71, 0xe8, 0x55, 0x10 } };
constexpr GUID kNativePredTag { 0x63a21e16, 0x4b09, 0x48b1, { 0xa2, 0x94, 0x3d, 0x12, 0x71, 0xe8, 0x55, 0x10 } };
constexpr UINT kPredicateSlots = 32;

std::atomic<uint64_t> g_pipelineTagGen { 1 };
thread_local bool g_inBridgeEvaluate = false;

struct EvalGuard
{
    bool prev;
    EvalGuard() : prev(g_inBridgeEvaluate) { g_inBridgeEvaluate = true; }
    ~EvalGuard() { g_inBridgeEvaluate = prev; }
};

bool IsTrackedRootSignature(ID3D12RootSignature* sig)
{
    bool tracked = false;
    UINT sz = sizeof(tracked);
    return sig != nullptr && SUCCEEDED(sig->GetPrivateData(kRootTag, &sz, &tracked)) && tracked;
}

void TrackRootSignature(ID3D12RootSignature* sig)
{
    constexpr bool tracked = true;
    if (sig != nullptr && !IsTrackedRootSignature(sig))
        sig->SetPrivateData(kRootTag, sizeof(tracked), &tracked);
}

Pass GetPass(ID3D12PipelineState* pipeline)
{
    if (pipeline == nullptr)
        return Pass::None;

    struct MissEntry
    {
        ID3D12PipelineState* pso = nullptr;
        uint64_t gen = 0;
    };
    static thread_local std::array<MissEntry, 128> misses {};
    const auto addr = reinterpret_cast<uintptr_t>(pipeline);
    const size_t slot = ((addr >> 4) ^ (addr >> 12)) % misses.size();
    const uint64_t gen = g_pipelineTagGen.load(std::memory_order_acquire);
    if (misses[slot].pso == pipeline && misses[slot].gen == gen)
        return Pass::None;

    Pass pass = Pass::None;
    UINT sz = sizeof(pass);
    if (FAILED(pipeline->GetPrivateData(kPassTag, &sz, &pass)))
    {
        misses[slot] = { pipeline, gen };
        return Pass::None;
    }
    return pass;
}

void TagPipeline(const D3D12_SHADER_BYTECODE& shader, ID3D12RootSignature* sig, REFIID riid, void** result)
{
    if (result == nullptr || *result == nullptr || shader.pShaderBytecode == nullptr || shader.BytecodeLength < 20)
        return;

    const auto* bytes = static_cast<const unsigned char*>(shader.pShaderBytecode);
    if (std::memcmp(bytes, "DXBC", 4) != 0)
        return;

    for (const auto& known : kKnownShaders)
    {
        if (shader.BytecodeLength != known.bytecodeLength ||
            std::memcmp(bytes + 4, known.containerId.data(), known.containerId.size()) != 0)
            continue;

        ComPtr<ID3D12PipelineState> pso;
        if (riid == __uuidof(ID3D12PipelineState))
            pso = static_cast<ID3D12PipelineState*>(*result);
        else
            static_cast<IUnknown*>(*result)->QueryInterface(IID_PPV_ARGS(&pso));

        if (pso && SUCCEEDED(pso->SetPrivateData(kPassTag, sizeof(known.pass), &known.pass)))
        {
            TrackRootSignature(sig);
            g_pipelineTagGen.fetch_add(1, std::memory_order_release);
            static std::atomic<unsigned> logged { 0 };
            const unsigned bit = 1u << static_cast<unsigned>(known.pass);
            if (!(logged.fetch_or(bit) & bit))
                BRIDGE_LOG_INFO("Recognized RE4 FSR2 compute pipeline: %s", known.name);
        }
        return;
    }
}

// ---------------------------------------------------------------------------
// Scoped compute state tracking (only for recognized FSR2 root signatures)
// ---------------------------------------------------------------------------
enum class RootArgType : uint8_t
{
    None,
    Table,
    Constant,
    Constants,
    CBV,
    SRV,
    UAV,
};

struct RootArg
{
    RootArgType type = RootArgType::None;
    D3D12_GPU_DESCRIPTOR_HANDLE table {};
    D3D12_GPU_VIRTUAL_ADDRESS gpuAddr = 0;
    UINT constantVal = 0;
    UINT destOffset = 0;
    std::vector<uint32_t> constants;
};

struct RecordingState
{
    std::atomic<bool> open { true };
    ID3D12PipelineState* pipeline = nullptr;
    ID3D12RootSignature* computeSignature = nullptr;
    bool trackingComputeArgs = false;
    std::array<ID3D12DescriptorHeap*, 2> heaps {};
    UINT heapCount = 0;
    std::vector<RootArg> computeArgs;
};

std::shared_mutex g_recMutex;
std::unordered_map<ID3D12GraphicsCommandList*, std::shared_ptr<RecordingState>> g_recordings;

RecordingState* GetRecording(ID3D12GraphicsCommandList* list)
{
    static thread_local ID3D12GraphicsCommandList* cachedList = nullptr;
    static thread_local std::shared_ptr<RecordingState> cachedRec;
    if (cachedList == list && cachedRec && cachedRec->open.load(std::memory_order_acquire))
        return cachedRec.get();

    std::shared_lock lock(g_recMutex);
    const auto it = g_recordings.find(list);
    if (it == g_recordings.end())
        return nullptr;
    cachedList = list;
    cachedRec = it->second;
    return cachedRec.get();
}

void OpenRecording(ID3D12GraphicsCommandList* list, ID3D12PipelineState* initialPso)
{
    if (list == nullptr || list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT)
        return;

    auto rec = std::make_shared<RecordingState>();
    rec->pipeline = initialPso;
    std::unique_lock lock(g_recMutex);
    if (const auto it = g_recordings.find(list); it != g_recordings.end())
        it->second->open.store(false, std::memory_order_release);
    g_recordings.insert_or_assign(list, std::move(rec));
}

void CloseRecording(ID3D12GraphicsCommandList* list)
{
    std::unique_lock lock(g_recMutex);
    const auto it = g_recordings.find(list);
    if (it != g_recordings.end())
    {
        it->second->open.store(false, std::memory_order_release);
        g_recordings.erase(it);
    }
}

struct ActiveFrame
{
    bridge::re4::NativeFrameSnapshot snap {};
    bool hasSnap = false;
    bool accumulated = false;
    ComPtr<ID3D12Resource> predicateBuf;
    UINT64 predicateOffset = 0;
};

std::mutex g_activeFramesMutex;
std::map<ID3D12GraphicsCommandList*, ActiveFrame> g_activeFrames;
std::atomic<bool> g_lastDispatchSucceeded { false };

void ClearActiveFrame(ID3D12GraphicsCommandList* list)
{
    decltype(g_activeFrames)::node_type node;
    {
        std::lock_guard lock(g_activeFramesMutex);
        node = g_activeFrames.extract(list);
    }
}

bool WritePredicate(ID3D12Resource* res, UINT64 offset, UINT64 value)
{
    if (res == nullptr)
        return false;
    const D3D12_RANGE noReads {};
    void* data = nullptr;
    if (FAILED(res->Map(0, &noReads, &data)) || data == nullptr)
        return false;
    std::memcpy(static_cast<uint8_t*>(data) + offset, &value, sizeof(value));
    const D3D12_RANGE writes { offset, offset + sizeof(value) };
    res->Unmap(0, &writes);
    return true;
}

ComPtr<ID3D12Resource> GetOrCreatePredicateBuffer(ID3D12CommandAllocator* allocator)
{
    ComPtr<ID3D12Resource> buf;
    UINT sz = sizeof(ID3D12Resource*);
    if (SUCCEEDED(allocator->GetPrivateData(kPredicateBufTag, &sz, buf.GetAddressOf())) && buf)
        return buf;

    ComPtr<ID3D12Device> dev;
    if (FAILED(allocator->GetDevice(IID_PPV_ARGS(&dev))) || !dev)
        return {};

    D3D12_HEAP_PROPERTIES heap {};
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC desc {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = kPredicateSlots * sizeof(UINT64);
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    if (FAILED(dev->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ,
                                            nullptr, IID_PPV_ARGS(&buf))) ||
        FAILED(allocator->SetPrivateDataInterface(kPredicateBufTag, buf.Get())))
        return {};

    return buf;
}

bool HasNativePredication(ID3D12GraphicsCommandList* list)
{
    bool active = false;
    UINT sz = sizeof(active);
    return SUCCEEDED(list->GetPrivateData(kNativePredTag, &sz, &active)) && active;
}

void SetNativePredicationFlag(ID3D12GraphicsCommandList* list, bool active)
{
    list->SetPrivateData(kNativePredTag, sizeof(active), &active);
}

bool HasTexture(ID3D12Resource* res, UINT w, UINT h, DXGI_FORMAT fmt)
{
    if (res == nullptr)
        return false;
    const auto d = res->GetDesc();
    return d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.Width == w && d.Height == h && d.Format == fmt;
}

// ---------------------------------------------------------------------------
// D3D12 function pointers & hooks
// ---------------------------------------------------------------------------
using PFN_D3D12CreateDevice = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
using PFN_CreateComputePipelineState = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*,
                                                                   const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID,
                                                                   void**);
using PFN_CreatePipelineState = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device2*, const D3D12_PIPELINE_STATE_STREAM_DESC*,
                                                            REFIID, void**);
using PFN_CreatePipelineLibrary = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device1*, const void*, SIZE_T, REFIID, void**);
using PFN_LoadComputePipeline = HRESULT(STDMETHODCALLTYPE*)(ID3D12PipelineLibrary*, LPCWSTR,
                                                            const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**);
using PFN_LoadPipeline = HRESULT(STDMETHODCALLTYPE*)(ID3D12PipelineLibrary1*, LPCWSTR,
                                                     const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID, void**);
using PFN_CreateCommandList = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, D3D12_COMMAND_LIST_TYPE,
                                                          ID3D12CommandAllocator*, ID3D12PipelineState*, REFIID,
                                                          void**);
using PFN_AllocatorReset = HRESULT(STDMETHODCALLTYPE*)(ID3D12CommandAllocator*);
using PFN_ListClose = HRESULT(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*);
using PFN_ListReset = HRESULT(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12CommandAllocator*,
                                                  ID3D12PipelineState*);
using PFN_Dispatch = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT);
using PFN_SetPipelineState = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12PipelineState*);
using PFN_SetDescriptorHeaps = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, ID3D12DescriptorHeap* const*);
using PFN_SetComputeRootSignature = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12RootSignature*);
using PFN_SetComputeRootDescriptorTable = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT,
                                                                   D3D12_GPU_DESCRIPTOR_HANDLE);
using PFN_SetComputeRoot32BitConstant = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT);
using PFN_SetComputeRoot32BitConstants = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, const void*,
                                                                  UINT);
using PFN_SetComputeRootCBV = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_VIRTUAL_ADDRESS);
using PFN_SetComputeRootSRV = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_VIRTUAL_ADDRESS);
using PFN_SetComputeRootUAV = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_VIRTUAL_ADDRESS);
using PFN_SetPredication = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12Resource*, UINT64,
                                                    D3D12_PREDICATION_OP);

PFN_D3D12CreateDevice o_D3D12CreateDevice = nullptr;
PFN_CreateComputePipelineState o_CreateComputePipelineState = nullptr;
PFN_CreatePipelineState o_CreatePipelineState = nullptr;
PFN_CreatePipelineLibrary o_CreatePipelineLibrary = nullptr;
PFN_LoadComputePipeline o_LoadComputePipeline = nullptr;
PFN_LoadPipeline o_LoadPipeline = nullptr;
PFN_CreateCommandList o_CreateCommandList = nullptr;
PFN_AllocatorReset o_AllocatorReset = nullptr;
PFN_ListClose o_ListClose = nullptr;
PFN_ListReset o_ListReset = nullptr;
PFN_Dispatch o_Dispatch = nullptr;
PFN_SetPipelineState o_SetPipelineState = nullptr;
PFN_SetDescriptorHeaps o_SetDescriptorHeaps = nullptr;
PFN_SetComputeRootSignature o_SetComputeRootSignature = nullptr;
PFN_SetComputeRootDescriptorTable o_SetComputeRootDescriptorTable = nullptr;
PFN_SetComputeRoot32BitConstant o_SetComputeRoot32BitConstant = nullptr;
PFN_SetComputeRoot32BitConstants o_SetComputeRoot32BitConstants = nullptr;
PFN_SetComputeRootCBV o_SetComputeRootCBV = nullptr;
PFN_SetComputeRootSRV o_SetComputeRootSRV = nullptr;
PFN_SetComputeRootUAV o_SetComputeRootUAV = nullptr;
PFN_SetPredication o_SetPredication = nullptr;

std::mutex g_hookMutex;
bool g_deviceHooked = false;
bool g_libraryHooked = false;
#ifdef RE_BRIDGE_UNIVERSAL
std::array<void*, 2> g_deviceTargets {};
#endif

void RestoreComputeState(ID3D12GraphicsCommandList* list, const RecordingState* rec)
{
    if (rec == nullptr)
        return;

    if (rec->heapCount > 0 && o_SetDescriptorHeaps != nullptr)
        o_SetDescriptorHeaps(list, rec->heapCount, rec->heaps.data());

    if (rec->computeSignature != nullptr && o_SetComputeRootSignature != nullptr)
    {
        o_SetComputeRootSignature(list, rec->computeSignature);
        for (UINT i = 0; i < static_cast<UINT>(rec->computeArgs.size()); ++i)
        {
            const auto& arg = rec->computeArgs[i];
            switch (arg.type)
            {
            case RootArgType::Table:
                if (o_SetComputeRootDescriptorTable != nullptr)
                    o_SetComputeRootDescriptorTable(list, i, arg.table);
                break;
            case RootArgType::Constant:
                if (o_SetComputeRoot32BitConstant != nullptr)
                    o_SetComputeRoot32BitConstant(list, i, arg.constantVal, arg.destOffset);
                break;
            case RootArgType::Constants:
                if (o_SetComputeRoot32BitConstants != nullptr && !arg.constants.empty())
                    o_SetComputeRoot32BitConstants(list, i, static_cast<UINT>(arg.constants.size()),
                                                   arg.constants.data(), arg.destOffset);
                break;
            case RootArgType::CBV:
                if (o_SetComputeRootCBV != nullptr)
                    o_SetComputeRootCBV(list, i, arg.gpuAddr);
                break;
            case RootArgType::SRV:
                if (o_SetComputeRootSRV != nullptr)
                    o_SetComputeRootSRV(list, i, arg.gpuAddr);
                break;
            case RootArgType::UAV:
                if (o_SetComputeRootUAV != nullptr)
                    o_SetComputeRootUAV(list, i, arg.gpuAddr);
                break;
            case RootArgType::None:
                break;
            }
        }
    }

    if (rec->pipeline != nullptr && o_SetPipelineState != nullptr)
        o_SetPipelineState(list, rec->pipeline);
}

HRESULT STDMETHODCALLTYPE hkCreateComputePipelineState(ID3D12Device* dev,
                                                       const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc, REFIID riid,
                                                       void** out)
{
    const HRESULT hr = o_CreateComputePipelineState(dev, desc, riid, out);
    if (SUCCEEDED(hr) && desc != nullptr)
        TagPipeline(desc->CS, desc->pRootSignature, riid, out);
    return hr;
}

HRESULT STDMETHODCALLTYPE hkCreatePipelineState(ID3D12Device2* dev, const D3D12_PIPELINE_STATE_STREAM_DESC* desc,
                                                REFIID riid, void** out)
{
    const HRESULT hr = o_CreatePipelineState(dev, desc, riid, out);
    if (SUCCEEDED(hr))
    {
        D3D12_SHADER_BYTECODE cs {};
        ID3D12RootSignature* root = nullptr;
        if (ParseComputePipelineStream(desc, cs, root))
            TagPipeline(cs, root, riid, out);
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE hkLoadComputePipeline(ID3D12PipelineLibrary* lib, LPCWSTR name,
                                                const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc, REFIID riid, void** out)
{
    const HRESULT hr = o_LoadComputePipeline(lib, name, desc, riid, out);
    if (SUCCEEDED(hr) && desc != nullptr)
        TagPipeline(desc->CS, desc->pRootSignature, riid, out);
    return hr;
}

HRESULT STDMETHODCALLTYPE hkLoadPipeline(ID3D12PipelineLibrary1* lib, LPCWSTR name,
                                         const D3D12_PIPELINE_STATE_STREAM_DESC* desc, REFIID riid, void** out)
{
    const HRESULT hr = o_LoadPipeline(lib, name, desc, riid, out);
    if (SUCCEEDED(hr))
    {
        D3D12_SHADER_BYTECODE cs {};
        ID3D12RootSignature* root = nullptr;
        if (ParseComputePipelineStream(desc, cs, root))
            TagPipeline(cs, root, riid, out);
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE hkCreatePipelineLibrary(ID3D12Device1* dev, const void* data, SIZE_T size, REFIID riid,
                                                  void** out)
{
    const HRESULT hr = o_CreatePipelineLibrary(dev, data, size, riid, out);
    if (FAILED(hr) || out == nullptr || *out == nullptr)
        return hr;

    std::lock_guard lock(g_hookMutex);
    if (g_libraryHooked)
        return hr;

    auto* unk = static_cast<IUnknown*>(*out);
    ComPtr<ID3D12PipelineLibrary> lib;
    if (FAILED(unk->QueryInterface(IID_PPV_ARGS(&lib))))
        return hr;

    auto** vtable = *reinterpret_cast<void***>(lib.Get());
    o_LoadComputePipeline = reinterpret_cast<PFN_LoadComputePipeline>(vtable[10]);

    ComPtr<ID3D12PipelineLibrary1> lib1;
    if (SUCCEEDED(unk->QueryInterface(IID_PPV_ARGS(&lib1))))
    {
        auto** vtable1 = *reinterpret_cast<void***>(lib1.Get());
        o_LoadPipeline = reinterpret_cast<PFN_LoadPipeline>(vtable1[13]);
    }

    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    DetourAttach(reinterpret_cast<PVOID*>(&o_LoadComputePipeline), hkLoadComputePipeline);
    if (o_LoadPipeline != nullptr)
        DetourAttach(reinterpret_cast<PVOID*>(&o_LoadPipeline), hkLoadPipeline);
    if (const auto err = DetourTransactionCommit(); err == NO_ERROR)
    {
        g_libraryHooked = true;
        BRIDGE_LOG_INFO("Hooked ID3D12PipelineLibrary::LoadComputePipeline/LoadPipeline");
    }
    else
    {
        o_LoadComputePipeline = nullptr;
        o_LoadPipeline = nullptr;
        BRIDGE_LOG_WARN("Failed to hook ID3D12PipelineLibrary: %ld", err);
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE hkCreateCommandList(ID3D12Device* dev, UINT nodeMask, D3D12_COMMAND_LIST_TYPE type,
                                              ID3D12CommandAllocator* allocator, ID3D12PipelineState* initialPso,
                                              REFIID riid, void** out)
{
    const HRESULT hr = o_CreateCommandList(dev, nodeMask, type, allocator, initialPso, riid, out);
    if (SUCCEEDED(hr) && !g_inBridgeEvaluate && type == D3D12_COMMAND_LIST_TYPE_DIRECT && out != nullptr &&
        *out != nullptr)
    {
        ComPtr<ID3D12GraphicsCommandList> list;
        if (riid == __uuidof(ID3D12GraphicsCommandList))
            list = static_cast<ID3D12GraphicsCommandList*>(*out);
        else
            static_cast<IUnknown*>(*out)->QueryInterface(IID_PPV_ARGS(&list));

        if (list)
        {
            list->SetPrivateDataInterface(kAllocatorTag, allocator);
            SetNativePredicationFlag(list.Get(), false);
            OpenRecording(list.Get(), initialPso);
        }
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE hkAllocatorReset(ID3D12CommandAllocator* allocator)
{
    const HRESULT hr = o_AllocatorReset(allocator);
    if (SUCCEEDED(hr) && allocator != nullptr)
    {
        const UINT zero = 0;
        allocator->SetPrivateData(kPredicateSlotTag, sizeof(zero), &zero);
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE hkListClose(ID3D12GraphicsCommandList* list)
{
    if (!g_inBridgeEvaluate)
    {
        CloseRecording(list);
        ClearActiveFrame(list);
    }
    return o_ListClose(list);
}

HRESULT STDMETHODCALLTYPE hkListReset(ID3D12GraphicsCommandList* list, ID3D12CommandAllocator* allocator,
                                      ID3D12PipelineState* initialPso)
{
    const HRESULT hr = o_ListReset(list, allocator, initialPso);
    if (SUCCEEDED(hr) && !g_inBridgeEvaluate && list != nullptr)
    {
        list->SetPrivateDataInterface(kAllocatorTag, allocator);
        SetNativePredicationFlag(list, false);
        ClearActiveFrame(list);
        OpenRecording(list, initialPso);
    }
    return hr;
}

void STDMETHODCALLTYPE hkSetPipelineState(ID3D12GraphicsCommandList* list, ID3D12PipelineState* pso)
{
    if (!g_inBridgeEvaluate)
    {
        if (auto* rec = GetRecording(list))
            rec->pipeline = pso;
    }
    o_SetPipelineState(list, pso);
}

void STDMETHODCALLTYPE hkSetDescriptorHeaps(ID3D12GraphicsCommandList* list, UINT count,
                                            ID3D12DescriptorHeap* const* heaps)
{
    if (!g_inBridgeEvaluate)
    {
        if (auto* rec = GetRecording(list))
        {
            rec->heapCount = (count <= 2) ? count : 2;
            for (UINT i = 0; i < rec->heapCount; ++i)
                rec->heaps[i] = heaps[i];
        }
    }
    o_SetDescriptorHeaps(list, count, heaps);
}

void STDMETHODCALLTYPE hkSetComputeRootSignature(ID3D12GraphicsCommandList* list, ID3D12RootSignature* sig)
{
    if (!g_inBridgeEvaluate)
    {
        if (auto* rec = GetRecording(list))
        {
            rec->computeSignature = sig;
            rec->computeArgs.clear();
            rec->trackingComputeArgs = IsTrackedRootSignature(sig);
        }
    }
    o_SetComputeRootSignature(list, sig);
}

void STDMETHODCALLTYPE hkSetComputeRootDescriptorTable(ID3D12GraphicsCommandList* list, UINT idx,
                                                       D3D12_GPU_DESCRIPTOR_HANDLE handle)
{
    if (!g_inBridgeEvaluate)
    {
        if (auto* rec = GetRecording(list); rec != nullptr && rec->trackingComputeArgs)
        {
            if (rec->computeArgs.size() <= idx)
                rec->computeArgs.resize(idx + 1);
            rec->computeArgs[idx].type = RootArgType::Table;
            rec->computeArgs[idx].table = handle;
        }
    }
    o_SetComputeRootDescriptorTable(list, idx, handle);
}

void STDMETHODCALLTYPE hkSetComputeRoot32BitConstant(ID3D12GraphicsCommandList* list, UINT idx, UINT data, UINT offset)
{
    if (!g_inBridgeEvaluate)
    {
        if (auto* rec = GetRecording(list); rec != nullptr && rec->trackingComputeArgs)
        {
            if (rec->computeArgs.size() <= idx)
                rec->computeArgs.resize(idx + 1);
            rec->computeArgs[idx].type = RootArgType::Constant;
            rec->computeArgs[idx].constantVal = data;
            rec->computeArgs[idx].destOffset = offset;
        }
    }
    o_SetComputeRoot32BitConstant(list, idx, data, offset);
}

void STDMETHODCALLTYPE hkSetComputeRoot32BitConstants(ID3D12GraphicsCommandList* list, UINT idx, UINT count,
                                                      const void* data, UINT offset)
{
    if (!g_inBridgeEvaluate)
    {
        if (auto* rec = GetRecording(list); rec != nullptr && rec->trackingComputeArgs && data != nullptr)
        {
            if (rec->computeArgs.size() <= idx)
                rec->computeArgs.resize(idx + 1);
            auto& arg = rec->computeArgs[idx];
            arg.type = RootArgType::Constants;
            arg.destOffset = offset;
            arg.constants.resize(count);
            std::memcpy(arg.constants.data(), data, static_cast<size_t>(count) * sizeof(uint32_t));
        }
    }
    o_SetComputeRoot32BitConstants(list, idx, count, data, offset);
}

void STDMETHODCALLTYPE hkSetComputeRootCBV(ID3D12GraphicsCommandList* list, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS addr)
{
    if (!g_inBridgeEvaluate)
    {
        if (auto* rec = GetRecording(list); rec != nullptr && rec->trackingComputeArgs)
        {
            if (rec->computeArgs.size() <= idx)
                rec->computeArgs.resize(idx + 1);
            rec->computeArgs[idx].type = RootArgType::CBV;
            rec->computeArgs[idx].gpuAddr = addr;
        }
    }
    o_SetComputeRootCBV(list, idx, addr);
}

void STDMETHODCALLTYPE hkSetComputeRootSRV(ID3D12GraphicsCommandList* list, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS addr)
{
    if (!g_inBridgeEvaluate)
    {
        if (auto* rec = GetRecording(list); rec != nullptr && rec->trackingComputeArgs)
        {
            if (rec->computeArgs.size() <= idx)
                rec->computeArgs.resize(idx + 1);
            rec->computeArgs[idx].type = RootArgType::SRV;
            rec->computeArgs[idx].gpuAddr = addr;
        }
    }
    o_SetComputeRootSRV(list, idx, addr);
}

void STDMETHODCALLTYPE hkSetComputeRootUAV(ID3D12GraphicsCommandList* list, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS addr)
{
    if (!g_inBridgeEvaluate)
    {
        if (auto* rec = GetRecording(list); rec != nullptr && rec->trackingComputeArgs)
        {
            if (rec->computeArgs.size() <= idx)
                rec->computeArgs.resize(idx + 1);
            rec->computeArgs[idx].type = RootArgType::UAV;
            rec->computeArgs[idx].gpuAddr = addr;
        }
    }
    o_SetComputeRootUAV(list, idx, addr);
}

void STDMETHODCALLTYPE hkSetPredication(ID3D12GraphicsCommandList* list, ID3D12Resource* buf, UINT64 offset,
                                        D3D12_PREDICATION_OP op)
{
    if (!g_inBridgeEvaluate && list != nullptr)
        SetNativePredicationFlag(list, buf != nullptr);
    o_SetPredication(list, buf, offset, op);
}

bool ArmAccumulationPredicate(ID3D12GraphicsCommandList* list, ID3D12Resource*& outBuf, UINT64& outOffset)
{
    outBuf = nullptr;
    outOffset = 0;
    if (!g_lastDispatchSucceeded.load(std::memory_order_relaxed))
        return false;

    ComPtr<ID3D12CommandAllocator> allocator;
    UINT sz = sizeof(ID3D12CommandAllocator*);
    if (FAILED(list->GetPrivateData(kAllocatorTag, &sz, allocator.GetAddressOf())) || !allocator)
        return false;

    UINT slot = 0;
    sz = sizeof(slot);
    const HRESULT hr = allocator->GetPrivateData(kPredicateSlotTag, &sz, &slot);
    if ((FAILED(hr) && hr != DXGI_ERROR_NOT_FOUND) || slot >= kPredicateSlots)
        return false;

    auto buf = GetOrCreatePredicateBuffer(allocator.Get());
    const UINT64 offset = static_cast<UINT64>(slot) * sizeof(UINT64);
    const UINT nextSlot = slot + 1;
    if (!buf || FAILED(allocator->SetPrivateData(kPredicateSlotTag, sizeof(nextSlot), &nextSlot)) ||
        !WritePredicate(buf.Get(), offset, 1))
        return false;

    std::lock_guard lock(g_activeFramesMutex);
    auto it = g_activeFrames.find(list);
    if (it == g_activeFrames.end() || it->second.predicateBuf)
        return false;

    it->second.predicateBuf = buf;
    it->second.predicateOffset = offset;
    outBuf = buf.Get();
    outOffset = offset;
    return true;
}

void STDMETHODCALLTYPE hkDispatch(ID3D12GraphicsCommandList* list, UINT x, UINT y, UINT z)
{
    if (!g_inBridgeEvaluate)
    {
        auto* rec = GetRecording(list);
        const Pass pass = (rec != nullptr) ? GetPass(rec->pipeline) : Pass::None;
        if (pass != Pass::None)
        {
            if (rec->computeSignature != nullptr && !rec->trackingComputeArgs)
                TrackRootSignature(rec->computeSignature);

            if (pass == Pass::PrepareColor)
            {
                ClearActiveFrame(list);
                bridge::re4::NativeFrameSnapshot snap {};
                if (bridge::re4::PopNativeFrame(snap))
                {
                    std::lock_guard lock(g_activeFramesMutex);
                    auto& frame = g_activeFrames[list];
                    frame.snap = std::move(snap);
                    frame.hasSnap = true;
                }
                o_Dispatch(list, x, y, z);
                return;
            }

            if (pass == Pass::ReconstructDepth)
            {
                o_Dispatch(list, x, y, z);
                return;
            }

            if (pass == Pass::Accumulate)
            {
                {
                    std::lock_guard lock(g_activeFramesMutex);
                    g_activeFrames[list].accumulated = true;
                }

                if (!HasNativePredication(list) && o_SetPredication != nullptr && o_AllocatorReset != nullptr)
                {
                    ID3D12Resource* predBuf = nullptr;
                    UINT64 predOff = 0;
                    if (ArmAccumulationPredicate(list, predBuf, predOff))
                    {
                        o_SetPredication(list, predBuf, predOff, D3D12_PREDICATION_OP_EQUAL_ZERO);
                        o_Dispatch(list, x, y, z);
                        o_SetPredication(list, nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
                        return;
                    }
                }
                o_Dispatch(list, x, y, z);
                return;
            }

            if (pass == Pass::Sharpen && !HasNativePredication(list))
            {
                decltype(g_activeFrames)::node_type node;
                {
                    std::lock_guard lock(g_activeFramesMutex);
                    node = g_activeFrames.extract(list);
                }

                if (!node.empty() && node.mapped().accumulated && node.mapped().hasSnap)
                {
                    const auto& frame = node.mapped();
                    const auto& s = frame.snap;
                    const bool valid =
                        std::isfinite(s.jitterX) && std::isfinite(s.jitterY) && std::abs(s.jitterX) <= 2.0f &&
                        std::abs(s.jitterY) <= 2.0f && s.renderWidth > 0 && s.renderHeight > 0 &&
                        s.renderWidth <= s.displayWidth && s.renderHeight <= s.displayHeight &&
                        HasTexture(s.color.Get(), s.renderWidth, s.renderHeight, DXGI_FORMAT_R11G11B10_FLOAT) &&
                        HasTexture(s.motion.Get(), s.renderWidth, s.renderHeight, DXGI_FORMAT_R16G16_FLOAT) &&
                        HasTexture(s.depth.Get(), s.renderWidth, s.renderHeight, DXGI_FORMAT_R32_FLOAT) &&
                        HasTexture(s.output.Get(), s.displayWidth, s.displayHeight, DXGI_FORMAT_R11G11B10_FLOAT) &&
                        (s.output->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0;

                    if (valid)
                    {
                        ComPtr<ID3D12Device> device;
                        if (SUCCEEDED(list->GetDevice(IID_PPV_ARGS(&device))) && device)
                        {
                            bool ok = false;
                            {
                                EvalGuard guard;
                                ok = bridge::fsr2::Dispatch(device.Get(), list, s);
                                RestoreComputeState(list, rec);
                            }

                            g_lastDispatchSucceeded.store(ok, std::memory_order_relaxed);
                            if (ok)
                            {
                                // Skip native accumulation on the GPU and skip native RCAS right here.
                                WritePredicate(frame.predicateBuf.Get(), frame.predicateOffset, 0);
                                return;
                            }
                        }
                    }
                }
            }
        }
    }
    o_Dispatch(list, x, y, z);
}

HRESULT WINAPI hkD3D12CreateDevice(IUnknown* adapter, D3D_FEATURE_LEVEL minLevel, REFIID riid, void** outDevice)
{
#ifdef RE_BRIDGE_UNIVERSAL
    HMODULE caller = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       static_cast<LPCWSTR>(_ReturnAddress()), &caller);
#endif
    const HRESULT hr = o_D3D12CreateDevice(adapter, minLevel, riid, outDevice);
    if (SUCCEEDED(hr) && outDevice != nullptr && *outDevice != nullptr)
    {
#ifdef RE_BRIDGE_UNIVERSAL
        static std::atomic<unsigned> observations { 0 };
        if (observations.fetch_add(1, std::memory_order_relaxed) < 8)
        {
            wchar_t path[MAX_PATH] {};
            if (caller) GetModuleFileNameW(caller, path, _countof(path));
            BRIDGE_LOG_INFO("Observed D3D12CreateDevice from %ls, device=%p", path[0] ? path : L"unknown", *outDevice);
        }
#endif
        static std::atomic_flag logged {};
        if (!logged.test_and_set()) BRIDGE_LOG_INFO("Observed successful D3D12CreateDevice");
        ComPtr<ID3D12Device> device;
        if (riid == __uuidof(ID3D12Device))
            device = static_cast<ID3D12Device*>(*outDevice);
        else
            static_cast<IUnknown*>(*outDevice)->QueryInterface(IID_PPV_ARGS(&device));

        if (device)
            EnsureDeviceHooked(device.Get());
    }
    return hr;
}
} // namespace

bool InstallD3D12CreateDeviceHook()
{
    std::lock_guard lock(g_hookMutex);
    if (o_D3D12CreateDevice != nullptr)
        return true;

    HMODULE d3d12Mod = GetModuleHandleW(L"d3d12.dll");
    if (d3d12Mod == nullptr)
        d3d12Mod = LoadLibraryW(L"d3d12.dll");
    if (d3d12Mod == nullptr)
    {
        BRIDGE_LOG_WARN("d3d12.dll not available yet");
        return false;
    }

    auto* fn = reinterpret_cast<PFN_D3D12CreateDevice>(GetProcAddress(d3d12Mod, "D3D12CreateDevice"));
    if (fn == nullptr)
        return false;

    o_D3D12CreateDevice = fn;
    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    DetourAttach(reinterpret_cast<PVOID*>(&o_D3D12CreateDevice), hkD3D12CreateDevice);
    if (const auto err = DetourTransactionCommit(); err != NO_ERROR)
    {
        o_D3D12CreateDevice = nullptr;
        BRIDGE_LOG_WARN("Failed to hook D3D12CreateDevice: %ld", err);
        return false;
    }

    BRIDGE_LOG_INFO("Hooked D3D12CreateDevice at %p", fn);
    return true;
}

#ifdef RE_BRIDGE_UNIVERSAL
// Before any game pipeline is recognized, a helper can create a device with
// different implementation addresses. Replace those hooks when the game
// creates its device instead of retaining the helper's vtable targets.
bool DetachDeviceHooksLocked()
{
    if (DetourTransactionBegin() != NO_ERROR) return false;
    DetourUpdateThread(GetCurrentThread());
    const auto detach = [](auto& original, auto hook) {
        if (original) DetourDetach(reinterpret_cast<PVOID*>(&original), reinterpret_cast<PVOID>(hook));
    };
    detach(o_CreateComputePipelineState, hkCreateComputePipelineState);
    detach(o_CreateCommandList, hkCreateCommandList);
    detach(o_CreatePipelineLibrary, hkCreatePipelineLibrary);
    detach(o_CreatePipelineState, hkCreatePipelineState);
    detach(o_LoadComputePipeline, hkLoadComputePipeline);
    detach(o_LoadPipeline, hkLoadPipeline);
    detach(o_AllocatorReset, hkAllocatorReset);
    detach(o_ListClose, hkListClose);
    detach(o_ListReset, hkListReset);
    detach(o_Dispatch, hkDispatch);
    detach(o_SetPipelineState, hkSetPipelineState);
    detach(o_SetDescriptorHeaps, hkSetDescriptorHeaps);
    detach(o_SetComputeRootSignature, hkSetComputeRootSignature);
    detach(o_SetComputeRootDescriptorTable, hkSetComputeRootDescriptorTable);
    detach(o_SetComputeRoot32BitConstant, hkSetComputeRoot32BitConstant);
    detach(o_SetComputeRoot32BitConstants, hkSetComputeRoot32BitConstants);
    detach(o_SetComputeRootCBV, hkSetComputeRootCBV);
    detach(o_SetComputeRootSRV, hkSetComputeRootSRV);
    detach(o_SetComputeRootUAV, hkSetComputeRootUAV);
    detach(o_SetPredication, hkSetPredication);
    const auto err = DetourTransactionCommit();
    if (err != NO_ERROR)
    {
        BRIDGE_LOG_WARN("Could not replace helper device hooks: %ld", err);
        return false;
    }
    o_CreateComputePipelineState = nullptr;
    o_CreateCommandList = nullptr;
    o_CreatePipelineLibrary = nullptr;
    o_CreatePipelineState = nullptr;
    o_LoadComputePipeline = nullptr;
    o_LoadPipeline = nullptr;
    o_AllocatorReset = nullptr;
    o_ListClose = nullptr;
    o_ListReset = nullptr;
    o_Dispatch = nullptr;
    o_SetPipelineState = nullptr;
    o_SetDescriptorHeaps = nullptr;
    o_SetComputeRootSignature = nullptr;
    o_SetComputeRootDescriptorTable = nullptr;
    o_SetComputeRoot32BitConstant = nullptr;
    o_SetComputeRoot32BitConstants = nullptr;
    o_SetComputeRootCBV = nullptr;
    o_SetComputeRootSRV = nullptr;
    o_SetComputeRootUAV = nullptr;
    o_SetPredication = nullptr;
    g_deviceHooked = false;
    g_libraryHooked = false;
    return true;
}
#endif

bool EnsureDeviceHooked(ID3D12Device* device)
{
    if (device == nullptr)
        return false;

    std::lock_guard lock(g_hookMutex);
    if (g_deviceHooked)
#ifdef RE_BRIDGE_UNIVERSAL
    {
        auto** table = *reinterpret_cast<void***>(device);
        if (g_deviceTargets[0] == table[11] && g_deviceTargets[1] == table[12]) return true;
        if (g_pipelineTagGen.load(std::memory_order_acquire) != 1 || !DetachDeviceHooksLocked()) return false;
        BRIDGE_LOG_INFO("Replacing helper device hooks with a different device implementation");
    }
#else
        return true;
#endif

    auto** devVtbl = *reinterpret_cast<void***>(device);
    o_CreateComputePipelineState = reinterpret_cast<PFN_CreateComputePipelineState>(devVtbl[11]);
    o_CreateCommandList = reinterpret_cast<PFN_CreateCommandList>(devVtbl[12]);

    ComPtr<ID3D12Device1> dev1;
    if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dev1))))
    {
        o_CreatePipelineLibrary =
            reinterpret_cast<PFN_CreatePipelineLibrary>((*reinterpret_cast<void***>(dev1.Get()))[44]);

        // Also hook ID3D12PipelineLibrary vtable directly via an empty dummy library
        // in case REFramework loaded this plugin after re4.exe created its pipeline library.
        if (!g_libraryHooked)
        {
            ComPtr<ID3D12PipelineLibrary> dummyLib;
            if (SUCCEEDED(dev1->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&dummyLib))) && dummyLib)
            {
                o_LoadComputePipeline =
                    reinterpret_cast<PFN_LoadComputePipeline>((*reinterpret_cast<void***>(dummyLib.Get()))[10]);
                ComPtr<ID3D12PipelineLibrary1> dummyLib1;
                if (SUCCEEDED(dummyLib.As(&dummyLib1)) && dummyLib1)
                {
                    o_LoadPipeline =
                        reinterpret_cast<PFN_LoadPipeline>((*reinterpret_cast<void***>(dummyLib1.Get()))[13]);
                }
            }
        }
    }

    ComPtr<ID3D12Device2> dev2;
    if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dev2))))
        o_CreatePipelineState = reinterpret_cast<PFN_CreatePipelineState>((*reinterpret_cast<void***>(dev2.Get()))[47]);

    // Create a temporary allocator + command list to obtain their real vtable entries.
    ComPtr<ID3D12CommandAllocator> dummyAlloc;
    ComPtr<ID3D12GraphicsCommandList> dummyList;
    if (SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&dummyAlloc))) &&
        dummyAlloc)
    {
        o_AllocatorReset = reinterpret_cast<PFN_AllocatorReset>((*reinterpret_cast<void***>(dummyAlloc.Get()))[8]);

        if (SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, dummyAlloc.Get(), nullptr,
                                                IID_PPV_ARGS(&dummyList))) &&
            dummyList)
        {
            dummyList->Close();
            auto** listVtbl = *reinterpret_cast<void***>(dummyList.Get());
            o_ListClose = reinterpret_cast<PFN_ListClose>(listVtbl[9]);
            o_ListReset = reinterpret_cast<PFN_ListReset>(listVtbl[10]);
            o_Dispatch = reinterpret_cast<PFN_Dispatch>(listVtbl[14]);
            o_SetPipelineState = reinterpret_cast<PFN_SetPipelineState>(listVtbl[25]);
            o_SetDescriptorHeaps = reinterpret_cast<PFN_SetDescriptorHeaps>(listVtbl[28]);
            o_SetComputeRootSignature = reinterpret_cast<PFN_SetComputeRootSignature>(listVtbl[29]);
            o_SetComputeRootDescriptorTable = reinterpret_cast<PFN_SetComputeRootDescriptorTable>(listVtbl[31]);
            o_SetComputeRoot32BitConstant = reinterpret_cast<PFN_SetComputeRoot32BitConstant>(listVtbl[33]);
            o_SetComputeRoot32BitConstants = reinterpret_cast<PFN_SetComputeRoot32BitConstants>(listVtbl[35]);
            o_SetComputeRootCBV = reinterpret_cast<PFN_SetComputeRootCBV>(listVtbl[37]);
            o_SetComputeRootSRV = reinterpret_cast<PFN_SetComputeRootSRV>(listVtbl[39]);
            o_SetComputeRootUAV = reinterpret_cast<PFN_SetComputeRootUAV>(listVtbl[41]);
            o_SetPredication = reinterpret_cast<PFN_SetPredication>(listVtbl[55]);
        }
    }

    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    DetourAttach(reinterpret_cast<PVOID*>(&o_CreateComputePipelineState), hkCreateComputePipelineState);
    DetourAttach(reinterpret_cast<PVOID*>(&o_CreateCommandList), hkCreateCommandList);
    if (o_CreatePipelineLibrary != nullptr)
        DetourAttach(reinterpret_cast<PVOID*>(&o_CreatePipelineLibrary), hkCreatePipelineLibrary);
    if (!g_libraryHooked && o_LoadComputePipeline != nullptr)
        DetourAttach(reinterpret_cast<PVOID*>(&o_LoadComputePipeline), hkLoadComputePipeline);
    if (!g_libraryHooked && o_LoadPipeline != nullptr)
        DetourAttach(reinterpret_cast<PVOID*>(&o_LoadPipeline), hkLoadPipeline);
    if (o_CreatePipelineState != nullptr)
        DetourAttach(reinterpret_cast<PVOID*>(&o_CreatePipelineState), hkCreatePipelineState);
    if (o_AllocatorReset != nullptr)
        DetourAttach(reinterpret_cast<PVOID*>(&o_AllocatorReset), hkAllocatorReset);
    if (o_ListClose != nullptr)
        DetourAttach(reinterpret_cast<PVOID*>(&o_ListClose), hkListClose);
    if (o_ListReset != nullptr)
        DetourAttach(reinterpret_cast<PVOID*>(&o_ListReset), hkListReset);
    if (o_Dispatch != nullptr)
        DetourAttach(reinterpret_cast<PVOID*>(&o_Dispatch), hkDispatch);
    if (o_SetPipelineState != nullptr)
        DetourAttach(reinterpret_cast<PVOID*>(&o_SetPipelineState), hkSetPipelineState);
    if (o_SetDescriptorHeaps != nullptr)
        DetourAttach(reinterpret_cast<PVOID*>(&o_SetDescriptorHeaps), hkSetDescriptorHeaps);
    if (o_SetComputeRootSignature != nullptr)
        DetourAttach(reinterpret_cast<PVOID*>(&o_SetComputeRootSignature), hkSetComputeRootSignature);
    if (o_SetComputeRootDescriptorTable != nullptr)
        DetourAttach(reinterpret_cast<PVOID*>(&o_SetComputeRootDescriptorTable), hkSetComputeRootDescriptorTable);
    if (o_SetComputeRoot32BitConstant != nullptr)
        DetourAttach(reinterpret_cast<PVOID*>(&o_SetComputeRoot32BitConstant), hkSetComputeRoot32BitConstant);
    if (o_SetComputeRoot32BitConstants != nullptr)
        DetourAttach(reinterpret_cast<PVOID*>(&o_SetComputeRoot32BitConstants), hkSetComputeRoot32BitConstants);
    if (o_SetComputeRootCBV != nullptr)
        DetourAttach(reinterpret_cast<PVOID*>(&o_SetComputeRootCBV), hkSetComputeRootCBV);
    if (o_SetComputeRootSRV != nullptr)
        DetourAttach(reinterpret_cast<PVOID*>(&o_SetComputeRootSRV), hkSetComputeRootSRV);
    if (o_SetComputeRootUAV != nullptr)
        DetourAttach(reinterpret_cast<PVOID*>(&o_SetComputeRootUAV), hkSetComputeRootUAV);
    if (o_SetPredication != nullptr)
        DetourAttach(reinterpret_cast<PVOID*>(&o_SetPredication), hkSetPredication);

    if (const auto err = DetourTransactionCommit(); err != NO_ERROR)
    {
        BRIDGE_LOG_ERROR("Failed to hook D3D12 device/command list vtables: %ld", err);
        return false;
    }

    g_deviceHooked = true;
#ifdef RE_BRIDGE_UNIVERSAL
    g_deviceTargets = { devVtbl[11], devVtbl[12] };
#endif
    if (o_LoadComputePipeline != nullptr)
        g_libraryHooked = true;
    BRIDGE_LOG_INFO("Hooked D3D12 device (%p) and command list vtables (zero descriptor tracking)", device);
    return true;
}
} // namespace bridge::d3d12
