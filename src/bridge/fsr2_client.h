#pragma once

#include "re4_engine.h"

#include <d3d12.h>

namespace bridge::fsr2
{
// Dispatches the captured RE4 frame to standard unmodified OptiScaler via
// `ffx_fsr2_api_x64.dll` (`ffxFsr2ContextCreate` / `ffxFsr2ContextDispatch`).
// Returns true iff OptiScaler intercepted and returned FFX_OK.
bool Dispatch(ID3D12Device* device, ID3D12GraphicsCommandList* commandList, const bridge::re4::NativeFrameSnapshot& snap);

// Prepare outside the loader lock, before redirecting native engine passes.
enum class PrepareResult { Ready, Retry, Conflict };
PrepareResult Prepare();
bool IsReady();
void Shutdown();
} // namespace bridge::fsr2
