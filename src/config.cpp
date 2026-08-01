#include "stdafx.h"
#include "globals.h"
#include "config.h"

namespace Config
{
    void Init()
    {
        std::string configPath = (FixPath / (FixName + ".ini")).string();
        mINI::INIFile file(configPath);
        mINI::INIStructure ini;

        if (!file.read(ini)) {
            const auto err = GetLastError();
            AllocConsole();
            FILE* dummy = nullptr;
            freopen_s(&dummy, "CONOUT$", "w", stderr);
            std::cerr << "Fatal Error: " << FixName << ": Could not locate config file.\nMake sure " << FixName << ".ini is located in " << FixPath.string() << "\nReason: " << std::system_category().message(err) << std::endl;
            LOG_ERROR("Could not locate config file. Make sure {}.ini is located in {}. Reason: {}", FixName, FixPath.string(), std::system_category().message(err));
            Logger::Shutdown();
            FreeLibraryAndExitThread(ThisModule, 1);
        }

        LOG_INFO("Config File: {}", configPath);

        for (auto* item : Registry())
            item->Parse(ini);

        LOG_INFO("----------");
    }
}