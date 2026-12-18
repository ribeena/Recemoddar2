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

static std::wstring Trim(const std::wstring& s) {
    size_t begin = 0;
    size_t end = s.size();
    while (begin < end && std::iswspace(s[begin])) ++begin;
    while (end > begin && std::iswspace(s[end - 1])) --end;
    return s.substr(begin, end - begin);
}

// Comma/semicolon/space separated list, lower-cased and trimmed.
static std::vector<std::wstring> SplitList(const std::wstring& text) {
    std::vector<std::wstring> out;
    std::wstring item;
    for (wchar_t c : text + L" ") {
        if (c == L',' || c == L';' || c == L' ' || c == L'\t' ||
            c == L'\r' || c == L'\n') {
            if (!item.empty()) {
                out.push_back(ToLower(item));
                item.clear();
            }
        } else {
            item.push_back(c);
        }
    }
    return out;
}

static std::string Narrow(const std::wstring& s) {
    if (s.empty()) return std::string();
    const int n = WideCharToMultiByte(CP_ACP, 0, s.c_str(), -1, nullptr, 0,
                                      nullptr, nullptr);
    if (n <= 1) return std::string();
    std::string out(static_cast<size_t>(n - 1), '\0');
    WideCharToMultiByte(CP_ACP, 0, s.c_str(), -1, &out[0], n, nullptr, nullptr);
    return out;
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
    {
        // CaptureFrame accepts a comma-separated list, so one replay run can
        // grab several screens (menu slides, event bars, dungeon) at once.
        std::wstring list = readString(L"Display", L"CaptureFrame", L"");
        d.captureFrames.clear();
        size_t pos = 0;
        while (pos <= list.size()) {
            const size_t comma = list.find(L',', pos);
            const size_t end = (comma == std::wstring::npos) ? list.size() : comma;
            const int frame = _wtoi(list.substr(pos, end - pos).c_str());
            if (frame > 0) d.captureFrames.push_back(frame);
            if (comma == std::wstring::npos) break;
            pos = comma + 1;
        }
        if (!d.captureFrames.empty()) d.captureFrame = d.captureFrames.front();
    }
    d.menuBar = ToLower(readString(L"Display", L"MenuBar", L"alt"));
    d.testRecreateAt = readInt(L"Display", L"TestRecreateAt", 0);
    d.testResetAt = readInt(L"Display", L"TestResetAt", 0);
    d.testModeAt = readInt(L"Display", L"TestModeAt", 0);
    d.testMode = readInt(L"Display", L"TestMode", -1);
    d.testPage = readInt(L"Display", L"TestPage", 0);
    d.testModeFrom = readInt(L"Display", L"TestModeFrom", -1);
    d.testModeHold = readInt(L"Display", L"TestModeHold", 60);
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

    std::wstring trigger = readString(L"Display", L"CaptureTrigger", L"");
    if (!trigger.empty() && trigger.find(L":") == std::wstring::npos &&
        trigger.find(L"\\\\") == std::wstring::npos &&
        trigger.find(L'/') == std::wstring::npos) {
        trigger = g_exeDir + L"\\" + trigger;
    }
    d.captureTrigger = trigger;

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
    m.skipMaterials = SplitList(readString(L"Models", L"SkipMaterials", L""));
    m.animateMaterials = SplitList(readString(L"Models", L"AnimateMaterials", L""));
    m.animateSequence = ToLower(Trim(readString(L"Models", L"AnimateSequence", L"")));
    m.animateFps = readInt(L"Models", L"AnimateFPS", 20);
    if (m.animateFps < 1) m.animateFps = 1;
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

    // [Widescreen] + [HUD]. The HUD section is free-form: every key is either
    // an asset-path substring or a `@x0,y0,x1,y1` design-space rect, and every
    // value an anchor (left/right/centre or a design-unit offset). File order
    // is preserved, first match wins.
    HudConfig& hud = g_cfg.hud;
    hud.logLayout = readInt(L"Widescreen", L"LogLayout", 0);
    hud.logFrom = readInt(L"Widescreen", L"LogFrom", 0);
    hud.enableMidHooks = readInt(L"Widescreen", L"EnableMidHooks", 0) != 0;

    std::vector<wchar_t> section(32768, L'\0');
    const DWORD sectionLen = GetPrivateProfileSectionW(
        L"HUD", section.data(), static_cast<DWORD>(section.size()), iniPath);
    for (const wchar_t* entry = section.data();
         sectionLen > 0 && entry && *entry; entry += std::wcslen(entry) + 1) {
        const wchar_t* equals = std::wcschr(entry, L'=');
        if (!equals) continue;
        // The profile API returns the line verbatim: an inline `; comment` after
        // an anchor (`worldmap_ = expand ; town map`) would otherwise become
        // part of the value, fail to match, and drop the whole rule. Strip it
        // before looking at the key or the value.
        std::wstring line(entry);
        if (const size_t semi = line.find(L';'); semi != std::wstring::npos) {
            line.erase(semi);
        }
        const size_t split = line.find(L'=');
        if (split == std::wstring::npos) continue;
        std::wstring key = Trim(line.substr(0, split));
        std::wstring value = ToLower(Trim(line.substr(split + 1)));
        if (key.empty() || value.empty()) continue;

        HudRule rule;

        // Optional mode scope: `... mode 6` or `... mode 2,7,9` restricts the
        // rule to those screens, so a shop rule can't move the pause cluster
        // that happens to share its rect. A malformed list drops the line
        // rather than silently applying everywhere.
        const size_t modeAt = value.find(L" mode ");
        if (modeAt != std::wstring::npos) {
            unsigned mask = 0;
            const std::wstring list = value.substr(modeAt + 6);
            const wchar_t* p = list.c_str();
            bool ok = false;
            while (*p) {
                wchar_t* end = nullptr;
                const long mode = std::wcstol(p, &end, 10);
                if (end == p || mode < 0 || mode > 31) { ok = false; break; }
                mask |= 1u << mode;
                ok = true;
                p = end;
                if (*p == L',') {
                    ++p;
                } else if (*p) {
                    ok = false;
                    break;
                }
            }
            if (!ok) continue;
            rule.modes = mask;
            value.erase(modeAt);
            value = Trim(value);
        }

        if (!key.empty() && key[0] == L'@') {
            const wchar_t* p = key.c_str() + 1;
            float values[4] = {};
            bool ok = true;
            for (int i = 0; i < 4; ++i) {
                wchar_t* end = nullptr;
                values[i] = std::wcstof(p, &end);
                if (!end || end == p) { ok = false; break; }
                if (i < 3 && *end != L',') { ok = false; break; }
                p = end + (i < 3 ? 1 : 0);
            }
            if (!ok) continue;
            rule.byRect = true;
            rule.x0 = values[0];
            rule.y0 = values[1];
            rule.x1 = values[2];
            rule.y1 = values[3];
            // Optional width floor: `@0,0,640,40 w600 = fill` only matches
            // batches at least 600 design units wide (the letterbox bar, not a
            // small sprite sitting in the same strip). Not `>=`, because the
            // ini syntax splits key=value at the first '='.
            const wchar_t* width = std::wcsstr(p, L" w");
            if (width) {
                wchar_t* end = nullptr;
                const float minW = std::wcstof(width + 2, &end);
                if (end && end != width + 2 && minW > 0.0f) rule.minW = minW;
            }
            // Optional asset filter: `@0,0,390,480 path pause_endless = left 0`
            // narrows a rect to one sheet (or a comma list of sheets), so a
            // rule for one element of a shared layout cannot catch another
            // screen's window that happens to sit in the same band.
            const wchar_t* pathAt = std::wcsstr(p, L" path ");
            if (pathAt) {
                std::wstring list = ToLower(std::wstring(pathAt + 6));
                size_t from = 0;
                while (from <= list.size()) {
                    const size_t comma = list.find(L',', from);
                    std::wstring sub = Trim(list.substr(
                        from, comma == std::wstring::npos ? std::wstring::npos
                                                          : comma - from));
                    for (wchar_t& c : sub) {
                        if (c == L'\\') c = L'/';
                    }
                    if (!sub.empty()) rule.pathFilters.push_back(Narrow(sub));
                    if (comma == std::wstring::npos) break;
                    from = comma + 1;
                }
            }
        } else {
            std::wstring match = ToLower(key);
            for (wchar_t& c : match) {
                if (c == L'\\') c = L'/';
            }
            // Optional width floor on a path key: `bmp/foo.tga w600 = wide`.
            const size_t widthAt = match.find(L" w");
            if (widthAt != std::wstring::npos) {
                wchar_t* end = nullptr;
                const float minW =
                    std::wcstof(match.c_str() + widthAt + 2, &end);
                if (end && end != match.c_str() + widthAt + 2 && minW > 0.0f) {
                    rule.minW = minW;
                    match.erase(widthAt);
                }
            }
            rule.match = Narrow(match);
        }

        if (value == L"left" || value == L"right" || value == L"centre" ||
            value == L"center" || value == L"fill" || value == L"bars" ||
            value == L"expand") {
            rule.anchor = (value == L"center") ? L"centre" : value;
        } else if (value.compare(0, 5, L"left ") == 0 ||
                   value.compare(0, 6, L"right ") == 0) {
            // `left 12` / `right 12`: the same anchor with a design-unit inset
            // from the frame edge (the clock sits flush at 0 otherwise).
            const bool isLeft = value[0] == L'l';
            wchar_t* end = nullptr;
            const wchar_t* from = value.c_str() + (isLeft ? 5 : 6);
            const float inset = std::wcstof(from, &end);
            if (!end || end == from) continue;
            rule.anchor = isLeft ? L"left" : L"right";
            rule.offset = inset;
        } else if (value.compare(0, 6, L"expand") == 0 &&
                   (value.size() == 6 || value[6] == L' ' ||
                    value.compare(0, 13, L"expand-pillar") == 0)) {
            // `expand [0.625[,0.95]]` shows this batch at the screen's height
            // with the art's own width and leaves the rest of the frame as it
            // is; `expand-pillar` is the same but paints BarsColor in the
            // uncovered sides. The optional u[,v] crop names the fraction of
            // the sheet that is artwork, as the guild map is on a 1024x512
            // atlas. Sample exactly that region, so the map shows whole and
            // centred whether the mod ships the retail sheet or a 2x copy.
            std::wstring args;
            if (value.compare(0, 13, L"expand-pillar") == 0) {
                rule.maskPillars = true;
                args = Trim(value.substr(13));
            } else {
                args = Trim(value.substr(6));
            }
            if (!args.empty()) {
                const wchar_t* from = args.c_str();
                wchar_t* end = nullptr;
                const float u = std::wcstof(from, &end);
                if (!end || end == from || u <= 0.0f || u > 1.0f) continue;
                float v = 1.0f;
                if (*end == L',') {
                    const wchar_t* fromV = end + 1;
                    wchar_t* endV = nullptr;
                    v = std::wcstof(fromV, &endV);
                    if (!endV || endV == fromV || v <= 0.0f || v > 1.0f) continue;
                }
                rule.cropU = u;
                rule.cropV = v;
            }
            rule.anchor = L"expand";
        } else if (value.compare(0, 7, L"spread ") == 0 ||
                   value.compare(0, 6, L"widen ") == 0) {
            // `spread 1.2`: push the batch away from the screen centre by 20%
            // of its distance (market characters/windows), keeping its size.
            // `widen 750`: rescale the batch to 750 design units, centred.
            const bool isSpread = value[0] == L's';
            wchar_t* end = nullptr;
            const wchar_t* from = value.c_str() + (isSpread ? 7 : 6);
            const float n = std::wcstof(from, &end);
            if (!end || end == from || n <= 0.0f) continue;
            rule.anchor = isSpread ? L"spread" : L"widen";
            rule.offset = n;
        } else {
            wchar_t* end = nullptr;
            const float offset = std::wcstof(value.c_str(), &end);
            if (!end || end == value.c_str()) continue;
            rule.anchor = L"offset";
            rule.offset = offset;
        }
        hud.rules.push_back(rule);
    }
}

const Config& Cfg() { return g_cfg; }
const std::wstring& ExeDir() { return g_exeDir; }
const std::wstring& ExePath() { return g_exePath; }

} // namespace rec2
