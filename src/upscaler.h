#pragma once

namespace SDK
{
    class UObject;
    class UFunction;
}

namespace Upscaler
{
    void InstallStartupFix();
    void Tick();

    // True while an override is armed and still has a pass left to run.
    [[nodiscard]] bool WantsProcessEventHook();

    // Called from the shared ProcessEvent hook after the game's own call ran.
    void OnProcessEvent(const SDK::UObject* context, SDK::UFunction* function);
}
