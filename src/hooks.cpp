#include "hooks.h"
#include "config.h"
#include "log.h"

#include <windows.h>
#include <tlhelp32.h>
#include <d3d11.h>
#include <dxgi.h>
#include <dxgi1_2.h>
#include <MinHook.h>

#include <climits>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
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
    // Deliberately not QPC: QueryPerformanceCounter is hooked below to scale
    // the game's clock, and our own pacing/meters must stay on real time.
    static ULONGLONG start = 0;
    if (!start)
    {
        start = GetTickCount64();
        if (!start)
            start = 1;
    }
    return double(GetTickCount64() - start) / 1000.0;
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
using PresentFn  = HRESULT(WINAPI*)(IDXGISwapChain*, UINT, UINT);
using Present1Fn = HRESULT(WINAPI*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);

PresentFn  g_origPresent  = nullptr;
Present1Fn g_origPresent1 = nullptr;

// ---------------------------------------------------------------------------
//  time source scaling
//  The video's "1666 fps / 2x flow" is not a frame-rate change, it is a clock
//  change. Hook QueryPerformanceCounter and multiply the returned counter.
//  Our own pacing uses GetTickCount64, so it stays on real time.
// ---------------------------------------------------------------------------
using QPCFn = BOOL(WINAPI*)(LARGE_INTEGER*);
static QPCFn g_origQPC = nullptr;
static volatile double g_timeScale = 1.0;
static volatile int g_vfpsMul = 1;   // fake Present repeats per frame

// Engine scene-render entry, found from the DrawIndexed stack. On skipped
// frames we overwrite its first byte with RET so the whole scene build is
// bypassed instead of only the D3D submission.
static void* g_renderFn = nullptr;
static bool  g_renderSkipped = false;
static BYTE  g_renderOrigByte = 0;

static void UpdateRenderSkip(bool skip)
{
    if (!g_renderFn || skip == g_renderSkipped)
        return;

    BYTE* p = (BYTE*)g_renderFn;
    DWORD old = 0;
    if (!VirtualProtect(p, 1, PAGE_EXECUTE_READWRITE, &old))
        return;

    if (skip)
    {
        g_renderOrigByte = *p;
        *p = 0xC3;            // ret
    }
    else
    {
        *p = g_renderOrigByte;
    }

    VirtualProtect(p, 1, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, 1);
    g_renderSkipped = skip;
    Log::Info("render skip -> %d (entry %p)", skip ? 1 : 0, (void*)p);
}

BOOL WINAPI Hook_QPC(LARGE_INTEGER* li)
{
    if (!g_origQPC)
        return FALSE;
    const BOOL ok = g_origQPC(li);
    if (ok && li)
    {
        const double s = g_timeScale;
        if (s != 1.0)
            li->QuadPart = (LONGLONG)((double)li->QuadPart * s);
    }
    return ok;
}

int    g_frameInGroup   = 0;
double g_groupStart     = 0.0;
int    g_presentCounter = 0;
unsigned long long g_presentTicks = 0;
static volatile unsigned long long g_totalPresents = 0;
static volatile bool g_drawEnabled = true;
static volatile unsigned long long g_drawCalls = 0;
static volatile unsigned long long g_drawsThisFrame = 0;
static volatile unsigned long long g_realPresents = 0;
static volatile unsigned long long g_presentCalls = 0;   // every origPresent call
static volatile unsigned long long g_presentFails = 0;   // calls that returned failure

// Overlays that do not count Present calls read these instead.
using GetFrameStatsFn      = HRESULT(WINAPI*)(IDXGISwapChain*, DXGI_FRAME_STATISTICS*);
using GetLastPresentCountFn = HRESULT(WINAPI*)(IDXGISwapChain*, UINT*);
static GetFrameStatsFn       g_origGetFrameStats = nullptr;
static GetLastPresentCountFn g_origLastPresentCount = nullptr;

HRESULT WINAPI Hook_GetFrameStats(IDXGISwapChain* sc, DXGI_FRAME_STATISTICS* st)
{
    if (!g_origGetFrameStats)
        return E_FAIL;
    const HRESULT hr = g_origGetFrameStats(sc, st);
    if (SUCCEEDED(hr) && st)
    {
        const UINT m = (UINT)(g_vfpsMul > 1 ? g_vfpsMul : 1);
        st->PresentCount        *= m;
        st->PresentRefreshCount *= m;
    }
    return hr;
}

HRESULT WINAPI Hook_GetLastPresentCount(IDXGISwapChain* sc, UINT* count)
{
    if (!g_origLastPresentCount)
        return E_FAIL;
    const HRESULT hr = g_origLastPresentCount(sc, count);
    if (SUCCEEDED(hr) && count && g_vfpsMul > 1)
        *count *= (UINT)g_vfpsMul;
    return hr;
}
static void* g_ctxVtbl = nullptr;   // immediate context vtable, for lazy hooks
static volatile float g_ovFps   = 0.0f;
static volatile float g_ovRender = 0.0f;
static volatile int   g_ovLimit = 0;
static volatile int   g_ovEvery = 1;

static int g_overrideFps = INT_MIN;   // INT_MIN = use config
static unsigned long long g_tfpsWrites = 0;
static unsigned long long g_dtWrites = 0;

// runtime overrides for the two knobs the video cares about
static int g_rtFrameLimit   = INT_MIN;   // INT_MIN = use config
static int g_rtRenderEveryN = INT_MIN;   // INT_MIN = use config
static int g_rtSkipDraws    = INT_MIN;   // INT_MIN = use config

static void ApplyPatches(bool apply);
static bool IsCommitted(const void* addr, size_t len);
static void InstallDrawHooks(void** vtbl, const char* tag);
static bool ShouldWriteTargetFps();

// fps meter (counts loop iterations, i.e. logic frames)
static unsigned long long g_fpsFrames = 0;
static double g_fpsWindow = 0.0;
static double g_fpsLast   = 0.0;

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

// ---------------------------------------------------------------------------
//  xref scanner: find code that touches a given data RVA
// ---------------------------------------------------------------------------
struct XrefPat {
    const char* name;
    BYTE        pre[3];
    int         preLen;
    int         insnLen;
    int         dispOff;
    BYTE        exactModrm;   // 0 => any reg (modrm&0xC7==0x05), else exact byte
};

static const XrefPat kXrefPats[] = {
    { "movss  xmm, [rip+d]", { 0xF3, 0x0F, 0x10 }, 3, 8,  4, 0x00  },
    { "movss  [rip+d], xmm", { 0xF3, 0x0F, 0x11 }, 3, 8,  4, 0x00  },
    { "movsd  xmm, [rip+d]", { 0xF2, 0x0F, 0x10 }, 3, 8,  4, 0x00  },
    { "movsd  [rip+d], xmm", { 0xF2, 0x0F, 0x11 }, 3, 8,  4, 0x00  },
    { "mov    r32, [rip+d]", { 0x8B, 0x00, 0x00 }, 1, 6,  2, 0x00  },
    { "mov    [rip+d], r32", { 0x89, 0x00, 0x00 }, 1, 6,  2, 0x00  },
    { "cmp    r32, [rip+d]", { 0x3B, 0x00, 0x00 }, 1, 6,  2, 0x00  },
    { "cmp    [rip+d], r32", { 0x39, 0x00, 0x00 }, 1, 6,  2, 0x00  },
    { "add    r32, [rip+d]", { 0x03, 0x00, 0x00 }, 1, 6,  2, 0x00  },
    { "sub    r32, [rip+d]", { 0x2B, 0x00, 0x00 }, 1, 6,  2, 0x00  },
    { "mov    [rip+d], imm", { 0xC7, 0x00, 0x00 }, 1, 10, 2, 0x05  },
    { "cmp    [rip+d], imm8",  { 0x83, 0x00, 0x00 }, 1, 7,  2, 0x3D  },
    { "cmp    [rip+d], imm32", { 0x81, 0x00, 0x00 }, 1, 10, 2, 0x3D  },
    { "lea    r64, [rip+d]",  { 0x48, 0x8D, 0x00 }, 2, 7,  3, 0x00  },
    { "mov    r64, [rip+d]",  { 0x48, 0x8B, 0x00 }, 2, 7,  3, 0x00  },
    { "mov    [rip+d], r64",  { 0x48, 0x89, 0x00 }, 2, 7,  3, 0x00  },
};

