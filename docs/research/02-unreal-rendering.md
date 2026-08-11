# Research 02 — Unreal Engine Rendering Architecture: Stable Hook / Integration Points for a Generic DLSS-FG Injection Layer

Author: Research Agent 2
Date: 2026-08-11
Scope: UE4 + UE5 rendering architecture, evaluated specifically for the question "can a game-specific dxgi-proxy DLSS-FG mod be generalised into a UE integration layer?"

Confidence tags used on every substantive claim:
- **CONFIRMED** — read in engine/plugin source or first-party vendor docs, quoted below
- **HIGH_CONFIDENCE** — first-party doc/source strongly implies it, or multiple independent primary sources agree
- **LIKELY** — consistent inference from primary sources, not directly stated
- **SPECULATIVE** — my own reasoning / design proposal, unverified
- **UNKNOWN** — could not verify; explicitly flagged

Source-class distinction: I mark `[SOURCE]` for things read in engine/plugin source code, `[VENDOR-DOC]` for NVIDIA/AMD/Epic documentation, `[FORUM]` for forum/issue-tracker claims, `[3P-MOD]` for third-party mod projects (OptiScaler, dlssg-to-fsr3, UEVR) which are strong empirical evidence but not authoritative on engine internals.

> **Important context caveat:** Epic's `github.com/EpicGames/UnrealEngine` is access-gated, so I could not read UE 5.4 source directly. Engine-source quotes below come from a **public UE 4.22 mirror** (`folgerwang/UnrealEngine`) and from **public copies of the NVIDIA DLSS UE plugin** (which vendors UE-facing code and is version-tracked). Where a claim depends on UE5-specific behaviour and I only had UE4 source, I downgrade it to LIKELY and say so.

---

## 0. Executive answer to the coordinator's priority question

**Q1: How uniform is the NGX call across UE games/versions?**

**Very uniform — this is the single strongest generalisation surface in the whole stack.** Every UE game with "native DLSS" ships the *same* NVIDIA-authored plugin (`Plugins/DLSS`, modules `DLSS`, `DLSSBlueprint`, `DLSSUtility`, `NGXRHI`, `NGXD3D12RHI`, `NGXD3D11RHI`, `NGXVulkanRHI`), and the D3D12 evaluate call is a single code path in `NGXD3D12RHI.cpp`. **CONFIRMED** `[SOURCE]`. Concretely and invariantly across UE DLSS titles:

| Property | Value | Confidence |
|---|---|---|
| Eval entry point | `NGX_D3D12_EVALUATE_DLSS_EXT(...)` → `NVSDK_NGX_D3D12_EvaluateFeature_C` | CONFIRMED |
| `InMVScaleX/Y` | hardcoded **1.0, 1.0** | CONFIRMED |
| Motion-vector units | **pixels** of the MV texture's own viewport, y-flipped and negated | CONFIRMED (shader read) |
| MV texture | **plugin-generated, dense** (`RWTexture2D<float2>`), *not* the raw UE velocity GBuffer | CONFIRMED |
| MV resolution | **output/target res** when `r.NGX.DLSS.DilateMotionVectors=1` (default), input res when 0 | CONFIRMED |
| `NVSDK_NGX_DLSS_Feature_Flags_MVLowRes` | set iff `!bHighResolutionMotionVectors` | CONFIRMED |
| `NVSDK_NGX_DLSS_Feature_Flags_DepthInverted` | set from `ERHIZBuffer::IsInverted` → effectively **always set on D3D** | CONFIRMED |
| `NVSDK_NGX_DLSS_Feature_Flags_IsHDR` | **always** set | CONFIRMED |
| `InJitterOffsetX/Y` | `View.TemporalJitterPixels` verbatim | CONFIRMED |
| `InMVSubrectBase` | hardcoded `(0,0)` | CONFIRMED |
| Camera matrices | **none — the DLSS-SR NGX ABI has no matrix parameters at all** | CONFIRMED |

So: depth, dense MVs, jitter, MV scale, subrects, reset, and exposure/pre-exposure are *all* reliably harvestable from one hook, with identical semantics across titles. **HIGH_CONFIDENCE** that this holds for UE 4.26 → UE 5.6.

**Q2: Is there a more stable generic path to the camera matrices than a pattern-scanned `FSceneView` mid-hook with fixed offsets?**

Yes — three, ranked by robustness. Details in §9.

1. **Numerically recover `clipToPrevClip` from the data you already have** (dense MV + depth + jitter). Fully engine-version-independent; no scanning at all. **SPECULATIVE** but mathematically well-posed, and it is *exactly* the inverse of what NVIDIA's own `VelocityCombine.usf` computes forward. This is my top recommendation.
2. **UEVR-style string-anchored discovery instead of byte-pattern + fixed offsets.** praydog's UEVR locates the `FSceneView` constructor across **UE 4.8–5.4** by finding a function that references *both* `"r.TranslucentSortPolicy"` and `"vr.InstancedStereo"` — string literals survive recompiles and minor version bumps far better than code bytes. **CONFIRMED** `[SOURCE/VENDOR-ADJACENT]` (praydog's own writeup + `FFakeStereoRenderingHook.cpp`).
3. **Read the View uniform buffer contents rather than the CPU-side struct.** `ClipToPrevClip` is a member of `FViewUniformShaderParameters` (`VIEW_UNIFORM_BUFFER_MEMBER_TABLE` in `Engine/Public/SceneView.h`), typed `FMatrix44f`. **CONFIRMED** it exists and is GPU-visible; the DLSS plugin's own `VelocityCombine` pass consumes `View.ClipToPrevClip`. **LIKELY** discoverable by content-signature scanning of constant-buffer uploads. Riskier than (1), less code than (2).

---

## 1. Threading, `FRHICommandList`, swapchain & Present

### 1.1 Thread model

- UE runs **Game thread → Render thread → (optional) RHI thread**. Render-thread work is enqueued with `ENQUEUE_RENDER_COMMAND`; RHI commands are recorded into `FRHICommandList` and either executed inline ("bypass") or handed to the RHI thread. **HIGH_CONFIDENCE** `[SOURCE]` (standard UE architecture, visible throughout `RHICommandList.h`); `r.RHICmdBypass=1` forces immediate execution on the render thread. **HIGH_CONFIDENCE** `[FORUM/SOURCE]`.
- Practical consequence for an injected DLL: **the thread that issues D3D12 calls is not the game thread and is not guaranteed to be a single fixed thread across builds** (bypass on/off, RHI thread on/off, parallel translate in UE5). Any injected code that touches per-frame state must be thread-safe or bound to the *call* (e.g. bound to the `NVSDK_NGX_D3D12_EvaluateFeature` invocation itself, which runs on whichever thread is translating that command list). **LIKELY**.
- UE5 added parallel command-list translation, so multiple threads can be recording D3D12 command lists concurrently. **LIKELY** (UE5 release notes mention parallel RHI translate; I did not read the source).

### 1.2 Where the swapchain lives

- D3D12: `FD3D12Viewport` owns the swapchain; created in `FD3D12Viewport` init, Windows-specific parts in `Windows/WindowsD3D12Viewport.cpp`. `FD3D12Viewport::PresentChecked` lives in `D3D12Viewport.cpp`, `FD3D12Viewport::PresentInternal` in `WindowsD3D12Viewport.cpp`. **CONFIRMED** — the split is visible in UE's own auto-generated API docs and crash stacks (`https://docs.unrealengine.com/5.1/en-US/API/Runtime/D3D12RHI/FD3D12Viewport/Present/`, `https://issues.unrealengine.com/issue/UE-88907`) and in the 4.22 mirror `[SOURCE]`.
- Flow (read in the 4.22 mirror, `[SOURCE]`):
  - `FD3D12DynamicRHI::RHIEndDrawingViewport` → `FD3D12Viewport::Present(bLockToVsync)`
  - `Present()` transitions each GPU's back buffer to `D3D12_RESOURCE_STATE_PRESENT`, flushes command lists/barriers, derives `SyncInterval` from `bLockToVsync` via `RHIGetSyncInterval()`, does mGPU frame pacing, then advances the back-buffer index.
  - `PresentChecked(SyncInterval)`: if a `CustomPresent` is installed it calls `CustomPresent->Present(SyncInterval)`, else `PresentInternal(SyncInterval)`, then `CustomPresent->PostPresent()`; afterwards it inspects the HRESULT for `DXGI_ERROR_DEVICE_REMOVED / DEVICE_RESET / DRIVER_INTERNAL_ERROR`. **CONFIRMED**.
  - `FD3D12Viewport::Resize` asserts `IsInGameThread()`, calls `FlushRenderingCommands()`, releases back-buffer refs, `SwapChain1->ResizeTarget(...)` for fullscreen mode changes, `ConditionalResetSwapChain(true)`, then `ResizeInternal()`. **CONFIRMED**.
