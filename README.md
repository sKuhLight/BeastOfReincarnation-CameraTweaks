# BeastOfReincarnationFix
[![Patreon-Button](.forgejo/images/Patreon-Button.png)](https://www.patreon.com/Wintermance) [![ko-fi](.forgejo/images/Kofi-Button.svg)](https://ko-fi.com/W7W01UAI9)

**BeastOfReincarnationFix** is an ASI plugin for **Beast of Reincarnation** that can add ultrawide/narrower support, enable the console and more.

## Features
### General
- Enable the developer console.

### Ultrawide/Narrower
- Support for any resolution/aspect ratio.
- Corrected FOV at any aspect ratio.
- Fixes various HUD issues like the damage vignette.
- Removes the Skill Tree's separate 16:9 capture bars and widens its 3D scene without stretching it.

### Camera
- Additive gameplay FOV adjustment that preserves each camera mode's original zoom and transitions.
- Additive camera distance with native Spring Arm collision, plus horizontal/vertical screen-composition controls.
- Separate or inherited adjustments for Ku attack cameras and finishing-move killcams.
- Runtime hotkeys for tuning without affecting cutscenes.

## Installation  
- Download the latest [release](../../../releases). 
- Extract the contents of the release zip into the game's binaries folder. (e.g. "**<GameFolder>\Binaries\Win64**" for Steam or **<GameFolder>\Content\BeastOfReincarnation\Binaries\WinGDK** for MS Store)

### Steam Deck/Linux Additional Instructions
🚩**You do not need to do this if you are using Windows!**  
- Open up the game properties in your launcher and add `WINEDLLOVERRIDES="dsound=n,b" %command%` to the launch options.

## Configuration
- Open **`BeastOfReincarnationFix.ini`** to adjust settings.

### Camera adjustments
- `FOVOffset` is added to every gameplay camera's original horizontal FOV, in degrees.
- `CameraDistanceOffset` is added to the original spring-arm distance, in Unreal Units. Positive values move the camera farther away.
- `HorizontalPositionOffset` moves the subject right when positive.
- `VerticalPositionOffset` moves the subject up when positive.
- The position values use normalized screen-layout units from -10 to 10. Values beyond ±1 allow deliberately extreme framing. All camera values default to zero, which preserves the original game behavior.

| Key | Action |
|:---|:---|
| F5 | Reload the INI configuration |
| F6 / F7 | Decrease / increase FOV offset |
| F8 / F9 | Move the camera nearer / farther |
| Numpad 4 / 6 | Move the subject left / right |
| Numpad 2 / 8 | Move the subject down / up |
| F10 | Reset runtime adjustments to the INI values |
| F11 | Save all current runtime camera profiles to the INI |
| F12 | Toggle near-freeze for live camera tuning |

The camera keys without a modifier adjust gameplay. Hold `Ctrl` with any camera key, including F10, to adjust or reset Ku's profile; hold `Alt` for the Finisher profile. If either special profile currently inherits gameplay values, its first adjustment copies the current gameplay profile and switches it to separate runtime values.

F5 reloads all runtime-safe settings and resets the current camera values to the newly read INI values. F10 resets the selected profile to those most recently loaded or saved values. F11 safely writes all current gameplay, Ku, and Finisher values—including their `UseGameplayValues` state—back to the INI while preserving its other settings and comments. MS Store/WinGDK installations automatically use an overwrite fallback when their package permissions prohibit atomic file replacement. F5, F11, and F12 remain available when camera adjustments or their regular hotkeys are disabled. Changes to `Developer Console` still require a game restart.

F12 adds a removable `0.0001x` entry to the game's native slow-motion stack. This effectively freezes gameplay while keeping rendering, the active camera profile, camera hotkeys, and F11 saving operational. Press F12 again to remove only the mod's entry; menu pauses and authored combat slow motion can be added or removed in between without being captured as a new restore value.

### Ku attack and finisher camera adjustments
- Ku attack cameras and finishing-move killcams have independent configuration sections.
- `UseGameplayValues = true` applies the current gameplay values, including hotkey changes, to that profile.
- Set `UseGameplayValues = false` to use the separate FOV, distance, and X/Y offsets in the relevant section.
- `DisableRadialBlur = true` suppresses Ku's 16:9-authored radial-blur overlay, which otherwise distorts the image on ultrawide displays. It does not disable normal motion blur or other post-processing.
- `DisableConcentrationBlur = true` suppresses the separate 16:9-authored concentration post-process only while a Finisher ability is active.
- Finishers are identified by their active finisher ability and Grapple Level Sequence camera. Story and event cutscenes remain unmodified.

## Compatibility
This plugin replaces the separate `SUWSF` aspect-ratio patch and UE4SS `UltrawideUI` camera script. Remove `SUWSF.asi`, `SUWSF.ini`, and `ue4ss\Mods\UltrawideUI` before using this fix. A proxy DLL such as `winmm.dll` that was installed only for that package should also be removed; the release includes its own `dsound.dll` ASI loader.

## Screenshots
| ![BeastOfReincarnation_32by9_cutscene](.forgejo/images/BeastOfReincarnation_32by9_cutscene.jpg) |
|:--------------------------:|
| 32:9 Cutscene |

## Credits
[Ultimate ASI Loader](https://github.com/ThirteenAG/Ultimate-ASI-Loader) for ASI loading.  
[mINI](https://github.com/metayeti/mINI) for ini reading.  
[safetyhook](https://github.com/cursey/safetyhook) for hooking.
