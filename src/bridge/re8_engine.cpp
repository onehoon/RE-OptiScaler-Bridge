#include "re8_engine.h"

#include "frame_snapshot.h"
#include "fsr2_client.h"
#include "bridge_fallback.h"
#ifdef RE_BRIDGE_UNIVERSAL
#include "re8_compute_bindings.h"
#endif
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

namespace bridge::re8
{
using Microsoft::WRL::ComPtr;

namespace
{
struct Re8FrameEntry
{
    bridge::NativeFrameSnapshot snap {};
    float deltaJitterNdcX = 0.0f;
    float deltaJitterNdcY = 0.0f;
};

struct PendingEasuState
{
    uintptr_t renderOutput = 0;
    void* colorSrv = nullptr;
    void* easuOutputUav = nullptr;
    bool valid = false;
};

enum class Re8Pass : uint8_t
{
    None = 0,
    Easu = 1,
    Rcas = 2,
};

struct KnownShader
{
    Re8Pass pass;
    const char* name;
    size_t bytecodeLength;
    std::array<uint8_t, 16> digest;
};

// DXBC container digests from Resident Evil Village (Steam DX12, FSR 1.0).
constexpr KnownShader kRe8Shaders[] = {
    { Re8Pass::Easu,
      "FSR1 EASU",
      19292,
      { 0xd0, 0x63, 0x97, 0xd3, 0xfb, 0x87, 0x90, 0x07, 0xe4, 0xb9, 0x6d, 0xb5, 0x46, 0x67, 0x98, 0x59 } },
    { Re8Pass::Rcas,
      "FSR1 RCAS",
      6812,
      { 0x5a, 0x5b, 0x79, 0x34, 0x5f, 0x13, 0x77, 0xc6, 0x65, 0x51, 0x4e, 0x3b, 0x84, 0xa3, 0x80, 0x17 } },
};

std::atomic<ID3D12PipelineState*> g_easuPso { nullptr };
std::atomic<ID3D12PipelineState*> g_rcasPso { nullptr };

std::atomic<bool> g_hooksActive { false };
std::atomic<bool> g_upscalerActive { false };
std::atomic<bool> g_optiScalerFailed { false };
std::atomic<bool> g_sawRcas { false };

bool CanUseBridge()
{
#ifdef RE_BRIDGE_UNIVERSAL
    if (!bridge::fsr2::IsReady()) return false;
#endif
    return !g_optiScalerFailed.load(std::memory_order_acquire);
}
std::atomic<bool> g_pendingReset { false };
std::atomic<uint64_t> g_taaFrame { 0 };
std::atomic<uint64_t> g_lastFsrFrame { 0 };

std::mutex g_queueMutex;
std::deque<Re8FrameEntry> g_frameQueue;
thread_local PendingEasuState g_pendingEasu {};
thread_local bool g_inBridgeEval = false;

LARGE_INTEGER g_lastFrameQpc {};
double g_secondsPerTick = 0.0;

struct CmdListState
{
    ID3D12PipelineState* pso = nullptr;
    ID3D12RootSignature* computeRootSig = nullptr;
    std::array<ID3D12DescriptorHeap*, 2> heaps {};
    UINT heapCount = 0;
#ifdef RE_BRIDGE_UNIVERSAL
    ComputeBindings bindings;
#endif
};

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
using ExecuteFsr1EasuFn = void(__fastcall*)(uintptr_t renderOutput, uintptr_t renderCtx, void* inputSrv,
                                            void* outputUav, uint8_t isHdr10);
using ExecuteFsr1RcasFn = void(__fastcall*)(uintptr_t renderOutput, uintptr_t renderCtx, void* inputSrv,
                                            void* outputUav, float sharpness, uint8_t isHdr10);
using TaaPassFn = uint32_t*(__fastcall*)(uintptr_t toneMapImpl, uint32_t* outFence, uintptr_t renderCtx,
                                         uint32_t* pingPongIdx);
using GetJitterScaleFn = float(__fastcall*)(uintptr_t toneMapComponent);

ExecuteFsr1EasuFn g_origEasu = nullptr;
ExecuteFsr1RcasFn g_origRcas = nullptr;
TaaPassFn g_origTaaPass = nullptr;
GetJitterScaleFn g_origGetJitterScale = nullptr;

// D3D12 hook typedefs
using D3D12CreateDeviceFn = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
using CreateComputePSOFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID,
                                                       void**);
using CreateCommandListFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, D3D12_COMMAND_LIST_TYPE,
                                                        ID3D12CommandAllocator*, ID3D12PipelineState*, REFIID, void**);
using SetPipelineStateFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12PipelineState*);
using SetDescriptorHeapsFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, ID3D12DescriptorHeap* const*);
using SetComputeRootSignatureFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12RootSignature*);
using DispatchFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT);
using ResetFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12CommandAllocator*, ID3D12PipelineState*);

