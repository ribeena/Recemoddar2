// Host check for the free-form [HUD] parser: loads the recemoddar2.ini next to
// this exe and prints the rules it accepted, so an inline `; comment` that used
// to swallow a whole rule shows up as a missing line.
//
//   build: tests\build_hudini_test.bat
//   run:   copy the ini next to hudini_test.exe, then hudini_test.exe

#include "../src/config.cpp"

#include <cstdio>

int main() {
    rec2::LoadConfig(nullptr);
    const rec2::HudConfig& hud = rec2::Cfg().hud;
    std::printf("rules=%zu (midHooks=%d)\n", hud.rules.size(),
                hud.enableMidHooks ? 1 : 0);
    for (const rec2::HudRule& r : hud.rules) {
        std::wprintf(L"  %ls%ls -> %ls %g crop=%g,%g pillar=%d mode=0x%08x\n",
                     r.byRect ? L"rect " : L"path ",
                     r.byRect ? L"" : std::wstring(r.match.begin(),
                                                   r.match.end()).c_str(),
                     r.anchor.c_str(), r.offset, r.cropU, r.cropV,
                     r.maskPillars ? 1 : 0, r.modes);
    }
    return 0;
}
