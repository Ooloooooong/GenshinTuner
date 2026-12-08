#include "hooks.h"
#include "config.h"
#include "log.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <MinHook.h>

#include <climits>
#include <cmath>
#include <cstring>
#include <vector>
#include <psapi.h>
#include <intrin.h>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "winmm.lib")

namespace {

// ---------------------------------------------------------------------------
//  time helpers
// ---------------------------------------------------------------------------
double NowSeconds()
{
    static LARGE_INTEGER freq = {};
    if (!freq.QuadPart)
        QueryPerformanceFrequency(&freq);
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return double(c.QuadPart) / double(freq.QuadPart);
}

// hybrid sleep: coarse Sleep() then a short spin, ~50us accuracy
void SleepUntil(double target)
{
    for (;;)
    {
        const double rem = target - NowSeconds();
        if (rem <= 0.0)
            return;
        if (rem > 0.0030)
            Sleep((DWORD)((rem - 0.0018) * 1000.0));
        else
            _mm_pause();
    }
}

// ---------------------------------------------------------------------------
//  safe memory access (RVA = offset inside the main module image)
// ---------------------------------------------------------------------------
BYTE* ModBase()
{
    static BYTE* b = (BYTE*)GetModuleHandleW(nullptr);
    return b;
}

static bool RegionAllows(void* addr, bool needWrite)
{
    MEMORY_BASIC_INFORMATION mbi = {};
    if (!VirtualQuery(addr, &mbi, sizeof(mbi)))
        return false;
    if (mbi.State != MEM_COMMIT)
        return false;
    if (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS))
        return false;

    if (needWrite)
        return (mbi.Protect & (PAGE_READWRITE | PAGE_WRITECOPY |
                               PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;

    return (mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
                           PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                           PAGE_EXECUTE_WRITECOPY)) != 0;
}

// ---------------------------------------------------------------------------
//  Present hook plumbing
// ---------------------------------------------------------------------------
using PresentFn = HRESULT(WINAPI*)(IDXGISwapChain*, UINT, UINT);

PresentFn g_origPresent = nullptr;

int    g_frameInGroup   = 0;
double g_groupStart     = 0.0;
int    g_presentCounter = 0;
unsigned long long g_presentTicks = 0;

static int g_overrideFps = INT_MIN;   // INT_MIN = use config

// ---------------------------------------------------------------------------
//  scanner (Ctrl+F8 / Ctrl+F9)
// ---------------------------------------------------------------------------
static std::vector<uintptr_t> g_int60, g_int30, g_float60, g_float30;
static bool g_have60 = false;

static void ScanWritable(int ivalue, float fvalue, bool isFloat,
                         std::vector<uintptr_t>& out)
{
    out.clear();

    HMODULE exe = GetModuleHandleW(nullptr);
    MODULEINFO mi = {};
    if (!GetModuleInformation(GetCurrentProcess(), exe, &mi, sizeof(mi)))
        return;

    BYTE* base = (BYTE*)mi.lpBaseOfDll;
    BYTE* end  = base + mi.SizeOfImage;

    for (BYTE* p = base; p < end; )
    {
        MEMORY_BASIC_INFORMATION mbi = {};
        if (!VirtualQuery(p, &mbi, sizeof(mbi)))
            break;

        if (mbi.State == MEM_COMMIT &&
            (mbi.Protect & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE)))
        {
            BYTE* s = (BYTE*)mbi.BaseAddress;
            BYTE* e = s + mbi.RegionSize;

            for (BYTE* q = s; q + 4 <= e; q += 4)
            {
                if (isFloat)
                {
                    float v = *(float*)q;
                    if (fabsf(v - fvalue) < 0.0006f)
                        out.push_back((uintptr_t)q);
                }
                else
                {
                    if (*(int*)q == ivalue)
                        out.push_back((uintptr_t)q);
                }
            }
        }

        p = (BYTE*)mbi.BaseAddress + mbi.RegionSize;
    }

    Log::Info("Scan %s %d/%.5f: %zu candidates",
              isFloat ? "float" : "int", ivalue, fvalue, out.size());
}