static void DumpCode(int rva, int before, int after)
{
    BYTE* base = ModBase();
    if (!base || rva <= 0)
        return;

    int start = rva - before;
    if (start < 0)
        start = 0;

    int len = before + after;
    if (len <= 0)
        return;
    if (len > 128)
        len = 128;

    // validate the WHOLE range, not just the first page: a cross-page read used
    // to fault and take the game down with it.
    if (!IsCommitted(base + start, (size_t)len))
    {
        Log::Info("code @0x%X: unreadable (%d bytes)", start, len);
        return;
    }

    Log::Info("code @0x%X:", start);
    for (int i = 0; i < len; i += 16)
    {
        char line[160] = {};
        int  n = 0;
        n += sprintf_s(line + n, sizeof(line) - n, "  %08X  ", start + i);
        for (int j = 0; j < 16 && i + j < len; ++j)
            n += sprintf_s(line + n, sizeof(line) - n, "%02X ", base[start + i + j]);
        Log::Info("%s", line);
    }
}

static int ScanXrefsFor(int rva, const char* label)
{
    if (rva <= 0)
        return 0;

    HMODULE exe = GetModuleHandleW(nullptr);
    MODULEINFO mi = {};
    if (!GetModuleInformation(GetCurrentProcess(), exe, &mi, sizeof(mi)))
        return 0;

    BYTE* base   = (BYTE*)mi.lpBaseOfDll;
    BYTE* target = base + rva;
    int   found  = 0;

    Log::Info("xref scan for %s RVA 0x%X (%p)", label, rva, target);

    for (BYTE* p = base; p < base + mi.SizeOfImage; )
    {
        MEMORY_BASIC_INFORMATION mbi = {};
        if (!VirtualQuery(p, &mbi, sizeof(mbi)))
            break;

        BYTE* s = (BYTE*)mbi.BaseAddress;
        BYTE* e = s + mbi.RegionSize;

        if (mbi.State == MEM_COMMIT &&
            (mbi.Protect & (PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)))
        {
            for (BYTE* q = s; q + 10 <= e; ++q)
            {
                const BYTE b0 = q[0];
                if (!(b0 == 0xF3 || b0 == 0xF2 || b0 == 0x8B || b0 == 0x89 ||
                      b0 == 0x3B || b0 == 0x39 || b0 == 0x03 || b0 == 0x2B ||
                      b0 == 0xC7 || b0 == 0x83 || b0 == 0x81 || b0 == 0x48))
                    continue;

                for (const XrefPat& pt : kXrefPats)
                {
                    if (memcmp(q, pt.pre, (size_t)pt.preLen) != 0)
                        continue;

                    const BYTE modrm = q[pt.preLen];
                    if (pt.exactModrm != 0)
                    {
                        if (modrm != pt.exactModrm)
                            continue;
                    }
                    else
                    {
                        if ((modrm & 0xC7) != 0x05)
                            continue;
                    }

                    int32_t disp = 0;
                    memcpy(&disp, q + pt.dispOff, 4);

                    if (q + pt.insnLen + disp == target)
                    {
                        Log::Info("  xref %s @ RVA 0x%llX  (%s)",
                                  label,
                                  (unsigned long long)(q - base),
                                  pt.name);
                        if (found < 6) DumpCode((int)(q - base), 24, 40);
                        ++found;
                    }
                }
            }
        }

        p = (BYTE*)mbi.BaseAddress + mbi.RegionSize;
    }

    Log::Info("xref %s: %d hits", label, found);
    return found;
}

static void ScanAllXrefs()
{
    Config& c = Config::Get();
    for (int off : c.targetFpsOffsets)
        ScanXrefsFor(off, "targetFps");
    for (int off : c.deltaTimeOffsets)
        ScanXrefsFor(off, "deltaTime");
}

static void LogModules()
{
    HMODULE mods[1024] = {};
    DWORD needed = 0;
    if (!EnumProcessModulesEx(GetCurrentProcess(), mods, sizeof(mods), &needed, LIST_MODULES_ALL))
    {
        Log::Info("LogModules: EnumProcessModulesEx failed %lu", GetLastError());
        return;
    }

    const size_t n = needed / sizeof(HMODULE);
    Log::Info("--- loaded modules (%zu) ---", n);

    for (size_t i = 0; i < n; ++i)
    {
        wchar_t path[MAX_PATH] = {};
        if (!GetModuleFileNameExW(GetCurrentProcess(), mods[i], path, MAX_PATH))
            continue;

        MODULEINFO mi = {};
        GetModuleInformation(GetCurrentProcess(), mods[i], &mi, sizeof(mi));

        const wchar_t* base = wcsrchr(path, L'\\');
        base = base ? base + 1 : path;

        Log::Info("  %p size=0x%X  %ls", mi.lpBaseOfDll, mi.SizeOfImage, base);
    }

    Log::Info("--- end modules ---");
}

static HMODULE FindModuleByName(const std::wstring& want)
{
    HMODULE h = GetModuleHandleW(want.c_str());
    if (h)
        return h;

    HMODULE mods[1024] = {};
    DWORD needed = 0;
    if (!EnumProcessModulesEx(GetCurrentProcess(), mods, sizeof(mods), &needed, LIST_MODULES_ALL))
        return nullptr;

    const size_t n = needed / sizeof(HMODULE);
    for (size_t i = 0; i < n; ++i)
    {
        wchar_t path[MAX_PATH] = {};
        if (!GetModuleFileNameExW(GetCurrentProcess(), mods[i], path, MAX_PATH))
            continue;

        const wchar_t* b = wcsrchr(path, L'\\');
        b = b ? b + 1 : path;

        if (_wcsicmp(b, want.c_str()) == 0)
            return mods[i];
    }

    return nullptr;
}

static void DumpLoadedModule(const std::wstring& name)
{
    if (name.empty())
        return;

    HMODULE h = FindModuleByName(name);
    if (!h)
    {
        Log::Info("dump: module '%ls' not loaded", name.c_str());
        LogModules();
        return;
    }

    auto dos = (IMAGE_DOS_HEADER*)h;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE)
    {
        Log::Info("dump: bad DOS header");
        return;
    }

    auto nt = (IMAGE_NT_HEADERS*)((BYTE*)h + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE)
    {
        Log::Info("dump: bad NT header");
        return;
    }

    const DWORD size = nt->OptionalHeader.SizeOfImage;

    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    wchar_t* slash = wcsrchr(exe, L'\\');
    if (slash)
        slash[1] = L'\0';

    std::wstring out = std::wstring(exe) + name + L".dump.bin";

    FILE* f = nullptr;
    _wfopen_s(&f, out.c_str(), L"wb");
    if (!f)
    {
        Log::Info("dump: cannot open output file");
        return;
    }

    fwrite(h, 1, size, f);
    fclose(f);

    Log::Info("dump: %ls -> %ls (%u bytes, base=%p)", name.c_str(), out.c_str(), size, h);
}

