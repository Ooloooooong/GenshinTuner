#include "config.h"

#include <cstdlib>
#include <cwchar>

Config& Config::Get()
{
    static Config instance;
    return instance;
}

static float ReadFloat(const wchar_t* section, const wchar_t* key, float def)
{
    wchar_t buf[64] = {};
    GetPrivateProfileStringW(section, key, L"", buf, 64, g_iniPath);
    if (buf[0] == L'\0')
        return def;
    return (float)_wtof(buf);
}

void Config::Load()
{
    Config& c = Get();
    c.enabled             = GetPrivateProfileIntW(L"General", L"Enabled", 1, g_iniPath) != 0;
    c.fixedDeltaTime      = ReadFloat(L"Timing", L"FixedDeltaTime", 0.001499f);
    c.groupSize           = GetPrivateProfileIntW(L"Timing", L"GroupSize", 10, g_iniPath);
    c.renderEveryNFrames  = GetPrivateProfileIntW(L"Render", L"RenderEveryNFrames", 10, g_iniPath);
    c.unlockFrameRate     = GetPrivateProfileIntW(L"Render", L"UnlockFrameRate", 1, g_iniPath) != 0;
    c.disableVSync        = GetPrivateProfileIntW(L"Render", L"DisableVSync", 1, g_iniPath) != 0;

    if (c.fixedDeltaTime <= 0.0f)      c.fixedDeltaTime = 0.001499f;
    if (c.groupSize <= 0)              c.groupSize = 1;
    if (c.renderEveryNFrames <= 0)     c.renderEveryNFrames = 1;
}