static void PrintMatches(const char* tag,
                         const std::vector<uintptr_t>& a,
                         const std::vector<uintptr_t>& b)
{
    HMODULE exe = GetModuleHandleW(nullptr);
    size_t n = 0;

    for (auto x : a)
    {
        for (auto y : b)
        {
            if (x == y)
            {
                Log::Info("%s match: %p offset=0x%llX", tag, (void*)x,
                          (unsigned long long)(x - (uintptr_t)exe));
                ++n;
                break;
            }
        }
    }

    Log::Info("%s matches: %zu", tag, n);
}

static void HandleScanHotkeys()
{
    if ((GetAsyncKeyState(VK_CONTROL) & 0x8000) &&
        (GetAsyncKeyState(VK_F8) & 1))
    {
        ScanWritable(60, 0.01667f, false, g_int60);
        ScanWritable(0, 0.01667f, true, g_float60);
        g_have60 = true;
        Log::Info("Ctrl+F8: captured 60fps state");
    }

    if ((GetAsyncKeyState(VK_CONTROL) & 0x8000) &&
        (GetAsyncKeyState(VK_F9) & 1) && g_have60)
    {
        ScanWritable(30, 0.03333f, false, g_int30);
        ScanWritable(0, 0.03333f, true, g_float30);
        PrintMatches("INT", g_int60, g_int30);
        PrintMatches("FLOAT", g_float60, g_float30);
        Log::Info("Ctrl+F9: intersection done");
    }
}

static void HandleLiveHotkeys()
{
    if ((GetAsyncKeyState(VK_CONTROL) & 0x8000) &&
        (GetAsyncKeyState(VK_F7) & 1))
    {
        if (g_overrideFps == INT_MIN)      g_overrideFps = -1;
        else if (g_overrideFps == -1)      g_overrideFps = 120;
        else if (g_overrideFps == 120)     g_overrideFps = 240;
        else if (g_overrideFps == 240)     g_overrideFps = 0;
        else                               g_overrideFps = INT_MIN;

        if (g_overrideFps == INT_MIN) Log::Info("Ctrl+F7: targetFps -> ini value");
        else                          Log::Info("Ctrl+F7: targetFps -> %d", g_overrideFps);
    }

    if ((GetAsyncKeyState(VK_CONTROL) & 0x8000) &&
        (GetAsyncKeyState(VK_F10) & 1))
    {
        Log::Info("Ctrl+F10: dump candidate values");
        Config& c = Config::Get();
        BYTE* base = ModBase();
        for (int off : c.targetFpsOffsets)
        {
            if (off <= 0 || !RegionAllows(base + off, false)) continue;
            Log::Info("  int   RVA 0x%X = %d", off, *(int*)(base + off));
        }
        for (int off : c.deltaTimeOffsets)
        {
            if (off <= 0 || !RegionAllows(base + off, false)) continue;
            Log::Info("  float RVA 0x%X = %.6f", off, *(float*)(base + off));
        }
    }
}

// ---------------------------------------------------------------------------
//  probe + lock
// ---------------------------------------------------------------------------
static void ProbeAndLock()
{
    Config& c = Config::Get();
    BYTE* base = ModBase();
    if (!base)
        return;

    ++g_presentTicks;

    const bool logNow = c.probeInterval > 0 &&
                        (g_presentTicks % (unsigned long long)c.probeInterval) == 0;

    const int wantFps = (g_overrideFps == INT_MIN) ? c.targetFpsValue : g_overrideFps;

    for (int off : c.targetFpsOffsets)
    {
        if (off <= 0) continue;
        BYTE* p = base + off;

        if (!RegionAllows(p, wantFps != 0))
            continue;

        if (logNow)
            Log::Info("probe int   RVA 0x%X = %d", off, *(int*)p);

        if (wantFps != 0 && *(int*)p != wantFps)
            *(int*)p = wantFps;
    }

    for (int off : c.deltaTimeOffsets)
    {
        if (off <= 0) continue;
        BYTE* p = base + off;

        if (!RegionAllows(p, c.deltaTimeValue > 0.0f))
            continue;

        if (logNow)
            Log::Info("probe float RVA 0x%X = %.6f", off, *(float*)p);

        if (c.deltaTimeValue > 0.0f && *(float*)p != c.deltaTimeValue)
            *(float*)p = c.deltaTimeValue;
    }
}

