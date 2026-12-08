#include <windows.h>
#include <string>
#include <wchar.h>

#include "config.h"
#include "log.h"
#include "hooks.h"

wchar_t g_iniPath[MAX_PATH] = {};

static HMODULE g_selfModule = nullptr;

static void BuildIniPath()
{
    wchar_t exePath[MAX_PATH] = {};
    GetModuleFileNameW(g_selfModule, exePath, MAX_PATH);
    wchar_t* slash = wcsrchr(exePath, L'\\');
    if (slash)
        slash[1] = L'\0';
    wcscpy_s(g_iniPath, exePath);
    wcscat_s(g_iniPath, L"config.ini");
    if (GetFileAttributesW(g_iniPath) == INVALID_FILE_ATTRIBUTES)
    {
        wcscpy_s(g_iniPath, exePath);
        wcscat_s(g_iniPath, L"GenshinTuner.ini");
    }
}

static DWORD WINAPI BootThread(LPVOID)
{
    BuildIniPath();
    Log::Init();
    Log::Info("GenshinTuner loaded, ini=%ls", g_iniPath);

    Config& c = Config::Get();
    c.Load();

    Log::Info("enabled=%d vsyncOff=%d frameLimit=%d renderEveryN=%d groupPacing=%d group=%d fixedDelta=%.6f",
              c.enabled, c.disableVSync, c.frameLimitFps, c.renderEveryNFrames,
              c.enableGroupPacing, c.groupSize, c.fixedDeltaTime);
    Log::Info("targetFps: %zu offsets, write=%d | deltaTime: %zu offsets, write=%.6f | probeEvery=%d",
              c.targetFpsOffsets.size(), c.targetFpsValue,
              c.deltaTimeOffsets.size(), c.deltaTimeValue, c.probeInterval);

    for (int off : c.targetFpsOffsets)
        Log::Info("  targetFps offset 0x%X", off);
    for (int off : c.deltaTimeOffsets)
        Log::Info("  deltaTime offset 0x%X", off);

    Hooks::Init();
    return 0;
}

BOOL WINAPI DllMain(HMODULE module, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        g_selfModule = module;
        DisableThreadLibraryCalls(module);
        HANDLE h = CreateThread(nullptr, 0, BootThread, nullptr, 0, nullptr);
        if (h) CloseHandle(h);
    }
    else if (reason == DLL_PROCESS_DETACH)
    {
        Log::Info("DLL_PROCESS_DETACH: process is exiting");
        Log::Close();
    }
    return TRUE;
}
