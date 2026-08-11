# 04 — Prior Art: Injected Upscaling & Frame Generation

Research agent 4. Method: repos cloned to
`…\scratchpad\prior-art\` and read at source level. Every claim is tagged:

- **CONFIRMED** — I read the code that implements it.
- **HIGH_CONFIDENCE** — read adjacent code/config/docs by the authors, mechanism unambiguous.
- **LIKELY** / **SPECULATIVE** / **UNKNOWN** — inference, secondary sources, or no evidence.

---

## 0. Executive summary (read this first)

The single most important finding of this investigation:

> **OptiScaler already implements our exact core concept, end to end, and can drive
> real NVIDIA DLSS-G (`sl.dlss_g`) from inputs harvested out of the game's own
> upscaler call — in games with no native DLSS-FG support.** (CONFIRMED)

Its config exposes an orthogonal **FG Input × FG Output** matrix. `FGInput=upscaler`
(harvest depth/MVs/camera from the game's DLSS/FSR/XeSS `EvaluateFeature` call) combines
with `FGOutput=dlssg` (OptiScaler ships its *own* Streamline DLLs + `nvngx_dlssg.dll` and
acts as the Streamline *application*). This is the same architecture our mod is building.

Second most important finding, which directly addresses the coordinator's question about
our `FSceneView` pattern hook:

> **OptiScaler does not extract camera matrices from the engine at all.** It reconstructs
> a projection matrix from `(nearPlane, farPlane, verticalFOV, aspectRatio)` via
> `XMMatrixPerspectiveFovRH`, and where the game does not supply those three scalars
> through NGX it falls back to **hand-tuned INI constants** (`VerticalFov=60`,
> `CameraNear=0.1`, `CameraFar=10000`). It passes **`clipToPrevClip = identity`** to
> Streamline. (CONFIRMED) The project that *did* do per-game camera pattern-scanning —
> CyberFSR2, OptiScaler's own ancestor — **abandoned that approach**, and its
> `ViewMatrixHook.cpp` is a monument to why (one bespoke multi-level pointer chain per
> game, per game version). This is strong evidence that our `FSceneView` hook is
> optional scaffolding, not a requirement.

Third: per-game cost scales with *how far below the API you reach*.

| Project | Where it taps | Per-game special cases |
|---|---|---|
| dlssg-to-fsr3 | standardized `DLSSG.*` NGX params | **~3** (CONFIRMED) |
| OptiScaler | game's upscaler call + generic resource tracking | **~190 exe entries / 55 quirk flags** (CONFIRMED) |
| CyberFSR2 | AOB-scanned engine camera struct | **1 per game, hard-coded** (CONFIRMED) |

### Direct comparison with our mod

Our mod harvests inputs from a hook on `NVSDK_NGX_D3D12_EvaluateFeature` (the game's
DLSS-SR call). OptiScaler does **exactly this**, in `FGInput::Upscaler` mode — see §1.2.
Point-by-point:

| Concern | OptiScaler (CONFIRMED) | Implication for us |
|---|---|---|
| Owning the NGX entry point | Exports the whole `NVSDK_NGX_*` surface; hooks `LoadLibrary*` and returns **its own HMODULE** when the game asks for `nvngx.dll` | Same trick works from a `dxgi.dll` proxy — §1.1 |
| MVs | `NVSDK_NGX_Parameter_MotionVectors`, tried with **both** typed and `void**` getters | Copy the double-`Get` idiom |
| Depth | `NVSDK_NGX_Parameter_Depth`, optional compute rescale to display res | Ditto |
| Scale/jitter/reset | `MV_Scale_X/Y`, `Jitter_Offset_X/Y`, `Reset`; `mvecScale = gameScale / mvTexDim` | Formula is load-bearing — get it exactly right |
| Semantics | Read from the feature's own flags: `LowResMV`, `DepthInverted`, `JitteredMV`, `IsHdr` | Do not infer what the game already told you |
| **Camera** | **No engine hook.** near/far/vFOV from `FSR.*` NGX keys **or INI constants (60°, 0.1, 10000)**; matrix synthesized; `clipToPrevClip = identity` | Our `FSceneView` hook is an *upgrade*, not a prerequisite — §1.4, §5, §8 |
| Buffer lifetime | Explicit 5-state validity enum; depth/MV usually tagged in place, **not copied** | Their enum is the right decomposition |
| Resource states | **6 INI-overridable barrier states + 2 UE-specific quirks** | Never hard-code the "before" state in UE — §1.9 |
| Swapchain | Streamline-created, `ALLOW_TEARING`; `beastofreincarnation` needs `AlwaysCaptureFSRFGSwapchain` | Our target title is already a known swapchain edge case |
| `sl.dlss_g` gates | 4 JSON patches: `hooks`, `exclusive_hooks`, `external.feature.tags`, `vsync.supported`, `external.hws.required` | The concrete list of gates we will hit — §1.5 |

---

## 1. OptiScaler — the central case

**Project:** OptiScaler (formerly CyberXeSS)
**URL:** https://github.com/optiscaler/OptiScaler (formerly cdozdil/OptiScaler; author "Nitec"/cdozdil)
**Active:** Very active. HEAD `a2b3418`, **2026-08-10** (CONFIRMED)
**License:** **GPL-3.0** (`LICENSE`). Vendors FreeType (FTL), imgui, Detours, spdlog, magic_enum, simpleini, nlohmann/json. (CONFIRMED)
**Supported engines:** engine-agnostic by design. Explicit engine *awareness* only as `GameEngineType { Unity, Unreal, Katana, Other }` and a `ForceUnrealEngine` quirk — used to pick resource-barrier behaviour, not for introspection. (CONFIRMED)
**Supported APIs:** D3D11, D3D12, Vulkan for upscaling; **frame generation is D3D12-only**. (CONFIRMED)
**Supported games:** any game shipping DLSS2+/FSR2+/XeSS. ~190 exes carry explicit quirks; the compatibility list is far larger. **Note: `beastofreincarnation-win64-shipping.exe` is already in OptiScaler's quirk table** — see §1.9.

### 1.1 Hook strategy (exact)

Filename-driven proxy. `dllmain.cpp` lowercases its own module filename and switches
behaviour (CONFIRMED, `dllmain.cpp:349-790`). Nine accepted names:

`version.dll`, `winmm.dll`, `wininet.dll`, `dbghelp.dll`, `winhttp.dll`, `dxgi.dll`,
`d3d12.dll`, `OptiScaler.dll` (via an ASI loader), `OptiScaler.asi`.

For each it loads the real system DLL and forwards every export
(`exports/dxgi.h`, `exports/winmm.h`, … — full `FARPROC` tables plus hand-written
thunks; `Source.def` has 864 lines of export forwarding). `State::workingMode` becomes
`Dxgi` / `D3d12` / `Other`. (CONFIRMED)

**The mechanism that matters most for us** — how a `dxgi.dll` proxy becomes the game's
NGX provider (CONFIRMED, `hooks/LibraryLoad_Hooks.cpp:72-105`):

```cpp
if (Config::Instance()->EnableDlssInputs.value_or_default() && CheckDllNameW(&libName, &nvngxNamesW) && ...)
{
    LOG_INFO("nvngx call: {0}, returning this dll!", libNameA);
    // returns OptiScaler's own HMODULE
}
```

OptiScaler hooks `LoadLibrary*` (kernel32/kernelbase/**ntdll `LdrLoadDll`**, selectable
per game via the `DontUseNtDllHooks` / `KernelBaseHooks` quirks) and, when the game asks
for `nvngx.dll` / `_nvngx.dll`, **hands back its own module handle**. Because OptiScaler
exports the whole `NVSDK_NGX_*` surface, the game's subsequent `GetProcAddress` resolves
into OptiScaler. A single `dxgi.dll` file therefore serves as DXGI proxy *and* NGX
implementation. Requests for `nvngx_dlss.dll` are separately redirected to a
user-configurable path (`NVNGX_DLSS_Library`). (CONFIRMED)

Beyond that it hooks, via **Microsoft Detours**: DXGI factory vtables, `D3D12CreateDevice`,
D3D12 device + command-list + command-queue vtables, `sl.interposer.dll` exports, each
Streamline plugin's `slGetPluginFunction`, NVAPI, Reflex, `amdxc64`, Vulkan, and
advapi32/crypt32/wintrust/gdi32 (signature-check and registry spoofing). (CONFIRMED)

### 1.2 How motion vectors are obtained

**This is our core concept, implemented.** Path: `FGInput::Upscaler`
(`inputs/FG/Upscaler_Inputs_Dx12.cpp`, CONFIRMED).

`NVSDK_NGX_D3D12_EvaluateFeature` is OptiScaler's own export
(`inputs/NVNGX_DLSS_Dx12.cpp:1105`). Around the actual upscale it calls
`UpscalerInputsDx12::UpscaleStart(cmdList, params, feature)` (line 1062) and
`UpscaleEnd(...)` (line 1072). `UpscaleStart` simply reads the NGX parameter block the
game just filled in:

```cpp
ID3D12Resource* paramVelocity = nullptr;
if (InParameters->Get(NVSDK_NGX_Parameter_MotionVectors, &paramVelocity) != NVSDK_NGX_Result_Success)
    InParameters->Get(NVSDK_NGX_Parameter_MotionVectors, (void**) &paramVelocity);