HRESULT WINAPI Hook_Present(IDXGISwapChain* sc, UINT sync, UINT flags)
{
    Config& c = Config::Get();

    HandleScanHotkeys();
    HandleLiveHotkeys();

    if (c.writeEveryFrame)
        ProbeAndLock();

    if (!g_origPresent)
        return E_FAIL;

    if (!c.enabled)
        return g_origPresent(sc, sync, flags);

    // ---- our own frame limiter -------------------------------------------
    static double nextFrame = 0.0;
    if (c.frameLimitFps > 0)
    {
        const double period = 1.0 / (double)c.frameLimitFps;
        const double now    = NowSeconds();

        if (nextFrame <= 0.0 || nextFrame < now - 0.25)
            nextFrame = now + period;

        SleepUntil(nextFrame);
        nextFrame += period;
    }

    // ---- fixed-step group pacing -----------------------------------------
    if (c.enableGroupPacing && c.groupSize > 1)
    {
        if (g_groupStart <= 0.0)
            g_groupStart = NowSeconds();

        ++g_frameInGroup;
        if (g_frameInGroup >= c.groupSize)
        {
            const double target = g_groupStart + double(c.fixedDeltaTime) * c.groupSize;
            SleepUntil(target);
            g_groupStart   = target;
            g_frameInGroup = 0;
        }
    }

    // ---- render throttle --------------------------------------------------
    bool doPresent = true;
    if (c.renderEveryNFrames > 1)
        doPresent = (++g_presentCounter % c.renderEveryNFrames) == 0;

    if (!doPresent)
        return S_OK;

    const UINT finalSync = c.disableVSync ? 0 : sync;
    return g_origPresent(sc, finalSync, flags);
}

// ---------------------------------------------------------------------------
//  D3D11 device / swapchain creation
// ---------------------------------------------------------------------------
using CreateDeviceAndSwapChainFn = HRESULT(WINAPI*)(
    IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT,
    const D3D_FEATURE_LEVEL*, UINT, UINT,
    const DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**,
    ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);

CreateDeviceAndSwapChainFn g_origCreateDeviceAndSwapChain = nullptr;

void HookSwapChain(IDXGISwapChain* sc)
{
    if (!sc || g_origPresent)
        return;

    void** vtbl        = *(void***)sc;
    void*  presentAddr = vtbl[8];   // IDXGISwapChain::Present

    if (MH_CreateHook(presentAddr, (void*)Hook_Present,
                      (void**)&g_origPresent) == MH_OK &&
        MH_EnableHook(presentAddr) == MH_OK) {
        Log::Info("Present inline-hooked at %p (orig=%p)", presentAddr, g_origPresent);
    } else {
        g_origPresent = nullptr;
        Log::Info("Present hook failed");
    }
}

