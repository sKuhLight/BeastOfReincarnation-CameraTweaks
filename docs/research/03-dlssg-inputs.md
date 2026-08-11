# 03 — DLSS Frame Generation (DLSS-G / DLSS-FG): Exact Runtime Input Contract

Research Agent 3 · investigation into generalizing an `sl.dlss_g` injection from one UE title to arbitrary games.

## 0. Sources and ground truth

| Tag | Source | Notes |
|---|---|---|
| `[HDR-LOCAL]` | `C:\Daten\Repos\BeastOfReincarnation-CameraTweaks\external\streamline\include\*.h` | **Verified byte-identical** to SL SDK 2.12.0 headers (`diff -q` on `sl.h`, `sl_consts.h`, `sl_core_types.h`, `sl_dlss_g.h`, `sl_reflex.h`, `sl_pcl.h`, `sl_version.h` → all SAME). So the local headers *are* SL 2.12.0. |
| `[SDK]` | `github.com/NVIDIA-RTX/Streamline` @ tag-less `master`, cloned to `scratchpad/sl-sdk`, `SL_VERSION 2.12.0` | Full source for `sl.common`, `sl.reflex`, `sl.pcl`, `sl.dlss`, `sl.interposer`. **`sl.dlss_g` plugin source is NOT published** (`source/plugins/` has no `sl.dlss_g`) — the FG plugin is binary-only. |
| `[FG-GUIDE]` | `sl-sdk/docs/ProgrammingGuideDLSS_G.md` (v2.12.0, 1197 lines) | Primary normative document. |
| `[GUIDE]` | `sl-sdk/docs/ProgrammingGuide.md`, `ProgrammingGuideReflex.md`, `ProgrammingGuidePCL.md`, `ProgrammingGuideManualHooking.md` | |
| `[IMGUI]` | `sl-sdk/docs/Debugging - SL ImGUI (Realtime Data Inspection).md` | FG debug buffer semantics. |
| `[CHANGELOG]` | `sl-sdk/changelog.txt` | Version deltas 2.2.0 → 2.12.0. |
| `[NGX-RE]` | `github.com/Nukem9/dlssg-to-fsr3` @ `master`, cloned to `scratchpad/dlssg-fsr3` | Reverse-engineered NGX DLSSG parameter contract (`source/maindll/FFFrameInterpolator.cpp`, `NGX/NvNGXDirectX12.cpp`). Third-party RE, not NVIDIA-authored. |
| `[UE-FG]` | `scratchpad/fg_guide.txt` — extracted text of NVIDIA's *Unreal Engine DLSS Frame Generation Plugin (Streamline)* guide | Authoritative for the "Unreal-generic" column. |
| `[PDF]` | `sl-sdk/docs/DLSS-FG Programming Guide.pdf` (31 MB) | **Could not be read** — no `pdftoppm`/poppler in this environment. Contains the NGX-level FG guide incl. "Troubleshooting and Optional Features" and the in-game debug visualization tests. **Recommend a follow-up read on a machine with poppler.** |

