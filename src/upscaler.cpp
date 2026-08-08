#include "stdafx.h"
#include "upscaler.h"
#include "config.h"
#include "memory.h"

namespace Upscaler
{
    void InstallStartupFix()
    {
        // The game comes up on FSR 1 no matter what was selected before: on
        // start-up it asks UDLSSLibrary::IsDLSSSupported() whether it may use
        // DLSS, and that check runs before the DLSS plugin has finished
        // initialising, so it answers no. The game then falls back to FSR 1 and
        // saves that as the player's choice, which is why the saved setting is
        // gone as well. Spoofing this one call site is enough.
        // Taken from the upstream fix by Lyall.
        MAKE_MIDHOOK(StartupDLSSBug_sh, "Upscaler: DLSS Startup Bug",
            "45 33 ?? 84 ?? 0F 85 ?? ?? ?? ?? 48 8B ?? E8 ?? ?? ?? ?? 48 8B ?? E8 ?? ?? ?? ??", 0,
            [](SafetyHookContext& ctx) {
                if (!Config::FixDLSSStartup) return;

                ctx.rax = 1;
            });
    }
}
