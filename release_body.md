## Installation  
- Download the file marked `<RELEASE_ZIP_NAME>` from the "Downloads" section below.
- Extract the contents of the release zip into the game's binaries folder. (e.g. "**<GameFolder>\Binaries\Win64**" for Steam or **<GameFolder>\Content\BeastOfReincarnation\Binaries\WinGDK** for MS Store)
  
### Steam Deck/Linux Additional Instructions
**You do not need to do this if you are using Windows!**
- Open up the game properties in your launcher and add `WINEDLLOVERRIDES="dsound=n,b" %command%` to the launch options.

## Configuration
- Open **`BeastOfReincarnationFix.ini`** to adjust settings.

## New: DLSS Frame Generation (experimental)
- Adds native NVIDIA DLSS Frame Generation to the game (RTX 40/50 series required, NVIDIA DLSS must be the selected upscaler in the game's graphics menu).
- Enable with `[DLSSG] Enable = true`; everything else - multiplier, Reflex + Boost, FPS limiter, fullscreen-menu pausing, UI recomposition, VSync override - is tunable live from the F12 overlay.
- The `NativeDLSSG_Streamline` folder from the release package must sit next to the game executable.
- Frame generation runs independently of the diagnostics switches; a diag log is written alongside the ASI for troubleshooting.

## Fixes
- Fixed a crash during cutscenes at specific subtitle lines (stale pointer in the subtitle registry compaction; affected all previous versions).
- One VRAM-pressure warning from Streamline no longer disables frame generation for the rest of the session.

## Compatibility
- Remove any previous `SUWSF.asi`, `SUWSF.ini`, and `ue4ss\Mods\UltrawideUI` installation. Their aspect-ratio and FOV overrides conflict with the native fixes included here.
- Camera FOV, distance, and screen-position offsets can now be configured directly in `BeastOfReincarnationFix.ini` and tuned with in-game hotkeys.
- Ku attack cameras and finishing-move killcams now have independent profiles with inherited or separate camera values.
- Gameplay distance offsets retain the native Spring Arm collision and probe the added distance near walls and other objects; Numpad directions follow the physical keypad layout.
- Corrected screen-position signs so positive X moves the subject right and positive Y moves it up, matching the INI documentation.
- Press F5 to hot-reload all runtime-safe INI settings; camera values are rebuilt from the newly loaded configuration without restarting the game.
- Hold Ctrl with the camera hotkeys to tune Ku's profile or Alt to tune the Finisher profile; F11 saves all current runtime camera profiles back to the INI.
- Expanded horizontal and vertical position offsets from ±1 to ±10, with hotkey position steps up to 1.0.
- Fixed F11 saving on MS Store/WinGDK installations whose package permissions deny atomic INI replacement.
- Added an F12 near-freeze toggle for adjusting Ku and Finisher camera profiles while their action camera is active.
- Added `DisableRadialBlur` for Ku attacks. It suppresses only the 16:9-authored radial-blur FX that renders incorrectly on ultrawide displays; normal motion blur and other post-processing remain enabled.
- F12 now uses its own handle in the game's native slow-motion stack. Opening a menu or triggering authored combat slow motion while frozen no longer leaves an accumulated slowdown after unfreezing.
- Fixed a startup crash introduced by the first-event radial-blur resolver in 0.0.18.
- Added a separate `DisableConcentrationBlur` option for the ultrawide-incompatible Finisher post-process.
- Finisher camera hotkeys now use Alt instead of Shift, because Windows remaps Shift+Numpad to navigation keys before the mod can read them.
