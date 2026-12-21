#pragma once
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>

namespace taskman {

class DiagLogger {
public:
    static DiagLogger& Instance();

    bool Configure(bool enabled, const std::wstring& dir, DWORD* outError = nullptr);
    void Shutdown();

    bool IsEnabled() const { return enabled_.load(std::memory_order_acquire); }
    std::wstring LogDir() const;
    std::wstring LogFilePath() const;

    void AttachMainWindow(HWND hwnd);
    void OnUiPingAck();
    void SetActiveTab(int tab);

    void EnterStage(const char* stage);
    void LeaveStage();

    void Logf(const char* tag, const char* fmt, ...);

    uint64_t SlowRefreshThresholdMs() const { return slowThresholdMs_.load(std::memory_order_relaxed); }
    uint64_t StallThresholdMs() const { return stallThresholdMs_.load(std::memory_order_relaxed); }

    static double QpcToMs(int64_t startQpc, int64_t endQpc);
    static int64_t QpcNow();

private:
    DiagLogger() = default;
    ~DiagLogger();
    DiagLogger(const DiagLogger&) = delete;
    DiagLogger& operator=(const DiagLogger&) = delete;

    void StartWatchdogLocked();
    void StopWatchdog();
    void WatchdogProc();
    void WriteRawLineLocked(const char* tag, const char* msg);
    void RotateIfNeededLocked();
    static LONG WINAPI CrashExceptionFilter(EXCEPTION_POINTERS* ep);

    std::atomic<bool> enabled_{ false };
    std::atomic<HWND> hwnd_{ nullptr };
    std::atomic<int> activeTab_{ 0 };

    std::atomic<const char*> currentStage_{ nullptr };
    std::atomic<uint64_t> stageStartMs_{ 0 };
    std::atomic<uint64_t> lastHangReportMs_{ 0 };

    std::atomic<bool> pingInFlight_{ false };
    std::atomic<uint64_t> pingSentMs_{ 0 };
    std::atomic<uint64_t> lastPingTickMs_{ 0 };
    std::atomic<uint64_t> lastUiHangReportMs_{ 0 };

    std::atomic<uint64_t> stallThresholdMs_{ 300 };
    std::atomic<uint64_t> slowThresholdMs_{ 80 };

    mutable std::mutex mutex_;
    HANDLE hFile_ = INVALID_HANDLE_VALUE;
    std::wstring logDir_;
    std::wstring logFilePath_;
    std::wstring prevLogFilePath_;
    bool crashFilterInstalled_ = false;

    std::atomic<bool> stopWatchdog_{ false };
    HANDLE hStopEvent_ = nullptr;
    std::thread watchdogThread_;
};

class ScopedDiagStage {
public:
    explicit ScopedDiagStage(const char* stage)
        : active_(DiagLogger::Instance().IsEnabled()) {
        if (active_) {
            stage_ = stage;
            startMs_ = GetTickCount64();
            DiagLogger::Instance().EnterStage(stage);
        }
    }

    ~ScopedDiagStage() {
        if (active_) {
            uint64_t elapsed = GetTickCount64() - startMs_;
            DiagLogger::Instance().LeaveStage();
            if (elapsed >= DiagLogger::Instance().StallThresholdMs()) {
                DiagLogger::Instance().Logf("HANG_END", "stage=%s elapsedMs=%llu",
                                            stage_ ? stage_ : "unknown",
                                            static_cast<unsigned long long>(elapsed));
            }
        }
    }

    ScopedDiagStage(const ScopedDiagStage&) = delete;
    ScopedDiagStage& operator=(const ScopedDiagStage&) = delete;

private:
    bool active_ = false;
    const char* stage_ = nullptr;
    uint64_t startMs_ = 0;
};

} // namespace taskman