D3D12CreateDeviceFn o_D3D12CreateDevice = nullptr;
CreateComputePSOFn o_CreateComputePSO = nullptr;
CreateCommandListFn o_CreateCommandList = nullptr;
SetPipelineStateFn o_SetPipelineState = nullptr;
SetDescriptorHeapsFn o_SetDescriptorHeaps = nullptr;
SetComputeRootSignatureFn o_SetComputeRootSignature = nullptr;
DispatchFn o_Dispatch = nullptr;
ResetFn o_Reset = nullptr;
#ifdef RE_BRIDGE_UNIVERSAL
constexpr GUID kRootLayoutTag { 0x3f0a2751, 0x337b, 0x4cab, { 0x98, 0x0d, 0x76, 0x4e, 0x2b, 0x0c, 0x42, 0x61 } };
using CreateRootSignatureFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, const void*, SIZE_T, REFIID, void**);
using SetRootTableFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_DESCRIPTOR_HANDLE);
using SetRootConstantFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT);
using SetRootConstantsFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, const void*, UINT);
using SetRootDescriptorFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_VIRTUAL_ADDRESS);
using ClearStateFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12PipelineState*);
using ExecuteBundleFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12GraphicsCommandList*);
ClearStateFn o_ClearState = nullptr;
ExecuteBundleFn o_ExecuteBundle = nullptr;
CreateRootSignatureFn o_CreateRootSignature = nullptr;
SetRootTableFn o_SetRootTable = nullptr;
SetRootConstantFn o_SetRootConstant = nullptr;
SetRootConstantsFn o_SetRootConstants = nullptr;
SetRootDescriptorFn o_SetRootCBV = nullptr, o_SetRootSRV = nullptr, o_SetRootUAV = nullptr;
#endif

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
            BRIDGE_LOG_WARN("Multiple AOB matches for RE8 %s", label);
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

ID3D12Resource* ExtractRe8D3D12Resource(void* viewPtr, bool isUav)
{
    if (viewPtr == nullptr)
        return nullptr;

    __try
    {
        // Verified RE8 SRV/UAV layout:
        //   SRV: view + 0x20 -> TextureDX12 + 0x98 -> holder + 0x10 -> ID3D12Resource*
        //   UAV: view + 0x30 -> TextureDX12 + 0x98 -> holder + 0x10 -> ID3D12Resource*
        const auto view = reinterpret_cast<uintptr_t>(viewPtr);
        const uintptr_t inner = *reinterpret_cast<const uintptr_t*>(view + (isUav ? 0x30u : 0x20u));
        if (!LooksLikeCanonicalPtr(inner))
            return nullptr;
        const uintptr_t holder = *reinterpret_cast<const uintptr_t*>(inner + 0x98u);
        if (!LooksLikeCanonicalPtr(holder))
            return nullptr;
        const uintptr_t resPtr = *reinterpret_cast<const uintptr_t*>(holder + 0x10u);
        return LooksLikeCanonicalPtr(resPtr) ? reinterpret_cast<ID3D12Resource*>(resPtr) : nullptr;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return nullptr;
    }
}

