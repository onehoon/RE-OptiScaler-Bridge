#include "re_dx12_engine.h"

#include "frame_snapshot.h"
#include "fsr2_client.h"
#include "log.h"
#include "mip_bias.h"
#include "mv_convert.h"
#include "re4_engine.h"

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
#include <mutex>

namespace bridge::re_dx12
{
namespace
{
// Command input struct passed to QueueDlssCmd(renderCtx, 2, &cmd).
struct DlssEvalCmdInput
{
    uint8_t reset;
    uint8_t pad[3];
    uint32_t token; // engine's sharpness slot, repurposed as ring-buffer token
    uint32_t renderWidth;
    uint32_t renderHeight;
    void* colorTex;
    void* outputTex;
    void* depthTex;
    void* velocityTex;
    void* exposureTex;
};
static_assert(sizeof(DlssEvalCmdInput) == 0x38);

// Runtime payload built by RE Engine's DX12 command executor (opcode 0x1d) and
// passed to VendorExtension::vtable[28](self, 3, &params, 0x40, ...).
struct DlssEvalParams
{
    uint8_t reset;
    uint8_t pad[3];
    uint32_t renderWidth;
    uint32_t renderHeight;
    uint32_t token;
    ID3D12Resource* color;
    ID3D12Resource* output;
    ID3D12Resource* depth;
    ID3D12Resource* velocity;
    ID3D12Resource* exposure;
    ID3D12GraphicsCommandList* cmdList;
};
static_assert(sizeof(DlssEvalParams) == 0x40);

struct FrameMeta
{
    uint32_t token = 0;
    UINT renderWidth = 0;
    UINT renderHeight = 0;
    UINT displayWidth = 0;
    UINT displayHeight = 0;
    float jitterX = 0.0f;
    float jitterY = 0.0f;
    float deltaJitterNdcX = 0.0f;
    float deltaJitterNdcY = 0.0f;
    float tanHalfFov = 0.57735027f;
    float cameraNear = 0.1f;
    float cameraFar = 1000.0f;
    float deltaTimeSeconds = 0.0166667f;
    bool hdr = true;
    bool reset = false;
};

constexpr size_t kRingSize = 64;
std::array<FrameMeta, kRingSize> g_metaRing {};
std::atomic<uint32_t> g_nextToken { 1 };
std::atomic<bool> g_hooksActive { false };
std::atomic<bool> g_optiScalerFailed { false };
std::atomic<bool> g_upscalerActive { false };
#ifdef RE_BRIDGE_UNIVERSAL
struct NativeMode
{
    uintptr_t output = 0;
    uint8_t useDlss = 0, beforePost = 0;
};
std::mutex g_modeMutex;
NativeMode g_nativeMode {};
#endif

bool CanUseBridge()
{
#ifdef RE_BRIDGE_UNIVERSAL
    if (!g_hooksActive.load(std::memory_order_acquire) || !bridge::fsr2::IsReady()) return false;
#endif
    return !g_optiScalerFailed.load(std::memory_order_acquire);
}

void ResetBridge()
{
    if (g_upscalerActive.exchange(false, std::memory_order_acq_rel))
        bridge::mip_bias::Reset();
}
const GameProfile* g_activeProfile = nullptr;

LARGE_INTEGER g_lastFrameQpc {};
double g_secondsPerTick = 0.0;

using UpscalePassFn = uint8_t(__fastcall*)(uintptr_t param1, uintptr_t renderCtx, uint8_t earlyFlag,
                                           uint32_t pingPongIdx);
using QueueDlssCmdFn = void(__fastcall*)(uintptr_t renderCtx, uint32_t subCmd, const DlssEvalCmdInput* cmd);
using VendorExtDispatchFn = void(__fastcall*)(void* self, int cmd, void* data, int dataSize, void* outResult);
using TaaPassFn = uint32_t*(__fastcall*)(uintptr_t toneMapImpl, uint32_t* outFence, uintptr_t renderCtx,
                                         uint32_t* pingPongIdx);
using GetJitterScaleFn = float(__fastcall*)(uintptr_t toneMapComponent);
using SetDlssModeFn = void(__fastcall*)(uintptr_t renderOutput, uint8_t isUseDlss, uint8_t isBeforePost);
using ExecuteDlssPassFn = void(__fastcall*)(uintptr_t renderOutput, uintptr_t renderCtx);
using BindComputePipelineFn = uint8_t(__fastcall*)(uintptr_t device, uintptr_t stateCache, void* cmdList,
                                                   uintptr_t shaderObj);

UpscalePassFn g_originalUpscalePass = nullptr;
QueueDlssCmdFn g_queueDlssCmd = nullptr;
VendorExtDispatchFn g_originalNvVendorDispatch = nullptr;
TaaPassFn g_originalTaaPass = nullptr;
GetJitterScaleFn g_originalGetJitterScale = nullptr;
SetDlssModeFn g_originalSetDlssMode = nullptr;
ExecuteDlssPassFn g_originalExecuteDlssPass = nullptr;
BindComputePipelineFn g_originalBindComputePipeline = nullptr;

thread_local bool g_dirtyComputeState = false;

const char* GameTag()
{
    return (g_activeProfile != nullptr && g_activeProfile->name != nullptr) ? g_activeProfile->name : "RE";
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
        const auto* start = base + sections[s].VirtualAddress;
        const size_t size = sections[s].Misc.VirtualSize;

        bool multi = false;
        const uint8_t* hit = bridge::re4::ScanUniqueAob(start, size, pattern, patternLen, &multi);
        if (multi)
        {
            BRIDGE_LOG_WARN("Multiple AOB matches for %s in section %u", label, s);
            return nullptr;
        }
        if (hit != nullptr)
        {
            if (found != nullptr)
            {
                BRIDGE_LOG_WARN("Multiple AOB matches for %s across sections", label);
                return nullptr;
            }
            found = hit;
        }
    }
    return const_cast<uint8_t*>(found);
}

void HandleEvaluateUpscaler(const DlssEvalParams* params)
{
    if (params == nullptr || params->cmdList == nullptr || params->color == nullptr || params->output == nullptr ||
        params->depth == nullptr || params->velocity == nullptr)
    {
        return;
    }

    Microsoft::WRL::ComPtr<ID3D12Device> device;
    if (FAILED(params->color->GetDevice(IID_PPV_ARGS(&device))) || !device)
        return;

    const FrameMeta& meta = g_metaRing[params->token & (kRingSize - 1)];

    const D3D12_RESOURCE_DESC colorDesc = params->color->GetDesc();
    const D3D12_RESOURCE_DESC outputDesc = params->output->GetDesc();
    const D3D12_RESOURCE_DESC depthDesc = params->depth->GetDesc();
    const D3D12_RESOURCE_DESC velDesc = params->velocity->GetDesc();

    ID3D12Resource* mvRes = bridge::mv::ConvertVelocityToR16G16Float(
        device.Get(), params->cmdList, params->velocity, meta.deltaJitterNdcX, meta.deltaJitterNdcY);
    if (mvRes == nullptr)
        mvRes = params->velocity;

    static std::atomic<uint32_t> loggedFrames { 0 };
    const uint32_t frameLogIdx = loggedFrames.fetch_add(1, std::memory_order_relaxed);
    if (frameLogIdx == 0)
    {
        const D3D12_RESOURCE_DESC mvDesc = mvRes->GetDesc();
        BRIDGE_LOG_INFO("%s case 0x1d resources: Color=%llux%u(fmt=%d) Output=%llux%u(fmt=%d) "
                        "Depth=%llux%u(fmt=%d) RawVel=%llux%u(fmt=%d) ConvVel=%llux%u(fmt=%d)",
                        GameTag(), static_cast<unsigned long long>(colorDesc.Width), colorDesc.Height,
                        static_cast<int>(colorDesc.Format), static_cast<unsigned long long>(outputDesc.Width),
                        outputDesc.Height, static_cast<int>(outputDesc.Format),
                        static_cast<unsigned long long>(depthDesc.Width), depthDesc.Height,
                        static_cast<int>(depthDesc.Format), static_cast<unsigned long long>(velDesc.Width),
                        velDesc.Height, static_cast<int>(velDesc.Format),
                        static_cast<unsigned long long>(mvDesc.Width), mvDesc.Height,
                        static_cast<int>(mvDesc.Format));
    }
    if (frameLogIdx < 8)
    {
        BRIDGE_LOG_INFO("%s frame %u: render=%ux%u display=%ux%u jitter=(%.4f,%.4f) dJitterNdc=(%.6f,%.6f) "
                        "tanHalfFov=%.4f near=%.4f far=%.1f",
                        GameTag(), frameLogIdx, meta.renderWidth, meta.renderHeight, meta.displayWidth,
                        meta.displayHeight, meta.jitterX, meta.jitterY, meta.deltaJitterNdcX, meta.deltaJitterNdcY,
                        meta.tanHalfFov, meta.cameraNear, meta.cameraFar);
    }

    bridge::NativeFrameSnapshot snap {};
    snap.color = params->color;
    snap.output = params->output;
    snap.depth = params->depth;
    snap.motion = mvRes;
    snap.renderWidth = (meta.renderWidth > 0) ? meta.renderWidth : params->renderWidth;
    snap.renderHeight = (meta.renderHeight > 0) ? meta.renderHeight : params->renderHeight;
    snap.displayWidth = (meta.displayWidth > 0) ? meta.displayWidth : static_cast<UINT>(outputDesc.Width);
    snap.displayHeight = (meta.displayHeight > 0) ? meta.displayHeight : outputDesc.Height;
    snap.jitterX = meta.jitterX;
    snap.jitterY = meta.jitterY;
    snap.tanHalfFov = meta.tanHalfFov;
    snap.cameraNear = meta.cameraNear;
    snap.cameraFar = meta.cameraFar;
    snap.deltaTimeSeconds = meta.deltaTimeSeconds;
    snap.reset = meta.reset || (params->reset != 0);
    snap.hdr = meta.hdr;
    // Our compute shader already subtracts current-frame projection jitter from RawVel,
    // so ConvVel is 100% unjittered (matching RE4 native FSR 2). Keep mvJittered = false.
    snap.mvJittered = false;
    snap.motionScaleX = 0.5f * static_cast<float>(snap.renderWidth);
    snap.motionScaleY = -0.5f * static_cast<float>(snap.renderHeight);

    if (!bridge::fsr2::Dispatch(device.Get(), params->cmdList, snap))
    {
        g_optiScalerFailed.store(true, std::memory_order_release);
        ResetBridge();
    }
    // Our MV compute pass + OptiScaler/DLSS overwrite the D3D12 ComputeRootSignature and
    // PipelineState on params->cmdList, while opcode 0x1d only restores DescriptorHeaps.
    // Force the engine's next compute dispatch on this worker thread to re-bind them.
    g_dirtyComputeState = true;
}

uint8_t __fastcall Hook_BindComputePipeline(uintptr_t device, uintptr_t stateCache, void* cmdList, uintptr_t shaderObj)
{
    if (g_dirtyComputeState && stateCache != 0)
    {
        g_dirtyComputeState = false;
        *reinterpret_cast<uintptr_t*>(stateCache + 0x2b0) = 0;    // cached compute shader
        *reinterpret_cast<uintptr_t*>(stateCache + 0x2c0) = 0;    // cached ComputeRootSignature
        *reinterpret_cast<uintptr_t*>(stateCache + 0x2a8) = 0;    // cached PipelineState
        *reinterpret_cast<uint64_t*>(stateCache + 0x138) = ~0ull; // cached root constant
    }
    return g_originalBindComputePipeline(device, stateCache, cmdList, shaderObj);
}

#ifdef RE_BRIDGE_UNIVERSAL
bool IsBridgeCommand(int cmd, void* data)
{
    if (cmd != 3 || data == nullptr) return false;
    const auto* params = static_cast<const DlssEvalParams*>(data);
    const uint32_t token = params->token;
    return token != 0 && g_metaRing[token & (kRingSize - 1)].token == token;
}

VendorExtDispatchFn g_originalAmdVendor = nullptr;
VendorExtDispatchFn g_originalIntelVendor = nullptr;
#endif

void __fastcall Hook_NvVendorExtDispatch(void* self, int cmd, void* data, int dataSize, void* outResult)
{
#ifdef RE_BRIDGE_UNIVERSAL
    if (IsBridgeCommand(cmd, data))
#else
    if (cmd == 3 && data != nullptr)
#endif
    {
        HandleEvaluateUpscaler(reinterpret_cast<const DlssEvalParams*>(data));
        return;
    }
    if (g_originalNvVendorDispatch != nullptr)
        g_originalNvVendorDispatch(self, cmd, data, dataSize, outResult);
}

#ifdef RE_BRIDGE_UNIVERSAL
void DispatchVendor(void* self, int cmd, void* data, int dataSize, void* out, VendorExtDispatchFn original)
{
    if (IsBridgeCommand(cmd, data))
        HandleEvaluateUpscaler(reinterpret_cast<const DlssEvalParams*>(data));
    else if (original)
        original(self, cmd, data, dataSize, out);
}

void __fastcall Hook_AmdVendor(void* self, int cmd, void* data, int size, void* out)
{
    DispatchVendor(self, cmd, data, size, out, g_originalAmdVendor);
}

void __fastcall Hook_IntelVendor(void* self, int cmd, void* data, int size, void* out)
{
    DispatchVendor(self, cmd, data, size, out, g_originalIntelVendor);
}
#else
void __fastcall Hook_GenericVendorExtDispatch(void* /*self*/, int cmd, void* data, int /*dataSize*/, void* /*out*/)
{
    if (cmd == 3 && data != nullptr)
        HandleEvaluateUpscaler(reinterpret_cast<const DlssEvalParams*>(data));
}
#endif

bool TryBuildDlssCommandSafe(uintptr_t param1, bool preTonemapHdr, uint32_t pingPongIdx, DlssEvalCmdInput& outCmd,
                             FrameMeta& outMeta)
{
    __try
    {
        if (param1 == 0)
            return false;

        // Exact FSR 1.0 active check.
        if (*reinterpret_cast<const int32_t*>(param1 + 0x17f0) == 0)
            return false;
        if (!preTonemapHdr && *reinterpret_cast<const uintptr_t*>(param1 + 0x170) == 0)
            return false;

        const float rw = *reinterpret_cast<const float*>(param1 + 0x1720) -
                         *reinterpret_cast<const float*>(param1 + 0x1718);
        const float rh = *reinterpret_cast<const float*>(param1 + 0x1724) -
                         *reinterpret_cast<const float*>(param1 + 0x171c);
        const float dw = *reinterpret_cast<const float*>(param1 + 0x1740) -
                         *reinterpret_cast<const float*>(param1 + 0x1738);
        const float dh = *reinterpret_cast<const float*>(param1 + 0x1744) -
                         *reinterpret_cast<const float*>(param1 + 0x173c);
        if (!(rw > 0.0f && rh > 0.0f && dw > 0.0f && dh > 0.0f))
            return false;

        void* colorTex = nullptr;
        void* outputTex = nullptr;
        if (preTonemapHdr)
        {
            // Dormant pre-ToneMapping Linear HDR DLSS path:
            // Input  = param1 + 0x218 (render-res Linear HDR before ToneMapping/Bloom/FilmGrain)
            // Output = param1 + 0x298 (display-res Linear HDR, fed into native-res Post-FX)
            colorTex = *reinterpret_cast<void* const*>(param1 + 0x218);
            outputTex = *reinterpret_cast<void* const*>(param1 + 0x298);
        }
        else
        {
            const uint64_t idx = pingPongIdx & 1u;
            colorTex = *reinterpret_cast<void* const*>(param1 + 0x298 + idx * 8);
            if (colorTex == nullptr)
                colorTex = *reinterpret_cast<void* const*>(param1 + 0x218);
            outputTex = *reinterpret_cast<void* const*>(param1 + 0x140);
        }
        void* depthTex = *reinterpret_cast<void* const*>(param1 + 0x4e0);
        void* velocityTex = *reinterpret_cast<void* const*>(param1 + 0x488);
        void* exposureTex = *reinterpret_cast<void* const*>(param1 + 0x458);
        if (exposureTex == nullptr)
            exposureTex = velocityTex; // non-null dummy so opcode 0x1d never dereferences null

        if (colorTex == nullptr || outputTex == nullptr || depthTex == nullptr || velocityTex == nullptr)
            return false;

        // Read jittered SceneInfo at param1 + 0x540 and post SceneInfo at param1 + 0xf40.
        const uintptr_t jitterSceneInfo = param1 + 0x540;
        const uintptr_t postSceneInfo = param1 + 0xf40;
        const float proj22 = *reinterpret_cast<const float*>(jitterSceneInfo + 0xd4);
        const float proj31 = *reinterpret_cast<const float*>(jitterSceneInfo + 0xe0);
        const float proj32 = *reinterpret_cast<const float*>(jitterSceneInfo + 0xe4);
        const float camNear = *reinterpret_cast<const float*>(postSceneInfo + 0x1cc);
        const float camFar = *reinterpret_cast<const float*>(postSceneInfo + 0x1dc);

        const float p31 = std::isfinite(proj31) ? proj31 : 0.0f;
        const float p32 = std::isfinite(proj32) ? proj32 : 0.0f;

        outMeta.renderWidth = static_cast<UINT>(rw);
        outMeta.renderHeight = static_cast<UINT>(rh);
        outMeta.displayWidth = static_cast<UINT>(dw);
        outMeta.displayHeight = static_cast<UINT>(dh);
        outMeta.tanHalfFov =
            (std::isfinite(proj22) && std::fabs(proj22) > 0.01f) ? (1.0f / std::fabs(proj22)) : 0.57735027f;
        // RE Engine uses right-handed view space (proj[2][3] = -1.0 -> clip.w = -z_view),
        // so ndc.xy = ndc0.xy - proj._31/_32 => ndcShift = (-p31, -p32).
        // Official AMD FSR 2 convention (which OptiScaler translates to DLSS/XeSS/FSR3):
        //   jitterOffset.x = +ndcShiftX * W * 0.5 = -p31 * W * 0.5
        //   jitterOffset.y = -ndcShiftY * H * 0.5 = +p32 * H * 0.5
        // prevViewProjMat is UNJITTERED while viewProjInvMat is JITTERED, so FillVelocityPS
        // (prevNDC - currNDC) on static camera equals (+p31, +p32) -> subtract (+p31, +p32) on GPU.
        outMeta.jitterX = -p31 * rw * 0.5f;
        outMeta.jitterY = p32 * rh * 0.5f;
        outMeta.deltaJitterNdcX = p31;
        outMeta.deltaJitterNdcY = p32;

        outMeta.cameraNear = (std::isfinite(camNear) && camNear > 0.0001f && camNear < 100.0f) ? camNear : 0.1f;
        outMeta.cameraFar = (std::isfinite(camFar) && camFar > outMeta.cameraNear && camFar < 100000.0f) ? camFar
                                                                                                         : 1000.0f;
        outMeta.hdr = preTonemapHdr;
        outMeta.reset = (*reinterpret_cast<const uint8_t*>(param1 + 0x485) != 0);

        outCmd = {};
        outCmd.reset = outMeta.reset ? 1u : 0u;
        outCmd.renderWidth = outMeta.renderWidth;
        outCmd.renderHeight = outMeta.renderHeight;
        outCmd.colorTex = colorTex;
        outCmd.outputTex = outputTex;
        outCmd.depthTex = depthTex;
        outCmd.velocityTex = velocityTex;
        outCmd.exposureTex = exposureTex;
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

uint32_t* __fastcall Hook_TaaPass(uintptr_t toneMapImpl, uint32_t* outFence, uintptr_t renderCtx,
                                  uint32_t* pingPongIdx)
{
    if (g_upscalerActive.load(std::memory_order_acquire) && !g_optiScalerFailed.load(std::memory_order_acquire) &&
        toneMapImpl != 0)
    {
        auto* taaMode = reinterpret_cast<int32_t*>(toneMapImpl + 0x21c);
        const int32_t savedMode = *taaMode;
        *taaMode = 5; // TemporalAA = Disabled
        uint32_t* res = g_originalTaaPass(toneMapImpl, outFence, renderCtx, pingPongIdx);
        *taaMode = savedMode;
        return res;
    }
    return g_originalTaaPass(toneMapImpl, outFence, renderCtx, pingPongIdx);
}

float __fastcall Hook_GetJitterScale(uintptr_t toneMapComponent)
{
    // RE Engine applies: proj31 += jitterScale * (halton[-0.5..+0.5] / renderWidth).
    // In DirectX NDC [-1..+1], 1 pixel = 2.0 / renderWidth, so default jitterScale=1.0
    // only jitters [-0.25..+0.25] px. Returning 2.0f expands 16-phase Halton(2,3) to
    // the full [-0.5..+0.5] pixel range and keeps jitter active even if TAA is disabled.
    if (g_upscalerActive.load(std::memory_order_acquire) && !g_optiScalerFailed.load(std::memory_order_acquire))
        return 2.0f;
    return g_originalGetJitterScale(toneMapComponent);
}

bool QueueBridgeUpscale(uintptr_t param1, uintptr_t renderCtx, bool preTonemapHdr, uint8_t earlyFlag,
                        uint32_t pingPongIdx)
{
    DlssEvalCmdInput cmd {};
    FrameMeta meta {};
    if (!TryBuildDlssCommandSafe(param1, preTonemapHdr, pingPongIdx, cmd, meta))
        return false;

    g_upscalerActive.store(true, std::memory_order_release);
    bridge::mip_bias::Update(meta.renderWidth, meta.displayWidth);
    float dt = 0.0166667f;
    LARGE_INTEGER now {};
    if (g_secondsPerTick > 0.0 && QueryPerformanceCounter(&now))
    {
        if (g_lastFrameQpc.QuadPart != 0 && now.QuadPart > g_lastFrameQpc.QuadPart)
        {
            const double elapsed =
                static_cast<double>(now.QuadPart - g_lastFrameQpc.QuadPart) * g_secondsPerTick;
            dt = static_cast<float>(std::clamp(elapsed, 0.0001, 1.0));
        }
        g_lastFrameQpc = now;
    }
    meta.deltaTimeSeconds = dt;

    const uint32_t token = g_nextToken.fetch_add(1, std::memory_order_relaxed);
    meta.token = token;
    cmd.token = token;
    g_metaRing[token & (kRingSize - 1)] = meta;

    static std::atomic_flag loggedHook {};
    if (!loggedHook.test_and_set())
    {
        BRIDGE_LOG_INFO("Intercepted %s %s pass (early=%u, idx=%u): %ux%u -> %ux%u, queuing opcode 0x1d", GameTag(),
                        preTonemapHdr ? "PRE-TONEMAP LINEAR HDR DLSS" : "POST-TONEMAP FSR 1.0",
                        static_cast<unsigned>(earlyFlag), pingPongIdx, meta.renderWidth, meta.renderHeight,
                        meta.displayWidth, meta.displayHeight);
    }

    g_queueDlssCmd(renderCtx, 2, &cmd);
    return true;
}

void RestoreNativeMode(uintptr_t output)
{
#ifdef RE_BRIDGE_UNIVERSAL
    NativeMode mode {};
    {
        std::lock_guard lock(g_modeMutex);
        if (g_nativeMode.output == output && output != 0)
        {
            mode = g_nativeMode;
            g_nativeMode = {};
        }
    }
    if (mode.output) g_originalSetDlssMode(mode.output, mode.useDlss, mode.beforePost);
#else
    (void)output;
#endif
    ResetBridge();
}

void __fastcall Hook_SetDlssMode(uintptr_t renderOutput, uint8_t isUseDlss, uint8_t isBeforePost)
{
    if (CanUseBridge() && renderOutput != 0 &&
        *reinterpret_cast<const int32_t*>(renderOutput + 0x17f0) != 0)
    {
        // Enable Capcom's dormant pre-ToneMapping Linear HDR DLSS path:
        // allocates display-res HDR post buffers (param1+0x298), disables native TAA,
        // invokes ExecuteDlssPass before ToneMapping, and runs all Post-FX + HUD at display res.
#ifdef RE_BRIDGE_UNIVERSAL
        {
            std::lock_guard lock(g_modeMutex);
            g_nativeMode = { renderOutput, isUseDlss, isBeforePost };
        }
#endif
        g_originalSetDlssMode(renderOutput, 1, 1);
        return;
    }
#ifdef RE_BRIDGE_UNIVERSAL
    {
        std::lock_guard lock(g_modeMutex);
        if (g_nativeMode.output == renderOutput) g_nativeMode = {};
    }
#endif
    if (isUseDlss == 0 || !CanUseBridge()) ResetBridge();
    g_originalSetDlssMode(renderOutput, isUseDlss, isBeforePost);
}

void __fastcall Hook_ExecuteDlssPass(uintptr_t renderOutput, uintptr_t renderCtx)
{
    if (CanUseBridge() && g_queueDlssCmd != nullptr && renderOutput != 0 &&
        renderCtx != 0)
    {
        const bool beforePost = (*reinterpret_cast<const uint8_t*>(renderOutput + 0x469) != 0);
        if (QueueBridgeUpscale(renderOutput, renderCtx, beforePost, beforePost ? 1u : 0u, 0u))
            return;
    }
    RestoreNativeMode(renderOutput);
    g_originalExecuteDlssPass(renderOutput, renderCtx);
}

uint8_t __fastcall Hook_UpscalePass(uintptr_t param1, uintptr_t renderCtx, uint8_t earlyFlag, uint32_t pingPongIdx)
{
    // When pre-ToneMapping DLSS path is active (0x468=1, 0x469=1), the engine's post-tonemap
    // branch copies the display-res post-processed buffer to param1+0x140 — but hardcodes
    // slot 0 (0x298) instead of (pingPongIdx & 1). Temporarily route slot 0 to the active
    // pingPongIdx slot so Motion Blur OFF / Load screens never show raw Linear HDR.
    if (CanUseBridge() && param1 != 0 && *reinterpret_cast<const uint8_t*>(param1 + 0x468) != 0 &&
        *reinterpret_cast<const uint8_t*>(param1 + 0x469) != 0)
    {
        auto* slot0 = reinterpret_cast<void**>(param1 + 0x298);
        void* savedSlot0 = *slot0;
        if ((pingPongIdx & 1u) != 0)
        {
            void* slot1 = *reinterpret_cast<void* const*>(param1 + 0x2a0);
            if (slot1 != nullptr)
                *slot0 = slot1;
        }
        const uint8_t res = g_originalUpscalePass(param1, renderCtx, earlyFlag, pingPongIdx);
        *slot0 = savedSlot0;
        return res;
    }

    if (CanUseBridge() && g_queueDlssCmd != nullptr && renderCtx != 0)
    {
        if (QueueBridgeUpscale(param1, renderCtx, false, earlyFlag, pingPongIdx))
            return 1;
    }
    RestoreNativeMode(param1);
    return g_originalUpscalePass(param1, renderCtx, earlyFlag, pingPongIdx);
}

bool PatchVendorVtableSlot(uintptr_t imageBase, size_t imageSize, uintptr_t vtableRva, const char* vendorName)
{
    if (vtableRva == 0 || vtableRva + 0xe8 > imageSize)
        return false;

    auto** vtable = reinterpret_cast<void**>(imageBase + vtableRva);
    const auto slot0 = reinterpret_cast<uintptr_t>(vtable[0]);
    const auto slot28 = reinterpret_cast<uintptr_t>(vtable[28]);
    if (slot0 < imageBase || slot0 >= imageBase + imageSize || slot28 < imageBase || slot28 >= imageBase + imageSize)
        return false;

    DWORD oldProt = 0;
    if (VirtualProtect(&vtable[28], sizeof(void*), PAGE_READWRITE, &oldProt))
    {
#ifdef RE_BRIDGE_UNIVERSAL
        if (std::strcmp(vendorName, "AMD") == 0)
        {
            g_originalAmdVendor = reinterpret_cast<VendorExtDispatchFn>(vtable[28]);
            vtable[28] = reinterpret_cast<void*>(&Hook_AmdVendor);
        }
        else
        {
            g_originalIntelVendor = reinterpret_cast<VendorExtDispatchFn>(vtable[28]);
            vtable[28] = reinterpret_cast<void*>(&Hook_IntelVendor);
        }
#else
        vtable[28] = reinterpret_cast<void*>(&Hook_GenericVendorExtDispatch);
#endif
        VirtualProtect(&vtable[28], sizeof(void*), oldProt, &oldProt);
        BRIDGE_LOG_INFO("Patched %s VendorExtension vtable[28] at %p", vendorName, &vtable[28]);
        return true;
    }
    return false;
}
} // namespace

const GameProfile& GetRe2Profile()
{
    static constexpr GameProfile kRe2 {
        "RE2",
        L"re2",
        L"re2.exe",
        0x30cbd0u,
        0x5A49920u,
        0x5A20120u,
    };
    return kRe2;
}

const GameProfile& GetRe3Profile()
{
    static constexpr GameProfile kRe3 {
        "RE3",
        L"re3",
        L"re3.exe",
        0x30cbe0u,
        0x5E94D10u,
        0x5E94EC0u,
    };
    return kRe3;
}

const GameProfile& GetRe7Profile()
{
    static constexpr GameProfile kRe7 {
        "RE7",
        L"re7",
        L"re7.exe",
        0x30cbd0u,
        0x5D72B80u,
        0x5D72D30u,
    };
    return kRe7;
}

bool InstallEngineHooks(const GameProfile& profile)
{
    if (g_hooksActive.load(std::memory_order_acquire))
        return true;

    g_activeProfile = &profile;

    // 1. Upscaling pass (FSR 1.0 / Deinterlace / DLSS post-tonemap copy)
    constexpr std::array<int, 32> kUpscaleAob {
        0x40, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x57, 0x48, 0x8D, 0xAC, 0x24, 0x68, 0xFF,
        0xFF, 0xFF, 0x48, 0x81, 0xEC, 0x98, 0x01, 0x00, 0x00, 0x0F, 0x29, 0xBC, 0x24, 0x70, 0x01, 0x00,
    };

    // 2. Queue opcode 0x1d (DLSS Evaluate) onto RenderContext
    constexpr std::array<int, 32> kQueueDlssAob {
        0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x8B,
        0xF2, 0x49, 0x8B, 0xF8, 0xBA, 0x1D, 0x00, 0x00, 0x00, 0x48, 0x8B, 0xD9, 0x44, 0x8D, 0x42, 0x33,
    };

    // 3. NVIDIA VendorExtension::vtable[28] (offset 0xe0)
    constexpr std::array<int, 32> kNvVendorAob {
        0x48, 0x83, 0xEC, 0x28, 0x4D, 0x8B, 0xD0, 0x85, 0xD2, 0x74, 0x56, 0x83, 0xEA, 0x01, 0x74, 0x36,
        0x83, 0xEA, 0x01, 0x74, 0x1B, 0x83, 0xFA, 0x01, 0x75, 0x57, 0x41, 0x83, 0xF9, 0x40, 0x75, 0x51,
    };

    // 4. ToneMapping::TemporalAA pass
    constexpr std::array<int, 72> kTaaPassAob {
        0x40, 0x55, 0x53, 0x41, 0x55, 0x41, 0x56, 0x48, 0x8D, 0xAC, 0x24, 0x68, 0xFF, 0xFF, 0xFF, 0x48,
        0x81, 0xEC, 0x98, 0x01, 0x00, 0x00, 0x48, 0x8B, 0x05, -1,   -1,   -1,   -1,   0x48, 0x33, 0xC4,
        0x48, 0x89, 0x45, 0x00, 0xC7, 0x02, 0xFE, 0xFF, 0xFF, 0xFF, 0x48, 0x8B, 0xDA, 0xF2, 0x0F, 0x10,
        0x05, -1,   -1,   -1,   -1,   0x4D, 0x8B, 0xE8, 0xF2, 0x0F, 0x11, 0x42, 0x04, 0x4C, 0x8B, 0xF1,
        0x8B, 0x05, -1,   -1,   -1,   -1,   0x89, 0x42,
    };

    // 5. ToneMapping::getJitterScale
    constexpr std::array<int, 46> kGetJitterScaleAob {
        0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0x41, 0x30, 0x48, 0x8B, 0xD9, 0x80, 0xB8, 0x62,
        0x01, 0x00, 0x00, 0x00, 0x75, 0x49, 0x83, 0xB8, 0x1C, 0x02, 0x00, 0x00, 0x05, 0x74, 0x40, 0x48,
        0x8B, 0x05, -1,   -1,   -1,   -1,   0x48, 0x8B, 0x88, 0xC8, 0x4A, 0x00, 0x00, 0xE8,
    };

    // 6. RenderOutput::setDlssMode(renderOutput, isUseDlss, isBeforePost)
    constexpr std::array<int, 35> kSetDlssModeAob {
        0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0x81, 0x88, 0x00, 0x00,
        0x00, 0x48, 0x8B, 0xD9, 0x88, 0x91, 0x68, 0x04, 0x00, 0x00, 0x44, 0x88, 0x81, 0x69, 0x04, 0x00,
        0x00, 0x48, 0x8B,
    };

    // 7. RenderOutput::executeDlssPass (pre-ToneMapping Linear HDR)
    constexpr std::array<int, 34> kExecDlssPassAob {
        0x40, 0x53, 0x55, 0x57, 0x48, 0x81, 0xEC, 0x80, 0x00, 0x00, 0x00, 0x48, 0x83, 0xB9, 0x80, 0x17,
        0x00, 0x00, 0x00, 0x48, 0x8B, 0xEA, 0x48, 0x8B, 0xF9, 0x0F, 0x85, 0x9D, 0x00, 0x00, 0x00, 0x48,
        0x8B, 0x15,
    };

    // 8. DX12 BindComputePipeline (parameterized by per-game RenderDeviceDX12 ComputeRootSignature offset)
    const uint32_t devOff = profile.bindComputeDevOffset;
    const std::array<int, 58> kBindComputeAob {
        0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x48, 0x89, 0x7C, 0x24, 0x18, 0x41,
        0x56, 0x48, 0x83, 0xEC, 0x20, 0x49, 0x8B, 0xF1, 0x4D, 0x8B, 0xF0, 0x48, 0x8B, 0xFA, 0x48, 0x8B,
        0xD9, 0x4C, 0x39, 0x8A, 0xB0, 0x02, 0x00, 0x00, 0x74, 0x7E, 0x48, 0x8B, 0x81,
        static_cast<int>(devOff & 0xFFu),
        static_cast<int>((devOff >> 8) & 0xFFu),
        static_cast<int>((devOff >> 16) & 0xFFu),
        static_cast<int>((devOff >> 24) & 0xFFu),
        0x48, 0x39, 0x82, 0xC0, 0x02, 0x00, 0x00, 0x74, 0x22,
    };

    void* upscaleTarget = ScanExecSectionUnique(kUpscaleAob.data(), kUpscaleAob.size(), "UpscalePass");
    void* queueDlssTarget = ScanExecSectionUnique(kQueueDlssAob.data(), kQueueDlssAob.size(), "QueueDlssCmd");
    void* nvVendorTarget = ScanExecSectionUnique(kNvVendorAob.data(), kNvVendorAob.size(), "NvVendorExtDispatch");
    void* taaPassTarget = ScanExecSectionUnique(kTaaPassAob.data(), kTaaPassAob.size(), "TaaPass");
    void* jitterScaleTarget =
        ScanExecSectionUnique(kGetJitterScaleAob.data(), kGetJitterScaleAob.size(), "GetJitterScale");
    void* setDlssModeTarget =
        ScanExecSectionUnique(kSetDlssModeAob.data(), kSetDlssModeAob.size(), "SetDlssMode");
    void* execDlssPassTarget =
        ScanExecSectionUnique(kExecDlssPassAob.data(), kExecDlssPassAob.size(), "ExecDlssPass");
    void* bindComputeTarget =
        ScanExecSectionUnique(kBindComputeAob.data(), kBindComputeAob.size(), "BindComputePipeline");

#ifdef RE_BRIDGE_UNIVERSAL
    if (!nvVendorTarget || !taaPassTarget || !jitterScaleTarget || !setDlssModeTarget ||
        !execDlssPassTarget || !bindComputeTarget)
    {
        BRIDGE_LOG_ERROR("Required %s bridge hooks were not found; leaving native rendering enabled", GameTag());
        return false;
    }
#endif
    if (upscaleTarget == nullptr || queueDlssTarget == nullptr)
    {
        BRIDGE_LOG_ERROR("Failed to locate %s hooks (upscale=%p, queueDlss=%p)", GameTag(), upscaleTarget,
                         queueDlssTarget);
        return false;
    }

    LARGE_INTEGER freq {};
    if (QueryPerformanceFrequency(&freq) && freq.QuadPart > 0)
        g_secondsPerTick = 1.0 / static_cast<double>(freq.QuadPart);

    g_originalUpscalePass = reinterpret_cast<UpscalePassFn>(upscaleTarget);
    g_queueDlssCmd = reinterpret_cast<QueueDlssCmdFn>(queueDlssTarget);
    g_originalNvVendorDispatch = reinterpret_cast<VendorExtDispatchFn>(nvVendorTarget);
    g_originalTaaPass = reinterpret_cast<TaaPassFn>(taaPassTarget);
    g_originalGetJitterScale = reinterpret_cast<GetJitterScaleFn>(jitterScaleTarget);
    g_originalSetDlssMode = reinterpret_cast<SetDlssModeFn>(setDlssModeTarget);
    g_originalExecuteDlssPass = reinterpret_cast<ExecuteDlssPassFn>(execDlssPassTarget);
    g_originalBindComputePipeline = reinterpret_cast<BindComputePipelineFn>(bindComputeTarget);

    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    DetourAttach(reinterpret_cast<PVOID*>(&g_originalUpscalePass), Hook_UpscalePass);
    if (g_originalNvVendorDispatch != nullptr)
        DetourAttach(reinterpret_cast<PVOID*>(&g_originalNvVendorDispatch), Hook_NvVendorExtDispatch);
    if (g_originalTaaPass != nullptr)
        DetourAttach(reinterpret_cast<PVOID*>(&g_originalTaaPass), Hook_TaaPass);
    if (g_originalGetJitterScale != nullptr)
        DetourAttach(reinterpret_cast<PVOID*>(&g_originalGetJitterScale), Hook_GetJitterScale);
    if (g_originalSetDlssMode != nullptr && g_originalExecuteDlssPass != nullptr)
    {
        DetourAttach(reinterpret_cast<PVOID*>(&g_originalSetDlssMode), Hook_SetDlssMode);
        DetourAttach(reinterpret_cast<PVOID*>(&g_originalExecuteDlssPass), Hook_ExecuteDlssPass);
    }
    if (g_originalBindComputePipeline != nullptr)
        DetourAttach(reinterpret_cast<PVOID*>(&g_originalBindComputePipeline), Hook_BindComputePipeline);
    if (const auto err = DetourTransactionCommit(); err != NO_ERROR)
    {
        g_originalUpscalePass = nullptr;
        g_originalNvVendorDispatch = nullptr;
        g_originalTaaPass = nullptr;
        g_originalGetJitterScale = nullptr;
        g_originalSetDlssMode = nullptr;
        g_originalExecuteDlssPass = nullptr;
        g_originalBindComputePipeline = nullptr;
        BRIDGE_LOG_ERROR("DetourTransactionCommit failed for %s hooks: %ld", GameTag(), err);
        return false;
    }

    // Patch AMD and Intel VendorExtension vtable[28] (offset 0xe0) so non-NVIDIA GPUs work seamlessly.
    const auto imageBase = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(imageBase);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(imageBase + dos->e_lfanew);
    const size_t imageSize = nt->OptionalHeader.SizeOfImage;
#ifdef RE_BRIDGE_UNIVERSAL
    const bool amdReady = PatchVendorVtableSlot(imageBase, imageSize, profile.amdVtableRva, "AMD");
    const bool intelReady = PatchVendorVtableSlot(imageBase, imageSize, profile.intelVtableRva, "Intel");
    if (!amdReady || !intelReady)
    {
        BRIDGE_LOG_ERROR("Required %s vendor hooks could not be installed; leaving native rendering enabled", GameTag());
        return false;
    }
#else
    PatchVendorVtableSlot(imageBase, imageSize, profile.amdVtableRva, "AMD");
    PatchVendorVtableSlot(imageBase, imageSize, profile.intelVtableRva, "Intel");
#endif

    bridge::mip_bias::InstallD3D12DeviceHook();

    g_hooksActive.store(true, std::memory_order_release);
    BRIDGE_LOG_INFO("Installed %s hooks: UpscalePass=%p, QueueDlssCmd=%p, NvVendorDispatch=%p, TaaPass=%p, "
                    "JitterScale=%p, SetDlssMode=%p, ExecDlssPass=%p, BindCompute=%p",
                    GameTag(), upscaleTarget, queueDlssTarget, nvVendorTarget, taaPassTarget, jitterScaleTarget,
                    setDlssModeTarget, execDlssPassTarget, bindComputeTarget);
    return true;
}

bool IsEngineHookActive()
{
    return g_hooksActive.load(std::memory_order_acquire);
}
} // namespace bridge::re_dx12
