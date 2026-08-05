#include "stdafx.h"
#include "globals.h"
#include "config.h"

namespace Config
{
    namespace
    {
        bool ReadConfig(bool fatalOnFailure)
        {
            const std::string configPath = (FixPath / (FixName + ".ini")).string();
            mINI::INIFile file(configPath);
            mINI::INIStructure ini;

            if (!file.read(ini)) {
                const auto err = GetLastError();
                if (!fatalOnFailure) {
                    LOG_ERROR(
                        "Config Hot Reload: Could not read {}. Keeping the current runtime values. Reason: {}",
                        configPath,
                        std::system_category().message(err)
                    );
                    return false;
                }

                AllocConsole();
                FILE* dummy = nullptr;
                freopen_s(&dummy, "CONOUT$", "w", stderr);
                std::cerr << "Fatal Error: " << FixName << ": Could not locate config file.\nMake sure " << FixName << ".ini is located in " << FixPath.string() << "\nReason: " << std::system_category().message(err) << std::endl;
                LOG_ERROR("Could not locate config file. Make sure {}.ini is located in {}. Reason: {}", FixName, FixPath.string(), std::system_category().message(err));
                Logger::Shutdown();
                FreeLibraryAndExitThread(ThisModule, 1);
            }

            const bool consoleWasEnabled = EnableConsole.Get();
            LOG_INFO("Config File: {}", configPath);

            for (auto* item : Registry())
                item->Parse(ini);

            if (!fatalOnFailure && consoleWasEnabled != EnableConsole.Get()) {
                LOG_WARN(
                    "Config Hot Reload: [Developer Console] changes require a game restart."
                );
            }

            LOG_INFO("----------");
            return true;
        }
    }

    void Init()
    {
        (void)ReadConfig(true);
    }

    bool Reload()
    {
        LOG_INFO("Config Hot Reload: Reloading INI...");
        const bool reloaded = ReadConfig(false);
        if (reloaded)
            LOG_INFO("Config Hot Reload: INI reloaded successfully.");
        return reloaded;
    }
}
