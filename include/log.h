#pragma once

namespace Log {
    void Init();
    void Info(const char* fmt, ...);
    void Close();
}
