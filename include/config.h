#pragma once

#include <windows.h>

struct Config {
    bool  enabled          = true;
    float fixedDeltaTime   = 0.001499f;  // 固定逻辑步长（秒）
    int   groupSize        = 10;         // 每 N 帧为一组
    int   renderEveryNFrames = 10;       // 每 N 个逻辑帧才真正 Present 一次
    bool  unlockFrameRate  = true;       // hook Application.targetFrameRate -> -1
    bool  disableVSync     = true;       // Present sync 强制 0

    static Config& Get();
    void Load();
};

extern wchar_t g_iniPath[MAX_PATH];