static void HookPresentGlobally()
{
    if (g_origPresent)
        return;

    WNDCLASSEXW wc = { sizeof(wc) };
    wc.lpfnWndProc   = DefWindowProcW;
    wc.hInstance     = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"GenshinTunerTempWnd";
    RegisterClassExW(&wc);

    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW,
                                0, 0, 64, 64, nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd) {
        Log::Info("HookPresentGlobally: CreateWindow failed");
        return;
    }

    DXGI_SWAP_CHAIN_DESC sd = {};
    sd.BufferCount       = 1;
    sd.BufferDesc.Width  = 64;
    sd.BufferDesc.Height = 64;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage       = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow      = hwnd;
    sd.SampleDesc.Count  = 1;
    sd.Windowed          = TRUE;

    ID3D11Device*        dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    IDXGISwapChain*      sc  = nullptr;
    D3D_FEATURE_LEVEL    fl  = D3D_FEATURE_LEVEL_11_0;

    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
                                   nullptr, 0, D3D11_SDK_VERSION, &dev, &fl, &ctx);
    if (SUCCEEDED(hr) && dev) {
        IDXGIDevice*  dxgiDev = nullptr;
        IDXGIAdapter* adapter = nullptr;
        IDXGIFactory* factory = nullptr;
        if (SUCCEEDED(dev->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgiDev)) && dxgiDev &&
            SUCCEEDED(dxgiDev->GetAdapter(&adapter)) && adapter &&
            SUCCEEDED(adapter->GetParent(__uuidof(IDXGIFactory), (void**)&factory)) && factory) {
            factory->CreateSwapChain(dev, &sd, &sc);
        }
        if (factory) factory->Release();
        if (adapter) adapter->Release();
        if (dxgiDev) dxgiDev->Release();
    }

    if (sc) {
        void** vtbl        = *(void***)sc;
        void*  presentAddr = vtbl[8];
        if (!g_origPresent &&
            MH_CreateHook(presentAddr, (void*)Hook_Present, (void**)&g_origPresent) == MH_OK &&
            MH_EnableHook(presentAddr) == MH_OK)
            Log::Info("Present globally hooked at %p (orig=%p)", presentAddr, g_origPresent);
        else
            Log::Info("Present global hook failed");
        sc->Release();
    } else {
        Log::Info("HookPresentGlobally: swapchain creation failed 0x%08X", hr);
    }

    if (ctx) ctx->Release();
    if (dev) dev->Release();
    DestroyWindow(hwnd);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
}

HRESULT WINAPI Hook_CreateDeviceAndSwapChain(
    IDXGIAdapter* adapter, D3D_DRIVER_TYPE driverType, HMODULE software,
    UINT flags, const D3D_FEATURE_LEVEL* featureLevels, UINT featureLevelCount,
    UINT sdkVersion, const DXGI_SWAP_CHAIN_DESC* swapDesc,
    IDXGISwapChain** swapChain, ID3D11Device** device,
    D3D_FEATURE_LEVEL* featureLevel, ID3D11DeviceContext** context)
{
    HRESULT hr = g_origCreateDeviceAndSwapChain(
        adapter, driverType, software, flags, featureLevels, featureLevelCount,
        sdkVersion, swapDesc, swapChain, device, featureLevel, context);

    if (SUCCEEDED(hr) && swapChain && *swapChain)
        HookSwapChain(*swapChain);

    return hr;
}

// ---------------------------------------------------------------------------
//  IL2CPP (kept for builds that still export the API)
// ---------------------------------------------------------------------------
struct Il2CppMethodInfo {
    void*       methodPointer;
    void*       invoker_method;
    const char* name;
    void*       klass;
};

using il2cpp_domain_get_t                 = void*(*)();
using il2cpp_domain_assembly_open_t       = void*(*)(void*, const char*);
using il2cpp_assembly_get_image_t         = void*(*)(void*);
using il2cpp_class_from_name_t            = void*(*)(void*, const char*, const char*);
using il2cpp_class_get_method_from_name_t = void*(*)(void*, const char*, int);

float (*g_origGetDeltaTime)()          = nullptr;
void  (*g_origSetTargetFrameRate)(int) = nullptr;

float Hook_GetDeltaTime()
{
    Config& c = Config::Get();
    if (!c.enabled)
        return g_origGetDeltaTime ? g_origGetDeltaTime() : 0.016f;
    return c.fixedDeltaTime;
}

void Hook_SetTargetFrameRate(int)
{
    if (g_origSetTargetFrameRate)
        g_origSetTargetFrameRate(-1);   // -1 = unlimited
}

bool ReplaceMethod(void* methodInfo, void* newPtr, void** oldPtr)
{
    if (!methodInfo)
        return false;

    auto  mi  = (Il2CppMethodInfo*)methodInfo;
    DWORD old = 0;
    if (!VirtualProtect(&mi->methodPointer, sizeof(void*), PAGE_READWRITE, &old))
        return false;

    if (oldPtr)
        *oldPtr = mi->methodPointer;
    mi->methodPointer = newPtr;

    VirtualProtect(&mi->methodPointer, sizeof(void*), old, &old);
    return true;
}

