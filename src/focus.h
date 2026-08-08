#pragma once

namespace SDK
{
    class UObject;
    class UFunction;
}

namespace Focus
{
    void Init();
    void Tick();

    // The real foreground state, unaffected by the window handed to the game.
    [[nodiscard]] bool IsGameWindowForeground();

    // Called from the shared ProcessEvent hook; true drops the call.
    [[nodiscard]] bool ShouldSuppressEvent(const SDK::UObject* context, SDK::UFunction* function);
}