- Interesting engine-provided hook: **`FRHICustomPresent`** is a first-class, engine-sanctioned Present interception point (`CustomPresent->Present/PostPresent`). **CONFIRMED**. But it can only be installed from *inside* the process via engine API — useless to a proxy DLL without symbols. **HIGH_CONFIDENCE**.
- `IDXGISwapChain` interface level: UE holds a `SwapChain1` (`IDXGISwapChain1`) and upgrades to `IDXGISwapChain2/3/4` where available (waitable object, `SetMaximumFrameLatency`, HDR colour space via `IDXGISwapChain3::SetColorSpace1`). **LIKELY** for 4.22; **HIGH_CONFIDENCE** for UE5 (HDR output requires `IDXGISwapChain3`+). I did not read UE 5.4 source for exact interface versions — **UNKNOWN** for 5.4 specifics.
- Buffer count / swap effect / tearing flag defaults in UE 5.4: **UNKNOWN** from primary source in this pass. UE definitely uses the flip model on Win10+ and supports `DXGI_PRESENT_ALLOW_TEARING` paths — **LIKELY**, not verified here.

### 1.3 Symbol visibility in shipped builds — the decisive fact

- Shipped Win64 games are built **Monolithic Shipping**: all engine modules are statically linked into the single game `.exe`, and Shipping strips/omits debug symbols; no `UnrealEditor-D3D12RHI.dll`-style modular DLLs exist in a shipped title. **HIGH_CONFIDENCE** (this is how UBT's Monolithic vs Modular link mode works; corroborated by the fact that no shipped UE game ships per-module engine DLLs, and by praydog's need for full RE tooling).
- Therefore: **`FD3D12Viewport::PresentChecked`, `FD3D12DynamicRHI::*`, `FSceneRenderer::*`, `FSlateRHIRenderer::*` are NOT exported symbols and have no PDB in a retail build.** **HIGH_CONFIDENCE**. praydog's writeup explicitly falls back to *"hardcoded vtable indices … based on PDB dumps of compiled release builds of Unreal Engine"* only "in extreme cases", and warns those dumps diverge from shipped code due to *"compiler optimizations, obfuscation, and other factors such as adjustments made by the game developers"* — first-hand confirmation that engine-internal symbols must be *discovered*, never resolved. **CONFIRMED** `[3P-MOD, first-party writeup]` (https://praydog.com/reverse-engineering/2023/07/03/uevr.html).
- **Consequence:** hooking `IDXGISwapChain::Present` via the COM vtable is *strictly* more portable than hooking `FD3D12Viewport::PresentChecked`. The vtable slot is an OS/ABI contract; the engine function is a moving target per build. Any generic layer must present-hook at DXGI, not at RHI. **HIGH_CONFIDENCE**.
- Corollary: the same argument applies to *every* engine-internal function. The only stable, ABI-guaranteed surfaces in a shipped UE game are (a) OS/COM interfaces (DXGI/D3D12), (b) third-party DLL exports the game ships (`nvngx*.dll`, `sl.*.dll`, `amd_fidelityfx*.dll`), and (c) UE's own **reflection system** (`UObject`/`UClass`/`FName`), which is data, not symbols. **HIGH_CONFIDENCE**.

---

## 2. `FSceneView` / `FSceneViewFamily` / `FSceneViewState` — stability

