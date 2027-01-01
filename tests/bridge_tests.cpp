#include "ffx_fsr2_abi.h"
#include "bridge_fallback.h"
#include "mip_bias.h"
#include "reframework_abi.h"

#include <windows.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <set>

#define CHECK(cond, msg)                                                                                               \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(cond))                                                                                                   \
        {                                                                                                              \
            std::fprintf(stderr, "[FAIL] %s (line %d)\n", (msg), __LINE__);                                            \
            std::exit(1);                                                                                              \
        }                                                                                                              \
    } while (false)

namespace
{
void TestFfxAbiLayout()
{
    using namespace ffx_abi;
    CHECK(sizeof(FfxResource) == 184, "FfxResource must be 184 bytes");
    CHECK(offsetof(FfxFsr2DispatchDescription, color) == 8, "color offset mismatch");
    CHECK(offsetof(FfxFsr2DispatchDescription, depth) == 8 + 1 * 184, "depth offset mismatch");
    CHECK(offsetof(FfxFsr2DispatchDescription, motionVectors) == 8 + 2 * 184, "motionVectors offset mismatch");
    CHECK(offsetof(FfxFsr2DispatchDescription, exposure) == 8 + 3 * 184, "exposure offset mismatch");
    CHECK(offsetof(FfxFsr2DispatchDescription, reactive) == 8 + 4 * 184, "reactive offset mismatch");
    CHECK(offsetof(FfxFsr2DispatchDescription, transparencyAndComposition) == 8 + 5 * 184, "T&C offset mismatch");
    CHECK(offsetof(FfxFsr2DispatchDescription, output) == 8 + 6 * 184, "output offset mismatch");
    CHECK(offsetof(FfxFsr2DispatchDescription, jitterOffset) == 8 + 7 * 184, "jitterOffset offset mismatch");
    CHECK(offsetof(FfxFsr2DispatchDescription, motionVectorScale) == 16 + 7 * 184, "mvScale offset mismatch");
    CHECK(offsetof(FfxFsr2DispatchDescription, renderSize) == 24 + 7 * 184, "renderSize offset mismatch");
    std::printf("[PASS] FfxFsr2 2.1.2 ABI layout matches standard OptiScaler\n");
}

void TestFallbackDecisions()
{
    for (int mask = 0; mask < 8; ++mask)
    {
        const bool gameDx12 = (mask & 1) != 0;
        const bool ready = (mask & 2) != 0;
        const bool failed = (mask & 4) != 0;
        CHECK(bridge::CanUseDmc5Bridge(gameDx12, ready, failed) == (mask == 3),
              "DMC5 must require game DX12 and a ready bridge without failure");
    }

    CHECK(std::fabs(bridge::MapDmc5ImageQualityRate(0.8f, 0.0f) - 1.0f / 1.5f) < 0.0001f,
          "DMC5 80% must map to Quality when enabled");
    CHECK(bridge::MapDmc5ImageQualityRate(1.0f, 0.0f) == 1.0f, "DMC5 100% must remain native");
    CHECK(bridge::MapDmc5ImageQualityRate(1.1f, 0.5f) == 1.1f, "Supersampling must remain unchanged");

    // Simulate successful replacements followed by a failed dispatch.
    for (bool dispatchSucceeded : { true, true, true, false })
    {
        int frameOutput = 1; // Native EASU ran this frame.
        if (dispatchSucceeded) frameOutput = 2;
        bridge::RunNativeUnlessReplaced(dispatchSucceeded, [&] {
            CHECK(frameOutput == 1, "Native RCAS requires this frame's EASU output");
            frameOutput = 3;
        });
        CHECK(frameOutput == (dispatchSucceeded ? 2 : 3), "RCAS fallback must follow dispatch result");
    }
    std::printf("[PASS] DMC5 gating and RE8 dispatch fallback decisions verified\n");
}

void TestShimHookDetection(bool (*isHooked)(), FARPROC create, FARPROC dispatch, FARPROC destroy)
{
    // Simulate partial detours without invoking the patched exports.
    FARPROC required[] = { create, dispatch, destroy };
    unsigned char saved[3] {};
    for (int i = 0; i < 3; ++i) saved[i] = *reinterpret_cast<unsigned char*>(required[i]);
    for (int i = 0; i < 3; ++i)
    {
        auto* code = reinterpret_cast<unsigned char*>(required[i]);
        DWORD protection = 0, ignored = 0;
        CHECK(VirtualProtect(code, 1, PAGE_EXECUTE_READWRITE, &protection), "Cannot simulate detour");
        *code = static_cast<unsigned char>(saved[i] ^ 1);
        FlushInstructionCache(GetCurrentProcess(), code, 1);
        CHECK(VirtualProtect(code, 1, protection, &ignored), "Cannot restore code protection");
        CHECK(isHooked() == (i == 2), "All three exports must be hooked");
    }
    for (int i = 0; i < 3; ++i)
    {
        auto* code = reinterpret_cast<unsigned char*>(required[i]);
        DWORD protection = 0, ignored = 0;
        CHECK(VirtualProtect(code, 1, PAGE_EXECUTE_READWRITE, &protection), "Cannot restore detour");
        *code = saved[i];
        FlushInstructionCache(GetCurrentProcess(), code, 1);
        CHECK(VirtualProtect(code, 1, protection, &ignored), "Cannot restore code protection");
    }
    CHECK(!isHooked(), "Restored exports must report unhooked");
}

void TestShimDllExports(const char* shimPath)
{
    HMODULE mod = LoadLibraryA(shimPath);
    CHECK(mod != nullptr, "Failed to load ffx_fsr2_api_x64.dll");

    const char* names[] = {
        "ffxFsr2ContextCreate",
        "ffxFsr2ContextDispatch",
        "ffxFsr2ContextDestroy",
        "ffxFsr2GetUpscaleRatioFromQualityMode",
        "ffxFsr2GetRenderResolutionFromQualityMode",
    };

    std::set<FARPROC> uniqueAddrs;
    for (const char* name : names)
    {
        FARPROC p = GetProcAddress(mod, name);
        CHECK(p != nullptr, "Missing FSR2 export");
        uniqueAddrs.insert(p);
    }
    CHECK(uniqueAddrs.size() == 5, "Exports were folded by ICF — Detours would fail!");
    auto isHooked = reinterpret_cast<bool (*)()>(GetProcAddress(mod, "REUpscalerBridgeIsHooked"));
    CHECK(isHooked != nullptr && !isHooked(), "Unhooked shim must report native fallback");
    TestShimHookDetection(isHooked, GetProcAddress(mod, names[0]), GetProcAddress(mod, names[1]),
                          GetProcAddress(mod, names[2]));

    using PFN_Create = ffx_abi::FfxErrorCode (*)(ffx_abi::FfxFsr2Context*, const ffx_abi::FfxFsr2ContextDescription*);
    using PFN_Dispatch = ffx_abi::FfxErrorCode (*)(ffx_abi::FfxFsr2Context*,
                                                   const ffx_abi::FfxFsr2DispatchDescription*);
    using PFN_Destroy = ffx_abi::FfxErrorCode (*)(ffx_abi::FfxFsr2Context*);
    using PFN_Ratio = float (*)(ffx_abi::FfxFsr2QualityMode);

    auto fnCreate = reinterpret_cast<PFN_Create>(GetProcAddress(mod, "ffxFsr2ContextCreate"));
    auto fnDispatch = reinterpret_cast<PFN_Dispatch>(GetProcAddress(mod, "ffxFsr2ContextDispatch"));
    auto fnDestroy = reinterpret_cast<PFN_Destroy>(GetProcAddress(mod, "ffxFsr2ContextDestroy"));
    auto fnRatio = reinterpret_cast<PFN_Ratio>(GetProcAddress(mod, "ffxFsr2GetUpscaleRatioFromQualityMode"));

    ffx_abi::FfxFsr2Context ctx {};
    ffx_abi::FfxFsr2ContextDescription cd {};
    cd.device = reinterpret_cast<void*>(0x1234);
    cd.displaySize = { 1920, 1080 };
    CHECK(fnCreate(&ctx, &cd) == ffx_abi::FFX_OK, "ffxFsr2ContextCreate should return FFX_OK");

    ffx_abi::FfxFsr2DispatchDescription dd {};
    dd.commandList = reinterpret_cast<void*>(0x5678);
    CHECK(fnDispatch(&ctx, &dd) == ffx_abi::FFX_ERROR_BACKEND_API_ERROR,
          "Unhooked stub dispatch must return sentinel error");

    CHECK(fnDestroy(&ctx) == ffx_abi::FFX_OK, "ffxFsr2ContextDestroy should return FFX_OK");
    CHECK(fnRatio(ffx_abi::FFX_FSR2_QUALITY_MODE_QUALITY) == 1.5f, "Quality ratio must be 1.5");

    FreeLibrary(mod);
    std::printf("[PASS] ffx_fsr2_api_x64.dll exports are unique, non-ICF, and behave as expected\n");
}
void TestMipBiasMathAndFilter()
{
    using namespace bridge::mip_bias;
    CHECK(ComputeMipLODBias(1920, 1920) == 0.0f, "Native resolution must have 0.0 bias");
    CHECK(ComputeMipLODBias(2560, 1920) == 0.0f, "Supersampling must have 0.0 bias");
    CHECK(ComputeMipLODBias(0, 1920) == 0.0f, "Zero renderWidth must have 0.0 bias");
    CHECK(std::fabs(ComputeMipLODBias(1280, 1920) - (-0.5849625f)) < 0.001f, "Quality 1280->1920 bias mismatch");
    CHECK(std::fabs(ComputeMipLODBias(960, 1920) - (-1.0f)) < 0.001f, "Performance 960->1920 bias mismatch");
    CHECK(std::fabs(ComputeMipLODBias(640, 1920) - (-1.5849625f)) < 0.001f, "UltraPerf 640->1920 bias mismatch");
    CHECK(std::fabs(CombineMipLODBias(0.0f, -0.585f) - (-0.585f)) < 0.001f, "Zero origBias should use desiredBias");
    CHECK(std::fabs(CombineMipLODBias(-0.5f, -0.585f) - (-0.585f)) < 0.001f,
          "Negative origBias must not double-apply with desiredBias");
    CHECK(std::fabs(CombineMipLODBias(-0.5f, 0.0f) - (-0.5f)) < 0.001f, "Reset must restore origBias");

    D3D12_SAMPLER_DESC aniso {};
    aniso.Filter = D3D12_FILTER_ANISOTROPIC;
    aniso.AddressU = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    aniso.AddressV = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    CHECK(IsSceneTextureSampler(aniso), "Anisotropic sampler must be tracked");

    D3D12_SAMPLER_DESC triWrap {};
    triWrap.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    triWrap.AddressU = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    triWrap.AddressV = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    CHECK(IsSceneTextureSampler(triWrap), "Trilinear WRAP sampler must be tracked");

    D3D12_SAMPLER_DESC triClamp {};
    triClamp.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    triClamp.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    triClamp.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    CHECK(!IsSceneTextureSampler(triClamp), "Trilinear CLAMP (3D LUT/post-process) must NOT be tracked");

    D3D12_SAMPLER_DESC biWrap {};
    biWrap.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    biWrap.AddressU = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    biWrap.AddressV = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    CHECK(!IsSceneTextureSampler(biWrap), "MIP_POINT sampler must NOT be tracked");

    std::printf("[PASS] Automatic MipLODBias formula and scene-sampler filter verified\n");
}
} // namespace

int main(int argc, char** argv)
{
    TestFfxAbiLayout();
    TestMipBiasMathAndFilter();
    TestFallbackDecisions();
    if (argc > 1)
        TestShimDllExports(argv[1]);
    std::printf("ALL BRIDGE TESTS PASSED!\n");
    return 0;
}
