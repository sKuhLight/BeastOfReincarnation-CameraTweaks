#include "stdafx.h"
#include "focus.h"
#include "config.h"
#include "globals.h"
#include "memory.h"
#include "overlay.h"

#include <cstring>

#include "SDK/Engine_classes.hpp"

namespace Focus
{
    namespace
    {
        // The mid-hook driving Tick can fire more than once per frame; the
        // window state never needs to be sampled faster than the frame rate.
        constexpr ULONGLONG PollIntervalMs = 8;
        constexpr ULONGLONG WindowSearchIntervalMs = 2000;
        constexpr ULONGLONG EngineSearchIntervalMs = 2000;

        HWND GameWindow = nullptr;
        ULONGLONG LastWindowSearch = 0;
        ULONGLONG LastEngineSearch = 0;
        ULONGLONG LastPoll = 0;

        WNDPROC OriginalWndProc = nullptr;
        HWND SubclassedWindow = nullptr;

        bool CursorHooksInstalled = false;
        bool CursorHooksFailed = false;

        // Logged on change so the log shows which window took focus away.
        HWND LastLoggedForeground = nullptr;

        SafetyHookInline ForegroundHook{};
        // Set before the inline hook is created: a call arriving while
        // create_inline is still running must not route back into user32.
        bool ForegroundSpoofUsesInline = false;
        bool ForegroundSpoofInstalled = false;
        bool ForegroundSpoofFailed = false;

        // The engine's own pause-on-focus-loss flag, remembered so turning the
        // option off again through F5 restores the shipped behaviour.
        SDK::UEngine* PatchedEngine = nullptr;
        bool PatchedEnginePausedOnFocusLoss = false;

        HWND RealForegroundWindow()
        {
            if (!ForegroundSpoofUsesInline)
                return ::GetForegroundWindow(); // this module's imports are never patched

            if (!ForegroundHook)
                return nullptr; // hook still being installed

            return ForegroundHook.stdcall<HWND>();
        }

        BOOL CALLBACK FindGameWindowProc(HWND window, LPARAM param)
        {
            DWORD processId = 0;
            GetWindowThreadProcessId(window, &processId);
            if (processId != GetCurrentProcessId())
                return TRUE;
            if (!IsWindowVisible(window) || GetWindow(window, GW_OWNER))
                return TRUE;

            auto* result = reinterpret_cast<HWND*>(param);

            wchar_t className[64]{};
            GetClassNameW(window, className, static_cast<int>(std::size(className)));
            if (wcscmp(className, L"UnrealWindow") == 0) {
                *result = window;
                return FALSE;
            }

            // Anything else is only a fallback for a renamed window class.
            if (!*result)
                *result = window;

            return TRUE;
        }

        HWND ResolveGameWindow()
        {
            if (GameWindow && !IsWindow(GameWindow))
                GameWindow = nullptr;
            if (GameWindow)
                return GameWindow;

            const ULONGLONG now = GetTickCount64();
            if (LastWindowSearch != 0 && now - LastWindowSearch < WindowSearchIntervalMs)
                return nullptr;
            LastWindowSearch = now;

            EnumWindows(FindGameWindowProc, reinterpret_cast<LPARAM>(&GameWindow));
            if (GameWindow)
                LOG_INFO("Background Behaviour: Found the game window (0x{:X}).", reinterpret_cast<std::uintptr_t>(GameWindow));

            return GameWindow;
        }

        // The engine polls this every PumpMessages to decide whether the
        // application is in the foreground. Its result drives the unfocused
        // volume multiplier and the deactivate/reactivate core delegates the
        // audio runtime suspends on, so keeping it "our window" keeps the game
        // running and audible. The window activation messages are deliberately
        // left alone: Slate still deactivates, so no input reaches the game.
        HWND WINAPI SpoofedGetForegroundWindow()
        {
            HWND real = RealForegroundWindow();

            if (!Config::KeepRunningWhenUnfocused)
                return real;

            DWORD processId = 0;
            if (real)
                GetWindowThreadProcessId(real, &processId);
            if (processId == GetCurrentProcessId())
                return real;

            // A minimized window has no business pretending to be in front:
            // exclusive fullscreen minimizes on Alt+Tab, and the engine should
            // pause and mute for that case exactly as it always has.
            HWND game = ResolveGameWindow();
            if (!game || IsIconic(game))
                return real;

            return game;
        }

