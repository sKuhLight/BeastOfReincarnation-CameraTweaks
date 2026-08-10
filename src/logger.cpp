#include "stdafx.h"
#include "globals.h"
#include "logger.h"

namespace Logger
{
    static std::ofstream logFile;
    static std::mutex logMutex;
    static std::atomic<bool> logOpen = false;
    static std::atomic<std::streamoff> bytesWritten = 0;
    static constexpr std::streamoff maxSize = 1 * 1024 * 1024;
    static constexpr ULONGLONG flushIntervalMs = 1000;
    static ULONGLONG lastFlush = 0; // guarded by logMutex

    uint32_t GetModuleTimestamp(void* module)
    {
        const auto* dosHeader = reinterpret_cast<PIMAGE_DOS_HEADER>(module);
        const auto* ntHeaders = reinterpret_cast<PIMAGE_NT_HEADERS>(reinterpret_cast<std::uint8_t*>(module) + dosHeader->e_lfanew);
        return ntHeaders->FileHeader.TimeDateStamp;
    }

    std::filesystem::path GetModulePath(HMODULE module)
    {
        WCHAR path[MAX_PATH] = {0};
        DWORD len = GetModuleFileNameW(module, path, MAX_PATH);
        if (len == 0 || len == MAX_PATH) {
            // len == MAX_PATH means possible truncation on older Windows; treat both as failure.
            LOG_ERROR("GetModulePath: GetModuleFileNameW failed (error {})", GetLastError());
            return {};
        }
        return std::filesystem::path(path);
    }

    bool Enabled()
    {
        return logOpen.load(std::memory_order_relaxed)
            && bytesWritten.load(std::memory_order_relaxed) < maxSize;
    }

    void Log(std::string_view level, std::string_view msg)
    {
        std::lock_guard<std::mutex> lock(logMutex);

        if (!logFile.is_open()) return;
        if (bytesWritten.load(std::memory_order_relaxed) >= maxSize) return;

        SYSTEMTIME st;
        GetLocalTime(&st);

        std::string line = std::format("[{:04d}-{:02d}-{:02d} {:02d}:{:02d}:{:02d}] [{}] {}\n", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, level, msg);
        const std::streamoff total = bytesWritten.fetch_add(
            static_cast<std::streamoff>(line.size()),
            std::memory_order_relaxed
        ) + static_cast<std::streamoff>(line.size());
        logFile << line;

        if (total >= maxSize) {
            logFile << std::format("[{:04d}-{:02d}-{:02d} {:02d}:{:02d}:{:02d}] [Warn] Log size limit (1MB) reached, stopping all logging.\n", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
            logFile.flush();
            return;
        }

        // Info lines stay buffered; warnings, errors, and a coarse timer force
        // them out so a crash loses at most about a second of context. The
        // previous per-line flush cost a WriteFile on the game thread for
        // every message.
        const ULONGLONG now = GetTickCount64();
        if (level != "Info" || now - lastFlush >= flushIntervalMs) {
            logFile.flush();
            lastFlush = now;
        }
    }

    void Init()
    {
        const std::filesystem::path logPath = ExePath / (FixName + ".log");
        logFile.open(logPath, std::ios::trunc);

        if (!logFile.is_open()) {
            const auto err = GetLastError();
            AllocConsole();
            FILE* dummy = nullptr;
            freopen_s(&dummy, "CONOUT$", "w", stderr);
            std::cerr << "Fatal Error: " << FixName << ": Failed to open log file: " << logPath.string() << "\nReason: " << std::system_category().message(err) << std::endl;
            FreeLibraryAndExitThread(ThisModule, 1);
        }

        logOpen = true;

        LOG_INFO("----------");
        LOG_INFO("{} v{}", FixName, FixVersion);
        LOG_INFO("Build Date: {} {}", __DATE__, __TIME__);
        LOG_INFO("----------");
        LOG_INFO("Log File: {}", logPath.string());
        LOG_INFO("----------");
        LOG_INFO("Module Name: {}", ExeName);
        LOG_INFO("Module Path: {}", ExePath.string());
        LOG_INFO("Module Address: 0x{:x}", reinterpret_cast<uintptr_t>(ExeModule));
        LOG_INFO("Module Timestamp: {:d}", GetModuleTimestamp(ExeModule));
        LOG_INFO("----------");
    }

    void Shutdown()
    {
        std::lock_guard<std::mutex> lock(logMutex);

        logOpen = false;
        if (logFile.is_open()) {
            logFile.flush();
            logFile.close();
        }
    }
}