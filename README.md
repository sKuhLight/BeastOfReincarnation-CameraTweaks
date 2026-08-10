# Camera Tweaks — Beast of Reincarnation
[![ko-fi](.forgejo/images/Kofi-Button.svg)](https://ko-fi.com/skuhlight)

**Camera Tweaks** is an ASI plugin for **Beast of Reincarnation** that provides a fully customizable gameplay camera, ultrawide/narrower display support, HUD fixes, automatic camera profiles for combat and other situations, and a fix for the enemy health bars that the game renders black at high resolutions.

Based on the excellent [BeastOfReincarnationFix by Lyall](https://codeberg.org/Lyall/BeastOfReincarnationFix).

## Features
### Ultrawide / Narrower
- Support for any resolution/aspect ratio.
- Corrected FOV at any aspect ratio.
- Fixes various HUD issues like the damage vignette.

### Enemy status bar fix
- Repairs the enemy, boss, and stagger bars, which the game renders black or without their fill at resolutions above 2560x1440 (a bug in the game's own bar shader).
- The bars are rebuilt on a resolution-safe material, recolored to match the originals (red health fill, yellow stagger fill).
- Restores the damage preview while aiming with the bow as a bright full-height segment.
- The fill fit is tunable per bar type and applies live after pressing F5. Resolutions of 2560x1440 and below keep the untouched original bars.

### Camera
- Additive gameplay FOV adjustment that preserves each camera mode's original zoom and transitions.
- Additive camera distance with native Spring Arm collision, plus horizontal/vertical screen-composition controls.
- **Six independent camera profiles:**
  - **Gameplay** — regular exploration.
  - **Combat** — applies automatically while the player is in battle, driven by the same battle state as the game's combat music and HUD. Blends smoothly with the gameplay profile (configurable `TransitionTime`).
  - **Vehicle** — applies while the player is inside the vehicle's interior.
  - **Obstructed** — applies while camera collision pushes the camera closer (walls, pillars); the camera eases into separate values instead of fighting the obstacle and eases back once the path is clear (own `TransitionTime`).
  - **Ku Attack** — applies when Ku takes control of the camera during one of his attacks.
  - **Finisher** — applies during finishing-move killcams.
- Every profile can either follow the current gameplay values (`UseGameplayValues = true`) or use its own separately configured offsets.
- Runtime hotkeys for tuning every profile without affecting cutscenes.
- Optional removal of the game's camera smoothing ("camera lag") and of the engine's mouse smoothing, so the camera follows input 1:1 instead of swaying behind fast mouse turns.

### Alt-Tab
- Optionally keeps the game running and audible while its window is in the background, instead of hard-pausing and muting the moment it loses focus.

### Upscaler
- Fixes DLSS resetting to FSR 1 on startup (upstream fix by Lyall).

### DLSS Frame Generation (experimental)
- Adds native **NVIDIA DLSS Frame Generation** to the game, which ships without it: the mod feeds the game's own DLSS Super Resolution data (depth, motion vectors, camera) into NVIDIA Streamline and lets DLSS-G interpolate additional frames.
- Requires an NVIDIA GeForce RTX 40/50 series GPU and **NVIDIA DLSS selected as the upscaler in the game's graphics settings** — other upscalers do not produce the data DLSS-G needs.
- Set `Enable = true` in the `[DLSSG]` section, then toggle and tune everything live from the F12 overlay: frame-generation on/off, the multiplier (2x, higher where the driver allows it), NVIDIA Reflex with optional Boost, an FPS limiter (caps the *rendered* rate — presented is double that at 2x), fullscreen-menu pausing, experimental UI recomposition against HUD ghosting, and a per-present VSync override for tearing control.
- NVIDIA Reflex is a hard requirement of DLSS-G and is driven automatically alongside it.
- The bundled NVIDIA Streamline runtime (the `NativeDLSSG_Streamline` folder) must sit in the same folder as the game executable; the release package places it there.
- On a G-Sync/FreeSync display, set the FPS limit so that double the value stays below your refresh rate (e.g. 115 on a 240 Hz display).

### General
- In-game overlay (F12) with every feature of the mod, grouped into checkboxes with their settings folded underneath; the camera profile currently driving the camera is highlighted in green with an "(Active)" tag.
- Opening the overlay freezes game time (the near-freeze that F12 always toggled) while camera controls and rendering stay active; the freeze can be turned off in the overlay or via `FreezeOnF12` in `[Overlay]`.
- Enable the developer console.
- Runtime INI hot reload (F5) and runtime saving of all profiles (F11).

## Installation
- Download the latest [release](../../releases).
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

### Camera smoothing
- The game eases the third-person camera toward its target instead of moving it 1:1 with your input ("camera lag"). Especially with the mouse this reads as the camera swaying or dragging behind fast turns.
- Set `DisableCameraLag = true` in `[Camera Smoothing]` to turn the smoothing off so the camera follows 1:1. The game's original behavior is restored when the value is set back to `false` (also via F5 at runtime).
- Applies to the gameplay, buddy, and vehicle cameras; cutscenes are not affected.
- The engine additionally smooths raw mouse deltas over frames before they reach the camera (Unreal's "Enable Mouse Smoothing", which the game ships enabled). Set `DisableMouseSmoothing = true` to disable that as well for a fully raw 1:1 mouse response. This only affects the mouse; gamepads are never smoothed.

### Alt-Tab behaviour
- Set `KeepRunningWhenUnfocused = true` in `[Background Behaviour]` to keep the game running and audible while another window has focus. The game hangs its pause on its window being deactivated, so the window is simply never told that it lost focus; the engine's foreground poll is answered with the game's own window as well, which is what keeps the audio alive.
- Input is unaffected: Windows only delivers keyboard and mouse messages to the focused window, and the mouse cursor is released and kept free for as long as another window is really in front.
- A minimized window is deliberately left alone and pauses as before. Alt-Tab out of exclusive fullscreen minimizes the game, so use borderless or windowed mode.

### DLSS startup fix
- `FixDLSSStartup = true` in `[Upscaler]` (the default) keeps the game from coming up on FSR 1. On startup the game asks the DLSS plugin whether DLSS may be used before that plugin has finished initialising, gets a no, falls back to FSR 1 and saves that as your choice. The fix answers that one check with yes. Ported from the upstream fix by Lyall.

### Hotkeys
| Key | Action |
|:---|:---|
| F5 | Reload the INI configuration |
| F6 / F7 | Decrease / increase FOV offset |
| F8 / F9 | Move the camera nearer / farther |
| Numpad 4 / 6 | Move the subject left / right |
| Numpad 2 / 8 | Move the subject down / up |
| F10 | Reset runtime adjustments to the INI values |
| F11 | Save all current runtime camera profiles to the INI |
| F12 | Open/close the in-game overlay (freezes game time while open, configurable) |

The camera keys select the profile through the held modifier:

| Modifier | Profile |
|:---|:---|
| *(none)* | Gameplay |
| `Ctrl` | Ku Attack |
| left `Alt` | Finisher |
| `Ctrl`+`Alt` (`AltGr`) | Combat |
| `Shift` | Vehicle |
| `Ctrl`+`Shift` | Obstructed |

The Shift-based profiles (Vehicle and Obstructed) use the **arrow keys** instead of the numpad for the position offsets, because Windows suppresses Shift+Numpad combinations.

If a profile currently inherits gameplay values, its first adjustment copies the current gameplay profile and switches it to separate runtime values.

F5 reloads all runtime-safe settings and resets the current camera values to the newly read INI values. F10 resets the selected profile to those most recently loaded or saved values. F11 safely writes all current profile values—including their `UseGameplayValues` state—back to the INI while preserving its other settings and comments; INI files from older versions are upgraded automatically. MS Store/WinGDK installations automatically use an overwrite fallback when their package permissions prohibit atomic file replacement. F5, F11, and F12 remain available when camera adjustments or their regular hotkeys are disabled. Changes to `Developer Console` still require a game restart.

F12 opens the in-game overlay and, while it is open, adds a removable `0.0001x` entry to the game's native slow-motion stack. This effectively freezes gameplay while keeping rendering, the active camera profile, camera hotkeys, and F11 saving operational. Closing the overlay (F12 or Escape) removes only the mod's entry; menu pauses and authored combat slow motion can be added or removed in between without being captured as a new restore value. Set `FreezeOnF12 = false` in `[Overlay]` to keep game time running while the overlay is open.

### Combat, Vehicle, and Obstructed camera adjustments
- Each profile has its own configuration section with `Enabled`, `UseGameplayValues`, and the four camera offsets.
- The Combat profile activates while the player is in battle and blends with the gameplay profile over `TransitionTime` seconds (0 = instant).
- The Vehicle profile activates while the player is inside the vehicle's interior.
- The Obstructed profile activates while camera collision is pushing the camera closer and blends with its own `TransitionTime`. It is most useful with a large `CameraDistanceOffset`: give the obstructed profile a smaller distance offset so the camera stops fighting the wall.

### Ku attack and finisher camera adjustments
- Ku attack cameras and finishing-move killcams have independent configuration sections.
- `UseGameplayValues = true` applies the current gameplay values, including hotkey changes, to that profile. When the combat profile is active, they follow the combat values.
- Set `UseGameplayValues = false` to use the separate FOV, distance, and X/Y offsets in the relevant section.
- `DisableRadialBlur = true` suppresses Ku's 16:9-authored radial-blur overlay, which otherwise distorts the image on ultrawide displays. It does not disable normal motion blur or other post-processing.
- `DisableConcentrationBlur = true` suppresses the separate 16:9-authored concentration post-process only while a Finisher ability is active.
- Finishers are identified by their active finisher ability and Grapple Level Sequence camera. Story and event cutscenes remain unmodified.

### Enemy gauge fix
- `[Enemy Gauge Fix]` controls the enemy status bar repair. It only applies above 2560x1440; lower resolutions keep the original look.
- `FillScaleX/Y`, `BossFillScaleX/Y`, and `StaggerFillScaleX/Y` fine-tune how the rebuilt fill sits inside each bar frame. Change a value and press F5; the next hit on an enemy applies it.

## Antivirus false positives
Windows Defender may flag `BeastOfReincarnationFix.asi` with a generic machine-learning verdict such as `Trojan:Win32/Wacatac.H!ml`. This is a **false positive**: the plugin is an unsigned DLL that hooks game functions and polls hotkeys — behavior that heuristic scanners commonly misclassify. The full source code is available in this repository and every release can be built from it.

If your antivirus quarantines the file:
1. Open **Windows Security → Virus & threat protection → Protection history**, select the detection and choose **Restore** / **Allow**.
2. Add the game's binaries folder to the exclusions (**Virus & threat protection settings → Exclusions**) so future launches are not blocked.

Each release is also submitted to Microsoft as a false positive so that Defender stops flagging it after a definition update.

## Compatibility
This plugin replaces the separate `SUWSF` aspect-ratio patch and UE4SS `UltrawideUI` camera script. Remove `SUWSF.asi`, `SUWSF.ini`, and `ue4ss\Mods\UltrawideUI` before using this fix. A proxy DLL such as `winmm.dll` that was installed only for that package should also be removed; the release includes its own `dsound.dll` ASI loader.

No separate installation of BeastOfReincarnationFix is required — all of its features are included.

## Screenshots
| ![BeastOfReincarnation_32by9_cutscene](.forgejo/images/BeastOfReincarnation_32by9_cutscene.jpg) |
|:--------------------------:|
| 32:9 Cutscene |

## Credits
[BeastOfReincarnationFix](https://codeberg.org/Lyall/BeastOfReincarnationFix) by Lyall, the foundation of this mod.
[Ultimate ASI Loader](https://github.com/ThirteenAG/Ultimate-ASI-Loader) for ASI loading.
[mINI](https://github.com/metayeti/mINI) for ini reading.
[safetyhook](https://github.com/cursey/safetyhook) for hooking.
