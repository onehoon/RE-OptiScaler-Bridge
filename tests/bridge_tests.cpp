#include "ffx_fsr2_abi.h"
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
    if (argc > 1)
        TestShimDllExports(argv[1]);
    std::printf("ALL BRIDGE TESTS PASSED!\n");
    return 0;
}
