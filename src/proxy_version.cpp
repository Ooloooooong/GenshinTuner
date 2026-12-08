// version.dll proxy: forwards every export to the real system version.dll.
// The game loads this DLL first because it sits next to the EXE.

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

#define PROXY(ret, name, params, args)                                     \
    extern "C" __declspec(dllexport) ret WINAPI name params                \
    {                                                                      \
        using Fn = ret(WINAPI*) params;                                    \
        static Fn fn = (Fn)GetProcAddress(GetRealVersion(), #name);        \
        return fn ? fn args : (ret)0;                                      \
    }

PROXY(BOOL,  GetFileVersionInfoA,        (LPCSTR a, DWORD b, DWORD c, LPVOID d), (a, b, c, d))
PROXY(BOOL,  GetFileVersionInfoW,        (LPCWSTR a, DWORD b, DWORD c, LPVOID d), (a, b, c, d))
PROXY(DWORD, GetFileVersionInfoSizeA,    (LPCSTR a, LPDWORD b), (a, b))
PROXY(DWORD, GetFileVersionInfoSizeW,    (LPCWSTR a, LPDWORD b), (a, b))
PROXY(BOOL,  GetFileVersionInfoExA,      (DWORD f, LPCSTR a, DWORD b, DWORD c, LPVOID d), (f, a, b, c, d))
PROXY(BOOL,  GetFileVersionInfoExW,      (DWORD f, LPCWSTR a, DWORD b, DWORD c, LPVOID d), (f, a, b, c, d))
PROXY(DWORD, GetFileVersionInfoSizeExA,  (DWORD f, LPCSTR a, LPDWORD b), (f, a, b))
PROXY(DWORD, GetFileVersionInfoSizeExW,  (DWORD f, LPCWSTR a, LPDWORD b), (f, a, b))
PROXY(BOOL,  VerQueryValueA,             (LPCVOID a, LPCSTR b, LPVOID* c, PUINT d), (a, b, c, d))
PROXY(BOOL,  VerQueryValueW,             (LPCVOID a, LPCWSTR b, LPVOID* c, PUINT d), (a, b, c, d))
PROXY(DWORD, VerFindFileA,               (DWORD a, LPCSTR b, LPCSTR c, LPCSTR d, LPSTR e, PUINT f, LPSTR g, PUINT h), (a, b, c, d, e, f, g, h))
PROXY(DWORD, VerFindFileW,               (DWORD a, LPCWSTR b, LPCWSTR c, LPCWSTR d, LPWSTR e, PUINT f, LPWSTR g, PUINT h), (a, b, c, d, e, f, g, h))
PROXY(DWORD, VerInstallFileA,            (DWORD a, LPCSTR b, LPCSTR c, LPCSTR d, LPCSTR e, LPSTR f, PUINT g), (a, b, c, d, e, f, g))
PROXY(DWORD, VerInstallFileW,            (DWORD a, LPCWSTR b, LPCWSTR c, LPCWSTR d, LPCWSTR e, LPWSTR f, PUINT g), (a, b, c, d, e, f, g))
PROXY(DWORD, VerLanguageNameA,           (DWORD a, LPSTR b, DWORD c), (a, b, c))
PROXY(DWORD, VerLanguageNameW,           (DWORD a, LPWSTR b, DWORD c), (a, b, c))

#undef PROXY
