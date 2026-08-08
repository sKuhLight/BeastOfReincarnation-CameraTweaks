#include "stdafx.h"
#include "focus.h"
#include "config.h"
#include "globals.h"
#include "memory.h"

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
        constexpr ULONGLONG NameResolveIntervalMs = 1000;

        // Diagnostic dedupe table. Sized well above the cap so a repeat sighting
        // is found in the first probe or two.
        constexpr int MaxLoggedEvents = 1000;
        constexpr std::size_t LoggedEventSlots = 2048; // power of two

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

        // One frame old at worst; the pause events re-check on their own.
        bool CachedForeground = true;

        // The engine's own pause-on-focus-loss flag, remembered so turning the
        // option off again through F5 restores the shipped behaviour.
        SDK::UEngine* PatchedEngine = nullptr;
        bool PatchedEnginePausedOnFocusLoss = false;

        // The pause events are matched by FName in ShouldSuppressEvent.
        // Unresolved names stay None and can never equal a real UFunction name.
        SDK::FName BackgroundPauseName{};
        SDK::FName BackgroundPauseActionName{};
        SDK::FName BackgroundPauseInvalidName{};
        SDK::FName HudClassName{};
        bool NamesResolved = false;
        ULONGLONG LastNameResolve = 0;

        const void* LoggedEvents[LoggedEventSlots]{};
        int LoggedEventCount = 0;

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
            if (Hook::HookIAT(ExeModule, "user32.dll", reinterpret_cast<const void*>(target), &SpoofedGetForegroundWindow)) {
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
            if (rect && Config::KeepRunningWhenUnfocused && !IsGameWindowForeground())
                return ::ClipCursor(nullptr);

            return ::ClipCursor(rect);
        }

        BOOL WINAPI HookedSetCursorPos(int x, int y)
        {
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

            const bool clipHooked = Hook::HookIAT(ExeModule, "user32.dll", reinterpret_cast<const void*>(clipCursor), &HookedClipCursor);
            const bool posHooked = Hook::HookIAT(ExeModule, "user32.dll", reinterpret_cast<const void*>(setCursorPos), &HookedSetCursorPos);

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

            if (Config::KeepRunningWhenUnfocused) {
                // A minimized window is left alone: Alt+Tab out of exclusive
                // fullscreen minimizes, and rendering on into a minimized window
                // is not what anyone wants.
                if (message == WM_ACTIVATEAPP && wParam == FALSE && !IsIconic(window)) {
                    LOG_INFO("Background Behaviour: Swallowed the application deactivation message.");
                    return 0;
                }

                // Second lever for builds where the pause rides on the window's
                // own deactivation instead of the application's.
                if (Config::IgnoreWindowDeactivation && !IsIconic(window)) {
                    if (message == WM_ACTIVATE && LOWORD(wParam) == WA_INACTIVE)
                        return 0;
                    if (message == WM_KILLFOCUS)
                        return 0;
                }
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

        void ResolveEventNames()
        {
            if (NamesResolved)
                return;

            const ULONGLONG now = GetTickCount64();
            if (LastNameResolve != 0 && now - LastNameResolve < NameResolveIntervalMs)
                return;
            LastNameResolve = now;

            // FName pool lookups: unlike a StaticClass()/GetFunction() lookup
            // these never scan the object array and work before the HUD exists.
            BackgroundPauseName = SDK::BasicFilesImplUtils::StringToName(L"OnOpenBackgroundPause");
            BackgroundPauseActionName = SDK::BasicFilesImplUtils::StringToName(L"OnOpenBackgroundPauseAction");
            BackgroundPauseInvalidName = SDK::BasicFilesImplUtils::StringToName(L"OnOpenBackgroundPauseInvalid");
            HudClassName = SDK::BasicFilesImplUtils::StringToName(L"AibouHUD");

            NamesResolved = !BackgroundPauseName.IsNone() && !HudClassName.IsNone();
            if (NamesResolved)
                LOG_INFO("Background Behaviour: Pause event match names resolved.");
            else
                LOG_WARN("Background Behaviour: Pause event match names were not resolved; retrying.");
        }

        void LogUnfocusedEvent(const SDK::UObject* context, const SDK::UFunction* function)
        {
            if (LoggedEventCount >= MaxLoggedEvents)
                return;

            // Open addressing over the UFunction pointer: the diagnostic sees
            // every ProcessEvent call while the window is in the background, so
            // a repeat sighting has to cost a single probe.
            std::size_t slot = (reinterpret_cast<std::uintptr_t>(function) >> 4) & (LoggedEventSlots - 1);
            for (int probe = 0; probe < 16; ++probe) {
                const void* entry = LoggedEvents[slot];
                if (entry == function)
                    return;

                if (!entry) {
                    LoggedEvents[slot] = function;
                    ++LoggedEventCount;
                    LOG_INFO(
                        "Background Behaviour (unfocused): {} -> {}",
                        context->GetName(),
                        function->GetName()
                    );
                    if (LoggedEventCount >= MaxLoggedEvents)
                        LOG_WARN("Background Behaviour: Reached the unfocused event log cap; no further events are logged.");
                    return;
                }

                slot = (slot + 1) & (LoggedEventSlots - 1);
            }
            // Crowded table: skip rather than spam the log with repeats.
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

    bool ShouldSuppressEvent(const SDK::UObject* context, SDK::UFunction* function)
    {
        if (!context || !function)
            return false;

        const bool logging = Config::LogEventsWhileUnfocused;
        const bool suppressing = Config::SuppressBackgroundPauseMenu && Config::KeepRunningWhenUnfocused;
        if (!logging && !suppressing)
            return false;

        // The FName comparison comes first because this runs for every
        // ProcessEvent call in the game and costs only two integer compares,
        // where any window query would be orders of magnitude more expensive.
        const bool nameMatches = suppressing && NamesResolved
            && (function->Name == BackgroundPauseName
                || function->Name == BackgroundPauseActionName
                || function->Name == BackgroundPauseInvalidName);

        if (!nameMatches && !logging)
            return false;

        // A matching event fires in the same frame as the focus loss, so it
        // asks for the current state instead of the cached one.
        if (nameMatches ? IsGameWindowForeground() : CachedForeground)
            return false;

        if (logging)
            LogUnfocusedEvent(context, function);

        if (!nameMatches || !context->IsA(HudClassName))
            return false;

        LOG_INFO(
            "Background Behaviour: Suppressed {} on {} while the window is in the background.",
            function->GetName(),
            context->GetName()
        );
        return true;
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

        if (Config::KeepRunningWhenUnfocused) {
            InstallForegroundSpoof();
            InstallCursorHooks();
            InstallWindowSubclass(ResolveGameWindow());
        }

        UpdateEnginePauseFlag();

        if (Config::KeepRunningWhenUnfocused || Config::LogEventsWhileUnfocused)
            LogForegroundChange();

        if (Config::LogEventsWhileUnfocused
            || (Config::SuppressBackgroundPauseMenu && Config::KeepRunningWhenUnfocused))
            ResolveEventNames();

        CachedForeground = IsGameWindowForeground();
    }
}