bool TryCaptureFrameSafe(uintptr_t renderOutput, void* colorSrv, void* outputUav, Re8FrameEntry& out)
{
    __try
    {
        if (renderOutput == 0 || colorSrv == nullptr || outputUav == nullptr)
            return false;

        // FSR 1.0 active check
        if (*reinterpret_cast<const int32_t*>(renderOutput + 0x1500) == 0)
            return false;

        const float rw = *reinterpret_cast<const float*>(renderOutput + 0x1440) -
                         *reinterpret_cast<const float*>(renderOutput + 0x1438);
        const float rh = *reinterpret_cast<const float*>(renderOutput + 0x1444) -
                         *reinterpret_cast<const float*>(renderOutput + 0x143c);
        const float dw = *reinterpret_cast<const float*>(renderOutput + 0x1450) -
                         *reinterpret_cast<const float*>(renderOutput + 0x1448);
        const float dh = *reinterpret_cast<const float*>(renderOutput + 0x1454) -
                         *reinterpret_cast<const float*>(renderOutput + 0x144c);
        if (!(rw > 0.0f && rh > 0.0f && dw > 0.0f && dh > 0.0f))
            return false;

        void* velocitySrv = *reinterpret_cast<void* const*>(renderOutput + 0x430);
        void* depthSrv = *reinterpret_cast<void* const*>(renderOutput + 0x488);

        ID3D12Resource* colorRes = ExtractRe8D3D12Resource(colorSrv, false);
        ID3D12Resource* outputRes = ExtractRe8D3D12Resource(outputUav, true);
        ID3D12Resource* depthRes = ExtractRe8D3D12Resource(depthSrv, false);
        ID3D12Resource* velocityRes = ExtractRe8D3D12Resource(velocitySrv, false);
        if (colorRes == nullptr || outputRes == nullptr || depthRes == nullptr || velocityRes == nullptr)
        {
            static std::atomic_flag loggedFail {};
            if (!loggedFail.test_and_set())
            {
                BRIDGE_LOG_WARN("RE8 TryCaptureFrameSafe failed: fsr=%d render=%.0fx%.0f display=%.0fx%.0f "
                                "views=(c=%p o=%p d=%p v=%p) res=(c=%p o=%p d=%p v=%p)",
                                *reinterpret_cast<const int32_t*>(renderOutput + 0x1500), rw, rh, dw, dh, colorSrv,
                                outputUav, depthSrv, velocitySrv, colorRes, outputRes, depthRes, velocityRes);
            }
            return false;
        }

        // Read jittered SceneInfo at +0x4d0 and post SceneInfo at +0xed0.
        const uintptr_t jitterSceneInfo = renderOutput + 0x4d0;
        const uintptr_t postSceneInfo = renderOutput + 0xed0;
        const float proj22 = *reinterpret_cast<const float*>(jitterSceneInfo + 0xd4);
        const float proj31 = *reinterpret_cast<const float*>(jitterSceneInfo + 0xe0);
        const float proj32 = *reinterpret_cast<const float*>(jitterSceneInfo + 0xe4);
        const float camNear = *reinterpret_cast<const float*>(postSceneInfo + 0x1cc);
        const float camFar = *reinterpret_cast<const float*>(postSceneInfo + 0x1dc);

        const float p31 = std::isfinite(proj31) ? proj31 : 0.0f;
        const float p32 = std::isfinite(proj32) ? proj32 : 0.0f;

        auto& s = out.snap;
        s.color = colorRes;
        s.output = outputRes;
        s.depth = depthRes;
        s.motion = velocityRes;
        s.renderWidth = static_cast<UINT>(rw);
        s.renderHeight = static_cast<UINT>(rh);
        s.displayWidth = static_cast<UINT>(dw);
        s.displayHeight = static_cast<UINT>(dh);
        s.tanHalfFov =
            (std::isfinite(proj22) && std::fabs(proj22) > 0.01f) ? (1.0f / std::fabs(proj22)) : 0.57735027f;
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
        s.reset = g_pendingReset.exchange(false, std::memory_order_acq_rel);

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

void Hook_ExecuteFsr1Easu(uintptr_t renderOutput, uintptr_t renderCtx, void* inputSrv, void* outputUav, uint8_t isHdr10)
{
    g_pendingEasu = { renderOutput, inputSrv, outputUav, true };
    g_origEasu(renderOutput, renderCtx, inputSrv, outputUav, isHdr10);
}

void Hook_ExecuteFsr1Rcas(uintptr_t renderOutput, uintptr_t renderCtx, void* inputSrv, void* outputUav, float sharpness,
                          uint8_t isHdr10)
{
    g_sawRcas.store(true, std::memory_order_release);
    if (CanUseBridge() && g_pendingEasu.valid &&
        g_pendingEasu.renderOutput == renderOutput)
    {
        Re8FrameEntry entry {};
        if (TryCaptureFrameSafe(renderOutput, g_pendingEasu.colorSrv, outputUav, entry))
        {
            g_lastFsrFrame.store(g_taaFrame.load(std::memory_order_relaxed), std::memory_order_release);
#ifndef RE_BRIDGE_UNIVERSAL
            bridge::mip_bias::Update(entry.snap.renderWidth, entry.snap.displayWidth);
            g_upscalerActive.store(true, std::memory_order_release);
#endif
            std::lock_guard lock(g_queueMutex);
            if (g_frameQueue.size() >= 8)
                g_frameQueue.pop_front();
            g_frameQueue.push_back(std::move(entry));
        }
    }
    g_pendingEasu.valid = false;
    g_origRcas(renderOutput, renderCtx, inputSrv, outputUav, sharpness, isHdr10);
}

uint32_t* __fastcall Hook_TaaPass(uintptr_t toneMapImpl, uint32_t* outFence, uintptr_t renderCtx,
                                  uint32_t* pingPongIdx)
{
    const uint64_t frame = g_taaFrame.fetch_add(1, std::memory_order_relaxed) + 1;
    const uint64_t lastFsr = g_lastFsrFrame.load(std::memory_order_acquire);
    if (frame > lastFsr + 2)
    {
        if (g_upscalerActive.exchange(false, std::memory_order_acq_rel))
            bridge::mip_bias::Reset();
    }

    if (toneMapImpl != 0 && *reinterpret_cast<const uint8_t*>(toneMapImpl + 0x22b) != 0)
        g_pendingReset.store(true, std::memory_order_release);

    if (g_upscalerActive.load(std::memory_order_acquire) && !g_optiScalerFailed.load(std::memory_order_acquire) &&
        toneMapImpl != 0)
    {
        auto* taaMode = reinterpret_cast<int32_t*>(toneMapImpl + 0x1f8);
        const int32_t savedMode = *taaMode;
        *taaMode = 5; // TemporalAA = Disabled
        uint32_t* res = g_origTaaPass(toneMapImpl, outFence, renderCtx, pingPongIdx);
        *taaMode = savedMode;
        return res;
    }
    return g_origTaaPass(toneMapImpl, outFence, renderCtx, pingPongIdx);
}

float __fastcall Hook_GetJitterScale(uintptr_t toneMapComponent)
{
    if (g_upscalerActive.load(std::memory_order_acquire) && !g_optiScalerFailed.load(std::memory_order_acquire))
        return 2.0f;
    return g_origGetJitterScale(toneMapComponent);
}

// ---------------------------------------------------------------------------
// Minimal zero-overhead D3D12 hooks for RE8 FSR 1.0 EASU/RCAS interception
// ---------------------------------------------------------------------------
inline Re8Pass GetRe8PassFast(ID3D12PipelineState* pso)
{
    if (pso == nullptr)
        return Re8Pass::None;
    if (pso == g_rcasPso.load(std::memory_order_relaxed))
        return Re8Pass::Rcas;
    if (pso == g_easuPso.load(std::memory_order_relaxed))
        return Re8Pass::Easu;
    return Re8Pass::None;
}

void TagRe8Pso(const D3D12_SHADER_BYTECODE& cs, REFIID riid, void** ppPipelineState)
{
    if (ppPipelineState == nullptr || *ppPipelineState == nullptr || cs.pShaderBytecode == nullptr ||
        cs.BytecodeLength < 20)
        return;

    const auto* bytes = static_cast<const uint8_t*>(cs.pShaderBytecode);
    if (std::memcmp(bytes, "DXBC", 4) != 0)
        return;

    for (const auto& s : kRe8Shaders)
    {
        if (cs.BytecodeLength == s.bytecodeLength && std::memcmp(bytes + 4, s.digest.data(), 16) == 0)
        {
            ComPtr<ID3D12PipelineState> pso;
            if (riid == __uuidof(ID3D12PipelineState))
                pso = static_cast<ID3D12PipelineState*>(*ppPipelineState);
            else
                static_cast<IUnknown*>(*ppPipelineState)->QueryInterface(IID_PPV_ARGS(&pso));
            if (pso)
            {
                if (s.pass == Re8Pass::Easu)
                    g_easuPso.store(pso.Get(), std::memory_order_release);
                else if (s.pass == Re8Pass::Rcas)
                    g_rcasPso.store(pso.Get(), std::memory_order_release);
                BRIDGE_LOG_INFO("Recognized RE8 %s compute pipeline (%zu bytes, pso=%p)", s.name, s.bytecodeLength,
                                pso.Get());
            }
            return;
        }
    }
}

#ifdef RE_BRIDGE_UNIVERSAL
HRESULT STDMETHODCALLTYPE hkCreateRootSignature(ID3D12Device* dev, UINT mask, const void* data, SIZE_T size,
                                                  REFIID riid, void** result)
{
    const HRESULT hr = o_CreateRootSignature(dev, mask, data, size, riid, result);
    if (FAILED(hr) || !result || !*result || !data) return hr;

    ComPtr<ID3D12VersionedRootSignatureDeserializer> deserializer;
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* desc = nullptr;
    if (FAILED(D3D12CreateVersionedRootSignatureDeserializer(data, size, IID_PPV_ARGS(&deserializer))) ||
        FAILED(deserializer->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_0, &desc)) || !desc)
        return hr;
    const auto& src = desc->Desc_1_0;
    if (src.NumParameters > 64) return hr;
    RootLayout layout {};
    layout.count = src.NumParameters;
    for (UINT i = 0; i < layout.count; ++i)
    {
        const auto& param = src.pParameters[i];
        layout.parameters[i].type = param.ParameterType;
        switch (param.ParameterType)
        {
        case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS:
            layout.parameters[i].count = param.Constants.Num32BitValues;
            if (!layout.parameters[i].count || layout.parameters[i].count > 64) return hr;
            break;
        case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE:
        case D3D12_ROOT_PARAMETER_TYPE_CBV:
        case D3D12_ROOT_PARAMETER_TYPE_SRV:
        case D3D12_ROOT_PARAMETER_TYPE_UAV: break;
        default: return hr;
        }
    }
    ComPtr<ID3D12RootSignature> signature;
    if (SUCCEEDED(static_cast<IUnknown*>(*result)->QueryInterface(IID_PPV_ARGS(&signature))) && signature)
        signature->SetPrivateData(kRootLayoutTag, sizeof(layout), &layout);
    return hr;
}

void InvalidateBindings(ID3D12GraphicsCommandList* list, ID3D12PipelineState* pso)
{
    if (g_inBridgeEval || !list) return;
    auto* state = GetCmdStateFast(list);
    state->pso = pso;
    state->computeRootSig = nullptr;
    state->heapCount = 0;
    state->bindings.SetLayout(nullptr);
}

void STDMETHODCALLTYPE hkClearState(ID3D12GraphicsCommandList* list, ID3D12PipelineState* pso)
{
    o_ClearState(list, pso);
    InvalidateBindings(list, pso);
}

void STDMETHODCALLTYPE hkExecuteBundle(ID3D12GraphicsCommandList* list, ID3D12GraphicsCommandList* bundle)
{
    o_ExecuteBundle(list, bundle);
    // Bundles can change inherited bindings without calls on the parent list.
    InvalidateBindings(list, nullptr);
}

void STDMETHODCALLTYPE hkSetRootTable(ID3D12GraphicsCommandList* list, UINT index, D3D12_GPU_DESCRIPTOR_HANDLE handle)
{
    if (!g_inBridgeEval && list) GetCmdStateFast(list)->bindings.SetTable(index, handle);
    o_SetRootTable(list, index, handle);
}

void STDMETHODCALLTYPE hkSetRootConstant(ID3D12GraphicsCommandList* list, UINT index, UINT value, UINT offset)
{
    if (!g_inBridgeEval && list) GetCmdStateFast(list)->bindings.SetConstants(index, 1, &value, offset);
    o_SetRootConstant(list, index, value, offset);
}

void STDMETHODCALLTYPE hkSetRootConstants(ID3D12GraphicsCommandList* list, UINT index, UINT count,
                                          const void* data, UINT offset)
{
    if (!g_inBridgeEval && list) GetCmdStateFast(list)->bindings.SetConstants(index, count, data, offset);
    o_SetRootConstants(list, index, count, data, offset);
}

void STDMETHODCALLTYPE hkSetRootCBV(ID3D12GraphicsCommandList* list, UINT index, D3D12_GPU_VIRTUAL_ADDRESS address)
{
    if (!g_inBridgeEval && list) GetCmdStateFast(list)->bindings.SetDescriptor(index, D3D12_ROOT_PARAMETER_TYPE_CBV, address);
    o_SetRootCBV(list, index, address);
}

void STDMETHODCALLTYPE hkSetRootSRV(ID3D12GraphicsCommandList* list, UINT index, D3D12_GPU_VIRTUAL_ADDRESS address)
{
    if (!g_inBridgeEval && list) GetCmdStateFast(list)->bindings.SetDescriptor(index, D3D12_ROOT_PARAMETER_TYPE_SRV, address);
    o_SetRootSRV(list, index, address);
}

void STDMETHODCALLTYPE hkSetRootUAV(ID3D12GraphicsCommandList* list, UINT index, D3D12_GPU_VIRTUAL_ADDRESS address)
{
    if (!g_inBridgeEval && list) GetCmdStateFast(list)->bindings.SetDescriptor(index, D3D12_ROOT_PARAMETER_TYPE_UAV, address);
    o_SetRootUAV(list, index, address);
}
#endif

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
#ifdef RE_BRIDGE_UNIVERSAL
        bool changed = count != st->heapCount;
        for (UINT i = 0; i < std::min<UINT>(count, 2); ++i)
            if (!heaps || st->heaps[i] != heaps[i]) changed = true;
        if (changed) st->bindings.HeapsChanged();
#endif
        st->heapCount = std::min<UINT>(count, 2);
        for (UINT i = 0; i < st->heapCount; ++i)
            st->heaps[i] = (heaps != nullptr) ? heaps[i] : nullptr;
    }
    o_SetDescriptorHeaps(list, count, heaps);
}

