// version.dll proxy: forwards every export to the real system version.dll.
// The SDK already declares these functions with dllimport linkage, so we
// define them under Proxy_* names and re-export the original names via the
// linker. This avoids C2375 "redefinition; different linkage".

#include <windows.h>
#include <string>

static HMODULE GetRealVersion()
{
    static HMODULE h = []() -> HMODULE {
        wchar_t sys[MAX_PATH] = {};
        GetSystemDirectoryW(sys, MAX_PATH);
        std::wstring p = std::wstring(sys) + L"\\version.dll";
        return LoadLibraryW(p.c_str());
    }();
    return h;
}

#define PROXY(orig, ret, name, params, args)                               \
    extern "C" ret WINAPI name params                                      \
    {                                                                      \
        using Fn = ret(WINAPI*) params;                                    \
        static Fn fn = (Fn)GetProcAddress(GetRealVersion(), orig);         \
        return fn ? fn args : (ret)0;                                      \
    }                                                                      \
    __pragma(comment(linker, "/export:" orig "=" #name))

PROXY("GetFileVersionInfoA",       BOOL,  Proxy_GetFileVersionInfoA,       (LPCSTR a, DWORD b, DWORD c, LPVOID d), (a, b, c, d))
PROXY("GetFileVersionInfoW",       BOOL,  Proxy_GetFileVersionInfoW,       (LPCWSTR a, DWORD b, DWORD c, LPVOID d), (a, b, c, d))
PROXY("GetFileVersionInfoSizeA",   DWORD, Proxy_GetFileVersionInfoSizeA,   (LPCSTR a, LPDWORD b), (a, b))
PROXY("GetFileVersionInfoSizeW",   DWORD, Proxy_GetFileVersionInfoSizeW,   (LPCWSTR a, LPDWORD b), (a, b))
PROXY("GetFileVersionInfoExA",     BOOL,  Proxy_GetFileVersionInfoExA,     (DWORD f, LPCSTR a, DWORD b, DWORD c, LPVOID d), (f, a, b, c, d))
PROXY("GetFileVersionInfoExW",     BOOL,  Proxy_GetFileVersionInfoExW,     (DWORD f, LPCWSTR a, DWORD b, DWORD c, LPVOID d), (f, a, b, c, d))
PROXY("GetFileVersionInfoSizeExA", DWORD, Proxy_GetFileVersionInfoSizeExA, (DWORD f, LPCSTR a, LPDWORD b), (f, a, b))
PROXY("GetFileVersionInfoSizeExW", DWORD, Proxy_GetFileVersionInfoSizeExW, (DWORD f, LPCWSTR a, LPDWORD b), (f, a, b))
PROXY("VerQueryValueA",            BOOL,  Proxy_VerQueryValueA,            (LPCVOID a, LPCSTR b, LPVOID* c, PUINT d), (a, b, c, d))
PROXY("VerQueryValueW",            BOOL,  Proxy_VerQueryValueW,            (LPCVOID a, LPCWSTR b, LPVOID* c, PUINT d), (a, b, c, d))
PROXY("VerFindFileA",              DWORD, Proxy_VerFindFileA,              (DWORD a, LPCSTR b, LPCSTR c, LPCSTR d, LPSTR e, PUINT f, LPSTR g, PUINT h), (a, b, c, d, e, f, g, h))
PROXY("VerFindFileW",              DWORD, Proxy_VerFindFileW,              (DWORD a, LPCWSTR b, LPCWSTR c, LPCWSTR d, LPWSTR e, PUINT f, LPWSTR g, PUINT h), (a, b, c, d, e, f, g, h))
PROXY("VerInstallFileA",           DWORD, Proxy_VerInstallFileA,           (DWORD a, LPCSTR b, LPCSTR c, LPCSTR d, LPCSTR e, LPSTR f, PUINT g), (a, b, c, d, e, f, g))
PROXY("VerInstallFileW",           DWORD, Proxy_VerInstallFileW,           (DWORD a, LPCWSTR b, LPCWSTR c, LPCWSTR d, LPCWSTR e, LPWSTR f, PUINT g), (a, b, c, d, e, f, g))
PROXY("VerLanguageNameA",          DWORD, Proxy_VerLanguageNameA,          (DWORD a, LPSTR b, DWORD c), (a, b, c))
PROXY("VerLanguageNameW",          DWORD, Proxy_VerLanguageNameW,          (DWORD a, LPWSTR b, DWORD c), (a, b, c))

#undef PROXY
