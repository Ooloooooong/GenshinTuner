#include "config.h"

#include <cstdlib>
#include <cwchar>

Config& Config::Get()
{
    static Config instance;
    return instance;
}

static std::wstring ReadString(const wchar_t* section, const wchar_t* def)
{
    wchar_t buf[512] = {};
    GetPrivateProfileStringW(section, L"Value", def, buf, 512, g_iniPath);
    return std::wstring(buf);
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
        return (int)wcstol(buf, nullptr, 0);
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

// "0x586E3BC, 0x5873570 0x5749238" -> {0x586E3BC, 0x5873570, 0x5749238}
static void ReadHexList(const wchar_t* section, std::vector<int>& out)
{
    out.clear();

    wchar_t buf[1024] = {};
    GetPrivateProfileStringW(section, L"Value", L"", buf, 1024, g_iniPath);
    if (buf[0] == L'\0')
        return;

    wchar_t* p = buf;
    while (*p)
    {
        while (*p && (*p == L' ' || *p == L'\t' || *p == L',' || *p == L';'))
            ++p;
        if (!*p)
            break;

        wchar_t* end = nullptr;
        unsigned long v = wcstoul(p, &end, 0);
        if (end == p)
            break;
        out.push_back((int)v);
        p = end;
    }
}

// "0x6E803D7:6, 0x6E803B0:8" -> {{0x6E803D7,6},{0x6E803B0,8}}
static void ReadPatchList(const wchar_t* section, std::vector<PatchEntry>& out)
{
    out.clear();

    wchar_t buf[1024] = {};
    GetPrivateProfileStringW(section, L"Value", L"", buf, 1024, g_iniPath);
    if (buf[0] == L'\0')
        return;

    wchar_t* p = buf;
    while (*p)
    {
        while (*p && (*p == L' ' || *p == L'\t' || *p == L',' || *p == L';'))
            ++p;
        if (!*p)
            break;

        wchar_t* end = nullptr;
        unsigned long rva = wcstoul(p, &end, 0);
        if (end == p)
            break;
        p = end;

        while (*p == L' ' || *p == L'\t')
            ++p;

        int len = 1;
        if (*p == L':')
        {
            ++p;
            wchar_t* e2 = nullptr;
            unsigned long l = wcstoul(p, &e2, 0);
            if (e2 != p)
            {
                len = (int)l;
                p = e2;
            }
        }

        std::vector<BYTE> bytes;
        if (*p == L':')
        {
            ++p;
            while (*p && *p != L',' && *p != L';')
            {
                int hi = -1, lo = -1;
                auto hexv = [](wchar_t ch) -> int {
                    if (ch >= L'0' && ch <= L'9') return ch - L'0';
                    if (ch >= L'a' && ch <= L'f') return ch - L'a' + 10;
                    if (ch >= L'A' && ch <= L'F') return ch - L'A' + 10;
                    return -1;
                };
                hi = hexv(*p);
                if (hi < 0) { ++p; continue; }
                ++p;
                if (*p) { lo = hexv(*p); if (lo >= 0) ++p; else lo = 0; }
                bytes.push_back((BYTE)((hi << 4) | lo));
                while (*p == L' ') ++p;
            }
        }

        if (rva > 0 && len > 0 && len <= 32)
            out.push_back({ (int)rva, len, bytes });
    }
}

void Config::Load()
{
    Config& c = Get();

    c.enabled            = ReadBool(L"Enabled", true);
    c.disableVSync       = ReadBool(L"DisableVSync", true);
    c.frameLimitFps      = ReadInt(L"FrameLimitFps", 0);
    c.renderEveryNFrames = ReadInt(L"RenderEveryNFrames", 1);
    c.skipDraws          = ReadBool(L"SkipDraws", false);
    c.showOverlay        = ReadBool(L"ShowOverlay", true);
    c.enableGroupPacing  = ReadBool(L"EnableGroupPacing", false);
    c.fixedDeltaTime     = ReadFloat(L"FixedDeltaTime", 0.001499f);
    c.groupSize          = ReadInt(L"GroupSize", 10);
    c.forceDeltaTime     = ReadBool(L"ForceDeltaTime", false);
    c.timeScale          = (double)ReadFloat(L"TimeScale", 1.0f);
    if (c.timeScale <= 0.0) c.timeScale = 1.0;
    if (c.timeScale > 8.0)  c.timeScale = 8.0;
    c.virtualFpsMul      = ReadInt(L"VirtualFpsMul", 1);
    if (c.virtualFpsMul < 1)  c.virtualFpsMul = 1;
    if (c.virtualFpsMul > 32) c.virtualFpsMul = 32;
    c.renderSkipEvery    = ReadInt(L"RenderSkipEvery", 0);
    if (c.renderSkipEvery < 0)  c.renderSkipEvery = 0;
    if (c.renderSkipEvery > 64) c.renderSkipEvery = 64;

    c.targetFpsRva = ReadInt(L"TargetFpsRva", 0);
    ReadHexList(L"TargetFpsOffsets", c.targetFpsOffsets);
    c.targetFpsValue = ReadInt(L"TargetFpsValue", 0);

    ReadHexList(L"DeltaTimeOffsets", c.deltaTimeOffsets);
    c.deltaTimeValue = ReadFloat(L"DeltaTimeValue", 0.0f);

    c.probeInterval     = ReadInt(L"ProbeInterval", 60);
    c.writeEveryFrame   = ReadBool(L"WriteEveryFrame", true);
    c.targetFpsThread   = ReadBool(L"TargetFpsThread", false);
    c.unlockFrameRate   = ReadBool(L"UnlockFrameRate", false);

    ReadPatchList(L"PatchOffsets", c.patches);

    c.dumpModule = ReadString(L"DumpModule", L"");
    c.dumpOnly   = ReadBool(L"DumpOnly", false);
    c.patchOnLoad = ReadBool(L"PatchOnLoad", false);
    c.autoXref    = ReadBool(L"AutoXref", false);
    c.hkPatchOn   = ReadInt(L"HotkeyPatchOn", 0x76);
    c.hkPatchOff  = ReadInt(L"HotkeyPatchOff", 0x77);
    c.hkDumpCode  = ReadInt(L"HotkeyDumpCode", 0x78);
    c.hkThrottle  = ReadInt(L"HotkeyThrottle", 0x75);
    c.hkFrameLimit = ReadInt(L"HotkeyFrameLimit", 0x76);
    c.hkSkipDraws  = ReadInt(L"HotkeySkipDraws", 0x74);

    ReadHexList(L"DumpCodeRvas", c.dumpCodeRvas);

    if (c.fixedDeltaTime <= 0.0f)  c.fixedDeltaTime = 0.001499f;
    if (c.groupSize <= 0)          c.groupSize = 1;
    if (c.renderEveryNFrames <= 0) c.renderEveryNFrames = 1;
    if (c.frameLimitFps < 0)       c.frameLimitFps = 0;
    if (c.probeInterval < 0)       c.probeInterval = 0;
    if (c.deltaTimeValue < 0.0f)   c.deltaTimeValue = 0.0f;
}