void STDMETHODCALLTYPE hkSetComputeRootSignature(ID3D12GraphicsCommandList* list, ID3D12RootSignature* rootSig)
{
    if (!g_inBridgeEval && list != nullptr)
    {
        auto* st = GetCmdStateFast(list);
#ifdef RE_BRIDGE_UNIVERSAL
        if (st->computeRootSig != rootSig)
        {
            RootLayout layout {};
            UINT size = sizeof(layout);
            const bool known = rootSig && SUCCEEDED(rootSig->GetPrivateData(kRootLayoutTag, &size, &layout)) &&
                size == sizeof(layout);
            st->bindings.SetLayout(known ? &layout : nullptr);
        }
#endif
        st->computeRootSig = rootSig;
    }
    o_SetComputeRootSignature(list, rootSig);
}

HRESULT STDMETHODCALLTYPE hkReset(ID3D12GraphicsCommandList* list, ID3D12CommandAllocator* alloc,
                                  ID3D12PipelineState* initPso)
{
    const HRESULT hr = o_Reset(list, alloc, initPso);
    if (SUCCEEDED(hr) && list != nullptr)
    {
        auto* st = GetCmdStateFast(list);
        st->pso = initPso;
        st->computeRootSig = nullptr;
        st->heapCount = 0;
#ifdef RE_BRIDGE_UNIVERSAL
        st->bindings.SetLayout(nullptr);
#endif
    }
    return hr;
}