        void InstallForegroundSpoof()
        {
            if (ForegroundSpoofInstalled || ForegroundSpoofFailed)
                return;

            HMODULE user32 = GetModuleHandleW(L"user32.dll");
            auto* target = user32 ? GetProcAddress(user32, "GetForegroundWindow") : nullptr;
            if (!target) {
                ForegroundSpoofFailed = true;
                LOG_ERROR("Background Behaviour: Could not resolve user32!GetForegroundWindow.");
                return;
            }

            // The game's import table only. The mod's own focus checks (hotkey
            // gating, the pause suppression below) have to keep seeing the real
            // state, and their calls go through this module's own imports.
            //
            // Matched by NAME, not by resolved address: the address form this used to take
            // could never match by construction, because a bound import table holds the
            // address the loader wrote, which is not what GetProcAddress returns for a
            // forwarded or API-set export. HookIATByName walks the original name table
            // instead and falls back across API-set DLLs.
            if (Hook::HookIATByName(ExeModule, "user32.dll", "GetForegroundWindow",
                                    reinterpret_cast<void*>(&SpoofedGetForegroundWindow))) {
                ForegroundSpoofInstalled = true;
                LOG_INFO("Background Behaviour: Hooked GetForegroundWindow through the game's import table.");
                return;
            }

            // No import entry (dynamically resolved): the inline hook catches
            // every caller instead, and this module goes through the trampoline.
            ForegroundSpoofUsesInline = true;
            ForegroundHook = safetyhook::create_inline(reinterpret_cast<void*>(target), &SpoofedGetForegroundWindow);
            if (!ForegroundHook) {
                ForegroundSpoofUsesInline = false;
                ForegroundSpoofFailed = true;
                LOG_ERROR("Background Behaviour: Failed to hook GetForegroundWindow; the game will keep pausing.");
                return;
            }

            ForegroundSpoofInstalled = true;
            LOG_WARN("Background Behaviour: Hooked GetForegroundWindow inline (no import entry found).");
        }

        // With the deactivation swallowed below the engine keeps believing it is
        // in front, so it also keeps the cursor trapped in the viewport and
        // re-centres it every frame. Both would make the window you tabbed to
        // unusable, so they are neutralised for as long as the game really is in
        // the background. Import table only: the mod's own calls are unaffected.
        BOOL WINAPI HookedClipCursor(const RECT* rect)
        {
            // The overlay needs the cursor free to reach its own window; the
            // game keeps clipping it to the viewport while it believes it has
            // mouse capture.
            if (rect && Overlay::IsOpen())
                return ::ClipCursor(nullptr);

            if (rect && Config::KeepRunningWhenUnfocused && !IsGameWindowForeground())
                return ::ClipCursor(nullptr);

            return ::ClipCursor(rect);
        }

        BOOL WINAPI HookedSetCursorPos(int x, int y)
        {
            // Mouse-look recenters the cursor every frame; that would pin the
            // overlay cursor to the screen center.
            if (Overlay::IsOpen())
                return TRUE;

            if (Config::KeepRunningWhenUnfocused && !IsGameWindowForeground())
                return TRUE;

            return ::SetCursorPos(x, y);
        }

        void InstallCursorHooks()
        {
            if (CursorHooksInstalled || CursorHooksFailed)
                return;

            HMODULE user32 = GetModuleHandleW(L"user32.dll");
            auto* clipCursor = user32 ? GetProcAddress(user32, "ClipCursor") : nullptr;
            auto* setCursorPos = user32 ? GetProcAddress(user32, "SetCursorPos") : nullptr;
            if (!clipCursor || !setCursorPos) {
                CursorHooksFailed = true;
                LOG_ERROR("Background Behaviour: Could not resolve the user32 cursor functions.");
                return;
            }

            // By name, for the same reason as the foreground spoof above. The two
            // GetProcAddress calls stay: they are the check that the functions exist at all.
            const bool clipHooked = Hook::HookIATByName(ExeModule, "user32.dll", "ClipCursor",
                                                        reinterpret_cast<void*>(&HookedClipCursor));
            const bool posHooked = Hook::HookIATByName(ExeModule, "user32.dll", "SetCursorPos",
                                                       reinterpret_cast<void*>(&HookedSetCursorPos));

            CursorHooksInstalled = true;
            LOG_INFO(
                "Background Behaviour: Cursor containment hooks installed (ClipCursor: {}, SetCursorPos: {}).",
                clipHooked,
                posHooked
            );
        }

        // WM_ACTIVATEAPP is what tells the engine that the application as a whole
        // went to the background: the audio runtime suspends on it and the game
        // opens its pause menu from it. Swallowing it keeps everything running.
        // WM_ACTIVATE and WM_KILLFOCUS are deliberately passed through, so the
        // window still gives up keyboard focus and mouse capture and no input
        // reaches the game while you type somewhere else.
        LRESULT CALLBACK HookedWndProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
        {
            WNDPROC original = OriginalWndProc;

            // The overlay sees input first and swallows what its UI captures;
            // everything else keeps flowing to the game (so the camera stays
            // controllable next to the open overlay).
            if (Overlay::HandleWindowMessage(window, message, wParam, lParam))
                return message == WM_SETCURSOR ? TRUE : 0;

            // The message id filters first: this proc sees every window message
            // (raw input alone can be thousands per second), and IsIconic is a
            // user32 call that only matters for these three.
            if (Config::KeepRunningWhenUnfocused
                && (message == WM_ACTIVATEAPP || message == WM_ACTIVATE || message == WM_KILLFOCUS)
                // A minimized window is left alone: Alt+Tab out of exclusive
                // fullscreen minimizes, and rendering on into a minimized window
                // is not what anyone wants.
                && !IsIconic(window)) {
                if (message == WM_ACTIVATEAPP && wParam == FALSE) {
                    LOG_INFO("Background Behaviour: Swallowed the application deactivation message.");
                    return 0;
                }
                // This game hangs its pause on the window's own
                // deactivation rather than the application's, so these two
                // have to go as well for the option to have any effect.
                if (message == WM_ACTIVATE && LOWORD(wParam) == WA_INACTIVE)
                    return 0;
                if (message == WM_KILLFOCUS)
                    return 0;
            }

            if (message == WM_NCDESTROY && original) {
                SetWindowLongPtrW(window, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(original));
                OriginalWndProc = nullptr;
                SubclassedWindow = nullptr;
            }

            return CallWindowProcW(original, window, message, wParam, lParam);
        }

