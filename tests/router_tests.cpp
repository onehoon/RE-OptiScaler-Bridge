#include "GameRouter.h"
#include <cstdio>
#include <cstdlib>
using namespace bridge::router;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "Failed at line %d\n", __LINE__); std::exit(1); } } while (false)
int main()
{
    static_assert(Resolve(L"re2.exe") == Game::Re2);
    CHECK(Resolve(L"C:\\Games\\RE3.EXE") == Game::Re3);
    CHECK(Resolve(L"re4.exe") == Game::Re4);
    CHECK(Resolve(L"Re7.ExE") == Game::Re7);
    CHECK(Resolve(L"re8.exe") == Game::Re8);
    CHECK(Resolve(L"DevilMayCry5.exe") == Game::Dmc5);
    CHECK(Resolve(L"") == Game::None);
    CHECK(Resolve(L"bhd4.exe") == Game::None);
    CHECK(Resolve(L"re9.exe") == Game::None);
    CHECK(Resolve(L"launcher.exe") == Game::None);
    CHECK(Resolve(L"re2.exe.bak") == Game::None);
    CHECK(Resolve(L"notre4.exe") == Game::None);
    CHECK(Resolve(L"C:\\re2.exe\\") == Game::None);
    CHECK(Sibling(L"C:\\Games\\OptiScaler\\plugins\\REUpscalerBridge.asi") ==
          L"C:\\Games\\OptiScaler\\plugins\\ffx_fsr2_api_x64.dll");
    CHECK(Sibling(L"REUpscalerBridge.asi").empty());
    CHECK(Sibling(L"plugins\\REUpscalerBridge.asi").empty());
    CHECK(Sibling(L"C:plugins\\REUpscalerBridge.asi").empty());
    CHECK(Sibling(L"\\\\server\\share\\REUpscalerBridge.asi") ==
          L"\\\\server\\share\\ffx_fsr2_api_x64.dll");
    return 0;
}
