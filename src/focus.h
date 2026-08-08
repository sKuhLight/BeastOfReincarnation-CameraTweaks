#pragma once

namespace Focus
{
    void Init();
    void Tick();

    // The real foreground state, unaffected by the window handed to the game.
    [[nodiscard]] bool IsGameWindowForeground();
}
