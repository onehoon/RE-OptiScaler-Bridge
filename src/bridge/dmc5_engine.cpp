#include "dmc5_engine.h"

#include "frame_snapshot.h"
#include "fsr2_client.h"
#include "bridge_fallback.h"
#include "log.h"
#include "mip_bias.h"
#include "mv_convert.h"

#include <d3d12.h>
#include <detours.h>
#include <windows.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <vector>

namespace bridge::dmc5
{
using Microsoft::WRL::ComPtr;

namespace
{
struct Dmc5FrameEntry
{
    bridge::NativeFrameSnapshot snap {};
    ComPtr<ID3D12Resource> altColor; // Other ping-pong buffer (pre-FXAA ToneMapping output)
    float deltaJitterNdcX = 0.0f;
    float deltaJitterNdcY = 0.0f;
};

struct CmdListState
{
    ID3D12PipelineState* pso = nullptr;
    ID3D12PipelineState* deferredBloomPso = nullptr;
    ID3D12PipelineState* deferredToneMapPso = nullptr;
    ID3D12RootSignature* graphicsRootSig = nullptr;
    std::array<ID3D12DescriptorHeap*, 2> heaps {};
    UINT heapCount = 0;
    bool fxaaSkipped = false;
    bool bloomDeferred = false;
    bool toneMapDeferred = false;
    bool sawToneMap = false;
    bool sawPostToneMapPass = false;
    // Live graphics root bindings (RE Engine skips redundant SetGraphicsRoot* calls across passes!)
    std::array<D3D12_GPU_VIRTUAL_ADDRESS, 10> curCbv {};
    std::array<D3D12_GPU_DESCRIPTOR_HANDLE, 8> curTable {};
    // Snapshots captured at BloomComposite and ToneMapping draw calls
    std::array<D3D12_GPU_VIRTUAL_ADDRESS, 10> bloomCbv {};
    std::array<D3D12_GPU_DESCRIPTOR_HANDLE, 8> bloomTable {};
    std::array<D3D12_GPU_VIRTUAL_ADDRESS, 10> tmCbv {};
    std::array<D3D12_GPU_DESCRIPTOR_HANDLE, 8> tmTable {};
    D3D12_GPU_VIRTUAL_ADDRESS copyCbv2 = 0;
};

// Stream subobject parser for ID3D12Device2::CreatePipelineState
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

bool ParseGraphicsStreamPS(const D3D12_PIPELINE_STATE_STREAM_DESC* desc, D3D12_SHADER_BYTECODE& outVs,
                           D3D12_SHADER_BYTECODE& outPs, D3D12_RT_FORMAT_ARRAY& outRtv, D3D12_BLEND_DESC& outBlend)
{
    outVs = {};
    outPs = {};
    outRtv = {};
    outBlend = {};
    if (desc == nullptr || desc->pPipelineStateSubobjectStream == nullptr || desc->SizeInBytes < sizeof(void*))
        return false;

    const auto* cursor = static_cast<const uint8_t*>(desc->pPipelineStateSubobjectStream);
    const auto* end = cursor + desc->SizeInBytes;
    bool foundPs = false;
    while (cursor + sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE) <= end)
    {
        const auto type = *reinterpret_cast<const D3D12_PIPELINE_STATE_SUBOBJECT_TYPE*>(cursor);
        const size_t step = SubobjectStepSize(type);
        if (step == 0 || cursor + step > end)
            break;

        if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS)
            outVs = reinterpret_cast<const StreamSubobject<D3D12_SHADER_BYTECODE>*>(cursor)->inner;
        else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS)
        {
            outPs = reinterpret_cast<const StreamSubobject<D3D12_SHADER_BYTECODE>*>(cursor)->inner;
            foundPs = true;
        }
        else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS)
            outRtv = reinterpret_cast<const StreamSubobject<D3D12_RT_FORMAT_ARRAY>*>(cursor)->inner;
        else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND)
            outBlend = reinterpret_cast<const StreamSubobject<D3D12_BLEND_DESC>*>(cursor)->inner;

        cursor += step;
    }
    return foundPs;
}

struct PsoSet
{
    static constexpr size_t kMax = 8;
    std::array<std::atomic<ID3D12PipelineState*>, kMax> items {};

    void Add(ID3D12PipelineState* pso)
    {
        if (pso == nullptr)
            return;
        for (auto& slot : items)
        {
            ID3D12PipelineState* cur = slot.load(std::memory_order_acquire);
            if (cur == pso)
                return;
            if (cur == nullptr)
            {
                ID3D12PipelineState* expected = nullptr;
                if (slot.compare_exchange_strong(expected, pso, std::memory_order_release, std::memory_order_relaxed))
                    return;
                if (expected == pso)
                    return;
            }
        }
    }

    bool Contains(ID3D12PipelineState* pso) const
    {
        if (pso == nullptr)
            return false;
        for (const auto& slot : items)
        {
            ID3D12PipelineState* cur = slot.load(std::memory_order_relaxed);
            if (cur == nullptr)
                return false;
            if (cur == pso)
                return true;
        }
        return false;
    }
};

PsoSet g_upscalePsos;
PsoSet g_fxaaPsos;
PsoSet g_toneMapPsos;
PsoSet g_bloomCompositePsos;
PsoSet g_bloomExtractPsos;
std::atomic<bool> g_hooksActive { false };
std::atomic<bool> g_upscalerActive { false };
std::atomic<bool> g_optiScalerFailed { false };
#ifdef RE_BRIDGE_UNIVERSAL
std::atomic<bool> g_gameDx12 { false };
#endif

bool CanUseDmc5Bridge()
{
#ifdef RE_BRIDGE_UNIVERSAL
    return bridge::CanUseDmc5Bridge(g_gameDx12.load(std::memory_order_acquire), bridge::fsr2::IsReady(),
                                    g_optiScalerFailed.load(std::memory_order_acquire));
#else
    return !g_optiScalerFailed.load(std::memory_order_acquire);
#endif
}
std::atomic<uint64_t> g_taaFrame { 0 };
std::atomic<uint64_t> g_lastUpscaleFrame { 0 };
// When > 0, an intermediate post-ToneMapping pass (such as the ESC pause-menu blur PSO 1416)
// is active between ToneMapping and CopyImageWithDepth, so ToneMapping must run in-place.
std::atomic<uint32_t> g_postToneMapBypassFrames { 0 };

std::mutex g_upscaledHdrMutex;
ComPtr<ID3D12Resource> g_upscaledHdr;
ComPtr<ID3D12Resource> g_prevCleanHdr; // Stabilized pre-Bloom HDR copy for jitter-free BloomExtract
ComPtr<ID3D12DescriptorHeap> g_nativeTmRtvHeap;
std::atomic<ID3D12Resource*> g_upscaledHdrFast { nullptr };
std::atomic<ID3D12Resource*> g_prevCleanHdrFast { nullptr };
std::atomic<bool> g_prevCleanHdrValid { false };
std::atomic<SIZE_T> g_nativeTmRtvFast { 0 };
std::atomic<SIZE_T> g_upscaledHdrRtvFast { 0 };
std::atomic<UINT> g_upscaledHdrWidth { 0 };
std::atomic<UINT> g_upscaledHdrHeight { 0 };

ID3D12Resource* EnsureUpscaledHdr(ID3D12Device* dev, UINT width, UINT height,
                                  D3D12_CPU_DESCRIPTOR_HANDLE& outFinalRtvHandle,
                                  D3D12_CPU_DESCRIPTOR_HANDLE& outHdrRtvHandle, ID3D12Resource*& outPrevCleanHdr)
{
    outFinalRtvHandle = {};
    outHdrRtvHandle = {};
    outPrevCleanHdr = nullptr;
    if (dev == nullptr || width == 0 || height == 0)
        return nullptr;

    // Lock-free steady-state fast path (zero mutex overhead per frame)
    if (g_upscaledHdrWidth.load(std::memory_order_acquire) == width &&
        g_upscaledHdrHeight.load(std::memory_order_relaxed) == height)
    {
        ID3D12Resource* cached = g_upscaledHdrFast.load(std::memory_order_relaxed);
        const SIZE_T cachedFinalRtv = g_nativeTmRtvFast.load(std::memory_order_relaxed);
        const SIZE_T cachedHdrRtv = g_upscaledHdrRtvFast.load(std::memory_order_relaxed);
        if (cached != nullptr && cachedFinalRtv != 0 && cachedHdrRtv != 0)
        {
            outFinalRtvHandle.ptr = cachedFinalRtv;
            outHdrRtvHandle.ptr = cachedHdrRtv;
            outPrevCleanHdr = g_prevCleanHdrFast.load(std::memory_order_relaxed);
            return cached;
        }
    }

    std::lock_guard lock(g_upscaledHdrMutex);
    const UINT rtvInc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    if (!g_nativeTmRtvHeap)
    {
        D3D12_DESCRIPTOR_HEAP_DESC hd {};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        hd.NumDescriptors = 2;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_nativeTmRtvHeap))) || !g_nativeTmRtvHeap)
            return nullptr;
        const SIZE_T basePtr = g_nativeTmRtvHeap->GetCPUDescriptorHandleForHeapStart().ptr;
        g_nativeTmRtvFast.store(basePtr, std::memory_order_relaxed);
        g_upscaledHdrRtvFast.store(basePtr + rtvInc, std::memory_order_release);
    }
    outFinalRtvHandle.ptr = g_nativeTmRtvFast.load(std::memory_order_relaxed);
    outHdrRtvHandle.ptr = g_upscaledHdrRtvFast.load(std::memory_order_relaxed);

    if (g_upscaledHdr && g_upscaledHdrWidth.load(std::memory_order_relaxed) == width &&
        g_upscaledHdrHeight.load(std::memory_order_relaxed) == height)
    {
        outPrevCleanHdr = g_prevCleanHdr.Get();
        return g_upscaledHdr.Get();
    }

    D3D12_HEAP_PROPERTIES heap {};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_R11G11B10_FLOAT;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

    ComPtr<ID3D12Resource> tex;
    if (SUCCEEDED(dev->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                               D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&tex))) &&
        tex)
    {
        D3D12_RENDER_TARGET_VIEW_DESC rtvDesc {};
        rtvDesc.Format = DXGI_FORMAT_R11G11B10_FLOAT;
        rtvDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        dev->CreateRenderTargetView(tex.Get(), &rtvDesc, outHdrRtvHandle);

        D3D12_RESOURCE_DESC cleanDesc = desc;
        cleanDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
        ComPtr<ID3D12Resource> cleanTex;
        if (SUCCEEDED(dev->CreateCommittedResource(
                &heap, D3D12_HEAP_FLAG_NONE, &cleanDesc,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr,
                IID_PPV_ARGS(&cleanTex))) &&
            cleanTex)
        {
            g_prevCleanHdr = std::move(cleanTex);
            g_prevCleanHdrFast.store(g_prevCleanHdr.Get(), std::memory_order_relaxed);
        }
        g_prevCleanHdrValid.store(false, std::memory_order_release);

        g_upscaledHdr = std::move(tex);
        g_upscaledHdrFast.store(g_upscaledHdr.Get(), std::memory_order_relaxed);
        g_upscaledHdrHeight.store(height, std::memory_order_relaxed);
        g_upscaledHdrWidth.store(width, std::memory_order_release);
        outPrevCleanHdr = g_prevCleanHdr.Get();
        BRIDGE_LOG_INFO("Allocated DMC5 pre-Bloom/ToneMapping upscaled HDR target %ux%u (R11G11B10_FLOAT)", width,
                        height);
        return g_upscaledHdr.Get();
    }
    return nullptr;
}

