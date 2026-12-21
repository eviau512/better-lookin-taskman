#include "diag_logger.h"
#include "build_version.h"
#include "format_util.h"
#include "../resource.h"
#include <shlobj.h>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace taskman {
namespace {

constexpr uint64_t kMaxLogBytes = 2ULL * 1024ULL * 1024ULL; // 2 MB per file (cur + prev = 4 MB max)

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()),
                                nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()),
                        &out[0], n, nullptr, nullptr);
    return out;
}

double QpcFreqMsInv() {
    static const double inv = []() -> double {
        LARGE_INTEGER freq{};
        if (QueryPerformanceFrequency(&freq) && freq.QuadPart > 0) {
            return 1000.0 / static_cast<double>(freq.QuadPart);
        }
        return 0.0;
    }();
    return inv;
}

LPTOP_LEVEL_EXCEPTION_FILTER g_prevCrashFilter = nullptr;

} // namespace

DiagLogger& DiagLogger::Instance() {
    static DiagLogger inst;
    return inst;
}

DiagLogger::~DiagLogger() {
    Shutdown();
}

int64_t DiagLogger::QpcNow() {
    LARGE_INTEGER li{};
    QueryPerformanceCounter(&li);
    return li.QuadPart;
}

double DiagLogger::QpcToMs(int64_t startQpc, int64_t endQpc) {
    if (endQpc <= startQpc) return 0.0;
    return static_cast<double>(endQpc - startQpc) * QpcFreqMsInv();
}

std::wstring DiagLogger::LogDir() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return logDir_;
}

std::wstring DiagLogger::LogFilePath() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return logFilePath_;
}

void DiagLogger::AttachMainWindow(HWND hwnd) {
    hwnd_.store(hwnd, std::memory_order_release);
}

void DiagLogger::OnUiPingAck() {
    pingInFlight_.store(false, std::memory_order_release);
    lastUiHangReportMs_.store(0, std::memory_order_relaxed);
}

void DiagLogger::SetActiveTab(int tab) {
    activeTab_.store(tab, std::memory_order_relaxed);
}

void DiagLogger::EnterStage(const char* stage) {
    stageStartMs_.store(GetTickCount64(), std::memory_order_relaxed);
    lastHangReportMs_.store(0, std::memory_order_relaxed);
    currentStage_.store(stage, std::memory_order_release);
}

void DiagLogger::LeaveStage() {
    currentStage_.store(nullptr, std::memory_order_release);
    stageStartMs_.store(0, std::memory_order_relaxed);
    lastHangReportMs_.store(0, std::memory_order_relaxed);
}

LONG WINAPI DiagLogger::CrashExceptionFilter(EXCEPTION_POINTERS* ep) {
    auto& inst = DiagLogger::Instance();
    if (inst.IsEnabled() && ep && ep->ExceptionRecord) {
        inst.Logf("CRASH", "Unhandled exception code=0x%08lX addr=%p tab=%d stage=%s",
                  ep->ExceptionRecord->ExceptionCode,
                  ep->ExceptionRecord->ExceptionAddress,
                  inst.activeTab_.load(std::memory_order_relaxed),
                  inst.currentStage_.load(std::memory_order_acquire)
                      ? inst.currentStage_.load(std::memory_order_acquire)
                      : "idle");
    }
    if (g_prevCrashFilter) return g_prevCrashFilter(ep);
    return EXCEPTION_CONTINUE_SEARCH;
}