```

(the double `Get` handles games that stored the pointer with the wrong-typed setter — a
cheap, generic robustness trick worth copying). It then wraps the resource in a
`Dx12Resource{type=Velocity, cmdList, state, validity, width, height}` and calls
`fg->SetResource(&setResource)`. (CONFIRMED)

Resolution is decided from the upscaler feature's own flags, not guessed:
`feature->LowResMV()` selects `RenderWidth/Height` vs `TargetWidth/Height`. Resource
state is `Config::MVResourceBarrier`, defaulting to
`D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE` — i.e. **an INI-overridable guess about
the barrier state**, which is exactly the kind of thing that needs a per-game override
(`DontUseUnrealMVBarriers` exists as a quirk for UE titles that crash on it). (CONFIRMED)

Other MV sources exist as separate `FGInput` modes: `DLSSG` (intercept the game's
`slSetTag`/`slSetTagForFrame`/`slEvaluateFeature` — §1.5), `FSRFG`/`FSRFG30`
(intercept FFX dispatch descriptors), `NvngxFG` (intercept the game's NGX DLSSG calls).

### 1.3 How depth is obtained

Same call, `NVSDK_NGX_Parameter_Depth` (CONFIRMED, `Upscaler_Inputs_Dx12.cpp:189-240`).
Two notable wrinkles:

- Optional **compute pre-pass** `FGEnableDepthScale` running `shaders/depth_scale/DS_Dx12`
  to rescale depth into a fresh UAV before tagging — because the game's depth is at render
  resolution while FG wants display resolution.
- Optional **`FGResourceFlip`** — a compute flip of MV and depth, applied *only* in
  `FGInput::Upscaler` mode (`DLSSG_Dx12.cpp:986`). This exists because engines disagree on
  texture origin; the `IgnoreTagsWithoutHudlessForFG` quirk comment says explicitly it
  "fixes flipped Unity MVs/Depth". (CONFIRMED)

`FG_Flags::InvertedDepth` comes from `feature->DepthInverted()` — read from the NGX flags
the game set, not inferred. (CONFIRMED)

### 1.4 How camera data is obtained — **no engine introspection**

(CONFIRMED, `Upscaler_Inputs_Dx12.cpp:34-92`, `framegen/dlssg/DLSSG_Dx12.cpp:411-528`,
`OptiTypes.h:24-28`, `OptiScaler.ini:520-540`.)

Order of preference:

1. NGX keys `"FSR.cameraNear"`, `"FSR.cameraFar"`, `"FSR.cameraFovAngleVertical"`,
   `"FSR.viewSpaceToMetersFactor"` (`OptiKeys::FSR_*`). These are only present if the game
   drives FSR2/FSR3/FFX through the NGX parameter block. **A plain DLSS-SR game supplies
   none of them** — standard DLSS-SR NGX params carry no near/far/FOV.
2. Fallback to INI: `VerticalFov` (default **60.0°**), `CameraNear` (**0.1**),
   `CameraFar` (**10000.0**), or `HorizontalFov` converted via
   `GetVerticalFovFromHorizontal(hFov, targetW, targetH)`. If depth is inverted it
   **swaps near and far**.

Then, for the DLSS-G output path, it *synthesizes* the matrices Streamline wants:

```cpp
cameraViewToClip = XMMatrixPerspectiveFovRH(_cameraVFov[f], _cameraAspectRatio[f],
                                            _cameraNear[f], _cameraFar[f]);
