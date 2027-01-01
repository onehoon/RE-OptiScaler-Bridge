#include "ffx_fsr2_abi.h"

#include <windows.h>
#include <cstring>

// Tiny FSR 2.1.2 C ABI shim DLL.
// Standard unmodified OptiScaler detects `ffx_fsr2_api_x64.dll` via LoadLibrary
// and automatically detours these 5 exports in `inputs/FSR2_Dx12.cpp`.
//
// Important implementation notes:
// 1. Each stub is marked `noinline` and touches a distinct volatile counter so
//    the machine code body is well over 16 bytes (safe for Detours 5-byte JMP
//    patching) and cannot be folded by ICF (also built with /OPT:NOICF).
// 2. `ffxFsr2ContextDispatch` returns FFX_ERROR_BACKEND_API_ERROR if NOT
//    intercepted by OptiScaler, allowing re4_fsr2_bridge.dll to detect whether
//    OptiScaler actually ran the upscaler vs. falling back to native FSR 2.

namespace
{
volatile long g_createCalls = 0;
volatile long g_dispatchCalls = 0;
volatile long g_destroyCalls = 0;
volatile long g_ratioCalls = 0;
volatile long g_resCalls = 0;
unsigned char g_originalCreate[8] {};
unsigned char g_originalDispatch[8] {};
unsigned char g_originalDestroy[8] {};
} // namespace

extern "C"
{
__declspec(dllexport) __declspec(noinline) ffx_abi::FfxErrorCode
ffxFsr2ContextCreate(ffx_abi::FfxFsr2Context* context, const ffx_abi::FfxFsr2ContextDescription* contextDescription)
{
    InterlockedIncrement(&g_createCalls);
    if (context == nullptr || contextDescription == nullptr || contextDescription->device == nullptr)
        return ffx_abi::FFX_ERROR_INVALID_ARGUMENT;

    context->data[0] = 0x46535232u; // 'FSR2'
    context->data[1] = contextDescription->flags;
    context->data[2] = contextDescription->displaySize.width;
    context->data[3] = contextDescription->displaySize.height;
    return ffx_abi::FFX_OK;
}

__declspec(dllexport) __declspec(noinline) ffx_abi::FfxErrorCode
ffxFsr2ContextDispatch(ffx_abi::FfxFsr2Context* context, const ffx_abi::FfxFsr2DispatchDescription* dispatchDescription)
{
    InterlockedIncrement(&g_dispatchCalls);
    if (context == nullptr || dispatchDescription == nullptr || dispatchDescription->commandList == nullptr)
        return ffx_abi::FFX_ERROR_INVALID_ARGUMENT;

    // Sentinel: if we reach here, OptiScaler did NOT replace this dispatch
    // (either OptiScaler is not installed or UseFsr2Inputs is disabled).
    return ffx_abi::FFX_ERROR_BACKEND_API_ERROR;
}

__declspec(dllexport) __declspec(noinline) ffx_abi::FfxErrorCode
ffxFsr2ContextDestroy(ffx_abi::FfxFsr2Context* context)
{
    InterlockedIncrement(&g_destroyCalls);
    if (context == nullptr)
        return ffx_abi::FFX_ERROR_INVALID_ARGUMENT;

    context->data[0] = 0;
    context->data[1] = 0;
    return ffx_abi::FFX_OK;
}

// OptiScaler detours the required exports after LoadLibrary returns.
__declspec(dllexport) bool REUpscalerBridgeIsHooked()
{
    return std::memcmp(g_originalCreate, reinterpret_cast<const void*>(&ffxFsr2ContextCreate), sizeof(g_originalCreate)) != 0 &&
        std::memcmp(g_originalDispatch, reinterpret_cast<const void*>(&ffxFsr2ContextDispatch), sizeof(g_originalDispatch)) != 0 &&
        std::memcmp(g_originalDestroy, reinterpret_cast<const void*>(&ffxFsr2ContextDestroy), sizeof(g_originalDestroy)) != 0;
}

__declspec(dllexport) __declspec(noinline) float
ffxFsr2GetUpscaleRatioFromQualityMode(ffx_abi::FfxFsr2QualityMode qualityMode)
{
    InterlockedIncrement(&g_ratioCalls);
    switch (qualityMode)
    {
    case ffx_abi::FFX_FSR2_QUALITY_MODE_QUALITY:
        return 1.5f;
    case ffx_abi::FFX_FSR2_QUALITY_MODE_BALANCED:
        return 1.7f;
    case ffx_abi::FFX_FSR2_QUALITY_MODE_PERFORMANCE:
        return 2.0f;
    case ffx_abi::FFX_FSR2_QUALITY_MODE_ULTRA_PERFORMANCE:
        return 3.0f;
    default:
        return 1.0f;
    }
}

__declspec(dllexport) __declspec(noinline) ffx_abi::FfxErrorCode
ffxFsr2GetRenderResolutionFromQualityMode(uint32_t* renderWidth, uint32_t* renderHeight, uint32_t displayWidth,
                                          uint32_t displayHeight, ffx_abi::FfxFsr2QualityMode qualityMode)
{
    InterlockedIncrement(&g_resCalls);
    if (renderWidth == nullptr || renderHeight == nullptr || displayWidth == 0 || displayHeight == 0)
        return ffx_abi::FFX_ERROR_INVALID_ARGUMENT;

    const float ratio = ffxFsr2GetUpscaleRatioFromQualityMode(qualityMode);
    *renderWidth = static_cast<uint32_t>(static_cast<float>(displayWidth) / ratio);
    *renderHeight = static_cast<uint32_t>(static_cast<float>(displayHeight) / ratio);
    return ffx_abi::FFX_OK;
}
} // extern "C"

BOOL WINAPI DllMain(HINSTANCE, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        std::memcpy(g_originalCreate, reinterpret_cast<const void*>(&ffxFsr2ContextCreate), sizeof(g_originalCreate));
        std::memcpy(g_originalDispatch, reinterpret_cast<const void*>(&ffxFsr2ContextDispatch), sizeof(g_originalDispatch));
        std::memcpy(g_originalDestroy, reinterpret_cast<const void*>(&ffxFsr2ContextDestroy), sizeof(g_originalDestroy));
    }
    return TRUE;
}