bool DiagLogger::Configure(bool enabled, const std::wstring& dir, DWORD* outError) {
    if (outError) *outError = ERROR_SUCCESS;

    if (!enabled || dir.empty()) {
        Shutdown();
        return true;
    }

    // Optional threshold override for automated deterministic verification
    uint64_t stallMs = 300;
    uint64_t slowMs = 80;
    wchar_t envBuf[64] = {};
    if (GetEnvironmentVariableW(L"TASKMGR_ENH_DIAG_STALL_MS", envBuf, ARRAYSIZE(envBuf)) > 0) {
        unsigned long v = wcstoul(envBuf, nullptr, 10);
        if (v >= 1 && v <= 60000) {
            stallMs = static_cast<uint64_t>(v);
            slowMs = v < slowMs ? static_cast<uint64_t>(v) : slowMs;
        }
    }
    stallThresholdMs_.store(stallMs, std::memory_order_relaxed);
    slowThresholdMs_.store(slowMs, std::memory_order_relaxed);

    // Ensure target directory exists (strictly user-specified directory, never defaults to C:)
    std::wstring cleanDir = dir;
    while (cleanDir.size() > 3 && (cleanDir.back() == L'\\' || cleanDir.back() == L'/')) {
        cleanDir.pop_back();
    }
    int mkRes = SHCreateDirectoryExW(nullptr, cleanDir.c_str(), nullptr);
    if (mkRes != ERROR_SUCCESS && mkRes != ERROR_ALREADY_EXISTS && mkRes != ERROR_FILE_EXISTS) {
        if (outError) *outError = static_cast<DWORD>(mkRes);
        return false;
    }

    std::wstring filePath = cleanDir;
    if (filePath.back() != L'\\' && filePath.back() != L'/') filePath += L'\\';
    std::wstring prevPath = filePath + L"TaskmgrEnhanced_diag.prev.log";
    filePath += L"TaskmgrEnhanced_diag.log";

    HANDLE hNew = CreateFileW(
        filePath.c_str(),
        FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (hNew == INVALID_HANDLE_VALUE) {
        if (outError) *outError = GetLastError();
        return false;
    }

    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (hFile_ != INVALID_HANDLE_VALUE) {
            if (hFile_ != hNew) {
                WriteRawLineLocked("STOP", "Reconfiguring diagnostic log directory");
                CloseHandle(hFile_);
            }
        }
        hFile_ = hNew;
        logDir_ = cleanDir;
        logFilePath_ = filePath;
        prevLogFilePath_ = prevPath;
        RotateIfNeededLocked();

        if (!crashFilterInstalled_) {
            g_prevCrashFilter = SetUnhandledExceptionFilter(CrashExceptionFilter);
            crashFilterInstalled_ = true;
        }

        std::string dirUtf8 = WideToUtf8(cleanDir);
        char header[1024] = {};
        std::snprintf(header, sizeof(header),
                      "build=%s pid=%lu elevated=%d stallMs=%llu slowMs=%llu dir=\"%s\"",
                      APP_BUILD_TAG_A,
                      static_cast<unsigned long>(GetCurrentProcessId()),
                      IsCurrentProcessElevated() ? 1 : 0,
                      static_cast<unsigned long long>(stallMs),
                      static_cast<unsigned long long>(slowMs),
                      dirUtf8.c_str());
        WriteRawLineLocked("START", header);
        enabled_.store(true, std::memory_order_release);
        StartWatchdogLocked();
    }
    return true;
}

void DiagLogger::StartWatchdogLocked() {
    if (watchdogThread_.joinable()) return;
    stopWatchdog_.store(false, std::memory_order_release);
    if (!hStopEvent_) {
        hStopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    } else {
        ResetEvent(hStopEvent_);
    }
    pingInFlight_.store(false, std::memory_order_relaxed);
    lastPingTickMs_.store(GetTickCount64(), std::memory_order_relaxed);
    watchdogThread_ = std::thread([this]() { WatchdogProc(); });
}

void DiagLogger::StopWatchdog() {
    stopWatchdog_.store(true, std::memory_order_release);
    if (hStopEvent_) SetEvent(hStopEvent_);
    if (watchdogThread_.joinable()) {
        watchdogThread_.join();
    }
    if (hStopEvent_) {
        CloseHandle(hStopEvent_);
        hStopEvent_ = nullptr;
    }
}

void DiagLogger::Shutdown() {
    bool wasEnabled = enabled_.exchange(false, std::memory_order_acq_rel);
    StopWatchdog();
    std::lock_guard<std::mutex> lk(mutex_);
    if (hFile_ != INVALID_HANDLE_VALUE) {
        if (wasEnabled) {
            WriteRawLineLocked("STOP", "Diagnostic logging stopped");
        }
        CloseHandle(hFile_);
        hFile_ = INVALID_HANDLE_VALUE;
    }
    LeaveStage();
    pingInFlight_.store(false, std::memory_order_relaxed);
}

void DiagLogger::RotateIfNeededLocked() {
    if (hFile_ == INVALID_HANDLE_VALUE || logFilePath_.empty() || prevLogFilePath_.empty()) return;
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(hFile_, &sz)) return;
    if (static_cast<uint64_t>(sz.QuadPart) < kMaxLogBytes) return;

    CloseHandle(hFile_);
    hFile_ = INVALID_HANDLE_VALUE;
    MoveFileExW(logFilePath_.c_str(), prevLogFilePath_.c_str(), MOVEFILE_REPLACE_EXISTING);
    hFile_ = CreateFileW(
        logFilePath_.c_str(),
        FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
}

