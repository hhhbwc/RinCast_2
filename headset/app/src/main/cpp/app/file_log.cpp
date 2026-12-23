#include "file_log.h"

#include <android/log.h>

#include <atomic>
#include <cstdio>
#include <ctime>
#include <mutex>
#include <string>

#include "rc/platform.h"

namespace rv {
namespace {

// Two files of this size at most: rincast-hmd.log and rincast-hmd.log.old.
constexpr size_t kRotateBytes = 8 * 1024 * 1024;

std::mutex g_mutex;
std::FILE* g_file = nullptr;
std::string g_path;
std::string g_prevPath;  // the previous run's log, moved aside at startup
std::string g_runId;     // "YYYYMMDD-HHMMSS" at StartFileLog
size_t g_written = 0;
std::atomic<uint32_t> g_generation{0};

const char* LevelTag(rc::LogLevel level) {
    switch (level) {
        case rc::LogLevel::Debug: return "D";
        case rc::LogLevel::Info: return "I";
        case rc::LogLevel::Warn: return "W";
        case rc::LogLevel::Error: return "E";
    }
    return "?";
}

android_LogPriority Prio(rc::LogLevel level) {
    switch (level) {
        case rc::LogLevel::Debug: return ANDROID_LOG_DEBUG;
        case rc::LogLevel::Info: return ANDROID_LOG_INFO;
        case rc::LogLevel::Warn: return ANDROID_LOG_WARN;
        case rc::LogLevel::Error: return ANDROID_LOG_ERROR;
    }
    return ANDROID_LOG_INFO;
}

void Stamp(char* out, size_t size) {
    timespec ts{};
    clock_gettime(CLOCK_REALTIME, &ts);
    tm local{};
    localtime_r(&ts.tv_sec, &local);
    std::snprintf(out, size, "%04d-%02d-%02d %02d:%02d:%02d.%03d", local.tm_year + 1900,
                  local.tm_mon + 1, local.tm_mday, local.tm_hour, local.tm_min, local.tm_sec,
                  int(ts.tv_nsec / 1000000));
}

void WriteHeaderLocked() {
    char stamp[40];
    Stamp(stamp, sizeof(stamp));
    std::fprintf(g_file, "=== RinCast headset log started %s ===\n", stamp);
    std::fflush(g_file);
}

// A fresh session moves the previous log to .old instead of appending, so the
// file a tester pulls always starts at a session boundary.
void RotateLocked() {
    std::fclose(g_file);
    g_file = nullptr;
    const std::string old = g_path + ".old";
    std::remove(old.c_str());
    std::rename(g_path.c_str(), old.c_str());
    g_file = std::fopen(g_path.c_str(), "a");
    g_written = 0;
    g_generation.fetch_add(1, std::memory_order_release);
    if (g_file) WriteHeaderLocked();
}

void Sink(rc::LogLevel level, const char* message) {
    const char* msg = message ? message : "";
    std::lock_guard lock(g_mutex);
    if (g_file) {
        char stamp[40];
        Stamp(stamp, sizeof(stamp));
        const int n = std::fprintf(g_file, "[%s] [%s] %s\n", stamp, LevelTag(level), msg);
        if (n > 0) g_written += size_t(n);
        std::fflush(g_file);  // crash evidence beats write throughput here
        if (g_written >= kRotateBytes) RotateLocked();
    }
    __android_log_write(Prio(level), "RinCast", msg);
}

}  // namespace

void StartFileLog(const std::string& dir) {
    std::unique_lock lock(g_mutex);
    if (g_file) return;
    g_path = dir + "/rincast-hmd.log";
    g_prevPath = g_path + ".old";
    std::remove(g_prevPath.c_str());
    std::rename(g_path.c_str(), g_prevPath.c_str());  // fine when there is no previous log
    const time_t now = std::time(nullptr);
    tm local{};
    localtime_r(&now, &local);
    char stamp[32];
    std::strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &local);
    g_runId = stamp;
    g_file = std::fopen(g_path.c_str(), "a");
    if (!g_file) {
        g_path.clear();
        return;  // keep the default sink rather than losing output entirely
    }
    WriteHeaderLocked();
    lock.unlock();
    rc::SetLogSink(&Sink);
}

std::string FileLogPath() {
    std::lock_guard lock(g_mutex);
    return g_file ? g_path : std::string();
}

std::string FileLogPrevPath() {
    std::lock_guard lock(g_mutex);
    return g_prevPath;
}

std::string FileLogRunId() {
    std::lock_guard lock(g_mutex);
    return g_runId;
}

uint32_t FileLogGeneration() {
    return g_generation.load(std::memory_order_acquire);
}

}  // namespace rv
