#include "stdafx.h"
#include "globals.h"
#include "config.h"

namespace Config
{
    namespace
    {
        bool ReplaceIniValue(
            std::string& contents,
            std::string_view section,
            std::string_view key,
            std::string_view value
        )
        {
            bool inTargetSection = false;
            std::size_t lineStart = 0;

            while (lineStart < contents.size()) {
                const std::size_t newline = contents.find('\n', lineStart);
                std::size_t lineEnd = newline == std::string::npos ? contents.size() : newline;
                if (lineEnd > lineStart && contents[lineEnd - 1] == '\r')
                    --lineEnd;

                std::string_view line(contents.data() + lineStart, lineEnd - lineStart);
                const auto first = line.find_first_not_of(" \t");
                const auto last = line.find_last_not_of(" \t");
                const std::string_view trimmed = first == std::string_view::npos
                    ? std::string_view{}
                    : line.substr(first, last - first + 1);

                if (trimmed.size() >= 2 && trimmed.front() == '[' && trimmed.back() == ']') {
                    inTargetSection = trimmed.substr(1, trimmed.size() - 2) == section;
                }
                else if (inTargetSection) {
                    const auto equals = line.find('=');
                    if (equals != std::string_view::npos) {
                        std::string_view lineKey = line.substr(0, equals);
                        const auto keyFirst = lineKey.find_first_not_of(" \t");
                        const auto keyLast = lineKey.find_last_not_of(" \t");
                        lineKey = keyFirst == std::string_view::npos
                            ? std::string_view{}
                            : lineKey.substr(keyFirst, keyLast - keyFirst + 1);

                        if (lineKey == key) {
                            const std::size_t valueStart = lineStart + equals + 1;
                            contents.replace(valueStart, lineEnd - valueStart, std::format(" {}", value));
                            return true;
                        }
                    }
                }

                if (newline == std::string::npos)
                    break;
                lineStart = newline + 1;
            }

            LOG_ERROR("Config Save: Could not find [{}]: {}.", section, key);
            return false;
        }

        bool WriteCameraValues(std::string& contents, std::string_view section, const CameraValues& values)
        {
            return ReplaceIniValue(contents, section, "FOVOffset", std::format("{:.3f}", values.FOVOffset))
                && ReplaceIniValue(contents, section, "CameraDistanceOffset", std::format("{:.3f}", values.DistanceOffset))
                && ReplaceIniValue(contents, section, "HorizontalPositionOffset", std::format("{:.3f}", values.HorizontalOffset))
                && ReplaceIniValue(contents, section, "VerticalPositionOffset", std::format("{:.3f}", values.VerticalOffset));
        }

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

    bool SaveCameraSettings(
        const CameraValues& gameplay,
        bool kuUseGameplayValues,
        const CameraValues& ku,
        bool finisherUseGameplayValues,
        const CameraValues& finisher
    )
    {
        const std::filesystem::path configPath = FixPath / (FixName + ".ini");
        std::ifstream input(configPath, std::ios::binary | std::ios::ate);
        if (!input) {
            LOG_ERROR("Config Save: Could not open {} for reading.", configPath.string());
            return false;
        }

        const std::streampos end = input.tellg();
        if (end < 0) {
            LOG_ERROR("Config Save: Could not determine the size of {}.", configPath.string());
            return false;
        }

        std::string contents(static_cast<std::size_t>(end), '\0');
        input.seekg(0, std::ios::beg);
        if (!contents.empty())
            input.read(contents.data(), static_cast<std::streamsize>(contents.size()));
        if (!input && !contents.empty()) {
            LOG_ERROR("Config Save: Could not read {}.", configPath.string());
            return false;
        }

        if (!WriteCameraValues(contents, "Camera Adjustments", gameplay)
            || !ReplaceIniValue(contents, "Ku Attack Camera Adjustments", "UseGameplayValues", kuUseGameplayValues ? "true" : "false")
            || !WriteCameraValues(contents, "Ku Attack Camera Adjustments", ku)
            || !ReplaceIniValue(contents, "Finisher Camera Adjustments", "UseGameplayValues", finisherUseGameplayValues ? "true" : "false")
            || !WriteCameraValues(contents, "Finisher Camera Adjustments", finisher)) {
            LOG_ERROR("Config Save: INI structure is incomplete; the original file was not changed.");
            return false;
        }

        std::filesystem::path temporaryPath = configPath;
        temporaryPath += ".tmp";
        {
            std::ofstream output(temporaryPath, std::ios::binary | std::ios::trunc);
            if (!output) {
                LOG_ERROR("Config Save: Could not open temporary file {}.", temporaryPath.string());
                return false;
            }
            output.write(contents.data(), static_cast<std::streamsize>(contents.size()));
            output.flush();
            if (!output) {
                LOG_ERROR("Config Save: Could not write temporary file {}.", temporaryPath.string());
                output.close();
                std::error_code ignored;
                std::filesystem::remove(temporaryPath, ignored);
                return false;
            }
        }

        if (!MoveFileExW(
                temporaryPath.c_str(),
                configPath.c_str(),
                MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH
            )) {
            const auto replaceError = GetLastError();

            // Packaged MS Store / WinGDK installs can allow writing an existing
            // INI while denying the delete/rename permission required by
            // MoveFileEx. CopyFile overwrites the file contents without replacing
            // the directory entry and therefore works with that ACL model.
            if (!CopyFileW(temporaryPath.c_str(), configPath.c_str(), FALSE)) {
                const auto copyError = GetLastError();
                LOG_ERROR(
                    "Config Save: Could not replace or overwrite {}. Replace reason: {}. Overwrite reason: {}",
                    configPath.string(),
                    std::system_category().message(replaceError),
                    std::system_category().message(copyError)
                );
                std::error_code ignored;
                std::filesystem::remove(temporaryPath, ignored);
                return false;
            }

            LOG_WARN(
                "Config Save: Atomic replacement was unavailable ({}); saved using the WinGDK overwrite fallback.",
                std::system_category().message(replaceError)
            );
            std::error_code ignored;
            std::filesystem::remove(temporaryPath, ignored);
        }

        CameraFOVOffset = gameplay.FOVOffset;
        CameraDistanceOffset = gameplay.DistanceOffset;
        CameraHorizontalOffset = gameplay.HorizontalOffset;
        CameraVerticalOffset = gameplay.VerticalOffset;
        KuAttackUseGameplayValues = kuUseGameplayValues;
        KuAttackFOVOffset = ku.FOVOffset;
        KuAttackDistanceOffset = ku.DistanceOffset;
        KuAttackHorizontalOffset = ku.HorizontalOffset;
        KuAttackVerticalOffset = ku.VerticalOffset;
        FinisherUseGameplayValues = finisherUseGameplayValues;
        FinisherFOVOffset = finisher.FOVOffset;
        FinisherDistanceOffset = finisher.DistanceOffset;
        FinisherHorizontalOffset = finisher.HorizontalOffset;
        FinisherVerticalOffset = finisher.VerticalOffset;

        LOG_INFO("Config Save: Saved current runtime camera settings to {}.", configPath.string());
        return true;
    }
}