static BOOL CALLBACK EnumWindowsProc(HWND h, LPARAM)
{
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid != GetCurrentProcessId())
        return TRUE;

    wchar_t cls[128] = {};
    wchar_t title[256] = {};
    GetClassNameW(h, cls, 128);
    GetWindowTextW(h, title, 256);

    RECT r = {};
    GetWindowRect(h, &r);

    Log::Info("window hwnd=%p visible=%d rect=%d,%d,%dx%d class='%ls' title='%ls'",
              h, IsWindowVisible(h) ? 1 : 0,
              r.left, r.top, r.right - r.left, r.bottom - r.top,
              cls, title);
    return TRUE;
}

static void DumpWindows()
{
    Log::Info("--- top-level windows of this process ---");
    EnumWindows(EnumWindowsProc, 0);
    Log::Info("--- end windows ---");
}

static DWORD WINAPI HeartbeatThread(LPVOID)
{
    for (int i = 1; i <= 120; ++i)
    {
        Sleep(5000);
        Log::Info("alive t=%ds presents=%llu", i * 5, (unsigned long long)g_totalPresents);

        if (i == 6 || i == 12 || i == 24)
            DumpWindows();
    }
    return 0;
}

// Suspend every thread, read its RIP, map it back to the main module RVA and
// log it. Called once when the render loop freezes, so the log tells us the
// exact function the main thread is stuck in.
static void DumpThreadRips()
{
    BYTE* base = ModBase();
    const DWORD pid = GetCurrentProcessId();

    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE)
        return;

    THREADENTRY32 te = {};
    te.dwSize = sizeof(te);
    if (Thread32First(snap, &te))
    {
        do
        {
            if (te.th32OwnerProcessID != pid)
                continue;

            HANDLE th = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT |
                                   THREAD_QUERY_INFORMATION, FALSE, te.th32ThreadID);
            if (!th)
                continue;

            SuspendThread(th);

            CONTEXT ctx = {};
            ctx.ContextFlags = CONTEXT_CONTROL;
            if (GetThreadContext(th, &ctx))
            {
                unsigned long long rva = 0;
                if (base && ctx.Rip >= (DWORD64)base)
                {
                    const unsigned long long d = ctx.Rip - (DWORD64)base;
                    if (d < 0x20000000ULL)
                        rva = d;
                }
                Log::Info("thread %lu rip=%p rva=0x%llX", te.th32ThreadID,
                          (void*)ctx.Rip, rva);
            }

            ResumeThread(th);
            CloseHandle(th);
        } while (Thread32Next(snap, &te));
    }

    CloseHandle(snap);
}

static DWORD WINAPI StallWatchThread(LPVOID)
{
    unsigned long long last = 0;
    int same = 0;
    for (;;)
    {
        Sleep(2000);
        const unsigned long long cur = g_totalPresents;
        if (cur == last)
        {
            if (++same == 2)
            {
                BYTE* base = ModBase();
                int cache = -1;
                if (base && IsCommitted(base + 0x586E3BC, 4))
                    cache = *(int*)(base + 0x586E3BC);
                Log::Info("STALL: no Present for 4s (presents=%llu, cache=%d)", cur, cache);
                DumpThreadRips();
            }
        }
        else
        {
            same = 0;
            last = cur;
        }
    }
    return 0;
}

static DWORD WINAPI DumpOnlyThread(LPVOID)
{
    for (int i = 0; i < 6; ++i)
    {
        Sleep(10000);
        DumpLoadedModule(Config::Get().dumpModule);
    }
    return 0;
}

static void DumpConfiguredCode()
{
    Config& c = Config::Get();
    for (int rva : c.dumpCodeRvas)
    {
        if (rva > 0)
            DumpCode(rva, 0, 96);
    }
}
static DWORD WINAPI FpsWriterThread(LPVOID)
{
    Config& c = Config::Get();
    BYTE* base = ModBase();
    if (!base)
        return 0;

    Log::Info("fps writer thread: value=%d, rva=0x%X, %zu legacy offsets",
              c.targetFpsValue, c.targetFpsRva, c.targetFpsOffsets.size());

    int* targets[8] = {};
    size_t n = 0;
    for (int off : c.targetFpsOffsets)
    {
        if (off > 0 && n < 8 && IsCommitted(base + off, 4))
            targets[n++] = (int*)(base + off);
    }

    int* mainTarget = nullptr;
    if (c.targetFpsRva > 0 && IsCommitted(base + c.targetFpsRva, 4))
        mainTarget = (int*)(base + c.targetFpsRva);

    if (n == 0 && !mainTarget)
    {
        Log::Info("fps writer thread: no valid targets");
        return 0;
    }

    const int v = c.targetFpsValue;
    unsigned long long ticks = 0;
    for (;;)
    {
        if (mainTarget && *mainTarget != v && ShouldWriteTargetFps())
        {
            const int old = *mainTarget;
            *mainTarget = v;
            ++ticks;
            if (ticks <= 5 || (ticks % 5000) == 0)
                Log::Info("writer: targetFrameRate 0x%X %d -> %d (#%llu)",
                          c.targetFpsRva, old, v, (unsigned long long)ticks);
        }

        for (size_t i = 0; i < n; ++i)
            *targets[i] = v;

        Sleep(1);
    }
    return 0;
}

static DWORD WINAPI AutoScanThread(LPVOID)
{
    Sleep(6000);
    if (Config::Get().autoXref)
    {
        Log::Info("auto xref scan");
        ScanAllXrefs();
    }

    Sleep(2000);
    DumpConfiguredCode();
    DumpLoadedModule(Config::Get().dumpModule);
    return 0;
}


