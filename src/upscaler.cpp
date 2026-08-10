#include "stdafx.h"
#include "upscaler.h"
#include "config.h"
#include "memory.h"

namespace Upscaler
{
    // The game comes up on FSR 1 no matter what was selected before: on start-up it asks
    // UDLSSLibrary::IsDLSSSupported() whether it may use DLSS, and that check runs before
    // the DLSS plugin has finished initialising, so it answers no. The game then falls back
    // to FSR 1 and SAVES that as the player's choice, which is why the saved setting is gone
    // as well. Spoofing this one call site is enough.
    // Taken from the upstream fix by Lyall.
    constexpr const char* StartupDLSSBugPattern =
        "45 33 ?? 84 ?? 0F 85 ?? ?? ?? ?? 48 8B ?? E8 ?? ?? ?? ?? 48 8B ?? E8 ?? ?? ?? ??";

    void InstallStartupFix()
    {
        // Scanned by hand instead of through MAKE_MIDHOOK, for the sake of ONE log line:
        // Memory::FindPattern reports a miss as an ERROR, and since game update 1.0.7 this
        // pattern misses on every single start - the code around that call site changed.
        // An error for a condition that is known, expected and covered for teaches the
        // reader to skip errors, so the miss is reported as the warning below, which also
        // names the fallback that takes over.
        static SafetyHookMid startupDLSSBug{};

        std::uint8_t* address = Memory::PatternScan(ExeModule, StartupDLSSBugPattern);
        if (!address) {
            LOG_WARN("Upscaler: DLSS Startup Bug: pattern not found - the 1.0.7 update changed this code path, so the "
                     "midhook fix is inactive and the plugin-API fallback below takes over. [Upscaler] RestoreDLSS "
                     "asks the DLSS plugin itself to switch DLSS back on once the game has a world.");
            return;
        }

        LOG_INFO("Upscaler: DLSS Startup Bug: Address is {:s}+{:x}",
                 ExeName, address - reinterpret_cast<std::uint8_t*>(ExeModule));

        startupDLSSBug = safetyhook::create_mid(address, [](SafetyHookContext& ctx) {
            if (!Config::FixDLSSStartup) return;

            ctx.rax = 1;
        });
    }
}