void STDMETHODCALLTYPE hkDispatch(ID3D12GraphicsCommandList* list, UINT x, UINT y, UINT z)
{
#ifdef RE_BRIDGE_UNIVERSAL
    bool replaced = false;
#endif
    if (!g_inBridgeEval && list != nullptr)
    {
        const CmdListState* state = GetCmdStateFast(list);
        const Re8Pass pass = GetRe8PassFast(state->pso);
        if (pass == Re8Pass::Easu)
        {
#ifndef RE_BRIDGE_UNIVERSAL
            if (g_sawRcas.load(std::memory_order_acquire) && g_upscalerActive.load(std::memory_order_acquire) &&
                !g_optiScalerFailed.load(std::memory_order_acquire))
            {
                // Skip native FSR 1.0 EASU; OptiScaler will run at RCAS directly into the Linear HDR output.
                return;
            }
#else
            // Keep this frame's EASU output available if the later replacement fails.
            o_Dispatch(list, x, y, z);
            return;
#endif
        }
        else if (pass == Re8Pass::Rcas)
        {
            Re8FrameEntry entry {};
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

#ifdef RE_BRIDGE_UNIVERSAL
            const bool complete = state->pso && state->computeRootSig && state->heapCount <= 2 &&
                state->bindings.Complete(state->heapCount > 0);
            if (!complete)
            {
                if (g_upscalerActive.exchange(false, std::memory_order_acq_rel)) bridge::mip_bias::Reset();
                o_Dispatch(list, x, y, z);
                return;
            }
#endif
            if (haveEntry && entry.snap.color && entry.snap.output && entry.snap.depth && entry.snap.motion)
            {
                ComPtr<ID3D12Device> device;
                if (SUCCEEDED(list->GetDevice(IID_PPV_ARGS(&device))) && device)
                {
#ifdef RE_BRIDGE_UNIVERSAL
                    const CmdListState saved = *state;
#endif
                    g_inBridgeEval = true;

                    auto evaluate = [&] {
                        ID3D12Resource* rawVel = entry.snap.motion.Get();
                        ID3D12Resource* convVel = bridge::mv::ConvertVelocityToR16G16Float(
                            device.Get(), list, rawVel, entry.deltaJitterNdcX, entry.deltaJitterNdcY);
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
                            BRIDGE_LOG_INFO("RE8 FSR1->FSR2 resources: Color=%llux%u(fmt=%d) Output=%llux%u(fmt=%d) "
                                            "Depth=%llux%u(fmt=%d) RawVel=%llux%u(fmt=%d) ConvVel=%llux%u(fmt=%d)",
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
                            BRIDGE_LOG_INFO("RE8 frame %u: render=%ux%u display=%ux%u jitter=(%.4f,%.4f) "
                                            "dJitterNdc=(%.6f,%.6f) tanHalfFov=%.4f near=%.4f far=%.1f",
                                            idx, entry.snap.renderWidth, entry.snap.renderHeight, entry.snap.displayWidth,
                                            entry.snap.displayHeight, entry.snap.jitterX, entry.snap.jitterY,
                                            entry.deltaJitterNdcX, entry.deltaJitterNdcY, entry.snap.tanHalfFov,
                                            entry.snap.cameraNear, entry.snap.cameraFar);
                        }

                        return bridge::fsr2::Dispatch(device.Get(), list, entry.snap);
                    };
#ifdef RE_BRIDGE_UNIVERSAL
                    const bool ok = EvaluateWithRestoredBindings(list, saved.heapCount, saved.heaps.data(),
                        saved.computeRootSig, saved.pso, saved.bindings, evaluate);
#else
                    const bool ok = evaluate();
                    if (state->heapCount > 0)
                        o_SetDescriptorHeaps(list, state->heapCount, state->heaps.data());
                    if (state->computeRootSig != nullptr && o_SetComputeRootSignature != nullptr)
                        o_SetComputeRootSignature(list, state->computeRootSig);
                    if (state->pso != nullptr && o_SetPipelineState != nullptr)
                        o_SetPipelineState(list, state->pso);
#endif

                    g_inBridgeEval = false;

                    if (ok)
                    {
#ifdef RE_BRIDGE_UNIVERSAL
                        bridge::mip_bias::Update(entry.snap.renderWidth, entry.snap.displayWidth);
                        g_upscalerActive.store(true, std::memory_order_release);
                        replaced = true;
#else
                        return;
#endif
                    }
                    else
                    {
                        g_optiScalerFailed.store(true, std::memory_order_release);
                        if (g_upscalerActive.exchange(false, std::memory_order_acq_rel))
                            bridge::mip_bias::Reset();
                    }
                }
            }
#ifdef RE_BRIDGE_UNIVERSAL
            // An empty queue or unavailable device also leaves native RCAS in charge.
            if (!replaced && g_upscalerActive.exchange(false, std::memory_order_acq_rel))
                bridge::mip_bias::Reset();
#endif
        }
    }
#ifdef RE_BRIDGE_UNIVERSAL
    bridge::RunNativeUnlessReplaced(replaced, [&] { o_Dispatch(list, x, y, z); });
#else
    o_Dispatch(list, x, y, z);
#endif
}