static void HandleScanHotkeys()
{
    Config& c = Config::Get();

    // F6: cycle render throttle 1 -> 5 -> 10 -> 20
    if (c.hkThrottle && (GetAsyncKeyState(c.hkThrottle) & 1))
    {
        int v = (g_rtRenderEveryN == INT_MIN) ? c.renderEveryNFrames : g_rtRenderEveryN;
        if (v < 5)       v = 5;
        else if (v < 10) v = 10;
        else if (v < 20) v = 20;
        else             v = 1;
        g_rtRenderEveryN = v;
        Log::Info("hotkey: renderEveryN -> %d (1 render per %d logic frames)", v, v);
    }

    // F7: cycle logic frame limit 0 -> 120 -> 240 -> 667
    if (c.hkFrameLimit && (GetAsyncKeyState(c.hkFrameLimit) & 1))
    {
        int v = (g_rtFrameLimit == INT_MIN) ? c.frameLimitFps : g_rtFrameLimit;
        if (v < 120)      v = 120;
        else if (v < 240) v = 240;
        else if (v < 667) v = 667;
        else if (v < 1600) v = 1600;
        else              v = 0;
        g_rtFrameLimit = v;
        Log::Info("hotkey: frameLimitFps -> %d (%.3f ms per logic frame)",
                  v, v > 0 ? 1000.0 / v : 0.0);
    }

    // F5: toggle draw skipping live. enable it only after the world is loaded:
    // dropping draws during the loading screen deadlocks the render thread.
    if (c.hkSkipDraws && (GetAsyncKeyState(c.hkSkipDraws) & 1))
    {
        const int cur = (g_rtSkipDraws == INT_MIN) ? (c.skipDraws ? 1 : 0) : g_rtSkipDraws;
        g_rtSkipDraws = cur ? 0 : 1;
        Log::Info("hotkey: skipDraws -> %d", g_rtSkipDraws);

        if (g_rtSkipDraws && g_ctxVtbl)
            InstallDrawHooks((void**)g_ctxVtbl, "lazy");
    }

    // F8: cycle engine render-entry skip 0 -> 2 -> 4 -> 10 -> 20
    if (GetAsyncKeyState(VK_F8) & 1)
    {
        int v = c.renderSkipEvery;
        if (v < 2)       v = 2;
        else if (v < 4)  v = 4;
        else if (v < 10) v = 10;
        else if (v < 20) v = 20;
        else             v = 0;
        c.renderSkipEvery = v;
        Log::Info("hotkey: renderSkipEvery -> %d", v);
    }

    // single keys, no modifiers: F7 / F8 / F9 / F10
    if (GetAsyncKeyState(c.hkPatchOn) & 1)
    {
        Log::Info("hotkey: apply patches");
        ApplyPatches(true);
    }

    if (GetAsyncKeyState(c.hkPatchOff) & 1)
    {
        Log::Info("hotkey: restore patches");
        ApplyPatches(false);
    }

    if (GetAsyncKeyState(c.hkDumpCode) & 1)
    {
        Log::Info("hotkey: dump code");
        DumpConfiguredCode();
        DumpWindows();
    }

    if (GetAsyncKeyState(VK_F10) & 1)
    {
        Log::Info("hotkey: module dump");
        DumpLoadedModule(c.dumpModule);
    }
}
static void HandleLiveHotkeys()
{
    if ((GetAsyncKeyState(VK_CONTROL) & 0x8000) &&
        (GetAsyncKeyState(VK_MENU) & 0x8000))
    {
        if (GetAsyncKeyState(VK_F5) & 1)
        {
            Log::Info("Ctrl+Alt+F5: apply patches");
            ApplyPatches(true);
        }
        if (GetAsyncKeyState(VK_F6) & 1)
        {
            Log::Info("Ctrl+Alt+F6: restore patches");
            ApplyPatches(false);
        }
        if (GetAsyncKeyState(VK_F1) & 1) { g_overrideFps = -1;  Log::Info("override -> -1 (unlimited)"); }
        if (GetAsyncKeyState(VK_F2) & 1) { g_overrideFps = 120; Log::Info("override -> 120"); }
        if (GetAsyncKeyState(VK_F3) & 1) { g_overrideFps = 240; Log::Info("override -> 240"); }
        if (GetAsyncKeyState(VK_F4) & 1) { g_overrideFps = 0;   Log::Info("override -> 0 (off)"); }
    }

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
        Log::Info("Ctrl+F10: dump candidate values (loop fps=%.2f)", g_fpsLast);
        Config& c = Config::Get();
        BYTE* base = ModBase();
        if (!base) return;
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
static std::vector<int>   g_lastInt;
static std::vector<float> g_lastFloat;

static void ProbeAndLock()
{
    Config& c = Config::Get();
    BYTE* base = ModBase();
    if (!base)
        return;

    ++g_presentTicks;

    if (g_lastInt.size() != c.targetFpsOffsets.size())
        g_lastInt.assign(c.targetFpsOffsets.size(), INT_MIN);
    if (g_lastFloat.size() != c.deltaTimeOffsets.size())
        g_lastFloat.assign(c.deltaTimeOffsets.size(), -1.0f);

    const bool logNow = c.probeInterval > 0 &&
                        (g_presentTicks % (unsigned long long)c.probeInterval) == 0;

    const int wantFps = (g_overrideFps == INT_MIN) ? c.targetFpsValue : g_overrideFps;

    for (size_t i = 0; i < c.targetFpsOffsets.size(); ++i)
    {
        const int off = c.targetFpsOffsets[i];
        if (off <= 0) continue;
        BYTE* p = base + off;

        if (!RegionAllows(p, wantFps != 0))
            continue;

        const int v = *(int*)p;

        if (v != g_lastInt[i])
        {
            if (g_lastInt[i] != INT_MIN)
                Log::Info("CHANGE int   RVA 0x%X : %d -> %d", off, g_lastInt[i], v);
            g_lastInt[i] = v;
        }
        else if (logNow)
        {
            Log::Info("probe int   RVA 0x%X = %d", off, v);
        }

        if (wantFps != 0 && v != wantFps)
            *(int*)p = wantFps;
    }

    for (size_t i = 0; i < c.deltaTimeOffsets.size(); ++i)
    {
        const int off = c.deltaTimeOffsets[i];
        if (off <= 0) continue;
        BYTE* p = base + off;

        if (!RegionAllows(p, c.deltaTimeValue > 0.0f))
            continue;

        const float v = *(float*)p;

        if (c.deltaTimeValue <= 0.0f && fabsf(v - g_lastFloat[i]) > 0.0002f)
        {
            if (g_lastFloat[i] >= 0.0f)
                Log::Info("CHANGE float RVA 0x%X : %.6f -> %.6f", off, g_lastFloat[i], v);
            g_lastFloat[i] = v;
        }
        else if (logNow)
        {
            Log::Info("probe float RVA 0x%X = %.6f", off, v);
        }

        if (c.deltaTimeValue > 0.0f && v != c.deltaTimeValue)
            *(float*)p = c.deltaTimeValue;
    }
}

static void TickFpsMeter()
{
    const double now = NowSeconds();
    if (g_fpsWindow <= 0.0)
    {
        g_fpsWindow = now;
        g_fpsFrames = 0;
        return;
    }

    ++g_fpsFrames;
    const double dt = now - g_fpsWindow;
    if (dt >= 2.0)
    {
        g_fpsLast   = double(g_fpsFrames) / dt;
        g_fpsFrames = 0;
        g_fpsWindow = now;

        Config& c = Config::Get();
        BYTE* base = ModBase();
        int tfps = -12345, cache = -12345;
        if (base && c.targetFpsRva > 0 && IsCommitted(base + c.targetFpsRva, 4))
            tfps = *(int*)(base + c.targetFpsRva);
        if (base && IsCommitted(base + 0x586E3BC, 4))
            cache = *(int*)(base + 0x586E3BC);

        const int every = (g_rtRenderEveryN == INT_MIN) ? c.renderEveryNFrames : g_rtRenderEveryN;
        const int lim   = (g_rtFrameLimit == INT_MIN) ? c.frameLimitFps : g_rtFrameLimit;

        g_ovFps   = (float)g_fpsLast;
        g_ovLimit = lim;
        g_ovEvery = every;

        static unsigned long long lastReal = 0;
        g_ovRender = (float)(double(g_realPresents - lastReal) / dt);
        lastReal = g_realPresents;

        static unsigned long long lastDraws = 0;
        const unsigned long long drawsNow = g_drawCalls;
        const double drawsPerSec = double(drawsNow - lastDraws) / dt;
        lastDraws = drawsNow;

        Log::Info("loop fps = %.2f  (presents=%llu, calls=%llu, fails=%llu, limit=%d, throttle=%d, draws/s=%.0f, tfps=%d, cache=%d, mul=%d)",
                  g_fpsLast, (unsigned long long)g_totalPresents,
                  (unsigned long long)g_presentCalls, (unsigned long long)g_presentFails,
                  lim, every, drawsPerSec, tfps, cache, g_vfpsMul);
    }
}

static bool g_firstPresent = false;

// The game pins itself to 30 fps while it loads the login scene (the per-frame
// cache at 0x586E3BC reads 30). Forcing 2000 there makes the scene load run at
// 2000+ fps and deadlocks it, so we only take over once the game asks for 60+.
static bool ShouldWriteTargetFps()
{
    BYTE* base = ModBase();
    if (!base)
        return false;
    const int* cache = (const int*)(base + 0x586E3BC);
    if (!IsCommitted(cache, sizeof(int)))
        return false;
    return *cache >= 60;
}

// shared per-frame work; returns false when this frame must not be presented
static bool PreFrame(UINT sync, UINT& outSync, bool& outRendered)
{
    Config& c = Config::Get();

    // Whether the draw calls of THIS frame were let through (set one frame
    // earlier, because the draw hooks run before Present).
    outRendered = g_drawEnabled;

    ++g_totalPresents;

    if (!g_firstPresent)
    {
        g_firstPresent = true;
        Log::Info("first Present call (sync=%u)", sync);
    }

    HandleScanHotkeys();
    HandleLiveHotkeys();

    // ---- loading gate -----------------------------------------------------
    // While the login scene loads, the game pins the per-frame cache to 30 and
    // runs its own loader at 2000+ fps. Touching vsync / pacing / fps there is
    // what froze the loader at "Save DownloadPref". Until the game itself asks
    // for 60+, stay a pure passthrough: no vsync override, no limiter, no
    // throttle, no probe writes.
    const bool worldLoaded = ShouldWriteTargetFps();

    static bool s_worldLogged = false;
    if (worldLoaded && !s_worldLogged)
    {
        s_worldLogged = true;
        g_timeScale = c.timeScale;
        g_vfpsMul   = c.virtualFpsMul;
        Log::Info("gate: WORLD entered (cache>=60) -> taking over "
                  "(targetFps=%d, vsyncOff=%d, every=%d, skipDraws=%d, timeScale=%.2f, vfpsMul=%d)",
                  c.targetFpsValue, c.disableVSync ? 1 : 0,
                  c.renderEveryNFrames, c.skipDraws ? 1 : 0, c.timeScale, c.virtualFpsMul);

        const bool skip = (g_rtSkipDraws == INT_MIN) ? c.skipDraws : (g_rtSkipDraws != 0);
        if (skip && g_ctxVtbl)
            InstallDrawHooks((void**)g_ctxVtbl, "world-enter");
    }

    if (!worldLoaded)
    {
        static unsigned long long s_lastGateLog = 0;
        if (g_totalPresents - s_lastGateLog >= 20000)
        {
            s_lastGateLog = g_totalPresents;
            BYTE* base = ModBase();
            int cache = (base && IsCommitted(base + 0x586E3BC, 4))
                            ? *(int*)(base + 0x586E3BC) : -1;
            Log::Info("gate: loading, passthrough (cache=%d, presents=%llu)",
                      cache, (unsigned long long)g_totalPresents);
        }
        outSync = sync;   // keep the game's own vsync / interval
        return true;
    }

    // ---- unlock: Application.targetFrameRate is a plain int in .data -----
    // 0x55B0764 is the real variable; 0x586E3BC is only the per-frame cache
    // that the game overwrites 60 times a second, which is why writing the
    // cache never stuck.
    if (c.enabled && c.targetFpsRva > 0 && c.targetFpsValue != 0 && ShouldWriteTargetFps())
    {
        int* p = (int*)(ModBase() + c.targetFpsRva);
        if (IsCommitted(p, sizeof(int)))
        {
            const int v = *p;
            if (v != c.targetFpsValue)
            {
                *p = c.targetFpsValue;
                ++g_tfpsWrites;
                if (g_tfpsWrites <= 5 || (g_tfpsWrites % 600) == 0)
                    Log::Info("targetFrameRate RVA 0x%X: %d -> %d (write #%llu)",
                              c.targetFpsRva, v, c.targetFpsValue,
                              (unsigned long long)g_tfpsWrites);
            }
        }
    }

    // ---- fixed logic timestep -------------------------------------------
    // The game derives deltaTime from wall-clock time, so a fast logic loop
    // still advances the world at real-time speed and frame-rate-driven
    // mechanics do not speed up. Pinning deltaTime to a fixed step makes the
    // world advance 1 step per logic frame, exactly like the video.
    if (c.enabled && c.forceDeltaTime && c.fixedDeltaTime > 0.0f)
    {
        float* dt  = (float*)(ModBase() + 0x6E803B8);
        if (IsCommitted(dt, 4))
        {
            // The Time struct lives in a read-only mapped page; writing it
            // without lifting protection faults the game immediately.
            DWORD old = 0;
            if (VirtualProtect(dt, sizeof(float), PAGE_READWRITE, &old))
            {
                const float before = *dt;
                *dt = c.fixedDeltaTime;
                VirtualProtect(dt, sizeof(float), old, &old);

                ++g_dtWrites;
                if (g_dtWrites <= 5 || (g_dtWrites % 600) == 0)
                    Log::Info("deltaTime 0x6E803B8: %.6f -> %.6f (write #%llu)",
                              before, c.fixedDeltaTime, (unsigned long long)g_dtWrites);
            }
            else if (g_dtWrites == 0)
            {
                ++g_dtWrites;
                Log::Info("deltaTime 0x6E803B8: not writable (protect failed), skipped");
            }
        }
    }
    if (c.writeEveryFrame)
        ProbeAndLock();

    TickFpsMeter();

    outSync = sync;

    if (!c.enabled)
        return true;

    // ---- our own frame limiter -------------------------------------------
    const int effLimit = (g_rtFrameLimit == INT_MIN) ? c.frameLimitFps : g_rtFrameLimit;
    const int effEvery = (g_rtRenderEveryN == INT_MIN) ? c.renderEveryNFrames : g_rtRenderEveryN;

    static double nextFrame = 0.0;
    if (effLimit > 0)
    {
        const double period = 1.0 / (double)effLimit;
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

    // ---- render throttle + draw skip --------------------------------------
    ++g_presentCounter;

    if (effEvery > 1)
    {
        // Present is called on EVERY logic frame, so external fps counters
        // (RTSS / Afterburner / game bar) report the logic rate. Only the
        // draw calls and clears are dropped, so the GPU redraws the scene once
        // every N frames while the CPU keeps stepping logic at full speed.
        //
        // The decision is made one frame early because the draw hooks run
        // before Present.
        const bool renderFrame = (g_presentCounter % effEvery) == 0;
        const bool skip = (g_rtSkipDraws == INT_MIN) ? c.skipDraws : (g_rtSkipDraws != 0);
        g_drawEnabled = skip ? renderFrame : true;
    }
    else
    {
        g_drawEnabled = true;
    }

    g_drawsThisFrame = 0;

    // ---- engine-level render skip ----------------------------------------
    // Drop the whole scene build on non-rendered frames, not just the D3D
    // submission. This is what lifts the logic rate above the ~200 CPU wall.
    {
        const int every = c.renderSkipEvery;
        if (g_renderFn && every > 1)
            UpdateRenderSkip((g_presentCounter % every) != 0);
        else
            UpdateRenderSkip(false);
    }

    outSync = c.disableVSync ? 0 : sync;
    return true;
}

HRESULT WINAPI Hook_Present(IDXGISwapChain* sc, UINT sync, UINT flags)
{
    if (!g_origPresent)
        return E_FAIL;

    UINT s = sync;
    bool rendered = true;
    if (!PreFrame(sync, s, rendered))
        return S_OK;

    if (rendered)
        ++g_realPresents;

    HRESULT hr;
    if (!rendered)
    {
        hr = g_origPresent(sc, 0, flags | DXGI_PRESENT_DO_NOT_SEQUENCE);
        if (FAILED(hr))
            hr = g_origPresent(sc, s, flags);
    }
    else
    {
        hr = g_origPresent(sc, s, flags);
    }
    ++g_presentCalls;
    if (FAILED(hr))
        ++g_presentFails;

    // Virtual frames: repeat the (non-sequencing) present so external fps
    // overlays read logic_rate * mul while the screen still updates normally.
    const int mul = g_vfpsMul;
    for (int i = 1; i < mul; ++i)
    {
        const HRESULT r = g_origPresent(sc, 0, flags | DXGI_PRESENT_DO_NOT_SEQUENCE);
        ++g_presentCalls;
        if (FAILED(r))
            ++g_presentFails;
    }

    return hr;
}

HRESULT WINAPI Hook_Present1(IDXGISwapChain1* sc, UINT sync, UINT flags,
                             const DXGI_PRESENT_PARAMETERS* pp)
{
    if (!g_origPresent1)
        return E_FAIL;

    UINT s = sync;
    bool rendered = true;
    if (!PreFrame(sync, s, rendered))
        return S_OK;

    if (rendered)
        ++g_realPresents;

    HRESULT hr;
    if (!rendered)
    {
        hr = g_origPresent1(sc, 0, flags | DXGI_PRESENT_DO_NOT_SEQUENCE, pp);
        if (FAILED(hr))
            hr = g_origPresent1(sc, s, flags, pp);
    }
    else
    {
        hr = g_origPresent1(sc, s, flags, pp);
    }
    ++g_presentCalls;
    if (FAILED(hr))
        ++g_presentFails;

    const int mul = g_vfpsMul;
    for (int i = 1; i < mul; ++i)
    {
        const HRESULT r = g_origPresent1(sc, 0, flags | DXGI_PRESENT_DO_NOT_SEQUENCE, pp);
        ++g_presentCalls;
        if (FAILED(r))
            ++g_presentFails;
    }

    return hr;
}

// ---------------------------------------------------------------------------
//  draw-call skip: this is the actual "logic / render split".
//  On frames we are not going to present we drop the draw calls before they
//  reach the driver, so neither the CPU submission cost nor the GPU work is
//  paid. That is what lets the logic loop run many times faster than the
//  rendered frame rate.
// ---------------------------------------------------------------------------
using DrawIndexedFn          = void(WINAPI*)(ID3D11DeviceContext*, UINT, UINT, INT);
using DrawFn                 = void(WINAPI*)(ID3D11DeviceContext*, UINT, UINT);
using DrawIndexedInstancedFn = void(WINAPI*)(ID3D11DeviceContext*, UINT, UINT, UINT, INT, UINT);
using DrawInstancedFn        = void(WINAPI*)(ID3D11DeviceContext*, UINT, UINT, UINT, UINT);
using DrawAutoFn             = void(WINAPI*)(ID3D11DeviceContext*);
using DrawIndirectFn         = void(WINAPI*)(ID3D11DeviceContext*, ID3D11Buffer*, UINT);
using DispatchFn             = void(WINAPI*)(ID3D11DeviceContext*, UINT, UINT, UINT);

static DrawIndexedFn          g_oDrawIndexed          = nullptr;
static DrawFn                 g_oDraw                 = nullptr;
static DrawIndexedInstancedFn g_oDrawIndexedInstanced = nullptr;
static DrawInstancedFn        g_oDrawInstanced        = nullptr;
static DrawAutoFn             g_oDrawAuto             = nullptr;
static DrawIndirectFn         g_oDrawIndexedIndirect  = nullptr;
static DrawIndirectFn         g_oDrawInstancedIndirect = nullptr;
static DispatchFn             g_oDispatch             = nullptr;
static DrawIndirectFn         g_oDispatchIndirect     = nullptr;

// Clears are dropped together with the draws on skipped frames, otherwise the
// back buffer would be wiped to black and the "present the previous frame"
// trick would flash.
using ClearRTVFn = void(WINAPI*)(ID3D11DeviceContext*, ID3D11RenderTargetView*, const FLOAT[4]);
using ClearDSVFn = void(WINAPI*)(ID3D11DeviceContext*, ID3D11DepthStencilView*, UINT, FLOAT, UINT8);

static ClearRTVFn g_oClearRTV = nullptr;
static ClearDSVFn g_oClearDSV = nullptr;

// One-shot stack dump from a draw call. The frames that fall inside the main
// module are the engine's own render path -- that is what we have to skip on
// non-rendered frames to get the logic rate up.
static void DumpCallStack(const char* tag)
{
    void* frames[40] = {};
    const USHORT n = RtlCaptureStackBackTrace(0, 40, frames, nullptr);
    BYTE* base = ModBase();
    Log::Info("stack dump (%s): %u frames", tag, (unsigned)n);

    static unsigned long long bestSize = 0;

    for (USHORT i = 0; i < n; ++i)
    {
        unsigned long long rva = 0;
        if (base && (BYTE*)frames[i] >= base)
        {
            const unsigned long long d = (unsigned long long)((BYTE*)frames[i] - base);
            if (d < 0x20000000ULL)
                rva = d;
        }

        DWORD64 imageBase = 0;
        PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry((DWORD64)frames[i], &imageBase, nullptr);
        unsigned long long fnRva = 0, size = 0;
        if (rf)
        {
            fnRva = rf->BeginAddress;
            size  = (unsigned long long)(rf->EndAddress - rf->BeginAddress);
        }

        Log::Info("  #%u %p rva=0x%llX fn=0x%llX size=0x%llX",
                  (unsigned)i, frames[i], rva, fnRva, size);

        // The scene render function is the largest engine function on the
        // stack; D3D/kernel frames have no module RVA.
        if (rf && rva != 0 && size > 0x800 && size < 0x200000 && size > bestSize)
        {
            bestSize = size;
            g_renderFn = base + fnRva;
        }
    }

    if (g_renderFn)
        Log::Info("render entry picked: %p (size=0x%llX)",
                  g_renderFn, bestSize);
}

void WINAPI Hook_ClearRTV(ID3D11DeviceContext* c, ID3D11RenderTargetView* v, const FLOAT col[4])
{
    if (g_drawEnabled && g_oClearRTV) g_oClearRTV(c, v, col);
}
void WINAPI Hook_ClearDSV(ID3D11DeviceContext* c, ID3D11DepthStencilView* v,
                          UINT flags, FLOAT depth, UINT8 stencil)
{
    if (g_drawEnabled && g_oClearDSV) g_oClearDSV(c, v, flags, depth, stencil);
}

void WINAPI Hook_DrawIndexed(ID3D11DeviceContext* c, UINT n, UINT s, INT b)
{
    static bool s_dumped = false;
    if (!s_dumped)
    {
        s_dumped = true;
        DumpCallStack("DrawIndexed");
    }

    ++g_drawCalls;
    ++g_drawsThisFrame;
    if (g_drawEnabled && g_oDrawIndexed) g_oDrawIndexed(c, n, s, b);
}
void WINAPI Hook_Draw(ID3D11DeviceContext* c, UINT n, UINT s)
{
    ++g_drawCalls;
    ++g_drawsThisFrame;
    if (g_drawEnabled && g_oDraw) g_oDraw(c, n, s);
}
void WINAPI Hook_DrawIndexedInstanced(ID3D11DeviceContext* c, UINT n, UINT inst, UINT s, INT b, UINT si)
{
    ++g_drawCalls;
    ++g_drawsThisFrame;
    if (g_drawEnabled && g_oDrawIndexedInstanced) g_oDrawIndexedInstanced(c, n, inst, s, b, si);
}
void WINAPI Hook_DrawInstanced(ID3D11DeviceContext* c, UINT n, UINT inst, UINT s, UINT si)
{
    ++g_drawCalls;
    ++g_drawsThisFrame;
    if (g_drawEnabled && g_oDrawInstanced) g_oDrawInstanced(c, n, inst, s, si);
}
void WINAPI Hook_DrawAuto(ID3D11DeviceContext* c)
{
    ++g_drawCalls;
    ++g_drawsThisFrame;
    if (g_oDrawAuto) g_oDrawAuto(c);   // never skipped: feeds GPU-driven pipelines
}
void WINAPI Hook_DrawIndexedIndirect(ID3D11DeviceContext* c, ID3D11Buffer* b, UINT o)
{
    ++g_drawCalls;
    ++g_drawsThisFrame;
    if (g_oDrawIndexedIndirect) g_oDrawIndexedIndirect(c, b, o);
}
void WINAPI Hook_DrawInstancedIndirect(ID3D11DeviceContext* c, ID3D11Buffer* b, UINT o)
{
    ++g_drawCalls;
    ++g_drawsThisFrame;
    if (g_oDrawInstancedIndirect) g_oDrawInstancedIndirect(c, b, o);
}
void WINAPI Hook_Dispatch(ID3D11DeviceContext* c, UINT x, UINT y, UINT z)
{
    ++g_drawCalls;
    ++g_drawsThisFrame;
    if (g_oDispatch) g_oDispatch(c, x, y, z);   // compute feeds culling / streaming
}
void WINAPI Hook_DispatchIndirect(ID3D11DeviceContext* c, ID3D11Buffer* b, UINT o)
{
    ++g_drawCalls;
    ++g_drawsThisFrame;
    if (g_oDispatchIndirect) g_oDispatchIndirect(c, b, o);
}

static void InstallDrawHooks(void** vtbl, const char* tag)
{
    if (!vtbl || g_oDraw)
        return;

    struct { int idx; void* fn; void** orig; const char* name; } slots[] = {
        { 12, (void*)Hook_DrawIndexed,           (void**)&g_oDrawIndexed,           "DrawIndexed" },
        { 13, (void*)Hook_Draw,                  (void**)&g_oDraw,                  "Draw" },
        { 20, (void*)Hook_DrawIndexedInstanced,  (void**)&g_oDrawIndexedInstanced,  "DrawIndexedInstanced" },
        { 21, (void*)Hook_DrawInstanced,         (void**)&g_oDrawInstanced,         "DrawInstanced" },
        { 38, (void*)Hook_DrawAuto,              (void**)&g_oDrawAuto,              "DrawAuto" },
        { 39, (void*)Hook_DrawIndexedIndirect,   (void**)&g_oDrawIndexedIndirect,   "DrawIndexedIndirect" },
        { 40, (void*)Hook_DrawInstancedIndirect, (void**)&g_oDrawInstancedIndirect, "DrawInstancedIndirect" },
        { 41, (void*)Hook_Dispatch,              (void**)&g_oDispatch,              "Dispatch" },
        { 42, (void*)Hook_DispatchIndirect,      (void**)&g_oDispatchIndirect,      "DispatchIndirect" },
        { 50, (void*)Hook_ClearRTV,              (void**)&g_oClearRTV,              "ClearRenderTargetView" },
        { 53, (void*)Hook_ClearDSV,              (void**)&g_oClearDSV,              "ClearDepthStencilView" },
    };

    int ok = 0;
    for (auto& s : slots)
    {
        void* target = vtbl[s.idx];
        if (!target)
            continue;
        if (MH_CreateHook(target, s.fn, s.orig) == MH_OK &&
            MH_EnableHook(target) == MH_OK)
            ++ok;
    }
    Log::Info("%s: draw hooks installed %d/%d", tag, ok, (int)(sizeof(slots) / sizeof(slots[0])));
}

// ---------------------------------------------------------------------------
//  own overlay window: GDI, always on top, click-through.
//  independent from the swapchain so it survives draw skipping.
// ---------------------------------------------------------------------------
static LRESULT CALLBACK OverlayWndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_PAINT)
    {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);

        RECT rc;
        GetClientRect(h, &rc);
        HBRUSH bg = CreateSolidBrush(RGB(6, 6, 6));
        FillRect(dc, &rc, bg);
        DeleteObject(bg);

        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(0, 255, 128));

        HFONT f = CreateFontW(-18, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET,
                              OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                              FIXED_PITCH | FF_MODERN, L"Consolas");
        HGDIOBJ old = SelectObject(dc, f);

        wchar_t buf[128];
        swprintf_s(buf, L"logic %.1f\nrender %.1f   limit %d   1/%d",
                   g_ovFps, g_ovRender, g_ovLimit, g_ovEvery);
        DrawTextW(dc, buf, -1, &rc, DT_LEFT | DT_TOP | DT_NOCLIP);

        SelectObject(dc, old);
        DeleteObject(f);
        EndPaint(h, &ps);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

