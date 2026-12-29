#pragma once

#include <cstdio>
#include <cstdarg>
#include <mutex>
#include <string>
#include <windows.h>

namespace ss {

class Logger {
public:
    static Logger& Instance() {
        static Logger inst;
        return inst;
    }

    void Init(const wchar_t* path = nullptr) {
        std::lock_guard<std::mutex> lock(mtx_);
        if (fp_) return;
        wchar_t buf[MAX_PATH] = {};
        if (path && path[0]) {
            wcsncpy_s(buf, path, _TRUNCATE);
        } else {
            DWORD len = GetEnvironmentVariableW(L"SINKING_STAR_MOD_LOG", buf, MAX_PATH);
            if (len == 0 || len >= MAX_PATH) {
                GetTempPathW(MAX_PATH, buf);
                wcsncat_s(buf, L"sinking_star_mod.log", _TRUNCATE);
            }
        }
        fp_ = _wfopen(buf, L"w");
        if (fp_) {
            setvbuf(fp_, nullptr, _IONBF, 0);
        }
    }

    void Log(const char* level, const char* fmt, ...) {
        std::lock_guard<std::mutex> lock(mtx_);
        if (!fp_) return;
        SYSTEMTIME st;
        GetLocalTime(&st);
        std::fprintf(fp_, "[%02u:%02u:%02u.%03u][%s] ",
                     st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, level);
        va_list ap;
        va_start(ap, fmt);
        std::vfprintf(fp_, fmt, ap);
        va_end(ap);
        std::fputc('\n', fp_);
        std::fflush(fp_);
    }

    void Close() {
        std::lock_guard<std::mutex> lock(mtx_);
        if (fp_) {
            std::fclose(fp_);
            fp_ = nullptr;
        }
    }

private:
    std::mutex mtx_;
    FILE* fp_ = nullptr;
};

#define SS_LOG_INFO(fmt, ...)  ::ss::Logger::Instance().Log("INFO", fmt, ##__VA_ARGS__)
#define SS_LOG_WARN(fmt, ...)  ::ss::Logger::Instance().Log("WARN", fmt, ##__VA_ARGS__)
#define SS_LOG_ERR(fmt, ...)   ::ss::Logger::Instance().Log("ERR",  fmt, ##__VA_ARGS__)

} // namespace ss