HMODULE FindIl2CppModule()
{
    const wchar_t* names[] = {
        nullptr,
        L"GameAssembly.dll",
        L"UnityPlayer.dll",
        L"UserAssembly.dll",
    };
    for (const wchar_t* n : names) {
        HMODULE h = n ? GetModuleHandleW(n) : GetModuleHandleW(nullptr);
        if (h && GetProcAddress(h, "il2cpp_domain_get"))
            return h;
    }
    return nullptr;
}

void HookIl2Cpp()
{
    HMODULE mod = nullptr;
    for (int i = 0; i < 50 && !mod; ++i) {
        mod = FindIl2CppModule();
        if (!mod)
            Sleep(100);
    }
    if (!mod) {
        Log::Info("IL2CPP module not found (memory-lock path only)");
        return;
    }

    auto domain_get         = (il2cpp_domain_get_t)GetProcAddress(mod, "il2cpp_domain_get");
    auto assembly_open      = (il2cpp_domain_assembly_open_t)GetProcAddress(mod, "il2cpp_domain_assembly_open");
    auto assembly_get_image = (il2cpp_assembly_get_image_t)GetProcAddress(mod, "il2cpp_assembly_get_image");
    auto class_from_name    = (il2cpp_class_from_name_t)GetProcAddress(mod, "il2cpp_class_from_name");
    auto get_method         = (il2cpp_class_get_method_from_name_t)GetProcAddress(mod, "il2cpp_class_get_method_from_name");

    if (!domain_get || !assembly_open || !assembly_get_image || !class_from_name || !get_method) {
        Log::Info("IL2CPP exports missing");
        return;
    }

    void* domain  = domain_get();
    void* asmCore = assembly_open(domain, "UnityEngine.CoreModule");
    if (!asmCore)
        asmCore = assembly_open(domain, "UnityEngine");
    if (!asmCore) {
        Log::Info("UnityEngine assembly not found");
        return;
    }

    void* image = assembly_get_image(asmCore);
    if (!image) {
        Log::Info("UnityEngine image null");
        return;
    }

    void* timeClass = class_from_name(image, "UnityEngine", "Time");
    if (timeClass) {
        void* mi = get_method(timeClass, "get_deltaTime", 0);
        if (ReplaceMethod(mi, (void*)Hook_GetDeltaTime, (void**)&g_origGetDeltaTime))
            Log::Info("Time.get_deltaTime hooked (orig=%p)", g_origGetDeltaTime);
        else
            Log::Info("Time.get_deltaTime hook failed");
    }

    if (Config::Get().unlockFrameRate) {
        void* appClass = class_from_name(image, "UnityEngine", "Application");
        if (appClass) {
            void* mi = get_method(appClass, "set_targetFrameRate", 1);
            if (ReplaceMethod(mi, (void*)Hook_SetTargetFrameRate, (void**)&g_origSetTargetFrameRate))
                Log::Info("Application.set_targetFrameRate hooked (orig=%p)", g_origSetTargetFrameRate);
            else
                Log::Info("Application.set_targetFrameRate hook failed");
        }
    }
}

} // namespace

// ---------------------------------------------------------------------------
//  entry
// ---------------------------------------------------------------------------
void Hooks::Init()
{
    timeBeginPeriod(1);

    if (MH_Initialize() != MH_OK) {
        Log::Info("MinHook init failed");
        return;
    }

    HMODULE d3d11 = nullptr;
    for (int i = 0; i < 100 && !d3d11; ++i) {
        d3d11 = GetModuleHandleW(L"d3d11.dll");
        if (!d3d11)
            Sleep(100);
    }

    if (d3d11) {
        void* target = GetProcAddress(d3d11, "D3D11CreateDeviceAndSwapChain");
        if (target &&
            MH_CreateHook(target, (void*)Hook_CreateDeviceAndSwapChain,
                          (void**)&g_origCreateDeviceAndSwapChain) == MH_OK &&
            MH_EnableHook(target) == MH_OK) {
            Log::Info("D3D11CreateDeviceAndSwapChain hooked");
        } else {
            Log::Info("D3D11CreateDeviceAndSwapChain hook failed");
        }
    } else {
        Log::Info("d3d11.dll not loaded, swapchain hook unavailable");
    }

    HookPresentGlobally();
    HookIl2Cpp();
}
