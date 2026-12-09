#pragma once

#include <windows.h>
#include <string>
#include <vector>

struct PatchEntry {
    int rva = 0;                    // RVA inside the main module
    int len = 0;                    // bytes to overwrite
    std::vector<BYTE> bytes;        // empty = fill with 0x90
};

struct Config {
    bool  enabled            = true;

    // ---- render / frame pacing -------------------------------------------
    bool  disableVSync       = true;   // force Present sync = 0
    int   frameLimitFps      = 0;      // our own limiter, 0 = off
    int   renderEveryNFrames = 1;      // Present only every N calls
    bool  skipDraws          = false;  // drop draw calls on non-rendered frames
    bool  showOverlay        = true;   // own always-on-top fps window
    bool  enableGroupPacing  = false;  // fixed-step group pacing
    float fixedDeltaTime     = 0.001499f;
    int   groupSize          = 10;
    bool  forceDeltaTime     = false;  // write fixedDeltaTime into the Time struct
    double timeScale         = 1.0;    // scale the game clock (video's "2x flow")
    int    virtualFpsMul     = 1;      // repeat Present to inflate fps counters
    int    renderSkipEvery   = 0;      // patch engine render entry every N frames (0=off)

    // ---- memory lock (RVAs relative to the main module) ------------------
    int              targetFpsRva = 0;      // Application.targetFrameRate (single int)
    std::vector<int> targetFpsOffsets;      // int32 candidates
    int              targetFpsValue = 0;    // 0 = probe only, -1 = unlimited
    std::vector<int> deltaTimeOffsets;      // float candidates
    float            deltaTimeValue = 0.0f; // 0 = probe only
    int              probeInterval  = 60;   // log every N Present calls
    bool             writeEveryFrame = true;
    bool             targetFpsThread = false;  // continuous high-frequency writer

    // ---- code patches -----------------------------------------------------
    std::vector<PatchEntry> patches;        // NOP these code ranges at load
    std::wstring            dumpModule;     // dump this loaded module's image
    bool                    dumpOnly = false; // no hooks, only dump
    bool                    patchOnLoad = false;
    bool                    autoXref = false;
    std::vector<int>        dumpCodeRvas;
    int                     hkPatchOn  = 0x76;  // F7
    int                     hkPatchOff = 0x77;  // F8
    int                     hkDumpCode = 0x78;  // F9
    int                     hkThrottle = 0x75;  // F6  renderEveryN cycle
    int                     hkFrameLimit = 0x76;// F7  frameLimitFps cycle
    int                     hkSkipDraws = 0x74; // F5  toggle draw skip

    // ---- legacy (keeps old ini files loading) ----------------------------
    bool  unlockFrameRate    = false;

    static Config& Get();
    void Load();
};

extern wchar_t g_iniPath[MAX_PATH];