clipToCameraView = XMMatrixInverse(nullptr, cameraViewToClip);
auto prev = XMMatrixIdentity();
…
memcpy(&constData.clipToPrevClip, &temp, sizeof(sl::float4x4));   // identity
memcpy(&constData.prevClipToClip, &temp, sizeof(sl::float4x4));   // identity
```

`cameraPos/Up/Right/Fwd` are set to a canonical basis `(0,0,0)/(1,0,0)/(0,1,0)/(0,0,1)`
unless someone else supplied real values (`SetCameraData` exists but no caller supplies it
in the `Upscaler` path). `constData.cameraMotionIncluded = eTrue`,
`motionVectors3D = eFalse`. (CONFIRMED)

**Implication for us:** a shipping, widely-used mod drives DLSS-G with a fabricated
perspective matrix, identity reprojection, and a fake camera basis. Camera *matrices* are
apparently not load-bearing for `sl.dlss_g` — the tagged MV + depth buffers plus
`mvecScale`/`jitterOffset`/`depthInverted` are. Our `FSceneView` pattern hook buys accuracy
(and correct near/far/FOV without INI tuning), but the evidence says it is **not the
critical path**, and it is the one component that costs a per-game, per-patch signature.

MV scaling is the piece that *must* be right (CONFIRMED, `DLSSG_Dx12.cpp:500`):

```cpp
constData.mvecScale.x = _mvScaleX[fIndex] / (float) mv->width;
constData.mvecScale.y = _mvScaleY[fIndex] / (float) mv->height;
```

i.e. the game's own `NVSDK_NGX_Parameter_MV_Scale_X/Y` divided by MV texture dimensions —
converting pixel-space MVs to the normalized space Streamline expects.

### 1.5 DLSS/Streamline integration — how it drives `sl.dlss_g` itself

`framegen/dlssg/DLSSG_Dx12.cpp` (CONFIRMED). OptiScaler behaves as the Streamline
*application*:

1. Loads its own `sl.interposer.dll` from an `OptiScaler/streamline` folder via
   `StreamlineProxy`, `slInit`, `InitWithD3D12(device)`.
2. **Creates the swapchain through Streamline**: upgrades the game's `IDXGIFactory` with
   `StreamlineProxy::UpgradeInterface()`, calls `SetFeatureLoaded(sl::kFeatureDLSS_G, true)`,
   then `CreateSwapChain` / `CreateSwapChainForHwnd`, forcing
   `DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING`. Queries `slDLSSGGetState` for
   `numFramesToGenerateMax` and `bIsDynamicMFGSupported`.
3. Per frame: `slGetNewFrameToken(&frameId)`, `slSetConstants(constData, token, viewport)`,
   `slDLSSGSetOptions(mode=eOn, numFramesToGenerate, queueParallelismMode=eBlockPresentingClientQueue)`,
   `slReflexSetOptions(eLowLatency, useMarkersToOptimize = ReflexHooks::gameIsSendingMarkers())`.
4. Resources are tagged with `slSetTagForFrame(*frameToken, viewport, &tag, 1, cmdList)`
   mapping `Depth→kBufferTypeDepth`, `Velocity→kBufferTypeMotionVectors`,
   `HudlessColor→kBufferTypeHUDLessColor`, `UIColor→kBufferTypeUIColorAndAlpha`, with
   `lifecycle = eValidUntilPresent | eOnlyValidNow` and an `extent` rect.
5. Bails out cleanly when `Depth` or `Velocity` is missing for the frame
   ("Depth or Velocity is not ready, skipping").

**The four JSON patches are the most directly reusable trick in this whole report**
(CONFIRMED, `hooks/Streamline_Hooks.cpp:845-905`). OptiScaler hooks
`sl.dlss_g`'s `slOnPluginLoad` and rewrites the plugin's JSON config before Streamline
parses it:

```cpp
configJson["hooks"].clear();                       // kill DLSSG's own swapchain hooks
configJson["exclusive_hooks"].clear();
configJson["external"]["feature"]["tags"].clear(); // "We handle the DLSSG resources"
configJson["vsync"]["supported"]      = true;      // disable eVSyncOffRequired
configJson["external"]["hws"]["required"] = false; // disable eHardwareSchedulingRequired (HAGS)
```

That is: *(a)* stop `sl.dlss_g` from installing its own Present/swapchain hooks so the host
mod owns presentation, *(b)* stop it from demanding that the app declare tags the plugin's
way, *(c)* defeat the "VSync must be off" gate, *(d)* **defeat the HAGS requirement**. It
additionally spoofs the reported GPU architecture (`spoofArch(arch, sl::kFeatureDLSS_G)`)
around `slOnPluginLoad`, and for Vulkan clears required extensions/features and zeroes
required queue counts.

There is also a full Streamline-1.x compatibility path
(`hkdlssg_slGetPluginJSONConfig_sl1`, `PatchSL1PluginJson`) and an
`inputs/include/sl.param/parameters.cpp` reimplementation of Streamline's parameter store.

`FGOutput::NvngxFG` / `DLSSGWithNvngx` interoperate with Nukem's
`dlssg_to_fsr3_amd_is_better.dll` or `dlss-enabler-headless.dll`.

### 1.6 How Present is intercepted

`hooks/FG_Hooks.cpp` (1420 lines) + `hooks/DxgiFactory_Hooks.cpp` +
`DxgiFactory_WrappedCalls.cpp` (CONFIRMED). It intercepts factory creation
(`CreateDXGIFactory/1/2`), then `CreateSwapChain` / `CreateSwapChainForHwnd` /
`CreateSwapChainForCoreWindow` / `CreateSwapChainForComposition`, substituting the
FG-owned swapchain and remembering `currentRealSwapchain` / `currentFGSwapchain` /
`currentSwapchainDesc`. It wraps `ResizeBuffers`, `SetFullscreenState`, `Present`,
`Present1`. `FGPreserveSwapChain` reuses an existing FG swapchain on the same HWND rather
than recreating (with `DoNotPreserveFGSwapChain` as the per-game escape hatch, needed by
~6 games). `AlwaysCaptureFSRFGSwapchain` and `NoFSRFGFirstSwapchain` handle games that
create throwaway swapchains at boot. Fullscreen is a recurring problem: XeFG output forces
borderless (`ForceBorderlessWhenUsingXeFG`) and overrides VSync
(`OverrideVsyncWhenUsingXeFG`). (CONFIRMED)

### 1.7 HUD-less discovery (OptiFG "HUDfix") — the generic-capture machinery

`resource_tracking/ResTrack_dx12.cpp` (2239 lines) + `hudfix/Hudfix_Dx12.cpp` (930 lines).
(CONFIRMED)

ResTrack Detour-hooks, on the **device**: `CreateRenderTargetView` (vtable slot 20),
`CreateShaderResourceView` (18), `CreateUnorderedAccessView` (19),
`CreateDescriptorHeap`, `CopyDescriptors`, `CopyDescriptorsSimple`, and
`ID3D12Resource::Release`; on **command lists**: `OMSetRenderTargets`,
`SetGraphicsRootDescriptorTable`, `SetComputeRootDescriptorTable`, `DrawInstanced`,
`DrawIndexedInstanced`, `Dispatch`, `ExecuteBundle`, `Close`; on **queues**:
`ExecuteCommandLists`. It maintains descriptor-heap ↔ CPU/GPU-handle ↔ resource maps so
that at every draw/dispatch it knows which resource is bound where, and offers each
candidate to `Hudfix_Dx12::CheckForHudless`.

The candidate filter `Hudfix_Dx12::CheckResource` is a pure heuristic:

- non-zero dimensions;
- dimensions **equal** to the swapchain, or within **±1/8** if `FGRelaxedResolutionCheck`
  (then flagged `extended` and centre-blitted);
- reject `RAYTRACING_ACCELERATION_STRUCTURE | ALLOW_DEPTH_STENCIL | VIDEO_DECODE_REFERENCE_ONLY | DENY_SHADER_RESOURCE | VIDEO_ENCODE_REFERENCE_ONLY`;
- **format equal or in the same "format group"** as the swapchain (11 hand-written groups
  in `GetFormatGroup`), or anything at all if `FGHUDFixExtended`.

Then a stateful accept/blacklist loop (`FGResourceBlocking`) with hard-coded magic
numbers: a resource unused for **>6** frames with `useCount<100` is blocked; blocked
resources get a **69-frame** retry window and are re-admitted if used **>19** times in it;
a resource re-admitted more than **2** times is banned permanently (`dontReuse`); capture
attempts per frame are capped at **999** and gated by `FGHUDLimit`. (CONFIRMED)

This is the honest cost of *generic* buffer discovery: ~3200 lines of hooks plus a tuned
state machine, and **`DisableHudfix` is nonetheless applied to ~20 games** because it is
still wrong for them. Taking buffers from the upscaler call instead of discovering them is
enormously cheaper — which is precisely why `FGInput::Upscaler` exists.

### 1.8 Frame pacing / low latency

`misc/FrameLimit.cpp`, `low_latency/` with pluggable backends (Reflex, AMD AntiLag 2,
LatencyFlex, XeLL, "uell"), plus a vendored copy of fakenvapi under `nvapi/fakenvapi/`.
`FTInput` selects the frametime source: `0` = from the FG runtime, `1` = time between
Present calls, `2` = zero (XeFG only). An INI note records that Nvidia **Flip Metering**
causes a "thick frametime graph" with NukemFG and needs fakenvapi to fix. (CONFIRMED)

### 1.9 Per-game profiles / quirks — quantified

`misc/Quirks.h` (613 lines), matched on lowercased exe name; `QUIRK_ENTRY_UE(x)` expands to
both `x-win64-shipping.exe` and `x-wingdk-shipping.exe`. (CONFIRMED)

- **55 distinct quirk flags** in `enum class GameQuirk`
- **188 `QUIRK_ENTRY` lines**, 40 of them the `_UE` macro → **~228 exe patterns**, ~190 distinct titles
- Typical title carries **1–4** quirks; worst case `007firstlight.exe` carries **6**
- `OptiScaler.ini` adds **306 settings across 37 sections**, a large fraction of which exist
  as per-game workarounds — including **41 options in `[OptiFG]` alone** and a section
  literally named **`[Hotfix]`**

**The `[Hotfix]` section is worth reading as a checklist of what breaks in practice**
(CONFIRMED): `ManualInputPolling` (WndProc hooking fails), `SimulateWaitableObject`
(FG swapchain waitable-object emulation), `CreateD3D12DeviceForLuma` (must beat ReShade to
device creation), `PreferDedicatedGpu` / `PreferFirstDedicatedGpu`,
`RoundInternalResolution`, `SkipFirstFrames`, `RestoreComputeSignature` /
`RestoreGraphicSignature` / `ExtendedStateRestore` (the game's root signature must be put
back after we dispatch on its command list), and **six manual resource-state overrides**:

```ini
; Color texture resource state to fix for rainbow colors on AMD cards (for mostly UE games)
ColorResourceBarrier=auto
; For UE engine games on AMD, set MotionVector to 8 (D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
MotionVectorResourceBarrier=auto
DepthResourceBarrier=auto
ColorMaskResourceBarrier=auto
ExposureResourceBarrier=auto
OutputResourceBarrier=auto
```

**This is the single most actionable UE-specific warning in the report:** the
`D3D12_RESOURCE_STATES` of the buffers handed to us through the NGX parameter block are
*not* reliably what the API implies, they differ in UE, and OptiScaler had to expose six
user-tunable knobs plus two UE barrier quirks (`DontUseUnrealMVBarriers`,
`DontUseUnrealColorBarriers`) to cope. Any code we write that transitions the game's MV or
depth resource must treat the "before" state as configurable, not assumed.

One further nuance about how OptiFG actually ships (CONFIRMED, `[OptiFG]` comments):
`HUDFix=auto` **defaults to false**, with the comment *"Might cause crashes, especially with
Async"*, and `HUDFixExtended` warns *"Might cause crash and slowdowns."* So in its default
configuration OptiFG interpolates the **final, HUD-included** image and accepts HUD
ghosting; the ResTrack/Hudfix machinery of §1.7 is opt-in. That recalibrates the earlier
table: hudless capture is not a solved problem even in the most mature project here.

Representative quirk semantics (CONFIRMED, from the enum + comments):

| Quirk | Meaning |
|---|---|
| `DisableDxgiSpoofing` | ~90 titles: spoofing an NVIDIA GPU breaks RT / crashes / trips "unsupported GPU" |
| `DisableHudfix` | ~20 titles: the HUD-less heuristic is simply wrong there |
| `DisableFSR2Inputs` / `DisableFSR3Inputs` | game's FFX use is custom/crashy |
| `RestoreComputeSigOnNvidia/NonNvidia`, `ExtendedSigRestore` | RE Engine ("Crapcom Games") root-signature restoration |
| `DontUseUnrealMVBarriers` / `DontUseUnrealColorBarriers` | **UE titles crash on upscaler init with OptiScaler's barrier assumptions** (Returnal, Hellblade, Sackboy, Outriders, The Medium, Observer, Pumpkin Jack, Mortal Shell) |
| `ForceUnrealEngine` | engine autodetect fails (Ghostwire, FF7 Rebirth, Ghostrunner 1/2, MechWarrior 5, Soulstice, The Persistence) |
| `IgnoreTagsWithoutHudlessForFG` | ZZZ: "fixes flipped Unity MVs/Depth" |
| `DontUseNtDllHooks` / `KernelBaseHooks` | which loader hook works (anti-tamper) |
| `CreateSLOnThe2ndDevice` | Witcher 3 creates a throwaway D3D12 device at boot; SL must init on the second |
| `SkipFirst10Frames`, `FastFeatureReset`, `AllowedFrameAhead2`, `DisableResizeSkip` | timing/lifecycle races |
| `SpoofRegistry` | Black Myth: Wukong, to make the DLSS-FG option appear |
| `PregmataFixDLSSModes`, `HitmanReflexHacks`, `CyberpunkHudlessState`, `FSRFGHudlessMismatchFixup` | single-game hacks |

**Directly relevant to us:**

```cpp
// Beast of Reincarnation
QUIRK_ENTRY_UE(beastofreincarnation, GameQuirk::DisableFSR2Inputs, GameQuirk::DisableFSR3Inputs,
               GameQuirk::AlwaysCaptureFSRFGSwapchain),
```

Our target title is already profiled in OptiScaler: its FSR2/FSR3 input paths are disabled
(so DLSS inputs are the usable ones — consistent with our `NVSDK_NGX_D3D12_EvaluateFeature`
hook), and its swapchain needs `AlwaysCaptureFSRFGSwapchain`, i.e. **the game creates a
swapchain OptiScaler would otherwise skip**. That is a concrete, pre-validated warning for
our own swapchain interception.

Also relevant, from the README (CONFIRMED): *"For **Unreal Engine** games, only UE XeSS →
Opti XeSS/FSR4 work"* and *"the **Unreal Engine plugin** does not provide depth"* for XeSS.
And: *"With Unreal Engine games, you might need ini tweaks for FSR inputs."* UE's upscaler
plugins are inconsistent about what they hand to the vendor API — a caution for any plan
that assumes the DLSS-SR call always carries a usable depth buffer.

### 1.10 What we can reuse conceptually / what we must not copy

**Reuse (concepts):**
- The `FGInput` × `FGOutput` separation. It is the right abstraction and it is what lets one
  input harvester feed FSR-FG, XeFG *and* DLSS-G.
- Driving `sl.dlss_g` as the application with our own bundled Streamline, tagging via
  `slSetTagForFrame`, `slSetConstants`, `slDLSSGSetOptions`, `slReflexSetOptions`.
- **The `slOnPluginLoad` JSON patches** — clearing `hooks`/`exclusive_hooks`,
  clearing `external.feature.tags`, `vsync.supported=true`, `external.hws.required=false`.
- Returning our own `HMODULE` for `nvngx.dll` from a hooked `LoadLibrary*`.
- `mvecScale = gameMvScale / mvTextureDim`.
- Reconstructing the projection matrix from near/far/vFOV + identity `clipToPrevClip`
  as a **baseline** that provably works, with our `FSceneView` data as an upgrade.
- The double-typed `Get` on NGX parameters.
- Bailing out of dispatch when depth or MV is not ready for the frame index.

**Do not copy:** any OptiScaler source. It is **GPL-3.0**; copying code obliges us to
license our whole mod GPL-3.0 and publish source. Concepts, API-call sequences and the
public Streamline/NGX interfaces are not copyrightable, but the ResTrack/Hudfix state
machine with its specific magic numbers, `Quirks.h`, and the JSON-patch code as written are
expressive works — reimplement from the documented behaviour, do not transcribe. If we ever
want to *ship* their FG backend, the clean route is loading their DLL as a separate
component, not vendoring source.

**Relevant source files:**
`OptiScaler/inputs/FG/Upscaler_Inputs_Dx12.cpp`, `inputs/NVNGX_DLSS_Dx12.cpp`,
`framegen/dlssg/DLSSG_Dx12.cpp`, `framegen/IFGFeature.h`, `framegen/IFGFeature_Dx12.cpp`,
`framegen/nvngx/Nvngx_FG.cpp`, `hooks/Streamline_Hooks.cpp`, `hooks/FG_Hooks.cpp`,
`hooks/LibraryLoad_Hooks.cpp`, `hooks/DxgiFactory_Hooks.cpp`,
`resource_tracking/ResTrack_dx12.cpp`, `hudfix/Hudfix_Dx12.cpp`, `misc/Quirks.h`,
`State.h`, `OptiTypes.h`, `dllmain.cpp`, `exports/*.h`, `Source.def`, `OptiScaler.ini`.

---

## 2. dlssg-to-fsr3 (Nukem9)

**URL:** https://github.com/Nukem9/dlssg-to-fsr3
**Active:** HEAD `0e253f6`, **2025-03-16** — maintained but slow (CONFIRMED)
**License:** **GPL-3.0** (`LICENSE.md`) (CONFIRMED)
**Supported games:** only games with **native DLSS-G**. Wiki-maintained compatibility list. (CONFIRMED)
**GPUs:** targets GTX 1600 / RTX 2000 / RTX 3000 (no native FG). (CONFIRMED)

### What interface does it actually reimplement?

Not `sl.dlss_g`. It replaces **`nvngx_dlssg.dll`** — the NGX snippet that `sl.dlss_g`
loads underneath itself. Its own source comment is the clearest statement of the Streamline
stack I found anywhere (CONFIRMED, `source/wrapper_generic/DllMain.cpp:4-9`):

```
// sl.interposer.dll  loads  sl.common.dll
// sl.common.dll      loads  _nvngx.dll       <- we are here
// _nvngx.dll         loads  nvngx_dlssg.dll  <- intercept this stage
```

**Hook strategy:** a small generic shim (`version.dll` / `winhttp.dll` / `dbghelp.dll`, or
the NVNGX method with a replacement `nvngx.dll`) that IAT-redirects `LoadLibraryW`,
`LoadLibraryExW`, `FreeLibrary` (and optionally `GetProcAddress`, "aggressive hooking") in
`sl.interposer.dll`, `sl.common.dll`, `sl.dlss_g.dll`, `_nvngx.dll`; any load of
`nvngx_dlssg.dll` is remapped to `dlssg_to_fsr3_amd_is_better.dll`. It also normalizes
**OTA plugin paths** (`…/NGX/models/dlssg/versions/…` → `nvngx_dlssg.dll`), and
brute-forces `sl.interposer.dll` out of five known UE plugin locations —
directly useful to us (CONFIRMED):

```
sl.interposer.dll
..\..\..\Engine\Plugins\Streamline\Binaries\ThirdParty\Win64\sl.interposer.dll
..\..\..\Engine\Plugins\Runtime\Nvidia\Streamline\Binaries\ThirdParty\Win64\sl.interposer.dll
..\..\..\Engine\Plugins\Runtime\Nvidia\StreamlineCore\Binaries\ThirdParty\Win64\sl.interposer.dll
streamline\sl.interposer.dll
```

**Inputs consumed** — the 42 `DLSSG.*` NGX parameter keys the game (via Streamline) already
provides (CONFIRMED, grep over `source/`): `DLSSG.Depth`, `DLSSG.MVecs`, `DLSSG.HUDLess`,
`DLSSG.Backbuffer`, `DLSSG.BidirectionalDistortionField`, `DLSSG.OutputInterpolated`,
`DLSSG.OutputReal`, `DLSSG.MvecScaleX/Y`, `DLSSG.JitterOffsetX/Y`, `DLSSG.MvecDilated`,
`DLSSG.MvecJittered`, `DLSSG.DepthInverted`, `DLSSG.ColorBuffersHDR`, `DLSSG.Reset`,
`DLSSG.CameraViewToClip`, `DLSSG.CameraNear/Far/FOV`, `DLSSG.OrthoProjection`,
`DLSSG.MultiFrameCount/Index/Max`, `DLSSG.CmdQueue`, `DLSSG.CmdAlloc`,
`DLSSG.{Depth,MVecs,HUDLess}Subrect{Width,Height}`, `DLSSG.EnableInterp`,
`DLSSG.MustCallEval`, `DLSSG.FlushRequired`, …

**Camera handling — the exact inverse of OptiScaler's, and very useful to us**
(CONFIRMED, `source/maindll/FFFrameInterpolator.cpp:380-460`). It *decomposes* the
projection matrix to recover near/far/vFOV:

```cpp
// a 0 0 0 / 0 b 0 0 / 0 0 c e / 0 0 d 0
const double b = projMatrix[1][1], c = projMatrix[2][2], d = projMatrix[3][2], e = projMatrix[2][3];
if (e < 0.0) { near = (c==0) ? 0 : d/c;   far = d/(c+1.0); }
else         { near = (c==0) ? 0 : -d/c;  far = -d/(c-1.0); }
if (DepthInverted) std::swap(near, far);
CameraFovAngleVertical = 2.0 * atan(1.0 / b);
```

with fallbacks whose comments are instructive about real-world data quality: identity
matrices from RTX Remix titles are rejected; `DLSSG.CameraFOV` is *"degrees in some games,
radians in others — who knows"* so anything `>10.0` is treated as degrees; a `CameraFar` of
0 means an infinite far plane and is nudged to `near+1` to dodge an FSR bug.

**Per-game quirks: only three** (CONFIRMED) —
(1) **Dying Light 2**: the game mis-tags depth as HUD-less (two apparent copy-paste typos),
so `DLSSG.HUDLess` is forced to `nullptr` and post-upscale size forced to swapchain size;
(2) **NvRemixBridge.exe**: no Streamline, so resolve `nvngx.dll` instead;
(3) **MonsterHunterWilds.exe**: anti-tamper — refuse to run with a MessageBox unless
SpecialK or REFramework is present.

**Why so few?** Because it taps a **standardized, already-normalized interface**. This is
the strongest available argument for our architecture: the closer to a vendor API you tap,
the fewer per-game hacks you need.

**Reuse:** the projection-matrix decomposition; the OTA path normalization; the UE
`sl.interposer.dll` search list; the Streamline load-order model.
**Do not copy:** GPL-3.0 source.

**Files:** `source/wrapper_generic/DllMain.cpp`, `source/wrapper_generic/Hooking/Hooks.cpp`,
`source/maindll/FFFrameInterpolator.cpp`, `source/maindll/NGX/NvNGXDirectX12.cpp`,
`source/maindll/FFInterpolator.cpp`.

---

## 3. DLSS Enabler (artur-graniszewski)

**URL:** https://github.com/artur-graniszewski/DLSS-Enabler
**Active:** HEAD `c67224e`, **2025-09-06** (CONFIRMED)
**License:** repo `LICENSE` is **MIT** — but see below. (CONFIRMED)
**Open or closed:** **effectively closed.** The repo contains **no source files at all**
(CONFIRMED: `find . -name '*.cpp' -o -name '*.h'` → empty). It is a distribution/installer
repository: `DLSS Enabler Intro.rtf`, `DLSS enabler.iss` (Inno Setup), prebuilt
`dlss-enabler.asi`, `nvngx.ini`, a bundled `DLLSG mod/` containing Nukem's
`dlssg_to_fsr3_amd_is_better.dll` + `nvngx.dll`, a "NVIDIA Environment" folder, and
`build-optiscaler.ps1`. CI badges show *"Build Installer"* and *"Monitor OptiScaler"* — it
now **auto-rebuilds itself around the latest OptiScaler release**. The MIT `LICENSE`
therefore covers the packaging, not an implementation we can read.

**Architecture as documented** (HIGH_CONFIDENCE, from `Readme (DLSS enabler).txt`):
- Positions itself as: *"Simulate DLSS Upscaler and DLSS-G Frame Generation on any DirectX
  12 GPU in any DirectX 12 game that supports DLSS2 and DLSS3 natively."* — i.e. **requires
  native DLSS-FG**, same limitation as Nukem's mod.
- Composed of: DLSS Enabler's own `dlss-enabler.dll`/`.asi` + **Nukem9 dlssg-to-fsr3** +
  **FakeMichau's nvapi-dummy** (`nvapi64.dll`) + **Nitec's d3d12-proxy** + a DXGI proxy.
- Loadable as `version.dll`, `winmm.dll`, `dxgi.dll` (a "Cyberpunk edition" variant), or as
  an ASI plugin.
- Config via `nvngx.ini` + command line: `--dlss-arch=ada|turing|ampere` (architecture
  spoofing), `--dlss-nvapi=mock|proxy|sys`, `--dlss-reflex=boost`, `--dlss-debug=ultra`;
  `ReflexEmulation=auto` for "basic framerate stabilization" on AMD/Intel.
- Changelog documents per-game/per-tool friction: SpecialK interop, ReShade `dxgi.dll`
  collisions, "proxy error 5 in Forza Horizon 5", LukeFZ-mod conflicts.

OptiScaler's INI even cross-references DLSS Enabler's source for a DLSSG behaviour
(`OptiScaler.ini:696` → `dlss-enabler-main/Utils/DlssgProxy.cpp#L1033`), so an earlier
source tree existed publicly at some point. (CONFIRMED that the reference exists;
UNKNOWN whether that tree is still available.)

**Reuse:** nothing at code level. The useful lesson is the *packaging* pattern — architecture
spoofing + NVAPI mock + proxy DLL as separable components, and `--dlss-nvapi=mock|proxy|sys`
as a user-facing escape hatch.

---

## 4. fakenvapi (FakeMichau) + Reflex spoofing

**URL:** https://github.com/FakeMichau/fakenvapi
**Active:** HEAD `c39271a`, **2026-04-24**; README: *"Project got merged into OptiScaler"*, bundled as `fakenvapi.dll` since OptiScaler 0.9 (CONFIRMED)
**License:** **MIT** (© 2026 Michał Lewandowski) — **the only permissively-licensed FG-adjacent project in this report.** (CONFIRMED)

**What it is:** a fake `nvapi64.dll` that implements the Reflex entry points games call, and
translates them to a real low-latency backend. Implemented NVAPI functions include
`NvAPI_Initialize`, `NvAPI_D3D_SetSleepMode`, `NvAPI_D3D_Sleep`,
`NvAPI_D3D_SetLatencyMarker`, `NvAPI_D3D_GetLatency` (CONFIRMED, `src/fakenvapi.cpp:44-378`,
dispatched through an interface-query table in `src/main.cpp:156-195`). Backends:
**AMD AntiLag 2** (`src/al2_proxy.cpp`), **Vulkan AntiLag+**, **LatencyFlex**, **XeLL**
(`src/fakexell.cpp`), auto-selected. Also has `src/vulkan_hooks.cpp` and `src/spoof.h`.

**Why it matters for FG:** DLSS-G/Streamline gates on Reflex. A game that only enables
Reflex when DLSS-FG is on, or a plugin that requires latency markers, needs *something* to
answer those calls. OptiScaler's INI documents this explicitly: *"Force Reflex state, useful
for games that only enable Reflex when using DLSSG without a separate toggle for Reflex"*,
and *"Fix the thick frametime graph caused by Nvidia's Flip Metering when using NukemFG,
needs Fakenvapi to work"* (CONFIRMED). fakenvapi's own README notes AntiLag 2 **cannot** be
used with native FSR-FG because DLSSG-specific Reflex calls are required.

**Reuse:** MIT — this one we genuinely *can* borrow from, if we ever need to satisfy Reflex
calls or fix FG frame pacing. Also see OptiScaler's `hooks/Reflex_Hooks.cpp` +
`ReflexHooks::gameIsSendingMarkers()`, whose *idea* (detect whether the game sends markers,
and pass `useMarkersToOptimize` accordingly) is worth copying.

---

## 5. CyberFSR2 (PotatoOfDoom) — the ancestor, and the cautionary tale

**URL:** https://github.com/PotatoOfDoom/CyberFSR2
**Active:** **abandoned**, HEAD `ed00f4a`, **2023-09-05** (CONFIRMED)
**License:** **MIT** (© 2022 PotatoOfDoom) (CONFIRMED)
**Supported games:** Cyberpunk 2077, RDR2, Dying Light 2 explicitly; anything DLSS-capable via config. OptiScaler's README: *"This project is based on PotatoOfDoom's excellent CyberFSR2."*

**Hook strategy:** the original **`nvngx.dll` replacement** — ships as `nvngx.dll` and
implements the `NVSDK_NGX_*` surface, mapping the game's DLSS calls onto FSR2. Requires
`DisableSignatureOverride.reg` / `EnableSignatureOverride.reg` to defeat NVIDIA's driver
signature check on NGX snippets. (CONFIRMED)

**MVs / depth:** from the NGX parameter block (`NvParameter.cpp`) — the origin of the whole
"reuse the game's upscaler inputs" idea that OptiScaler generalized.

**Camera — the key evidence for our `FSceneView` question.** `ViewMatrixHook.cpp` +
`scanner.cpp` implement **per-game AOB pattern scans** to locate the engine's camera struct
(CONFIRMED):

```cpp
// Cyberpunk 2077
auto loc = *(uintptr_t*)scanner::GetOffsetFromInstruction(L"Cyberpunk2077.exe", "F3 0F 7F 0D ? ? ? ? E8", 4);
camParams = ((CameraParams*)(loc + 0x60));
// RDR2
auto loc = scanner::GetOffsetFromInstruction(L"RDR2.exe", "4C 8D 2D ? ? ? ? 48 85 DB", 3);
camParams = ((CameraParams*)(loc + 0x60));
```

Dying Light 2 needed a five-level pointer chain across two modules plus an
`extraFOV` addend because *"the real fov is CameraDefaultFOV + extraFOV"*. The file carries
`//TODO check for different executable versions` — i.e. the author knew each game patch
could break it. The fourth mode, `ViewMethod::Config`, is the INI fallback
(`VerticalFOV`, `FarPlane`, `NearPlane`) — **and that is the mode OptiScaler kept when it
dropped everything else.**

**Lesson for us:** our `FSceneView` pattern hook is the direct descendant of
`ViewMatrixHook`. Prior art shows (a) it works, (b) it is one bespoke signature per game
*and per game patch*, and (c) the successor project deliberately replaced it with three INI
numbers. Keep the hook if it buys quality, but make the INI/derived path the default so a
broken signature degrades instead of failing.

**Reuse:** MIT — freely reusable. `scanner.cpp`'s `GetOffsetFromInstruction` idiom
(pattern → RIP-relative operand → absolute address) is a clean, small primitive.

---

## 6. Special K (SpecialKO/SpecialK)

**URL:** https://github.com/SpecialKO/SpecialK
**Active:** HEAD `d83c5de`, **2026-08-01** (CONFIRMED)
**License:** **GPL-3.0** (`LICENSE`) (CONFIRMED) — concepts only for us.

**Hook engine:** **MinHook**, wrapped in SK's own queueing layer
(`src/hooks.cpp`: `MH_CreateHook`, `SK_MinHook_HooksEnqueued` /
`HooksQueuedButNotApplied` counters, plus a `SK_CreateVFTableHook` family for COM vtables).
Deferred application of queued hooks is the notable engineering: hooks are registered early
and committed in batches, which is how SK survives loading before or after other injectors.
(CONFIRMED)

**Injection modes (two):** (CONFIRMED, `src/injection/injection.cpp`)
1. **Local proxy DLL** — dropped next to the exe under a name the game already loads
   (`dxgi.dll`, `d3d11.dll`, `d3d9.dll`, `OpenGL32.dll`, `winmm.dll`, `dinput8.dll`, …),
   with `SpecialK.def` forwarding the real exports.
2. **Global injection service** — `SKIM64` installs a **system-wide CBT hook**
   (`SetWindowsHookEx` / `NtUserSetWindowsHookEx`), so `SpecialK64.dll` is loaded into every
   process that creates a window; SK then decides per-process whether to activate. It keeps
   a registry of which PIDs own CBT hooks so the DLL can be released
   (`g_hModule_CBT`, `SKX_GetCBTHook`). This is the mechanism that makes SK work in hundreds
   of games without shipping a per-game file — and it is also why it needs elaborate
   coexistence logic.

**Flip-model injection:** `src/render/dxgi/dxgi_swapchain.cpp` wraps the swapchain and,
when `flip_model.isOverrideActive()` or `SK_DXGI_ZeroCopy`, substitutes a flip-model
swapchain and blits the game's back buffer into it (with a `bSkipCopy` / `d3d12_`
fast path). It tracks sRGB-mode changes (`flip_model.last_srgb_mode`) because converting
blt→flip changes colour-space handling — a documented source of breakage. (CONFIRMED)

**Frame pacing:** `src/framerate.cpp` (4700+ lines) is the reference implementation:
QPC-based limiter with configurable timing method
(`SK_FrametimeMeasures_LimiterPacing`), waitable-swapchain integration, and explicit
Reflex interop (`config.nvidia.reflex.use_limiter`, `SK_Reflex_LastNativeSleepTime`,
an `enforcement_policy`). (CONFIRMED)

**DLSS-G awareness — genuinely relevant to us** (CONFIRMED):
- `__SK_IsDLSSGActive`, `__SK_ForceDLSSGPacing`, and
  `config.render.framerate.streamline.enable_native_limit` /
  `streamline_s::wantNativePacing()` — SK detects that DLSS-G is running and *defers to
  Streamline's own pacing* rather than fighting it. When our mod owns Present and a user
  runs SK, this is the negotiation that happens.
- `src/nvapi.cpp`: `SK_NvAPI_SetDLSSGOverride()` writes **NVIDIA driver-profile (DRS)
  settings** directly — `NGX_DLSS_FG_OVERRIDE_ID` and
  `NGX_DLSSG_MULTI_FRAME_COUNT_ID (0x104D6667)` with values 1…15. **This is a control path
  for DLSS-FG/MFG that bypasses Streamline entirely**, and worth knowing about as an
  alternative to `slDLSSGSetOptions(numFramesToGenerate=…)`.

**Per-game quirks: 32 dedicated plugin translation units** in `src/plugins/`
(CONFIRMED) — `elden_ring.cpp`, `sekiro.cpp`, `ds3.cpp`, `ffxvi.cpp`, `ff7_remake.cpp`,
`nier.cpp`, `nier_√1.5.cpp`, `monster_hunter_world.cpp`, `assassins_creed_shadows.cpp`,
`arknights_endfield.cpp`, `armoredcore6.cpp`, `lords_of_the_fallen2.cpp`,
`dragon_quest_xi.cpp`, `octopath_traveler.cpp`, `persona4.cpp`, `okami.cpp`,
`watch_dogs.cpp`, `bethesda.cpp`, `unity.cpp` (engine-level), `reshade.cpp` (interop),
`unclassified.cpp`, plus `plugin_mgr.cpp`. Note the shape: two are *engine*-level
(`unity`, `bethesda`), one is *interop* (`reshade`), the rest are single titles.
On top of that sits a large per-executable INI profile system.

Worth recording: dlssg-to-fsr3 accepts the presence of `SpecialK64.dll` as a *sufficient*
anti-tamper workaround for Monster Hunter Wilds (CONFIRMED, §2) — a third-party measure of
how deeply SK integrates.

**What we can reuse conceptually:** the deferred/queued hook-commit pattern; deferring
frame pacing to Streamline when DLSS-G is active instead of double-limiting; the DRS route
to FG settings; the sRGB caveat when substituting a swapchain.
**Do not copy:** GPL-3.0 source.

---

## 7. ReShade (crosire/reshade)

**URL:** https://github.com/crosire/reshade
**Active:** HEAD `aae2b7e`, **2026-08-08** (CONFIRMED)
**License:** **BSD-3-Clause** (`LICENSE.md`, "Copyright 2014 Patrick Mours") — CONFIRMED.
This is *permissive*: attribution + no endorsement. Reuse is legally viable, unlike
OptiScaler/SpecialK/dlssg-to-fsr3. (Older ReShade releases carried a more restrictive
licence; the tree cloned here is BSD-3.)

**Hook strategy:** three explicit hook methods (CONFIRMED, `source/hook_manager.cpp:14-19`):
`export_hook` (we *are* the named DLL; forward exports), `function_hook` (patch the
function), `vtable_hook` (`reshade::hooks::install(name, vtable, index, replacement)` —
target is the address of the vtable slot, trampoline is its previous contents).
`source/dll_main.cpp` registers hookable modules by name — `d3d9`, `d3d10`, `d3d10_1`,
`d3d11`, `d3d12`, `dxgi`, `ddraw`, `d2d1`, `opengl32`, `dinput`/`dinput8`, `user32`,
`ws2_32`, `openvr_api`, **and `sl.interposer.dll`** (i.e. ReShade is Streamline-aware too).
It distinguishes proxy mode (`export_module_path` non-empty) from injected mode and resolves
the *system* copy accordingly. (CONFIRMED)

### The generic depth heuristic — the load-bearing evidence

`examples/09-depth/generic_depth_addon.cpp`, 1509 lines. (CONFIRMED)

**Tracking:** per-command-queue `stats_per_used_depth_stencil`, accumulating a
`draw_stats { vertices, drawcalls, drawcalls_indirect, last_viewport }` per depth-stencil
resource, plus `first_used_in_frame` / `last_used_in_frame` frame indices and
`clear_stats` per clear operation.

**Rejection filters**, applied per candidate each frame (`on_begin_render_effects`):

```cpp
if (info.last_frame_stats.total.drawcalls == 0 ||
    (info.last_frame_stats.total.vertices <= 3 && info.last_frame_stats.total.drawcalls_indirect == 0))
    continue; // Skip unused
if (info.last_used_in_frame < device_data->frame_index ||
    device_data->frame_index <= (info.first_used_in_frame + 1))
    continue; // not used this frame, or only just appeared
if (info.desc.texture.samples > 1 && !device->check_capability(device_caps::resolve_depth_stencil))
    continue; // MSAA depth would need resolving
if (s_format_filtering != 0 && !check_depth_format(info.desc.texture.format))       continue;
if (s_aspect_ratio_heuristic != none && !check_aspect_ratio(w, h, frame_w, frame_h)) continue;
```

**Selection = "largest scene" by a two-mode comparison** (`draw_stats::operator>`) — this is
the actual scoring formula:

```cpp
return (drawcalls_indirect < (drawcalls / 3) ?
    // Choose snapshot with the most vertices, since that is likely to contain the main scene
    vertices  > other.vertices :
    // Or check draw calls, since vertices may not be accurate if application is using indirect draw calls
    drawcalls > other.drawcalls);
```

i.e. **most vertices wins**, unless ≥1/3 of the draws are indirect (where the CPU cannot
know the vertex count), in which case **most draw calls wins**. Overridable to pure
`vertices` or pure `drawcalls` via `DrawStatsHeuristic`.

**Aspect-ratio gate** (`check_aspect_ratio`, five modes: `none`,
`similar_aspect_ratio` (default), `multiples_of_resolution`, `match_resolution_exactly`,
`match_custom_resolution_exactly`):

```cpp
const float aspect_ratio_delta = (width / height) - (width_to_check / height_to_check);
return std::abs(aspect_ratio_delta) <= 0.1f &&
       ((w_ratio <= 1.85f && w_ratio >= 0.5f && h_ratio <= 1.85f && h_ratio >= 0.5f) ||
        (heuristic == multiples_of_resolution && modf(w_ratio,&w_ratio) <= 0.02f && modf(h_ratio,&h_ratio) <= 0.02f));
```

Note the tolerances: aspect within **0.1**, dimensions within **0.5×–1.85×** of the frame —
deliberately loose, because upscalers and dynamic resolution mean the depth buffer is
routinely *not* the swapchain size. (Compare OptiScaler's stricter ±1/8, §1.7.)

**Multiple clears per frame** — the classic problem (the main scene depth is often cleared
after the pass you want). `s_preserve_depth_buffers` has three states: `0` off,
`1` copy before every clear, `2` also copy before fullscreen draw calls. Each clear
increments `current_clear_index`; `force_clear_index` (config `DepthCopyAtClearIndex`,
`max()` meaning "automatic") selects which snapshot to keep. When automatic, the copy
decision uses the *viewport* rather than texture size:
`check_aspect_ratio(current_stats.last_viewport.width, …, backup->frame_width, …)`.
(CONFIRMED)

**Per-game/user overrides — 8 config keys in the `[DEPTH]` section** (CONFIRMED,
`generic_depth_addon.cpp:494-501, 1029`): `DisableINTZ`, `DepthCopyBeforeClears`,
`DepthCopyAtClearIndex`, `DrawStatsHeuristic`, `UseAspectRatioHeuristics`, `FilterFormat`,
`FilterResolutionWidth`, `FilterResolutionHeight` — plus a runtime
`override_depth_stencil` (manual pick in the UI). The UI even contains a diagnostic
suggestion string for when it fails: *"Try enabling \"Copy depth buffer before fullscreen
draw calls\" or disable \"Copy depth buffer before clear operations\"!"*

**Known failure modes, from the code itself:** MSAA depth without resolve capability;
D3D12/Vulkan needing a backup copy unconditionally (`api == d3d12 || api == vulkan` forces
the backup path); depth in a non-depth format (hence `FilterFormat` and `DisableINTZ` for
D3D9 INTZ); many-clears-per-frame; resources that appear and vanish (a candidate unused for
**>30 frames** is dropped, line 1293); resources that only just appeared
(`frame_index <= first_used_in_frame + 1`). **It does not detect reversed/inverted or
logarithmic depth** — that is left to the effects.

**Motion vectors:** ReShade does **not** extract or estimate motion vectors anywhere in this
tree (CONFIRMED — case-insensitive search for `motion_vector` / `motion vector` /
`optical_flow` / `velocity` across `source/` and `examples/` returns nothing). Community
optical-flow addons exist out-of-tree; in-repo there is only depth. So ReShade is proof for
*depth* discovery, **not** for MV discovery.

**What we can reuse:** BSD-3 licensed, so genuinely reusable. The
vertices-unless-indirect-then-drawcalls scoring rule, the loose aspect gate with its
0.1 / 0.5–1.85 tolerances, and the copy-before-clear + clear-index design are the plan B if
a UE title's DLSS-SR call ever hands us an unusable depth buffer. Also: 8 config knobs is
the honest price of *good* generic depth discovery.

---

## 8. UE4SS (UE4SS-RE/RE-UE4SS)

**URL:** https://github.com/UE4SS-RE/RE-UE4SS
**Active:** HEAD `1c1a149`, **2026-08-08** (CONFIRMED)
**License:** **MIT** (© 2022 Narknon) — permissive, reusable. (CONFIRMED)

**Injection:** proxy DLL, canonically **`dwmapi.dll`** next to the game exe, with an
`override.txt` mechanism to relocate the real `UE4SS.dll`; the docs note the proxy "can have
a name of any DLL that is loaded by the game engine or by its dependencies", and manual
injection is supported by deleting `dwmapi.dll`. (CONFIRMED, `docs/installation-guide.md:59-148`)
It hooks **no** rendering/D3D functions for its core job — its ImGui debug GUI has D3D
backends, but UE discovery is pure memory scanning. Relevant conclusion: **UE
introspection and graphics interception are independent concerns**; nothing forces us to
combine them.

**Engine version detection:** *"UE4SS tries to detect the engine version automatically"*,
primarily from the executable's **File Version / Product Version** resource — and the docs
immediately admit *"In rare cases, the version will either be empty, or it will refer to the
game version instead of the engine version."* There is an explicit
`[EngineVersionOverride] MajorVersion/MinorVersion` setting for that case
(`UE4SS/src/SettingsManager.cpp:114`, `UE4SSProgram.cpp:633`).
(CONFIRMED) `EngineVersion` is also itself one of the AOB-scanned symbols.

**Discovery without symbols:** AOB/signature scanning via **Patternsleuth**
(github.com/trumank/patternsleuth), which resolves a fixed symbol set. From the scan
results the project publishes, the symbols are:
`GUObjectArray`, `FNameToString`, `FNameCtorWchar`, `StaticConstructObjectInternal`,
`FTextFString`, `EngineVersion`. (CONFIRMED, `docs/patternsleuth-games.md`)

The user-facing escape hatch is `assets/UE4SS_Signatures/*.lua` — currently
`GUObjectArray.lua.example` and `FName_ToString.lua.example`. Their shape shows the
technique exactly (CONFIRMED): a byte pattern with nibble wildcards, then a hand-written
resolver that walks from the match to the datum via a RIP-relative operand:

```lua
function Register()
    return "8 B/5 1/0 4/8 5/D 2/7 4/5 A/4 8/6 3/0 1/8 5/C 0/7 8/5 3/4 4/8 B/? ?/? ?/? ?/? ?/? ?/4 1/3 B/C 0/7 D/4 7/4 C/8 B"
end
function OnMatchFound(matchAddress)
    local movInstr  = matchAddress + 0x1A
    local nextInstr = movInstr + 0x7
    local offset    = movInstr + 0x3
    return nextInstr + DerefToInt32(offset) - 0x10   -- dataMoved
end
```

That is the same primitive as CyberFSR2's `GetOffsetFromInstruction` (§5) and as our
`FSceneView` hook: pattern → RIP-relative displacement → absolute address, plus a
hand-derived structure offset.

**Configuration volume — the quantitative answer:** (CONFIRMED, `ls` + `grep -c '='`)

| Artifact | Count |
|---|---|
| `assets/MemberVarLayoutTemplates/MemberVariableLayout_*_Template.ini` | **28** (one per UE version, 4.10 → 5.x, incl. a `4_27_CasePreserving` variant) |
| Offsets per member-layout template | **~455 `key = value` entries** (e.g. `5_00`) |
| `assets/VTableLayoutTemplates/` | **27** |
| `assets/CustomGameConfigs/<Game>/` | **34 games** |
| Files per per-game config | 3 — `MemberVariableLayout.ini`, `VTableLayout.ini`, `UE4SS-settings.ini` |
| `assets/UE4SS_Signatures/*.lua.example` | 2 (custom-signature escape hatch) |

So: **~455 struct offsets × 28 engine versions**, maintained by hand (with the `UVTD` tool
and `Default_UVTD_Configs` to help generate them from PDBs of matching engine builds), plus
**34 games that need bespoke offset overrides anyway** — including several relevant to us:
Star Wars Jedi Survivor, FF7 Remake, FF7 Rebirth, Lies of P, Returnal, Silent Hill f,
Split Fiction, The Outer Worlds 1/2, Atomic Heart, Borderlands 3, Psychonauts 2,
Ghost Wire Tokyo, Satisfactory. The Jedi Survivor override, for example, respecifies
`UObjectBase`, `FField`, `UStruct`, `FEnumProperty`, `FSoftClassProperty`, `FOutputDevice`
member offsets — i.e. the shipped title's layout diverges from the stock engine version.

**Fragility — measured, not guessed.** `docs/patternsleuth-games.md` is a published scan
report over a large UE corpus (CONFIRMED):

- **1212 games with all AOBs found**
- **161 games where at least one AOB failed** → **~88% success / ~12% failure**
- Failures by symbol: `FTextFString` **117**, `GUObjectArray` **64**,
  `EngineVersion` **32**, `FNameCtorWchar` **21**, `StaticConstructObjectInternal` **16**,
  `FNameToString` **9**

And the README carries the honest disclaimer: *"Full support is **not** implied just because
all AOBs are found for a game. There can be various other problems preventing UE4SS from
working out of the box."*

There is a documented remediation workflow, `docs/guides/fixing-compatibility-problems-advanced.md`:
determine the game's UE version → **install that exact engine version from the Epic
launcher** → build a blank Shipping game *with PDBs* → derive clean signatures from it →
write a custom `.lua` signature or offset override. That is the real cost of AOB-based UE
discovery: a per-game, engine-version-matched reverse-engineering session.

**What this means for our `FSceneView` hook:** the most mature project in this space, with a
dedicated scanning framework and hand-maintained tables for 28 engine versions, still fails
outright on ~12% of UE titles and needs bespoke overrides for 34 more. A single
hand-written `FSceneView` pattern in our mod should be assumed to (a) work for the exact
game build it was written against, (b) break on engine upgrades and sometimes on patches,
and (c) require the same "install the matching UE version and diff against PDBs" ritual to
repair. **Therefore it must be optional and failure-tolerant** — which the OptiScaler
evidence (§1.4) says is entirely feasible, since DLSS-G runs on a fabricated matrix.

**What we can reuse:** MIT-licensed. The pattern→RIP-relative→offset resolver primitive; the
idea of externalizing signatures into data files so users can repair them without a rebuild;
the `EngineVersionOverride` fallback; the exe File-Version heuristic for engine version.

---

## 9. Closed-source ecosystem: PureDark, LukeFZ, Uniscaler

**No code available.** Everything in this section is **LIKELY/UNVERIFIED** by construction — these are paid,
DRM-protected, closed-source mods. What is worth stating up front:

**PureDark** is the one author widely reported to retrofit **real DLSS-G into games with no
native FG** (Skyrim SE, Fallout 4, Elden Ring, Sekiro, Starfield, Star Wars Outlaws,
Jedi Survivor, Lies of P, RE Engine titles, …). His mods are **per-game DLLs**, not a
generic framework, and are Patreon-gated with anti-piracy watermarking — both facts are
themselves architectural evidence (LIKELY): if a single generic injector sufficed, a
per-game DLL per title would be pointless. The one **CONFIRMED-adjacent** artifact is his
formerly-open `PureDark/Skyrim-Upscaler` repo, which shows the base technique
(engine-specific render-target/depth interception in Creation Engine via a d3d11/dxgi hook).
The FG variants were never open-sourced.

**LukeFZ** (FSR3 mods, `dlss-enabler-upscaler` ecosystem) and **Uniscaler** (paid, closed)
operate in the same nvngx-replacement / DXGI-proxy space; OptiScaler's README credits
*"@LukeFZ & @Nukem for their great mods and sharing their knowledge"*, and DLSS Enabler's
readme warns that LukeFZ's mod conflicts with it — so they occupy the same hook slots
(CONFIRMED from those two documents).

---

## 10. The three key questions, answered

### (a) Has ANY project injected real DLSS-G into games WITHOUT native DLSS-FG support?

**Yes — OptiScaler. CONFIRMED, at source level.**

`FGInput=upscaler` + `FGOutput=dlssg`. Documented in `OptiScaler.ini:26-42`:

- `upscaler` — *"Upscaler must be enabled. **Can be used with any FG Output**, but might be
  imperfect with some. To prevent UI glitching, Hudfix is required"*
- `dlssg` (output) — *"requires streamline dlls inside 'OptiScaler/streamline' folder +
  nvngx_dlssg.dll"*

Mechanism, in order:
1. Inject as `dxgi.dll` (or 8 other names); hook `LoadLibrary*`; answer the game's
   `nvngx.dll` request with our own module so we become its NGX provider.
2. Intercept `NVSDK_NGX_D3D12_EvaluateFeature`; take `NVSDK_NGX_Parameter_MotionVectors`,
   `_Depth`, `_Output`, `_MV_Scale_X/Y`, `_Jitter_Offset_X/Y`, `_Reset` and the feature's
   `LowResMV/DepthInverted/JitteredMV/IsHdr` flags.
3. Load **our own** `sl.interposer.dll` + `sl.dlss_g` + `nvngx_dlssg.dll`; patch
   `sl.dlss_g`'s plugin JSON to disable its swapchain hooks, its tag requirements, the
   VSync gate and the HAGS gate; spoof GPU architecture during `slOnPluginLoad`.
4. Create the swapchain through Streamline with `ALLOW_TEARING`.
5. Per frame: fabricate `sl::Constants` from near/far/vFOV (+identity reprojection),
   `slSetConstants`, `slSetTagForFrame` for depth/MV/hudless/UI, `slDLSSGSetOptions(eOn)`,
   `slReflexSetOptions(eLowLatency)`.
6. Recover a HUD-less colour buffer either from the upscaler output or from the ResTrack +
   Hudfix heuristic (the fragile part, disabled for ~20 games).

Note the distinction from the other projects: **dlssg-to-fsr3 and DLSS Enabler both go the
opposite direction** (replace DLSS-G *with* FSR3-FG, and both require the game to already
have native DLSS-FG). Only OptiScaler pushes *real DLSS-G into a game that lacks it*.
PureDark reportedly does the same but per-game and closed (LIKELY).

**Consequence for our project:** we are not attempting something unproven. We are
re-implementing a validated architecture — and the specific gates we will hit are already
enumerated: `hooks`/`exclusive_hooks`, `external.feature.tags`, `vsync.supported`,
`external.hws.required`, GPU-arch spoofing, and Reflex/marker satisfaction.

### (b) Which project solves "harvest inputs from the game's upscaler call" most cleanly?

**OptiScaler's `FGInput::Upscaler` (`inputs/FG/Upscaler_Inputs_Dx12.cpp`, 289 lines).**

Why it is the cleanest available model:
- One narrow seam: `UpscaleStart` before and `UpscaleEnd` after the real upscale, both
  inside the already-intercepted `EvaluateFeature`.
- Buffers are handed over by pointer with an explicit **validity contract**
  (`ValidNow` / `UntilPresent` / `ValidButMakeCopy` / `JustTrackCmdlist` /
  `UntilPresentFromDispatch`) — this is the hard part of the problem and their enum is the
  right decomposition. Depth and MVs are usually *not copied* at all (`ValidNow` → tagged
  immediately on the game's own command list); only hudless/UI get copies.
- Resource *semantics* (low-res vs display-res MVs, inverted depth, jittered MVs, HDR) are
  read from the upscaler feature's own flags rather than guessed.
- Backend-agnostic: the same harvested `IFGFeature` state feeds FSR-FG, XeFG, FSR4-FG,
  Nukem-FG and DLSS-G.
- It degrades: missing depth or MV for a frame index simply skips FG rather than crashing.

Second-cleanest is **dlssg-to-fsr3**, but it consumes `DLSSG.*` rather than DLSS-SR params,
so it depends on the game already driving DLSS-G. Its *matrix decomposition* is the piece
worth lifting.

### (c) How much per-game profile do these projects really need?

| Project | Scope | Quirk volume | Per title |
|---|---|---|---|
| **dlssg-to-fsr3** | consumes standardized `DLSSG.*` | **3 total** | ~0 |
| **CyberFSR2** | AOB camera scan | 3 hard-coded games + INI fallback | 1 signature set, breaks per patch |
| **OptiScaler** | universal input/output matrix, generic buffer discovery | **55 flags, ~228 exe patterns (~190 titles), 306 INI settings** | **1–4 typical, 6 worst** |
| **Special K** | generic DXGI/Present + flip model + pacing | **32 per-game plugin .cpp files** + per-exe INI profiles | 1 TU for the hard ones |
| **ReShade** `generic_depth` | generic depth discovery | **8 `[DEPTH]` config keys** + manual override | 0–2 knobs |
| **UE4SS** | UE memory introspection | **28 engine-version tables × ~455 offsets, 27 vtable tables, 34 per-game overrides** | ~455 offsets/version; **~12% of titles fail AOB scan outright** |

Reading of the pattern:

1. **Per-game cost is a function of how much you must *discover*.** Reading a documented
   parameter block costs ~0 quirks (dlssg-to-fsr3). Discovering buffers by heuristic costs
   ~20 `DisableHudfix` entries. Scanning engine memory costs one signature per game *and
   per patch*.
2. **The quirks cluster in five recurring categories**, which we should expect to hit:
   (i) spoofing side-effects (~90 `DisableDxgiSpoofing`), (ii) HUD-less/hudfix failures
   (~20), (iii) **resource-barrier assumptions — specifically UE**
   (`DontUseUnrealMVBarriers` / `DontUseUnrealColorBarriers`, 8 UE titles crash on upscaler
   init), (iv) swapchain lifecycle (`DoNotPreserveFGSwapChain`,
   `AlwaysCaptureFSRFGSwapchain`, `NoFSRFGFirstSwapchain`, `DisableResizeSkip`),
   (v) which loader hook survives anti-tamper (`DontUseNtDllHooks` / `KernelBaseHooks`).
3. **A realistic expectation for our mod:** if we take inputs only from the game's DLSS-SR
   `EvaluateFeature` call and bring our own Streamline, we should land near the
   dlssg-to-fsr3 end for *input* quirks, but we will still pay categories (iii), (iv) and
   (v) above — swapchain lifecycle, UE barrier states, and loader-hook choice — plus
   HUD-less handling, which is the genuinely hard remaining problem. Our target title
   already needs `AlwaysCaptureFSRFGSwapchain` in OptiScaler (CONFIRMED), so (iv) is not
   hypothetical.
4. **On camera data specifically:** zero of the surveyed *frame-generation* projects extract
   camera matrices from the engine. Two derive scalars from a matrix the game already hands
   to the API (dlssg-to-fsr3), one fabricates the matrix from three INI numbers
   (OptiScaler), and the one that *did* scan engine memory for it (CyberFSR2) was
   superseded. Our `FSceneView` hook is therefore the **most game-specific and most
   fragile** part of our design, and prior art suggests it should be an optional accuracy
   upgrade over an INI/NGX-derived default — not a prerequisite for FG to run.

---

## 11. Licence summary — what we may and may not borrow

| Project | Licence | Code reuse? |
|---|---|---|
| **fakenvapi** | **MIT** | **Yes** — freely |
| **CyberFSR2** | **MIT** | **Yes** — freely (incl. the AOB `GetOffsetFromInstruction` primitive) |
| **RE-UE4SS** | **MIT** | **Yes** — freely |
| **ReShade** | **BSD-3-Clause** | **Yes**, with attribution + no-endorsement (verify per file; some `deps/` differ) |
| **OptiScaler** | **GPL-3.0** | **No** — copying forces GPL-3.0 on our whole mod. Concepts only. |
| **dlssg-to-fsr3** | **GPL-3.0** | **No** — concepts only |
| **Special K** | **GPL-3.0** | **No** — concepts only |
| **DLSS Enabler** | MIT repo, **but no source published** | N/A (binary distribution) |
| PureDark / LukeFZ / Uniscaler | closed, paid | No |

Practical reading: the three projects whose *architecture* we are following most closely
(OptiScaler, dlssg-to-fsr3, Special K) are all GPL-3.0, so we must reimplement from
observed behaviour and public API documentation rather than transcribe. API call
sequences, parameter names (`DLSSG.*`, `NVSDK_NGX_Parameter_*`, `sl::kBufferType*`) and
documented protocol facts are not the expressive parts; the state machines, magic numbers
and quirk tables are. The permissively-licensed projects (ReShade for depth heuristics,
UE4SS for signature handling, CyberFSR2 for the AOB primitive, fakenvapi for Reflex) are
where we can actually lift code if we want to.

---

## 12. Open items / lower-confidence areas

- **§9 (PureDark / LukeFZ / Uniscaler) is the weakest section.** It rests on secondary
  sources and inference, not code. The one concrete lead worth chasing is
  `github.com/PureDark/Skyrim-Upscaler` (formerly open) for the base interception technique;
  his FG variants were never published. Treat all of §9 as LIKELY/UNVERIFIED. It does not,
  however, change any conclusion: OptiScaler already answers question (a) with CONFIRMED
  evidence, so we do not depend on reverse-engineering closed mods.
- **Whether `sl.dlss_g` quality genuinely degrades with a fabricated camera matrix is
  UNKNOWN.** OptiScaler proves it *runs*; nobody has published a quality comparison against
  true matrices. This is the one empirical question our own `FSceneView` data lets us
  answer, and it would be a genuinely novel measurement — worth an A/B test
  (real `FSceneView` matrices vs. `XMMatrixPerspectiveFovRH` from INI constants vs.
  identity `clipToPrevClip`) rather than an assumption in either direction.
- **HUD-less remains the unsolved problem in every project surveyed.** OptiScaler ships with
  `HUDFix` **off** by default and disables it entirely for ~20 titles; ReShade has no
  equivalent for colour; dlssg-to-fsr3 relies on the game tagging it. If our mod needs a
  pre-UI colour buffer, expect this to dominate the remaining effort.
- **Special K's `[DEPTH]`-equivalent and its full per-exe INI profile database were not
  enumerated** (only the 32 plugin TUs were counted); the true per-game surface is larger
  than 32.
- Vulkan paths were not examined in any project — our target is D3D12 and every FG
  implementation surveyed is D3D12-first (OptiFG is D3D12-only).
