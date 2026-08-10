#pragma once

namespace Logger
{
    uint32_t GetModuleTimestamp(void* module);
    std::filesystem::path GetModulePath(HMODULE module);
    bool Enabled();
    void Log(std::string_view level, std::string_view msg);
    void Init();
    void Shutdown();
}

// The Enabled() gate keeps the format arguments from being evaluated once the
// log file is closed or has reached its size limit.
#define LOG_INFO(fmt, ...)  do { if (Logger::Enabled()) Logger::Log("Info",  std::format(fmt, ##__VA_ARGS__)); } while (0)
#define LOG_WARN(fmt, ...)  do { if (Logger::Enabled()) Logger::Log("Warn",  std::format(fmt, ##__VA_ARGS__)); } while (0)
#define LOG_ERROR(fmt, ...) do { if (Logger::Enabled()) Logger::Log("Error", std::format(fmt, ##__VA_ARGS__)); } while (0)

#ifdef _DEBUG
    #define LOG_DEBUG(fmt, ...) do { if (Logger::Enabled()) Logger::Log("Debug", std::format(fmt, ##__VA_ARGS__)); } while (0)
#else
    #define LOG_DEBUG(fmt, ...) do {} while(0)
#endif