static DWORD WINAPI OverlayThread(LPVOID)
{
    // Wait for the world before creating the topmost layered window. Creating
    // it during loading can fight the game's fullscreen swapchain.
    for (int i = 0; i < 900; ++i)
    {
        if (ShouldWriteTargetFps())
            break;
        Sleep(100);
    }

    WNDCLASSEXW wc = { sizeof(wc) };
    wc.lpfnWndProc   = OverlayWndProc;
    wc.hInstance     = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"GenshinTunerOverlayWnd";
    RegisterClassExW(&wc);

    HWND h = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TRANSPARENT | WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        wc.lpszClassName, L"", WS_POPUP, 24, 24, 230, 64,
        nullptr, nullptr, wc.hInstance, nullptr);
    if (!h)
    {
        Log::Info("overlay: CreateWindowEx failed %lu", GetLastError());
        return 0;
    }

    SetLayeredWindowAttributes(h, 0, 205, LWA_ALPHA);
    ShowWindow(h, SW_SHOWNOACTIVATE);

    for (;;)
    {
        InvalidateRect(h, nullptr, FALSE);
        UpdateWindow(h);
        Sleep(250);
    }
    return 0;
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

static void InstallPresentHooks(void** vtbl, const char* tag)
{
    if (!vtbl)
        return;

    void* presentAddr  = vtbl[8];    // IDXGISwapChain::Present
    void* present1Addr = vtbl[22];   // IDXGISwapChain1::Present1

    if (!g_origPresent)
    {
        if (MH_CreateHook(presentAddr, (void*)Hook_Present,
                          (void**)&g_origPresent) == MH_OK &&
            MH_EnableHook(presentAddr) == MH_OK)
            Log::Info("%s: Present hooked at %p (orig=%p)", tag, presentAddr, g_origPresent);
        else
        {
            g_origPresent = nullptr;
            Log::Info("%s: Present hook failed", tag);
        }
    }

    if (!g_origPresent1 && present1Addr != presentAddr)
    {
        if (MH_CreateHook(present1Addr, (void*)Hook_Present1,
                          (void**)&g_origPresent1) == MH_OK &&
            MH_EnableHook(present1Addr) == MH_OK)
            Log::Info("%s: Present1 hooked at %p (orig=%p)", tag, present1Addr, g_origPresent1);
        else
        {
            g_origPresent1 = nullptr;
            Log::Info("%s: Present1 hook failed", tag);
        }
    }

    // fps overlays read the swap chain counters directly on some drivers
    if (!g_origGetFrameStats && vtbl[16])
    {
        if (MH_CreateHook(vtbl[16], (void*)Hook_GetFrameStats,
                          (void**)&g_origGetFrameStats) == MH_OK &&
            MH_EnableHook(vtbl[16]) == MH_OK)
            Log::Info("%s: GetFrameStatistics hooked", tag);
        else
            g_origGetFrameStats = nullptr;
    }

    if (!g_origLastPresentCount && vtbl[17])
    {
        if (MH_CreateHook(vtbl[17], (void*)Hook_GetLastPresentCount,
                          (void**)&g_origLastPresentCount) == MH_OK &&
            MH_EnableHook(vtbl[17]) == MH_OK)
            Log::Info("%s: GetLastPresentCount hooked", tag);
        else
            g_origLastPresentCount = nullptr;
    }
}

