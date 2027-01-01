#pragma once
#include <string>
#include <string_view>

namespace bridge::router
{
enum class Game { None, Re2, Re3, Re4, Re7, Re8, Dmc5 };
constexpr wchar_t LowerAscii(wchar_t c) { return c >= L'A' && c <= L'Z' ? c + (L'a' - L'A') : c; }
constexpr bool EqualName(std::wstring_view a, std::wstring_view b)
{
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (LowerAscii(a[i]) != LowerAscii(b[i])) return false;
    return true;
}
constexpr Game Resolve(std::wstring_view path)
{
    if (path.empty()) return Game::None;
    const auto pos = path.find_last_of(L"\\/");
    const auto name = pos == path.npos ? path : path.substr(pos + 1);
    if (EqualName(name, L"re2.exe")) return Game::Re2;
    if (EqualName(name, L"re3.exe")) return Game::Re3;
    if (EqualName(name, L"re4.exe")) return Game::Re4;
    if (EqualName(name, L"re7.exe")) return Game::Re7;
    if (EqualName(name, L"re8.exe")) return Game::Re8;
    if (EqualName(name, L"DevilMayCry5.exe")) return Game::Dmc5;
    return Game::None;
}
inline std::wstring Sibling(std::wstring_view module)
{
    const bool driveAbsolute = module.size() >= 3 && LowerAscii(module[0]) >= L'a' &&
        LowerAscii(module[0]) <= L'z' && module[1] == L':' && (module[2] == L'\\' || module[2] == L'/');
    const bool unc = module.size() >= 3 && module[0] == L'\\' && module[1] == L'\\';
    if (!driveAbsolute && !unc) return {};
    const auto slash = module.find_last_of(L"\\/");
    if (slash == module.npos || slash + 1 == module.size()) return {};
    return std::wstring(module.substr(0, slash + 1)) + L"ffx_fsr2_api_x64.dll";
}
}
