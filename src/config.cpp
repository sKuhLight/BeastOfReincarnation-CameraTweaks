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

            // No log here: a missing key is a normal case for the generic save (an INI
            // deployed by an older version simply has no line for a key added since), and
            // the caller appends it. Only the caller knows whether that is worth a message.
            return false;
        }

        // "\r\n" as soon as the file uses it anywhere, so an appended line does not become
        // the one lone-\n line in a CRLF file (and vice versa).
        std::string_view DetectEol(const std::string& contents)
        {
            return contents.find("\r\n") != std::string::npos ? "\r\n" : "\n";
        }

        // Adds "<key> = <value>" to `section`, at the end of that section's body so the
        // ordering of everything already in the file is untouched. If the section does not
        // exist at all it is created at the end of the file. `sectionCreated` reports which
        // of the two happened, purely so the save can summarise itself.
        //
        // Case-sensitive on the section name for the same reason ReplaceIniValue is: a
        // hand-edited header in the wrong case gets a correctly-cased section appended, and
        // mINI merges duplicates on read - whereas matching loosely would write the value
        // into a section the reader then treats as a different one.
        void AppendIniValue(
            std::string& contents,
            std::string_view section,
            std::string_view key,
            std::string_view value,
            bool& sectionCreated
        )
        {
            const std::string_view eol = DetectEol(contents);
            const std::string entry = std::format("{} = {}", key, value);

            bool inTargetSection = false;
            bool found = false;
            std::size_t insertAt = 0;

            std::size_t lineStart = 0;
            while (lineStart <= contents.size()) {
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

                const bool isHeader = trimmed.size() >= 2 && trimmed.front() == '[' && trimmed.back() == ']';
                if (isHeader) {
                    if (inTargetSection)
                        break;   // the next section starts here; insert before it
                    inTargetSection = trimmed.substr(1, trimmed.size() - 2) == section;
                    if (inTargetSection) {
                        found = true;
                        insertAt = lineEnd;
                    }
                }
                else if (inTargetSection && !trimmed.empty() && trimmed.front() != ';' && trimmed.front() != '#'
                         && line.find('=') != std::string_view::npos) {
                    // Only key lines move the insertion point. INIs written by hand end a
                    // section with the comment block that introduces the NEXT one, and
                    // appending below that would put the new key under a heading it has
                    // nothing to do with - correct for the parser, misleading for the reader.
                    insertAt = lineEnd;
                }

                if (newline == std::string::npos)
                    break;
                lineStart = newline + 1;
            }

            if (found) {
                contents.insert(insertAt, std::string(eol).append(entry));
                sectionCreated = false;
                return;
            }

            if (!contents.empty() && contents.back() != '\n')
                contents.append(eol);
            contents.append(eol);
            contents.append("[").append(section).append("]").append(eol);
            contents.append(entry).append(eol);
            sectionCreated = true;
        }

        bool ReadIniContents(const std::filesystem::path& configPath, std::string& contents)
        {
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

            contents.assign(static_cast<std::size_t>(end), '\0');
            input.seekg(0, std::ios::beg);
            if (!contents.empty())
                input.read(contents.data(), static_cast<std::streamsize>(contents.size()));
            if (!input && !contents.empty()) {
                LOG_ERROR("Config Save: Could not read {}.", configPath.string());
                return false;
            }

            return true;
        }

        // One pristine copy per session, taken before the first save of that session
        // overwrites anything. CopyFileW, not a rename: see WriteIniInPlace - the original
        // has to keep its file identity even while it is being backed up. A backup that
        // fails is a warning, never a reason to refuse the save.
        void BackupIniOnce(const std::filesystem::path& configPath)
        {
            static bool attempted = false;   // game thread only, like every other save step
            if (attempted)
                return;
            attempted = true;

            std::filesystem::path backup = configPath;
            backup += ".bak";
            if (CopyFileW(configPath.c_str(), backup.c_str(), FALSE)) {
                LOG_INFO("Config Save: Wrote the session backup {}.", backup.string());
                return;
            }

            LOG_WARN(
                "Config Save: Could not write the session backup {}; saving anyway. Reason: {}",
                backup.string(),
                std::system_category().message(GetLastError())
            );
        }

        // Overwrites the INI THROUGH its existing directory entry.
        //
        // The obvious alternative - write a temp file, MoveFileEx it over the original - is
        // the one thing that must not happen here: replacing the directory entry gives the
        // path a new NTFS file id and silently detaches every hard link pointing at it, and
        // this INI is routinely deployed as a hard link out of a mod manager. That the old
        // code appeared to work was an accident of the packaged WinGDK install, where
        // MoveFileEx fails on permissions and a CopyFile fallback took over; on a Steam-style
        // install the rename succeeds and the link is gone after the first save.
        //
        // OPEN_EXISTING plus SetEndOfFile is the in-place equivalent of truncate: same inode,
        // same links, no window in which the file does not exist.
        bool WriteIniInPlace(const std::filesystem::path& configPath, const std::string& contents)
        {
            if (contents.size() > 0xFFFFFFFFull) {
                LOG_ERROR("Config Save: {} is too large to write in one call.", configPath.string());
                return false;
            }

            const HANDLE file = CreateFileW(
                configPath.c_str(),
                GENERIC_WRITE,
                FILE_SHARE_READ,
                nullptr,
                OPEN_EXISTING,
                FILE_ATTRIBUTE_NORMAL,
                nullptr
            );
            if (file == INVALID_HANDLE_VALUE) {
                LOG_ERROR(
                    "Config Save: Could not open {} for writing. Reason: {}",
                    configPath.string(),
                    std::system_category().message(GetLastError())
                );
                return false;
            }

            bool ok = true;
            DWORD written = 0;
            const DWORD size = static_cast<DWORD>(contents.size());
            if (!WriteFile(file, contents.data(), size, &written, nullptr) || written != size) {
                LOG_ERROR(
                    "Config Save: Could not write {} ({} of {} bytes). Reason: {}",
                    configPath.string(),
                    written,
                    size,
                    std::system_category().message(GetLastError())
                );
                ok = false;
            }
            // Only ever shrinks the file; without it a save that produces fewer bytes than
            // the previous one would leave the tail of the old contents behind.
            else if (!SetEndOfFile(file)) {
                LOG_ERROR(
                    "Config Save: Could not truncate {}. Reason: {}",
                    configPath.string(),
                    std::system_category().message(GetLastError())
                );
                ok = false;
            }

            FlushFileBuffers(file);
            CloseHandle(file);
            return ok;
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

    void ApplyCameraState(const CameraSaveState& state)
    {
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
    }

    bool SaveAllSettings()
    {
        const std::filesystem::path configPath = FixPath / (FixName + ".ini");

        // Rewriting the file line by line - rather than serialising the mINI structure back
        // out - is what keeps every comment, every blank line and the whole section order of
        // the shipped template intact. Only the text right of an "=" is ever touched.
        std::string contents;
        if (!ReadIniContents(configPath, contents))
            return false;

        int replaced = 0;
        int appended = 0;
        int sectionsCreated = 0;
        for (auto* item : Registry()) {
            if (!item)
                continue;

            const std::string value = item->SerializeValue();
            if (ReplaceIniValue(contents, item->Section(), item->Key(), value)) {
                ++replaced;
                continue;
            }

            // A key the deployed INI does not have must never abort the save. That was the
            // old failure mode: one missing line - an INI written by an older version of the
            // mod - and nothing at all was written, for good, on every subsequent save too.
            bool sectionCreated = false;
            AppendIniValue(contents, item->Section(), item->Key(), value, sectionCreated);
            ++appended;
            if (sectionCreated)
                ++sectionsCreated;
        }

        BackupIniOnce(configPath);
        if (!WriteIniInPlace(configPath, contents))
            return false;

        LOG_INFO(
            "Config Save: Wrote {} settings to {} ({} replaced, {} appended, {} section(s) created).",
            replaced + appended,
            configPath.string(),
            replaced,
            appended,
            sectionsCreated
        );
        return true;
    }
}
