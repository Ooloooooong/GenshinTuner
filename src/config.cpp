#include "config.h"

#include <cstdlib>
#include <cwchar>

Config& Config::Get()
{
    static Config instance;
    return instance;
}

static bool ReadBool(const wchar_t* section, bool def)
{
    wchar_t buf[64] = {};
    GetPrivateProfileStringW(section, L"Value", L"", buf, 64, g_iniPath);
    if (buf[0] != L'\0')
        return wcscmp(buf, L"1") == 0 || _wcsicmp(buf, L"true") == 0;
    return def;
}

static int ReadInt(const wchar_t* section, int def)
{
    wchar_t buf[64] = {};
    GetPrivateProfileStringW(section, L"Value", L"", buf, 64, g_iniPath);
    if (buf[0] != L'\0')
        return _wtoi(buf);
    return def;
}

static float ReadFloat(const wchar_t* section, float def)
{
    wchar_t buf[64] = {};
    GetPrivateProfileStringW(section, L"Value", L"", buf, 64, g_iniPath);
    if (buf[0] != L'\0')
        return (float)_wtof(buf);
    return def;
}

void Config::Load()
{
    Config& c = Get();
    c.enabled            = ReadBool(L"Enabled", true);
    c.fixedDeltaTime     = ReadFloat(L"FixedDeltaTime", 0.001499f);
    c.groupSize          = ReadInt(L"GroupSize", 10);
    c.renderEveryNFrames = ReadInt(L"RenderEveryNFrames", 1);
    c.unlockFrameRate    = ReadBool(L"UnlockFrameRate", false);
    c.disableVSync       = ReadBool(L"DisableVSync", true);

    if (c.fixedDeltaTime <= 0.0f)  c.fixedDeltaTime = 0.001499f;
    if (c.groupSize <= 0)          c.groupSize = 1;
    if (c.renderEveryNFrames <= 0) c.renderEveryNFrames = 1;
}