// DXBC container digest for DMC5 CopyImageWithDepth PS (2184 bytes).
constexpr std::array<uint8_t, 16> kCopyImageWithDepthPsDigest {
    0xb9, 0x8b, 0xdf, 0x35, 0x29, 0x16, 0xbc, 0x8d, 0xf1, 0x70, 0x00, 0x1d, 0xec, 0x32, 0xf1, 0x85,
};
// DXBC container digest for DMC5 post-ToneMapping FXAA 3.11 PS (7832 bytes).
constexpr std::array<uint8_t, 16> kFxaaPsDigest {
    0x63, 0xff, 0xc1, 0x60, 0x04, 0x54, 0xfd, 0x52, 0xeb, 0xb3, 0xc5, 0x40, 0xb1, 0x9b, 0x7a, 0x76,
};
// DXBC container digest for DMC5 ToneMapping PS (20032 bytes).
constexpr std::array<uint8_t, 16> kToneMapPsDigest {
    0xed, 0x34, 0xeb, 0xb9, 0xbc, 0xf4, 0xb2, 0xf6, 0xb6, 0xc3, 0x32, 0x99, 0xd2, 0xcf, 0xb5, 0xcc,
};

std::mutex g_queueMutex;
std::deque<Dmc5FrameEntry> g_frameQueue;
thread_local bool g_inBridgeEval = false;

LARGE_INTEGER g_lastFrameQpc {};
double g_secondsPerTick = 0.0;

std::shared_mutex g_cmdMutex;
std::unordered_map<ID3D12GraphicsCommandList*, std::unique_ptr<CmdListState>> g_cmdStates;

CmdListState* GetCmdStateFast(ID3D12GraphicsCommandList* list)
{
    static thread_local ID3D12GraphicsCommandList* cachedList = nullptr;
    static thread_local CmdListState* cachedState = nullptr;
    if (cachedList == list && cachedState != nullptr)
        return cachedState;

    {
        std::shared_lock lock(g_cmdMutex);
        if (const auto it = g_cmdStates.find(list); it != g_cmdStates.end())
        {
            cachedList = list;
            cachedState = it->second.get();
            return cachedState;
        }
    }

    std::unique_lock lock(g_cmdMutex);
    auto& ptr = g_cmdStates[list];
    if (!ptr)
        ptr = std::make_unique<CmdListState>();
    cachedList = list;
    cachedState = ptr.get();
    return cachedState;
}

// Engine hook typedefs
using UpscalePassFn = void(__fastcall*)(uintptr_t renderOutput, uintptr_t renderCtx, uint8_t earlyFlag,
                                        uint32_t pingPongIdx);
using TaaPassFn = void(__fastcall*)(uintptr_t toneMapImpl, uintptr_t renderCtx, uint32_t* pingPongIdx,
                                    uint8_t param4);
using GetJitterScaleFn = float(__fastcall*)(uintptr_t toneMapComponent);
using SetImageQualityRateFn = void(__fastcall*)(uintptr_t renderOutput, float rate);
using DeserializeMsgFn = uint64_t(__fastcall*)(uintptr_t msgResource, uintptr_t streamPtr);

UpscalePassFn g_origUpscalePass = nullptr;
TaaPassFn g_origTaaPass = nullptr;
GetJitterScaleFn g_origGetJitterScale = nullptr;
SetImageQualityRateFn g_origSetImageQualityRate = nullptr;
DeserializeMsgFn g_origDeserializeMsg = nullptr;

// Optional custom internal resolution scale (0.50..0.99) loaded once from dmc5_fsr2_bridge.ini [Scaling] ImageQualityPercent.
// 0.0f means automatic standard DLSS/FSR2 preset mapping (60%->58.8%, 70%->66.7%, 80%->76.9%).
float g_customImageQualityScale = 0.0f;

float LoadCustomImageQualityScale()
{
#ifdef RE_BRIDGE_UNIVERSAL
    // Preserve the standalone configuration location beside the game executable.
    HMODULE selfMod = nullptr;
#else
    wchar_t path[MAX_PATH] {};
    HMODULE selfMod = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&LoadCustomImageQualityScale), &selfMod))
        return 0.0f;
#endif
#ifdef RE_BRIDGE_UNIVERSAL
    wchar_t path[MAX_PATH] {};
#endif
    const DWORD len = GetModuleFileNameW(selfMod, path, MAX_PATH);
    if (len == 0 || len >= MAX_PATH)
        return 0.0f;
    wchar_t* slash = wcsrchr(path, L'\\');
    if (slash == nullptr)
        return 0.0f;
    wcscpy_s(slash + 1, MAX_PATH - static_cast<size_t>(slash + 1 - path), L"dmc5_fsr2_bridge.ini");
    const UINT pct = GetPrivateProfileIntW(L"Scaling", L"ImageQualityPercent", 0, path);
    if (pct >= 33 && pct <= 99)
    {
        BRIDGE_LOG_INFO("Loaded custom DMC5 ImageQualityPercent=%u%% from dmc5_fsr2_bridge.ini", pct);
        return static_cast<float>(pct) / 100.0f;
    }
    return 0.0f;
}


void __fastcall Hook_SetImageQualityRate(uintptr_t renderOutput, float rate)
{
    if (!CanUseDmc5Bridge())
    {
        g_origSetImageQualityRate(renderOutput, rate);
        return;
    }
    const float mapped = bridge::MapDmc5ImageQualityRate(rate, g_customImageQualityScale);
    if (std::fabs(mapped - rate) > 0.0001f)
    {
        static float lastLoggedIn = -1.0f;
        if (std::fabs(rate - lastLoggedIn) > 0.001f)
        {
            lastLoggedIn = rate;
            BRIDGE_LOG_INFO("Mapped DMC5 ImageQualityRate %.0f%% -> %.2f%%", rate * 100.0f, mapped * 100.0f);
        }
    }
    g_origSetImageQualityRate(renderOutput, mapped);
}

bool LooksLikeCanonicalPtr(uintptr_t p);

bool LooksLikeWStrPtr(uintptr_t p)
{
    return p >= 0x10000ull && p <= 0x00007FFFFFFFFFFFull && (p & 1ull) == 0;
}

bool GuidMatches(uintptr_t entry, uint32_t g0, uint32_t g1, uint32_t g2, uint32_t g3)
{
    const auto* g = reinterpret_cast<const uint32_t*>(entry);
    return g[0] == g0 && g[1] == g1 && g[2] == g2 && g[3] == g3;
}

const wchar_t* LocalizedPresetLabel(int32_t langId, int32_t presetIdx)
{
    // RE Engine via::Language enum:
    //   0=JP, 1=EN, 2=FR, 3=IT, 4=DE, 5=ES, 6=RU, 7=PL, 9=PT, 10=PT-BR, 11=KO, 12=ZH-TW, 13=ZH-CN
    static constexpr const wchar_t* kEn[5] = {
        L"Ultra Performance", L"Performance", L"Balanced", L"Quality", L"Ultra Quality",
    };
    static constexpr const wchar_t* kPt[5] = {
        L"Desempenho Ultra", L"Desempenho", L"Equilibrado", L"Qualidade", L"Qualidade Ultra",
    };
    static constexpr const wchar_t* kEs[5] = {
        L"Rendimiento Ultra", L"Rendimiento", L"Equilibrado", L"Calidad", L"Calidad Ultra",
    };
    static constexpr const wchar_t* kFr[5] = {
        L"Ultra Performance", L"Performance", L"\u00C9quilibr\u00E9", L"Qualit\u00E9", L"Ultra Qualit\u00E9",
    };
    static constexpr const wchar_t* kIt[5] = {
        L"Prestazioni Ultra", L"Prestazioni", L"Bilanciato", L"Qualit\u00E0", L"Qualit\u00E0 Ultra",
    };
    static constexpr const wchar_t* kDe[5] = {
        L"Ultra-Leistung", L"Leistung", L"Ausgeglichen", L"Qualit\u00E4t", L"Ultra-Qualit\u00E4t",
    };
    static constexpr const wchar_t* kRu[5] = {
        L"\u0423\u043B\u044C\u0442\u0440\u0430\u043F\u0440\u043E\u0438\u0437\u0432.",
        L"\u041F\u0440\u043E\u0438\u0437\u0432\u043E\u0434\u0438\u0442.",
        L"\u0411\u0430\u043B\u0430\u043D\u0441",
        L"\u041A\u0430\u0447\u0435\u0441\u0442\u0432\u043E",
        L"\u0423\u043B\u044C\u0442\u0440\u0430\u043A\u0430\u0447\u0435\u0441\u0442\u0432\u043E",
    };
    static constexpr const wchar_t* kPl[5] = {
        L"Ultra wydajno\u015B\u0107", L"Wydajno\u015B\u0107", L"Zr\u00F3wnowa\u017Cony", L"Jako\u015B\u0107",
        L"Ultra jako\u015B\u0107",
    };
    static constexpr const wchar_t* kJp[5] = {
        L"\u30A6\u30EB\u30C8\u30E9\u30D1\u30D5\u30A9\u30FC\u30DE\u30F3\u30B9",
        L"\u30D1\u30D5\u30A9\u30FC\u30DE\u30F3\u30B9",
        L"\u30D0\u30E9\u30F3\u30B9",
        L"\u30AF\u30AA\u30EA\u30C6\u30A3",
        L"\u30A6\u30EB\u30C8\u30E9\u30AF\u30AA\u30EA\u30C6\u30A3",
    };
    static constexpr const wchar_t* kKo[5] = {
        L"\uC6B8\uD2B8\uB77C \uC131\uB2A5", L"\uC131\uB2A5", L"\uADE0\uD615", L"\uD488\uC9C8",
        L"\uC6B8\uD2B8\uB77C \uD488\uC9C8",
    };
    static constexpr const wchar_t* kZhTw[5] = {
        L"\u6975\u81F4\u6548\u80FD", L"\u6548\u80FD", L"\u5E73\u8861", L"\u54C1\u8CEA", L"\u6975\u81F4\u54C1\u8CEA",
    };
    static constexpr const wchar_t* kZhCn[5] = {
        L"\u8D85\u9AD8\u6027\u80FD", L"\u6027\u80FD", L"\u5E73\u8861", L"\u8D28\u91CF", L"\u8D85\u9AD8\u8D28\u91CF",
    };

    switch (langId)
    {
    case 0:
        return kJp[presetIdx];
    case 2:
        return kFr[presetIdx];
    case 3:
        return kIt[presetIdx];
    case 4:
        return kDe[presetIdx];
    case 5:
        return kEs[presetIdx];
    case 6:
        return kRu[presetIdx];
    case 7:
        return kPl[presetIdx];
    case 9:
    case 10:
        return kPt[presetIdx];
    case 11:
        return kKo[presetIdx];
    case 12:
        return kZhTw[presetIdx];
    case 13:
        return kZhCn[presetIdx];
    default:
        return kEn[presetIdx];
    }
}

