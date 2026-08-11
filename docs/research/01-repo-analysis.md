# Research Agent 1 — Repository Analysis: DLSS Frame Generation Integration

**Repository:** `C:\Daten\Repos\BeastOfReincarnation-CameraTweaks`
**Target game:** Beast of Reincarnation (WinGDK/Xbox-PC build; a Steam build exists and is referenced as the reference proxy's target)
**Engine:** Unreal Engine **5.4** — CONFIRMED. Two independent sources:
- `src/streamline.cpp:45` — `constexpr const char* EngineVersion = "5.4";` passed as `sl::Preferences::engineVersion` with `sl::EngineType::eUnreal`.
- `docs/windgk_dlssg_investigation.md:115` — the reverse-engineered Steam proxy (`NativeDLSSG`) calls `slInit` with `engineVersion "5.4"`, `projectId "E34EDBED4AF93B07F858A6A6C3B4B509"`. This mod uses its own `projectId` (`streamline.cpp:44`).
- The `src/SDK/` tree is a Dumper-7 dump; it carries no explicit engine-version string.

**Render API:** D3D12 only (`sl::RenderAPI::eD3D12`, `streamline.cpp:795`).
**Deployment:** one binary, two modes — `BeastOfReincarnationFix.asi` behind an ASI loader, or renamed to `dxgi.dll` in the game folder (proxy mode). Mode is decided purely by the module's own file name (`dxgiproxy.cpp:506-514`).
**Build:** xmake, MSVC. Vendored: safetyhook, zydis, mINI, imgui, `external/streamline` (official SL 2.12.0 headers), `external/ngx` (official NGX headers). Nothing links against `nvngx`/`sl` statically — everything is `GetProcAddress`/`slGetFeatureFunction` at runtime.

---

## 1. Executive answer to the most important question

**Where does the mod get its DLSS-G inputs?** Two, and only two, mechanisms — plus one derived source:

| Input | Mechanism | Location | Confidence |
|---|---|---|---|
| Depth resource | **Hook of `NVSDK_NGX_D3D12_EvaluateFeature`**, read `NVSDK_NGX_Parameter_Depth` off the game's own NGX parameter object | `dlssg.cpp:479`, hook at `gfxinit.cpp:1541` | CONFIRMED |
| Motion vectors | same, `NVSDK_NGX_Parameter_MotionVectors` | `dlssg.cpp:480` | CONFIRMED |
| HUD-less color | same, `NVSDK_NGX_Parameter_Output` (the upscaler's write target = upscaled image before UI composition), tagged **after** the original EvaluateFeature returns | `dlssg.cpp:481`, `gfxinit.cpp:1557` | CONFIRMED |
| Color (unused for tagging) | same, `NVSDK_NGX_Parameter_Color` | `dlssg.cpp:482` | CONFIRMED |
| Jitter | same, `NVSDK_NGX_Parameter_Jitter_Offset_X/_Y` | `dlssg.cpp:484-486` | CONFIRMED |
| MV scale | same, `NVSDK_NGX_Parameter_MV_Scale_X/_Y` | `dlssg.cpp:488-490` | CONFIRMED |
| Render resolution | same, `NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width/Height`, falling back to the depth resource descriptor | `dlssg.cpp:492-494`, `dlssg.cpp:3569-3574` | CONFIRMED |
| Reset flag | same, `NVSDK_NGX_Parameter_Reset` | `dlssg.cpp:496` | CONFIRMED |
| Resource dimensions/formats | `ID3D12Resource::GetDesc()` on the resources above, inside SEH | `dlssg.cpp:504-517` | CONFIRMED |
| **Camera matrices, camera position, view rect** | **safetyhook mid-hook on a pattern-scanned camera routine inside the game EXE**, reading a `FSceneView`-like object through **hard-coded structure offsets** | `diagnostics.cpp:2035-2285` + `viewstate.cpp:22-32` | CONFIRMED |
| `clipToPrevClip` / `prevClipToClip` | **derived** from the current+previous camera snapshot with `sl_matrix_helpers.h` | `dlssg.cpp:3447-3473` | CONFIRMED |
| Frame boundary (current→previous rotation) | the hooked swapchain `Present`/`Present1` detour calls `ViewState::BeginFrame()` | `swapchain.cpp:350, 393` | CONFIRMED |

**No UObject / SDK access whatsoever in the frame-generation data path.** Verified by grep: `dlssg.cpp`, `streamline.cpp`, `gfxinit.cpp`, `swapchain.cpp`, `viewstate.cpp`, `memory.cpp`, `dxgiproxy.cpp` contain **zero** `SDK::` references. UObject/console-variable access exists only in the *adjacent* `[Upscaler]` package (`camera.cpp`, `dlssupgrade.cpp`) and in the game-fix features (`dllmain.cpp`).

---

## 2. Complete data flow

```
Game (BeastOfReincarnation-Win64-Shipping.exe, UE 5.4, D3D12, WinGDK)
 │
 ├── (A) INJECTION
 │     dxgi.dll proxy mode: game's static dxgi imports resolve to our exports
 │       dxgiproxy.cpp:574-590  BoRCreateDXGIFactory/1/2  (+ _ReturnAddress() capture)
 │       dxgiproxy.cpp:442-485  ForwardFactory -> GfxInit::ProxyCreateFactory
 │       dxgiproxy.cpp:126-141  16 tail-jump thunks for undocumented dxgi exports
 │       dxgiproxy.cpp:239-281  optional ReShade64.dll chainload
 │     OR ASI mode: IAT hooks on kernel32 GetProcAddress/LoadLibrary*
 │       gfxinit.cpp:2101-2188  InstallLoaderHooks (via Hook::HookIATByName, memory.cpp:257)
 │
 ├── (B) STREAMLINE BRING-UP  (lazy, on first redirected entry point)
 │     streamline.cpp:714-860  BuildPreferences + slInit
 │       flags: header default | eUseDXGIFactoryProxy | eUseFrameBasedResourceTagging
 │               | eUseManualHooking, MINUS eAllowOTA|eLoadDownloadedPlugins
 │       featuresToLoad: kFeatureDLSS_G, kFeatureReflex, kFeaturePCL (NOT kFeatureDLSS)
 │       identity: eUnreal / "5.4" / own projectId   (or SlApplicationId instead)
 │
 ├── (C) DEVICE + QUEUE CAPTURE  (three routes, first one wins)
 │     1. gfxinit.cpp:925-1050   D3D12CreateDevice_Hook -> slSetD3DDevice
 │          (never fires on this build — the game uses the Agility SDK)
 │     2. gfxinit.cpp:1349-1432  D3D12GetInterface_Hook
 │          -> ID3D12SDKConfiguration1 vtable idx 4 (CreateDeviceFactory)
 │          -> ID3D12DeviceFactory  vtable idx 9 (CreateDevice)   [gfxinit.cpp:1266-1323]
 │          -> AnnounceDeviceToStreamline  [gfxinit.cpp:1243-1264]
 │     3. swapchain.cpp:556-602  EnsureStreamlineDevice: the swapchain's
 │          ID3D12CommandQueue -> GetDevice() -> slSetD3DDevice   (fallback)
 │     each success -> DlssG::OnStreamlineDeviceSet() -> optional early slDLSSGSetOptions(eOn)
 │
 ├── (D) FACTORY + SWAPCHAIN OWNERSHIP
 │     gfxinit.cpp:1117-1210  CreateFactoryCommon
 │        FactoryMode=upgrade: real dxgi factory + slUpgradeInterface  [gfxinit.cpp:1057-1090]
 │        then SwapChainFix::OnFactoryCreated(*ppFactory)
 │     swapchain.cpp:809-860  clone factory vtable (safetyhook::VmtHook),
 │        replace idx 10 CreateSwapChain, idx 15 CreateSwapChainForHwnd
 │     swapchain.cpp:641-760  creation detours: raise BufferCount>=3 on a COPY of the desc,
 │        optional ALLOW_TEARING, EnsureStreamlineDevice, optional slSetFeatureLoaded
 │     swapchain.cpp:443-540  clone swapchain vtable, replace idx 8 Present,
 │        22 Present1, 13 ResizeBuffers, 39 ResizeBuffers1
 │
 ├── (E) PER-FRAME CAMERA  (render thread, several times/frame)
 │     diagnostics.cpp:2137-2140  ViewStateCallback (safetyhook mid-hook in the EXE)
 │       -> ViewState::Publish(register value)     [viewstate.cpp:209-271]
 │          reads offsets +0x1AF9 / +0x25D0 / +0xB08 / substruct +0x370|+0xBC90
 │          validates (finite, orthonormal 3x3, fovY 10..170, aspect 0.2..5.0)
 │          largest view of the frame wins -> shadow/reflection views drop out
 │
 ├── (F) PER-FRAME RENDER PAYLOAD  (render thread)
 │     gfxinit.cpp:1541-1560  NgxEvaluateFeature_Hook
 │       -> DlssG::OnEvaluateFeature -> Process()   [dlssg.cpp:3531-3917]
 │            ReadNgxRaw (SEH)                      [dlssg.cpp:474-502]
 │            DescribeResource x3 (GetDesc, SEH)    [dlssg.cpp:504-524]
 │            BuildConstants (sl::Constants)        [dlssg.cpp:3442-3529]
 │            stash into PendingFrame (mutex)       [dlssg.cpp:3685-3716]
 │       -> ORIGINAL EvaluateFeature (always forwarded, result untouched)
 │       -> DlssG::OnEvaluateFeatureDone -> HUDLessColor tag (after-evaluate mode)
 │
 └── (G) PRESENT  (present thread)
       swapchain.cpp:297-359  Present_Detour
         t0 QPC stamp
         TouchBackBufferIndex -> IDXGISwapChain3::GetCurrentBackBufferIndex  [swapchain.cpp:271-283]
         DlssG::OnPresent -> SubmitFromPresent()   [dlssg.cpp:4212-4395]
             PaceOwnFrameLimit (own FG pacer)
             slGetNewFrameToken (nullptr => SL owns the index)
             slPCLSetMarker(ePresentStart)
             ReflexBeginFrame: slReflexSetOptions (+ slReflexSleep if limiter on)
                               slPCLSetMarker(eRenderSubmitStart)
             slSetTagForFrame: Depth, MotionVectors, [HUDLessColor],
                               [null Backbuffer, null UIColorAndAlpha]
             slSetConstants(frame.constants)
             ApplyOptions -> slDLSSGSetOptions (EVERY frame while on)
             slPCLSetMarker(eRenderSubmitEnd)
         ApplyForceVsync (syncInterval / ALLOW_TEARING rewrite)
         t1 -> ORIGINAL Present (into Streamline's proxy swapchain) -> t2
         DlssG::OnPresentCompleted -> slPCLSetMarker(ePresentEnd) [+ slReflexSleep]
         ViewState::BeginFrame()   <-- the real frame boundary
         t3 -> DlssG::NotePresentTiming
```

---

## 3. Component classification

### 3.1 dxgi.dll proxy mechanism
- **Component:** dxgi.dll front-end proxy, tail-jump thunks, ReShade chainload, startup arming barrier
- **Current implementation:** `src/dxgiproxy.cpp:1-615`, `src/dxgiproxy.h:1-43`; entry from `dllmain.cpp:306`
- **Dependency type:** RENDER_API_SPECIFIC (DXGI), otherwise GENERIC
- **Why required:** Streamline must own the `IDXGIFactory` the game creates its swapchain from, and layer order with ReShade must be deterministic (the header documents 50-450 ms present stalls otherwise). In ASI mode the IAT/GetProcAddress route is used instead, so the proxy is an *alternative*, not a requirement.
- **How game-specific:** Not at all. Nothing in this file names the game or the engine; the only game-derived constant is the INI file name (via `FixName`, `globals.h`).
- **Potential generic replacement:** Already generic. Drop-in reusable for any D3D11/D3D12 Windows game. The 20-export table (`dxgiproxy.cpp:126-141`) is Windows-version-derived, not game-derived.
- **Confidence:** CONFIRMED

### 3.2 Loader/IAT hook layer (mode 1 "Observe")
- **Component:** IAT hooks on `GetProcAddress`, `LoadLibraryW/A`, `LoadLibraryExW/A`; ordinal→name resolution; module classification
- **Current implementation:** `gfxinit.cpp:2101-2239` (install), `gfxinit.cpp:1744-1910` (detours), `gfxinit.cpp:185-352` (ordinal→export name), `gfxinit.cpp:390-523` (module kind), `memory.cpp:257-314` (`Hook::HookIATByName`)
- **Dependency type:** GENERIC (Win32 PE)
- **Why required:** This build resolves `D3D12CreateDevice` **by ordinal (#101)** and NGX entry points dynamically through `GetProcAddress`, so a name-only or IAT-only approach would never see them (`gfxinit.cpp:187-191`).
- **How game-specific:** Not game-specific. The *finding* that this build never calls `D3D12CreateDevice` is (see 3.4), but the mechanism is not.
- **Potential generic replacement:** Already generic. Reusable verbatim.
- **Confidence:** CONFIRMED

### 3.3 Streamline initialisation
- **Component:** `slInit`, preference construction, entry-point resolution, feature/adapter probing, `slUpgradeInterface`, `slSetD3DDevice`, `slSetFeatureLoaded`
- **Current implementation:** `src/streamline.cpp:1-1260`, `src/streamline.h:1-169`. Key: `BuildPreferences` `streamline.cpp:714-860`; flags `742-763`; identity `783-794`.
- **Dependency type:** NVIDIA_DLSS_SPECIFIC
- **Why required:** DLSS-G is only reachable through Streamline; the flags are load-bearing (`eUseDXGIFactoryProxy` so SL returns a real proxy object instead of patching the original vtable; `eUseFrameBasedResourceTagging` because `slSetTagForFrame` requires it and it can only be set at init time; stripping `eAllowOTA|eLoadDownloadedPlugins` because the OTA 2.11 `sl.common` answered the DLSS-G capability queries and reported MultiFrameCountMax=1).
- **How game-specific:** Only the **identity**: `sl::EngineType::eUnreal` + `engineVersion "5.4"` + an arbitrary own `projectId`. `SlApplicationId` exists to replace the whole identity with OptiScaler's `0x0F71CA1E`. The plugin path (`NativeDLSSG_Streamline` next to the module) is a deployment convention.
- **Potential generic replacement:** Make `engine`/`engineVersion`/`projectId`/`applicationId` a config triple. Everything else is engine-agnostic. Renaming the payload folder is cosmetic.
- **Confidence:** CONFIRMED

### 3.4 Device and command-queue capture
- **Component:** three-route device discovery + `slSetD3DDevice`
- **Current implementation:**
  - route 1 `gfxinit.cpp:925-1050` (`D3D12CreateDevice_Hook`) — dead on this build
  - route 2 `gfxinit.cpp:1349-1432` + `1266-1323` + `1332-1347` (Agility SDK: `D3D12GetInterface` → `ID3D12SDKConfiguration1` idx 4 → `ID3D12DeviceFactory` idx 9)
  - route 3 `swapchain.cpp:556-602` (command queue → `GetDevice`)
- **Dependency type:** RENDER_API_SPECIFIC (D3D12 + Agility SDK), partially GAME_SPECIFIC in *which route fires*
- **Why required:** `sl.dlss_g` installs a `slHookCreateCommandQueue` hook; if Streamline does not know the device before the game creates its queue, that hook never fires and DLSS-G has no present queue to attach to (`gfxinit.cpp:1225-1233`). Note the docs record this as *not* strictly required after Addendum 20 — swapchain-time hand-over proved sufficient (`docs/dlssg-status.md:104-106`, refuted hypothesis 15).
- **How game-specific:** The *observation* "this build never calls `D3D12CreateDevice`; it goes through `ID3D12DeviceFactory`, matching the D3D12 subfolder next to the executable" is build-specific. But all three routes are implemented and self-select, so a game using the plain export is already covered. Vtable indices 9 and 4 are read off `d3d12.h`, not guessed (`gfxinit.cpp:49-57`).
- **Potential generic replacement:** Already generic by construction (three routes, first wins). Keep all three.
- **Confidence:** CONFIRMED

### 3.5 NGX hooks — the core input source
- **Component:** detours on `NVSDK_NGX_D3D12_EvaluateFeature`, `..._EvaluateFeature_C`, `..._AllocateParameters`, `..._GetCapabilityParameters`, `..._GetParameters`, `..._CreateFeature`
- **Current implementation:** `gfxinit.cpp:1456-1629`. Hook bodies `1541-1575`; dispatch table `1585-1629`; installed through the same `GetProcAddress` detour as the DXGI entry points (`gfxinit.cpp:1458-1460`). Consumers: `DlssG::OnEvaluateFeature` / `OnEvaluateFeatureDone` (FG) and `DlssUpgrade::*` (upscaler quality/preset).
- **Dependency type:** NVIDIA_DLSS_SPECIFIC — and this is the *load-bearing* generic insight
- **Why required:** It is the API-level source of depth, motion vectors, jitter, MV scale, render subrect, reset flag and the hud-less output. The header says it explicitly: "*Exactly like the NativeDLSSG proxy we take those from the NGX parameters the game hands to DLSS Super Resolution, i.e. from `NVSDK_NGX_D3D12_EvaluateFeature` — an API level source that does not depend on the build*" (`dlssg.h:14-21`).
- **How game-specific:** **Zero.** Signatures are described as `unsigned int(__cdecl*)(void*, const void*, const void*, void*)` (`gfxinit.cpp:1473`) so the NGX headers never enter that TU. Parameter names are the official `NVSDK_NGX_Parameter_*` constants. **Hard precondition: the game must be running DLSS Super Resolution through NGX.** No DLSS SR → no depth/MV/jitter → no FG.
- **Potential generic replacement:** Reusable as-is for any NGX/DLSS-SR game. For non-DLSS games the equivalent hook targets would be FSR2/3 (`ffxFsr*Dispatch`), XeSS (`xessD3D12Execute`), or engine-level render-graph interception — a different, much larger problem.
- **Confidence:** CONFIRMED

### 3.6 Resource tagging (Depth / MVec / HUDLessColor / UI / Backbuffer)
- **Component:** `slSetTagForFrame` with `sl::ResourceTag[5]`
- **Current implementation:** present path `dlssg.cpp:4301-4376`; NGX path `dlssg.cpp:3780-3860`; deferred HUD-less `dlssg.cpp:4399-4435`; resource states `dlssg.cpp:51` (`0x40` = NON_PIXEL_SHADER_RESOURCE for depth/MV) and `dlssg.cpp:67` (`0x8` = UNORDERED_ACCESS for the NGX Output)
- **Dependency type:** NVIDIA_DLSS_SPECIFIC, with one UNREAL_SPECIFIC consequence
- **Why required:** Streamline registers four *required* tags for `kFeatureDLSS_G`. Supplying only Depth+MVec is documented as the reason DLSS-G accepted the options but never generated (`dlssg.h:70-76`).
- **How game-specific:** The **UI layer is the Unreal-specific gap**: "*we do NOT have one; UE composes the UI straight into the back buffer*" (`dlssg.cpp:3768-3770`). Mitigations: tag `kBufferTypeUIColorAndAlpha` and `kBufferTypeBackbuffer` with a **null resource** as an explicit "not provided" (`dlssg.cpp:4334-4337`), plus optional `enableUserInterfaceRecomposition`. There is a self-healing retry: if SL rejects the list because of the null tags, they are dropped permanently and the list is resent (`dlssg.cpp:4359-4367`).
- **Potential generic replacement:** The null-tag + recomposition strategy is generic for any engine that composes UI into the backbuffer (most of them). The `HudLessResourceState = 0x8` value is tied to the NGX contract for the Output resource (ALLOW_UNORDERED_ACCESS), not to the engine.
- **Confidence:** CONFIRMED

### 3.7 Camera matrices / `sl::Constants` — the least portable component
- **Component:** pattern-scanned mid-hook + hard-coded `FSceneView` offsets + matrix derivation
- **Current implementation:**
  - signature definitions and resolution: `diagnostics.cpp:2035-2130`
  - the hook + hot callback: `diagnostics.cpp:2132-2140`, install `diagnostics.cpp:2204-2285`
  - INI escape hatch `[DLSSG] CameraSiteOverride = <hex-rva>:<register>`: `diagnostics.cpp:2212-2239`, `config.h:392`
  - offsets and validation: `viewstate.cpp:22-32`, `viewstate.cpp:156-187`
  - constants derivation: `dlssg.cpp:3442-3529`
- **Dependency type:** **GAME_SPECIFIC** (the byte patterns and the RVAs) sitting on top of **UNREAL_SPECIFIC** (the `FSceneView`/`FViewMatrices` layout)
- **Why required:** `sl::Constants` needs `cameraViewToClip`, `clipToCameraView`, `clipToPrevClip`, `prevClipToClip`, `cameraPos/Right/Up/Fwd`, `cameraNear/Far/FOV/AspectRatio`. None of that is in the NGX parameters — NGX/DLSS-SR does not require it. It has to come from the engine.
- **How game-specific:** Maximally. Two byte signatures with known-good RVAs `0x2698223` (site B) and `0x26980af` (site A), each gated on **exactly one** match (fail-closed). Structure offsets `+0x1AF9` (gate flag), `+0x25D0` (`FIntRect`), `+0xB08` (camera world position), substructures `+0x370` / `+0xBC90` selected by the gate flag, and within them `+0x080` (projection without jitter), `+0x180` (view matrix). Read out of a live process, cross-checked against the Steam build (`viewstate.cpp:6-17`, `diagnostics.cpp:2009-2033`).
  Mitigations already in place that *reduce* the specificity:
  - every ModR/M byte is wildcarded; the base register is decoded from ModR/M at runtime, so a recompile that reallocates registers still matches (`diagnostics.cpp:2023-2033`, `2120`)
  - the disp8 of the stack spill is wildcarded
  - what stays fixed are opcodes + the field displacements, which are the *UE class layout*, shared across builds of the same engine version
  - INI override for RVA + register, no rebuild needed
  - full validation gate before anything is published, so a wrong site publishes nothing
- **Potential generic replacement:** Ranked by increasing generality:
  1. **Best:** hook UE's own `FSceneView`/`FViewInfo` through an engine-version-keyed offset table (the offsets are UE-5.4-wide, not game-wide), or find the site by an RTTI/vtable/`FName` anchor rather than by instruction bytes.
  2. Derive the matrices from the **NGX parameters themselves** where the game provides them — UE's DLSS plugin does not set the optional NGX matrix parameters, so this is not available here (SPECULATIVE for other titles).
  3. Reconstruct `clipToPrevClip` from the motion vectors alone — not viable; MVs are the thing DLSS-G warps *with*.
  4. Read the constant buffer bound to the upscaling pass via the command list — plausible but far more fragile.
  Realistically this component needs **per-engine-version** work (a signature/offset pack), not per-game work, provided the offset-sharing observation holds.
- **Confidence:** CONFIRMED (implementation) / LIKELY (that the offsets are UE-5.4-generic rather than game-specific — the repo only demonstrates sharing between two builds of *this* game)

### 3.8 Frame boundary and previous-frame camera
- **Component:** `ViewState::BeginFrame()` from the Present detour; "largest view of the frame wins" selection
- **Current implementation:** `swapchain.cpp:349-350, 392-393`; `viewstate.cpp:201-207, 251-268`; interim heuristic `viewstate.cpp:231-259`
- **Dependency type:** GENERIC (the mechanism), UNREAL_SPECIFIC (the multi-view problem it solves)
- **Why required:** `clipToPrevClip` must span exactly one presented frame; a wrong previous camera is exactly what DLSS-G turns into ghosting (`swapchain.cpp:342-348`).
- **How game-specific:** Not game-specific. "Largest view wins" is the same filter the NativeDLSSG proxy uses and it discards shadow/reflection views without knowing anything about them — that generalises to any engine with multiple views per frame.
- **Potential generic replacement:** Already generic.
- **Confidence:** CONFIRMED

### 3.9 Swapchain hook
- **Component:** factory vtable clone (idx 10, 15) + swapchain vtable clone (idx 8, 22, 13, 39); BufferCount>=3; `GetCurrentBackBufferIndex`; ForceVsync/AllowTearing
- **Current implementation:** `src/swapchain.cpp:1-867`, `src/swapchain.h:1-143`. Indices `swapchain.cpp:30-39`. Present detour `297-359`. Back-buffer index `271-283`. Vsync `230-269`. Resize `406-441`.
- **Dependency type:** RENDER_API_SPECIFIC (DXGI), one UNREAL_SPECIFIC line
- **Why required:** (a) the Present detour is the only place where tags/constants can still reach the frame being presented; (b) `sl_dlss_g.h` reports `eFailGetCurrentBackBufferIndexNotCalled` when a D3D integration never calls it — **"and Unreal never does"** (`swapchain.cpp:280-282`) — so the mod calls it on the engine's behalf; (c) DLSS-G needs ≥3 back buffers; (d) with FG the presented rate exceeds refresh, so an unsynced present tears (`ForceVsync=1` is the field-proven fix per the git log).
- **How game-specific:** Only the `GetCurrentBackBufferIndex` substitution is Unreal-motivated, and it is harmless anywhere. The rest is pure DXGI. Note the vtable-clone approach affects only that one object instance; OptiScaler uses detours on function bodies instead (`docs/dlssg-status.md:109-111`).
- **Potential generic replacement:** Already generic and reusable verbatim for any DXGI game. Hard constraint documented: `ForceBackBufferCount` must **never** exceed what the game requested — the value is visible to the application and caused an out-of-bounds in the game (`docs/dlssg-status.md:128-129`, refuted hypothesis 12).
- **Confidence:** CONFIRMED

### 3.10 Reflex / PCL integration
- **Component:** `slReflexSetOptions`, `slReflexSleep`, `slPCLSetMarker`
- **Current implementation:** `dlssg.cpp:2794-3041`. `ApplyReflexOptions` 2794; `EarlyReflexOff` 2865; sleep placement logic 2934-3033; `ReflexBeginFrame` 2978; `ReflexEndFrame` 3036. Markers `ePresentStart` `dlssg.cpp:4290`, `ePresentEnd` in `OnPresentCompleted` `dlssg.cpp:4826`, `eRenderSubmitStart/End` 3033/3040.
- **Dependency type:** NVIDIA_DLSS_SPECIFIC
- **Why required:** NVIDIA requires Reflex active while DLSS-G runs; `sl.dlss_g` reads `sl.param.latency.markerPresentFrame`, and a missing/stale marker pair produces "*sl.reflex must be enabled and active n != n+1*" and stops interpolation.
- **How game-specific:** Not at all. Notable engineering: **exactly one** `slReflexSleep` per frame, placed *after* the Present when no FPS limit is set (the reference-verified placement) and at the *frame start* when a limit makes the sleep block (`dlssg.cpp:2995-3023`) — because a blocking sleep behind the Present lets the render thread run an evaluate ahead and desynchronises the PCL markers. Reflex was also deliberately **decoupled from the FG toggle** (Addendum 21): the FG-off toggle used to take Reflex down with it.
- **Potential generic replacement:** Already generic.
- **Confidence:** CONFIRMED

### 3.11 Present markers
- Covered in 3.10. `[DLSSG] PresentMarkers` default true; same frame token as the tags and constants of that frame, which is the "matching frame indices" the DLSS-G guide requires. There is also a **marker-only path** (`dlssg.cpp:3937-4128`) for presents with no new NGX evaluate behind them: the payload is *not* replayed, but a fresh frame token + markers + sleep keep the Reflex/PCL chain advancing, because the game's evaluates break off for hundreds of milliseconds and a broken chain makes `sl.dlss_g` stop interpolating. **GENERIC** insight, applicable to any engine with irregular upscaler cadence. CONFIRMED.

### 3.12 Frame limiter (own FG pacer)
- **Component:** own pacer at the start of every client present; `sl.reflex` gets `frameLimitUs = 0` when it owns the cap
- **Current implementation:** `dlssg.cpp:2426-2793`. Timer creation 2559; `PacerWaitUntil` 2616 (waitable timer + spin, `PacerSpinUs=500`, coarse 2000/16000); `PaceOwnFrameLimit` 2697; called first thing in `SubmitFromPresent` (`dlssg.cpp:4218`). Config `[DLSSG] OwnFgLimiter` / `ReflexFpsLimit`.
- **Dependency type:** GENERIC
- **Why required:** Addendum 23 measured the driver limiter blocking 13-16.6 ms per frame under FG regardless of the cap value. The cap semantics are "presented rate": with 2x FG a cap of 120 renders 60 and puts up 120. The multiplier only applies once DLSS-G has provably attached.
- **How game-specific:** Not at all.
- **Potential generic replacement:** Already generic; reusable standalone.
- **Confidence:** CONFIRMED

### 3.13 DLSS upgrade path (`[Upscaler]` package)
- **Component:** nvngx_dlss.dll version override, quality picker via the NGX `DLSSOptimalSettingsCallback`, render-preset hints, `r.ScreenPercentage` driver, `r.NGX.*` rebuild nudge
- **Current implementation:** `src/dlssupgrade.cpp:1-1145`, `src/dlssupgrade.h:1-346`; engine half in `camera.cpp:2900-3700`; the FSR1-startup-bug midhook in `src/upscaler.cpp:14-43`
- **Dependency type:** mixed — NVIDIA_DLSS_SPECIFIC (NGX parameter/callback manipulation) + **UNREAL_SPECIFIC** (`r.NGX.*`, `r.ScreenPercentage`, `r.Tonemapper.Sharpen` console variables) + **GAME_SPECIFIC** (the `IsDLSSSupported` spoof pattern, and the measured UltraPerformance behaviour)
- **Why required (for FG):** Mostly *not* required. One real coupling: the DLSS-G self-kick (`dlssg.cpp:3363-3441`) calls `DlssUpgrade::RequestFeatureRebuild` because FG only ever attached on this build after the **game** re-created its DLSS feature, and the `r.NGX.*` console-variable nudge is the only mechanism in the mod that can cause such a creation.
- **How game-specific:** Heavily. Documented measured findings that are pure game behaviour: the game renders at a fixed 50% of display resolution regardless of the NGX quality enum and stops asking for optimal settings after startup (`dlssupgrade.h:25-35`); `r.ScreenPercentage = 33` makes it abandon its DLSS pass entirely (`dlssupgrade.h:105-113`); with `QualityMode` set and the nudge fired before the first plugin feature, the plugin never creates one at all (`dlssupgrade.h:230-239`); the `[Upscaler]` startup-fix pattern misses since game update 1.0.7 (`upscaler.cpp:19-32`).
- **Potential generic replacement:** The NGX-side half (DLL override, callback swap, preset hints) is engine-agnostic and reusable. The engine-side half is UE-specific but *console-variable*-based, i.e. portable across UE titles by name rather than by offset. The self-kick coupling should be made optional/pluggable in a generic port.
- **Confidence:** CONFIRMED (implementation and the measurements as recorded); the causal claim "FG only attaches after a game-side feature re-creation" is HIGH_CONFIDENCE (single-build observation).

### 3.14 Pattern-scan infrastructure
- **Component:** SIMD (AVX2/SSE2) pattern scanner, IAT hook by name, relative-address resolution
- **Current implementation:** `src/memory.cpp:1-315`, `src/memory.h:1-98`. `ParsePattern` 55; `ExecuteSIMDScan` 162; `PatternScan` 206; `FindPattern` 214; `GetRelativeAddr` 228; `Hook::HookIATByName` 257.
- **Dependency type:** GENERIC
- **Why required:** All EXE-side hooks (camera site, HUD, resolution, DLSS startup fix, SDK offsets) are found by signature rather than fixed address.
- **How game-specific:** The infrastructure is zero-percent game-specific. The *patterns fed into it* are 100% game-specific. Note `PatternScan` returns the **first** hit; the camera-site resolver in `diagnostics.cpp` uses its own `ScanAllOccurrences` so it can enforce exactly-one-match (`diagnostics.cpp:420`).
- **Potential generic replacement:** Already generic. Reusable verbatim.
- **Confidence:** CONFIRMED

### 3.15 Config / overlay
- **Component:** INI-backed typed config items; ImGui F12 overlay
- **Current implementation:** `src/config.h:291-454` (the `[DLSSG]` section, ~40 items), `src/config.cpp`, `src/overlay.cpp` (1548 lines), `BeastOfReincarnationFix.ini`
- **Dependency type:** GENERIC
- **Why required:** Everything in the FG chain is behind a switch and fail-closed. Runtime-tunable knobs round-trip through `WriteBackToConfig`/`ApplyConfigSnapshot` on both `DlssG` and `SwapChainFix`.
- **How game-specific:** Only the file name and the game-fix sections. Notably the overlay hooks install themselves lazily on the first F12, so the fragile presentation stack does not see a patched byte during startup (`dllmain.cpp:262-264`).
- **Potential generic replacement:** Already generic.
- **Confidence:** CONFIRMED

### 3.16 UObject / SDK access
- **Component:** Dumper-7 SDK usage
- **Current implementation:** `dllmain.cpp:54-75` (GObjects/AppendString/ProcessEvent offset scans), `dllmain.cpp:106-193` (HUD widget fixes), `dllmain.cpp:195-236` (console construction), `camera.cpp` (camera profiles + `UKismetSystemLibrary` console variables)
- **Dependency type:** UNREAL_SPECIFIC (the SDK plumbing) / GAME_SPECIFIC (the Blueprint class and widget names)
- **Why required for FG:** **Not required at all**, except for the optional self-kick path in 3.13. The FG chain has zero SDK dependency (grep-verified).
- **SDK classes actually reachable from the DLSS-G path:** none directly. Indirectly, through `DlssUpgrade::RequestFeatureRebuild` → `camera.cpp`: `SDK::UKismetSystemLibrary::{GetConsoleVariableStringValue, GetConsoleVariableIntValue, GetConsoleVariableFloatValue, ExecuteConsoleCommand}` (`camera.cpp:3090-3120`) and `SDK::UWorld` as the command target. The `dllmain.cpp` HUD/console work uses `UWidget`, `UPanelWidget`, `UOverlaySlot`, `UWBP_InGameHUD_C`, `UAibouSkillTreeWidget`, `UAibouMoviePlayerWidget`, `UCommonVideoPlayer`, `UEngine`, `UConsole`, `UInputSettings`, `UGameplayStatics` — all unrelated to FG.
- **Potential generic replacement:** For a generic UE port, replace the Dumper-7 SDK with a minimal `IConsoleManager`-only bridge (find `IConsoleManager::Get()` and `FindConsoleVariable` by signature) — far smaller surface than a full SDK dump.
- **Confidence:** CONFIRMED

---

## 4. All pattern scans, signatures and fixed offsets

### 4.1 Byte-pattern scans in the game executable

| # | Purpose | Pattern | Location | Classification |
|---|---|---|---|---|
| 1 | `SDK::Offsets::GObjects` (+0x3, rel) | `48 8B ?? ?? ?? ?? ?? 48 8B ?? ?? 48 8D ?? ?? EB ?? 33 ?? 8B ?? ?? C1 ??` | `dllmain.cpp:56` | GAME_SPECIFIC |
| 2 | `SDK::Offsets::AppendString` (+0xB, rel) | `48 8D ?? ?? ?? 48 89 ?? ?? ?? E8 ?? ?? ?? ?? 83 ?? ?? ?? 00 48 8D ?? ?? ?? ?? ?? 41 ?? 01 00 00 00 48 8B ??` | `dllmain.cpp:59` | GAME_SPECIFIC |
| 3 | `SDK::Offsets::ProcessEvent` (+0x13, rel) | `80 3D ?? ?? ?? ?? 00 75 ?? ?? 8B ?? ?? 8B ?? ?? 8B ?? E8 ?? ?? ?? ?? 48 8B ?? ?? ??` | `dllmain.cpp:62` | GAME_SPECIFIC |
| 4 | Current resolution readback (`rdx+0xA0/+0xA4`), midhook @+0xD | `89 ?? ?? ?? 48 85 ?? 0F 84 ?? ?? ?? ?? 48 8B ?? ?? ?? ?? ?? 48 85 ?? 4C 8D ?? ??` | `dllmain.cpp:80` | GAME_SPECIFIC |
| 5 | `AspectRatioAxisConstraint` — also the **per-tick driver for `Camera::Tick()` / `Focus::Tick()`** | `48 ?? ?? ?? ?? 00 00 4C ?? ?? 4D ?? ?? E8 ?? ?? ?? ?? 48 8B ?? ?? ?? ?? ??` | `dllmain.cpp:88` | GAME_SPECIFIC |
| 6 | `bConstrainAspectRatio` disable | `89 ?? ?? 0F B6 ?? ?? ?? ?? ?? D1 ?? 33 ?? 83 ?? 02 33 ?? 89 ?? ??` | `dllmain.cpp:99` | GAME_SPECIFIC |
| 7 | HUD widget activation | `48 8B ?? E8 ?? ?? ?? ?? 80 ?? ?? ?? ?? ?? 00 74 ?? 48 8B ?? E8 ?? ?? ?? ?? 48 8B ?? 48 85 ?? 0F 84 ?? ?? ?? ??` | `dllmain.cpp:109` | GAME_SPECIFIC |
| 8 | Video player open (stretched movies) | `48 8B ?? ?? ?? ?? ?? E8 ?? ?? ?? ?? 84 ?? 75 ?? 48 8B ?? E8 ?? ?? ?? ?? 48 8B ?? E8 ?? ?? ?? ?? 48 8B ?? ?? ?? ?? ?? E8 ?? ?? ?? ??` | `dllmain.cpp:168` | GAME_SPECIFIC |
| 9 | `IsDLSSSupported` startup-bug spoof (`rax = 1`) — **stale since game 1.0.7, warns and falls back** | `45 33 ?? 84 ?? 0F 85 ?? ?? ?? ?? 48 8B ?? E8 ?? ?? ?? ?? 48 8B ?? E8 ?? ?? ?? ??` | `upscaler.cpp:14` | GAME_SPECIFIC |
| 10 | **Camera site B (primary, FG-critical)** — `movups xmm,[view+0xB08]` = camera world position; anchor idx 4, ModR/M idx 2, known-good RVA `0x2698223` | `0F 10 ?? 08 0B 00 00 0F 29 ?? ?? 0F 11 ?? B0 04 00 00 F2 0F 10 ?? 18 0B 00 00 F2 0F 11 ?? C0 04 00 00` | `diagnostics.cpp:2049-2051` | GAME_SPECIFIC |
| 11 | **Camera site A (fallback, FG-critical)** — `movsd xmm,[view+0x4F0]` = first ViewMatrix element; anchor idx 4, ModR/M idx 3, includes its own SSE prefix, known-good RVA `0x26980af` | `F2 0F 10 ?? F0 04 00 00 F2 44 0F 10 ?? 10 05 00 00 F2 0F 10 ?? F8 04 00 00` | `diagnostics.cpp:2052-2054` | GAME_SPECIFIC |

Additional signature surveys live in `diagnostics.cpp` (`[BoR][ViewSite]`, `[BoR][UE]`) purely for logging and validation; `camera.cpp` carries the camera-profile hooks (out of FG scope).

### 4.2 Hard-coded structure offsets (view object, `FSceneView`-like)

`viewstate.cpp:22-32` — UNREAL_SPECIFIC layout, verified on the live WinGDK build and cross-checked against the Steam build:

| Offset | Meaning |
|---|---|
| `+0x1AF9` | `uint8` gate flag; `!= 0` selects substructure `+0xBC90`, `== 0` selects `+0x370` |
| `+0x25D0` | `FIntRect` left, top, right, bottom (render resolution) |
| `+0xB08` | 3 × `double` camera world position |
| `+0x370` / `+0xBC90` | `FViewMatrices` substructure (4 × `FMatrix44d`, 128 B each) |
| sub `+0x000` | projection **with** TAA jitter (not used) |
| sub `+0x080` | projection **without** jitter → `cameraViewToClip` |
| sub `+0x100` | inverse projection (not used) |
| sub `+0x180` | view matrix, world→view, orthonormal 3×3 |
| total read span | `0xBE90` (`ObjectSize`), probed with `VirtualQuery` + SEH-guarded copy |

Also in the camera-site *comments* (documenting the surrounding instructions, not read directly): `+0x4B0`, `+0x4C0`, `+0xB18`, `+0x4F0`, `+0x4F8`, `+0x510`.

### 4.3 COM vtable indices (read off headers, not guessed)

| Interface | Index | Method | Location |
|---|---|---|---|
| `IDXGIFactory` | 10 | `CreateSwapChain` | `swapchain.cpp:30` |
| `IDXGIFactory2` | 15 | `CreateSwapChainForHwnd` | `swapchain.cpp:31` |
| `IDXGISwapChain` | 8 | `Present` | `swapchain.cpp:36` |
| `IDXGISwapChain` | 13 | `ResizeBuffers` | `swapchain.cpp:37` |
| `IDXGISwapChain1` | 22 | `Present1` | `swapchain.cpp:38` |
| `IDXGISwapChain3` | 39 | `ResizeBuffers1` (only hooked when QI for `IDXGISwapChain3` succeeds) | `swapchain.cpp:39` |
| `ID3D12DeviceFactory` | 9 | `CreateDevice` | `gfxinit.cpp:52` |
| `ID3D12SDKConfiguration1` | 4 | `CreateDeviceFactory` | `gfxinit.cpp:57` |

### 4.4 Other magic values

| Value | Meaning | Location |
|---|---|---|
| `0x40` | `D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE` — depth + MV tag state | `dlssg.cpp:51` |
| `0x8` | `D3D12_RESOURCE_STATE_UNORDERED_ACCESS` — NGX Output / HUDLessColor tag state | `dlssg.cpp:67` |
| `0xBAD00000` | `NVSDK_NGX_Result_Fail` | `gfxinit.cpp:1489` |
| `1` | `NVSDK_NGX_Result_Success` | `gfxinit.cpp:1490` |
| `0` | `ViewportId` — one swapchain, one viewport | `dlssg.cpp:70` |
| `#101` | the D3D12 export ordinal the game resolves `D3D12CreateDevice` by — **resolved dynamically from the module's export directory, never hard-coded** | `gfxinit.cpp:187-191` |
| `"5.4"` / own `projectId` | `sl::Preferences` engine identity | `streamline.cpp:44-45` |
| `0x0F71CA1E` | OptiScaler's `applicationId`, referenced as the A/B alternative | `streamline.cpp:776` |
| `RESHADE_DISABLE_LOADING_CHECK=1` | env var that lets ReShade init under a non-canonical file name | `dxgiproxy.cpp:267` |

---

## 5. Quantification

Line counts (`wc -l`) of the FG-relevant translation units, total **13,516** lines:

| File | Lines | Primary classification |
|---|---|---|
| `dlssg.cpp` | 5,169 | NVIDIA_DLSS_SPECIFIC |
| `dlssg.h` | 365 | NVIDIA_DLSS_SPECIFIC |
| `gfxinit.cpp` | 2,531 | RENDER_API_SPECIFIC + NVIDIA_DLSS_SPECIFIC + GENERIC |
| `gfxinit.h` | 93 | GENERIC |
| `streamline.cpp` | 1,260 | NVIDIA_DLSS_SPECIFIC |
| `streamline.h` | 169 | NVIDIA_DLSS_SPECIFIC |
| `dlssupgrade.cpp` | 1,145 | NVIDIA + UNREAL + GAME |
| `dlssupgrade.h` | 346 | NVIDIA + UNREAL |
| `swapchain.cpp` | 867 | RENDER_API_SPECIFIC |
| `swapchain.h` | 143 | RENDER_API_SPECIFIC |
| `dxgiproxy.cpp` | 614 | RENDER_API_SPECIFIC/GENERIC |
| `dxgiproxy.h` | 42 | GENERIC |
| `memory.cpp` | 314 | GENERIC |
| `memory.h` | 98 | GENERIC |
| `viewstate.cpp` | 306 | UNREAL_SPECIFIC |
| `viewstate.h` | 54 | UNREAL_SPECIFIC |

Plus, outside those files: `diagnostics.cpp:2035-2285` (~250 lines, the camera-site resolver — GAME_SPECIFIC), `camera.cpp:2900-3700` (~800 lines, the UE console-variable bridge — UNREAL/GAME_SPECIFIC), `upscaler.cpp` (44 lines, GAME_SPECIFIC), and roughly 120 lines of `[DLSSG]` config items in `config.h`.

### Rough split of the ~14,700 FG-relevant lines

| Bucket | Est. lines | Share | Content |
|---|---|---|---|
| **GENERIC** (Win32, PE, pattern-scan infra, config, pacer, logging, timing instrumentation) | ~1,900 | **~13%** | `memory.*`, `dxgiproxy.h`, `gfxinit.h`, the pacer + `[FG-time]`/`[FG-hb]` instrumentation inside `dlssg.cpp`, config plumbing |
| **RENDER_API_SPECIFIC** (DXGI/D3D12: proxy, factory, swapchain, device capture) | ~2,600 | **~18%** | `swapchain.*`, `dxgiproxy.cpp`, the DXGI/D3D12 half of `gfxinit.cpp` |
| **NVIDIA_DLSS_SPECIFIC** (Streamline + NGX) | ~8,400 | **~57%** | `dlssg.*`, `streamline.*`, the NGX-hook half of `gfxinit.cpp`, the NGX half of `dlssupgrade.*` |
| **UNREAL_SPECIFIC** (view-object layout, `r.*` console variables, UI-in-backbuffer consequence) | ~1,300 | **~9%** | `viewstate.*`, `camera.cpp` engine bridge, the UE half of `dlssupgrade.*` |
| **GAME_SPECIFIC** (byte signatures, known-good RVAs, measured per-build behaviour) | ~450 | **~3%** | `diagnostics.cpp:2035-2285`, `upscaler.cpp`, the pattern strings in `dllmain.cpp` |

**Caveat on this table:** a very large fraction of `dlssg.cpp` is diagnostics, verdict logic, log narration and A/B switches rather than the mechanism itself. The *mechanism* is far smaller than the line count suggests — the payload submission (`SubmitFromPresent`, `dlssg.cpp:4212-4395`) plus the constants derivation (`BuildConstants`, `dlssg.cpp:3442-3529`) plus the NGX read (`ReadNgxRaw`, `dlssg.cpp:474-502`) is under 400 lines total. Confidence on the buckets: HIGH_CONFIDENCE (boundaries within `dlssg.cpp` and `gfxinit.cpp` are judgement calls, since both files mix categories).

### Portability verdict in one line
**~88% of the FG-relevant code is game-agnostic** (GENERIC + RENDER_API + NVIDIA_DLSS). The entire game-specific surface is the **camera-matrix acquisition** — two byte signatures plus one offset table — and it already has an INI escape hatch. The Unreal-specific surface beyond that is the *consequence* of UE's design (no separate UI layer, no `GetCurrentBackBufferIndex` call, `r.*` console variables), each of which is already handled generically.

---

## 6. Key design decisions worth carrying to any port

Extracted from the code comments and `docs/windgk_dlssg_investigation.md` / `docs/dlssg-status.md`. These are the hard-won findings, each of which cost at least one debugging session:

1. **`slDLSSGSetOptions` must be sent EVERY frame.** `sl.dlss_g`'s `presentCommon` zero-initialises its per-present options to `mode = eOff` and fills them through a frame-keyed lookup; a miss means "off" silently, with `DLSSGStatus 0` and no error bit. Sending on change only covers exactly one frame. (`dlssg.cpp:1906-1912`, `docs/dlssg-status.md:20-25`) — **this was the single root cause of "nothing generates".**
2. **`ePresentStart` / `ePresentEnd` markers plus `slReflexSleep` are mandatory**, with the same frame token as that frame's tags and constants. (`docs/dlssg-status.md:31-32`)
3. **Exactly one `slReflexSleep` per frame**, and its placement depends on whether a frame limit makes it block. (`dlssg.cpp:2995-3023`)
4. **Strip `eAllowOTA | eLoadDownloadedPlugins`** from the `slInit` flags, or an older OTA `sl.common` answers the DLSS-G capability queries first. (`streamline.cpp:746-758`)
5. **Set `eUseFrameBasedResourceTagging` at init time** — `slSetTagForFrame` requires it and it cannot be set later. (`streamline.cpp:740-744`)
6. **Let Streamline own the frame index** (`slGetNewFrameToken(token, nullptr)`): DLSS-G looks constants and tags up by *its own* index, so an own counter starting at 1 can never line up. (`dlssg.cpp:3724-3730`)
7. **Tag all four required buffers**, using a null resource for the ones you do not have. (`dlssg.cpp:3761-3777`)
8. **Tag HUDLessColor *after* the original EvaluateFeature** — only then does the NGX "Output" hold this frame's image and only then is `eValidUntilPresent` truthful. (`dlssg.h:78-87`)
9. **Submit from Present, not from the NGX detour.** DLSS-G reads tags and constants at present time for the frame it is presenting. (`dlssg.h:88-102`)
10. **Keep the Reflex/PCL chain advancing on presents with no new evaluate** (marker-only path), or `sl.dlss_g` declares Reflex missing and stops interpolating. (`dlssg.cpp:3937-4128`)
11. **Call `IDXGISwapChain3::GetCurrentBackBufferIndex` on Unreal's behalf.** (`swapchain.cpp:271-283`)
12. **Never raise `BufferCount` above what the game requested** — the value is application-visible and caused an OOB crash. (`docs/dlssg-status.md:128-129`)
13. **`ForceVsync = 1` is the field-proven tearing fix** under FG (git log `4125658`); G-Sync was fullscreen-only and the game runs windowed (git log `2e5220d`).
14. **Own the frame limiter under FG.** The driver limiter blocked 13-16.6 ms/frame regardless of cap value. (`dlssg.h:208-215`)
15. **`eWarnOutOfVRAM` is a warning, not an error.** Treating it as fatal took the whole feeding pipeline down for a session. (`dlssg.cpp:213-234`)
16. **Fail-closed everywhere.** Every scan requires exactly one match; every snapshot is validated; every Streamline error trips a one-way brake that keeps the cheap data collection running so the log still shows what the renderer delivers.

---

## 7. Open questions / gaps recorded in the repo

- Where this build creates its `ID3D12Device` was long unknown; only DRED and root-signature resolutions were visible from `d3d12.dll`. Resolved in code by the Agility SDK route, and documented as *not required* for DLSS-G (`docs/dlssg-status.md:104-106`).
- `Host SDK version` 2.11.1 (reference) vs 2.12.0 (this mod) — an unexplained residual difference, not established as a cause.
- vtable clone vs. detours on function bodies: SL identifies its proxies by a private IID; no evidence of harm, but OptiScaler uses detours (`docs/dlssg-status.md:109-111`).
- `MultiFrameCountMax` answers 1 on this machine with the engine identity (2x FG only); whether OptiScaler's `applicationId` unlocks more is exactly what `[DLSSG] SlApplicationId` exists to test. The `SlApplicationId` hypothesis was already refuted once (git log `2ae3432`).
- Simulation markers (`eSimulationStart/End`) are deliberately not implemented yet; named as the next lever if FG stutters (`docs/dlssg-status.md:63-64`).