- `FSceneView` carries `ViewMatrices` (`FViewMatrices`: `ViewMatrix`, `ProjectionMatrix`, `ViewProjectionMatrix`, `InvViewProjectionMatrix`, `TranslatedViewProjectionMatrix`, …), `ViewRect`, `TemporalJitterPixels`, `PrevViewInfo`/`FPreviousViewInfo`, and a `FSceneViewStateInterface*`. **HIGH_CONFIDENCE** (`FSceneView` docs page: https://dev.epicgames.com/documentation/unreal-engine/API/Runtime/Engine/FSceneView).
- **Stability verdict: poor.** Three structural breaks matter:
  1. **UE 4.x → UE 5.0 LWC (Large World Coordinates).** Matrices in the view uniform buffer became `FMatrix44f` (float) while CPU-side world transforms became double-precision `FMatrix`, and "world" was replaced by *relative/translated* world (`RelativeWorldToClip`, `ClipToRelativeWorld`, `TranslatedWorldToClip`). This changes both **sizes and semantics** of nearly every matrix field. **HIGH_CONFIDENCE** (documented `FMatrix44f` typing of `ClipToPrevClip` in the UE 5.2 API docs: https://docs.unrealengine.com/5.2/en-US/API/Runtime/Engine/FInstancedViewUniformShaderParam-/ClipToPrevClip/; LWC is documented Epic behaviour).
  2. **Instanced-stereo / mobile multi-view arrays.** `ClipToPrevClip` is declared as `TShaderParameterTypeInfo<FMatrix44f>::TInstancedType[2]` in `FInstancedViewUniformShaderParameters` — i.e. an array of 2 in the instanced variant. **CONFIRMED** (same UE 5.2 docs page). Offsets differ between `FViewUniformShaderParameters` and `FInstancedViewUniformShaderParameters`.
  3. **Member churn every minor release.** `VIEW_UNIFORM_BUFFER_MEMBER_TABLE` sits around line ~689 of `Engine/Public/SceneView.h` in 5.3 and grows continuously (Lumen, Substrate, Nanite additions). **HIGH_CONFIDENCE** (https://medium.com/@manning.w27/advanced-graphics-programming-in-unreal-part-4-c89d6fb98b59 names the macro and location; `[FORUM/BLOG]` for the exact line number).
- **Findability without symbols: possible but expensive.** praydog does it: `attempt_hook_fsceneview_constructor()` in `src/mods/vr/FFakeStereoRenderingHook.cpp` finds *all* references to `"r.TranslucentSortPolicy"`, then filters to the function that also references `"vr.InstancedStereo"`, with exhaustive branch-following disassembly because the second string may be nested a call deeper. **CONFIRMED** `[3P-MOD]`.
- Empirical portability datapoint: UEVR advertises **UE 4.8 – 5.4** support with this technique and is widely used — so *generic* `FSceneView` interception is demonstrably achievable, but it costs a disassembler (Capstone/bddisasm), an emulator (bdshemu), vtable behaviour heuristics, and per-version fallbacks. **CONFIRMED** `[3P-MOD]`.
- **Fixed byte-offsets into `FSceneView` are the weakest link** in your current design: even a same-5.4 game shipped with different `bUseUnityBuild`/optimization/plugin set can shift them, and Epic reorders/adds members in every 5.x. **HIGH_CONFIDENCE**.

---

## 3. Velocity buffer / depth / GBuffer

### 3.1 Format and encoding (UE4, read in source)

- `FVelocityRendering::GetRenderTargetDesc()` uses **`PF_G16R16`** (= `DXGI_FORMAT_R16G16_UNORM`) and the comment states the velocity buffer is **full resolution** "to reuse the existing full-resolution depth buffer". **CONFIRMED** `[SOURCE]` (UE 4.22 mirror, `Renderer/Private/VelocityRendering.cpp`).
- Because the target is UNORM, velocity is **encoded, not raw**: `EncodeVelocityToTexture` / `DecodeVelocityFromTexture` apply a signed-sqrt (gamma-like) curve plus a 0.5 bias. An independent reverse-engineering writeup gives the constants as `invDiv = 1/(0.499*0.5)`, offset `32767/65535`, `decode: linV = enc/invDiv - offset; v = linV*|linV|*0.5`. **HIGH_CONFIDENCE** `[3P-MOD]` (https://gist.github.com/elliotttate/d0985ed09167529d7c04ea0c6679ecf6) — matches the shape of UE's `Common.ush` encode/decode pair. Do **not** rely on the exact constants without verifying against the target build.
- **"Zero means no velocity written" is the load-bearing convention.** NVIDIA's own shader tests `all(EncodedVelocity.xy > 0)` and, when false, reconstructs velocity from depth via `View.ClipToPrevClip`. **CONFIRMED** `[SOURCE]`, quoted in §4.2.
- UE5 velocity format: **LIKELY changed** (UE5 introduced a 3-component/`PF_A16B16G16R16` velocity variant carrying depth-delta for TSR). I did **not** verify this from UE5 source — **UNKNOWN** for 5.4 exactly. This matters only if you read the raw velocity GBuffer; it does **not** matter if you take the MV texture at the NGX call (see §4.2).

### 3.2 Which pass writes velocity

- UE4: `r.BasePassOutputsVelocity` (a.k.a. `CVarBasePassOutputsVelocity`), **default 0** in 4.22, help text: *"Enables rendering WPO velocities on the base pass. 0: Renders in a separate pass/rendertarget, all movable static meshes + dynamic. 1: Renders during the regular base pass adding an extra GBuffer…"*. **CONFIRMED** `[SOURCE]`.
- `FVelocityRendering::PrimitiveHasVelocity` gates per primitive: needs supported pixel format, **primitive must be movable**, and it is skipped if velocity is already handled in the GBuffer. Static objects and statically-lit primitives are skipped when base-pass velocity output is on. **CONFIRMED** `[SOURCE]`.
- **So UE deliberately does NOT write velocity for static geometry** — static pixels are left at the "no data" sentinel and the *consumer* reprojects them from depth + `ClipToPrevClip`. **CONFIRMED** `[SOURCE]`, both in `VelocityRendering.cpp` gating and in NVIDIA's `VelocityCombine.usf` reconstruction branch.
- UE5 replaces `r.BasePassOutputsVelocity` with **`r.VelocityOutputPass`**, backed by the UPROPERTY enum `EVelocityOutputPass::Type` — **verbatim from Epic's own API docs**: `DepthPass = 0 UMETA(DisplayName = "Write during depth pass"), BasePass = 1 UMETA(DisplayName = "Write during base pass"), AfterBasePass = 2 UMETA(DisplayName = "Write after base pass")`. **CONFIRMED** `[VENDOR-DOC]` (https://dev.epicgames.com/documentation/en-us/unreal-engine/API/Runtime/Engine/Engine/EVelocityOutputPass__Type).
  - Default value is **version-dependent and contradictory across sources**: one AMD FSR2 plugin doc says *"Normal reprojection is taken from the previous frame if motion is provided in the depth prepass (`r.VelocityOutputPass 0` (default))"*, another AMD page says *"the default is to render velocity in the base pass"*. **Treat the default as UNKNOWN per version and always read it at runtime rather than assume.** `[VENDOR-DOC]`, https://gpuopen.com/learn/ue-fsr2/ , https://gpuopen.com/learn/fsr-2-1-unreal-engine-plugin-part1/
  - Companion cvars: `r.BasePassForceOutputsVelocity`, `r.Velocity.EnableVertexDeformation`, `r.Velocity.EnableLandscapeGrass`, **`r.Velocity.ForceOutput`** ("can be used to force all primitives to emit velocity"). **CONFIRMED that these exist and matter**: AMD's first-party FSR3-UE plugin guide states the plugin *forces* `r.BasePassForceOutputsVelocity` "to ensure all objects render velocity during the base pass", and auto-enables `r.Velocity.EnableVertexDeformation` (via `r.FidelityFX.FSR3.ForceVertexDeformationOutputsVelocity`, default 1) and `r.Velocity.EnableLandscapeGrass`. **CONFIRMED** `[VENDOR-DOC]` (https://gpuopen.com/learn/ue-fsr3/).
- Known content-side gap even *with* everything enabled: **World-Position-Offset materials on static meshes do not reliably emit velocity**; AMD ships a `<VERS>-LitReactiveShadingModel.patch` engine patch specifically for this. **CONFIRMED** `[VENDOR-DOC]`. Implication: even a "correct" UE velocity buffer has systematic holes on vegetation/animated-opaque materials — a real quality risk for FG, and one you cannot fix from outside the process.

### 3.3 Depth

- UE uses **reversed-Z** on D3D. `ERHIZBuffer::IsInverted` drives `NVSDK_NGX_DLSS_Feature_Flags_DepthInverted` in the DLSS plugin, and `VelocityCombine.usf` has `#if HAS_INVERTED_Z_BUFFER … #else #error Fix me!` — i.e. NVIDIA does not even support the non-inverted path in UE. **CONFIRMED** `[SOURCE]`. Treat "reversed-Z, near=1, far=0" as invariant on Windows/D3D UE builds. **HIGH_CONFIDENCE**.

### 3.4 Does a usable velocity buffer exist with AA = None/FXAA/MSAA?

- **No, not reliably.** Velocity rendering is demand-driven: it is produced because a consumer requested it (TAA/TSR/DLSS history, motion blur, temporal SSR/SSAO, ray tracing / Lumen temporal passes, distance-field shadows). With `r.AntiAliasingMethod=0/1/2` and motion blur off, there is no guarantee the velocity pass runs at all, and even less that it runs at the resolution/format you expect. **HIGH_CONFIDENCE** (implied by the gating in `VelocityRendering.cpp` `[SOURCE]` + the existence of `r.Velocity.ForceOutput` as an override).
- **This is the argument that kills the "generic UE renderer-internals path".** A generic layer that wants MVs from the engine must *force* velocity output via cvars, which requires reaching UE's console-variable system from outside the process — and even then you inherit the WPO/vegetation holes. **HIGH_CONFIDENCE.**
- Conversely: **if the game already ships and runs native DLSS-SR, the MV problem is solved for you by NVIDIA's own plugin.** See §4.

---

## 4. The NGX / DLSS-SR interception path — the actual generalisation surface

### 4.1 The NGX ABI (public, versioned, stable)

From the public NGX SDK headers (`NVIDIA/DLSS` on GitHub — **CONFIRMED** `[VENDOR-SOURCE]`):

`nvsdk_ngx_defs.h` parameter name literals (verbatim):

```
"Color"  "Output"  "Depth"  "MotionVectors"  "Reset"  "Sharpness"
"Width"  "Height"  "OutWidth"  "OutHeight"  "PerfQualityValue"
"Jitter.Offset.X"  "Jitter.Offset.Y"  "MV.Scale.X"  "MV.Scale.Y"
"ExposureTexture"  "TransparencyMask"
"DLSS.Feature.Create.Flags"  "DLSS.Pre.Exposure"  "DLSS.Exposure.Scale"
"DLSS.Input.Bias.Current.Color.Mask"
"DLSS.Input.Color.Subrect.Base.X/Y"  "DLSS.Input.Depth.Subrect.Base.X/Y"
"DLSS.Input.MV.Subrect.Base.X/Y"     "DLSS.Output.Subrect.Base.X/Y"
"DLSS.Render.Subrect.Dimensions.Width/Height"
"DLSS.Indicator.Invert.X.Axis"  "DLSS.Indicator.Invert.Y.Axis"
"DLSS.Get.Dynamic.Max.Render.Width/Height"  "DLSS.Get.Dynamic.Min.Render.Width/Height"
```

Feature flags (verbatim):

```c
NVSDK_NGX_DLSS_Feature_Flags_IsHDR          = 1 << 0,
NVSDK_NGX_DLSS_Feature_Flags_MVLowRes       = 1 << 1,
NVSDK_NGX_DLSS_Feature_Flags_MVJittered     = 1 << 2,
NVSDK_NGX_DLSS_Feature_Flags_DepthInverted  = 1 << 3,
NVSDK_NGX_DLSS_Feature_Flags_DoSharpening   = 1 << 5,
NVSDK_NGX_DLSS_Feature_Flags_AutoExposure   = 1 << 6,
NVSDK_NGX_DLSS_Feature_Flags_AlphaUpscaling = 1 << 7,
```

`NGX_D3D12_EVALUATE_DLSS_EXT` sets, among others (verbatim from `nvsdk_ngx_helpers.h`):

```c
NVSDK_NGX_Parameter_SetD3d12Resource(pInParams, NVSDK_NGX_Parameter_Color,         pInDlssEvalParams->Feature.pInColor);
NVSDK_NGX_Parameter_SetD3d12Resource(pInParams, NVSDK_NGX_Parameter_Output,        pInDlssEvalParams->Feature.pInOutput);
NVSDK_NGX_Parameter_SetD3d12Resource(pInParams, NVSDK_NGX_Parameter_Depth,         pInDlssEvalParams->pInDepth);
NVSDK_NGX_Parameter_SetD3d12Resource(pInParams, NVSDK_NGX_Parameter_MotionVectors, pInDlssEvalParams->pInMotionVectors);
NVSDK_NGX_Parameter_SetF (pInParams, NVSDK_NGX_Parameter_Jitter_Offset_X, pInDlssEvalParams->InJitterOffsetX);
NVSDK_NGX_Parameter_SetF (pInParams, NVSDK_NGX_Parameter_Jitter_Offset_Y, pInDlssEvalParams->InJitterOffsetY);
NVSDK_NGX_Parameter_SetI (pInParams, NVSDK_NGX_Parameter_Reset,           pInDlssEvalParams->InReset);
```

**Key structural fact: there is no matrix, FOV, near/far, or camera-position parameter anywhere in the DLSS-SR NGX ABI.** **CONFIRMED**. DLSS-SR is a pure image-space consumer of (color, depth, MV, jitter). Camera constants therefore *cannot* come from this hook, by construction — not a limitation of your implementation.

(DLSS-RR / DLSS-D adds `nvsdk_ngx_params_dlssd.h` with `NVSDK_NGX_DLSSD_Create_Params` — `InDenoiseMode`, `InRoughnessMode`, `InUseHWDepth`, … — and GBuffer inputs. I could **not** confirm whether DLSS-RR's eval params carry `WorldToViewMatrix`/`ViewToClipMatrix`. **UNKNOWN**; worth checking, because if they do, a game running DLSS-RR would hand you matrices directly.)

### 4.2 What the UE DLSS plugin actually feeds NGX — and why that is *better* than the raw engine buffers

`NGXD3D12RHI.cpp` (**CONFIRMED** `[SOURCE]`, public copy of NVIDIA's UE plugin):

```
DlssEvalParams.Feature.pInOutput = GetD3D12TextureFromRHITexture(InArguments.OutputColor, ...)->GetResource()->GetResource()
DlssEvalParams.Feature.pInColor  = ... InArguments.InputColor ...
DlssEvalParams.pInDepth          = ... InArguments.InputDepth ...
DlssEvalParams.pInMotionVectors  = ... InArguments.InputMotionVectors ...
DlssEvalParams.InJitterOffsetX/Y = InArguments.JitterOffset.X/Y
DlssEvalParams.InMVScaleX/Y      = InArguments.MotionVectorScale.X/Y
DlssEvalParams.InMVSubrectBase.X = 0;  DlssEvalParams.InMVSubrectBase.Y = 0;
DlssEvalParams.pInExposureTexture = InArguments.bUseAutoExposure ? nullptr : ...InputExposure...
DlssEvalParams.InReset = InArguments.bReset;  InFrameTimeDeltaInMsec = InArguments.DeltaTime
NGX_D3D12_EVALUATE_DLSS_EXT(D3DGraphicsCommandList, ...Feature, ...Parameter, &DlssEvalParams)
```

`NGXRHI.h` / `NGXRHI.cpp` (**CONFIRMED** `[SOURCE]`):

```c
struct NGXRHI_API FRHIDLSSArguments {
    FRHITexture* InputColor; InputDepth; InputMotionVectors; InputExposure; OutputColor;
    FIntRect SrcRect, DestRect;
    FVector2D JitterOffset;  FVector2D MotionVectorScale{1.0f, 1.0f};
    bool bHighResolutionMotionVectors = false;
    float Sharpness; bool bReset; int32 PerfQuality; float DeltaTime;
    float PreExposure = 1.0f; bool bUseAutoExposure = false;
    bool bReleaseMemoryOnDelete; uint32 GPUNode, GPUVisibility;
    void Validate() const;   // check(InputColor); check(InputDepth); check(InputMotionVectors);
                             // check(InputExposure); check(OutputColor);
};

// GetNGXCommonDLSSFeatureFlags():
uint32 DLSSFeatureFlags = NVSDK_NGX_DLSS_Feature_Flags_None;
DLSSFeatureFlags |= NVSDK_NGX_DLSS_Feature_Flags_IsHDR;                                        // ALWAYS
DLSSFeatureFlags |= bool(ERHIZBuffer::IsInverted) ? NVSDK_NGX_DLSS_Feature_Flags_DepthInverted : 0;
DLSSFeatureFlags |= !bHighResolutionMotionVectors ? NVSDK_NGX_DLSS_Feature_Flags_MVLowRes : 0;
DLSSFeatureFlags |= Sharpness != 0.0f ? NVSDK_NGX_DLSS_Feature_Flags_DoSharpening : 0;
DLSSFeatureFlags |= bUseAutoExposure  ? NVSDK_NGX_DLSS_Feature_Flags_AutoExposure  : 0;
```

`DLSSUpscaler.cpp` (**CONFIRMED** `[SOURCE]`):

```cpp
const FVector2D JitterOffset = View.TemporalJitterPixels;
DLSSArguments.MotionVectorScale = FVector2D(1.0f, 1.0f);
DLSSArguments.bHighResolutionMotionVectors = Inputs.bHighResolutionMotionVectors;   // from r.NGX.DLSS.DilateMotionVectors
FRDGTextureRef CombinedVelocityTexture = AddVelocityCombinePass(
    GraphBuilder, View, PassInputs.SceneDepthTexture, PassInputs.SceneVelocityTexture, bDilateMotionVectors);
// registration:
ViewFamily.SetTemporalUpscalerInterface(GetUpscalerInstanceForViewFamily(this, DLSSQuality));
```

Console variables (all **CONFIRMED** `[SOURCE]`, defaults as shown):

| cvar | default | meaning |
|---|---|---|
| `r.NGX.DLSS.Enable` | 1 | master switch |
| `r.NGX.DLSS.Quality` | -1 | -2 UltraPerf … 2 UltraQuality |
| `r.NGX.DLSS.Quality.Auto` | 0 | auto-pick from render res |
| `r.NGX.DLSS.Sharpness` | 0.0 | -1..1 |
| **`r.NGX.DLSS.DilateMotionVectors`** | **1** | 1 = pass dilated **high-res** MVs, 0 = low-res |
| `r.NGX.DLSS.AutoExposure` | 1 | DLSS-internal auto-exposure vs engine exposure texture |
| `r.NGX.DLSS.ReleaseMemoryOnDelete` | 1 | |
| `r.NGX.DLSS.FeatureCreationNode` / `.FeatureVisibilityMask` | -1 | mGPU |

**`VelocityCombine.usf` — the most important single artefact I found.** Verbatim highlights (**CONFIRMED** `[SOURCE]`):

```hlsl
RWTexture2D<float2> OutVelocityCombinedTexture;
...
#else   // non-dilated path
    float4 EncodedVelocity = VelocityTexture[PixelPos];
    float  Depth          = DepthTexture[PixelPos].x;
    float2 Velocity;
    if (all(EncodedVelocity.xy > 0))
        Velocity = DecodeVelocityFromTexture(EncodedVelocity).xy;
    else {
        float4 ClipPos; ClipPos.xy = SvPositionToScreenPosition(float4(PixelPos.xy,0,1)).xy;
        ClipPos.z = Depth; ClipPos.w = 1;
        float4 PrevClipPos = mul(ClipPos, View.ClipToPrevClip);
        if (PrevClipPos.w > 0) { float2 PrevScreen = PrevClipPos.xy / PrevClipPos.w;
                                 Velocity = ClipPos.xy - PrevScreen.xy; }
        else                     Velocity = EncodedVelocity.xy;
    }
    float2 OutVelocity = Velocity * float2(0.5, -0.5) * View.ViewSizeAndInvSize.xy;
    OutVelocityCombinedTexture[OutputPixelPos].xy = -OutVelocity;
#endif
```

and the dilated (default) path, which additionally does a 4-tap depth cross to pick the nearest neighbour's velocity, uses `TemporalJitterPixels` to align to the jittered grid, requires `HAS_INVERTED_Z_BUFFER` (`#else #error Fix me!`), and writes at `CombinedVelocity_ViewportSize` (= output resolution):

```hlsl
float4 ThisClip = float4(PosN.xy, PosN.z, 1);
float4 PrevClip = mul(ThisClip, View.ClipToPrevClip);
float2 PrevScreen = PrevClip.xy / PrevClip.w;
float2 BackN = PosN.xy - PrevScreen;
float4 VelocityN = VelocityTexture.SampleLevel(..., NearestBufferUV + VelocityOffset, 0);
if (VelocityN.x > 0.0) BackN = DecodeVelocityFromTexture(VelocityN).xy;
BackTemp = BackN * CombinedVelocity_ViewportSize;
OutVelocityCombinedTexture[OutputPixelPos].xy = -BackTemp * float2(0.5, -0.5);
```

**Consequences for a generic mod — this is the headline result:**

1. The `MotionVectors` resource observed at `NVSDK_NGX_D3D12_EvaluateFeature` in any UE DLSS game is **NVIDIA's own combined texture**, not the raw UE velocity GBuffer. It is **dense** (camera motion already reconstructed from depth via `ClipToPrevClip`), **decoded** (no UE sqrt encoding), **`float2`**, in **pixel units**, negated with a y-flip, and **at output resolution by default**. **CONFIRMED**.
2. That means all the UE-specific pain — encoding constants, `PF_G16R16` vs UE5 format changes, `r.VelocityOutputPass`, static-geometry holes, half-res — is **already handled inside the game's own plugin** before you see it. You inherit a DLSS-convention MV buffer. **CONFIRMED / HIGH_CONFIDENCE.**
3. The convention is identical across UE versions **because the plugin, not the engine, defines it**. Differences between titles reduce to: plugin version, `DilateMotionVectors` on/off (→ MV resolution + `MVLowRes` flag), `AutoExposure` on/off (→ whether `pInExposureTexture` is null), sharpness, and quality mode. All of these are **readable from the NGX parameter block itself at the hook**. **HIGH_CONFIDENCE.**
4. Residual quality risk you cannot remove from outside: the WPO/vegetation velocity holes (§3.2) propagate into the combined MV texture as camera-only motion. **HIGH_CONFIDENCE.**

### 4.3 How to intercept NGX in practice

- The UE plugin links `nvsdk_ngx_s.lib` / `nvsdk_ngx_d.lib` (both present in the plugin's `ThirdParty/NGX/Lib/x64`) — i.e. `NVSDK_NGX_D3D12_EvaluateFeature` is **statically linked into the game module**, not an import you can IAT-hook. **CONFIRMED** `[SOURCE]` (lib list) + **HIGH_CONFIDENCE** for the consequence.
- Realistic interception points, in order of portability:
  1. **Replace/proxy `nvngx.dll` / `_nvngx.dll`** — the driver-side NGX core that the static stub calls into. This is what OptiScaler does ("NVNGX mode"), and it requires the NVIDIA signature-check bypass registry key. **CONFIRMED** `[3P-MOD]` (https://deepwiki.com/optiscaler/OptiScaler; https://github.com/emoose/DLSSTweaks/issues/137 documents `nvLoadSignedLibraryW()` + the registry override).
  2. **Replace the app-local `nvngx_dlss.dll` snippet** — loaded by `nvngx.dll` via `nvLoadSignedLibraryW()`, also signature-checked. **HIGH_CONFIDENCE** `[FORUM]`.
  3. **Hook the statically-linked stub in the game binary** by pattern/emulation, as you presumably do now. Least portable of the three but needs no registry change.
- Empirical precedent that this whole approach generalises: **OptiScaler** intercepts DLSS (and FSR/XeSS) inputs and re-drives FSR3/XeSS upscaling *and* frame generation ("OptiFG") from them, across hundreds of titles, via a proxy DLL named `dxgi.dll`/`d3d12.dll`/`version.dll`/`winmm.dll`/`dbghelp.dll`/`nvngx.dll`. **CONFIRMED** `[3P-MOD]`. OptiFG's stated requirements: **D3D12 only**, and **"an active upscaler (FSR2, DLSS, or XeSS) to function as input source"** — i.e. NVIDIA/AMD/Intel's own upscaler plugin is used as the data tap, exactly your architecture. **CONFIRMED** `[3P-MOD]` (https://github.com/optiscaler/OptiScaler/wiki/OptiFG).
- And the counter-example that shows *not* going through the upscaler tap is worse: **Nukem9/dlssg-to-fsr3** replaces the DLSS-**G** side instead and therefore only works in games that already ship DLSS-FG; its UE track record is poor — issue #37 lists Returnal, Remnant 2, Robocop, Lords of the Fallen, Atomic Heart, Hogwarts Legacy as non-functional, blamed on per-title plugin-folder layout differences and (for LOTF) EAC flagging the proxy `dbghelp.dll`. **CONFIRMED** `[3P-MOD/FORUM]` (https://github.com/Nukem9/dlssg-to-fsr3/issues/37).

---

## 5. UE's official Streamline / DLSS-FG plugin — what NVIDIA itself does inside UE

- **Version history / availability.** NVIDIA ships the DLSS-FG capability as a *separate* Streamline-based UE plugin (module `StreamlineCore`; the older `Streamline` plugin is a stub with `This_plugin_has_moved_to_StreamlineCore.md`). Branches exist for **UE 4.27, 5.0, 5.1** (`dlss3/sl2-4.27-dlss-plugin`, `…-5.0-…`, `…-5.1-…`) and mainline support from **5.2 onward**; latest generation is the "DLSS 4.5" plugin covering UE **5.2–5.6** with multi-frame generation. **CONFIRMED** `[VENDOR-DOC]` (NVIDIA Quick Start Guide PDF, https://d29g4g2dyqv443.cloudfront.net/sites/default/files/DLSS_Frame_Generation_Quick_Start_Guide.pdf; https://developer.nvidia.com/blog/now-available-nvidia-dlss-3-for-unreal-engine-5/).
- **The critical statement:** *"The DLSS Frame Generation plugin is supported out of the box by Unreal Engine 5.2, including packaged engine releases from Epic. For 5.1 and earlier engine releases, additional source changes to the engine itself must be made to support the DLSS Frame Generation plugin."* **CONFIRMED** `[VENDOR-DOC]`. So **FG needed engine-side hooks that UE only grew in 5.2** — a hard datapoint that DLSS-FG is *not* expressible purely as a plugin on older UE.
- **The engine hook is a swapchain-provider modular feature.** Streamline's UE integration registers a DXGI `PresentBefore` hook through **`IDXGISwapChainProvider`** during `StartupModule()`. **CONFIRMED** `[VENDOR-SOURCE/ISSUE]` — NVIDIA-RTX/Streamline issue #77 (*"[DLSS-G] Add runtime gating of IDXGISwapChainProvider to prevent early PresentBefore hook"*) reports that this happens even with `r.Streamline.Load.DLSSG=0`, hanging the GPU during Bink startup movies in packaged builds. https://github.com/NVIDIA-RTX/Streamline/issues/77
- The Streamline runtime itself works by **swapchain interposition**: *"DLSS-G will automatically attach to any swap-chain created by the application unless manual hooking is used"*, and the app may receive a proxy swapchain object instead of the native one. **CONFIRMED** `[VENDOR-DOC]` (https://github.com/NVIDIA-RTX/Streamline/blob/main/docs/ProgrammingGuideDLSS_G.md).
- **`r.Streamline.*` cvars relevant to data supply** (**CONFIRMED** `[VENDOR-DOC]`, quoted from the plugin docs):
  - `r.Streamline.TagSceneColorWithoutHUD` (default **true**) — "passes scene color without HUD into DLSS Frame Generation"
  - `r.Streamline.Editor.TagSceneColorWithoutHUD` (default false)
  - `r.Streamline.ClearSceneColorAlpha` (default **true**) — "clears the alpha of scenecolor at the end of the Streamline view extension to allow subsequent UI drawcalls to be represented correctly in the alpha channel"
  - `r.Streamline.InitializePlugin`, `r.Streamline.Load.DLSSG`, `r.Streamline.DLSSG.Enable`, `r.Streamline.DilateMotionVectors`, `t.Streamline.Reflex.Enable`
  - Note the phrase "at the end of the **Streamline view extension**" → NVIDIA's UE HUD-less path is implemented as an **`ISceneViewExtension`**, and the UI is then recovered from **scene-color alpha**, not from a second render. **HIGH_CONFIDENCE**.
- **What DLSS-G needs, per NVIDIA** (**CONFIRMED** `[VENDOR-DOC]`, `ProgrammingGuideDLSS_G.md`):
  - Required: **depth**, **dense motion vectors** ("includes camera motion, and motion of dynamic objects"), and the **backbuffer** (auto-intercepted via the SL swapchain).
  - Strongly recommended: **HUD-less color** (`kBufferTypeHUDLessColor`) and a **UI buffer** — `kBufferTypeUIAlpha` (preferred) or `kBufferTypeUIColorAndAlpha` (premultiplied RGBA). Omitting them costs *"some image quality degradation"*; the doc says providing both is *"critical"* for best quality.
  - Optional: bidirectional distortion field (for post-process distortion).
  - `sl::Constants` fields include `cameraViewToClip`, `clipToCameraView`, **`clipToPrevClip`**, `prevClipToClip`, `jitterOffset`, `mvecScale`, `cameraPinholeOffset`, `cameraPos/Up/Right/Fwd`, `cameraNear/Far/FOV/AspectRatio`, `motionVectorsInvalidValue`, `reset`, `orthographicProjection`, `motionVectorsDilated`, `motionVectorsJittered`.
  - **So DLSS-G *does* require camera matrices** — which is precisely the data the DLSS-SR NGX hook cannot give you. This is the structural reason your mod needs a second data source at all. **CONFIRMED.**

### 5.1 AMD's FSR3 UE plugin — an independent confirmation of the same shape

**CONFIRMED** `[VENDOR-DOC]` (https://gpuopen.com/learn/ue-fsr3/):
- Implements *"a proxy swap chain class that implements the `IDXGISwapChain` interface to schedule interpolation workloads and handle frame pacing"*, gated by `r.FidelityFX.FI.OverrideSwapChainDX12` (default 1).
- Two UI strategies, both instructive for a generic mod:
  - `r.FidelityFX.FI.UIMode=0` **Slate Redraw** — force Slate to re-render onto the interpolated frame too, with `r.FidelityFX.FI.ModifySlateDeltaTime` zeroing delta-time on the second invocation to avoid double `NativeTick`.
  - `r.FidelityFX.FI.UIMode=1` **UI Extraction** — *"compare the pre-UI and post-UI frame contents"* to derive the UI layer; D3D12-proxy-swapchain only; *"may produce inferior results with translucent UI elements"*.
- Requires `r.TemporalAA.Upsampling` + `r.AntiAliasingMethod=4` (TSR) for the upscaler; needs engine source patches for best quality; forces the velocity cvars listed in §3.2.
- Two independent IHVs converging on "proxy `IDXGISwapChain` + differencing/redraw for UI" is strong evidence that **swapchain-level proxying is the right layer for the FG half**, and that HUD-less is the hard part. **HIGH_CONFIDENCE.**

---

## 6. UI / HUD composition and HUD-less color

- UE composites 3D scene color and then draws Slate/UMG into the **backbuffer** via `FSlateRHIRenderer::DrawWindows_Private` / `DrawWindow_RenderThread` (+ `FSlateRHIRenderingPolicy`). `FSlateRenderer::DrawWindows` "creates necessary resources to render a window and sends draw commands to the rendering thread". **CONFIRMED** `[VENDOR-DOC]` (https://docs.unrealengine.com/5.1/en-US/API/Runtime/SlateCore/Rendering/FSlateRenderer/). `FSlateRHIRenderer::DrawWindow_RenderThread` is one of the functions UEVR locates and hooks (found by walking the call stack from its `IStereoRendering` hook). **CONFIRMED** `[3P-MOD]` (praydog writeup).
- Two engine-provided, first-party hooks exist for exactly this — but only from *inside* the process:
  - **`FSlateRenderer::FOnBackBufferReadyToPresent`** — a delegate explicitly intended for capturing the back buffer. **CONFIRMED** `[VENDOR-DOC]` (https://docs.unrealengine.com/5.1/en-US/API/Runtime/SlateCore/Rendering/FSlateRenderer/). This is the natural HUD-ful capture point; it does *not* by itself give HUD-less.
  - **Slate post-buffers** (UE 5.x) — Epic's supported mechanism for feeding the *scene without UI* to Slate materials. **CONFIRMED** `[VENDOR-DOC]` (https://dev.epicgames.com/documentation/unreal-engine/using-slate-postbuffers-in-unreal-engine). Confirms a well-defined "scene final, UI not yet composited" boundary exists in UE 5.x. Reaching it from a proxy DLL without symbols is the problem, not its existence.
- **There is a usable "scene color final, UI not yet drawn" point**, and NVIDIA uses it: the `StreamlineCore` scene-view-extension tags scene color as HUD-less (`r.Streamline.TagSceneColorWithoutHUD`) and clears its alpha so subsequent UI draw calls populate alpha (`r.Streamline.ClearSceneColorAlpha`). **CONFIRMED** `[VENDOR-DOC]`. In-process (plugin) that is clean.
- **From a proxy DLL without symbols it is much harder.** The generic options actually used in the wild:
  - **Heuristic resource identification.** OptiScaler's HUDFix searches for the HUD-less resource *among the upscaler's inputs* and via resource tracking (descriptor-heap monitoring, resource-state tracking, command-list interception, `OMSetRenderTargets`/`BeginRenderPass` observation). It ships a per-title "HUDFix Limit" tunable (**"Unreal Engine games generally working best at Limit 1"**), a "Show Detected UI" debug view, and an explicit **incompatibility list** of games where it cannot work. **CONFIRMED** `[3P-MOD]` (https://github.com/optiscaler/OptiScaler/wiki/OptiFG, https://deepwiki.com/optiscaler/OptiScaler/5.1-optifg-system).
  - **Pre-UI vs post-UI differencing** (AMD `UIMode=1`) — needs a copy of the backbuffer before UI, i.e. still needs to know *when* UI starts.
  - OptiScaler's own summary of the failure mode: *"Because swapchain-level Frame Generation does not have access to separate HUDless render buffers, UI elements will be interpolated, causing ghosting."* **CONFIRMED** `[3P-MOD]`.
- **A UE-specific opportunity worth exploiting:** in UE the DLSS-SR **output** color texture (`Output` in the NGX call) is post-upscale scene color that is *still pre-Slate* — post-process and tonemapping ordering depends on where the upscaler sits, but Slate/UMG is drawn later, into the backbuffer. So the NGX `Output` resource is a **strong HUD-less candidate that comes for free from the same hook you already have**, with no heuristics. **LIKELY** (consistent with OptiScaler "tries finding the HUDless resource through upscaler inputs"); needs empirical verification per title, because post-upscale post-processing (film grain, bloom-after, DOF-after, and any UMG-in-3D-widget content) happens after DLSS. **Flagged as the highest-value cheap experiment.**

---

## 7. Frame pacing / Reflex in UE

- NVIDIA ships **Reflex as part of the same Streamline UE plugin family**: `t.Streamline.Reflex.Enable` cvar, `ProgrammingGuideReflex.md` and `ProgrammingGuidePCL.md` in `Plugins/StreamlineCore/Docs`. **CONFIRMED** `[SOURCE listing + VENDOR-DOC]`. Reflex markers are therefore driven from the same plugin/view-extension layer, not from the RHI.
- **DLSS-G effectively requires Reflex/latency markers**; NVIDIA documents Reflex as a companion requirement for FG. **HIGH_CONFIDENCE** `[VENDOR-DOC]` (stated across the DLSS-3 UE material; I did not read the exact "required" sentence in this pass — **treat the strength of the requirement as LIKELY**).
- Engine-side pacing knobs that a mod must be aware of because they fight FG: `t.MaxFPS` / `GEngine->SetMaxFPS`, `rhi.SyncInterval`, `r.VSync`, `r.GTSyncType` (game-thread sync mode), `r.OneFrameThreadLag`. **HIGH_CONFIDENCE** (well-known UE cvars; not re-verified from source here).
- FG interaction rule of thumb: an engine-level frame limiter throttles the *render* rate, so with FG the displayed rate becomes ~2× the cap; and `bLockToVsync`→`RHIGetSyncInterval()` inside `FD3D12Viewport::Present` means UE's vsync decision happens *below* your DXGI proxy, so a proxy swapchain must reinterpret the sync interval it is handed. **CONFIRMED** for the `Present`/`RHIGetSyncInterval` mechanism `[SOURCE]`; **LIKELY** for the practical consequence.
- Third-party evidence that early Present hooking is genuinely dangerous: Streamline issue #77's GPU hang when the `PresentBefore` hook is installed before Bink startup movies. **CONFIRMED** `[VENDOR-ISSUE]`.

---

## 8. Layer-by-layer assessment

| Layer | Portability across UE games | Version dependence | Break risk on game update | Auto-detection effort | Verdict |
|---|---|---|---|---|---|
| **UObject / Gameplay (reflection)** | High — `GUObjectArray`/`FName`/`UClass` are *data* and discoverable by string anchors; UEVR spans UE 4.8–5.4 this way. **CONFIRMED** `[3P-MOD]` | Low-medium (inlined vs chunked object array, offset variants) | Low | Medium-high (needs structure-shape validation) | Useful for *settings/UI/CVars*, useless for render data (no matrices, no buffers) |
| **UE renderer internals** (`FSceneRenderer`, `FSceneView`, RDG, velocity passes) | **Low** — no symbols, monolithic Shipping, struct churn every 5.x, LWC break at 5.0 | **High** | **High** — any engine bump, plugin-set change, or optimization change moves offsets | **High** — needs disassembler + emulator + string anchors (UEVR-class effort) | Avoid as a *primary* dependency; acceptable only as an optional enhancement with graceful degradation |
| **RHI** (`FD3D12Viewport::PresentChecked`, `FRHICustomPresent`) | **Very low** — engine-internal, not exported, and `FRHICustomPresent` can't be installed from outside | High | High | High | Do not use |
| **D3D11/12** (`ID3D12CommandQueue`, `ID3D12GraphicsCommandList`, descriptor heaps) | High — COM vtables are ABI-stable | None | Very low | Low-medium (need to *interpret* what UE binds, which is engine-dependent) | Good for plumbing (queues, barriers, resource tracking); poor for *semantics* |
| **DXGI** (`IDXGIFactory*::CreateSwapChain*`, `IDXGISwapChain::Present/ResizeBuffers`) | **Very high** — OS contract; also the layer NVIDIA *and* AMD chose for FG | None | Very low (only if the game changes swapchain config) | Low | **Primary integration layer for the FG/present half** |
| **NGX (DLSS-SR)** | **Very high for UE specifically** — one NVIDIA plugin, one code path, fixed conventions (§4.2) | Low: plugin-version, not engine-version | Low-medium (game updates DLSS plugin ⇒ same ABI; DLSS-RR switch changes the eval struct) | **Low** — everything you need is in the NGX parameter block itself | **Primary data-tap layer** |
| **Streamline (sl.\*)** | High *where present* — but only present in games that already ship DLSS-FG, and UE title layouts differ (dlssg-to-fsr3 issue #37) | Low | Medium (SL version/OTA plugin updates) | Medium | Good opportunistic bonus (gives matrices via `slSetConstants`), not a base |

**Overall architecture recommendation (SPECULATIVE, but well-grounded):** a generic UE layer should be **two-tiered and strictly layered on ABI-stable surfaces**:
- **Tier A (required, portable):** DXGI proxy for swapchain/present/pacing + NGX(DLSS-SR) interception for depth/MV/jitter/scale/subrect/reset/exposure/HUD-less-candidate. Both are engine-version-independent. Gate the whole mod on "game has native DLSS-SR and D3D12", exactly as OptiFG does.
- **Tier B (optional, degradable):** camera constants. Never make Tier B a hard requirement; ship a Tier-A-only fallback (see §9.1) so a UE version bump degrades quality rather than crashing.

---

## 9. Generic paths to the camera matrices (direct answer to the coordinator)

### 9.1 Option 1 — recover `clipToPrevClip` numerically from MV + depth (recommended)

`VelocityCombine.usf` computes, forward, for every *static* pixel:

```
ThisClip = (screenPos.xy, depth, 1)
PrevClip = ThisClip * ClipToPrevClip
PrevScreen = PrevClip.xy / PrevClip.w
mv_pixels = -(ThisClip.xy - PrevScreen) * (0.5, -0.5) * ViewportSize
```

You already receive `mv_pixels`, `depth`, `ViewportSize`, and jitter at the NGX hook. Inverting this for the 4×4 `ClipToPrevClip` (16 unknowns, homogeneous ⇒ 15 DOF; a perspective camera reduces it much further) from thousands of pixels is an over-determined linear least-squares problem in the `PrevClip.w`-cleared form, robustly solvable with RANSAC to reject the dynamic-object pixels. **SPECULATIVE** (my derivation), but:
- it uses only data whose semantics are **CONFIRMED** and plugin-defined, so it is **completely independent of UE version, struct layout, and symbol availability**;
- it degrades gracefully (bad fit ⇒ fall back to identity/last-good);
- cost is one small compute pass + a tiny readback, or a CPU solve on a subsampled grid.
- Derived quantities: `cameraViewToClip`/near/far/FOV/aspect can be reconstructed from the projection structure of the fit plus the known reversed-Z convention, or approximated (FSR3-FI uses near/far/fovY mainly for disocclusion heuristics — **LIKELY**, unverified). Whether DLSS-G tolerates approximate `cameraViewToClip` while `clipToPrevClip` is exact is **UNKNOWN** and must be tested.

### 9.2 Option 2 — replace fixed offsets with UEVR-style string-anchored discovery (highest fidelity)

If you keep an `FSceneView` hook, adopt praydog's methodology rather than byte patterns:
- Anchor on **string literals**, not code bytes: *"Strings are human readable, easier to maintain, more likely to reside within the binary through updates, and are less likely to change."* **CONFIRMED** `[3P-MOD]`.
- Concretely: find all xrefs to `"r.TranslucentSortPolicy"`, keep the function that also references `"vr.InstancedStereo"` (exhaustive branch-following disassembly needed because the second may be one call deeper) ⇒ `FSceneView` constructor. **CONFIRMED** — this is literally `FFakeStereoRenderingHook::attempt_hook_fsceneview_constructor()`.
- Validate discovered offsets by *content*, not position: a view matrix's upper-left 3×3 must be orthonormal; a reversed-Z projection matrix has a characteristic zero pattern and `m[2][3]==1`(or -1); `ViewRect` must match the NGX subrect/dimensions you already know. This turns "fixed offsets" into "search + verify", which is what makes UEVR survive 4.8→5.4.
- Cost: a disassembler (Capstone/bddisasm) and optionally an emulator (bdshemu). Real but bounded — UEVR is the existence proof. **CONFIRMED**.

### 9.3 Option 3 — read the View uniform buffer instead of the CPU struct

- `ClipToPrevClip` is a member of the view uniform buffer (`VIEW_UNIFORM_BUFFER_MEMBER_TABLE`, `Engine/Public/SceneView.h`), type `FMatrix44f`; the instanced variant is `[2]`. **CONFIRMED** (UE 5.2 API docs).
- NVIDIA's own `VelocityCombine` dispatch binds this uniform buffer **on the same command list, immediately before the NGX evaluate**. **CONFIRMED** `[SOURCE]`. So a D3D12 command-list/descriptor hook could locate that CBV and read `ClipToPrevClip` from GPU-visible memory.
- Advantage over §9.2: no code scanning, and the *data* layout of the view UB tends to be more forgiving to locate by content signature (a run of plausible matrices) than a C++ struct offset.
- Disadvantage: still version-dependent offsets *within* the buffer, needs descriptor-heap/root-signature interpretation, and must distinguish the many view UBs (main view, shadow views, editor views). **LIKELY feasible, SPECULATIVE in detail.**

### 9.4 Option 4 — opportunistic: use Streamline or DLSS-RR when the game already has it

- If the game ships `sl.interposer.dll` + `sl.dlss_g.dll` (i.e. already has DLSS-FG or Reflex), `slSetConstants` carries `clipToPrevClip`, `cameraViewToClip`, near/far/FOV/aspect directly — hook that and you need no engine internals at all. **HIGH_CONFIDENCE** `[VENDOR-DOC]`.
- If the game uses **DLSS-RR**, check whether its eval params carry `WorldToViewMatrix`/`ViewToClipMatrix`. **UNKNOWN** — worth 20 minutes with `nvsdk_ngx_params_dlssd.h` / `nvsdk_ngx_helpers_dlssd.h` from the plugin's `ThirdParty/NGX/Include`.

### 9.5 What NOT to rely on

- Fixed offsets into `FSceneView` with no content validation — breaks on any UE minor bump and possibly on same-version rebuilds. **HIGH_CONFIDENCE.**
- The raw UE velocity GBuffer — format/encoding/pass-scheduling all vary; and you'd be redoing work the game's DLSS plugin already did. **CONFIRMED.**
- `FD3D12Viewport::PresentChecked` / `FRHICustomPresent` — not reachable without symbols. **HIGH_CONFIDENCE.**
- Assuming velocity exists at all in a non-DLSS/non-TAA configuration. **HIGH_CONFIDENCE.**

---

## 10. Feasibility verdict for the generalisation question

- **Generalising the *data-acquisition* half is realistic.** Gate on "D3D12 + native DLSS-SR (NVIDIA UE plugin)" and you get a genuinely uniform interface: one NGX eval call, plugin-defined MV/depth/jitter conventions, no engine symbols required. Precedent: OptiScaler's OptiFG does exactly this and its stated prerequisite is an active upscaler, not a specific engine. **HIGH_CONFIDENCE.**
- **Generalising the *camera-constants* half requires abandoning fixed offsets.** Ranked: numeric recovery from MV+depth (§9.1) > string-anchored discovery (§9.2) > view-UB scraping (§9.3) > opportunistic SL/RR (§9.4).
- **HUD-less color is the true limiting factor for quality**, not the matrices. Both NVIDIA and AMD needed in-engine cooperation for it (`r.Streamline.TagSceneColorWithoutHUD` + alpha; Slate redraw / pre-vs-post-UI differencing), and OptiScaler ships a per-game incompatibility list because heuristics fail. The NGX `Output` resource as a HUD-less candidate (§6) is the cheapest thing to try and, if it holds in UE, is the single biggest win available. **LIKELY / needs experiment.**
- **The "UE renderer-internals integration layer" framing is the wrong altitude.** Nothing inside UE's renderer is a stable ABI in shipped builds; what *is* stable is (a) DXGI/D3D12, (b) the NVIDIA plugin's vendored conventions, (c) UE's reflection data, (d) `r.*` cvar *names* as string anchors. A "generic UE layer" should be a thin UE-*aware* adapter sitting on (a)+(b), with (c)/(d) used only for detection and optional enhancement.

---

## 11. Open questions / what I could not verify

| Question | Status |
|---|---|
| UE 5.4 velocity RT format | UNKNOWN (only UE 4.22 source available to me; UE4 = `PF_G16R16`) |
| `r.VelocityOutputPass` default per UE version | UNKNOWN — Epic docs confirm the enum (0 depth / 1 base / 2 after base) but AMD's two docs disagree on the default. Read at runtime. |
| UE 5.4 swapchain buffer count, swap effect, tearing flag, `SetFullscreenState` usage | UNKNOWN |
| Whether DLSS-RR eval params carry view/projection matrices | UNKNOWN — high value, easy to check locally |
| Whether DLSS-G tolerates an approximate `cameraViewToClip` if `clipToPrevClip` is exact | UNKNOWN — decides whether §9.1 alone is sufficient |
| Whether the NGX `Output` resource is genuinely pre-Slate in UE 5.4 titles | LIKELY, needs one PIX/RenderDoc capture |
| Exact UE `EncodeVelocityToTexture`/`DecodeVelocityFromTexture` constants for 5.4 | LIKELY per the 3P gist; irrelevant if you tap the combined MV texture |
| Is Reflex/PCL a hard requirement for DLSS-G, or only recommended | LIKELY required; not verified verbatim |
| UE5 parallel RHI command-list translation details (thread-safety implications for hooks) | LIKELY, not source-verified |

---

## 12. Source list

Engine / plugin source (`[SOURCE]`):
- UE 4.22 public mirror: `Engine/Source/Runtime/Renderer/Private/VelocityRendering.{h,cpp}`, `Engine/Source/Runtime/D3D12RHI/Private/D3D12Viewport.cpp` — https://github.com/folgerwang/UnrealEngine
- NVIDIA DLSS UE plugin (public copies): https://github.com/flygod1159/Nvidia-DLSS-Plugin , https://github.com/XPOL555/unreal-engine-5.7-dlss4
  - `DLSS/Source/DLSS/Private/DLSSUpscaler.cpp`, `DLSS/Source/NGXRHI/{Public/NGXRHI.h,Private/NGXRHI.cpp}`, `DLSS/Source/NGXD3D12RHI/Private/NGXD3D12RHI.cpp`, `DLSS/Shaders/Private/VelocityCombine.usf`
  - plugin tree also shows `Plugins/StreamlineCore/Docs/ProgrammingGuideDLSS_G.md`, `…Reflex.md`, `…PCL.md`, `…ManualHooking.md`
- NGX SDK headers: https://github.com/NVIDIA/DLSS/blob/main/include/{nvsdk_ngx_defs.h,nvsdk_ngx_helpers.h,nvsdk_ngx_params.h,nvsdk_ngx_params_dlssd.h}

Vendor docs (`[VENDOR-DOC]`):
- Streamline DLSS-G programming guide: https://github.com/NVIDIA-RTX/Streamline/blob/main/docs/ProgrammingGuideDLSS_G.md
- Streamline issue #77 (IDXGISwapChainProvider / PresentBefore in UE): https://github.com/NVIDIA-RTX/Streamline/issues/77
- NVIDIA UE DLSS-FG (Streamline) Quick Start Guide: https://d29g4g2dyqv443.cloudfront.net/sites/default/files/DLSS_Frame_Generation_Quick_Start_Guide.pdf
- NVIDIA blog, DLSS 3 for UE5: https://developer.nvidia.com/blog/now-available-nvidia-dlss-3-for-unreal-engine-5/
- AMD FSR3 UE plugin guide: https://gpuopen.com/learn/ue-fsr3/
- AMD FSR FG swapchain: https://gpuopen.com/manuals/fsr_sdk/techniques/frame-interpolation-swap-chain/
- NGX programming guide: https://docs.nvidia.com/ngx/latest/programming-guide/index.html
- AMD FSR2 UE plugin guides (velocity cvars/defaults): https://gpuopen.com/learn/ue-fsr2/ , https://gpuopen.com/learn/fsr-2-1-unreal-engine-plugin-part1/
- Epic API docs: https://dev.epicgames.com/documentation/unreal-engine/API/Runtime/Engine/FSceneView , https://docs.unrealengine.com/5.2/en-US/API/Runtime/Engine/FInstancedViewUniformShaderParam-/ClipToPrevClip/ , https://docs.unrealengine.com/5.1/en-US/API/Runtime/D3D12RHI/FD3D12Viewport/Present/ , https://dev.epicgames.com/documentation/en-us/unreal-engine/API/Runtime/Engine/Engine/EVelocityOutputPass__Type , https://docs.unrealengine.com/5.1/en-US/API/Runtime/SlateCore/Rendering/FSlateRenderer/ , https://dev.epicgames.com/documentation/unreal-engine/using-slate-postbuffers-in-unreal-engine

Third-party mods / RE writeups (`[3P-MOD]`):
- praydog, "UEVR: An Exploration of Advanced Game Hacking Techniques": https://praydog.com/reverse-engineering/2023/07/03/uevr.html
- UEVR repo: https://github.com/praydog/UEVR
- OptiScaler: https://github.com/optiscaler/OptiScaler/wiki/OptiFG , https://github.com/optiscaler/OptiScaler/wiki/Unreal-Engine-Tweaks , https://deepwiki.com/optiscaler/OptiScaler
- Nukem9/dlssg-to-fsr3: https://github.com/Nukem9/dlssg-to-fsr3 , issue #37 https://github.com/Nukem9/dlssg-to-fsr3/issues/37
- UE velocity encoding constants (unofficial): https://gist.github.com/elliotttate/d0985ed09167529d7c04ea0c6679ecf6
- DLSSTweaks issue on NGX signed-library loading: https://github.com/emoose/DLSSTweaks/issues/137