void PatchDmc5MessageTableSafe(uintptr_t msgResource)
{
    if (msgResource == 0 || (g_customImageQualityScale >= 0.33f && g_customImageQualityScale <= 0.99f))
        return;

    __try
    {
        const uintptr_t data = *reinterpret_cast<const uintptr_t*>(msgResource + 0x220);
        if (!LooksLikeCanonicalPtr(data))
            return;
        const auto* hdr = reinterpret_cast<const int32_t*>(data);
        if (hdr[0] != 0x0e || hdr[1] != 0x47534d47)
            return;
        const uintptr_t infoPtr = *reinterpret_cast<const uintptr_t*>(data + 0x08);
        if (!LooksLikeCanonicalPtr(infoPtr))
            return;
        const auto* info = reinterpret_cast<const int32_t*>(infoPtr);
        const int32_t entryCount = info[0];
        const int32_t langCount = info[2];
        if (entryCount <= 128 || entryCount > 200000 || langCount <= 0 || langCount > 64)
            return;

        const auto* entries = reinterpret_cast<const uintptr_t*>(info + 0x0e);
        // Verify exact DMC5 PC Graphics Options GMSG table (156 entries):
        //   [113] 50%  = B130D2C1-40E9938D-28AB0497-2315C78C
        //   [114] 60%  = DE9D2CD2-4C0DAB4F-F839BBB3-2DDA440E
        //   [115] 70%  = 6CEA903C-4A741FC1-9C9440AD-C2A147D0
        //   [116] 80%  = 2DDA60CD-44D0E16F-CCE00688-1F517073
        //   [117] 90%  = F5F36056-434A744E-00BDE3BA-D09382F2
        //   [128] 200% = 3CBBF269-4509EED7-DA6F01AE-8D13D53F
        if (!LooksLikeCanonicalPtr(entries[113]) || !LooksLikeCanonicalPtr(entries[114]) ||
            !LooksLikeCanonicalPtr(entries[115]) || !LooksLikeCanonicalPtr(entries[116]) ||
            !LooksLikeCanonicalPtr(entries[117]) || !LooksLikeCanonicalPtr(entries[128]))
            return;

        if (!GuidMatches(entries[113], 0xB130D2C1u, 0x40E9938Du, 0x28AB0497u, 0x2315C78Cu) ||
            !GuidMatches(entries[114], 0xDE9D2CD2u, 0x4C0DAB4Fu, 0xF839BBB3u, 0x2DDA440Eu) ||
            !GuidMatches(entries[115], 0x6CEA903Cu, 0x4A741FC1u, 0x9C9440ADu, 0xC2A147D0u) ||
            !GuidMatches(entries[116], 0x2DDA60CDu, 0x44D0E16Fu, 0xCCE00688u, 0x1F517073u) ||
            !GuidMatches(entries[117], 0xF5F36056u, 0x434A744Eu, 0x00BDE3BAu, 0xD09382F2u) ||
            !GuidMatches(entries[128], 0x3CBBF269u, 0x4509EED7u, 0xDA6F01AEu, 0x8D13D53Fu))
            return;

        const uintptr_t langIdsPtr = *reinterpret_cast<const uintptr_t*>(info + 8);
        const auto* langIds = LooksLikeCanonicalPtr(langIdsPtr) ? reinterpret_cast<const int32_t*>(langIdsPtr) : nullptr;

        for (int32_t k = 0; k < 5; ++k)
        {
            auto** langs = reinterpret_cast<const wchar_t**>(entries[113 + k] + 0x28);
            for (int32_t l = 0; l < langCount; ++l)
            {
                if (LooksLikeWStrPtr(reinterpret_cast<uintptr_t>(langs[l])))
                {
                    const int32_t langId = (langIds != nullptr) ? langIds[l] : l;
                    langs[l] = LocalizedPresetLabel(langId, k);
                }
            }
        }
        BRIDGE_LOG_INFO("Patched DMC5 ImageQuality GMSG menu labels across %d languages", langCount);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }
}

uint64_t __fastcall Hook_DeserializeMsg(uintptr_t msgResource, uintptr_t streamPtr)
{
    const uint64_t ret = g_origDeserializeMsg(msgResource, streamPtr);
    if ((ret & 0xFFu) != 0 && CanUseDmc5Bridge())
        PatchDmc5MessageTableSafe(msgResource);
    return ret;
}

// D3D12 hook typedefs
using D3D12CreateDeviceFn = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
using CreatePipelineStateFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device2*, const D3D12_PIPELINE_STATE_STREAM_DESC*,
                                                          REFIID, void**);
using CreateCommandListFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, D3D12_COMMAND_LIST_TYPE,
                                                        ID3D12CommandAllocator*, ID3D12PipelineState*, REFIID, void**);
using ResetFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12CommandAllocator*, ID3D12PipelineState*);
using DrawInstancedFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT, UINT);
using SetPipelineStateFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12PipelineState*);
using SetDescriptorHeapsFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, ID3D12DescriptorHeap* const*);
using SetGraphicsRootSignatureFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12RootSignature*);
using SetGraphicsRootDescriptorTableFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT,
                                                                  D3D12_GPU_DESCRIPTOR_HANDLE);
using SetGraphicsRootConstantBufferViewFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT,
                                                                     D3D12_GPU_VIRTUAL_ADDRESS);

D3D12CreateDeviceFn o_D3D12CreateDevice = nullptr;
CreatePipelineStateFn o_CreatePipelineState = nullptr;
CreateCommandListFn o_CreateCommandList = nullptr;
ResetFn o_Reset = nullptr;
DrawInstancedFn o_DrawInstanced = nullptr;
SetPipelineStateFn o_SetPipelineState = nullptr;
SetDescriptorHeapsFn o_SetDescriptorHeaps = nullptr;
SetGraphicsRootSignatureFn o_SetGraphicsRootSignature = nullptr;
SetGraphicsRootDescriptorTableFn o_SetGraphicsRootDescriptorTable = nullptr;
SetGraphicsRootConstantBufferViewFn o_SetGraphicsRootConstantBufferView = nullptr;

std::atomic<bool> g_deviceHooked { false };
std::atomic<bool> g_cmdListHooked { false };

const uint8_t* ScanUniqueAobLocal(const uint8_t* base, size_t size, const int* pattern, size_t patternLen, bool* multi)
{
    if (multi != nullptr)
        *multi = false;
    if (base == nullptr || pattern == nullptr || patternLen == 0 || size < patternLen)
        return nullptr;

    const uint8_t* match = nullptr;
    for (size_t i = 0; i + patternLen <= size; ++i)
    {
        bool ok = true;
        for (size_t j = 0; j < patternLen; ++j)
        {
            if (pattern[j] >= 0 && base[i + j] != static_cast<uint8_t>(pattern[j]))
            {
                ok = false;
                break;
            }
        }
        if (ok)
        {
            if (match != nullptr)
            {
                if (multi != nullptr)
                    *multi = true;
                return nullptr;
            }
            match = base + i;
        }
    }
    return match;
}

void* ScanExecSectionUnique(const int* pattern, size_t patternLen, const char* label)
{
    const auto* base = reinterpret_cast<const uint8_t*>(GetModuleHandleW(nullptr));
    if (base == nullptr)
        return nullptr;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE)
        return nullptr;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE)
        return nullptr;

    const auto* sections = IMAGE_FIRST_SECTION(nt);
    const uint8_t* found = nullptr;
    for (WORD s = 0; s < nt->FileHeader.NumberOfSections; ++s)
    {
        if ((sections[s].Characteristics & IMAGE_SCN_MEM_EXECUTE) == 0)
            continue;
        bool multi = false;
        const uint8_t* hit =
            ScanUniqueAobLocal(base + sections[s].VirtualAddress, sections[s].Misc.VirtualSize, pattern, patternLen,
                               &multi);
        if (multi)
        {
            BRIDGE_LOG_WARN("Multiple AOB matches for DMC5 %s", label);
            return nullptr;
        }
        if (hit != nullptr)
        {
            if (found != nullptr)
                return nullptr;
            found = hit;
        }
    }
    return const_cast<uint8_t*>(found);
}

bool LooksLikeCanonicalPtr(uintptr_t p)
{
    return p >= 0x10000ull && p <= 0x00007FFFFFFFFFFFull && (p & 7ull) == 0;
}

ID3D12Resource* ExtractDmc5D3D12Resource(void* viewPtr, bool isUav)
{
    if (viewPtr == nullptr)
        return nullptr;

    __try
    {
        // Verified DMC5 SRV/UAV layout:
        //   SRV: view + 0x40 -> TextureDX12 + 0x98 -> holder + 0x18 -> ID3D12Resource*
        //   UAV: view + 0x38 -> TextureDX12 + 0x98 -> holder + 0x18 -> ID3D12Resource*
        const auto view = reinterpret_cast<uintptr_t>(viewPtr);
        const uintptr_t inner = *reinterpret_cast<const uintptr_t*>(view + (isUav ? 0x38u : 0x40u));
        if (!LooksLikeCanonicalPtr(inner))
            return nullptr;
        const uintptr_t holder = *reinterpret_cast<const uintptr_t*>(inner + 0x98u);
        if (!LooksLikeCanonicalPtr(holder))
            return nullptr;
        const uintptr_t resPtr = *reinterpret_cast<const uintptr_t*>(holder + 0x18u);
        return LooksLikeCanonicalPtr(resPtr) ? reinterpret_cast<ID3D12Resource*>(resPtr) : nullptr;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return nullptr;
    }
}

