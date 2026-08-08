#pragma once

namespace Overlay
{
    // Resolves the DXGI/D3D12 vtable entry points through a throwaway device
    // and installs the Present/ResizeBuffers/ExecuteCommandLists hooks.
    void Install();

    bool IsOpen();
    void SetOpen(bool open);
    bool Toggle();

    // Called from the game window's WndProc. Returns true when the message is
    // consumed by the overlay and must not reach the game (the caller answers
    // WM_SETCURSOR with TRUE and everything else with 0).
    bool HandleWindowMessage(HWND window, UINT message, WPARAM wParam, LPARAM lParam);
}
