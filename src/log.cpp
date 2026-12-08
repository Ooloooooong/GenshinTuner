#include "log.h"

#include <windows.h>
#include <cstdarg>
#include <cstdio>
#include <string>
#include <wchar.h>

namespace {
    FILE* g_file = nullptr;
    CRITICAL_SECTION g_cs;
    bool g_csReady = false;

    std::wstring LogPath()
    {
        wchar_t path[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, path, MAX_PATH);
        wchar_t* slash = wcsrchr(path, L'\\');
        if (slash) slash[1] = L'\0';
        wcscat_s(path, L"GenshinTuner.log");
        return path;
    }
}

namespace Log {

void Init()
{
    InitializeCriticalSection(&g_cs);
    g_csReady = true;
    _wfopen_s(&g_file, LogPath().c_str(), L"a");
}

void Info(const char* fmt, ...)
{
    if (!g_file) return;
    EnterCriticalSection(&g_cs);

    SYSTEMTIME st;
    GetLocalTime(&st);
    fprintf(g_file, "[%02d:%02d:%02d.%03d] ",
            st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);

    va_list args;
    va_start(args, fmt);
    vfprintf(g_file, fmt, args);
    va_end(args);

    fputc('\n', g_file);
    fflush(g_file);
    LeaveCriticalSection(&g_cs);
}

void Close()
{
    if (g_file)
    {
        fclose(g_file);
        g_file = nullptr;
    }
    if (g_csReady)
    {
        DeleteCriticalSection(&g_cs);
        g_csReady = false;
    }
}

} // namespace Log