bool TryCaptureFrameSafe(uintptr_t renderOutput, uint32_t pingPongIdx, Dmc5FrameEntry& out)
{
    __try
    {
        if (renderOutput == 0)
            return false;

        // Only upscale when ImageQuality < 1.0 (e.g. 50%..90%) and not Interlaced
        const float imgQuality = *reinterpret_cast<const float*>(renderOutput + 0x12bc);
        if (!(imgQuality > 0.1f && imgQuality < 0.999f))
            return false;

        const float rw = *reinterpret_cast<const float*>(renderOutput + 0x12e0) -
                         *reinterpret_cast<const float*>(renderOutput + 0x12d8);
        const float rh = *reinterpret_cast<const float*>(renderOutput + 0x12e4) -
                         *reinterpret_cast<const float*>(renderOutput + 0x12dc);
        const float dw = *reinterpret_cast<const float*>(renderOutput + 0x12f0) -
                         *reinterpret_cast<const float*>(renderOutput + 0x12e8);
        const float dh = *reinterpret_cast<const float*>(renderOutput + 0x12f4) -
                         *reinterpret_cast<const float*>(renderOutput + 0x12ec);
        if (!(rw > 0.0f && rh > 0.0f && dw > rw && dh > rh))
            return false;

        void* colorSrv = *reinterpret_cast<void* const*>(renderOutput + 0x1a8 + static_cast<uintptr_t>(pingPongIdx & 1u) * 8);
        void* altColorSrv =
            *reinterpret_cast<void* const*>(renderOutput + 0x1a8 + static_cast<uintptr_t>((pingPongIdx ^ 1u) & 1u) * 8);
        void* outputUav = *reinterpret_cast<void* const*>(renderOutput + 0x128);
        // Active TAA velocity SRV is at +0x290 (verified in FUN_142af80c0 line 270; +0x350 is Interlaced-only).
        void* velocitySrv = *reinterpret_cast<void* const*>(renderOutput + 0x290);
        void* depthSrv = *reinterpret_cast<void* const*>(renderOutput + 0x3a8);

        ID3D12Resource* colorRes = ExtractDmc5D3D12Resource(colorSrv, false);
        ID3D12Resource* altColorRes = ExtractDmc5D3D12Resource(altColorSrv, false);
        ID3D12Resource* outputRes = ExtractDmc5D3D12Resource(outputUav, true);
        ID3D12Resource* depthRes = ExtractDmc5D3D12Resource(depthSrv, false);
        ID3D12Resource* velocityRes = ExtractDmc5D3D12Resource(velocitySrv, false);
        if (colorRes == nullptr || outputRes == nullptr || depthRes == nullptr || velocityRes == nullptr)
            return false;

        // Jittered SceneInfo at +0x3d0 (or +0xd90), post SceneInfo at +0xb20.
        const uintptr_t jitterSceneInfo = renderOutput + 0x3d0;
        const uintptr_t postSceneInfo = renderOutput + 0xb20;
        const float proj22 = *reinterpret_cast<const float*>(jitterSceneInfo + 0xd4);
        const float proj31 = *reinterpret_cast<const float*>(jitterSceneInfo + 0xe0);
        const float proj32 = *reinterpret_cast<const float*>(jitterSceneInfo + 0xe4);
        const float camNear = *reinterpret_cast<const float*>(postSceneInfo + 0x1cc);
        const float camFar = *reinterpret_cast<const float*>(postSceneInfo + 0x1dc);

        const float p31 = std::isfinite(proj31) ? proj31 : 0.0f;
        const float p32 = std::isfinite(proj32) ? proj32 : 0.0f;

        auto& s = out.snap;
        s.color = colorRes;
        out.altColor = altColorRes;
        s.output = outputRes;
        s.depth = depthRes;
        s.motion = velocityRes;
        s.renderWidth = static_cast<UINT>(rw);
        s.renderHeight = static_cast<UINT>(rh);
        s.displayWidth = static_cast<UINT>(dw);
        s.displayHeight = static_cast<UINT>(dh);
        s.tanHalfFov =
            (std::isfinite(proj22) && std::fabs(proj22) > 0.01f) ? (1.0f / std::fabs(proj22)) : 0.57735027f;
        // Verified via FillVelocityPS (PSO 1177), TAA PS (PSO 1194), and FUN_1429f3630 lines 308-371:
        //   - Velocity (R16G16B16A16_SNORM) stores (prevNDC - currNDC) in .yz (G, B), with .xw = (1, 1).
        //   - FUN_1429f3630 line 308 zeroes prevProj._31/_32 before computing prevViewProjMat (+0x550),
        //     so on a static camera FillVelocityPS outputs (+p31, +p32) — identical to RE2/RE3/RE7/RE8.
        //   - FUN_1429f3630 line 362 uses *(int32_t*)(renderOutput + 0x12fc) != 0 as camera-cut reset.
        //   - CopyImageWithDepth (PSO 1172) runs post-ToneMapping, but its R11G11B10_FLOAT buffer is still
        //     LINEAR (OutputColorAdjustment applies sRGB gamma at the end of the frame), so s.hdr = true is required.
        s.jitterX = -p31 * rw * 0.5f;
        s.jitterY = p32 * rh * 0.5f;
        out.deltaJitterNdcX = p31;
        out.deltaJitterNdcY = p32;
        s.cameraNear = (std::isfinite(camNear) && camNear > 0.0001f && camNear < 100.0f) ? camNear : 0.1f;
        s.cameraFar = (std::isfinite(camFar) && camFar > s.cameraNear && camFar < 100000.0f) ? camFar : 1000.0f;
        s.hdr = true;
        s.mvJittered = false;
        s.motionScaleX = 0.5f * rw;
        s.motionScaleY = -0.5f * rh;
        s.reset = (*reinterpret_cast<const int32_t*>(renderOutput + 0x12fc) != 0);

        float dt = 0.0166667f;
        LARGE_INTEGER now {};
        if (g_secondsPerTick > 0.0 && QueryPerformanceCounter(&now))
        {
            if (g_lastFrameQpc.QuadPart != 0 && now.QuadPart > g_lastFrameQpc.QuadPart)
            {
                dt = static_cast<float>(
                    std::clamp(static_cast<double>(now.QuadPart - g_lastFrameQpc.QuadPart) * g_secondsPerTick, 0.0001,
                               1.0));
            }
            g_lastFrameQpc = now;
        }
        s.deltaTimeSeconds = dt;
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

void __fastcall Hook_UpscalePass(uintptr_t renderOutput, uintptr_t renderCtx, uint8_t earlyFlag, uint32_t pingPongIdx)
{
    if (CanUseDmc5Bridge())
    {
        Dmc5FrameEntry entry {};
        if (TryCaptureFrameSafe(renderOutput, pingPongIdx, entry))
        {
#ifndef RE_BRIDGE_UNIVERSAL
            bridge::mip_bias::Update(entry.snap.renderWidth, entry.snap.displayWidth);
            g_lastUpscaleFrame.store(g_taaFrame.load(std::memory_order_relaxed), std::memory_order_release);
            g_upscalerActive.store(true, std::memory_order_release);
#endif
            std::lock_guard lock(g_queueMutex);
            if (g_frameQueue.size() >= 8)
                g_frameQueue.pop_front();
            g_frameQueue.push_back(std::move(entry));
        }
        else if (g_upscalerActive.exchange(false, std::memory_order_acq_rel))
        {
            bridge::mip_bias::Reset();
        }
    }
    g_origUpscalePass(renderOutput, renderCtx, earlyFlag, pingPongIdx);
}

void __fastcall Hook_TaaPass(uintptr_t toneMapImpl, uintptr_t renderCtx, uint32_t* pingPongIdx, uint8_t param4)
{
    const uint64_t frame = g_taaFrame.fetch_add(1, std::memory_order_relaxed) + 1;
    const uint64_t lastUp = g_lastUpscaleFrame.load(std::memory_order_acquire);
    if (frame > lastUp + 2)
    {
        if (g_upscalerActive.exchange(false, std::memory_order_acq_rel))
            bridge::mip_bias::Reset();
    }

    if (g_upscalerActive.load(std::memory_order_acquire) && CanUseDmc5Bridge() &&
        toneMapImpl != 0)
    {
        auto* taaMode = reinterpret_cast<int32_t*>(toneMapImpl + 0x18c);
        const int32_t savedMode = *taaMode;
        *taaMode = 5; // TemporalAA = Disabled
        g_origTaaPass(toneMapImpl, renderCtx, pingPongIdx, param4);
        *taaMode = savedMode;
        return;
    }
    g_origTaaPass(toneMapImpl, renderCtx, pingPongIdx, param4);
}

float __fastcall Hook_GetJitterScale(uintptr_t toneMapComponent)
{
    if (g_upscalerActive.load(std::memory_order_acquire) && CanUseDmc5Bridge())
        return 2.0f;
    return g_origGetJitterScale(toneMapComponent);
}

// ---------------------------------------------------------------------------
// Minimal zero-overhead D3D12 hooks for DMC5 CopyImageWithDepth interception
// ---------------------------------------------------------------------------
void STDMETHODCALLTYPE hkSetPipelineState(ID3D12GraphicsCommandList* list, ID3D12PipelineState* pso)
{
    if (!g_inBridgeEval && list != nullptr)
        GetCmdStateFast(list)->pso = pso;
    o_SetPipelineState(list, pso);
}

void STDMETHODCALLTYPE hkSetDescriptorHeaps(ID3D12GraphicsCommandList* list, UINT count,
                                            ID3D12DescriptorHeap* const* heaps)
{
    if (!g_inBridgeEval && list != nullptr)
    {
        auto* st = GetCmdStateFast(list);
        st->heapCount = std::min<UINT>(count, 2);
        for (UINT i = 0; i < st->heapCount; ++i)
            st->heaps[i] = (heaps != nullptr) ? heaps[i] : nullptr;
    }
    o_SetDescriptorHeaps(list, count, heaps);
}

void STDMETHODCALLTYPE hkSetGraphicsRootSignature(ID3D12GraphicsCommandList* list, ID3D12RootSignature* rootSig)
{
    if (!g_inBridgeEval && list != nullptr)
        GetCmdStateFast(list)->graphicsRootSig = rootSig;
    o_SetGraphicsRootSignature(list, rootSig);
}

void STDMETHODCALLTYPE hkSetGraphicsRootDescriptorTable(ID3D12GraphicsCommandList* list, UINT rootParameterIndex,
                                                        D3D12_GPU_DESCRIPTOR_HANDLE baseDescriptor)
{
    if (!g_inBridgeEval && list != nullptr && rootParameterIndex < 8)
        GetCmdStateFast(list)->curTable[rootParameterIndex] = baseDescriptor;
    o_SetGraphicsRootDescriptorTable(list, rootParameterIndex, baseDescriptor);
}

void STDMETHODCALLTYPE hkSetGraphicsRootConstantBufferView(ID3D12GraphicsCommandList* list, UINT rootParameterIndex,
                                                           D3D12_GPU_VIRTUAL_ADDRESS bufferLocation)
{
    if (!g_inBridgeEval && list != nullptr && rootParameterIndex < 10)
    {
        auto* st = GetCmdStateFast(list);
        st->curCbv[rootParameterIndex] = bufferLocation;
        if (rootParameterIndex == 2 && g_upscalePsos.Contains(st->pso))
            st->copyCbv2 = bufferLocation;
    }
    o_SetGraphicsRootConstantBufferView(list, rootParameterIndex, bufferLocation);
}

HRESULT STDMETHODCALLTYPE hkReset(ID3D12GraphicsCommandList* list, ID3D12CommandAllocator* alloc,
                                  ID3D12PipelineState* initPso)
{
    const HRESULT hr = o_Reset(list, alloc, initPso);
    if (SUCCEEDED(hr) && list != nullptr)
    {
        auto* st = GetCmdStateFast(list);
        st->pso = initPso;
        st->deferredBloomPso = nullptr;
        st->deferredToneMapPso = nullptr;
        st->graphicsRootSig = nullptr;
        st->heapCount = 0;
        st->fxaaSkipped = false;
        st->bloomDeferred = false;
        st->toneMapDeferred = false;
        st->sawToneMap = false;
        st->sawPostToneMapPass = false;
        st->curCbv.fill(0);
        st->curTable.fill({});
        st->bloomCbv.fill(0);
        st->bloomTable.fill({});
        st->tmCbv.fill(0);
        st->tmTable.fill({});
        st->copyCbv2 = 0;
    }
    return hr;
}

bool PatchTable0Slot10Srv(ID3D12Device* device, const CmdListState* state, D3D12_GPU_DESCRIPTOR_HANDLE table0,
                          ID3D12Resource* hdrResource)
{
    if (device == nullptr || state == nullptr || hdrResource == nullptr || table0.ptr == 0)
        return false;

    ID3D12DescriptorHeap* srvHeap = nullptr;
    for (UINT i = 0; i < state->heapCount; ++i)
    {
        if (state->heaps[i] != nullptr && state->heaps[i]->GetDesc().Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)
        {
            srvHeap = state->heaps[i];
            break;
        }
    }
    if (srvHeap == nullptr)
        return false;

    const D3D12_DESCRIPTOR_HEAP_DESC hd = srvHeap->GetDesc();
    const UINT inc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const UINT64 gpuStart = srvHeap->GetGPUDescriptorHandleForHeapStart().ptr;
    const UINT64 cpuStart = srvHeap->GetCPUDescriptorHandleForHeapStart().ptr;
    if (table0.ptr < gpuStart)
        return false;

    // In DMC5's post-process root table 0 (verified in PIX capture for both ToneMapping and BloomExtract):
    //   slots 0..5 = cb4..cb9, slots 6..9 = auxiliary SRVs, slot 10 = t0 (SourceImage, R11G11B10_FLOAT).
    const UINT64 offsetBytes = table0.ptr - gpuStart;
    const UINT64 slot10Bytes = offsetBytes + static_cast<UINT64>(10) * inc;
    if (slot10Bytes + inc > static_cast<UINT64>(hd.NumDescriptors) * inc)
        return false;

    D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc {};
    srvDesc.Format = DXGI_FORMAT_R11G11B10_FLOAT;
    srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvDesc.Texture2D.MipLevels = 1;
    D3D12_CPU_DESCRIPTOR_HANDLE slot10Cpu { cpuStart + slot10Bytes };
    device->CreateShaderResourceView(hdrResource, &srvDesc, slot10Cpu);
    return true;
}

void STDMETHODCALLTYPE hkDrawInstanced(ID3D12GraphicsCommandList* list, UINT vertexCount, UINT instanceCount,
                                       UINT startVertex, UINT startInstance)
{
    if (!g_inBridgeEval && list != nullptr && vertexCount == 3 && instanceCount == 1)
    {
        CmdListState* state = GetCmdStateFast(list);
        if (g_bloomExtractPsos.Contains(state->pso) && g_upscalerActive.load(std::memory_order_relaxed) &&
            !g_optiScalerFailed.load(std::memory_order_relaxed) &&
            g_postToneMapBypassFrames.load(std::memory_order_acquire) == 0 &&
            g_prevCleanHdrValid.load(std::memory_order_acquire))
        {
            // Feed BloomExtract from the temporally stabilized pre-Bloom upscaled HDR (instead of jittered
            // low-res HDR) so thin wet specular highlights never flicker in/out of the bloom threshold!
            ID3D12Resource* cleanHdr = g_prevCleanHdrFast.load(std::memory_order_relaxed);
            if (cleanHdr != nullptr && state->curTable[0].ptr != 0)
            {
                ComPtr<ID3D12Device> dev;
                if (SUCCEEDED(list->GetDevice(IID_PPV_ARGS(&dev))) && dev &&
                    PatchTable0Slot10Srv(dev.Get(), state, state->curTable[0], cleanHdr))
                {
                    static std::atomic_flag loggedBe {};
                    if (!loggedBe.test_and_set())
                        BRIDGE_LOG_INFO("Feeding temporally stabilized clean HDR into DMC5 BloomExtract");
                }
            }
        }
        else if (g_bloomCompositePsos.Contains(state->pso) && g_upscalerActive.load(std::memory_order_relaxed) &&
            !g_optiScalerFailed.load(std::memory_order_relaxed))
        {
            // Defer additive BloomComposite until AFTER temporal upscaling (matching official RE4 FSR 2),
            // so DLSS/FSR2/XeSS receives clean pre-Bloom Linear HDR without jittered bloom shimmer!
            if (g_postToneMapBypassFrames.load(std::memory_order_acquire) == 0 && state->curTable[0].ptr != 0 &&
                state->curTable[1].ptr != 0 && state->curCbv[2] != 0)
            {
                state->bloomDeferred = true;
                state->deferredBloomPso = state->pso;
                state->bloomCbv = state->curCbv;
                state->bloomTable = state->curTable;
                static std::atomic_flag loggedBloom {};
                if (!loggedBloom.test_and_set())
                    BRIDGE_LOG_INFO("Deferring DMC5 BloomComposite to native display resolution (pre-Bloom HDR)");
                return;
            }
        }
        else if (g_toneMapPsos.Contains(state->pso) && g_upscalerActive.load(std::memory_order_relaxed) &&
                 !g_optiScalerFailed.load(std::memory_order_relaxed))
        {
            state->sawToneMap = true;
            // Defer ToneMapping (including Lens Distortion, Chromatic Aberration, Film Grain, Vignette,
            // Color Grading) until AFTER temporal upscaling so it runs at crisp native display resolution
            // while DLSS/FSR2/XeSS receives 1:1 aligned pre-ToneMapping Linear HDR + Depth + Motion Vectors!
            // Snapshot live curCbv/curTable because RE Engine skips redundant SetGraphicsRoot* calls
            // across passes (e.g. CBV 3 when Bloom is disabled in game settings).
            if (g_postToneMapBypassFrames.load(std::memory_order_acquire) == 0 && state->curTable[0].ptr != 0 &&
                state->curTable[1].ptr != 0 && state->curTable[6].ptr != 0 && state->curCbv[4] != 0 &&
                state->curCbv[5] != 0)
            {
                state->toneMapDeferred = true;
                state->deferredToneMapPso = state->pso;
                state->tmCbv = state->curCbv;
                state->tmTable = state->curTable;
                static std::atomic_flag loggedTm {};
                if (!loggedTm.test_and_set())
                    BRIDGE_LOG_INFO(
                        "Deferring DMC5 ToneMapping to native display resolution (preserving Lens Distortion)");
                return;
            }
        }
        else if (g_fxaaPsos.Contains(state->pso) && g_upscalerActive.load(std::memory_order_relaxed) &&
                 !g_optiScalerFailed.load(std::memory_order_relaxed))
        {
            // Bypass post-ToneMapping FXAA so DLSS/FSR2/XeSS receives clean un-blurred sub-pixel jittered color.
            state->fxaaSkipped = true;
            static std::atomic_flag loggedFxaa {};
            if (!loggedFxaa.test_and_set())
                BRIDGE_LOG_INFO("Bypassing DMC5 post-ToneMapping FXAA pass before OptiScaler");
            return;
        }
        else if (state->sawToneMap && !g_upscalePsos.Contains(state->pso))
        {
            // An intermediate fullscreen pass ran between ToneMapping and CopyImageWithDepth
            // (e.g. ESC pause-menu background blur/darken pass). Keep Bloom & ToneMapping in-place while active.
            state->sawPostToneMapPass = true;
            g_postToneMapBypassFrames.store(4, std::memory_order_release);
            static std::atomic_flag loggedInter {};
            if (!loggedInter.test_and_set())
                BRIDGE_LOG_INFO("Detected post-ToneMapping intermediate pass (%p, e.g. pause menu blur); "
                                "keeping ToneMapping in-place while active",
                                state->pso);
        }
        if (g_upscalePsos.Contains(state->pso))
        {
            const bool fxaaSkipped = state->fxaaSkipped;
            const bool bloomDeferred = state->bloomDeferred;
            const bool toneMapDeferred = state->toneMapDeferred;
            const bool sawPostTm = state->sawPostToneMapPass;
            ID3D12PipelineState* bloomPso = state->deferredBloomPso;
            ID3D12PipelineState* toneMapPso = state->deferredToneMapPso;
            state->fxaaSkipped = false;
            state->bloomDeferred = false;
            state->toneMapDeferred = false;
            state->sawToneMap = false;
            state->sawPostToneMapPass = false;
            state->deferredBloomPso = nullptr;
            state->deferredToneMapPso = nullptr;

            if (!sawPostTm)
            {
                uint32_t cur = g_postToneMapBypassFrames.load(std::memory_order_relaxed);
                while (cur > 0 && !g_postToneMapBypassFrames.compare_exchange_weak(
                                      cur, cur - 1, std::memory_order_release, std::memory_order_relaxed))
                {
                }
            }

            Dmc5FrameEntry entry {};
            bool haveEntry = false;
            {
                std::lock_guard lock(g_queueMutex);
                if (!g_frameQueue.empty())
                {
                    entry = std::move(g_frameQueue.front());
                    g_frameQueue.pop_front();
                    haveEntry = true;
                }
            }

            if (haveEntry && entry.snap.color && entry.snap.output && entry.snap.depth && entry.snap.motion)
            {
                ComPtr<ID3D12Device> device;
                if (SUCCEEDED(list->GetDevice(IID_PPV_ARGS(&device))) && device)
                {
                    D3D12_CPU_DESCRIPTOR_HANDLE nativeTmRtv {};
                    D3D12_CPU_DESCRIPTOR_HANDLE upscaledHdrRtv {};
                    ID3D12Resource* prevCleanHdr = nullptr;
                    ID3D12Resource* upscaledHdr =
                        (toneMapDeferred && toneMapPso != nullptr)
                            ? EnsureUpscaledHdr(device.Get(), entry.snap.displayWidth, entry.snap.displayHeight,
                                                nativeTmRtv, upscaledHdrRtv, prevCleanHdr)
                            : nullptr;
                    const bool runNativeToneMap =
                        (upscaledHdr != nullptr && nativeTmRtv.ptr != 0 && upscaledHdrRtv.ptr != 0);
                    ComPtr<ID3D12Resource> finalOutput = entry.snap.output;

                    if (runNativeToneMap)
                    {
                        // Pre-ToneMapping Linear HDR (Res 55) is pingPong^1 when FXAA is off,
                        // or pingPong when FXAA is on (since both ToneMapping and FXAA were skipped).
                        if (!fxaaSkipped && entry.altColor)
                            entry.snap.color = entry.altColor;
                        entry.snap.output = upscaledHdr;
                    }
                    else if (fxaaSkipped && entry.altColor)
                    {
                        entry.snap.color = entry.altColor;
                    }

                    g_inBridgeEval = true;

                    if (!runNativeToneMap)
                    {
                        // Legacy fallback path: transition final output RT -> UAV for OptiScaler
                        D3D12_RESOURCE_BARRIER toUav {};
                        toUav.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                        toUav.Transition.pResource = entry.snap.output.Get();
                        toUav.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                        toUav.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
                        toUav.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                        list->ResourceBarrier(1, &toUav);
                    }

                    ID3D12Resource* rawVel = entry.snap.motion.Get();
                    ID3D12Resource* convVel = bridge::mv::ConvertVelocityToR16G16Float(
                        device.Get(), list, rawVel, entry.deltaJitterNdcX, entry.deltaJitterNdcY,
                        /*useYZChannels=*/true);
                    if (convVel != nullptr)
                        entry.snap.motion = convVel;

                    static std::atomic<uint32_t> loggedFrames { 0 };
                    const uint32_t idx = loggedFrames.fetch_add(1, std::memory_order_relaxed);
                    if (idx == 0)
                    {
                        const auto cd = entry.snap.color->GetDesc();
                        const auto od = entry.snap.output->GetDesc();
                        const auto dd = entry.snap.depth->GetDesc();
                        const auto vd = rawVel->GetDesc();
                        const auto cvd = entry.snap.motion->GetDesc();
                        BRIDGE_LOG_INFO("DMC5 Upscale->FSR2 (%s): Color=%llux%u(fmt=%d) Output=%llux%u(fmt=%d) "
                                        "Depth=%llux%u(fmt=%d) RawVel=%llux%u(fmt=%d) ConvVel=%llux%u(fmt=%d)",
                                        runNativeToneMap ? "pre-ToneMapping HDR" : "post-ToneMapping",
                                        static_cast<unsigned long long>(cd.Width), cd.Height,
                                        static_cast<int>(cd.Format), static_cast<unsigned long long>(od.Width),
                                        od.Height, static_cast<int>(od.Format),
                                        static_cast<unsigned long long>(dd.Width), dd.Height,
                                        static_cast<int>(dd.Format), static_cast<unsigned long long>(vd.Width),
                                        vd.Height, static_cast<int>(vd.Format),
                                        static_cast<unsigned long long>(cvd.Width), cvd.Height,
                                        static_cast<int>(cvd.Format));
                    }
                    if (idx < 8)
                    {
                        BRIDGE_LOG_INFO("DMC5 frame %u: render=%ux%u display=%ux%u jitter=(%.4f,%.4f) "
                                        "dJitterNdc=(%.6f,%.6f) tanHalfFov=%.4f near=%.4f far=%.1f",
                                        idx, entry.snap.renderWidth, entry.snap.renderHeight, entry.snap.displayWidth,
                                        entry.snap.displayHeight, entry.snap.jitterX, entry.snap.jitterY,
                                        entry.deltaJitterNdcX, entry.deltaJitterNdcY, entry.snap.tanHalfFov,
                                        entry.snap.cameraNear, entry.snap.cameraFar);
                    }

                    const bool ok = bridge::fsr2::Dispatch(device.Get(), list, entry.snap);

                    if (ok && runNativeToneMap && PatchTable0Slot10Srv(device.Get(), state, state->tmTable[0], upscaledHdr))
                    {
#ifdef RE_BRIDGE_UNIVERSAL
                        bridge::mip_bias::Update(entry.snap.renderWidth, entry.snap.displayWidth);
                        g_lastUpscaleFrame.store(g_taaFrame.load(std::memory_order_relaxed), std::memory_order_release);
                        g_upscalerActive.store(true, std::memory_order_release);
#endif
                        if (state->heapCount > 0)
                            o_SetDescriptorHeaps(list, state->heapCount, state->heaps.data());
                        if (state->graphicsRootSig != nullptr && o_SetGraphicsRootSignature != nullptr)
                            o_SetGraphicsRootSignature(list, state->graphicsRootSig);

                        const D3D12_VIEWPORT vp {
                            0.0f,
                            0.0f,
                            static_cast<float>(entry.snap.displayWidth),
                            static_cast<float>(entry.snap.displayHeight),
                            0.0f,
                            1.0f,
                        };
                        const D3D12_RECT sc {
                            0,
                            0,
                            static_cast<LONG>(entry.snap.displayWidth),
                            static_cast<LONG>(entry.snap.displayHeight),
                        };
                        list->RSSetViewports(1, &vp);
                        list->RSSetScissorRects(1, &sc);
                        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

                        if (bloomDeferred && bloomPso != nullptr)
                        {
                            // Snapshot the clean, temporally stabilized pre-Bloom HDR for next frame's
                            // BloomExtract (prevents bloom feedback while eliminating jittered specular flicker).
                            if (prevCleanHdr != nullptr)
                            {
                                D3D12_RESOURCE_BARRIER preCopy[2] {};
                                preCopy[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                                preCopy[0].Transition.pResource = upscaledHdr;
                                preCopy[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                                preCopy[0].Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                                preCopy[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
                                preCopy[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                                preCopy[1].Transition.pResource = prevCleanHdr;
                                preCopy[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                                preCopy[1].Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                                                                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                                preCopy[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
                                list->ResourceBarrier(2, preCopy);

                                list->CopyResource(prevCleanHdr, upscaledHdr);

                                D3D12_RESOURCE_BARRIER postCopy[2] {};
                                postCopy[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                                postCopy[0].Transition.pResource = upscaledHdr;
                                postCopy[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                                postCopy[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
                                postCopy[0].Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
                                postCopy[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                                postCopy[1].Transition.pResource = prevCleanHdr;
                                postCopy[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                                postCopy[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
                                postCopy[1].Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                                                                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                                list->ResourceBarrier(2, postCopy);

                                g_prevCleanHdrValid.store(!entry.snap.reset, std::memory_order_release);
                            }
                            else
                            {
                                D3D12_RESOURCE_BARRIER hdrToRt {};
                                hdrToRt.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                                hdrToRt.Transition.pResource = upscaledHdr;
                                hdrToRt.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                                hdrToRt.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                                hdrToRt.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
                                list->ResourceBarrier(1, &hdrToRt);
                            }

                            list->OMSetRenderTargets(1, &upscaledHdrRtv, FALSE, nullptr);
                            o_SetPipelineState(list, bloomPso);
                            o_SetGraphicsRootConstantBufferView(list, 2, state->bloomCbv[2]);
                            if (state->bloomCbv[3] != 0)
                                o_SetGraphicsRootConstantBufferView(list, 3, state->bloomCbv[3]);
                            if (state->bloomCbv[4] != 0)
                                o_SetGraphicsRootConstantBufferView(list, 4, state->bloomCbv[4]);
                            o_SetGraphicsRootDescriptorTable(list, 0, state->bloomTable[0]);
                            o_SetGraphicsRootDescriptorTable(list, 1, state->bloomTable[1]);
                            o_DrawInstanced(list, 3, 1, 0, 0);

                            D3D12_RESOURCE_BARRIER hdrToSrv {};
                            hdrToSrv.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                            hdrToSrv.Transition.pResource = upscaledHdr;
                            hdrToSrv.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                            hdrToSrv.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
                            hdrToSrv.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                                                             D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                            list->ResourceBarrier(1, &hdrToSrv);
                        }
                        else
                        {
                            // Transition upscaled HDR scratch target UAV -> SRV for native-res ToneMapping
                            D3D12_RESOURCE_BARRIER hdrToSrv {};
                            hdrToSrv.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                            hdrToSrv.Transition.pResource = upscaledHdr;
                            hdrToSrv.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                            hdrToSrv.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                            hdrToSrv.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                                                             D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                            list->ResourceBarrier(1, &hdrToSrv);
                        }

                        o_SetPipelineState(list, toneMapPso);

                        // Explicitly bind finalOutput (Res 970) as RTV (with no DSV, matching PSO 1047's
                        // DXGI_FORMAT_UNKNOWN) for native-resolution ToneMapping.
                        D3D12_RENDER_TARGET_VIEW_DESC rtvDesc {};
                        rtvDesc.Format = DXGI_FORMAT_R11G11B10_FLOAT;
                        rtvDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
                        device->CreateRenderTargetView(finalOutput.Get(), &rtvDesc, nativeTmRtv);
                        list->OMSetRenderTargets(1, &nativeTmRtv, FALSE, nullptr);

                        const D3D12_GPU_VIRTUAL_ADDRESS postSceneCbv =
                            (state->copyCbv2 != 0) ? state->copyCbv2 : state->tmCbv[2];
                        o_SetGraphicsRootConstantBufferView(list, 8, postSceneCbv);
                        o_SetGraphicsRootConstantBufferView(list, 9, state->tmCbv[9]);
                        o_SetGraphicsRootDescriptorTable(list, 6, state->tmTable[6]);
                        o_SetGraphicsRootConstantBufferView(list, 2, postSceneCbv);
                        if (state->tmCbv[3] != 0)
                            o_SetGraphicsRootConstantBufferView(list, 3, state->tmCbv[3]);
                        o_SetGraphicsRootConstantBufferView(list, 4, state->tmCbv[4]);
                        o_SetGraphicsRootConstantBufferView(list, 5, state->tmCbv[5]);
                        o_SetGraphicsRootDescriptorTable(list, 0, state->tmTable[0]);
                        o_SetGraphicsRootDescriptorTable(list, 1, state->tmTable[1]);

                        // Draw native-resolution ToneMapping (with Lens Distortion, CA, Film Grain, LUTs)
                        // directly into Res 970 (displayWidth x displayHeight).
                        o_DrawInstanced(list, 3, 1, 0, 0);

                        // Transition upscaled HDR scratch target back SRV -> UAV for next frame
                        D3D12_RESOURCE_BARRIER hdrToUav {};
                        hdrToUav.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                        hdrToUav.Transition.pResource = upscaledHdr;
                        hdrToUav.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                        hdrToUav.Transition.StateBefore =
                            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                        hdrToUav.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                        list->ResourceBarrier(1, &hdrToUav);

                        if (state->pso != nullptr && o_SetPipelineState != nullptr)
                            o_SetPipelineState(list, state->pso);

                        g_inBridgeEval = false;
                        return;
                    }

                    if (!runNativeToneMap)
                    {
                        D3D12_RESOURCE_BARRIER toRtv {};
                        toRtv.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                        toRtv.Transition.pResource = entry.snap.output.Get();
                        toRtv.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                        toRtv.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                        toRtv.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
                        list->ResourceBarrier(1, &toRtv);
                    }

                    if (state->heapCount > 0)
                        o_SetDescriptorHeaps(list, state->heapCount, state->heaps.data());
                    if (state->graphicsRootSig != nullptr && o_SetGraphicsRootSignature != nullptr)
                        o_SetGraphicsRootSignature(list, state->graphicsRootSig);
                    if (state->pso != nullptr && o_SetPipelineState != nullptr)
                        o_SetPipelineState(list, state->pso);

                    g_inBridgeEval = false;

                    if (ok && !runNativeToneMap)
                    {
#ifdef RE_BRIDGE_UNIVERSAL
                        bridge::mip_bias::Update(entry.snap.renderWidth, entry.snap.displayWidth);
                        g_lastUpscaleFrame.store(g_taaFrame.load(std::memory_order_relaxed), std::memory_order_release);
                        g_upscalerActive.store(true, std::memory_order_release);
#endif
                        return;
                    }
                    g_optiScalerFailed.store(true, std::memory_order_release);
                    g_upscalerActive.store(false, std::memory_order_release);
                    bridge::mip_bias::Reset();
                }
            }
        }
    }
    o_DrawInstanced(list, vertexCount, instanceCount, startVertex, startInstance);
}

void EnsureCmdListHooked(ID3D12GraphicsCommandList* list)
{
    if (list == nullptr || g_cmdListHooked.exchange(true, std::memory_order_acq_rel))
        return;

    auto** vtbl = *reinterpret_cast<void***>(list);
    o_Reset = reinterpret_cast<ResetFn>(vtbl[10]);
    o_DrawInstanced = reinterpret_cast<DrawInstancedFn>(vtbl[12]);
    o_SetPipelineState = reinterpret_cast<SetPipelineStateFn>(vtbl[25]);
    o_SetDescriptorHeaps = reinterpret_cast<SetDescriptorHeapsFn>(vtbl[28]);
    o_SetGraphicsRootSignature = reinterpret_cast<SetGraphicsRootSignatureFn>(vtbl[30]);
    o_SetGraphicsRootDescriptorTable = reinterpret_cast<SetGraphicsRootDescriptorTableFn>(vtbl[32]);
    o_SetGraphicsRootConstantBufferView = reinterpret_cast<SetGraphicsRootConstantBufferViewFn>(vtbl[38]);

    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    DetourAttach(reinterpret_cast<PVOID*>(&o_Reset), hkReset);
    DetourAttach(reinterpret_cast<PVOID*>(&o_DrawInstanced), hkDrawInstanced);
    DetourAttach(reinterpret_cast<PVOID*>(&o_SetPipelineState), hkSetPipelineState);
    DetourAttach(reinterpret_cast<PVOID*>(&o_SetDescriptorHeaps), hkSetDescriptorHeaps);
    DetourAttach(reinterpret_cast<PVOID*>(&o_SetGraphicsRootSignature), hkSetGraphicsRootSignature);
    DetourAttach(reinterpret_cast<PVOID*>(&o_SetGraphicsRootDescriptorTable), hkSetGraphicsRootDescriptorTable);
    DetourAttach(reinterpret_cast<PVOID*>(&o_SetGraphicsRootConstantBufferView), hkSetGraphicsRootConstantBufferView);
    if (DetourTransactionCommit() == NO_ERROR)
        BRIDGE_LOG_INFO("Hooked DMC5 ID3D12GraphicsCommandList vtable");
    else
        g_cmdListHooked.store(false, std::memory_order_release);
}

HRESULT STDMETHODCALLTYPE hkCreatePipelineState(ID3D12Device2* dev, const D3D12_PIPELINE_STATE_STREAM_DESC* desc,
                                                REFIID riid, void** ppPipelineState)
{
    const HRESULT hr = o_CreatePipelineState(dev, desc, riid, ppPipelineState);
    if (SUCCEEDED(hr) && desc != nullptr && ppPipelineState != nullptr && *ppPipelineState != nullptr)
    {
        D3D12_SHADER_BYTECODE vs {}, ps {};
        D3D12_RT_FORMAT_ARRAY rtv {};
        D3D12_BLEND_DESC blend {};
        if (ParseGraphicsStreamPS(desc, vs, ps, rtv, blend) && rtv.NumRenderTargets == 1 &&
            rtv.RTFormats[0] == DXGI_FORMAT_R11G11B10_FLOAT && ps.pShaderBytecode != nullptr)
        {
            const auto* b = static_cast<const uint8_t*>(ps.pShaderBytecode);
            if (vs.BytecodeLength == 668 && ps.BytecodeLength == 2184 && std::memcmp(b, "DXBC", 4) == 0 &&
                std::memcmp(b + 4, kCopyImageWithDepthPsDigest.data(), 16) == 0)
            {
                ComPtr<ID3D12PipelineState> pso;
                if (riid == __uuidof(ID3D12PipelineState))
                    pso = static_cast<ID3D12PipelineState*>(*ppPipelineState);
                else
                    static_cast<IUnknown*>(*ppPipelineState)->QueryInterface(IID_PPV_ARGS(&pso));
                if (pso)
                {
                    g_upscalePsos.Add(pso.Get());
#ifdef RE_BRIDGE_UNIVERSAL
                    // A recognized game shader establishes game DX12 use. A helper device does not.
                    g_gameDx12.store(true, std::memory_order_release);
#endif
                    BRIDGE_LOG_INFO("Recognized DMC5 CopyImageWithDepth PSO (%p)", pso.Get());
                }
            }
            else if (vs.BytecodeLength == 668 && ps.BytecodeLength == 7832 && std::memcmp(b, "DXBC", 4) == 0 &&
                     std::memcmp(b + 4, kFxaaPsDigest.data(), 16) == 0)
            {
                ComPtr<ID3D12PipelineState> pso;
                if (riid == __uuidof(ID3D12PipelineState))
                    pso = static_cast<ID3D12PipelineState*>(*ppPipelineState);
                else
                    static_cast<IUnknown*>(*ppPipelineState)->QueryInterface(IID_PPV_ARGS(&pso));
                if (pso)
                {
                    g_fxaaPsos.Add(pso.Get());
                    BRIDGE_LOG_INFO("Recognized DMC5 post-ToneMapping FXAA PSO (%p)", pso.Get());
                }
            }
            else if (vs.BytecodeLength == 2948 && ps.BytecodeLength == 20032 && std::memcmp(b, "DXBC", 4) == 0 &&
                     std::memcmp(b + 4, kToneMapPsDigest.data(), 16) == 0)
            {
                ComPtr<ID3D12PipelineState> pso;
                if (riid == __uuidof(ID3D12PipelineState))
                    pso = static_cast<ID3D12PipelineState*>(*ppPipelineState);
                else
                    static_cast<IUnknown*>(*ppPipelineState)->QueryInterface(IID_PPV_ARGS(&pso));
                if (pso)
                {
                    g_toneMapPsos.Add(pso.Get());
                    BRIDGE_LOG_INFO("Recognized DMC5 ToneMapping PSO (%p)", pso.Get());
                }
            }
            else if (vs.BytecodeLength == 736 && ps.BytecodeLength == 3016 && blend.RenderTarget[0].BlendEnable &&
                     blend.RenderTarget[0].SrcBlend == D3D12_BLEND_ONE &&
                     blend.RenderTarget[0].DestBlend == D3D12_BLEND_ONE && std::memcmp(b, "DXBC", 4) == 0)
            {
                ComPtr<ID3D12PipelineState> pso;
                if (riid == __uuidof(ID3D12PipelineState))
                    pso = static_cast<ID3D12PipelineState*>(*ppPipelineState);
                else
                    static_cast<IUnknown*>(*ppPipelineState)->QueryInterface(IID_PPV_ARGS(&pso));
                if (pso)
                {
                    g_bloomCompositePsos.Add(pso.Get());
                    BRIDGE_LOG_INFO("Recognized DMC5 BloomComposite PSO (%p)", pso.Get());
                }
            }
            else if (vs.BytecodeLength == 736 && ps.BytecodeLength == 4340 && !blend.RenderTarget[0].BlendEnable &&
                     std::memcmp(b, "DXBC", 4) == 0)
            {
                ComPtr<ID3D12PipelineState> pso;
                if (riid == __uuidof(ID3D12PipelineState))
                    pso = static_cast<ID3D12PipelineState*>(*ppPipelineState);
                else
                    static_cast<IUnknown*>(*ppPipelineState)->QueryInterface(IID_PPV_ARGS(&pso));
                if (pso)
                {
                    g_bloomExtractPsos.Add(pso.Get());
                    BRIDGE_LOG_INFO("Recognized DMC5 BloomExtract PSO (%p)", pso.Get());
                }
            }
        }
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE hkCreateCommandList(ID3D12Device* dev, UINT nodeMask, D3D12_COMMAND_LIST_TYPE type,
                                              ID3D12CommandAllocator* alloc, ID3D12PipelineState* initPso, REFIID riid,
                                              void** ppCmdList)
{
    const HRESULT hr = o_CreateCommandList(dev, nodeMask, type, alloc, initPso, riid, ppCmdList);
    if (SUCCEEDED(hr) && type == D3D12_COMMAND_LIST_TYPE_DIRECT && ppCmdList != nullptr && *ppCmdList != nullptr)
    {
        ComPtr<ID3D12GraphicsCommandList> cl;
        if (riid == __uuidof(ID3D12GraphicsCommandList))
            cl = static_cast<ID3D12GraphicsCommandList*>(*ppCmdList);
        else
            static_cast<IUnknown*>(*ppCmdList)->QueryInterface(IID_PPV_ARGS(&cl));
        if (cl)
            EnsureCmdListHooked(cl.Get());
    }
    return hr;
}

void EnsureDeviceHooked(ID3D12Device* dev)
{
    if (dev == nullptr || g_deviceHooked.exchange(true, std::memory_order_acq_rel))
        return;

    auto** vtbl = *reinterpret_cast<void***>(dev);
    o_CreateCommandList = reinterpret_cast<CreateCommandListFn>(vtbl[12]);

    ComPtr<ID3D12Device2> dev2;
    if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&dev2))) && dev2)
    {
        auto** vtbl2 = *reinterpret_cast<void***>(dev2.Get());
        o_CreatePipelineState = reinterpret_cast<CreatePipelineStateFn>(vtbl2[47]);
    }

    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    DetourAttach(reinterpret_cast<PVOID*>(&o_CreateCommandList), hkCreateCommandList);
    if (o_CreatePipelineState != nullptr)
        DetourAttach(reinterpret_cast<PVOID*>(&o_CreatePipelineState), hkCreatePipelineState);
    if (DetourTransactionCommit() == NO_ERROR)
    {
        BRIDGE_LOG_INFO("Hooked DMC5 ID3D12Device/Device2 vtable");
        bridge::mip_bias::HookDevice(dev);
    }
    else
        g_deviceHooked.store(false, std::memory_order_release);
}

HRESULT WINAPI hkD3D12CreateDevice(IUnknown* adapter, D3D_FEATURE_LEVEL minLevel, REFIID riid, void** ppDevice)
{
    const HRESULT hr = o_D3D12CreateDevice(adapter, minLevel, riid, ppDevice);
    if (SUCCEEDED(hr) && ppDevice != nullptr && *ppDevice != nullptr)
    {
        ComPtr<ID3D12Device> dev;
        if (riid == __uuidof(ID3D12Device))
            dev = static_cast<ID3D12Device*>(*ppDevice);
        else
            static_cast<IUnknown*>(*ppDevice)->QueryInterface(IID_PPV_ARGS(&dev));
        if (dev)
            EnsureDeviceHooked(dev.Get());
    }
    return hr;
}
} // namespace

bool InstallEngineHooks()
{
    if (g_hooksActive.load(std::memory_order_acquire))
        return true;

    constexpr std::array<int, 40> kUpscaleAob {
        0x40, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x48, 0x8D, 0x6C, 0x24, 0xD1, 0x48,
        0x81, 0xEC, 0xF8, 0x00, 0x00, 0x00, 0x0F, 0x29, 0xB4, 0x24, 0xE0, 0x00, 0x00, 0x00, 0x48, 0x8B,
        0x05, -1,   -1,   -1,   -1,   0x48, 0x33, 0xC4,
    };
    constexpr std::array<int, 40> kTaaPassAob {
        0x40, 0x55, 0x56, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0x6C, 0x24, 0xD8, 0x48, 0x81, 0xEC, 0x28,
        0x01, 0x00, 0x00, 0x48, 0x8B, 0x05, -1,   -1,   -1,   -1,   0x48, 0x33, 0xC4, 0x48, 0x89, 0x45,
        0xA8, 0xF3, 0x0F, 0x10, 0x44, 0x24, 0x30, 0x4C,
    };
    constexpr std::array<int, 44> kGetJitterScaleAob {
        0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0x41, 0x30, 0x48, 0x8B, 0xD9, 0x80, 0xB8, 0xFD,
        0x00, 0x00, 0x00, 0x00, 0x75, 0x49, 0x83, 0xB8, 0x8C, 0x01, 0x00, 0x00, 0x05, 0x74, 0x40, 0x48,
        0x8B, 0x05, -1,   -1,   -1,   -1,   0x48, 0x8B, 0x88, 0xD8, 0x19, 0x00,
    };
    constexpr std::array<int, 24> kSetImageQualityRateAob {
        0xF3, 0x0F, 0x10, 0x81, 0xBC, 0x12, 0x00, 0x00, 0x0F, 0x2E, 0xC1, 0x7A, 0x02, 0x74, 0x19, 0xF3,
        0x0F, 0x11, 0x89, 0xBC, 0x12, 0x00, 0x00, 0xC7,
    };
    constexpr std::array<int, 28> kDeserializeMsgAob {
        0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x6C, 0x24, 0x18, 0x56, 0x48, 0x83, 0xEC,
        0x20, 0x48, 0x8B, 0xF1, 0x48, 0x8B, 0xDA, 0x48, 0x8B, 0x0A, 0x48, 0x8B, 0x01, 0xFF,
    };

    void* upscaleTarget = ScanExecSectionUnique(kUpscaleAob.data(), kUpscaleAob.size(), "UpscalePass");
    void* taaTarget = ScanExecSectionUnique(kTaaPassAob.data(), kTaaPassAob.size(), "TaaPass");
    void* jitterTarget = ScanExecSectionUnique(kGetJitterScaleAob.data(), kGetJitterScaleAob.size(), "GetJitterScale");
    void* setQualityTarget =
        ScanExecSectionUnique(kSetImageQualityRateAob.data(), kSetImageQualityRateAob.size(), "SetImageQualityRate");
    void* deserializeMsgTarget =
        ScanExecSectionUnique(kDeserializeMsgAob.data(), kDeserializeMsgAob.size(), "DeserializeMsg");

#ifdef RE_BRIDGE_UNIVERSAL
    if (!taaTarget || !jitterTarget || !setQualityTarget || !deserializeMsgTarget)
    {
        BRIDGE_LOG_ERROR("Required DMC5 engine hooks were not found; leaving native rendering enabled");
        return false;
    }
#endif
    if (upscaleTarget == nullptr)
    {
        BRIDGE_LOG_ERROR("Failed to locate DMC5 UpscalePass hook");
        return false;
    }

    g_customImageQualityScale = LoadCustomImageQualityScale();

    LARGE_INTEGER freq {};
    if (QueryPerformanceFrequency(&freq) && freq.QuadPart > 0)
        g_secondsPerTick = 1.0 / static_cast<double>(freq.QuadPart);

    g_origUpscalePass = reinterpret_cast<UpscalePassFn>(upscaleTarget);
    g_origTaaPass = reinterpret_cast<TaaPassFn>(taaTarget);
    g_origGetJitterScale = reinterpret_cast<GetJitterScaleFn>(jitterTarget);
    g_origSetImageQualityRate = reinterpret_cast<SetImageQualityRateFn>(setQualityTarget);
    g_origDeserializeMsg = reinterpret_cast<DeserializeMsgFn>(deserializeMsgTarget);

    HMODULE d3d12Mod = GetModuleHandleW(L"d3d12.dll");
    if (d3d12Mod == nullptr)
        d3d12Mod = LoadLibraryW(L"d3d12.dll");
    if (d3d12Mod != nullptr)
        o_D3D12CreateDevice = reinterpret_cast<D3D12CreateDeviceFn>(GetProcAddress(d3d12Mod, "D3D12CreateDevice"));

#ifdef RE_BRIDGE_UNIVERSAL
    if (!o_D3D12CreateDevice)
    {
        BRIDGE_LOG_ERROR("DMC5 D3D12 observation is unavailable; leaving native rendering enabled");
        return false;
    }
#endif
    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    DetourAttach(reinterpret_cast<PVOID*>(&g_origUpscalePass), Hook_UpscalePass);
    if (g_origTaaPass != nullptr)
        DetourAttach(reinterpret_cast<PVOID*>(&g_origTaaPass), Hook_TaaPass);
    if (g_origGetJitterScale != nullptr)
        DetourAttach(reinterpret_cast<PVOID*>(&g_origGetJitterScale), Hook_GetJitterScale);
    if (g_origSetImageQualityRate != nullptr)
        DetourAttach(reinterpret_cast<PVOID*>(&g_origSetImageQualityRate), Hook_SetImageQualityRate);
    if (g_origDeserializeMsg != nullptr)
        DetourAttach(reinterpret_cast<PVOID*>(&g_origDeserializeMsg), Hook_DeserializeMsg);
    if (o_D3D12CreateDevice != nullptr)
        DetourAttach(reinterpret_cast<PVOID*>(&o_D3D12CreateDevice), hkD3D12CreateDevice);
    if (const auto err = DetourTransactionCommit(); err != NO_ERROR)
    {
        BRIDGE_LOG_ERROR("DetourTransactionCommit failed for DMC5 hooks: %ld", err);
        return false;
    }

    g_hooksActive.store(true, std::memory_order_release);
    BRIDGE_LOG_INFO("Installed DMC5 hooks: UpscalePass=%p, TaaPass=%p, JitterScale=%p, SetImageQuality=%p, "
                    "DeserializeMsg=%p, D3D12CreateDevice=%p",
                    upscaleTarget, taaTarget, jitterTarget, setQualityTarget, deserializeMsgTarget,
                    reinterpret_cast<void*>(o_D3D12CreateDevice));
    return true;
}

bool IsEngineHookActive()
{
    return g_hooksActive.load(std::memory_order_acquire);
}
} // namespace bridge::dmc5