void EnsureCmdListHooked(ID3D12GraphicsCommandList* list)
{
    if (list == nullptr || g_cmdListHooked.exchange(true, std::memory_order_acq_rel))
        return;

    auto** vtbl = *reinterpret_cast<void***>(list);
    o_Reset = reinterpret_cast<ResetFn>(vtbl[10]);
    o_Dispatch = reinterpret_cast<DispatchFn>(vtbl[14]);
    o_SetPipelineState = reinterpret_cast<SetPipelineStateFn>(vtbl[25]);
    o_SetDescriptorHeaps = reinterpret_cast<SetDescriptorHeapsFn>(vtbl[28]);
    o_SetComputeRootSignature = reinterpret_cast<SetComputeRootSignatureFn>(vtbl[29]);
#ifdef RE_BRIDGE_UNIVERSAL
    o_ClearState = reinterpret_cast<ClearStateFn>(vtbl[11]);
    o_ExecuteBundle = reinterpret_cast<ExecuteBundleFn>(vtbl[27]);
    o_SetRootTable = reinterpret_cast<SetRootTableFn>(vtbl[31]);
    o_SetRootConstant = reinterpret_cast<SetRootConstantFn>(vtbl[33]);
    o_SetRootConstants = reinterpret_cast<SetRootConstantsFn>(vtbl[35]);
    o_SetRootCBV = reinterpret_cast<SetRootDescriptorFn>(vtbl[37]);
    o_SetRootSRV = reinterpret_cast<SetRootDescriptorFn>(vtbl[39]);
    o_SetRootUAV = reinterpret_cast<SetRootDescriptorFn>(vtbl[41]);
#endif

    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    DetourAttach(reinterpret_cast<PVOID*>(&o_Reset), hkReset);
    DetourAttach(reinterpret_cast<PVOID*>(&o_Dispatch), hkDispatch);
    DetourAttach(reinterpret_cast<PVOID*>(&o_SetPipelineState), hkSetPipelineState);
    DetourAttach(reinterpret_cast<PVOID*>(&o_SetDescriptorHeaps), hkSetDescriptorHeaps);
    DetourAttach(reinterpret_cast<PVOID*>(&o_SetComputeRootSignature), hkSetComputeRootSignature);
#ifdef RE_BRIDGE_UNIVERSAL
    DetourAttach(reinterpret_cast<PVOID*>(&o_ClearState), hkClearState);
    DetourAttach(reinterpret_cast<PVOID*>(&o_ExecuteBundle), hkExecuteBundle);
    DetourAttach(reinterpret_cast<PVOID*>(&o_SetRootTable), hkSetRootTable);
    DetourAttach(reinterpret_cast<PVOID*>(&o_SetRootConstant), hkSetRootConstant);
    DetourAttach(reinterpret_cast<PVOID*>(&o_SetRootConstants), hkSetRootConstants);
    DetourAttach(reinterpret_cast<PVOID*>(&o_SetRootCBV), hkSetRootCBV);
    DetourAttach(reinterpret_cast<PVOID*>(&o_SetRootSRV), hkSetRootSRV);
    DetourAttach(reinterpret_cast<PVOID*>(&o_SetRootUAV), hkSetRootUAV);
#endif
    if (DetourTransactionCommit() == NO_ERROR)
        BRIDGE_LOG_INFO("Hooked RE8 ID3D12GraphicsCommandList vtable");
    else
        g_cmdListHooked.store(false, std::memory_order_release);
}