void HookSwapChain(IDXGISwapChain* sc)
{
    if (!sc)
        return;

    InstallPresentHooks(*(void***)sc, "swapchain");

    ID3D11Device* dev = nullptr;
    if (SUCCEEDED(sc->GetDevice(__uuidof(ID3D11Device), (void**)&dev)) && dev)
    {
        ID3D11DeviceContext* ctx = nullptr;
        dev->GetImmediateContext(&ctx);
        if (ctx)
        {
            g_ctxVtbl = *(void***)ctx;
            if (Config::Get().skipDraws)
                InstallDrawHooks((void**)g_ctxVtbl, "swapchain-ctx");
            ctx->Release();
        }
        dev->Release();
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
        InstallPresentHooks(*(void***)sc, "global");
        sc->Release();
    } else {
        Log::Info("HookPresentGlobally: swapchain creation failed 0x%08X", hr);
    }

    if (ctx)
    {
        g_ctxVtbl = *(void***)ctx;
        if (Config::Get().skipDraws)
            InstallDrawHooks((void**)g_ctxVtbl, "global-ctx");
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
    for (int i = 0; i < 30 && !mod; ++i) {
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


// ---------------------------------------------------------------------------
//  entry
// ---------------------------------------------------------------------------
static bool IsCommitted(const void* addr, size_t len)
{
    BYTE* p   = (BYTE*)addr;
    BYTE* end = p + len;

    while (p < end)
    {
        MEMORY_BASIC_INFORMATION mbi = {};
        if (!VirtualQuery(p, &mbi, sizeof(mbi)))
            return false;
        if (mbi.State != MEM_COMMIT)
            return false;
        if (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS))
            return false;
        p = (BYTE*)mbi.BaseAddress + mbi.RegionSize;
    }
    return true;
}

static std::vector<std::vector<BYTE>> g_patchOrig;
static bool g_patchApplied = false;

static void ApplyPatches(bool apply)
{
    Config& c = Config::Get();
    BYTE* base = ModBase();
    if (!base)
        return;

    if (g_patchOrig.size() != c.patches.size())
        g_patchOrig.assign(c.patches.size(), {});

    for (size_t i = 0; i < c.patches.size(); ++i)
    {
        const PatchEntry& pe = c.patches[i];
        BYTE* a = base + pe.rva;

        if (!IsCommitted(a, (size_t)pe.len))
        {
            Log::Info("patch 0x%X: not committed", pe.rva);
            continue;
        }

        char before[160] = {};
        int  n = 0;
        for (int k = 0; k < pe.len && k < 16; ++k)
            n += sprintf_s(before + n, sizeof(before) - n, "%02X ", a[k]);

        DWORD old = 0;
        if (!VirtualProtect(a, (SIZE_T)pe.len, PAGE_EXECUTE_READWRITE, &old))
        {
            Log::Info("patch 0x%X: VirtualProtect failed %lu", pe.rva, GetLastError());
            continue;
        }

        if (apply)
        {
            if (g_patchOrig[i].empty())
                g_patchOrig[i].assign(a, a + pe.len);

            if (pe.bytes.empty())
                memset(a, 0x90, (size_t)pe.len);
            else
            {
                const size_t m = pe.bytes.size() < (size_t)pe.len ? pe.bytes.size() : (size_t)pe.len;
                memcpy(a, pe.bytes.data(), m);
                if (m < (size_t)pe.len)
                    memset(a + m, 0x90, (size_t)pe.len - m);
            }
            Log::Info("patch APPLY 0x%X len=%d  was: %s", pe.rva, pe.len, before);
        }
        else
        {
            if (!g_patchOrig[i].empty())
                memcpy(a, g_patchOrig[i].data(), (size_t)pe.len);
            Log::Info("patch RESTORE 0x%X len=%d", pe.rva, pe.len);
        }

        VirtualProtect(a, (SIZE_T)pe.len, old, &old);
        FlushInstructionCache(GetCurrentProcess(), a, (SIZE_T)pe.len);
    }

    g_patchApplied = apply;
}
} // namespace

// ---------------------------------------------------------------------------
//  entry
// ---------------------------------------------------------------------------
void Hooks::Init()
{
    {
        Config& hc = Config::Get();
        Log::Info("hotkeys: 0x%X=patch on, 0x%X=patch off, 0x%X=dump code, F10=module dump",
                  hc.hkPatchOn, hc.hkPatchOff, hc.hkDumpCode);
    }

    Log::Info("module base = %p", (void*)ModBase());

    if (Config::Get().targetFpsRva > 0 && Config::Get().targetFpsValue != 0 && ShouldWriteTargetFps())
    {
        Config& c = Config::Get();
        int* p = (int*)(ModBase() + c.targetFpsRva);
        if (IsCommitted(p, sizeof(int)))
        {
            const int old = *p;
            *p = c.targetFpsValue;
            Log::Info("init: targetFrameRate RVA 0x%X: %d -> %d", c.targetFpsRva, old, c.targetFpsValue);
        }
        else
        {
            Log::Info("init: targetFrameRate RVA 0x%X not committed (base=%p)",
                      c.targetFpsRva, (void*)ModBase());
        }
    }

    if (Config::Get().patchOnLoad)
        ApplyPatches(true);

    if (Config::Get().dumpOnly)
    {
        Log::Info("dump-only mode: hooks disabled, dumping module image");
        CreateThread(nullptr, 0, DumpOnlyThread, nullptr, 0, nullptr);
        CreateThread(nullptr, 0, HeartbeatThread, nullptr, 0, nullptr);
        return;
    }

    timeBeginPeriod(1);

    if (Config::Get().showOverlay)
        CreateThread(nullptr, 0, OverlayThread, nullptr, 0, nullptr);

    if (Config::Get().targetFpsThread && Config::Get().targetFpsValue != 0)
        CreateThread(nullptr, 0, FpsWriterThread, nullptr, 0, nullptr);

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

    CreateThread(nullptr, 0, HeartbeatThread, nullptr, 0, nullptr);
    CreateThread(nullptr, 0, StallWatchThread, nullptr, 0, nullptr);

    // one-shot xref scan once the game world is up
    CreateThread(nullptr, 0, AutoScanThread, nullptr, 0, nullptr);

}




























