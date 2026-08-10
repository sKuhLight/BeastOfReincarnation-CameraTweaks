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

        bool IniSectionExists(const std::string& contents, std::string_view section)
        {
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

                // Deliberately case-sensitive like ReplaceIniValue: a hand-edited
                // header in the wrong case gets a correctly-cased section
                // appended (mINI merges duplicates on read), whereas skipping the
                // append would make every ReplaceIniValue call fail.
                if (trimmed.size() >= 2 && trimmed.front() == '[' && trimmed.back() == ']'
                    && trimmed.substr(1, trimmed.size() - 2) == section)
                    return true;

                if (newline == std::string::npos)
                    break;
                lineStart = newline + 1;
            }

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

    bool SaveCameraSettings(const CameraSaveState& state)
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

        // INIs from versions before these profiles lack their sections; append
        // them with skeleton values so the save below can fill them in.
        const auto appendMissingSection = [&contents](
            std::string_view section,
            std::string_view description,
            std::initializer_list<std::string_view> extraLines
        ) {
            if (IniSectionExists(contents, std::string(section)))
                return;

            const std::string_view eol = contents.find("\r\n") != std::string::npos ? "\r\n" : "\n";
            if (!contents.empty() && contents.back() != '\n')
                contents.append(eol);

            const auto appendLine = [&](std::string_view line) {
                contents.append(line);
                contents.append(eol);
            };
            appendLine("");
            contents.append("[").append(section).append("]");
            contents.append(eol);
            appendLine(description);
            appendLine("Enabled = true");
            appendLine("; When true, this profile uses the current gameplay values.");
            appendLine("UseGameplayValues = true");
            appendLine("FOVOffset = 0.0");
            appendLine("CameraDistanceOffset = 0.0");
            appendLine("HorizontalPositionOffset = 0.0");
            appendLine("VerticalPositionOffset = 0.0");
            for (const std::string_view line : extraLines)
                appendLine(line);
            LOG_INFO("Config Save: Added the missing [{}] section.", section);
        };
        appendMissingSection(
            "Combat Camera Adjustments",
            "; Applies to the gameplay camera while the player is in battle.",
            {
                "; Seconds to blend between exploration and combat values (0 = instant).",
                "TransitionTime = 0.75",
            }
        );
        appendMissingSection(
            "Vehicle Camera Adjustments",
            "; Applies while the player is inside the vehicle's interior.",
            {}
        );
        appendMissingSection(
            "Obstructed Camera Adjustments",
            "; Applies while camera collision is pushing the camera closer.",
            {
                "; Seconds to blend in and out of the obstructed values (0 = instant).",
                "TransitionTime = 0.5",
            }
        );

        const auto writeProfile = [&contents](std::string_view section, const CameraProfileState& profile) {
            return ReplaceIniValue(contents, section, "UseGameplayValues", profile.UseGameplayValues ? "true" : "false")
                && WriteCameraValues(contents, section, profile.Values);
        };
        if (!WriteCameraValues(contents, "Camera Adjustments", state.Gameplay)
            || !writeProfile("Combat Camera Adjustments", state.Combat)
            || !writeProfile("Vehicle Camera Adjustments", state.Vehicle)
            || !writeProfile("Obstructed Camera Adjustments", state.Obstructed)
            || !writeProfile("Ku Attack Camera Adjustments", state.KuAttack)
            || !writeProfile("Finisher Camera Adjustments", state.Finisher)) {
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

        CameraFOVOffset = state.Gameplay.FOVOffset;
        CameraDistanceOffset = state.Gameplay.DistanceOffset;
        CameraHorizontalOffset = state.Gameplay.HorizontalOffset;
        CameraVerticalOffset = state.Gameplay.VerticalOffset;
        CombatUseGameplayValues = state.Combat.UseGameplayValues;
        CombatFOVOffset = state.Combat.Values.FOVOffset;
        CombatDistanceOffset = state.Combat.Values.DistanceOffset;
        CombatHorizontalOffset = state.Combat.Values.HorizontalOffset;
        CombatVerticalOffset = state.Combat.Values.VerticalOffset;
        VehicleUseGameplayValues = state.Vehicle.UseGameplayValues;
        VehicleFOVOffset = state.Vehicle.Values.FOVOffset;
        VehicleDistanceOffset = state.Vehicle.Values.DistanceOffset;
        VehicleHorizontalOffset = state.Vehicle.Values.HorizontalOffset;
        VehicleVerticalOffset = state.Vehicle.Values.VerticalOffset;
        ObstructedUseGameplayValues = state.Obstructed.UseGameplayValues;
        ObstructedFOVOffset = state.Obstructed.Values.FOVOffset;
        ObstructedDistanceOffset = state.Obstructed.Values.DistanceOffset;
        ObstructedHorizontalOffset = state.Obstructed.Values.HorizontalOffset;
        ObstructedVerticalOffset = state.Obstructed.Values.VerticalOffset;
        KuAttackUseGameplayValues = state.KuAttack.UseGameplayValues;
        KuAttackFOVOffset = state.KuAttack.Values.FOVOffset;
        KuAttackDistanceOffset = state.KuAttack.Values.DistanceOffset;
        KuAttackHorizontalOffset = state.KuAttack.Values.HorizontalOffset;
        KuAttackVerticalOffset = state.KuAttack.Values.VerticalOffset;
        FinisherUseGameplayValues = state.Finisher.UseGameplayValues;
        FinisherFOVOffset = state.Finisher.Values.FOVOffset;
        FinisherDistanceOffset = state.Finisher.Values.DistanceOffset;
        FinisherHorizontalOffset = state.Finisher.Values.HorizontalOffset;
        FinisherVerticalOffset = state.Finisher.Values.VerticalOffset;

        LOG_INFO("Config Save: Saved current runtime camera settings to {}.", configPath.string());
        return true;
    }
}
