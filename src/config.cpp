#include "config.h"

#include <cwchar>
#include <cwctype>

namespace rec2 {

static Config       g_cfg;
static std::wstring g_exeDir;
static std::wstring g_exePath;

static std::wstring ToLower(std::wstring s) {
    for (wchar_t& c : s) c = static_cast<wchar_t>(std::towlower(c));
    return s;
}

void LoadConfig(HMODULE self) {
    (void)self;

    wchar_t path[MAX_PATH] = {};
    if (!GetModuleFileNameW(nullptr, path, MAX_PATH)) {
        g_exeDir = L".";
        g_exePath = L"recettear.exe";
    } else {
        g_exePath = path;
        const size_t slash = g_exePath.find_last_of(L"\\/");
        g_exeDir = (slash == std::wstring::npos) ? L"." : g_exePath.substr(0, slash);
    }

    const std::wstring ini = g_exeDir + L"\\recemoddar2.ini";
    const wchar_t* iniPath = ini.c_str();

    auto readInt = [&](const wchar_t* section, const wchar_t* key, int fallback) {
        return static_cast<int>(GetPrivateProfileIntW(section, key, fallback, iniPath));
    };
    auto readString = [&](const wchar_t* section, const wchar_t* key,
                          const wchar_t* fallback) {
        wchar_t buf[MAX_PATH] = {};
        GetPrivateProfileStringW(section, key, fallback, buf, MAX_PATH, iniPath);
        return std::wstring(buf);
    };
    auto readFloat = [&](const wchar_t* section, const wchar_t* key, float fallback) {
        wchar_t buf[64] = {};
        GetPrivateProfileStringW(section, key, L"", buf, 64, iniPath);
        if (!buf[0]) return fallback;
        wchar_t* end = nullptr;
        const float v = std::wcstof(buf, &end);
        return (end && end != buf) ? v : fallback;
    };

    g_cfg.logLevel          = readInt(L"General", L"LogLevel", 1);
    g_cfg.logMaxMb          = readInt(L"General", L"MaxLogMB", 32);
    g_cfg.enableDeviceHooks = readInt(L"Proxy", L"EnableDeviceHooks", 1) != 0;

    std::wstring logFile = readString(L"General", L"LogFile", L"recemoddar2.log");
    // Relative names go beside the exe; absolute paths are honoured.
    if (logFile.find(L":") == std::wstring::npos &&
        logFile.find(L"\\\\") == std::wstring::npos &&
        logFile.find(L'/') == std::wstring::npos) {
        logFile = g_exeDir + L"\\" + logFile;
    }
    g_cfg.logFile = logFile;

    // [Display]
    DisplayConfig& d = g_cfg.display;
    d.mode = ToLower(readString(L"Display", L"Mode", L"game"));
    d.width  = readInt(L"Display", L"Width", 0);
    d.height = readInt(L"Display", L"Height", 0);
    d.aspect = ToLower(readString(L"Display", L"Aspect", L"game"));
    d.vsync  = readInt(L"Display", L"VSync", 1) != 0;
    d.fpsCap = readInt(L"Display", L"FPSCap", 0);
    d.captureFrame = readInt(L"Display", L"CaptureFrame", 0);
    d.menuBar = ToLower(readString(L"Display", L"MenuBar", L"alt"));
    d.testRecreateAt = readInt(L"Display", L"TestRecreateAt", 0);
    d.testResetAt = readInt(L"Display", L"TestResetAt", 0);

    std::wstring bars = readString(L"Display", L"BarsColor", L"000000");
    d.barsColor = static_cast<DWORD>(std::wcstoul(bars.c_str(), nullptr, 16)) & 0x00FFFFFFu;

    std::wstring capture = readString(L"Display", L"CaptureFile",
                                      L"recemoddar2_capture.bmp");
    if (capture.find(L":") == std::wstring::npos &&
        capture.find(L"\\\\") == std::wstring::npos &&
        capture.find(L'/') == std::wstring::npos) {
        capture = g_exeDir + L"\\" + capture;
    }
    d.captureFile = capture;

    // [Filtering]
    FilteringConfig& f = g_cfg.filtering;
    f.enable       = readInt(L"Filtering", L"Enable", 0) != 0;
    f.mode2d       = ToLower(readString(L"Filtering", L"Mode2D", L"linear"));
    f.mode3d       = ToLower(readString(L"Filtering", L"Mode3D", L"aniso"));
    f.modeSprites  = ToLower(readString(L"Filtering", L"ModeSprites", L"point"));
    f.modeItems    = ToLower(readString(L"Filtering", L"ModeItems", L"point"));
    f.modeMesh     = ToLower(readString(L"Filtering", L"ModeMesh", L""));
    f.maxAnisotropy = readInt(L"Filtering", L"MaxAnisotropy", 8);

    // [PostProcess]
    PostProcessConfig& pp = g_cfg.postProcess;
    pp.enable = readInt(L"PostProcess", L"Enable", 0) != 0;
    pp.effect = ToLower(readString(L"PostProcess", L"Effect", L"grayscale"));
    pp.strength = readFloat(L"PostProcess", L"Strength", 1.0f);
    if (pp.strength < 0.0f) pp.strength = 0.0f;
    if (pp.strength > 1.0f) pp.strength = 1.0f;

    // [Textures]
    TexturesConfig& t = g_cfg.textures;
    t.enable = readInt(L"Textures", L"Enable", 1) != 0;
    t.overrideDir = readString(L"Textures", L"OverrideDir", L"mods");
    t.maxSize = readInt(L"Textures", L"MaxSize", 4096);
    if (t.maxSize != 0 && t.maxSize < 64) t.maxSize = 64;

    // [Models]
    ModelsConfig& m = g_cfg.models;
    m.enable = readInt(L"Models", L"Enable", 0) != 0;
    m.overrideDir = readString(L"Models", L"OverrideDir", L"mods");
    m.missingSubsets = ToLower(readString(L"Models", L"MissingSubsets", L"skip"));
    m.indexMode = ToLower(readString(L"Models", L"IndexMode", L"primitive"));
    m.axis = ToLower(readString(L"Models", L"Axis", L"auto"));
    m.twoSided = readInt(L"Models", L"TwoSided", 0) != 0;
    m.useEmbeddedTextures = readInt(L"Models", L"UseEmbeddedTextures", 1) != 0;
    m.debug = readInt(L"Models", L"Debug", 0) != 0;
    m.toggleKey = ToLower(readString(L"Models", L"ToggleKey", L""));

    // [Sprites]
    SpritesConfig& s = g_cfg.sprites;
    s.enable = readInt(L"Sprites", L"Enable", 0) != 0;
    s.debug = readInt(L"Sprites", L"Debug", 0) != 0;
}

const Config& Cfg() { return g_cfg; }
const std::wstring& ExeDir() { return g_exeDir; }
const std::wstring& ExePath() { return g_exePath; }

} // namespace rec2