HRESULT STDMETHODCALLTYPE hkCreateComputePSO(ID3D12Device* dev, const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc,
                                             REFIID riid, void** ppPipelineState)
{
    const HRESULT hr = o_CreateComputePSO(dev, desc, riid, ppPipelineState);
    if (SUCCEEDED(hr) && desc != nullptr)
        TagRe8Pso(desc->CS, riid, ppPipelineState);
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
        {
            EnsureCmdListHooked(cl.Get());
#ifdef RE_BRIDGE_UNIVERSAL
            // A newly allocated command list can reuse a previous address.
            InvalidateBindings(cl.Get(), initPso);
#endif
        }
    }
    return hr;
}

void EnsureDeviceHooked(ID3D12Device* dev)
{
    if (dev == nullptr || g_deviceHooked.exchange(true, std::memory_order_acq_rel))
        return;

    auto** vtbl = *reinterpret_cast<void***>(dev);
    o_CreateComputePSO = reinterpret_cast<CreateComputePSOFn>(vtbl[11]);
#ifdef RE_BRIDGE_UNIVERSAL
    o_CreateRootSignature = reinterpret_cast<CreateRootSignatureFn>(vtbl[16]);
#endif
    o_CreateCommandList = reinterpret_cast<CreateCommandListFn>(vtbl[12]);

    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    DetourAttach(reinterpret_cast<PVOID*>(&o_CreateComputePSO), hkCreateComputePSO);
#ifdef RE_BRIDGE_UNIVERSAL
    DetourAttach(reinterpret_cast<PVOID*>(&o_CreateRootSignature), hkCreateRootSignature);
#endif
    DetourAttach(reinterpret_cast<PVOID*>(&o_CreateCommandList), hkCreateCommandList);
    if (DetourTransactionCommit() == NO_ERROR)
    {
        BRIDGE_LOG_INFO("Hooked RE8 ID3D12Device vtable");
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

    constexpr std::array<int, 38> kEasuAob {
        0x48, 0x89, 0x6C, 0x24, 0x18, 0x56, 0x57, 0x41, 0x56, 0x48, 0x83, 0xEC, 0x50, 0x48, 0x8B, 0xF2,
        0x49, 0x8B, 0xE8, 0x48, 0x8B, 0x91, 0xF8, 0x14, 0x00, 0x00, 0x48, 0x8B, 0xF9, 0x48, 0x8B, 0xCE,
        0x45, 0x33, 0xC0, 0x4D, 0x8B, 0xF1,
    };
    constexpr std::array<int, 38> kRcasAob {
        0x48, 0x89, 0x6C, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x48, 0x89, 0x7C, 0x24, 0x20, 0x41,
        0x56, 0x48, 0x83, 0xEC, 0x40, 0x48, 0x8B, 0xFA, 0x49, 0x8B, 0xE8, 0x48, 0x8B, 0x91, 0xF0, 0x14,
        0x00, 0x00, 0x48, 0x8B, 0xF1, 0x48,
    };
    constexpr std::array<int, 48> kTaaPassAob {
        0x40, 0x55, 0x53, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0xAC, 0x24, 0x48, 0xFF, 0xFF, 0xFF, 0x48,
        0x81, 0xEC, 0xB8, 0x01, 0x00, 0x00, 0x48, 0x8B, 0x05, -1,   -1,   -1,   -1,   0x48, 0x33, 0xC4,
        0x48, 0x89, 0x45, 0x28, 0xC7, 0x02, 0xFE, 0xFF, 0xFF, 0xFF, 0x48, 0x8B, 0xDA, 0xF2, 0x0F, 0x10,
    };
    constexpr std::array<int, 46> kGetJitterScaleAob {
        0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0x41, 0x30, 0x48, 0x8B, 0xD9, 0x80, 0xB8, 0x5A,
        0x01, 0x00, 0x00, 0x00, 0x75, 0x49, 0x83, 0xB8, 0xF8, 0x01, 0x00, 0x00, 0x05, 0x74, 0x40, 0x48,
        0x8B, 0x05, -1,   -1,   -1,   -1,   0x48, 0x8B, 0x88, 0xC8, 0x4A, 0x00, 0x00, 0xE8,
    };

    void* easuTarget = ScanExecSectionUnique(kEasuAob.data(), kEasuAob.size(), "ExecuteFsr1Easu");
    void* rcasTarget = ScanExecSectionUnique(kRcasAob.data(), kRcasAob.size(), "ExecuteFsr1Rcas");
    void* taaTarget = ScanExecSectionUnique(kTaaPassAob.data(), kTaaPassAob.size(), "TaaPass");
    void* jitterTarget = ScanExecSectionUnique(kGetJitterScaleAob.data(), kGetJitterScaleAob.size(), "GetJitterScale");

    if (easuTarget == nullptr || rcasTarget == nullptr)
    {
        BRIDGE_LOG_ERROR("Failed to locate RE8 FSR1 hooks (easu=%p, rcas=%p)", easuTarget, rcasTarget);
        return false;
    }

    LARGE_INTEGER freq {};
    if (QueryPerformanceFrequency(&freq) && freq.QuadPart > 0)
        g_secondsPerTick = 1.0 / static_cast<double>(freq.QuadPart);

    g_origEasu = reinterpret_cast<ExecuteFsr1EasuFn>(easuTarget);
    g_origRcas = reinterpret_cast<ExecuteFsr1RcasFn>(rcasTarget);
    g_origTaaPass = reinterpret_cast<TaaPassFn>(taaTarget);
    g_origGetJitterScale = reinterpret_cast<GetJitterScaleFn>(jitterTarget);

    HMODULE d3d12Mod = GetModuleHandleW(L"d3d12.dll");
    if (d3d12Mod == nullptr)
        d3d12Mod = LoadLibraryW(L"d3d12.dll");
    if (d3d12Mod != nullptr)
        o_D3D12CreateDevice = reinterpret_cast<D3D12CreateDeviceFn>(GetProcAddress(d3d12Mod, "D3D12CreateDevice"));

    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    DetourAttach(reinterpret_cast<PVOID*>(&g_origEasu), Hook_ExecuteFsr1Easu);
    DetourAttach(reinterpret_cast<PVOID*>(&g_origRcas), Hook_ExecuteFsr1Rcas);
    if (g_origTaaPass != nullptr)
        DetourAttach(reinterpret_cast<PVOID*>(&g_origTaaPass), Hook_TaaPass);
    if (g_origGetJitterScale != nullptr)
        DetourAttach(reinterpret_cast<PVOID*>(&g_origGetJitterScale), Hook_GetJitterScale);
    if (o_D3D12CreateDevice != nullptr)
        DetourAttach(reinterpret_cast<PVOID*>(&o_D3D12CreateDevice), hkD3D12CreateDevice);
    if (const auto err = DetourTransactionCommit(); err != NO_ERROR)
    {
        BRIDGE_LOG_ERROR("DetourTransactionCommit failed for RE8 hooks: %ld", err);
        return false;
    }

    g_hooksActive.store(true, std::memory_order_release);
    BRIDGE_LOG_INFO("Installed RE8 hooks: EASU=%p, RCAS=%p, TaaPass=%p, JitterScale=%p, D3D12CreateDevice=%p",
                    easuTarget, rcasTarget, taaTarget, jitterTarget, reinterpret_cast<void*>(o_D3D12CreateDevice));
    return true;
}

bool IsEngineHookActive()
{
    return g_hooksActive.load(std::memory_order_acquire);
}
} // namespace bridge::re8