        void InstallWindowSubclass(HWND window)
        {
            if (!window || SubclassedWindow == window)
                return;

            auto previous = reinterpret_cast<WNDPROC>(
                SetWindowLongPtrW(window, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&HookedWndProc))
            );
            if (!previous) {
                LOG_ERROR("Background Behaviour: Failed to subclass the game window; the game will keep pausing.");
                return;
            }

            OriginalWndProc = previous;
            SubclassedWindow = window;
            LOG_INFO("Background Behaviour: Subclassed the game window (0x{:X}).", reinterpret_cast<std::uintptr_t>(window));
        }

        void LogForegroundChange()
        {
            const HWND foreground = RealForegroundWindow();
            if (foreground == LastLoggedForeground)
                return;
            LastLoggedForeground = foreground;

            DWORD processId = 0;
            if (foreground)
                GetWindowThreadProcessId(foreground, &processId);

            wchar_t path[MAX_PATH]{};
            DWORD pathLength = static_cast<DWORD>(std::size(path));
            if (HANDLE process = processId ? OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, processId) : nullptr) {
                if (!QueryFullProcessImageNameW(process, 0, path, &pathLength))
                    pathLength = 0;
                CloseHandle(process);
            }
            else {
                pathLength = 0;
            }

            const wchar_t* separator = pathLength ? wcsrchr(path, L'\\') : nullptr;
            const wchar_t* owner = separator ? separator + 1 : (pathLength ? path : L"<unknown>");

            char ownerUtf8[MAX_PATH]{};
            if (WideCharToMultiByte(CP_UTF8, 0, owner, -1, ownerUtf8, sizeof(ownerUtf8), nullptr, nullptr) == 0)
                ownerUtf8[0] = '\0';

            LOG_INFO(
                "Background Behaviour: Foreground window is now 0x{:X} (pid {}, {}), ours: {}.",
                reinterpret_cast<std::uintptr_t>(foreground),
                processId,
                ownerUtf8,
                processId == GetCurrentProcessId()
            );
        }

        void UpdateEnginePauseFlag()
        {
            const bool wanted = Config::KeepRunningWhenUnfocused;
            if (wanted == (PatchedEngine != nullptr))
                return;

            // GetEngine() walks the whole object array until GEngine exists and
            // only caches on success. Tick runs at frame rate from inside the
            // engine's view calculation, so an engine that is not up yet must
            // not be searched for on every one of those.
            const ULONGLONG now = GetTickCount64();
            if (LastEngineSearch != 0 && now - LastEngineSearch < EngineSearchIntervalMs)
                return;
            LastEngineSearch = now;

            auto* engine = SDK::UEngine::GetEngine();
            if (!engine)
                return;

            if (wanted) {
                PatchedEngine = engine;
                PatchedEnginePausedOnFocusLoss = engine->bPauseOnLossOfFocus != 0;
                engine->bPauseOnLossOfFocus = 0;
                LOG_INFO(
                    "Background Behaviour: Cleared UEngine::bPauseOnLossOfFocus (was {}).",
                    PatchedEnginePausedOnFocusLoss
                );
                return;
            }

            // Only restore onto the engine the flag was taken from.
            if (PatchedEngine == engine && PatchedEnginePausedOnFocusLoss) {
                engine->bPauseOnLossOfFocus = 1;
                LOG_INFO("Background Behaviour: Restored UEngine::bPauseOnLossOfFocus.");
            }
            PatchedEngine = nullptr;
        }

    }

    bool IsGameWindowForeground()
    {
        const HWND foregroundWindow = RealForegroundWindow();
        if (!foregroundWindow)
            return false;

        DWORD processId = 0;
        GetWindowThreadProcessId(foregroundWindow, &processId);
        return processId == GetCurrentProcessId();
    }

    void Init()
    {
        if (Config::KeepRunningWhenUnfocused)
            LOG_INFO("Background Behaviour: Keeping the game running while the window is in the background.");
    }

    void Tick()
    {
        const ULONGLONG now = GetTickCount64();
        if (LastPoll != 0 && now - LastPoll < PollIntervalMs)
            return;
        LastPoll = now;

        if (Config::KeepRunningWhenUnfocused)
            InstallForegroundSpoof();

        // The subclass and the cursor hooks also carry the overlay's input
        // path, so they are installed regardless of the background option.
        InstallCursorHooks();
        InstallWindowSubclass(ResolveGameWindow());

        UpdateEnginePauseFlag();

        if (Config::KeepRunningWhenUnfocused)
            LogForegroundChange();
    }
}
