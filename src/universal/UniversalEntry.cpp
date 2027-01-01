#include "GameRouter.h"
#include "d3d12_bridge.h"
#include "dmc5_engine.h"
#include "fsr2_client.h"
#include "log.h"
#include "re4_engine.h"
#include "re8_engine.h"
#include "re_dx12_engine.h"
#include <windows.h>
#include <string>

namespace
{
using bridge::router::Game;
bool HasConflict(const std::wstring& exePath)
{
    constexpr const wchar_t* names[] = { L"re2_fsr2_bridge.dll", L"re3_fsr2_bridge.dll",
        L"re4_fsr2_bridge.dll", L"re7_fsr2_bridge.dll", L"re8_fsr2_bridge.dll",
        L"dmc5_fsr2_bridge.dll", L"RE4DLSS.dll", L"RE4DLSS.asi" };
    for (const auto name : names)
    {
        if (GetModuleHandleW(name))
        {
            BRIDGE_LOG_WARN("Conflicting bridge or upscaler loaded: %ls", name);
            return true;
        }
        const auto slash = exePath.find_last_of(L"\\/");
        if (slash == exePath.npos) return true;
        const auto root = exePath.substr(0, slash + 1);
        for (const auto folder : { L"", L"reframework\\plugins\\", L"OptiScaler\\plugins\\" })
        {
            const auto candidate = root + folder + name;
            const DWORD attributes = GetFileAttributesW(candidate.c_str());
            if (attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY))
            {
                BRIDGE_LOG_WARN("Conflicting bridge or upscaler installed: %ls", candidate.c_str());
                return true;
            }
        }
    }
    return false;
}
DWORD WINAPI Initialize(LPVOID)
{
    wchar_t path[32768] {};
    const DWORD len = GetModuleFileNameW(nullptr, path, _countof(path));
    if (!len || len >= _countof(path)) return 0;
    const Game game = bridge::router::Resolve({path, len});
    if (game == Game::None) return 0;
    // Hooks remain installed for the lifetime of the process.
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                            reinterpret_cast<LPCWSTR>(&Initialize), &self)) return 0;
    const wchar_t* prefix = L"";
    switch (game)
    {
    case Game::Re2: prefix = L"re2"; break;
    case Game::Re3: prefix = L"re3"; break;
    case Game::Re4: prefix = L"re4"; break;
    case Game::Re7: prefix = L"re7"; break;
    case Game::Re8: prefix = L"re8"; break;
    case Game::Dmc5: prefix = L"dmc5"; break;
    default: return 0;
    }
    bridge::log::Init(prefix);
    BRIDGE_LOG_INFO("Selected universal bridge route: %ls", prefix);
    if (HasConflict({path, len})) return 0;
    bool installed = false;
    switch (game)
    {
    case Game::Re2: installed = bridge::re_dx12::InstallEngineHooks(bridge::re_dx12::GetRe2Profile()); break;
    case Game::Re3: installed = bridge::re_dx12::InstallEngineHooks(bridge::re_dx12::GetRe3Profile()); break;
    case Game::Re7: installed = bridge::re_dx12::InstallEngineHooks(bridge::re_dx12::GetRe7Profile()); break;
    case Game::Re4:
        BRIDGE_LOG_INFO("Arming RE4 device observation before engine scan");
        bridge::d3d12::InstallD3D12CreateDeviceHook();
        installed = bridge::re4::InstallEngineHook();
        break;
    case Game::Re8: installed = bridge::re8::InstallEngineHooks(); break;
    case Game::Dmc5: installed = bridge::dmc5::InstallEngineHooks(); break;
    default: break;
    }
    if (!installed)
    {
        BRIDGE_LOG_WARN("Engine hook installation failed; skipping shim preparation");
        return 0;
    }
    // Initialize runs on a new thread after the loader lock is released. Install
    // engine hooks first, then wait for OptiScaler to hook the sibling shim.
    if (game != Game::Re4)
    {
        wchar_t modulePath[32768] {};
        const DWORD moduleLen = GetModuleFileNameW(self, modulePath, _countof(modulePath));
        const auto shim = moduleLen && moduleLen < _countof(modulePath)
            ? bridge::router::Sibling({modulePath, moduleLen}) : std::wstring {};
        if (shim.empty() || GetFileAttributesW(shim.c_str()) == INVALID_FILE_ATTRIBUTES)
        {
            BRIDGE_LOG_WARN("Sibling FSR2 shim is missing; native rendering remains enabled");
            return 0;
        }
        for (;;)
        {
            const auto result = bridge::fsr2::Prepare();
            if (result != bridge::fsr2::PrepareResult::Retry) break;
            Sleep(5000);
        }
    }
    return 0;
}
volatile LONG started = 0;
}
extern "C" __declspec(dllexport) void InitializeASI()
{
    if (InterlockedCompareExchange(&started, 1, 0) != 0) return;
    HANDLE thread = CreateThread(nullptr, 0, Initialize, nullptr, 0, nullptr);
    if (thread) CloseHandle(thread);
}
BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls(module);
    // Do not call into graphics DLLs or wait under the loader lock.
    return TRUE;
}