void DiagLogger::WriteRawLineLocked(const char* tag, const char* msg) {
    if (hFile_ == INVALID_HANDLE_VALUE) return;
    RotateIfNeededLocked();
    if (hFile_ == INVALID_HANDLE_VALUE) return;

    SYSTEMTIME st{};
    GetLocalTime(&st);
    char line[2048] = {};
    int n = std::snprintf(line, sizeof(line),
                          "%04u-%02u-%02u %02u:%02u:%02u.%03u [%s] %s\r\n",
                          st.wYear, st.wMonth, st.wDay,
                          st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
                          tag ? tag : "INFO",
                          msg ? msg : "");
    if (n > 0) {
        DWORD toWrite = static_cast<DWORD>((std::min)(n, static_cast<int>(sizeof(line) - 1)));
        DWORD written = 0;
        WriteFile(hFile_, line, toWrite, &written, nullptr);
    }
}

void DiagLogger::Logf(const char* tag, const char* fmt, ...) {
    if (!enabled_.load(std::memory_order_acquire)) return;
    char msg[1536] = {};
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(msg, sizeof(msg), fmt, args);
    va_end(args);

    std::lock_guard<std::mutex> lk(mutex_);
    if (hFile_ != INVALID_HANDLE_VALUE) {
        WriteRawLineLocked(tag, msg);
    }
}

void DiagLogger::WatchdogProc() {
    while (!stopWatchdog_.load(std::memory_order_acquire)) {
        if (hStopEvent_) {
            if (WaitForSingleObject(hStopEvent_, 150) == WAIT_OBJECT_0) break;
        } else {
            Sleep(150);
        }
        if (stopWatchdog_.load(std::memory_order_acquire)) break;
        if (!enabled_.load(std::memory_order_acquire)) continue;

        uint64_t now = GetTickCount64();
        uint64_t stallMs = stallThresholdMs_.load(std::memory_order_relaxed);
        int tab = activeTab_.load(std::memory_order_relaxed);

        // 1. Check active scoped stage duration
        const char* st = currentStage_.load(std::memory_order_acquire);
        uint64_t startMs = stageStartMs_.load(std::memory_order_relaxed);
        if (st && startMs > 0 && now >= startMs) {
            uint64_t elapsed = now - startMs;
            uint64_t lastRep = lastHangReportMs_.load(std::memory_order_relaxed);
            if (elapsed >= stallMs && (lastRep == 0 || now - lastRep >= 1000ULL)) {
                lastHangReportMs_.store(now, std::memory_order_relaxed);
                Logf("HANG", "stage=%s tab=%d elapsedMs=%llu",
                     st, tab, static_cast<unsigned long long>(elapsed));
            }
        }

        // 2. Heartbeat ping to UI message loop
        HWND hwnd = hwnd_.load(std::memory_order_acquire);
        if (hwnd && IsWindow(hwnd)) {
            if (!pingInFlight_.load(std::memory_order_acquire)) {
                if (now - lastPingTickMs_.load(std::memory_order_relaxed) >= 500ULL) {
                    pingSentMs_.store(now, std::memory_order_relaxed);
                    lastPingTickMs_.store(now, std::memory_order_relaxed);
                    pingInFlight_.store(true, std::memory_order_release);
                    PostMessageW(hwnd, WM_APP_DIAG_PING, 0, 0);
                }
            } else {
                uint64_t sent = pingSentMs_.load(std::memory_order_relaxed);
                uint64_t waitMs = (now >= sent) ? (now - sent) : 0;
                uint64_t lastRep = lastUiHangReportMs_.load(std::memory_order_relaxed);
                if (waitMs >= stallMs && (lastRep == 0 || now - lastRep >= 1000ULL)) {
                    lastUiHangReportMs_.store(now, std::memory_order_relaxed);
                    const char* curStage = currentStage_.load(std::memory_order_acquire);
                    Logf("UI_UNRESPONSIVE", "waitMs=%llu stage=%s tab=%d",
                         static_cast<unsigned long long>(waitMs),
                         curStage ? curStage : "msg_loop",
                         tab);
                }
            }
        }
    }
}

} // namespace taskman