Confidence labels: `CONFIRMED` (explicit in NVIDIA source/doc), `HIGH_CONFIDENCE` (strong indirect evidence in NVIDIA source/doc), `LIKELY` (reasoned from RE'd code or consistent secondary evidence), `SPECULATIVE` (engineering inference), `UNKNOWN`.

---

## 1. Direct answers to the coordinator's three questions

### 1.1 Which `sl::Constants` are truly mandatory vs. derivable by SL?

**SL never derives anything in `sl::Constants` for you.** `slSetConstants` runs exactly one validator, once per process (`SL_RUN_ONCE`), and it only emits `SL_LOG_WARN` — nothing is computed, nothing is rejected. `[SDK] source/plugins/sl.common/commonEntry.cpp:472-532` — CONFIRMED:

```cpp
void validateCommonConstants(const Constants& consts)   // commonEntry.cpp:472
{
    SL_VALIDATE_FLOAT4x4(consts.cameraViewToClip);   // warns if [0].x == INVALID_FLOAT
    SL_VALIDATE_FLOAT4x4(consts.clipToCameraView);
    SL_VALIDATE_FLOAT4x4(consts.clipToPrevClip);
    SL_VALIDATE_FLOAT4x4(consts.prevClipToClip);
    SL_VALIDATE_FLOAT2(consts.jitterOffset);  SL_VALIDATE_FLOAT2(consts.mvecScale);
    SL_VALIDATE_FLOAT2(consts.cameraPinholeOffset);
    SL_VALIDATE_FLOAT3(consts.cameraPos/Up/Right/Fwd);
    SL_VALIDATE_FLOAT(consts.cameraNear/Far/FOV/AspectRatio);
    if (consts.cameraMotionIncluded != sl::eTrue) SL_VALIDATE_FLOAT(consts.motionVectorsInvalidValue);
    SL_VALIDATE_BOOL(depthInverted, cameraMotionIncluded, motionVectors3D, reset,
                     orthographicProjection, motionVectorsDilated, motionVectorsJittered);
}
```

Note `clipToLensClip` is **not** validated (documented "Optional"), and `minRelativeLinearDepthObjectSeparation` is explicitly optional (comment at `:516`).

The only *behavioural* fallback in `sl.common` is temporal/viewport, not per-field (`commonInterface.h:593-623`) — CONFIRMED:
* if constants for the exact presented frame index are missing → **SL silently uses the last-set constants** and logs `SL_LOG_ERROR_ONCE("Unable to find 'common' constants for frame %u - id %u - using last set for frame %u - this needs to be fixed if occurring every frame")`. Queue depth is 3 frames (`ViewportIdFrameData<3,true> constants`, `commonEntry.cpp:139`).
* if constants were never set for your `viewport` id → falls back to **viewport 0**; if 0 is also unset → `eNotFound`, and the FG plugin reports `DLSSGStatus::eFailCommonConstantsInvalid` (pink overlay).

Practical tiering for a DLSS-G-only injection (the FG plugin's *actual* consumption is only partly knowable because `sl.dlss_g` is closed; the strongest independent evidence is which values `sl.dlss_g` forwards to NGX, from `[NGX-RE]`):

| Field | Verdict for FG | Evidence |
|---|---|---|
| `cameraViewToClip` | **Mandatory-effective.** Forwarded to NGX as `DLSSG.CameraViewToClip`; `[NGX-RE]` derives near/far/vertical-FOV from it and *prefers* it over the scalar fields. | `[NGX-RE] FFFrameInterpolator.cpp:388` — LIKELY→HIGH_CONFIDENCE |
| `clipToPrevClip` | **Mandatory-effective.** This is the camera-motion channel; the FG debug view "Dynamic Objects" = "pixels with non-zero mvec *excluding motion caused by camera movement*", which requires FG to know camera motion analytically. | `[IMGUI]` line 51 — HIGH_CONFIDENCE |
| `prevClipToClip` | Mandatory per header ("all parameters must be provided unless marked optional"); it is exactly `inverse(clipToPrevClip)`, so cheap. Whether `sl.dlss_g` reads it is UNKNOWN; `sl.dlss` (SR) does not. | `[HDR-LOCAL] sl_consts.h:197-199` — CONFIRMED (contract) / UNKNOWN (consumption) |
| `clipToCameraView` | Mandatory per header; `inverse(cameraViewToClip)`. Used by `sl.dlss` for camera-motion reconstruction. | CONFIRMED (contract) |
| `jitterOffset` | **Mandatory-effective if `motionVectorsJittered == eTrue`**; forwarded as `DLSSG.JitterOffsetX/Y`. If your mvecs are jitter-free, the value still must be set (validator) but is inert. | `[NGX-RE]:372` — HIGH_CONFIDENCE |
| `mvecScale` | **Hard mandatory.** See §3.2. | `[FG-GUIDE] §7.0` — CONFIRMED |
| `depthInverted` | **Hard mandatory.** Forwarded as `DLSSG.DepthInverted`. | `[NGX-RE]:377` — CONFIRMED |
| `motionVectorsDilated`, `motionVectorsJittered` | **Mandatory-effective**, forwarded 1:1 as `DLSSG.MvecDilated` / `DLSSG.MvecJittered`. | `[NGX-RE]:363-364` — CONFIRMED |
| `reset` | **Mandatory-effective**, forwarded as `DLSSG.Reset`. ASCD partially covers omissions (§3.16). | `[NGX-RE]:378,281` — CONFIRMED |
| `orthographicProjection` | Forwarded as `DLSSG.OrthoProjection`; when true, `[NGX-RE]` *skips* matrix-based near/far/FOV derivation. Set `eFalse` for normal 3D. | `[NGX-RE]:382` — CONFIRMED |
| `cameraNear`, `cameraFar` | **Needed but tolerant.** Forwarded as `DLSSG.CameraNear/Far` and used only as a *fallback* when the projection matrix is unusable. NVIDIA's own UE plugin ships **hardcoded** `r.Streamline.CustomCameraNearPlane=0.01` / `CustomCameraFarPlane=75000.0` with the explicit note: *"Used for internal DLSS Frame Generation purposes, **does not need to match corresponding value used by engine**"*. | `[UE-FG]` p.5 — CONFIRMED |
| `cameraFOV` | Same tolerance class; fallback only, and `[NGX-RE]` notes titles disagree on degrees vs radians (SL header says radians). | `[UE-FG]`, `[NGX-RE]:442-449` — HIGH_CONFIDENCE |
| `cameraAspectRatio` | Validated; no evidence of FG consumption (no NGX param). | UNKNOWN / low risk |
| `cameraPos`, `cameraUp`, `cameraRight`, `cameraFwd` | **Mandatory for ASCD only.** ASCD stitches `[right | up | fwd]` into a 3×3 and *requires it to be orthonormal*; "If the orthonormal check fails, **ASCD is entirely disabled**" and it logs a failure **every frame**. No NGX param for them → not used by the interpolation kernels themselves. | `[FG-GUIDE] §20.1` — CONFIRMED |
| `cameraMotionIncluded` | Validated. For FG the guide *demands* a **dense** mvec field that already includes camera motion, and there is **no NGX param** for a "camera motion included" flag → FG will not reconstruct it for you. (`sl.dlss`/SR *does* reconstruct it with `shaders/mvec.hlsl` when `eFalse`; `dlssEntry.cpp:580-640` — CONFIRMED for SR only.) Set `eTrue` and provide dense mvecs. | `[FG-GUIDE] §5.1`, `[NGX-RE]` param list — HIGH_CONFIDENCE |
| `motionVectors3D` | Validated; no NGX param. Set `eFalse`. | UNKNOWN / low risk |
| `motionVectorsInvalidValue` | Only required if `cameraMotionIncluded == eFalse`. Skip by setting `cameraMotionIncluded = eTrue`. | `commonEntry.cpp:499-504` — CONFIRMED |
| `cameraPinholeOffset` | Documented Optional but *is* validated → set to `{0,0}` to silence the warning. | CONFIRMED |
| `renderingGameFrames` | **Doc/header inconsistency.** `[FG-GUIDE] §17` and `[GUIDE] §2.11.1`'s inlined snippet both tell you to set `sl::Constants::renderingGameFrames`, but **the 2.12.0 `sl_consts.h` has no such field** (it was removed; `[GUIDE]`'s listing is stale, it also still shows `kStructVersion`-less `Constants`). Do not look for it. | CONFIRMED (header) |

**Bottom line for the mod:** fill *every* field (cheap: it's one memset + ~20 assignments), because the validator's warnings are your only feedback channel and `eFailCommonConstantsInvalid` is coarse. The fields where *accuracy* actually matters are: `mvecScale`, `depthInverted`, `motionVectorsDilated/Jittered` (+ `jitterOffset` if jittered), `cameraViewToClip`, `clipToPrevClip`, `reset`, and the orthonormal camera basis. `cameraNear/Far/FOV/aspect` are, per NVIDIA's own UE plugin, safe to approximate.

### 1.2 What exactly breaks without HUD-less color?

`kBufferTypeHUDLessColor` is **not** in the required set — the required set is Depth + Motion Vectors (+ the auto-intercepted backbuffer) `[FG-GUIDE] §5.1` — CONFIRMED. What you lose, in decreasing order of certainty:

1. **UI/HUD interpolation quality.** "For the best image quality, it is **critical** to provide a Hudless (pre-UI) buffer and a UI buffer. The frame generation algorithm can use these resources to **reduce distortion of HUD elements during interpolation**." `[FG-GUIDE] §5.1` — CONFIRMED. Without them FG interpolates the composited backbuffer, so static 2D UI is warped/ghosted by the scene's motion vectors: crosshairs smear, text edges shimmer, minimaps and health bars wobble on fast camera pans. (Mechanism corroborated generally by public FG analyses — LIKELY for the exact artifact list.)
2. **User Interface Recomposition is unavailable.** `DLSSGOptions::enableUserInterfaceRecomposition` requires *both* Hudless and a UI buffer; it separates HUD from scene, interpolates them independently and recomposites — "significantly-improved UI interpolation quality". `[FG-GUIDE] §6.6` — CONFIRMED.
3. **Automatic fullscreen-menu detection is unavailable** — `DLSSGFlags::eEnableFullscreenMenuDetection` requires `kBufferTypeUIColorAndAlpha`. `[FG-GUIDE] §6.5` — CONFIRMED. (This one needs the *UI* buffer, not Hudless.)
4. **Optical-flow input degrades.** In the RE'd NGX path, Hudless is the *preferred* optical-flow color input, with the backbuffer only as fallback: `if (!Load("DLSSG.HUDLess", &desc.color) && !Load("DLSSG.Backbuffer", &desc.color)) return false;` `[NGX-RE] FFFrameInterpolator.cpp:271-273` — LIKELY that `sl.dlss_g`+NGX-FG behaves analogously, i.e. without Hudless the OFA/flow stage sees UI pixels as scene content and produces bogus flow under UI.
5. **Nothing hard-fails.** No `DLSSGStatus` bit corresponds to missing Hudless/UI; FG runs. CONFIRMED by the status enum in `[HDR-LOCAL] sl_dlss_g.h:125-143`.

Constraints if you *do* provide it: same colour space and post-processing as the backbuffer (i.e. **tonemapped**), same dimensions/extent as the backbuffer, and `Blend(Hudless, UI) == FinalColor` must hold. `[FG-GUIDE] §5.1`, checklist line 32 — CONFIRMED. `[NGX-RE]`'s Dying Light 2 workaround is a cautionary tale: an *untonemapped* "HUDless" buffer is worse than none, and the mod force-nulls it (`FFFrameInterpolator.cpp:192-199`).

*Unreal-specific*: NVIDIA's own UE plugin **does** tag Hudless by default — `r.Streamline.TagSceneColorWithoutHUD` (default **true**; editor default false) — and it obtains the UI buffer *not* from a separate UI render target but by **extracting the backbuffer alpha channel right before Present**, gated by `r.Streamline.TagUIColorAlpha` (default true), `r.Streamline.TagUIColorAlphaThreshold` (default 0.0) and a helper pass `r.Streamline.ClearSceneColorAlpha` (default true) that clears scene-colour alpha at end of post-processing so UMG's alpha writes are the only alpha in the frame. `[UE-FG]` pp.3-5 — CONFIRMED. **This is directly transplantable**: a generic injector can synthesize UI-alpha from the final backbuffer's alpha if (and only if) the title's UI writes alpha — and can synthesize Hudless by snapshotting the post-processed scene colour before the UI/Slate pass.

### 1.3 What exactly breaks without Simulation markers?

Marker roles, from the only open-source consumer (`sl.reflex`):

* **`PCLMarker::ePresentStart` is the load-bearing one for FG.** `[SDK] source/plugins/sl.reflex/reflexEntry.cpp:344-365` — CONFIRMED:
  ```cpp
  if (pcl_marker == PCLMarker::ePresentStart
      || (ctx.engine == EngineType::eUnity && pcl_marker == PCLMarker::eRenderSubmitEnd)) {
      // This frame-id assists present-time SL features like DLSS FG and LW to detect id of the frame
      // being currently processed on the present thread.
      api::getContext()->parameters->set(sl::param::latency::kMarkerPresentFrame, *frame);
      ...
  }
  ```
  Without it, `sl.dlss_g` cannot map the `Present()` it is intercepting to a frame index → it looks up constants/tags for the wrong frame → `SL_LOG_ERROR_ONCE("Unable to find 'common' constants for frame N …")` and stale-camera interpolation (judder, wrong-direction warping, ghost trails). `[FG-GUIDE] §8.0` states this explicitly: *"Special attention should be paid to the markers `eReflexMarkerPresentStart` and `eReflexMarkerPresentEnd` which must provide correct frame index"*, and *"If you see a warning … `common constants cannot be found for frame N` that indicates that sl.reflex markers `ePresentStart`/`ePresentEnd` are out of sync with the actual frame being presented."* — CONFIRMED. Note the built-in Unity escape hatch: `eRenderSubmitEnd` can stand in for `ePresentStart` when present markers are impractical — relevant precedent for an injector that cannot reach the app's present-call boundary cleanly.
* **`eSimulationStart`** is where `slGetNewFrameToken` belongs (`[GUIDE] §2.10`: "this would be the exact same place where normally `ReflexMarker::eSimulationStart` would be placed") and it seeds Reflex's simulation-timing history (`reflexEntry.cpp:797-806`, `simulationStartTimes[frame % N]`) and is forwarded to the driver via `setReflexMarker` for the low-latency pacing loop. Missing/misplaced sim markers therefore degrade **latency and frame pacing** (the driver's Reflex pacer has no simulation cadence to align to; the Reflex Verification HUD shows zero "Simulation Interval"), and break Reflex QA (`App_Called_Sleep`, PCL ≠ 0). `[GUIDE] §2.10`, `[Reflex] §8.0` — HIGH_CONFIDENCE for the pacing/latency consequence; there is **no evidence** that a missing `eSimulationStart` breaks interpolation *correctness*.
* **`eSimulationEnd`, `eRenderSubmitStart/End`** — needed for complete Reflex/PCL stats and for the Reflex sleep to be well-placed; `eRenderSubmitStart` additionally participates in an internal game-wait fence (`reflexEntry.cpp:809-812`). No FG-correctness dependency found — LIKELY inconsequential for image quality.
* **`slReflexSleep`** must be called every frame regardless of Reflex mode (`[Reflex] §4.0/§8.0` — CONFIRMED); `slReflexSetOptions` at least once (see §5.5).
* **Hard gate:** `DLSSGStatus::eFailReflexNotDetectedAtRuntime` — *"Reflex is not active while DLSS-G is running, Reflex must be turned on when DLSS-G is on"* `[HDR-LOCAL] sl_dlss_g.h:131` — CONFIRMED. FG paints a **pink overlay** in this state `[FG-GUIDE] §14.3`.

**Minimum viable marker set for an injector:** `slReflexSetOptions` once → per frame: `slGetNewFrameToken` → `eSimulationStart` → `slReflexSleep` → `eSimulationEnd` → `eRenderSubmitStart/End` → **`ePresentStart` with the frame token whose constants/tags you set** → `Present()` → `ePresentEnd`. The `ePresentStart` frame-index/token correspondence is the single hardest correctness requirement of the whole integration.

### 1.4 What breaks with `clipToPrevClip` reconstructed from two consecutive frames?

Reconstruction is the *intended* path — SL ships `recalculateCameraMatrices()` in `sl_matrix_helpers.h:178-219` which does exactly this (build `cameraViewToWorld` from `cameraPos/Right/Up/Fwd`, `calcCameraToPrevCamera` against the previous frame's matrix, multiply by the previous `cameraViewToClip`, then `prevClipToClip = invert(clipToPrevClip)`). It even re-derives `cameraUp = normalize(cross(fwd, right))`, which conveniently guarantees the orthonormality ASCD demands. CONFIRMED.

But NVIDIA labels its own storage of the previous frame `// ********* DO NOT USE THIS IN ANYTHING PROPER *********` (`sl_matrix_helpers.h:191,216`) with the comment *"These should be provided by the app, or **stored by association with the view index**"*. The concrete failure modes of a naive two-frame reconstruction — all HIGH_CONFIDENCE unless noted:

1. **Static previous-frame state ⇒ single-viewport only.** `recalculateCameraMatrices` uses function-local `static` matrices. Any second view (split-screen, PIE window, scene-capture, cubemap/shadow view, editor viewport) that flows through the same call site interleaves its camera into the history and produces garbage `clipToPrevClip` for both. In UE this is precisely why the NVIDIA plugin has `r.Streamline.ViewIdOverride` (default: force view id 0) and why FG is limited to a single PIE window `[UE-FG]` — CONFIRMED. **Mitigation:** key your previous-frame cache by view/viewport id and only accept the primary game view (in UE: the view whose family targets the swapchain, not `SceneCapture`/shadow/reflection views).
2. **Frame-pairing skew.** If you sample `FSceneView` on the render thread but tag/present under a different frame token, `clipToPrevClip` describes a *different* frame pair than the mvecs. Symptom: mvecs and camera motion disagree → the interpolated frame shears, and geometry appears to slide against the camera under pure rotation. This is the same failure class as a wrong `ePresentStart` frame id, and SL's silent "use last set constants" fallback (§1.1) will hide it from you except for one `SL_LOG_ERROR_ONCE`. — HIGH_CONFIDENCE.
3. **Jitter contamination.** *"All SL matrices are row-major and should **not** contain any jitter offsets"* `[FG-GUIDE] §7.0`, `[HDR-LOCAL] sl_consts.h:183-185` — CONFIRMED. In UE you must take the **un-jittered** projection (e.g. `FViewMatrices::GetProjectionNoAAMatrix()` / `ProjectionMatrixUnadjustedForRHI` without `TemporalJitterPixels`), otherwise `clipToPrevClip` bakes in ±0.5px of TAA jitter which reads as high-frequency global motion → shimmer and 1-pixel edge crawl on generated frames, worst at low framerate.
4. **Translated-world-space trap (UE-specific, very easy to hit).** UE's `FViewMatrices::GetViewMatrix()` is often used in *translated* world space (`PreViewTranslation` = -camera position, and it **changes every frame**). Composing frame N's translated view matrix with frame N-1's yields a matrix that double-counts the camera translation → large spurious world motion. Use absolute world→view (`GetViewMatrix()` with `PreViewTranslation` removed, or `GetInvViewMatrix()`/`ViewOrigin` to build `cameraViewToWorld`) — and note `calcCameraToPrevCamera` already handles the fp32 precision issue for you by camera-centring both matrices (`sl_matrix_helpers.h:154-170`). — HIGH_CONFIDENCE.
5. **First frame / discontinuities.** The static previous matrices initialize to identity → frame 1's `clipToPrevClip` is meaningless. Every camera cut, teleport, cutscene splice, resolution change and level load produces one more meaningless pair. **You must raise `Constants::reset = eTrue`** for those frames. Partial safety net: ASCD (Auto Scene Change Detection, on in all FG build variants since SL 2.2.0) annotates the reset flag itself from the camera basis — but **only if that basis is orthonormal**, otherwise ASCD disables itself completely. `[FG-GUIDE] §20`, `[CHANGELOG] 2.2.0` — CONFIRMED.
6. **Handedness/row-major mismatch.** SL is row-major (`float4x4` = 4 rows, `sl_consts.h:131-141`) and `recalculateCameraMatrices` builds `cameraViewToWorld` as rows `[right, up, fwd, pos]`. UE is also row-vector/row-major, which is lucky, but a left/right-handed or fwd-sign error yields an *orthonormal* (so ASCD-passing) yet wrong matrix — the nastiest case, because you get no diagnostic at all, only inverted-looking warping. Validate with the SL ImGUI "Alignment" and "Dynamic Objects" views (§7). — HIGH_CONFIDENCE.
7. **Not a problem:** reconstructing from two frames costs no accuracy versus engine-provided matrices when 1-6 are handled — SL's own reference implementation does exactly this, and per §1.1 `cameraNear/Far/FOV` need not even be exact.

---

## 2. Executive input matrix

| Input | FG requirement | Struct / tag |
|---|---|---|
| Backbuffer (final colour) | auto-intercepted, never tagged (tag only to pass a subrect) | `kBufferTypeBackbuffer = 53` |
| Depth | **mandatory** | `kBufferTypeDepth = 0` |
| Motion vectors | **mandatory** | `kBufferTypeMotionVectors = 1` |
| HUD-less colour | optional (quality-critical) | `kBufferTypeHUDLessColor = 2` |
| UI alpha (1ch, preferred) | optional | `kBufferTypeUIAlpha = 69` |
| UI colour+alpha (4ch) | optional; required for fullscreen-menu detection | `kBufferTypeUIColorAndAlpha = 23` |
| Bidirectional distortion field | optional; only for strong post-process distortion | `kBufferTypeBidirectionalDistortionField = 50` |
| Common constants | **mandatory, every frame, once per frame** | `sl::Constants` via `slSetConstants` |
| Frame token | **mandatory** | `slGetNewFrameToken` |
| Viewport handle | **mandatory** (use `0`) | `sl::ViewportHandle` |
| Reflex + PCL | **mandatory** (hard runtime gate) | `slReflexSetOptions`/`slReflexSleep`/`slPCLSetMarker` |
| Command queue creation hook | **mandatory** | `eID3D12Device_CreateCommandQueue` |
| Swapchain hooks | **mandatory** | `eIDXGIFactory_CreateSwapChain*`, `eIDXGISwapChain_Present/Present1/GetBuffer/ResizeBuffers/ResizeBuffers1/GetCurrentBackBufferIndex/SetFullscreenState` |
| Exposure | **not an FG input** (no tag consumed, no NGX param) | — |
| Frame delta-time / timing | **not an input** — FG owns pacing | — |
| Optical flow | **internally generated** (HW OFA / OFA-interop) | — |

---

## 3. Per-input detail

### 3.1 Motion vectors
* **Input:** dense screen-space motion vector field.
* **Required by DLSS FG:** **mandatory** — `[FG-GUIDE] §5.1` lists Depth + Motion Vectors as the two tagged requirements — CONFIRMED.
* **Purpose:** the primary correspondence field for interpolation; combined with `clipToPrevClip` it also lets FG isolate *dynamic-object* motion from camera motion (`[IMGUI]` "Dynamic Objects" view) — CONFIRMED.
* **Struct/Tag:** `sl::kBufferTypeMotionVectors` (=1). Flags: `Constants::mvecScale`, `motionVectorsDilated`, `motionVectorsJittered`, `motionVectors3D`, `cameraMotionIncluded`, `motionVectorsInvalidValue`. Optional per-tag `Extent` and (for dynamic res) per-frame extents. NGX: `DLSSG.MVecs`, `DLSSG.MVecsSubrectWidth/Height`, `DLSSG.MvecScaleX/Y`, `DLSSG.MvecDilated`, `DLSSG.MvecJittered`.
* **Content contract:** *"Dense motion vector field (i.e. includes camera motion, and motion of dynamic objects)"*, and *"this is the same set of requirements as DLSS-SR, and the same motion vectors can be used for both"* `[FG-GUIDE] §5.1` — CONFIRMED. **Direct consequence for our mod: the mvec buffer we already sniff from the game's DLSS-SR `NVSDK_NGX_D3D12_EvaluateFeature` call is exactly the right buffer** (same for depth).
* **Format:** no format is mandated; any 2-channel-or-more signed texture works because `mvecScale` normalizes. `DLSSGOptions::mvecBufferFormat` exists only for the VRAM estimate. Vulkan example uses `VK_FORMAT_R32G32_SFLOAT` `[GUIDE] §6.2` — CONFIRMED.
* **Resolution:** low-res (render-res) **and** display-res both supported. `DLSSGOptions` carries separate `mvecDepthWidth/Height` vs `colorWidth/Height`; dynamic-res mode lets mvec/depth extents change per frame while colour is fixed `[FG-GUIDE] §10.0` — CONFIRMED. `[NGX-RE]` computes `MotionVectorsFullResolution = (postUpscaleRes == mvecExtent)` — LIKELY the same distinction exists inside NGX-FG. NVIDIA's UE plugin defaults to **low-res** mvecs (`r.Streamline.DilateMotionVectors = 0`) and offers dilated high-res as an opt-in quality tweak `[UE-FG]` — CONFIRMED.
* **Dilated / undilated:** both accepted, declare via `motionVectorsDilated`. Undilated (raw) is the default in UE.
* **D3D12-generic source:** not derivable from D3D12 state alone. Practical generic sources, in order of reliability: (a) intercept the game's own upscaler call — NGX DLSS/DLSS-D `EvaluateFeature` params (`NVSDK_NGX_Parameter_MotionVectors`, `MV_Scale_X/Y`, `MV_Offset_X/Y`, `Jitter_Offset_X/Y`, `DLSS_Render_Subrect_Dimensions_*`, `Reset`) or FSR2/3 `Dispatch` descriptors; (b) intercept SL's own `slSetTagForFrame` if the game already uses SL; (c) heuristic RT sniffing (fragile). Verdict: **reconstructible only via (a)/(b)** — HIGH_CONFIDENCE.
* **Unreal-generic source:** `FVelocityRendering` output (`SceneTextures.Velocity` / `FSceneTextureParameters::GBufferVelocityTexture`) at render resolution; NVIDIA's plugin tags it from a `FSceneViewExtension` post-pass and applies `scale = 1/viewRect.Size * r.Streamline.MotionVectorScale` `[UE-FG]` — CONFIRMED. Caveat: UE velocity is sparse (only moving objects write it) and **camera motion is not in it** — the NVIDIA plugin therefore runs its own pass to produce a dense field (this is what `r.Streamline.DilateMotionVectors` toggles between). If you reuse the DLSS-SR mvec buffer you get whatever UE hands DLSS, which is the same buffer NVIDIA's own FG path uses. — HIGH_CONFIDENCE.
* **Auto-detected:** No. Must be plumbed.
* **Reliability:** high when sourced from the game's own upscaler hook (byte-identical data, correct scale/subrect, correct frame).
* **Confidence:** CONFIRMED (contract), HIGH_CONFIDENCE (sourcing strategy).

### 3.2 `mvecScale`
* **Required:** **hard mandatory.** `[FG-GUIDE] §7.0` — CONFIRMED:
  * values already in `[-1,1]` → `mvecScale = {1,1}`
  * values in pixel space → `mvecScale = {1/renderWidth, 1/renderHeight}`
  * anything else → custom factor such that the product lands in `[-1,1]`.
* **Purpose:** normalize mvecs into the `[-1,1]` clip-delta convention the network expects.
* **Struct/Tag:** `sl::Constants::mvecScale`; NGX `DLSSG.MvecScaleX/Y`.
* **D3D12-generic source:** from the intercepted upscaler call — NGX DLSS exposes `NVSDK_NGX_Parameter_MV_Scale_X/Y` (semantics differ: DLSS-SR MV_Scale is *to pixel space*, SL's mvecScale is *to [-1,1]*; a conversion is required). — LIKELY, must be validated per title.
* **Unreal-generic source:** `1/viewRect.Size` (× cvar) `[UE-FG]` — CONFIRMED.
* **Auto-detected:** partially — you can *sanity check* it on GPU (see the SL debug shader `shaders/mvec.hlsl`, which treats `any(|v| > 1) || all(v == 0)` as "invalid" and falls back to depth+`clipToPrevClip` reprojection). A reduction over the mvec buffer to find the 99th-percentile magnitude gives a strong scale-detector. — SPECULATIVE (our own technique), the shader itself is CONFIRMED.
* **Failure mode:** wrong by a factor → motion of the wrong magnitude → smearing/warping proportional to the error; wrong sign → objects move the wrong way and generated frames "snap back". — LIKELY (mechanistic + community reports).
* **Confidence:** CONFIRMED.

### 3.3 Depth
* **Required:** **mandatory.**
* **Purpose:** disocclusion reasoning; must be *"the same depth data used to generate motion vector data"*, *"suitable to use with `clipToPrevClip` transformation"* `[FG-GUIDE] §5.1`, `[GUIDE] §2.9` — CONFIRMED.
* **Struct/Tag:** `sl::kBufferTypeDepth` (=0) — **note the alias**: `[FG-GUIDE]` code samples write `sl::kBufferTypeDepth`; there is no separate FG depth tag. Related: `Constants::depthInverted`, `minRelativeLinearDepthObjectSeparation` (default 40.0, in linear-depth units where `lin = 1/depth` if inverted else `1/(1-depth)`) `sl_consts.h:243-255` — CONFIRMED. NGX: `DLSSG.Depth`, `DLSSG.DepthSubrectWidth/Height`, `DLSSG.DepthInverted`.
* **Reversed-Z:** fully supported, declared by `depthInverted = eTrue`. `[NGX-RE]` additionally *swaps* derived near/far when inverted (`FFFrameInterpolator.cpp:431-432`) — LIKELY analogous in NGX-FG.
* **near/far:** **not** needed for depth linearization accuracy in practice (see §1.1: NVIDIA's UE plugin hardcodes 0.01/75000).
* **Vulkan caveat:** for a depth-stencil image the tagged view's aspect mask must be depth-only `[GUIDE] §2.9` — CONFIRMED.
* **D3D12-generic source:** the game's upscaler hook (`NVSDK_NGX_Parameter_Depth`); or heuristically the only `D32_FLOAT`/`R32_TYPELESS` DSV of render-res size — the latter is guessy. `depthInverted` can be **auto-detected** by sampling the buffer (reversed-Z ⇒ far plane ≈ 0, near ≈ 1) — SPECULATIVE (our technique) but robust.
* **Unreal-generic source:** `SceneTextures.Depth` (UE is reversed-Z with an infinite far plane by default → `depthInverted = eTrue`, `cameraFar` effectively infinite; note `[NGX-RE]` special-cases `CameraFar == 0` as "infinite far plane") — HIGH_CONFIDENCE.
* **Reliability:** high via upscaler hook.
* **Confidence:** CONFIRMED.

### 3.4 Colour / backbuffer
* **Required:** mandatory but **not tagged** — *"Backbuffer (automatically intercepted via the Streamline swap chain)"*, *"No requirements, this is intercepted automatically via SL's SwapChain API"* `[FG-GUIDE] §5.1` — CONFIRMED.
* **Tag it only to declare a subrect**: `kBufferTypeBackbuffer` with an `Extent` and a **null resource pointer** is legal and is the documented way to run FG on a sub-rectangle; region outside the subrect is copied through unmodified `[FG-GUIDE] §5.1/§5.2` — CONFIRMED. If you pass a real pointer SL holds a reference and warns on mismatch.
* **Implication for injection:** SL *replaces* your swapchain with a proxy and the app renders off-screen; you cannot bypass this. `[FG-GUIDE] §18.0` — CONFIRMED.
* **Auto-detected:** yes, entirely.
* **Confidence:** CONFIRMED.

### 3.5 HUD-less colour — see §1.2. `kBufferTypeHUDLessColor` (=2), NGX `DLSSG.HUDLess` + `DLSSG.HUDLessSubrectWidth/Height`. Optional. UE-generic: `r.Streamline.TagSceneColorWithoutHUD` (default true).

### 3.6 UI buffers
* **Required:** optional; **prefer `kBufferTypeUIAlpha` (=69, 1 channel)** for performance; if both `UIAlpha` and `UIColorAndAlpha` are tagged, **only `UIAlpha` is used** `[FG-GUIDE] §5.1` — CONFIRMED (new wording in 2.12; `kBufferTypeUIAlpha` is a recent addition, absent from the changelog entries but present in `sl_core_types.h:205-208`).
* **Contract:** alpha `0.0` where there is no UI, non-zero where there is; must satisfy `Final.RGB = UI.RGB + (1 - UI.A) * Hudless.RGB`; **UI RGB must be alpha-premultiplied**; same extent as the backbuffer; alpha needs real precision — *"do NOT use formats like R10G10B10A2"* `[FG-GUIDE] §5.1/§11.0` — CONFIRMED.
* **Enables:** fullscreen-menu auto-off (`eEnableFullscreenMenuDetection`, needs `UIColorAndAlpha` specifically) and UI Recomposition (with Hudless).
* **D3D12-generic source:** **synthesizable** — copy the backbuffer's alpha channel immediately before `Present` (this is literally what NVIDIA's UE plugin does), *if* the title writes meaningful UI alpha. Otherwise: diff Hudless vs final colour to derive a UI mask (extra pass, works with premultiplied output if you also keep the colour) — SPECULATIVE but sound.
* **Unreal-generic source:** backbuffer-alpha extraction + `r.Streamline.ClearSceneColorAlpha` helper pass + `r.Streamline.TagUIColorAlphaThreshold`; known-broken with `UWidgetBlueprintLibrary::DrawText` (does not write alpha), fine with UMG widgets `[UE-FG]` — CONFIRMED.
* **Confidence:** CONFIRMED.

### 3.7 Bidirectional distortion field
* **Required:** optional, only when strong distortion post-effects exist. If tagged: mvec+depth must be **undistorted**, final colour **distorted**, and `Blend(Hudless, UI) == FinalColor` must still hold. Half-resolution recommended, 4 signed channels with equal bit counts (R10G10B10A2 forbidden), values in normalized `[0,1]` pixel space on the same scale as mvecs, optional `PrecisionInfo` chain extension for scale/bias `[FG-GUIDE] §5.1/§5.4`, `[GUIDE] "Resource extensions"` — CONFIRMED. `kBufferTypeBidirectionalDistortionField` (=50); NGX `DLSSG.BidirectionalDistortionField` (+ `…LowPrecision.IsLowPrecision`).
* **Verdict for our mod:** skip unless the title has barrel/lens distortion in post.

### 3.8 Camera matrices — see §1.1 and §1.4. Mandatory-by-contract: `cameraViewToClip`, `clipToCameraView`, `clipToPrevClip`, `prevClipToClip`. Optional: `clipToLensClip`. Row-major, jitter-free. SL computes **none** of them; `sl_matrix_helpers.h::recalculateCameraMatrices()` is a reference implementation for the app to call.

### 3.9 `jitterOffset` / `motionVectorsJittered`
* **Required:** `jitterOffset` is validated (so: always set it); it is *consumed* when `motionVectorsJittered = eTrue` (NGX `DLSSG.MvecJittered` + `DLSSG.JitterOffsetX/Y`) — CONFIRMED via `[NGX-RE]:363,372`.
* **Purpose:** cancel TAA jitter out of the mvecs (the FSR-side name is `MotionVectorJitterCancellation`).
* **Units:** *"pixel space jitter offset"* `sl_consts.h:201-202` — CONFIRMED.
* **D3D12-generic source:** the game's upscaler hook (`NVSDK_NGX_Parameter_Jitter_Offset_X/Y`) — CONFIRMED as available there.
* **Unreal-generic source:** `View.TemporalJitterPixels` — HIGH_CONFIDENCE.
* **Important:** whatever you do, the *matrices* must be jitter-free (§1.4.3).

### 3.10 `depthInverted`, `cameraNear/Far/FOV/AspectRatio` — see §1.1. Tolerance: near/far/FOV approximate is fine (NVIDIA's own UE defaults), `depthInverted` must be exact.

### 3.11 `cameraPos/Up/Right/Fwd`
* **Required:** validated; **functionally required by ASCD only**, which needs `[right|up|fwd]` orthonormal or it disables itself and log-spams every frame `[FG-GUIDE] §20.1` — CONFIRMED.
* **Tip:** run `recalculateCameraMatrices`'s normalization (`up = normalize(cross(fwd, right))`) to guarantee orthonormality.
* **Unreal-generic source:** `View.ViewRotation`/`ViewMatrices.GetInvViewMatrix()` rows and `View.ViewLocation`/`ViewOrigin` — HIGH_CONFIDENCE.

### 3.12 Frame timing / delta time
* **Required:** **not an input.** No `Constants` field, no NGX param, no tag. FG *owns* presentation timing via the "SL pacer" and reports back `DLSSGState::numFramesActuallyPresented` `[FG-GUIDE] §13.0/§13.1` — CONFIRMED. (`PCLMarker::eDeltaTCalculation` exists but belongs to Frame Warp / Late Warp, not FG.)
* **Consequence:** measure pacing with FrameView's `MsBetweenDisplayChange`, never `MsBetweenPresents` — CONFIRMED.

### 3.13 Exposure
* **Required:** **not an FG input.** `kBufferTypeExposure` (=13) exists for DLSS-SR; the word "exposure" does not appear in `[FG-GUIDE]`, and there is no `DLSSG.*` exposure param — CONFIRMED (absence).
* HDR handling is instead: `DLSSG.ColorBuffersHDR` (derived by `sl.dlss_g` from the swapchain format/colour space) plus display luminance metadata — LIKELY.

### 3.14 Reset / camera-cut — `Constants::reset` (Boolean), NGX `DLSSG.Reset`. Mandatory-effective; plus ASCD auto-annotation (§3.16). Also: set **all tags to null pointers** whenever content may be invalid (loading, paused, in menu, video cutscene) — *"all tags should be set to null pointers to avoid stability or IQ issues"* `[FG-GUIDE] §5.2` — CONFIRMED.

### 3.15 Optical flow
* **Required:** **no input.** FG runs optical flow itself. Evidence: FG needs a dedicated **optical-flow queue** on Vulkan (`FeatureRequirements::numOpticalFlowQueuesRequired`, driver ≥ 527.64 Win / 525.72 Linux, VK ≥ 1.1, queue family exclusive of graphics/compute/copy, queue index 0; otherwise "DLSS-G runs optical flow in an interop mode") `[FG-GUIDE] §3.1`, `[ManualHooking] §5.2.1` — CONFIRMED. On D3D12 nothing is required of the app.
* `[NGX-RE]` replaces this stage with FSR's `ffxOpticalflowContextDispatch` fed from Hudless-or-backbuffer — confirming the *colour* input is the only thing the flow stage needs.

### 3.16 ASCD (Auto Scene Change Detection) — enabled in **all** FG build variants, runs on every frame pair, all platforms; input = `cameraRight/Up/Fwd` as a 3×3; disabled entirely if not orthonormal; dev builds toggle with `Shift+F9` and can be forced-dependent via `Shift+F10`; status visible in the detailed DLSS-FG indicator text (registry `HKLM\SOFTWARE\NVIDIA Corporation\Global\NGXCore` → `DLSSG_IndicatorText` = 0/1/2) `[FG-GUIDE] §20, §19` — CONFIRMED. **Very useful for an injector**: the indicator text + ASCD hints are a production-build-safe diagnostic channel.

### 3.17 Reflex / PCL — see §1.3 and §5.6.

### 3.18 Backbuffer / swapchain requirements
* **Flip model / `GetCurrentBackBufferIndex`:** `DLSSGStatus::eFailGetCurrentBackBufferIndexNotCalled` — *"D3D integrations must use SwapChain::GetCurrentBackBufferIndex API"* `sl_dlss_g.h:137-138` — CONFIRMED. That API is `IDXGISwapChain3`-only and only meaningful for flip-model swapchains, and `eIDXGISwapChain_GetCurrentBackBufferIndex` is a **mandatory** hook `[ManualHooking] §2.0` → **flip-model is effectively required, and the app must actually call `GetCurrentBackBufferIndex` each frame** — HIGH_CONFIDENCE. An injector into a game that indexes buffers by its own counter instead will trip this status bit.
* **Buffer count:** `DLSSGOptions::numBackBuffers` is *optional* and only feeds the VRAM estimate — no minimum is documented — CONFIRMED (absence). SL keeps its own proxy buffers (`getProxyBufferCount()` in `commonInterface.h`).
* **HDR:** use **UINT10/RGB10 + HDR10/BT.2100**; **FP16 + scRGB is NOT supported** ("too expensive in compute and bandwidth"); violation ⇒ `eFailHDRFormatNotSupported` `[FG-GUIDE] §11.0` — CONFIRMED.
* **Resolution floor:** `DLSSGState::minWidthOrHeight`; violation ⇒ `eFailResolutionTooLow` — CONFIRMED.
* **VSync:** supported since SL 2.11 on **D3D12 only**, `SyncInterval` 0 or 1 (>1 clamped to 1 with a warning); check `DLSSGState::bIsVsyncSupportAvailable` before exposing a toggle; NVCPL overrides the app; requires **IFLIP** (Independent Flip) or expect high latency; unsupported with `DLSSGMode::eDynamic`, on GFN, and on Vulkan `[FG-GUIDE] §22` — CONFIRMED.
* **Windowed/fullscreen/resize:** turn FG **off** (`DLSSGMode::eOff`) before any window/resolution/fullscreen transition or you risk deadlocks; when off, FG presents on the caller's thread `[FG-GUIDE] §12.0` — CONFIRMED. Also re-create the swapchain on every on↔off transition to avoid the off-screen-copy overhead `[FG-GUIDE] §18.0` — CONFIRMED.
* **OS:** Win10 20H1 (build 19041)+ **and Hardware-accelerated GPU Scheduling ON** — FG is otherwise unavailable (`FeatureRequirementFlags::eHardwareSchedulingRequired`, `Result::eErrorOSDisabledHWS`) `[FG-GUIDE] §1.0` — CONFIRMED.

### 3.19 Command queue
* FG creates **an extra graphics command queue** to present asynchronously `[FG-GUIDE] §18.0` — CONFIRMED, and `eID3D12Device_CreateCommandQueue` is a **mandatory** hook `[ManualHooking] §2.0` — CONFIRMED. Vulkan: extra graphics/compute/optical-flow queues via `FeatureRequirements`.
* **Present-queue parallelism:** `DLSSGQueueParallelismMode::eBlockPresentingClientQueue` (default; D3D12 always behaves this way) vs `eBlockNoClientQueues` (**Vulkan only**), which requires you to wait on `DLSSGState::inputsProcessingCompletionFence` / `lastPresentInputsProcessingCompletionFenceValue` before touching tagged inputs `sl_dlss_g.h:55-66,170-177`, `[FG-GUIDE] §15.1` — CONFIRMED.

### 3.20 ViewportHandle / multi-viewport
* Multiple viewports **are** supported; tags are per-viewport (one `slSetTagForFrame` per viewport); all viewports must write to the **same backbuffer**; **multiple swapchains are not supported** `[FG-GUIDE] §5.3` — CONFIRMED. `FeatureRequirements::maxNumViewports` reports the cap. Checklist demands *"Buffers to be tagged with unique id 0"* `[FG-GUIDE] §0.0` — CONFIRMED; and `sl.common` falls back to viewport 0 when an id has no data. **Use viewport 0 and nothing else** (matches UE's `r.Streamline.ViewIdOverride` default).
* Attach FG to exactly one swapchain by toggling `slSetFeatureLoaded(kFeatureDLSS_G, false/true)` around `CreateSwapChain` calls — *unless* manual hooking is used, in which case attachment is explicit `[FG-GUIDE] §4.0` — CONFIRMED.

### 3.21 Dynamic resolution
* Set `DLSSGFlags::eDynamicResolutionEnabled` **only while** dynamic res is active, plus `dynamicResWidth/Height` = a *fixed* mid-range internal resolution that must **not** change per frame (changing it can glitch the frame rate); if 0, FG defaults to half the colour target. Colour target (or its subrect) must stay a fixed size; mvec/depth extents may vary per frame. Per-resource `Extent`s become mandatory. Dev-only JSON overrides `forceDynamicRes` / `forceDynamicResScaling` `[FG-GUIDE] §10.0` — CONFIRMED.

---

## 4. Failure modes ↔ symptoms

| Wrong input | Symptom | Confidence / source |
|---|---|---|
| Any `DLSSGStatus != eOk` | **Pink overlay** over the final image; on-screen warning in NDA/dev builds; error in the log | CONFIRMED `[FG-GUIDE] §14.3` |
| Reflex missing/not active | `eFailReflexNotDetectedAtRuntime` → pink overlay | CONFIRMED `sl_dlss_g.h:131` |
| Constants missing / never set for viewport | `eFailCommonConstantsInvalid` → pink overlay | CONFIRMED `sl_dlss_g.h:135` |
| `ePresentStart` frame id ≠ constants frame id | `SL_LOG_ERROR_ONCE("Unable to find 'common' constants for frame N … using last set for frame M")`; FG silently interpolates with **stale camera data** → judder, wrong-direction warping | CONFIRMED (`commonInterface.h:622`, `[FG-GUIDE] §8.0`) |
| Missing tag at present time | `SL_LOG_ERROR("Tag of buffer %s not set for frame %d, viewport %d")` (`resourceTaggingForFrame.cpp:306`) | CONFIRMED |
| Tag without resource state (non-D3D11) | `eErrorMissingResourceState` | CONFIRMED (`commonEntry.cpp:142`) |
| Volatile tag without cmd list | `eErrorMissingInputParameter` ("Valid command buffer is required when tagging resources") | CONFIRMED |
| Wrong `mvecScale` magnitude | proportional over/under-shoot: smearing, warping, "rubber-banding" of moving objects | LIKELY (mechanistic) |
| Wrong `mvecScale` sign / handedness | objects/geometry move opposite to reality on generated frames; strong shear on pans | LIKELY |
| Wrong `depthInverted` | disocclusion logic inverted → halos and hard tearing at object silhouettes | LIKELY |
| Jitter left in matrices | 1-px shimmer / edge crawl on generated frames, worst at low fps | LIKELY (contract is CONFIRMED) |
| Non-orthonormal camera basis | **ASCD disabled entirely** + per-frame log spam; scene cuts no longer auto-handled → a full bad interpolated frame on every cut | CONFIRMED `[FG-GUIDE] §20.1` |
| Scene change without `reset` and ASCD off | dev builds: goldenrod-yellow screen tint + on-screen hint; ship builds: one badly warped frame per cut | CONFIRMED `[FG-GUIDE] §20.3` |
| Constants set twice per frame with different values | `eErrorDuplicatedConstants`; guide: *"Do NOT set common constants multiple times per single frame — this causes ambiguity which can result in IQ issues"* | CONFIRMED (`commonEntry.cpp:529`, `[FG-GUIDE] §17`) |
| No Hudless / no UI buffer | HUD distortion/ghosting during interpolation; no UI recomposition; no menu auto-detect | CONFIRMED (quality claim) |
| Untonemapped "Hudless" | worse than none (`[NGX-RE]` force-nulls it for Dying Light 2) | CONFIRMED (in `[NGX-RE]`) |
| FP16/scRGB HDR swapchain | `eFailHDRFormatNotSupported` | CONFIRMED |
| Low-precision UI alpha (e.g. R10G10B10A2) | UI alpha quantization artifacts | CONFIRMED (explicit prohibition) |
| Missing sim markers | latency/pacing degradation, Reflex Verification HUD zeros, PCL = 0; *no* interpolation-correctness break found | HIGH_CONFIDENCE |
| No swapchain re-create on on↔off | needless off-screen copy + cross-queue sync overhead when FG is off | CONFIRMED `[FG-GUIDE] §18.0` |
| Window/resolution change with FG on | deadlock / instability | CONFIRMED `[FG-GUIDE] §12.0` |
| HWS off / Win < 20H1 | FG unavailable, SL logs an error | CONFIRMED `[FG-GUIDE] §1.0` |
| Interpolated frame arrives too late | *"the interpolated frame can be dropped if presents go out of sync"*; CPU-bound titles can even exceed 2× scaling | CONFIRMED `[FG-GUIDE] §13.0` |
| VSync + high multiplier on low-Hz display | latency growth (60 Hz: unsafe > 4×; 75 Hz: > 5×; max multiplier 6×) | CONFIRMED `[FG-GUIDE] §22.7` |

---

## 5. What Streamline demands structurally

### 5.1 `slInit` / `Preferences`
* `slInit` **before any DXGI/D3D/VK call** (`[FG-GUIDE] §2.0`); for manual hooking, before any hookable call could fire, and the D3D device may then be created before or after `slInit` (Vulkan device must come after) `[ManualHooking] §3.0` — CONFIRMED.
* `featuresToLoad` must include `kFeatureDLSS_G` **and `kFeatureReflex`** (`sl.pcl` and `sl.common` load implicitly).
* `applicationId` (NVIDIA-issued) **or** `engine`+`engineVersion` is required — *"Provide either correct application ID or engine type (Unity, UE etc.)"* `[FG-GUIDE] §17` — CONFIRMED. `EngineType::eUnity` additionally unlocks the `eRenderSubmitEnd`-as-present-marker path.
* `PreferenceFlags` of interest (`sl_core_types.h:509-541`) — CONFIRMED: `eDisableCLStateTracking` (**on by default** → *you* restore CL state), `eUseManualHooking`, `eUseDXGIFactoryProxy` (*"can help with 3rd party overlays which are NOT integrated with the host application but rather operate via injection"* — **read: this flag is the injector-friendly mode**), `eUseFrameBasedResourceTagging` (**required** for `slSetTagForFrame`), `eAllowOTA`/`eLoadDownloadedPlugins`, `eBypassOSVersionCheck`, `eDisableDebugText`.
* `renderAPI` should be set (matters for `slGetFeatureRequirements` on Vulkan).
* Production builds should verify `sl.interposer.dll`'s NVIDIA signature (`sl::security::verifyEmbeddedSignature`) `[GUIDE] §2.1.1` — CONFIRMED.

### 5.2 Interposer vs manual hooking
* **Interposer (default):** SL v-table-patches DXGI/D3D and FG auto-attaches to every swapchain created. Simplest for injection.
* **Manual hooking (`eUseManualHooking`)**: you must route **all** of the mandatory hooks yourself: `IDXGIFactory::CreateSwapChain{,ForHwnd,ForCoreWindow}`, `IDXGISwapChain::{Present, Present1, GetBuffer, ResizeBuffers, ResizeBuffers1, GetCurrentBackBufferIndex, SetFullscreenState}`, `ID3D12Device::CreateCommandQueue` (`sl_hooks.h`) — CONFIRMED. Use `slUpgradeInterface` on the native factory/device to get proxies, `slGetNativeInterface` to get natives back for everything *not* hooked (*"use native interfaces EVERYWHERE except for the APIs which are hooked by SL"*). **New in 2.10/2.12 and critical:** *"When `PreferenceFlag::eUseManualHooking` is set, you must ensure the common plugin's `presentCommon()` function is called every frame. Failing to invoke `presentCommon()` will lead to incorrect behavior and memory growth (especially across swapchain resizes)"*, and the recommended way is `slUpgradeInterface` on the swapchain right after creation `[ManualHooking] §2.0` — CONFIRMED. Manual hooking also loses automatic resource-state/creation tracking → tags must carry correct native states, and you must restore CL state yourself (`restorePipeline` reference impl in `[ManualHooking] §7.0`).
* `slSetD3DDevice(nativeDevice)` right after device creation — CONFIRMED (all guides).

### 5.3 Frame-token discipline
* `slGetNewFrameToken(token, optionalIndex)` once per frame at simulation start; **not thread-safe**; pass the same token to `slSetConstants`, `slSetTagForFrame`, `slPCLSetMarker`, `slReflexSleep`. You may supply your own index to bypass SL's internal counter. Previous/next tokens are obtainable by passing `*current ± 1` `[GUIDE] §2.10/§2.9.1` — CONFIRMED. `MAX_FRAMES_IN_FLIGHT = 6` (`sl_consts.h:95`); the constants ring buffer holds **3** frames.
* The token used for `ePresentStart` **must** be the token whose constants/tags describe the frame being presented (§1.3).

### 5.4 Tag lifecycle
* `slSetTagForFrame(frame, viewport, tags, n, cmdList)` (new) vs deprecated `slSetTag`; they **cannot be mixed**, and the new one needs `eUseFrameBasedResourceTagging` — CONFIRMED.
* Lifecycles: `eValidUntilPresent` (**start here for all FG inputs**), `eValidUntilEvaluate`, `eOnlyValidNow` (SL makes a **copy** → VRAM cost, only if some loaded feature needs the tag later; FG needs depth+mvec at present, so volatile depth/mvec *always* costs a copy). Guidance: tag everything `eValidUntilPresent` first, and only downgrade the specific buffers that turn out to be stale at present time `[FG-GUIDE] §5.2` — CONFIRMED.
* SL holds a reference to every `eValidUntilPresent` resource **until you set a null tag** (not true on Vulkan) → set null tags before destroying resources, and whenever content may be invalid.
* Resource **state** must be the state valid *when SL uses it* (i.e. at `Present` for FG) for immutable tags, and the state on the provided cmd list for volatile ones; D3D11 → always state `0`. Tag the same resource twice with different states if it is used both at evaluate and at present. SL transitions tagged resources itself; the host must not.
* The GPU work producing a tagged resource must already be submitted to that cmd list or an earlier-executing one — CONFIRMED.
* Extras: `Extent` member (subresource/dynamic-res), `PrecisionInfo` chain extension (`next`) for low-precision buffers.

### 5.5 `slDLSSGSetOptions` frequency
* **Not per-frame-required**, but *"takes effect in the next `Present()` call that executes after it"*, and if called off the presenting thread SL cannot guarantee which `Present` picks it up → **call it on the presenting thread or synchronize yourself** `[FG-GUIDE] §6.0` — CONFIRMED.
* Tagging + loading the plugin does **not** enable FG: `slDLSSGSetOptions` with `mode != eOff` is mandatory `[FG-GUIDE] §6.1` — CONFIRMED.
* `flags` may legitimately change per frame (e.g. `eEnableFullscreenMenuDetection` per scene). **Never** set `eRequestVRAMEstimate` on a per-frame query — it's expensive (stated three times in the guide).
* `eRetainResourcesWhenOff` is *strongly recommended* to avoid re-allocation stutter; pair long-term off states with `slFreeResources()` and short-term ones (pause menu) without it.
* `slDLSSGGetState` gives `status`, `minWidthOrHeight`, `numFramesActuallyPresented`, `numFramesToGenerateMax`, `bIsDynamicMFGSupported`, `bIsVsyncSupportAvailable`, `estimatedVRAMUsageInBytes`, and the input-processing fence. Both `slDLSSGSetOptions` and `slDLSSGGetState` are **not thread-safe** — CONFIRMED.
* FG must be switched **off** when paused / loading / in menus / not rendering game frames, and around any window manipulation — CONFIRMED.

### 5.6 Reflex/PCL as a hard dependency
* *"**It is required** for sl.reflex to be integrated in the host application. Please note that **any existing regular Reflex SDK integration (not using Streamline) cannot be used by DLSS-G**"* `[FG-GUIDE] §8.0` — CONFIRMED. So a game that already ships NVAPI-Reflex does **not** satisfy FG; you must drive `sl.reflex`.
* `sl.pcl` is a separate feature (`kFeaturePCL`, supported on **all** GPUs/drivers) and must be integrated too `[Reflex] §6.0` — CONFIRMED. `slReflexSetMarker` is the deprecated alias for `slPCLSetMarker`; `sl.reflex` internally forwards markers to `sl.pcl` (`reflexEntry.cpp:367-375`).
* `slReflexSetOptions` at least once even with `ReflexMode::eOff`; `slReflexSleep` **every frame regardless of mode**; markers **always**, regardless of mode/vendor — CONFIRMED.
* `ReflexOptions::frameLimitUs` is an independently usable driver-aware FPS cap (works even with `mode == eOff`) — CONFIRMED; relevant if the mod wants its own FG frame limiter.

---

## 6. Version deltas: DLSS-G 3.x vs 3.7 vs DLSS 4 MFG

The **input contract is remarkably stable**; every change since 2.2.0 is additive (`[CHANGELOG]`) — CONFIRMED:

| SL | DLSS-G era | Input-contract change |
|---|---|---|
| 2.2.0 | 3.1.x | ASCD added (consumes the already-existing camera basis; **no new input**) |
| 2.2.1 | 3.5/3.7 | `kBufferTypeBidirectionalDistortionField` (+ `PrecisionInfo`), `Constants::minRelativeLinearDepthObjectSeparation`, Dynamic Frame Generation |
| 2.3.0 | 3.7 | `sl.pcl` split out of `sl.reflex` (**API change**: `slReflexSetMarker` → `slPCLSetMarker`, `sl::ReflexMarker` → `sl::PCLMarker` enum class, `eInputSample` removed); sub-backbuffer `Extent`s for FG; `eRetainResourcesWhenOff` |
| 2.4.0 | 3.7 | multi-viewport FG; fullscreen-menu detection |
| 2.7.2 | **DLSS 4 MFG** | `DLSSGOptions::numFramesToGenerate` (1..`DLSSGState::numFramesToGenerateMax`) + queue-parallelism + input-processing fence. **No new buffers, no new constants.** |
| 2.7.30 | 4.x | `slSetTagForFrame` + `eUseFrameBasedResourceTagging` (tagging API change) |
| 2.8.0 | 4.x | `numFramesToGenerate == 0` no longer accepted |
| 2.11.0 | 4.5 | `DLSSGMode::eDynamic` + `dynamicTargetFrameRate`; `enableUserInterfaceRecomposition`; app-controlled VSync |
| 2.12.0 | 4.5+ | `kBufferTypeUIAlpha` preferred over `UIColorAndAlpha`; `DLSSGState::bIsDynamicMFGSupported`; docs for IFLIP |

Answer: **no, MFG does not change the input contract.** Same tags, same constants, same Reflex requirement; you additionally (a) query `numFramesToGenerateMax` before setting `numFramesToGenerate`, (b) for `eDynamic` check `bIsDynamicMFGSupported` (needs driver ≥ 595.41, D3D12 only) and set `dynamicTargetFrameRate` (0 = auto-detect refresh), (c) accept that `numFramesToGenerate` is ignored in `eDynamic`, and (d) note VSync is unsupported in `eDynamic`. Max multiplier is **6×** (5 generated + 1 real). `[FG-GUIDE] §6.2/§6.3/§14.1/§14.2/§22.5/§22.7` — CONFIRMED.

---

## 7. The direct NGX path (no Streamline)

`sl.dlss_g` is itself a client of NGX feature `NVSDK_NGX_Feature_FrameGeneration = 11` (`sl-sdk/external/ngx-sdk/include/nvsdk_ngx_defs.h:210` — CONFIRMED; the public NGX SDK ships the enum but **no** DLSSG parameter names or helpers). The parameter contract below is reverse-engineered by `dlssg-to-fsr3`, which impersonates `nvngx_dlssg.dll` and therefore observes exactly what `sl.dlss_g` writes — `[NGX-RE]`, LIKELY-to-HIGH_CONFIDENCE as a description of the real interface:

* **Entry points:** `NVSDK_NGX_D3D12_Init(_Ext)`, `…_PopulateParameters_Impl` / `_PopulateDeviceParameters_Impl` (capability advertisement), `…_GetFeatureRequirements`, `…_GetScratchBufferSize`, `…_CreateFeature(cmdList, ?, params, &handle)`, `…_EvaluateFeature(cmdList, handle, params)`, `…_ReleaseFeature`, `…_Shutdown(1)`. Vulkan/D3D11/CUDA variants exist.
* **Creation-time params:** `Width`, `Height` (swapchain size). Callee advertises `DLSSG.MultiFrameCountMax`, `DLSSG.GetCurrentSettingsCallback`, `DLSSG.EstimateVRAMCallback`, `DLSSG.ReflexWarp.Available`; caller/callee negotiate `DLSSG.MustCallEval`, `DLSSG.IsRecording`, `DLSSG.FlushRequired`, `DLSSG.BurstCaptureRunning`, `DLSSG.CmdQueue`, `DLSSG.CmdAlloc`.
* **Per-evaluate resources:** `DLSSG.Backbuffer`, `DLSSG.Depth`, `DLSSG.MVecs`, `DLSSG.HUDLess`, `DLSSG.BidirectionalDistortionField` (+ `…LowPrecision.IsLowPrecision`), outputs `DLSSG.OutputReal`, `DLSSG.OutputInterpolated`.
* **Per-evaluate scalars:** `DLSSG.EnableInterp`, `DLSSG.Reset`, `DLSSG.ColorBuffersHDR`, `DLSSG.DepthInverted`, `DLSSG.OrthoProjection`, `DLSSG.MvecDilated`, `DLSSG.MvecJittered`, `DLSSG.MvecScaleX/Y`, `DLSSG.JitterOffsetX/Y`, `DLSSG.CameraViewToClip` (void* to a 4×4), `DLSSG.CameraNear`, `DLSSG.CameraFar`, `DLSSG.CameraFOV`, `DLSSG.{Depth,MVecs,HUDLess}Subrect{Width,Height}`, `DLSSG.MultiFrameCount`, `DLSSG.MultiFrameIndex`.
* **Notable absences** (strong negative evidence about what FG does *not* need): no UI-colour/alpha param, no `prevClipToClip`/`clipToPrevClip`, no `cameraPos/Up/Right/Fwd`, no `cameraMotionIncluded`, no exposure, no delta-time, no aspect ratio. Interpretation: `sl.dlss_g` consumes those SL-level values itself (UI compositing, ASCD, and — per the "Dynamic Objects" debug view — camera-motion separation happen in the SL plugin / a different NGX surface) and hands NGX-FG a reduced set. UNKNOWN which side does what exactly, since `sl.dlss_g` is closed.
* **Practical implications for a generic injector:** (a) resolution is discovered from the **depth** subrect (`[NGX-RE]` comment: *"NGX doesn't provide a direct method to query current gbuffer dimensions so we'll grab them from the depth buffer instead"*); (b) `CameraViewToClip` is the preferred source for near/far/FOV, and identity/zero matrices *do* occur in the wild (RTX Remix titles) so guard against them; (c) titles disagree on FOV units; (d) MFG > 1 is a separate code path.

---

## 8. Feasibility per input for a generic (non-engine-aware) D3D12 injector

| Input | Derivable from D3D12 state alone? | Best generic acquisition | Reliability |
|---|---|---|---|
| Backbuffer | **Yes** (SL does it) | swapchain interception | very high |
| Depth | No | game's upscaler hook (NGX/FSR/XeSS `Depth` param); else DSV heuristics | high / low |
| Motion vectors | No | game's upscaler hook (`MotionVectors` + `MV_Scale` + subrect) | high / none |
| `mvecScale` | No | upscaler hook + GPU magnitude reduction as a cross-check | high |
| `depthInverted` | **Yes, empirically** | sample the depth buffer (reversed-Z ⇒ far ≈ 0) | high (SPECULATIVE technique) |
| `jitterOffset`, `motionVectorsJittered` | No | upscaler hook (`Jitter_Offset_X/Y`) | high |
| `reset` | Partially | upscaler hook `Reset`; plus ASCD as a net | high |
| `cameraViewToClip` | No | engine hook; or **reconstruct from the upscaler's own params** is not possible → needs engine data | medium |
| `clipToPrevClip` / `prevClipToClip` | No | reconstruct via `sl_matrix_helpers` from two frames of camera data (§1.4) | medium-high with the §1.4 mitigations |
| `cameraPos/Up/Right/Fwd` | No | engine hook; must be orthonormal for ASCD | medium |
| `cameraNear/Far/FOV/aspect` | Approximate is fine | derive from `cameraViewToClip`, or hardcode like NVIDIA's UE plugin | high |
| Hudless | No | snapshot post-processed scene colour before the UI pass (engine hook), else omit | medium |
| UI alpha | **Partially yes** | copy backbuffer alpha before Present (works iff UI writes alpha) | medium |
| Reflex markers | **Yes for present markers** (you own the Present hook); sim markers need a game-loop anchor | Present hook + a per-frame anchor (e.g. the upscaler-evaluate call, or `EngineType::eUnity`-style `eRenderSubmitEnd` substitution) | high / medium |
| Command queue, GetCurrentBackBufferIndex | **Yes** via hooks; but the *game* must actually call `GetCurrentBackBufferIndex` | interposer | high |
| HDR/format/resolution | **Yes** | `IDXGISwapChain::GetDesc1` + `IDXGIOutput6::GetDesc1` | very high |
| Dynamic res | **Yes, observable** | watch the upscaler's per-frame subrects | high |

**Conclusion:** exactly two things are un-derivable without engine knowledge — the **camera matrices** and the **Hudless** buffer. Everything else is either owned by the injector (swapchain/queue/markers/formats), obtainable from the game's own upscaler call (depth, mvec, scale, jitter, subrect, reset), or empirically detectable. Our mod's architecture (NGX-hook for buffers + `FSceneView`-hook for matrices + `sl_matrix_helpers` for `clipToPrevClip`) is therefore aligned with the minimum-necessary set — the generalization risk sits squarely in (1) obtaining camera matrices per engine, (2) frame-index/token correspondence at `ePresentStart`, and (3) Hudless/UI availability.

---

## 9. Diagnostics worth wiring up

* `Preferences::logMessageCallback` + `pathToLogsAndData` — the constants validator and tag errors only surface here. CONFIRMED.
* `slDLSSGGetState().status` every frame (without `eRequestVRAMEstimate`) → disable FG and log on non-`eOk`. CONFIRMED.
* **DLSS-FG indicator text** works in **production** builds: `HKLM\SOFTWARE\NVIDIA Corporation\Global\NGXCore` → `DLSSG_IndicatorText` = 2 (detailed) shows FG state, ASCD status (`Enabled` / `Disabled` / `Disabled (Invalid Input Data)`) and VSync decision. CONFIRMED `[FG-GUIDE] §19, §20.2, §22.8`.
* Development `sl.dlss_g.dll` hotkeys: `Shift+Ctrl+Insert` debug view, `Shift+Ctrl+Home` stats, `VK_OEM_2` FG toggle, `VK_END` sync experiment, `Ctrl+Alt+O` write stats, `Shift+F9/F10` ASCD toggles. CONFIRMED `[FG-GUIDE] §9.0, §20.2`.
* `sl.imgui` buffer visualizer (**FG is the only plugin that supports it**): "Alignment" view (Sobel over depth/mvec/colour — should be mostly blue with yellow/green edges on moving objects and red edges elsewhere) and "Dynamic Objects" view (only genuinely dynamic pixels red; **camera-induced motion must be black** — this is the single best validator of `clipToPrevClip` and `mvecScale` correctness). CONFIRMED `[IMGUI]`.
* JSON plugin configs (`sl.dlss_g.json`, `sl.interposer.json`) for dev-only overrides incl. `forceDynamicRes`, hotkey remapping, log level.
* NVIDIA FrameView ≥ 16.1 with `MsBetweenDisplayChange` (and `PresentMode` for IFLIP verification).

---

## 10. Open items / UNKNOWN

1. `docs/DLSS-FG Programming Guide.pdf` (31 MB, NGX-level guide, incl. troubleshooting + in-game debug visualization tests) was **not readable here** (no poppler). It is the most likely place to find NVIDIA's own statement of artifact↔input mappings. **Recommend re-reading with poppler installed.**
2. Whether `sl.dlss_g` reads `prevClipToClip`, `clipToCameraView`, `cameraAspectRatio`, `motionVectors3D` at all — UNKNOWN (closed plugin; no corresponding NGX params).
3. Whether `sl.dlss_g` reconstructs camera motion when `cameraMotionIncluded == eFalse` (as `sl.dlss` does) — **no evidence that it does**; assume not.
4. Exact minimum swapchain buffer count and whether non-flip-model is hard-rejected — inferred, not documented.
5. Doc bug to be aware of: `[FG-GUIDE] §17` and `[GUIDE] §2.11.1` reference `sl::Constants::renderingGameFrames`, which does not exist in 2.12.0's `sl_consts.h`.
