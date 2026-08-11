# DLSS Frame Generation Portability Research — Consolidated Findings

> Reviewed adversarially (see [./research/08-adversarial-review.md](./research/08-adversarial-review.md)); quantitative claims were revised accordingly.

**Subject:** turning this repository's game-specific DLSS-FG retrofit (`dxgi.dll` proxy → `sl.dlss_g`, target: *Beast of Reincarnation*, UE 5.4, D3D12, WinGDK) into a reusable/portable DLSS-FG integration layer. Priority order: Unreal Engine first, other engines second.

**Status:** research complete, architecture not yet designed. This document is the synthesis; the seven detail reports remain the evidence appendices and are the authority wherever this summary is terser than they are.

| # | Report | Scope |
|---|---|---|
| 01 | [./research/01-repo-analysis.md](./research/01-repo-analysis.md) | What this repo actually does, component by component |
| 02 | [./research/02-unreal-rendering.md](./research/02-unreal-rendering.md) | UE rendering architecture, hook surfaces, NGX plugin internals |
| 03 | [./research/03-dlssg-inputs.md](./research/03-dlssg-inputs.md) | The exact DLSS-G runtime input contract (Streamline 2.12.0) |
| 04 | [./research/04-prior-art.md](./research/04-prior-art.md) | OptiScaler, dlssg-to-fsr3, CyberFSR2, Special K, ReShade, UE4SS |
| 05 | [./research/05-generic-injection.md](./research/05-generic-injection.md) | Generic DXGI/D3D injection, coexistence, anti-cheat, WinGDK |
| 06 | [./research/06-ue-versions.md](./research/06-ue-versions.md) | UE version landscape, detection, structure discovery, CVars |
| 07 | [./research/07-engines-candidates.md](./research/07-engines-candidates.md) | Other engines as adapters; concrete UE test candidates |

**Confidence tags** are carried over from the source reports: `CONFIRMED` (read in source or first-party docs) · `HIGH_CONFIDENCE` · `LIKELY` · `SPECULATIVE` · `UNKNOWN`. Where this document summarises several reports into one statement, it carries **the weakest tag involved**. Nothing has been upgraded.

---

## Executive summary

The core concept of this mod — harvest DLSS-FG's inputs from the game's *own* DLSS Super Resolution NGX call and drive `sl.dlss_g` ourselves — is **portable, demonstrated at source level by a third party, and mostly already generic in this codebase**. Roughly 88% of the FG-relevant code here is game-agnostic (`CONFIRMED` for the code inventory, `HIGH_CONFIDENCE` for the bucket boundaries) — but read that as a **share of lines, not a share of effort**: the denominator is dominated by diagnostics, verdict logic and log narration, and the load-bearing number is the other one in §1.3, namely that the actual *mechanism* (`SubmitFromPresent` + `BuildConstants` + `ReadNgxRaw`) is **under 400 lines**. The remaining ~3% GAME_SPECIFIC lines are simultaneously the ones that cost the most debugging time and recur per game and per patch, so a line-share figure inverts the real cost ordering; a port budget must be measured in person-days per port, not in lines. The game-specific surface proper is camera-matrix acquisition: two byte signatures plus one `FSceneView`-layout offset table, already behind an INI escape hatch — with the caveat that on a **non-UE** port the ~9% UNREAL_SPECIFIC bucket becomes work as well (§1.3). The two structurally non-derivable inputs are **camera matrices** and **HUD-less colour** — everything else is either owned by the injector (swapchain, queue, markers, formats), read out of the game's NGX parameter block (depth, motion vectors, MV scale, jitter, subrect, reset), or empirically detectable.

The most important external finding is that **OptiScaler already implements this exact architecture end-to-end** (`FGInput=upscaler` × `FGOutput=dlssg`) and drives real DLSS-G in games with no native FG — *while passing `clipToPrevClip = identity` and a projection matrix fabricated from three INI constants* (`CONFIRMED`, source-level). Two limits on how much that precedent carries, both from §4.2: OptiScaler's mature, years-old field history belongs to its **FSR-FG** output, whereas the `FGOutput=dlssg` path (real `sl.dlss_g` as output) comes out of the v0.9-line FG rewrite and is therefore **source-verified but field-young** (the exact first release of the dlssg output is `UNVERIFIED` — see §9); and OptiScaler's own INI attaches a caveat to the very input mode we share (*"Can be used with any FG Output, but might be imperfect with some. To prevent UI glitching, Hudfix is required."*). "Proven by third parties" is therefore true of the *concept* and of the FSR-FG *output*, not yet of DLSS-G-output breadth. That directly contradicts the natural reading of the Streamline contract, which treats those matrices as mandatory-effective. The honest conclusion is not "matrices don't matter" but "**nobody has measured what they buy**" — see §9.1. This repo is uniquely positioned to answer it, because it has real matrices and a working FG pipeline in the same binary.

For Unreal specifically, the strongest generalisation surface is the NGX call itself: every UE title shipping the **stock** NVIDIA DLSS plugin uses the *same* plugin, whose `NGXD3D12RHI.cpp` is a single code path with fixed conventions (MV scale hardcoded 1.0, dense plugin-generated MV texture, always-HDR flag, reversed-Z, no matrix parameters at all) — uniform across UE 4.26→5.6 (`CONFIRMED` for the code of the **two public plugin copies actually read**, `HIGH_CONFIDENCE` for the version span). The universal quantifier does *not* extend to titles that modified the plugin source or build on NVIDIA's NvRTX branch — developers hold that source and may change it — so non-stock integrations remain `UNVERIFIED` and must be treated as a triage case (stand down or degrade) rather than assumed conformant. Conversely, the RHI level is unreachable: shipped UE is monolithic Shipping with no exported engine symbols, so `FD3D12Viewport::PresentChecked` and `FRHICustomPresent` are not options and DXGI is strictly more portable.

Practical shape of a portable layer: **generic injection + generic present/pacing + a swappable resource-provider tier**, where the provider is "the game's upscaler API" (generalises across engines given DLSS/FSR/XeSS is present) with per-engine camera adapters behind it. Stages that genuinely generalise are worth building as a clean layer; resource *provenance* does not generalise and no injection cleverness changes that. Expect to keep a per-game quirk table anyway: every mature project in this space has one, and this very title already carries **three** quirks in OptiScaler's table — `AlwaysCaptureFSRFGSwapchain` plus `DisableFSR2Inputs` and `DisableFSR3Inputs` (§4.2). Note also what a quirk *is*: each of OptiScaler's 55 quirk flags is a mechanism implemented in its core, added because a game broke. A per-game profile is cheap only when the mechanism it selects already exists; a genuinely new failure mode is core work, not a config line.

---

## 1. Current implementation analysis

Source: [01](./research/01-repo-analysis.md), cross-checked against [02](./research/02-unreal-rendering.md) §1.3 and [03](./research/03-dlssg-inputs.md) §8.

Engine identity is `CONFIRMED` UE 5.4 from two independent places (`streamline.cpp:45` passes `engineVersion "5.4"` with `sl::EngineType::eUnreal`; the reverse-engineered Steam-build proxy does the same). Render API is D3D12 only. One binary, two modes (`.asi` behind a loader, or renamed `dxgi.dll`), selected purely by the module's own filename.

### 1.1 Data flow: Game → UE → hooks → Streamline

```
Game (UE 5.4, D3D12, WinGDK)
 │
 ├── (A) INJECTION — dxgi proxy (static imports resolve to our exports, 16 tail-jump
 │      thunks for undocumented exports, optional ReShade chainload)
 │      OR ASI mode: IAT hooks on kernel32 GetProcAddress / LoadLibrary*
 │      (required because this build resolves D3D12CreateDevice by ORDINAL #101
 │       and NGX entry points dynamically — name/IAT-only would never see them)
 │
 ├── (B) STREAMLINE BRING-UP (lazy, first redirected entry point)
 │      slInit: flags |= eUseDXGIFactoryProxy | eUseFrameBasedResourceTagging
 │                      | eUseManualHooking,  MINUS eAllowOTA | eLoadDownloadedPlugins
 │      featuresToLoad = { DLSS_G, Reflex, PCL }   (NOT DLSS/SR — the game owns that)
 │      identity = eUnreal / "5.4" / own projectId   (or SlApplicationId override)
 │
 ├── (C) DEVICE + QUEUE CAPTURE — three routes, first wins:
 │      1. D3D12CreateDevice hook            (dead on this build)
 │      2. D3D12GetInterface → ID3D12SDKConfiguration1[4] → ID3D12DeviceFactory[9]
 │         (Agility SDK route — this is the one that fires here)
 │      3. swapchain's ID3D12CommandQueue → GetDevice()   (fallback)
 │      → slSetD3DDevice → optional early slDLSSGSetOptions(eOn)
 │
 ├── (D) FACTORY + SWAPCHAIN OWNERSHIP
 │      real factory + slUpgradeInterface; clone factory vtable (idx 10, 15) and
 │      swapchain vtable (idx 8 Present, 22 Present1, 13/39 ResizeBuffers*);
 │      BufferCount raised on a COPY of the desc; optional ALLOW_TEARING
 │
 ├── (E) PER-FRAME CAMERA  (render thread, several times per frame)
 │      safetyhook mid-hook on a pattern-scanned camera routine in the EXE
 │      → reads an FSceneView-like object through hard-coded offsets
 │      → validates (finite, orthonormal 3x3, fovY 10..170, aspect 0.2..5.0)
 │      → LARGEST VIEW OF THE FRAME WINS  ⇒ shadow/reflection views drop out
 │
 ├── (F) PER-FRAME RENDER PAYLOAD  (render thread)
 │      hook on NVSDK_NGX_D3D12_EvaluateFeature:
 │        ReadNgxRaw (SEH) → Depth, MotionVectors, Output, Color, Jitter,
 │                           MV scale, render subrect, Reset
 │        DescribeResource ×3 (GetDesc under SEH) → dims/formats
 │        BuildConstants (sl::Constants incl. clipToPrevClip from cur+prev camera)
 │        stash into PendingFrame (mutex)
 │      → ORIGINAL EvaluateFeature always forwarded, result untouched
 │      → afterwards: tag NGX "Output" as HUDLessColor
 │
 └── (G) PRESENT  (present thread)
        own FG pacer → slGetNewFrameToken(nullptr) → PCL ePresentStart
        → Reflex options (+ slReflexSleep) → eRenderSubmitStart
        → slSetTagForFrame(Depth, MVec, [HUDLess], [null Backbuffer, null UIColorAndAlpha])
        → slSetConstants → slDLSSGSetOptions (EVERY frame while on) → eRenderSubmitEnd
        → ApplyForceVsync → ORIGINAL Present (into SL's proxy swapchain)
        → ePresentEnd [+ slReflexSleep] → ViewState::BeginFrame()  ← real frame boundary
```

Two caveats on the flow as drawn. (i) "Largest view of the frame wins" and "viewport 0 only" both presuppose exactly **one** primary view. A split-screen title presents two equally sized primary views with different cameras, so the filter picks arbitrarily and FG interpolates the whole backbuffer with one camera's constants; instanced-stereo layouts additionally declare `ClipToPrevClip` as a two-element array and break the offset assumption. Neither case is handled, both are rare in the target population, and both are cheaply *detectable* — so the correct treatment is a triage rule (">1 equally sized primary view per frame ⇒ DEGRADED/OFF", instanced stereo ⇒ explicitly unsupported), not silent misuse. (ii) Step (G) sends `slSetTagForFrame` **before** `slSetConstants`; whether that ordering matters at all is **UNKNOWN** (see §9, open question 19) — it is the order this build happens to use, not a demonstrated requirement.

Two facts about this flow deserve emphasis. First, **there is zero UObject/SDK access in the FG data path** — grep-verified across `dlssg.cpp`, `streamline.cpp`, `gfxinit.cpp`, `swapchain.cpp`, `viewstate.cpp`, `memory.cpp`, `dxgiproxy.cpp` (`CONFIRMED`). The Dumper-7 SDK is used only by adjacent game-fix features and by the optional upscaler self-kick. Second, **submission happens from Present, not from the NGX detour**, because DLSS-G reads tags and constants at present time for the frame it is presenting.

### 1.2 Component classification

| # | Component | Classification | Portability note | Conf. |
|---|---|---|---|---|
| 3.1 | dxgi.dll proxy front-end, export thunks, ReShade chainload | RENDER_API_SPECIFIC (DXGI) / GENERIC | Already generic; drop-in for any D3D11/12 Windows game. Only game-derived constant is the INI filename | CONFIRMED |
| 3.2 | Loader/IAT hooks (`GetProcAddress`, `LoadLibrary*`), ordinal→name, module classification | GENERIC (Win32 PE) | Reusable verbatim. Needed because this build resolves by ordinal | CONFIRMED |
| 3.3 | Streamline init (`slInit`, prefs, entry resolution, `slUpgradeInterface`, `slSetD3DDevice`) | NVIDIA_DLSS_SPECIFIC | Only the *identity* triple (engine/engineVersion/projectId or applicationId) is engine-derived → make it config | CONFIRMED |
| 3.4 | Device + command-queue capture (3 routes) | RENDER_API_SPECIFIC; *which route fires* is GAME_SPECIFIC | Already generic by construction — keep all three | CONFIRMED |
| 3.5 | **NGX hooks — the core input source** | NVIDIA_DLSS_SPECIFIC | **Zero game specificity.** Hard precondition: the game must run DLSS-SR through NGX | CONFIRMED |
| 3.6 | Resource tagging (Depth/MVec/HUDLess/UI/Backbuffer, null-tag strategy, self-healing retry) | NVIDIA_DLSS_SPECIFIC + one UNREAL_SPECIFIC consequence | Null-tag + recomposition strategy generalises to any engine that composes UI into the backbuffer (i.e. most) | CONFIRMED |
| 3.7 | **Camera matrices / `sl::Constants`** — pattern-scanned mid-hook + fixed `FSceneView` offsets | **GAME_SPECIFIC** on top of **UNREAL_SPECIFIC** | The only genuinely non-portable component. Needs a per-engine-version pack, not per-game work — *if* offset sharing holds | CONFIRMED (impl) / LIKELY (offsets are UE-5.4-generic) |
| 3.8 | Frame boundary + previous-frame camera, "largest view wins" | GENERIC mechanism, UNREAL_SPECIFIC problem | Already generic; same filter the reference proxy uses | CONFIRMED |
| 3.9 | Swapchain hook (vtable clone, BufferCount, `GetCurrentBackBufferIndex`, ForceVsync/tearing) | RENDER_API_SPECIFIC, one UNREAL_SPECIFIC line | Reusable verbatim for any DXGI game | CONFIRMED |
| 3.10 | Reflex / PCL (`slReflexSetOptions`, `slReflexSleep`, `slPCLSetMarker`) | NVIDIA_DLSS_SPECIFIC | Already generic. The one-sleep-per-frame placement logic is the hard-won part | CONFIRMED |
| 3.11 | Present markers incl. the **marker-only path** for presents with no new evaluate | NVIDIA_DLSS_SPECIFIC, GENERIC insight | Applies to any engine with irregular upscaler cadence | CONFIRMED |
| 3.12 | Own FG frame limiter (waitable timer + spin, presented-rate semantics) | GENERIC | Reusable standalone | CONFIRMED |
| 3.13 | DLSS upgrade path (`nvngx_dlss.dll` override, quality picker, `r.NGX.*`/`r.ScreenPercentage` nudge) | NVIDIA + **UNREAL** + **GAME** | NGX half is engine-agnostic; engine half is CVar-*name*-based hence portable across UE titles; measured per-build behaviour is not | CONFIRMED (impl) / HIGH_CONFIDENCE (the "FG only attaches after game-side feature re-creation" causal claim) |
| 3.14 | Pattern-scan infrastructure (AVX2/SSE2 scanner, IAT hook, rel-addr resolution) | GENERIC | Infrastructure 0% game-specific; the patterns fed to it are 100% | CONFIRMED |
| 3.15 | Config (INI) + ImGui overlay, lazily installed on first F12 | GENERIC | Already generic | CONFIRMED |
| 3.16 | UObject / Dumper-7 SDK access | UNREAL_SPECIFIC plumbing / GAME_SPECIFIC names | **Not required for FG at all.** For a port, replace with a minimal `IConsoleManager`-only bridge | CONFIRMED |

### 1.3 Portability split

~14,700 FG-relevant lines, bucketed (`HIGH_CONFIDENCE` — boundaries inside `dlssg.cpp`/`gfxinit.cpp` are judgement calls because both files mix categories):

| Bucket | Est. lines | Share | Content |
|---|---|---|---|
| GENERIC | ~1,900 | **~13%** | Win32/PE, pattern-scan infra, config, pacer, logging/timing instrumentation |
| RENDER_API_SPECIFIC (DXGI/D3D12) | ~2,600 | **~18%** | `swapchain.*`, `dxgiproxy.cpp`, the DXGI/D3D12 half of `gfxinit.cpp` |
| NVIDIA_DLSS_SPECIFIC (Streamline + NGX) | ~8,400 | **~57%** | `dlssg.*`, `streamline.*`, the NGX halves of `gfxinit.cpp` and `dlssupgrade.*` |
| UNREAL_SPECIFIC | ~1,300 | **~9%** | `viewstate.*`, the UE console-variable bridge, UE half of `dlssupgrade.*` |
| **GAME_SPECIFIC** | **~450** | **~3%** | camera-site resolver, `upscaler.cpp`, the pattern strings |

**Verdict: ~88% of the FG-relevant *lines* are game-agnostic — this is a line count, not an effort estimate.** Three qualifications, all material:

1. **The denominator is diagnostics-dominated.** [01](./research/01-repo-analysis.md) §5: much of `dlssg.cpp` (5,169 lines on its own) is diagnostics, verdict logic, log narration and A/B switches rather than mechanism — including game-branded `[BoR][NGX]` log strings that sit inside the "game-agnostic" NVIDIA bucket. A ratio built on ~14,700 lines of which thousands are narration measures verbosity more than portability.
2. **The load-bearing figure is the small one.** The *mechanism* — `SubmitFromPresent` + `BuildConstants` + `ReadNgxRaw` — is **under 400 lines total**. A portable layer is therefore much smaller than the line counts suggest, and that is the number worth quoting.
3. **Line share inverts the cost ordering.** The ~450 GAME_SPECIFIC lines (camera-site resolver plus patterns) are precisely the part that consumed the most debugging sessions and that recurs per game *and* per patch. An effort metric — person-days per port, classified by cause — would rank them first, not last. Any downstream document that turns this table into a projection of *future* layer sizes is extrapolating, not measuring (cf. §9.11).

### 1.4 The sixteen design lessons worth carrying to any port

Each of these cost at least one debugging session (all `CONFIRMED` as recorded behaviour; #13 and #14 are field measurements on one machine/build).

1. **`slDLSSGSetOptions` must be sent EVERY frame.** `presentCommon` zero-initialises per-present options to `eOff` and fills them via a frame-keyed lookup; a miss silently means off, `DLSSGStatus 0`, no error bit. *This was the single root cause of "nothing generates".* (Note the tension with the vendor doc — §9.9.)
2. **`ePresentStart`/`ePresentEnd` markers plus `slReflexSleep` are mandatory**, with the same frame token as that frame's tags and constants.
3. **Exactly one `slReflexSleep` per frame**, placement dependent on whether a frame limit makes it block (after Present when unlimited; at frame start when it blocks, because a blocking sleep behind Present lets the render thread run an evaluate ahead and desynchronises PCL markers).
4. **Strip `eAllowOTA | eLoadDownloadedPlugins`**, or an older OTA `sl.common` answers the DLSS-G capability queries first (and reported `MultiFrameCountMax = 1`).
5. **Set `eUseFrameBasedResourceTagging` at init time** — `slSetTagForFrame` requires it and it cannot be set later.
6. **Let Streamline own the frame index** (`slGetNewFrameToken(token, nullptr)`); DLSS-G looks constants/tags up by *its own* index.
7. **Tag all four required buffers**, using a null resource for the ones you do not have.
8. **Tag HUDLessColor *after* the original EvaluateFeature** — only then does NGX "Output" hold this frame's image and only then is `eValidUntilPresent` truthful.
9. **Submit from Present, not from the NGX detour.**
10. **Keep the Reflex/PCL chain advancing on presents with no new evaluate** (marker-only path), or `sl.dlss_g` declares Reflex missing and stops interpolating.
11. **Call `IDXGISwapChain3::GetCurrentBackBufferIndex` on Unreal's behalf** — UE never does, and SL reports `eFailGetCurrentBackBufferIndexNotCalled`.
12. **Never raise `BufferCount` above what the game requested** — the value is application-visible and caused an out-of-bounds crash.
13. **`ForceVsync = 1` is the field-proven tearing fix** under FG; G-Sync was fullscreen-only and this game runs windowed. (Conflicts with NVIDIA's `r.vsync 0` guidance — §9.7.)
14. **Own the frame limiter under FG** — the driver limiter blocked 13–16.6 ms/frame regardless of cap value.
15. **`eWarnOutOfVRAM` is a warning, not an error.** Treating it as fatal took the whole feeding pipeline down for a session.
16. **Fail closed everywhere.** Exactly-one-match scans, validated snapshots, one-way error brakes that keep cheap data collection running so the log still shows what the renderer delivers.

### 1.5 Pattern-scan and fixed-offset inventory

Eleven byte-pattern scans exist in the game executable; only two are FG-critical (`CONFIRMED`, full patterns in [01](./research/01-repo-analysis.md) §4.1):

| # | Purpose | Classification | Note |
|---|---|---|---|
| 1–3 | `GObjects`, `AppendString`, `ProcessEvent` (Dumper-7 offsets) | GAME_SPECIFIC | Not on the FG path |
| 4–8 | Resolution readback, aspect-ratio constraint/tick driver, HUD widget, video player | GAME_SPECIFIC | Game-fix features only |
| 9 | `IsDLSSSupported` startup-bug spoof | GAME_SPECIFIC | **Stale since game 1.0.7** — warns and falls back |
| **10** | **Camera site B (primary, FG-critical)** — `movups xmm,[view+0xB08]` (camera world position), known-good RVA `0x2698223` | **GAME_SPECIFIC** | Every ModR/M byte wildcarded, base register decoded at runtime, disp8 wildcarded; exactly-one-match gate |
| **11** | **Camera site A (fallback, FG-critical)** — `movsd xmm,[view+0x4F0]` (first ViewMatrix element), RVA `0x26980af` | **GAME_SPECIFIC** | Same mitigations; INI override `CameraSiteOverride = <hex-rva>:<register>` |

Hard-coded view-object offsets (UNREAL_SPECIFIC layout, verified live and cross-checked against the Steam build):

| Offset | Meaning |
|---|---|
| `+0x1AF9` | `uint8` gate flag; `!= 0` selects substruct `+0xBC90`, `== 0` selects `+0x370` |
| `+0x25D0` | `FIntRect` (render resolution) |
| `+0xB08` | 3 × `double` camera world position |
| `+0x370` / `+0xBC90` | `FViewMatrices` substructure (4 × `FMatrix44d`, 128 B each) |
| sub `+0x080` | projection **without** TAA jitter → `cameraViewToClip` |
| sub `+0x180` | view matrix, world→view, orthonormal 3×3 |
| total span | `0xBE90`, probed with `VirtualQuery` + SEH-guarded copy |

COM vtable indices are read off headers, not guessed: `IDXGIFactory::CreateSwapChain` 10, `IDXGIFactory2::CreateSwapChainForHwnd` 15, `IDXGISwapChain::Present` 8 / `ResizeBuffers` 13, `IDXGISwapChain1::Present1` 22, `IDXGISwapChain3::ResizeBuffers1` 39, `ID3D12DeviceFactory::CreateDevice` 9, `ID3D12SDKConfiguration1::CreateDeviceFactory` 4. Independently corroborated for slots 10 and 15 by both OptiScaler and ReShade ([05](./research/05-generic-injection.md) §2.2, `CONFIRMED`).

---

## 2. DLSS-FG input contract

Source: [03](./research/03-dlssg-inputs.md), verified against Streamline SDK 2.12.0 (the repo's vendored headers are byte-identical to the SDK). Note the structural limitation on all of this: **`sl.dlss_g`'s source is not published** — the plugin is binary-only. The strongest independent evidence for what it actually consumes is which values it forwards to NGX, reverse-engineered by `dlssg-to-fsr3`.

### 2.1 Tagged resources and structural requirements

| Input | FG requirement | Tag / API | D3D12-generic source | UE-generic source |
|---|---|---|---|---|
| Backbuffer | mandatory, **auto-intercepted**, never tagged (tag only to declare a subrect, with a null pointer) | `kBufferTypeBackbuffer` (53) | swapchain interception — very high reliability | same |
| Depth | **mandatory** | `kBufferTypeDepth` (0) | game's upscaler hook (`NVSDK_NGX_Parameter_Depth`); else DSV heuristics (guessy) | `SceneTextures.Depth`, reversed-Z with infinite far ⇒ `depthInverted = eTrue` |
| Motion vectors | **mandatory**, must be **dense** (camera + object motion) | `kBufferTypeMotionVectors` (1) | game's upscaler hook (`MotionVectors` + `MV_Scale` + subrect). **Not derivable from D3D12 state** | the plugin's combined MV texture (see §3.2) |
| HUD-less colour | optional, **quality-critical** | `kBufferTypeHUDLessColor` (2) | snapshot post-processed scene colour before UI pass | `r.Streamline.TagSceneColorWithoutHUD` (default **true**) |
| UI alpha (1 ch, preferred) | optional; if both UI tags present, **only `UIAlpha` is used** | `kBufferTypeUIAlpha` (69) | **synthesizable**: copy backbuffer alpha before Present, iff the title writes UI alpha | backbuffer-alpha extraction + `r.Streamline.ClearSceneColorAlpha` |
| UI colour+alpha (4 ch, premultiplied) | optional; **required** for fullscreen-menu detection | `kBufferTypeUIColorAndAlpha` (23) | as above | as above; broken with `DrawText`, fine with UMG |
| Bidirectional distortion field | optional; only for strong post-process distortion | `kBufferTypeBidirectionalDistortionField` (50) | skip unless the title has lens distortion | — |
| **Dynamic resolution (DRS)** | **mandatory whenever the game actually runs DRS**: set `DLSSGFlags::eDynamicResolutionEnabled` *only* while DRS is active, pass `dynamicResWidth/Height` as a **fixed middle** resolution (*"changing it can glitch the frame rate"*), keep the colour target fixed, and per-resource `Extent`s become **compulsory** | `DLSSGOptions` flags + extents on `slSetTagForFrame` | **empirically observable** — watch the upscaler's render subrect for variance across N frames ([03](./research/03-dlssg-inputs.md) §3.21) | UE5 titles routinely run dynamic resolution (both TSR-DRS and DLSS-DRS exist), so assume it is present until measured |
| Common constants | **mandatory, every frame, exactly once** | `slSetConstants` | §2.2 | §2.2 |
| Frame token | **mandatory** | `slGetNewFrameToken` | injector-owned | — |
| Viewport handle | **mandatory** — use `0` | `sl::ViewportHandle` | injector-owned | matches `r.Streamline.ViewIdOverride` default |
| Reflex + PCL | **mandatory (hard runtime gate)** | `slReflexSetOptions`/`slReflexSleep`/`slPCLSetMarker` | injector-owned for present markers; sim markers need a game-loop anchor | plugin-driven |
| `ID3D12Device::CreateCommandQueue` hook | **mandatory** per NVIDIA | manual-hooking list | injector-owned | — |
| Swapchain hooks (`CreateSwapChain*`, `Present`, `Present1`, `GetBuffer`, `ResizeBuffers`, `ResizeBuffers1`, `GetCurrentBackBufferIndex`, `SetFullscreenState`) | **mandatory** per NVIDIA | manual-hooking list | injector-owned | — |
| Exposure | **not an FG input** (no tag, no NGX param) | — | — | — |
| Frame delta-time / timing | **not an input** — FG owns pacing | — | — | — |
| Optical flow | **internally generated** (HW OFA / interop) | — | — | — |

All `CONFIRMED` except the synthesis techniques marked as such. Critically: **SL derives nothing in `sl::Constants` for you.** `slSetConstants` runs one validator, once per process (`SL_RUN_ONCE`), that only emits warnings. The only behavioural fallback is temporal/viewport: missing constants for the presented frame index ⇒ SL silently reuses the **last-set** constants with a single `SL_LOG_ERROR_ONCE`; missing viewport ⇒ falls back to viewport 0, then `eNotFound` → `eFailCommonConstantsInvalid` (pink overlay). Constants ring buffer depth is 3 frames; `MAX_FRAMES_IN_FLIGHT = 6`.

**Consequence of the DRS row for a portable layer** (`CONFIRMED` for the requirement, `LIKELY` for the failure mode): a design that carries a single per-frame subrect and no DRS mode state does not fail *gracefully* on a DRS title — it feeds `sl.dlss_g` varying subrects with the DRS flag unset, which the FG guide describes as a glitch recipe. Either model DRS explicitly (flag + fixed middle resolution + per-resource extents) or make **detected subrect variance a stand-down reason**, and put DRS on the triage checklist alongside the environment gates of §2.4 (HAGS on, HDR format, Win10 20H1+, driver minimum) — a verdict that ignores those is not a verdict.

### 2.2 `sl::Constants` — mandatory / optional / reconstructible

| Field | Verdict for FG | D3D12-generic source | UE-generic source | Conf. |
|---|---|---|---|---|
| `cameraViewToClip` | **Mandatory-effective.** Forwarded to NGX as `DLSSG.CameraViewToClip`; near/far/vFOV are *derived from it* in preference to the scalars | engine hook (not reconstructible from upscaler params) | un-jittered projection (`GetProjectionNoAAMatrix`) | LIKELY→HIGH_CONFIDENCE |
| `clipToPrevClip` | **Mandatory-effective.** The camera-motion channel; the FG "Dynamic Objects" debug view requires FG to know camera motion analytically | reconstruct from two frames of camera data via `sl_matrix_helpers.h` | as above, across frames | HIGH_CONFIDENCE |
| `prevClipToClip` | Mandatory per header; exactly `inverse(clipToPrevClip)`. Whether `sl.dlss_g` reads it: **UNKNOWN** (no NGX param) | derived | derived | CONFIRMED (contract) / UNKNOWN (consumption) |
| `clipToCameraView` | Mandatory per header; `inverse(cameraViewToClip)` | derived | derived | CONFIRMED (contract) |
| `jitterOffset` | Mandatory-effective **if** `motionVectorsJittered == eTrue`; forwarded as `DLSSG.JitterOffsetX/Y`. Always set it (validator) | upscaler hook (`Jitter_Offset_X/Y`) | `View.TemporalJitterPixels` | HIGH_CONFIDENCE |
| `mvecScale` | **Hard mandatory.** `[-1,1]`⇒{1,1}; pixel space⇒{1/w,1/h}; else custom | upscaler `MV_Scale_X/Y` **divided by MV texture dims** + GPU magnitude reduction as cross-check | `1/viewRect.Size` × cvar | CONFIRMED |
| `depthInverted` | **Hard mandatory, must be exact** | **empirically detectable** (reversed-Z ⇒ far≈0) or upscaler flags | always true on D3D UE | CONFIRMED |
| `motionVectorsDilated`, `motionVectorsJittered` | Mandatory-effective, forwarded 1:1 | upscaler feature flags — **do not infer what the game already told you** | plugin cvar state | CONFIRMED |
| `reset` | Mandatory-effective; ASCD partially covers omissions | upscaler `Reset` param | `bReset` | CONFIRMED |
| `orthographicProjection` | Forwarded; when true, matrix-based near/far/FOV derivation is skipped. Set `eFalse` | — | — | CONFIRMED |
| `cameraNear`, `cameraFar` | **Needed but tolerant** — fallback only. NVIDIA's own UE plugin hardcodes `0.01` / `75000.0` with the note *"does not need to match corresponding value used by engine"* | derive from `cameraViewToClip`, or hardcode | plugin defaults | CONFIRMED |
| `cameraFOV` | Same tolerance class. Titles disagree on degrees vs radians (header says radians) | derive from matrix | `View` FOV | HIGH_CONFIDENCE |
| `cameraAspectRatio` | Validated; **no evidence of FG consumption** | swapchain | view rect | UNKNOWN / low risk |
| `cameraPos/Up/Right/Fwd` | **Mandatory for ASCD only** — `[right\|up\|fwd]` must be orthonormal or **ASCD disables itself entirely** and log-spams every frame. No NGX param | engine hook | `ViewOrigin` + `GetInvViewMatrix()` rows | CONFIRMED |
| `cameraMotionIncluded` | Set `eTrue` and supply dense MVs. FG has **no** camera-motion reconstruction (SR does; FG shows no evidence of it) | — | — | HIGH_CONFIDENCE |
| `motionVectors3D` | Validated, no NGX param. Set `eFalse` | — | — | UNKNOWN / low risk |
| `motionVectorsInvalidValue` | Only required if `cameraMotionIncluded == eFalse` — skip it | — | — | CONFIRMED |
| `cameraPinholeOffset` | Documented optional but *is* validated → set `{0,0}` | — | — | CONFIRMED |
| `minRelativeLinearDepthObjectSeparation` | Explicitly optional (default 40.0) | — | — | CONFIRMED |
| `renderingGameFrames` | **Doc bug** — referenced by two guides, does not exist in 2.12.0 headers | — | — | CONFIRMED |

Practical guidance: fill *every* field (one memset + ~20 assignments), because the validator's warnings are the only feedback channel and `eFailCommonConstantsInvalid` is coarse. Matrices must be **row-major and jitter-free**. Reconstruction from two consecutive frames is the *intended* path — SL ships `recalculateCameraMatrices()` for exactly this — but NVIDIA labels its own previous-frame storage `// DO NOT USE THIS IN ANYTHING PROPER` because the statics make it single-viewport-only. The six named failure modes of naive reconstruction (all `HIGH_CONFIDENCE`): static-previous-state ⇒ single-viewport only; frame-pairing skew; jitter contamination; UE's **translated-world-space trap** (`PreViewTranslation` changes every frame, so composing frame N's translated view matrix with N-1's double-counts camera translation); first-frame/discontinuity garbage requiring `reset = eTrue`; and handedness errors that produce an *orthonormal but wrong* matrix — the nastiest case, because ASCD passes and there is no diagnostic at all.

### 2.3 Reflex / PCL and marker requirements

- **Hard gate**: `DLSSGStatus::eFailReflexNotDetectedAtRuntime` — *"Reflex must be turned on when DLSS-G is on"*; FG paints a **pink overlay** (`CONFIRMED`).
- *"It is required for sl.reflex to be integrated in the host application. Any existing regular Reflex SDK integration (not using Streamline) cannot be used by DLSS-G"* (`CONFIRMED`). A game shipping NVAPI-Reflex does **not** satisfy FG.
- `sl.pcl` is a separate feature (all GPUs/drivers) and must be integrated too. `slReflexSetOptions` at least once even with `eOff`; `slReflexSleep` **every frame regardless of mode**; markers **always**.
- **`ePresentStart` is the load-bearing marker**: `sl.reflex` publishes `kMarkerPresentFrame` from it, which is how `sl.dlss_g` maps the `Present()` it intercepts to a frame index. Wrong id ⇒ *"Unable to find 'common' constants for frame N … using last set for frame M"* ⇒ silent stale-camera interpolation (judder, wrong-direction warping, ghost trails). **This frame-index/token correspondence is the single hardest correctness requirement of the whole integration.**
- Note the built-in escape hatch: with `EngineType::eUnity`, `eRenderSubmitEnd` substitutes for `ePresentStart` — useful precedent for an injector that cannot reach the app's present boundary cleanly.
- Simulation markers (`eSimulationStart/End`) seed Reflex's timing history and the driver's pacing loop. Missing them degrades **latency and pacing** and breaks Reflex QA; **no evidence** that they break interpolation *correctness* (`HIGH_CONFIDENCE`). Exact state in this repo (`CONFIRMED`, `src/dlssg.cpp:4091–4097`): the simulation pair is sent **only on the marker-only path** and deliberately *not* on the real frame path, which opens its frame with `eRenderSubmitStart/End` and has never sent a simulation pair — "the asymmetry is the experiment". So on the load-bearing path they are unimplemented, and the marker-only variant is **experimental, not field-proven**; a port must not copy it as an established step.
- Minimum viable per-frame sequence: `slGetNewFrameToken` → `eSimulationStart` → `slReflexSleep` → `eSimulationEnd` → `eRenderSubmitStart/End` → **`ePresentStart` with the token whose constants/tags describe this frame** → `Present()` → `ePresentEnd`.

### 2.4 Streamline integration discipline

| Requirement | Detail | Conf. |
|---|---|---|
| `slInit` timing | Before any DXGI/D3D/VK call; for manual hooking, before any hookable call could fire | CONFIRMED |
| `featuresToLoad` | `kFeatureDLSS_G` **and** `kFeatureReflex` (`sl.pcl`, `sl.common` implicit) | CONFIRMED |
| Identity | `applicationId` (NVIDIA-issued) **or** `engine` + `engineVersion` | CONFIRMED |
| `eUseDXGIFactoryProxy` | *"can help with 3rd party overlays which are NOT integrated with the host application but rather operate via injection"* — **this flag is the injector-friendly mode** | CONFIRMED |
| `eUseFrameBasedResourceTagging` | Required for `slSetTagForFrame`; init-time only; old and new tagging APIs **cannot be mixed** | CONFIRMED |
| `eDisableCLStateTracking` | **On by default** ⇒ *you* restore command-list state | CONFIRMED |
| Manual hooking | You must route the full mandatory hook list yourself; use `slUpgradeInterface` for proxies and `slGetNativeInterface` everywhere else. **New in 2.10/2.12: you must ensure `presentCommon()` runs every frame** or you get incorrect behaviour and memory growth across resizes | CONFIRMED |
| Tag lifecycles | `eValidUntilPresent` (start here for all FG inputs), `eValidUntilEvaluate`, `eOnlyValidNow` (SL **copies** ⇒ VRAM cost). SL holds a reference until you set a null tag | CONFIRMED |
| Tag states | Must be the state valid *when SL uses it* (at Present for FG). SL transitions tagged resources itself; the host must not | CONFIRMED |
| Null tags | Set **all** tags to null pointers whenever content may be invalid (loading, paused, menu, video) | CONFIRMED |
| `slDLSSGSetOptions` | Tagging + loading does **not** enable FG. Takes effect in the next `Present` after it; call on the presenting thread. Never set `eRequestVRAMEstimate` per frame. `eRetainResourcesWhenOff` strongly recommended | CONFIRMED |
| Thread safety | `slGetNewFrameToken`, `slDLSSGSetOptions`, `slDLSSGGetState` are **not** thread-safe | CONFIRMED |
| Turn FG off | When paused / loading / in menus / around any window, resolution or fullscreen transition (else **deadlock risk**); re-create the swapchain on every on↔off transition | CONFIRMED |
| Multi-viewport | Supported, tags per viewport, all must write the **same backbuffer**; **multiple swapchains not supported**. Use viewport 0 and nothing else | CONFIRMED |
| Environment | Win10 20H1+ **and Hardware-accelerated GPU Scheduling ON**, else `eErrorOSDisabledHWS` | CONFIRMED |
| HDR | UINT10/RGB10 + HDR10/BT.2100 only; **FP16 + scRGB is not supported** ⇒ `eFailHDRFormatNotSupported` | CONFIRMED |
| VSync | Supported since SL 2.11, **D3D12 only**, `SyncInterval` 0 or 1; requires IFLIP or expect high latency; unsupported with `eDynamic` | CONFIRMED |
| Extra queue | FG creates its own graphics command queue to present asynchronously; **`Present` is executed asynchronously and returns the "last known error"** | CONFIRMED |

### 2.5 Multi-frame generation

**MFG does not change the input contract** — `CONFIRMED (header/changelog contract)` / `UNKNOWN (behaviour of newer binaries)`. The header and changelog evidence is solid and the tag applies to *that*: every change since SL 2.2.0 is additive on paper — same tags, same constants, same Reflex requirement. What it cannot cover is that `sl.dlss_g` is **binary-only and unpublished**, so whether the 4.x binaries (Flip Metering on RTX 50, pacing changes) preserve the *behaviour* the sixteen field lessons of §1.4 encode — notably lesson 1 (options every frame) and lesson 14 (own limiter) — is open. This mod vendors SL 2.12.0 with OTA disabled, which pins the risk but does not remove it: any payload bump re-opens the question of who re-validates the sixteen lessons across N supported games (§8, maintenance load). What you add is (a) query `numFramesToGenerateMax` before setting `numFramesToGenerate`; (b) for `DLSSGMode::eDynamic` check `bIsDynamicMFGSupported` (driver ≥ 595.41, D3D12 only) and set `dynamicTargetFrameRate`; (c) accept that `numFramesToGenerate` is ignored in `eDynamic`; (d) VSync is unsupported in `eDynamic`. Max multiplier is **6×** (5 generated + 1 real). On low-Hz displays, latency grows badly: 60 Hz unsafe above 4×, 75 Hz above 5×.

### 2.6 Diagnostics that work in production builds

- `slDLSSGGetState().status` every frame (without the VRAM estimate flag); any non-`eOk` ⇒ pink overlay.
- **DLSS-FG indicator text**: `HKLM\SOFTWARE\NVIDIA Corporation\Global\NGXCore` → `DLSSG_IndicatorText = 2` shows FG state, **ASCD status** (`Enabled` / `Disabled` / `Disabled (Invalid Input Data)`) and the VSync decision. Production-safe.
- `sl.imgui` buffer visualizer (FG is the only plugin supporting it): the **"Dynamic Objects"** view is the single best validator of `clipToPrevClip` and `mvecScale` correctness — camera-induced motion must be **black**.
- `Preferences::logMessageCallback` is the only channel where the constants validator and tag errors surface.
- NVIDIA FrameView ≥ 16.1: measure `MsBetweenDisplayChange`, **never** `MsBetweenPresents`.

---

## 3. Unreal Engine integration surfaces

Sources: [02](./research/02-unreal-rendering.md), [06](./research/06-ue-versions.md). Important caveat: Epic's GitHub is access-gated, so UE-5.4 source could not be read directly; engine quotes come from a public UE 4.22 mirror and from public copies of NVIDIA's UE plugin. Claims that depend on UE5-specific behaviour verified only against UE4 are downgraded to `LIKELY` in the source report.

### 3.1 NGX call uniformity — the strongest generalisation surface in the stack

Every UE game shipping the **stock** NVIDIA-authored DLSS plugin uses the *same* plugin (`Plugins/DLSS`, modules `DLSS`, `DLSSBlueprint`, `DLSSUtility`, `NGXRHI`, `NGXD3D12RHI`, …), and the D3D12 evaluate is a single code path in `NGXD3D12RHI.cpp` (`CONFIRMED`, source-read — for the **two public plugin copies** listed in §10; the uniformity claim across *all* shipped UE DLSS titles is `HIGH_CONFIDENCE` at best, and modified plugins or NvRTX-branch builds are `UNVERIFIED`, see §9). Invariants across stock-plugin UE DLSS titles:

| Property | Value | Conf. |
|---|---|---|
| Eval entry point | `NGX_D3D12_EVALUATE_DLSS_EXT` → `NVSDK_NGX_D3D12_EvaluateFeature_C` | CONFIRMED |
| `InMVScaleX/Y` | hardcoded **1.0, 1.0** | CONFIRMED |
| MV units | **pixels** of the MV texture's own viewport, y-flipped and negated | CONFIRMED |
| MV texture | **plugin-generated, dense** `RWTexture2D<float2>`, *not* the raw UE velocity GBuffer | CONFIRMED |
| MV resolution | **output res** when `r.NGX.DLSS.DilateMotionVectors = 1` (default), input res when 0 | CONFIRMED |
| `MVLowRes` flag | set iff `!bHighResolutionMotionVectors` | CONFIRMED |
| `DepthInverted` flag | from `ERHIZBuffer::IsInverted` ⇒ effectively **always set on D3D** | CONFIRMED |
| `IsHDR` flag | **always** set | CONFIRMED |
| `InJitterOffsetX/Y` | `View.TemporalJitterPixels` verbatim | CONFIRMED |
| `InMVSubrectBase` | hardcoded `(0,0)` | CONFIRMED |
| **Camera matrices** | **none — the DLSS-SR NGX ABI has no matrix parameters at all** | CONFIRMED |

That last row is the structural reason this mod needs a second data source: DLSS-SR is a pure image-space consumer of (colour, depth, MV, jitter), so camera constants *cannot* come from the NGX hook by construction. It is not a limitation of the implementation.

Interception in practice: the plugin **statically links** `nvsdk_ngx_s.lib`/`nvsdk_ngx_d.lib`, so `NVSDK_NGX_D3D12_EvaluateFeature` is not an IAT-hookable import (`CONFIRMED` for the lib list, `HIGH_CONFIDENCE` for the consequence). Realistic interception points, in order of portability: (1) replace/proxy `nvngx.dll`/`_nvngx.dll` — OptiScaler's route, needs the NVIDIA signature-check bypass; (2) replace the app-local `nvngx_dlss.dll` snippet — also signature-checked; (3) hook the statically-linked stub in the game binary by pattern (this repo's route: least portable of the three but needs no registry change).

### 3.2 The `VelocityCombine` finding — why the NGX tap beats the engine buffers

NVIDIA's plugin runs its own `VelocityCombine.usf` pass before the evaluate. For every *static* pixel it computes forward: `PrevClip = ThisClip * View.ClipToPrevClip; mv_pixels = -(ThisClip.xy - PrevClip.xy/PrevClip.w) * (0.5,-0.5) * ViewportSize`, with the dilated path additionally doing a 4-tap depth cross and requiring `HAS_INVERTED_Z_BUFFER` (`#else #error Fix me!`). Consequences (`CONFIRMED` unless noted):

1. The `MotionVectors` resource observed at the NGX hook in any UE DLSS game is **NVIDIA's own combined texture** — dense (camera motion already reconstructed from depth), decoded (no UE sqrt encoding), `float2`, pixel units, negated with a y-flip, at output resolution by default.
2. All the UE-specific pain is therefore **already handled inside the game's own plugin** before you see it: `PF_G16R16` vs UE5 format changes, encode/decode constants, `r.VelocityOutputPass`, static-geometry holes, half-res.
3. The convention is stable across UE versions **because the plugin, not the engine, defines it**. Per-title differences reduce to plugin version, `DilateMotionVectors`, `AutoExposure`, sharpness, quality — all readable from the NGX parameter block itself (`HIGH_CONFIDENCE`).
4. Residual quality risk you cannot remove from outside: **World-Position-Offset materials on static meshes do not reliably emit velocity** (AMD ships an engine patch specifically for this), so vegetation/animated-opaque pixels propagate into the combined MV texture as camera-only motion (`HIGH_CONFIDENCE`).

Corollary that kills the "generic UE renderer-internals path": velocity rendering is **demand-driven**. With `r.AntiAliasingMethod = 0/1/2` and motion blur off there is no guarantee the velocity pass runs at all. A generic layer wanting MVs from the engine must *force* velocity output via CVars from outside the process and still inherits the WPO holes (`HIGH_CONFIDENCE`). If the game already runs native DLSS-SR, the MV problem is solved for you.

### 3.3 Camera-matrix options, ranked

| Rank | Option | Version independence | Cost | Verdict | Conf. |
|---|---|---|---|---|---|
| 1 | **Numerically recover `clipToPrevClip` from MV + depth + jitter** (invert `VelocityCombine`; over-determined linear least-squares, RANSAC to reject dynamic pixels) | **Total** — no scanning, no symbols, no struct layout | one small compute pass + tiny readback, or CPU solve on a subsampled grid | Report 02's top recommendation; degrades gracefully (bad fit ⇒ identity/last-good). But see §9.1 — if identity already works, this may be solving a non-problem | SPECULATIVE (derivation is sound; unverified) |
| 2 | **UEVR-style string-anchored discovery of the `FSceneView` constructor**, read `FSceneViewInitOptions` | 4.8 → 5.x with two scalar variants | disassembler (Capstone/bddisasm), optional emulator, exhaustive branch-following | Highest fidelity; UEVR is the existence proof across UE 4.8–5.4 | CONFIRMED (technique) / HIGH_CONFIDENCE (span) |
| 3 | **Read the View uniform buffer** rather than the CPU struct (`ClipToPrevClip` is a `VIEW_UNIFORM_BUFFER_MEMBER_TABLE` member; the plugin binds it on the same command list immediately before the evaluate) | Offsets *within* the buffer still version-dependent | descriptor-heap / root-signature interpretation, plus disambiguating main vs shadow vs editor views | Plausible, less code than (2), riskier | LIKELY feasible / SPECULATIVE in detail |
| 4 | **Opportunistic**: if the game already ships `sl.interposer` + `sl.dlss_g`, hook `slSetConstants` and take the matrices directly | Total | small | Good bonus, useless as a base (such games already have FG) | HIGH_CONFIDENCE |
| 5 | Derive from NGX parameters | — | — | **Not available**: UE's DLSS plugin sets no optional NGX matrix params | CONFIRMED |
| 6 | Reconstruct `clipToPrevClip` from motion vectors alone | — | — | **Not viable** — MVs are what FG warps *with* | CONFIRMED |
| — | **Fixed offsets into `FSceneView` with no content validation** (current approach, minus its validation) | — | — | **Do not rely on** — breaks on any minor bump and possibly on same-version rebuilds | HIGH_CONFIDENCE |

Open and decision-relevant: whether DLSS-G tolerates an *approximate* `cameraViewToClip` while `clipToPrevClip` is exact is **UNKNOWN**, and it decides whether option 1 alone suffices.

### 3.4 The `FSceneView` constructor / `FSceneViewInitOptions` approach

UEVR/UESDK locates the constructor by scanning for the wide string `L"r.TranslucentSortPolicy"`, taking displacement references, and then **exhaustively disassembling up to 1000 instructions across all code paths** per candidate looking for a `rip`-relative displacement pointing at data equal to `L"vr.InstancedStereo"` — comparing the *pointed-to bytes*, not the address, because modular builds put the string in a different DLL. Among confirmed candidates it picks the one with the most inbound calls (`CONFIRMED`, source-read). The code documents drift it survived: UE moved the `vr.InstancedStereo` reference into its own function at some point.

Crucially, UESDK does **not** model `FSceneView` members. It models the constructor's *argument*:

```cpp
template <typename T> struct FSceneViewProjectionDataT : FSceneViewInitOptionsBase {
    glm::vec<3, T> view_origin;
    __declspec(align(16)) glm::mat<4,4,T> view_rotation_matrix;
    __declspec(align(16)) glm::mat<4,4,T> projection_matrix;
    int32_t view_rect[4];
    int32_t constrained_view_rect[4];
};
using FSceneViewInitOptionsUE4 = FSceneViewInitOptionsT<float>;
using FSceneViewInitOptionsUE5 = FSceneViewInitOptionsT<double>;   // LWC
```

Two consequences, both `HIGH_CONFIDENCE`: the *leading field order* (view origin, view-rotation matrix, projection matrix, view rect, constrained view rect) is **stable from ~4.8 to 5.x** — UEVR's own comment says the "skip the first 0x80 bytes" heuristic "holds true as far back as 4.8"; and **only the scalar type changes**, so two variants suffice. So the camera data itself is the most stable thing in the whole renderer. Even so, UEVR does not hardcode the *trailing* offsets — it probes the live object from `+0x80` to `+0x200` for the first slot holding a pointer to a valid vtable, with an explicit UE5 fallback because *"On UE5, the FSceneViewFamily has a virtual destructor instead of a normal one"*. That last detail is the best cautionary datum in report 06: **a heuristic correct on every UE4 build silently changes meaning at UE5**, and only the fallback saved it.

Recommended shape for this repo: *(anchor discovery) → (float/double selection by decoding for MOVSD/ADDSD, not by version number) → (offset table keyed by detected family) → (content validation)*. Cheap invariants that catch a wrong table instantly and cost nothing: reversed-Z projection shape (`[3][3]==0`, `[2][3]==±1`), rotation rows unit-length, `view_rect ⊆ swapchain`, `view_origin` finite. Refuse to enable FG rather than feed DLSS-G garbage.

### 3.5 CVar access — the safest UE dependency available

`HIGH stability.` Two independent projects converge on the same anchors, which is strong evidence: patternsleuth's `ConsoleManagerSingleton` uses `L"r.DumpingMovie"` / `L"vr.pixeldensity"`; UESDK's `FConsoleManager::get()` uses `L"r.DumpingMovie"`, `L"vr.pixeldensity"`, `L"Current detail mode;"` (`CONFIRMED`, both source-read). Recipe: scan the `Core` module for the anchor → `find_function_start_with_call` on the xref → `exhaustive_decode` ~20 instructions stepping over CALLs, collecting `rip`-relative displacements to pointer-to-readable-pointer → the **most-referenced** such global is `IConsoleManager**`.

Reading/writing: `FConsoleManager`'s first member after the vtable is the CVar map (a `TMap<FString, IConsoleObject*>` sparse array, 32 B/element, case-insensitive linear search — `HIGH_CONFIDENCE` stable 4.x–5.x). `IConsoleObject`'s first four virtuals are fixed; everything past that must be **dynamically scanned** — UESDK finds the `AsCommand`/`AsVariable` stubs by matching `xor eax,eax; ret` and then **emulates** each following vtable entry with bdshemu to find which tail-calls into the destructor, deriving `set`/`get_int`/`get_float` indices with no version table at all. Copy its guard on `TConsoleVariableData<T>::set()` writing both `values[0]` and `values[1]` (game-thread + render-thread copies) with a vtable check ("Prevented corruption of memory"). Residual risks: the singleton must exist (don't scan before engine init); `Set` respects `SetBy` priority so a value already set by scalability ini / device profile / command line is silently ignored; must run on the game thread; obfuscated builds make the string scan "insanely slow".

Actionable for this repo: **migrate `r.ScreenPercentage` and the `r.NGX.*` nudge off UObjects onto direct `IConsoleManager` access.** That removes the last UObject dependency from both features and with it the resolvers that fail most often in the wild.

CVars plausibly useful to an FG layer: `r.VelocityOutputPass` (5.0+) / `r.BasePassOutputsVelocity` (≤4.27) for MV completeness; `r.Velocity.ForceOutput`, `r.Velocity.EnableVertexDeformation`, `r.BasePassForceOutputsVelocity`; `r.AntiAliasingMethod` (5.0+); `r.ScreenPercentage`; `r.NGX.*` (4.26+, incl. `DilateMotionVectors`); **`r.Streamline.DLSSG.Enable` — presence of this CVar is the single best runtime signal the game already has native FG, so stand down**; `r.vsync`, `t.MaxFPS`, `rhi.SyncInterval`, `r.GTSyncType`, `r.OneFrameThreadLag`. Once `IConsoleManager` is resolved, enumerate the live map by prefix (`r.ngx.` / `r.streamline.`) rather than trusting DLL names or string scans — it proves the CVars were actually *registered*.

### 3.6 Version families

| Family | Versions | Character | Verdict for a portable FG layer |
|---|---|---|---|
| F0 | 4.8 – 4.21 | no RDG, legacy GNames, float world, DX11, no DLSS ever | out of scope |
| F1 | 4.22 – 4.24 | RDG appears, FNamePool at 4.23, still `UProperty`, no official DLSS | out of scope |
| F2 | 4.25 – 4.27 | `FProperty`, RDG mature, **DLSS-SR plugin from 4.26**, TAA/TAAU only, **DX11 default**, float matrices | the one UE4 family worth considering; 4.27 is by far the most-shipped UE4 minor |
| F3 | 5.0 – 5.2 | **LWC/double matrices**, TSR default, `r.VelocityOutputPass`, **DX12 default**; 5.0/5.1 have *no* stock FG plugin | **first family where FG injection is realistic** |
| F4 | **5.3 – 5.6** | same double world; renderer tightened; internal render-thread structs keep changing shape between minors | **our target family (5.4)**. Fixed `FSceneView` offsets are a **per-minor** commitment here |
| F5 | 5.7, 5.8-dev | Epic still moving core structs | unknown until sampled |

`HIGH_CONFIDENCE` for the grouping. **The single hard split is float vs double (LWC at 5.0)** — the only break that changes the *stride* of the structures we touch. Note that optional compile-time flags (`WITH_CASE_PRESERVING_NAME`, `FNAME_OUTLINE_NUMBER`) cut *across* versions and are indistinguishable from version breaks to a reverse-engineer, which is why Dumper-7 ships a fully working generic dumper with **no version detection whatsoever** — the strongest possible evidence that feature probing beats version lookup.

### 3.7 Auto-detection of engine version and layout

Five mechanisms, ranked:

1. **PE VersionInfo** (`GetFileVersionInfo`) — cheapest, do it first, but publishers routinely overwrite it with the *game's* version. Use as a hint, never the authority (`LIKELY`).
2. **`FEngineVersion` immediate-store AOB** — what UE4SS actually uses: ~34 patterns matching `mov dword [reg+disp], imm32` where the immediate is `major | (minor<<16)` (`CONFIRMED`). Measured on UE4SS's published 1373-game corpus: `EngineVersion` failed on **32 titles ≈ 2.3%**; whole-resolver-set failure rises again at 4.27 (9.4%), 5.0 (13.1%), 5.2 (10.7%), 5.4 (22%, 9-game sample) — i.e. exactly where large custom-built AAA titles live.
3. **Branch-name strings** (`"++UE5+Release-5.4"`), found via the signature cluster of three trivial `BuildSettings` accessors (`CONFIRMED`). **Custom builds show up exactly here** — a studio on a private branch gets `main-CL-89524`, which should immediately downgrade confidence in any hardcoded offset table.
4. **Feature probing instead of version numbers** — Dumper-7 asks the game's own reflection data whether `FVector::X` is a `DoubleProperty`; UEVR decodes `CalculateStereoViewOffset` looking for scalar-double SSE instructions (`MOVSD`/`ADDSD`). **This is the technique to copy**: it answers the only question we care about (float or double matrices?) without trusting a version number, and it degrades gracefully on custom branches.
5. **On-disk artefacts**: `nvngx_dlss.dll` ⇒ SR; `nvngx_dlssg.dll` ⇒ FG; `nvngx_dlssd.dll` ⇒ Ray Reconstruction; `sl.interposer.dll` + `sl.dlss_g.dll` ⇒ Streamline path. Cheap and reliable; do it first (`HIGH_CONFIDENCE` on names, `LIKELY` on paths).

**Ship the three-tier structure UE4SS ships**: auto-detect → user version/offset override → per-game config directory. Auto-detection alone is not a shippable plan; the last ~3% is exactly the AAA custom builds anyone would actually want FG on.

### 3.8 NVIDIA plugin landscape (the 4.26 / 5.2 boundaries)

- **DLSS Super Resolution**: earliest *mainline* UE plugin is **UE 4.26** (announced 2021-02-11). Before that, only NVIDIA's NvRTX engine branch, i.e. a custom engine build. Current plugin drops (8.2.0) target **UE 5.2–5.6** and no longer target UE4 at all (`CONFIRMED` / `HIGH_CONFIDENCE`).
- **DLSS Frame Generation** ships as the separate Streamline-based plugin (`StreamlineCore`) and is effectively **UE 5.2+**: *"Only the 5.2 version of DLSS contains the Streamline/Frame Generation plugin"*, and *"For prior versions of Unreal, you must build from the source and modify your source code with a small patch"* — with dedicated branches for 4.27, 5.0, 5.1 (`CONFIRMED`). **So DLSS-FG needed engine-side hooks UE only grew in 5.2** — a hard datapoint that FG is not expressible purely as a plugin on older UE.
- The engine hook is a swapchain-provider modular feature: Streamline's UE integration registers a DXGI `PresentBefore` hook through **`IDXGISwapChainProvider`** during `StartupModule()`. Streamline issue #77 reports this happening even with `r.Streamline.Load.DLSSG=0`, hanging the GPU during Bink startup movies — **direct evidence that early Present hooking is genuinely dangerous** (`CONFIRMED`).
- NVIDIA's UE HUD-less path is an `ISceneViewExtension`: `r.Streamline.TagSceneColorWithoutHUD` (default true) plus `r.Streamline.ClearSceneColorAlpha` (default true) so UMG's alpha writes are the only alpha in the frame, and the UI buffer is obtained by **extracting backbuffer alpha right before Present** (`r.Streamline.TagUIColorAlpha`). **This is directly transplantable to an injector** — synthesize UI-alpha from the final backbuffer's alpha, iff the title's UI writes alpha.
- Independent confirmation of the shape from AMD: the FSR3 UE plugin implements *"a proxy swap chain class that implements the `IDXGISwapChain` interface"*, with two UI strategies — Slate Redraw (force Slate to re-render onto the interpolated frame, zeroing delta-time) and UI Extraction (*"compare the pre-UI and post-UI frame contents"*). **Two IHVs independently converging on "proxy `IDXGISwapChain` + differencing/redraw for UI" is strong evidence that swapchain-level proxying is the right layer, and that HUD-less is the hard part** (`HIGH_CONFIDENCE`).
- **Consequence for path selection:** the engine-version axis and the "does the game already have FG" axis are nearly the same axis. UE ≤ 4.27 ⇒ no native FG worth detecting. UE 5.2+ ⇒ native FG *possible*, so detect and stand down rather than stacking two frame generators.

Addressable-market shape (`LIKELY`, derived from a biased corpus proxy of 1373 titles: UE4 ≈ 1180, UE5 ≈ 275): bucket (a) UE4+DX11 without DLSS is the largest by count but largely unreachable; (b) UE4+SR without FG is small (only possible from 4.26 and FG needs DX12); **(c) UE5 + DX12 + native DLSS-SR + no native FG is the injection target**, including all of 5.0/5.1; (d) UE5 with native FG needs nothing from us; **(e) UE5 + DX12 + TSR *only* (no DLSS-SR at all) is an explicitly excluded bucket** — a TSR-only title makes no NGX call, so Tier A has no source of depth or motion vectors by construction (§5, Variant C: MVs are not heuristically discoverable, the central negative result of the survey), and it fails the scope gate. Counting TSR-only titles in (c) would inflate the addressable market by exactly the titles the gate excludes; §7 notes independently that "UE5 + TSR, no DLSS at all" has no verified candidate. This target sits in (c). Supporting F3+F4 covers essentially the whole addressable market; extending to F2 adds the float variant, the DX11 problem and the `r.BasePassOutputsVelocity` era at once, for a much smaller payoff.

**Competing first-party route — why this is not automatically a market at all.** NVIDIA **Smooth Motion** is driver-level frame generation for DX11/DX12 titles *without* native FG, introduced with the RTX 50 series and since enabled for RTX 40 as well (`LIKELY`; press coverage 2025/26, no first-party spec read in this pass). That is the same value proposition as this project — retrofit FG where none exists — aimed at the same hardware population this project is already restricted to (the Reflex gate implies RTX 40+). It does not read the game's depth or motion vectors, so a quality advantage from real MV/depth via the SR tap is plausible — but plausible is not measured, and if it is the product argument then it has to *be* the product argument: **the E1 matrix experiment of §9.1 should carry a third arm (Smooth Motion on the same scene)**, and the honest framing of bucket (c) is "titles where a driver-level interpolator is already available and we must beat it on quality", not "titles with no FG". `Lossless Scaling` (LSFG) and AMD **AFMF** are the two further data points in the same class (§4.1).

---

## 4. Prior art

Sources: [04](./research/04-prior-art.md), with supporting detail from [05](./research/05-generic-injection.md) and [07](./research/07-engines-candidates.md). All projects cloned and read at source level unless stated.

### 4.1 Project table

| Project | URL | Active | Licence | Engines / APIs | Where it taps | Per-game special cases |
|---|---|---|---|---|---|---|
| **OptiScaler** | github.com/optiscaler/OptiScaler | HEAD `a2b3418`, **2026-08-10** | **GPL-3.0** | engine-agnostic; D3D11/12/VK upscaling, **FG is D3D12-only** | game's own upscaler call (`FGInput=upscaler`) + generic resource tracking | **55 quirk flags, ~228 exe patterns (~190 titles), 306 INI settings**; 1–4 typical, 6 worst |
| **dlssg-to-fsr3** (Nukem9) | github.com/Nukem9/dlssg-to-fsr3 | HEAD `0e253f6`, 2025-03-16 | **GPL-3.0** | any engine **with native DLSS-FG**; D3D12 + Vulkan | standardized `DLSSG.*` NGX params (replaces `nvngx_dlssg.dll`) | **3 total** |
| **DLSS Enabler** | github.com/artur-graniszewski/DLSS-Enabler | HEAD `c67224e`, 2025-09-06 | MIT repo, **no source published** | requires native DLSS-FG | packaging around Nukem + fakenvapi + proxies | n/a |
| **fakenvapi** | github.com/FakeMichau/fakenvapi | HEAD `c39271a`, 2026-04-24; merged into OptiScaler | **MIT** | any; Reflex translation | fake `nvapi64.dll` → AntiLag 2 / LatencyFlex / XeLL | n/a |
| **CyberFSR2** | github.com/PotatoOfDoom/CyberFSR2 | **abandoned**, 2023-09-05 | **MIT** | Cyberpunk, RDR2, DL2; D3D12 | `nvngx.dll` replacement + **AOB-scanned engine camera struct** | **1 per game, hard-coded** |
| **Special K** | github.com/SpecialKO/SpecialK | HEAD `d83c5de`, 2026-08-01 | **GPL-3.0** | generic DXGI/present/pacing | proxy DLL or global CBT-hook injection | **32 per-game plugin `.cpp` files** + per-exe INI profiles |
| **ReShade** | github.com/crosire/reshade | HEAD `aae2b7e`, 2026-08-08 | **BSD-3-Clause** | generic; D3D9–12, OpenGL, VK | proxy/export/vtable hooks; `generic_depth` addon | **8 `[DEPTH]` config keys** + manual override |
| **RE-UE4SS** | github.com/UE4SS-RE/RE-UE4SS | HEAD `1c1a149`, 2026-08-08 | **MIT** | UE memory introspection (no render hooks) | AOB scanning via patternsleuth | **28 engine-version tables × ~455 offsets, 27 vtable tables, 34 per-game overrides**; **~12% of titles fail AOB scan outright** |
| **UEVR / UESDK** | github.com/praydog/UEVR | active | MIT-adjacent | UE 4.8–5.4 | string-anchored discovery + emulation | version-free by construction |
| **REFramework** | github.com/praydog/REFramework | active | permissive | all RE Engine; D3D11+D3D12 | REVM reflection + own D3D hooks | n/a |
| PureDark / Uniscaler | — | — | **closed source, paid** | per-game DLLs | NGX tap (reported) | per-game by construction |
| **LukeFZ** | — | active | **closed source**; individual mods (incl. the Lies of P FG mod) are distributed **free**, others paywalled | per-game DLLs | NGX tap (reported); the Lies of P mod replaces **FSR2** inputs | per-game by construction. Usable only as a **black-box** output/pacing reference, never as an implementation reference |
| **NVIDIA Smooth Motion** (S3, driver-level) | — | shipping | proprietary driver feature | any DX11/DX12 title, **no game integration at all**; Vulkan added later | driver, post-swapchain | none — but it needs nothing from the game either. RTX 50 at launch, since enabled for RTX 40 (`LIKELY`, press-sourced) |
| **Lossless Scaling** (LSFG) (S3) | store.steampowered.com | active | commercial, closed | API-agnostic, window/swapchain capture | post-hoc frame interpolation on the presented image | the commercially most successful FG-injection product; **quality baseline and competitor**, also an unwrap-chain concern (§9, question 9) |
| **AMD AFMF** (S3, driver-level) | — | shipping | proprietary driver feature | any DX11/DX12 title | driver, post-swapchain | third data point in the driver-level class; not NVIDIA-hardware-relevant but shows the direction of travel |

### 4.2 OptiScaler as proof of the core concept

> **OptiScaler already implements our exact core concept, end to end, and can drive real NVIDIA DLSS-G (`sl.dlss_g`) from inputs harvested out of the game's own upscaler call — in games with no native DLSS-FG support.** (`CONFIRMED`, source-level)

**How much field weight that precedent carries — read the two axes separately.** OptiScaler's mature, years-tested configuration is OptiFG with the **FSR-FG output**; the `FGOutput=dlssg` path that matches *our* architecture comes out of the large FG rewrite in the v0.9 line (2026; press described the FG settings as a major rewrite). The identity matrix is verified in source (`OptiScaler/framegen/dlssg/DLSSG_Dx12.cpp:468–480`), but **code existence is not breadth of field history**, and the exact first release of the dlssg output could not be established (shallow clone; `UNVERIFIED`, see §9). Honest split: *concept `FGInput=upscaler`* — broadly field-proven, with the FSR-FG output; *`FGOutput=dlssg`* — source-verified, field-young. OptiScaler's own INI attaches a caveat to `FGInput=upscaler` itself: *"Can be used with any FG Output, but might be imperfect with some. To prevent UI glitching, Hudfix is required."* That is directly relevant to the "run FG without HUD-less colour" fallback: it does run, but with UI glitching conceded by the reference implementation — so treat HUD-less-off as a *degraded* mode, not a safe default (cf. §4.4 on `HUDFix=auto` defaulting to false, and §8).

Its config exposes an orthogonal **FG Input × FG Output** matrix; `FGInput=upscaler` × `FGOutput=dlssg` is this architecture. Mechanism in order: inject as `dxgi.dll` (or one of 8 other names); hook `LoadLibrary*` and **return its own `HMODULE`** when the game asks for `nvngx.dll`, so its exported `NVSDK_NGX_*` surface becomes the game's NGX provider; intercept `EvaluateFeature` and read `MotionVectors`, `Depth`, `Output`, `MV_Scale_X/Y`, `Jitter_Offset_X/Y`, `Reset` plus the feature's own `LowResMV`/`DepthInverted`/`JitteredMV`/`IsHdr` flags; load its **own** `sl.interposer.dll` + `sl.dlss_g` + `nvngx_dlssg.dll` (whether OptiScaler *redistributes* those NVIDIA binaries or expects the **user** to supply them is `UNVERIFIED` — its INI says *"requires streamline dlls inside 'OptiScaler/streamline' folder + nvngx_dlssg.dll"*, which reads like user provisioning; no release artefact was checked. This matters for our own redistribution question, §8); patch `sl.dlss_g`'s plugin JSON; create the swapchain through Streamline with `ALLOW_TEARING`; per frame fabricate `sl::Constants`, `slSetConstants`, `slSetTagForFrame`, `slDLSSGSetOptions(eOn)`, `slReflexSetOptions(eLowLatency)`.

Point-by-point comparison with this repo (all `CONFIRMED`):

| Concern | OptiScaler | Implication here |
|---|---|---|
| Owning the NGX entry point | exports the whole `NVSDK_NGX_*` surface; hands back own HMODULE for `nvngx.dll` | same trick works from a `dxgi.dll` proxy |
| MVs / depth | same NGX params, tried with **both** typed and `void**` getters | copy the double-`Get` idiom (handles games that stored the pointer with the wrong-typed setter) |
| Scale | `mvecScale = gameMvScale / mvTextureDim` | formula is load-bearing — get it exactly right |
| Semantics | read from the feature's own flags | **do not infer what the game already told you** |
| **Camera** | **no engine hook.** near/far/vFOV from `FSR.*` NGX keys **or INI constants (60°, 0.1, 10000)**; `XMMatrixPerspectiveFovRH`; **`clipToPrevClip` = identity**; canonical camera basis | the `FSceneView` hook is an *upgrade*, not a prerequisite |
| Buffer lifetime | explicit 5-state validity enum (`ValidNow` / `UntilPresent` / `ValidButMakeCopy` / `JustTrackCmdlist` / `UntilPresentFromDispatch`); depth/MV usually tagged **in place, not copied** | their enum is the right decomposition |
| Resource states | **6 INI-overridable barrier states + 2 UE-specific quirks** | never hard-code the "before" state in UE |
| Swapchain | Streamline-created, `ALLOW_TEARING`; **`beastofreincarnation` needs three quirks** — `AlwaysCaptureFSRFGSwapchain`, `DisableFSR2Inputs`, `DisableFSR3Inputs` (`Quirks.h:113`) | this exact title is already a known swapchain edge case *and* a known **input-autodetection** edge case: the two `DisableFSR*Inputs` flags exist to switch whole input-detection subsystems off, i.e. generic input autodetection produces **false positives** on UE titles. Any design that gates inputs per frame by validity heuristics inherits that failure class (§4.4, category vi) |
| Degradation | bails cleanly when depth or velocity is missing for a frame ("skipping") | copy |

And the ancestor's cautionary tale: **CyberFSR2 did per-game AOB camera scanning and the successor abandoned it.** `ViewMatrixHook.cpp` is one bespoke pointer chain per game (Dying Light 2 needed a five-level chain across two modules plus an `extraFOV` addend), carrying the author's own `//TODO check for different executable versions`. The fourth mode, `ViewMethod::Config`, is the INI fallback — **and that is the mode OptiScaler kept when it dropped everything else.**

### 4.3 The four immediately actionable OptiScaler findings

**(1) The `sl.dlss_g` plugin-JSON patches** — the most directly reusable trick in the whole survey. OptiScaler hooks `sl.dlss_g`'s `slOnPluginLoad` and rewrites the plugin's JSON config before Streamline parses it (`CONFIRMED`):

```
configJson["hooks"].clear();                        // stop DLSSG installing its own swapchain hooks
configJson["exclusive_hooks"].clear();
configJson["external"]["feature"]["tags"].clear();  // "We handle the DLSSG resources"
configJson["vsync"]["supported"]        = true;     // defeat eVSyncOffRequired
configJson["external"]["hws"]["required"] = false;  // defeat eHardwareSchedulingRequired (HAGS)
```

It additionally spoofs the reported GPU architecture (`spoofArch(arch, sl::kFeatureDLSS_G)`) around `slOnPluginLoad`, and for Vulkan clears required extensions/features and zeroes required queue counts. There is also a full Streamline-1.x compatibility path. **This is the concrete list of gates a portable layer will hit.**

**(2) Return our own `HMODULE` for `nvngx.dll`** from a hooked `LoadLibrary*` (kernel32/kernelbase/**ntdll `LdrLoadDll`**, selectable per game via the `DontUseNtDllHooks` / `KernelBaseHooks` quirks), so a single proxy file serves as DXGI proxy *and* NGX implementation.

**(3) `mvecScale = gameMvScale / mvTextureDim`** and the double-typed `Get` on NGX parameters — two tiny, load-bearing details.

**(4) The projection-matrix decomposition from dlssg-to-fsr3** (the exact inverse of OptiScaler's fabrication): recover near/far/vFOV from the matrix, `near = d/c`, `far = d/(c+1)` (sign-branched on `e`), `vFOV = 2·atan(1/b)`, swap near/far if depth is inverted. Its fallback comments are instructive about real-world data quality: identity matrices from RTX Remix titles are rejected; `DLSSG.CameraFOV` is *"degrees in some games, radians in others — who knows"* so anything `> 10.0` is treated as degrees; `CameraFar == 0` means an infinite far plane and is nudged to `near+1`.

Also worth lifting: dlssg-to-fsr3's **UE `sl.interposer.dll` search list** (`sl.interposer.dll`, `Engine/Plugins/Streamline/…`, `Engine/Plugins/Runtime/Nvidia/Streamline/…`, `…/StreamlineCore/…`, `streamline/…`) and its **OTA plugin-path normalisation** (`…/NGX/models/dlssg/versions/…` → logical name) — any layer keying off Streamline module *filenames* will silently break after a driver OTA update. And Special K's DRS route to FG settings (`NGX_DLSS_FG_OVERRIDE_ID`, `NGX_DLSSG_MULTI_FRAME_COUNT_ID (0x104D6667)`, values 1…15) is a control path that bypasses Streamline entirely — worth knowing as an alternative to `slDLSSGSetOptions(numFramesToGenerate=…)`.

### 4.4 Quirk quantification — per-game cost is a function of how far below the API you reach

| Project | Scope | Quirk volume | Per title |
|---|---|---|---|
| dlssg-to-fsr3 | consumes standardized `DLSSG.*` | **3 total** | ~0 |
| CyberFSR2 | AOB camera scan | 3 hard-coded games + INI fallback | 1 signature set, breaks per patch |
| **OptiScaler** | universal input/output matrix + generic buffer discovery | **55 flags, ~228 exe patterns, 306 INI settings** | **1–4 typical, 6 worst** |
| Special K | generic DXGI/present/flip/pacing | **32 per-game plugin TUs** + per-exe INI | 1 TU for the hard ones |
| ReShade `generic_depth` | generic depth discovery | **8 `[DEPTH]` keys** + manual override | 0–2 knobs |
| UE4SS | UE memory introspection | **28 version tables × ~455 offsets, 27 vtable tables, 34 per-game overrides** | ~455 offsets/version; **~12% of titles fail AOB scan** |

**What a "quirk table" actually costs.** Each of OptiScaler's 55 flags is a **mechanism implemented in the core**, added after a game broke; the ~190 title entries only *select* among mechanisms that already exist. So the OptiScaler precedent does not support an "a new title needs INI only" expectation — it supports "an INI line suffices *iff* the mechanism it needs is already implemented, and the mechanism inventory grew to 55 over years". Two further reasons to keep that expectation modest: this very title needs three quirks (§4.2), and in our own target family the discovery failure rate is highest — UE4SS's resolver set fails on **22% of a 9-title UE 5.4 sample** (~12% AOB failure overall, 34 per-game overrides; §3.7). A port that lands on a signature or offset override has left INI-only territory by definition. Any exit criterion built on this should therefore be phrased as *"profile = INI where the needed mechanism exists; every new mechanism is core work and gets counted"*, and validated on a sample large enough to mean something (two successes out of three attempts is fully compatible with a true success rate of 50%).

The quirks cluster in six recurring categories, and this project should expect to hit four of them: (i) spoofing side-effects (~90 `DisableDxgiSpoofing` entries); (ii) HUD-less/HUDfix failures (~20 `DisableHudfix`); **(iii) resource-barrier assumptions, specifically UE** — `DontUseUnrealMVBarriers` / `DontUseUnrealColorBarriers` exist because **8 named UE titles crash on upscaler init with OptiScaler's barrier assumptions**, and OptiScaler exposes six user-tunable `*ResourceBarrier` overrides with the comment *"For UE engine games on AMD, set MotionVector to 8 (UNORDERED_ACCESS)"*; (iv) swapchain lifecycle (`DoNotPreserveFGSwapChain`, `AlwaysCaptureFSRFGSwapchain`, `NoFSRFGFirstSwapchain`, `DisableResizeSkip`); (v) which loader hook survives anti-tamper; **(vi) input-detection false positives** — `DisableFSR2Inputs` / `DisableFSR3Inputs` exist because generic *input autodetection* misfires on UE titles, and this very game carries both (`Quirks.h:113`, `CONFIRMED`). Our own design gates inputs per frame on validity heuristics and therefore inherits exactly this class: a heuristic that wrongly accepts or wrongly rejects an input produces either garbage or a silent stand-down, with no vendor error bit either way. **The single most actionable UE-specific warning in the whole survey: the `D3D12_RESOURCE_STATES` of buffers handed to us through the NGX parameter block are not reliably what the API implies, they differ in UE, and any transition we perform must treat the "before" state as configurable, not assumed.**

Realistic expectation: taking inputs only from the DLSS-SR call and bringing our own Streamline should land near the dlssg-to-fsr3 end for *input-format* quirks, but categories (iii), (iv), (v) and (vi) remain — and neither (iv) nor (vi) is hypothetical, since this title already needs `AlwaysCaptureFSRFGSwapchain` *and* both `DisableFSR*Inputs` flags.

One further honest recalibration: **`HUDFix=auto` defaults to false in OptiScaler**, with the comment *"Might cause crashes, especially with Async"*. In its default configuration OptiFG interpolates the **final, HUD-included** image and accepts HUD ghosting. The ~3200-line ResTrack/Hudfix machinery is opt-in and still disabled for ~20 games. HUD-less capture is not a solved problem even in the most mature project surveyed.

### 4.5 Licence cautions

| Project | Licence | Code reuse |
|---|---|---|
| fakenvapi, CyberFSR2, RE-UE4SS | **MIT** | **Yes, freely** |
| ReShade | **BSD-3-Clause** | **Yes**, with attribution + no-endorsement (verify per file; some `deps/` differ) |
| **OptiScaler, dlssg-to-fsr3, Special K** | **GPL-3.0** | **No** — copying forces GPL-3.0 on this whole mod. **Concepts only** |
| DLSS Enabler | MIT repo, no source | n/a |
| PureDark / LukeFZ / Uniscaler | **closed source** (some LukeFZ mods are distributed free of charge; source is still not available) | no — black-box observation only |

The three projects whose architecture is being followed most closely are all GPL-3.0. API call sequences, parameter names (`DLSSG.*`, `NVSDK_NGX_Parameter_*`, `sl::kBufferType*`) and documented protocol facts are not the expressive parts; **the state machines, magic numbers and quirk tables are.** Reimplement from observed behaviour and public API docs; do not transcribe. If their FG backend is ever wanted, the clean route is loading their DLL as a separate component, not vendoring source. The permissively-licensed projects are where code can actually be lifted: ReShade for depth heuristics, UE4SS for signature handling, CyberFSR2 for the AOB `GetOffsetFromInstruction` primitive, fakenvapi for Reflex satisfaction.

**This table covers only third-party open-source licences. The vendor side is unanalysed and is tracked as an open question in §8 ("Legal / distribution") and §9** — the mod redistributes seven NVIDIA binaries, and the Streamline *source* being MIT says nothing about the NGX components shipped alongside it.

### 4.6 The REFramework `sl.dlss_g` coexistence hook — implement this regardless of any port

`CONFIRMED`, source-read ([07](./research/07-engines-candidates.md) §A.2.1). REFramework registers an `LdrRegisterDllNotification` callback and, when `sl.dlss_g.dll` loads, string-scans **inside that DLL** for `"linkSwapchainToCmdQueue"` → displacement reference → function start → installs a hook on Streamline's internal `linkSwapchainToCmdQueue`. In the hook body, *before* calling the original, it does `on_reset()` + `unhook()` ("Needed to prevent a crash due to resources hanging around" / "Removes all vtable hooks"), lets Streamline create its proxy swapchain, then **immediately re-hooks** rather than waiting for its hook monitor to notice the hooks died.

**Lesson:** when DLSS-G activates it re-creates/proxies the swapchain, silently invalidating every existing Present/ResizeBuffers vtable hook. Any overlay, HUD-less capture or frame limiter held across FG activation breaks unless you do exactly this dance — and this repo's `dxgi` proxy sits in the same blast radius. Corroborating hygiene from the same file: REFramework temporarily **restores the original bytes of `D3D12CreateDevice`** before creating its dummy device, explicitly "to allow compatibility with ReShade and other overlays that hook it".

---

## 5. Generic hook paths evaluated

Four candidate levels for where a portable layer should attach. Verdicts follow the evidence in [02](./research/02-unreal-rendering.md) §1.3/§8, [05](./research/05-generic-injection.md) §2, and [06](./research/06-ue-versions.md) §3.

### Variant A — UE-level (engine structures and functions)

**Verdict: acceptable only as an optional, degradable enhancement for camera data; never as the primary dependency.**

Shipped Win64 UE games are built **Monolithic Shipping**: all engine modules are statically linked into one `.exe` and symbols are stripped. `FD3D12Viewport::PresentChecked`, `FD3D12DynamicRHI::*`, `FSceneRenderer::*`, `FSlateRHIRenderer::*` have no exports and no PDB (`HIGH_CONFIDENCE`). praydog's own writeup falls back to hardcoded vtable indices from PDB dumps only "in extreme cases" and warns those dumps diverge from shipped code due to *"compiler optimizations, obfuscation, and other factors such as adjustments made by the game developers"* (`CONFIRMED`). `FSceneView` stability is additionally broken three ways: the **LWC break at 5.0** (sizes *and* semantics of nearly every matrix field), the **instanced-stereo array variant** (`ClipToPrevClip` declared `TInstancedType[2]`), and **member churn every minor release**. Fixed offsets are the weakest link in the current design.

What *is* usable at this level: UE's **reflection data** (`GUObjectArray`/`FName`/`UClass` are data, discoverable by string anchors — UEVR spans 4.8–5.4), **CVar names as string anchors**, and the `FSceneView` **constructor** with content-validated probing (§3.4). Useful for settings/detection/optional camera; useless for render data.

### Variant B — RHI-level (`FD3D12Viewport::PresentChecked`, `FRHICustomPresent`)

**Verdict: unreachable. Do not use.** [02](./research/02-unreal-rendering.md) is explicit: the engine functions are not exported and have no symbols in a retail build, and `FRHICustomPresent` — while a genuine first-class engine-sanctioned Present interception point — **can only be installed from inside the process via engine API**, which is useless to a proxy DLL without symbols (`HIGH_CONFIDENCE`). The layer-by-layer table rates RHI portability "**very low**", version dependence "high", break risk "high", auto-detection effort "high". Hooking `IDXGISwapChain::Present` via the COM vtable is *strictly* more portable: the vtable slot is an OS/ABI contract, the engine function is a moving target per build. Everything an RHI hook would give you is available one layer down.

### Variant C — DXGI / D3D12-level (COM vtables, swapchain, queues, descriptor heaps)

**Verdict: the correct primary layer for presentation, pacing and plumbing — and the *only* layer for the FG half. Not sufficient for semantics.**

DXGI portability is rated "**very high**" — an OS contract, zero version dependence, very low break risk, low auto-detection effort — and it is the layer **both NVIDIA and AMD chose for FG** (`HIGH_CONFIDENCE`). NVIDIA's own mandatory hook list for DLSS-G is short and entirely at this level (`CreateSwapChain*`, `Present`, `Present1`, `GetBuffer`, `ResizeBuffers`, `ResizeBuffers1`, `GetCurrentBackBufferIndex`, `SetFullscreenState`, `ID3D12Device::CreateCommandQueue`). The queue↔swapchain association problem is cleaner than its reputation for the early-injection case: `QueryInterface` for `ID3D12CommandQueue` on the `IUnknown` DXGI receives succeeds, and `cq->GetDevice()` yields the device — one hook gives you both, with no device wrapping (`CONFIRMED`). Failure of that QI cleanly identifies D3D11.

Real caveats, all evidenced: the `IUnknown` **may be somebody else's proxy**, so an **unwrap chain** against at least Streamline (`{ADEC44E2-61F0-45C3-AD9F-1B37379284FF}`, or public `slGetNativeInterface`) and ReShade (`{7F2C9A11-3B4E-4D6A-812F-5E9CD37A1B42}`) is mandatory — described in [05](./research/05-generic-injection.md) as the single most valuable finding of that section; `ResizeBuffers1` takes a **per-back-buffer array** of present queues, so detect it and disable FG rather than guessing; **dummy swapchains must be filtered** (known dummy window classes, 176×1 for AMD OpenGL interop, 1×1 `ScimitarEngineWindowClass` for Ubisoft, or `(usage & RENDER_TARGET_OUTPUT) == 0`); and `DXGI_USAGE` is legitimately zero on at least one shipping title, so even the most generic layer in existence needs a per-title quirks table.

What this layer **cannot** give you is semantics. Depth is discoverable heuristically (ReShade's `generic_depth`: 1509 lines, vertices-unless-indirect-then-drawcalls scoring, aspect gate at ±0.1 with 0.5×–1.85× dimension tolerance, copy-before-clear with a clear-index selector, **8 config keys plus a manual UI override**). **Motion vectors are not** — and this is the most important negative result in the survey: OptiScaler, the most aggressive generic FG injector in existence, with a full D3D12 descriptor-heap tracker (2239 lines, 16-way sharded with `_mm_pause` spinlocks and cache-line padding), **does not discover MVs or depth heuristically at all.** Its tracker exists *exclusively* for HUD-less colour; depth and velocity always come from the intercepted upscaler call. The reasons are structural: the format space is not discriminating (`R16G16_FLOAT` is also normals, packed BRDF, SSR, half-res temporal), depth has a privileged *binding slot* that MVs lack, and the semantics DLSS-G requires (dilated? jittered? 3D? low-res? scale? invalid-value sentinel?) are not recoverable from a texture descriptor — guessing the scale wrong does not degrade the image, it produces garbage.

### Variant D — Hybrid: DXGI/D3D12 for presentation + NGX(DLSS-SR) tap for data + optional engine adapter for camera

**Verdict: this is the recommended architecture, and it is what this repo already is.**

The NGX layer is rated "**very high** portability for UE specifically" — one NVIDIA plugin, one code path, fixed conventions, low version dependence (plugin-version, not engine-version), and *everything you need is in the NGX parameter block itself* (`HIGH_CONFIDENCE`). Combining it with DXGI gives two tiers:

- **Tier A (required, portable):** DXGI proxy for swapchain/present/pacing + NGX interception for depth, MV, jitter, MV scale, subrect, reset, exposure and the HUD-less candidate. Both engine-version-independent. Gate the whole mod on "game has native DLSS-SR and D3D12", exactly as OptiFG does.
- **Tier B (optional, degradable):** camera constants. **Never a hard requirement.** Ship a Tier-A-only fallback (fabricated projection + identity reprojection, per §4.2) so a UE version bump degrades quality rather than crashing.

Empirical precedent for the whole shape: OptiScaler's stated OptiFG requirement is *"an active upscaler (FSR2, DLSS, or XeSS) to function as input source"* — not a specific engine. And the counter-example proves the point: dlssg-to-fsr3 replaces the DLSS-**G** side instead, therefore only works in games that already ship DLSS-FG, and its UE track record is poor (issue #37 lists Returnal, Remnant 2, Robocop, Lords of the Fallen, Atomic Heart, Hogwarts Legacy as non-functional, blamed on per-title plugin-folder layout differences and EAC flagging the proxy `dbghelp.dll`).

**The strategic conclusion from [05](./research/05-generic-injection.md) §8, stated bluntly:** loader, presentation capture and pacing genuinely generalise and are worth building as a clean reusable layer. **Resource provenance does not, and no amount of injection cleverness changes that.** A realistic "generic" product is *"generic injection + generic pacing + a per-engine or per-upscaler-API resource provider"* — and the per-engine providers are where the ongoing cost lives. "Engine-agnostic" realistically means "agnostic about *injection*, not agnostic about *MV provenance*".

---

## 6. Other engines

Source: [07](./research/07-engines-candidates.md). The industry has converged on three structurally different strategies, and which one an engine admits decides the adapter cost: **S1** NGX/SR-input tap (this project; PureDark) requires native DLSS-SR; **S2** native-FG translation (Nukem) requires native DLSS-FG and is therefore a *negative control* for our goal; **S3** blind/post-hoc FG needs only a swapchain and is quality-limited — this is OptiFG's default, and also where the driver-level and third-party interpolators live (NVIDIA Smooth Motion, Lossless Scaling, AMD AFMF; §4.1), which is why S3 is simultaneously the weakest technique and our strongest competition.

| Engine | Native DLSS-SR | Native FG | API | FG-mod prior art | Core reuse | Verdict |
|---|---|---|---|---|---|---|
| **Ubisoft Anvil** (AC Mirage) | HIGH_CONFIDENCE yes | **no** | LIKELY DX12 | **CONFIRMED** PureDark FG mod | **~75–80%** | **Best next adapter for our technique** |
| **Snowdrop** (Avatar FoP) | **CONFIRMED** (SR 3.5.10) | **CONFIRMED no** | DX12 | **CONFIRMED** PureDark FG mod | **~75–80%** | **Best next adapter for our technique** |
| **RE Engine** | yes (later titles) | via `via.render.UpscalingInterface.DLSSInterface.**DLSSGEnable**` — a reflection-settable bool (**CONFIRMED** from source) | DX11 **and** DX12, per title | REFramework + PureDark upscaler mods | ~5% if DLSSG compiled in; ~70–75% if SR-only; ~20% if DX11 | **Highest strategic value, lowest technical validation** — "porting" is largely replaced by setting a boolean |
| **REDengine 4** (CP2077, W3 NG) | CONFIRMED, flagship | **CONFIRMED native MFG** (SL ≥ 2.7.2) | DX12 | CyberFSR2 was *born* here — the historical origin of the nvngx-impersonation technique | ~75% in principle | **Best A/B laboratory / permanent regression rig.** Nothing to inject |
| **Unity HDRP** | CONFIRMED, **HDRP-only** (12.0 / Unity 2021.2) | no | DX11, DX12 **and** VK — per game, not per engine | none credible for arbitrary shipped Unity | ~70% (DX12 HDRP), ~20% (DX11 HDRP) | Not next: **high game count, terrible hit rate** |
| **Unity BiRP / URP** | **no official DLSS** for the shipped-game era | no | mostly DX11 | community effort went to *creating* SR for developers (`FSR3Unity`), not injecting | ~25% | **No** — you must first build SR; IL2CPP/Mono variance |
| **Frostbite** | HIGH_CONFIDENCE at engine level (GTC 2021 talk) | HIGH_CONFIDENCE by 2023 | DX12 | **none found** | ~60% *if you could run it* | **Do not pursue** — kernel anti-cheat + EA DRM + zero public reversing base |
| **Creation Engine 2** (Starfield) | CONFIRMED since 1.8.86 | CONFIRMED since 1.8.86 | DX12 | PureDark's pre-patch FG mod (the famous one) | ~70% | Negative control only |
| **Creation Engine 1** (Skyrim SE, FO4) | **CONFIRMED none** | none | **DX11** | PureDark injected SR *first*, then FG (188→261 FPS) | ~25–30% | **Out of scope** — DX11 + no SR + **no usable engine MVs** |
| **id Tech 7 / 8 / "Motor"** | CONFIRMED | CONFIRMED (DLSS 4 MFG in TDA) | **Vulkan only** | FSR4-via-Vulkan mods; Vulkan FG widely reported rough | **~15%** | **Do not port** — documents the hard architectural boundary: no DXGI |
| Decima, Northlight | HIGH_CONFIDENCE yes | LIKELY / HIGH_CONFIDENCE yes | DX12 | — | — | Negative controls |
| Naughty Dog (TLOU I), Divinity 4.0 (BG3), RAGE (RDR2), Dead Engine (Elden Ring) | HIGH_CONFIDENCE yes | no at launch | DX12 / DX11+VK / DX12+VK / DX12 | **CONFIRMED** PureDark FG mods for all four | — | More S1 successes; Elden Ring is EAC-hostile |

**Anvil / Snowdrop is the recommended reference "second engine"**, because two independent Ubisoft engines with the same precondition set (DX12 + native DLSS-SR + no native FG) were both successfully FG-injected by the same author using the S1 technique. That is the strongest evidence that a "Core + adapter" model generalises beyond Unreal, and building for it forces the Core/adapter seam to be real. Caveat: Denuvo + Ubisoft Connect + no open mod-loader ecosystem makes iteration slow — technically ideal, operationally annoying.

Two engine-specific adapter hacks worth remembering as proof that no generic core can guess everything: PureDark's **Elden Ring** mod *requires the user to turn Motion Blur ON*, because he skips the actual motion-blur rendering but needs it on for the game to render motion vectors at all. And for **GTA V** he stated the game "has no motion vectors in the engine and required patching hundreds of shaders to inject motion vectors."

Minimum adapter interface implied by all of the above:
`{ get_color_in, get_mvec, get_depth, get_hudless, get_jitter, get_camera_near_far_fov, mvec_encoding(scale/sign/dilated?), depth_is_reversed?, api(DX12|DX11|VK) }`.

Also note the corpus-level observation that validates the concept and its precondition simultaneously: of PureDark's FG mod list (Skyrim, FO4, Elden Ring, Jedi Survivor, TLOU I, RDR2, BG3, Starfield, AC Mirage, Avatar), **every entry except Skyrim/FO4/GTA V had native DLSS-SR to tap.**

---

## 7. Test candidates

Source: [07](./research/07-engines-candidates.md) Block B. Sourcing caveat: PCGamingWiki returned HTTP 403 to automated fetches throughout that pass, so engine minor versions lean on FearLessRevolution engine tags, NVIDIA/dev patch notes and tech-press analyses. Where a minor version is unverified it says so.

| # | Game | Engine | API | Native SR | Native FG | DRM / AC | Modding | Difficulty | Role |
|---|---|---|---|---|---|---|---|---|---|
| 1 | **Deep Rock Galactic** | UE4.2x (**minor UNVERIFIED**, commonly cited 4.27) | **DX11 *and* DX12, selectable in one binary; [07](./research/07-engines-candidates.md) states it *"defaults to DX12 if not chosen"*, so DX12 — not DX11 — is the default** | native, dev-added (**Steam-forum-sourced only**, so `LIKELY`, not `CONFIRMED`; verify in-game) | **none** (HIGH_CONFIDENCE) | **none** | mod.io first-party + Nexus + UE4SS | **Low** | ★ **the API control** |
| 2 | **Lies of P** | **UE 4.27** (HIGH_CONFIDENCE) | DX11 + DX12 selectable; **which one is the default is UNVERIFIED** (no source in this corpus states it) | HIGH_CONFIDENCE yes | **no** (HIGH_CONFIDENCE; one contradicting signal — verify in-game) | **Denuvo removed Feb 2024 (CONFIRMED)** | Nexus + UE4SS + OptiScaler wiki page | **Low** | ★ **the prior-art benchmark** |
| 3 | **Satisfactory** | **UE 5.3.2, customised fork (CONFIRMED)** | DX12 default | HIGH_CONFIDENCE yes | **CONFIRMED yes** (since 1.0.0.4) | no Denuvo/AC | **best-documented UE modding ecosystem** (SML, first-party) | Low–medium | ★ **the modern-UE5 correctness oracle** |
| 4 | **Silent Hill 2 Remake** | UE5 (**5.1 UNVERIFIED**) | DX12 | **CONFIRMED** SR + DLAA | **CONFIRMED none at launch**; PureDark FG mod exists | **LIKELY Denuvo — the blocker, unverified** | Nexus + UE4SS | Medium | **Promote into the top three the moment Denuvo status is cleared** |
| 5 | Clair Obscur: Expedition 33 | UE5 (5.4 reported, UNVERIFIED) | LIKELY DX12 | CONFIRMED DLSS 4 SR | **no at launch, added in patch 1.4.0 (CONFIRMED)** | UNKNOWN | — | — | *Time-travel case*: same game in both states, if old depots are reachable |
| 6 | The Talos Principle 2 | UE5 (5.1 cited, UNVERIFIED) | DX12 | CONFIRMED | CONFIRMED at launch, but **effectively broken outside ~535–540 drivers** | UNKNOWN | — | — | Rare "native FG exists but is broken" — genuine user-value argument |
| 7 | Remnant II | **UE 5.2** (HIGH_CONFIDENCE) | DX12 | yes | **CONFIRMED day one**; force-caps to refresh with no override | LIKELY none | Nexus + UE4SS | — | Clean early-UE5 negative control |
| 8 | S.T.A.L.K.E.R. 2 | UE5.1 (UNVERIFIED) | DX12 | CONFIRMED | **CONFIRMED** (FG 3.7.0); breaks in cutscenes/PDA | no Denuvo (HIGH_CONFIDENCE) | very active | — | DRM-free UE5 negative control, good secondary rig |
| 9–16 | Black Myth: Wukong, Stellar Blade, Jedi Survivor, Hogwarts Legacy, Palworld, RoboCop, Days Gone, Atomic Heart | mixed UE4/UE5 | mostly DX12 | mostly yes | **all have native FG** (Atomic Heart reclassified; Palworld gained it at 1.0) except Days Gone (no SR, DX11) | Denuvo on Wukong (never removed), Stellar Blade, LIKELY Hogwarts | mixed | — | ✗ deprioritise; Palworld is the standing warning to **verify current patch state, not launch state** |

**Recommended top three**, chosen for maximum diversity × minimum risk:

1. **Deep Rock Galactic** — the only candidate offering a *controlled* API comparison: same content, same engine, flip DX11↔DX12, which cleanly separates "our DX12 Streamline core is wrong" from "this game is weird". Exactly the precondition (a real NGX SR call), exactly the absence (no native FG), lowest legal/technical friction, long-lived and stable so results stay reproducible.
2. **Lies of P** — the only candidate where a third-party FG injection already exists for the identical binary (LukeFZ; distributed **free of charge but closed source**), giving an external **black-box reference** to diff output, frame pacing and artefacts against, plus documented OptiScaler behaviour on the same game. It is *not* an implementation reference and not "ground truth": the source is unavailable, the characterisation rests on secondary sources ([04](./research/04-prior-art.md) §9.5 calls its closed-source section the weakest in the report), and the mod reportedly replaces **FSR2** inputs rather than DLSS-SR inputs, which limits comparability with our tap. Confirmed Denuvo removal makes it safe to instrument; UE4.27 is the best-understood UE version in the reversing community.
3. **Satisfactory** — the negative control *is* the point: A/B injected FG against the game's own native FG on identical scenes gives a **quality reference upper bound**, not a correctness oracle in the strict sense. Two limits to state up front. (a) *Confounding*: native FG has real engine matrices, real HUD-less colour via `ISceneViewExtension` and its own pacing, so any A/B measures the sum of all differences — a deviation is not by itself our bug. (b) *Coexistence*: as a native-FG title it loads `StreamlineCore` itself, and [03](./research/03-dlssg-inputs.md)/§3.8 record that the engine plugin's present hook activates **even with `r.Streamline.Load.DLSSG=0`** (Streamline issue #77) — so this experiment means two `sl.interposer` instances in one process, which is an unbudgeted, unproven piece of work and is mutually exclusive with our own stand-down logic. Run it sequentially (session A native, session B injected with game FG off) and treat "two interposers, one process" as its own go/no-go spike. Simultaneously covers UE5.3+ with a **precisely known** engine version (rare) and stress-tests the adapter against a *customised* engine fork, which is what most real UE5 shipping titles actually are.

Combined coverage: UE4.2x + UE4.27 + UE5.3.2 · DX11 and DX12 · SR-without-FG ×2 and SR-with-FG ×1 · stock engine and customised fork · three independent modding ecosystems · **zero Denuvo, zero anti-cheat across all three.**

**Negative controls** (games where FG must *not* be injected, used to verify the stand-down logic): Satisfactory (also a positive control), Remnant II, S.T.A.L.K.E.R. 2, RoboCop, Atomic Heart, Starfield post-1.8.86, Cyberpunk 2077, Doom: The Dark Ages. Detection signal: `r.Streamline.DLSSG.Enable` in the live CVar map, or `nvngx_dlssg.dll` / `sl.dlss_g.dll` on disk.

**Honest gaps in the candidate matrix:** "UE5.3+ with DLSS-SR but *no* FG" is a genuinely thin population, because by 5.3 NVIDIA shipped SR and FG in one plugin bundle — so for modern UE5 this mod's value proposition is narrower than for UE4/UE5.0–5.1, and that deserves stating in the project's framing. "UE5 + TSR, no DLSS at all" has no verified candidate with an active modding scene that has not since been patched.

---

## 8. Risks and limits

| Risk | Detail | Conf. |
|---|---|---|
| **Anti-cheat: BattlEye blocks `dxgi.dll` by name** | Manifests as `[INFO] Blocked loading of file: dxgi.dll` and a kick, **not a ban**; BattlEye states it bans for actual cheats or deliberate protection bypasses. Official user guidance is literally "ensure there is no `dxgi.dll` in your game directory" | CONFIRMED |
| **Anti-cheat: EAC** | **No authoritative documentation found** on proxy-DLL policy; community experience varies by developer configuration | **UNKNOWN** — treat as blocking for any AC title |
| **Anti-tamper / Denuvo** | Documented failure mode is *crashes*, not blocks. Monster Hunter Wilds is the best-evidenced case; the working mitigations are Special K's ASI loading or REFramework, which "goes as far as unlinking/renaming in the PEB" | CONFIRMED |
| **Hard rules** | Never ship an anti-cheat-protected configuration. Prefer IAT redirection over inline detours where possible. Detect known anti-tamper and refuse with a clear message rather than crashing. **Do not implement PEB unlinking or signature-check bypasses beyond a vendor's own dev workflow** — that is the line BattlEye draws between kick and ban | HIGH_CONFIDENCE |
| **Unresolved conflict inside the hard rules** | The signature-bypass rule above collides with two things this document also recommends: §3.1 ranks *"replace/proxy `nvngx.dll` … needs the NVIDIA signature-check bypass"* as the **most portable** interception route, and §11.8 proposes adopting OptiScaler's `nvngx.dll`-`HMODULE` trick. Both cannot hold as written. **Open decision, not a settled position**: either the hard rule stands (route 1 is out and the HMODULE trick needs an explicit carve-out justifying why returning our own module handle is not a signature bypass), or the rule is narrowed to *anti-cheat* bypasses only and the vendor-gate cases are argued separately. Related and equally open: the plugin-JSON patches of §4.3 deliberately defeat NVIDIA's own HAGS and VSync gates and spoof the GPU architecture — qualitatively the same "defeat a vendor gate" act for which this document declines to ship fakenvapi on NVIDIA-relations grounds. The asymmetry is currently unexplained | **UNKNOWN / open decision** |
| **Legal / distribution — unanalysed** | The mod redistributes **seven NVIDIA binaries** (`src/streamline.cpp:54ff`, the unmodified SL 2.12.0 payload, incl. `sl.dlss_g.dll` and `nvngx_dlss.dll`). Streamline's *source* is MIT, but the NGX components carry the **NVIDIA RTX SDKs licence**, whose read (not a legal opinion) is: distribution only as incorporated into an application with material additional functionality, no stand-alone distribution, no reverse engineering, plus a maintenance obligation on redistribution. Whether a mod placed next to a third party's game satisfies that is **at minimum open**, and the evidence base here does rest partly on reverse-engineering the binary-only `sl.dlss_g`. Also entirely unaddressed: per-title **game EULAs**, and Microsoft Store / GDK terms of use (only the *technical* modifiability is cited in the row below). Mitigation worth costing: have the **user** supply the NVIDIA binaries rather than vendoring them, which is what OptiScaler's INI wording suggests it does (`UNVERIFIED`, §4.2). **Must be resolved before any public release; add an EULA/ToS line per target title to the candidate matrix** | **UNKNOWN — no legal review performed** |
| **First-party competition closes the gap** | NVIDIA **Smooth Motion** delivers driver-level FG for DX11/DX12 titles with no native FG, on the same RTX 40+ population this project is gated to; Lossless Scaling and AMD AFMF occupy the same niche commercially (§3.8, §4.1). If the SR-tap quality advantage is real it is the product argument and must be measured (third arm in the §9.1 experiment); if it is not measurable, the addressable market in §3.8 bucket (c) is largely already served | LIKELY (feature availability, press-sourced) / **UNKNOWN** (quality delta) |
| **Maintenance load is unquantified** | One maintainer × N supported games × game patches × SL-payload drift × driver drift. Every mature project in this space shows the curve (OptiScaler: 55 quirk mechanisms accreted over years; UE4SS: 28 version tables + 34 per-game overrides), and per-game camera signatures re-break **per patch** (§11.10). There is no SL-payload update policy either: the vendored 2.12.0 is pinned with OTA off, and nothing says when it gets raised or who re-validates the sixteen lessons of §1.4 across N titles afterwards. A rough order-of-magnitude estimate belongs in the plan before scope grows | **UNKNOWN — not even estimated** |
| **Dynamic resolution** | UE5 titles routinely run DRS. `eDynamicResolutionEnabled` must be set only while DRS is active, `dynamicResWidth/Height` must be a fixed middle resolution, and per-resource extents become compulsory (§2.1). Feeding varying subrects without the flag is a documented glitch recipe — so DRS is either modelled or made a stand-down reason; it is not a graceful-degradation case | CONFIRMED (requirement) / LIKELY (failure mode) |
| **Split-screen and instanced stereo** | "Largest view wins" and "viewport 0 only" assume a single primary view; two equally sized primary views make the choice arbitrary and interpolate the whole backbuffer from one camera's constants, and instanced stereo declares `ClipToPrevClip` as a two-element array. Rare in the target population, cheap to detect, currently undiagnosed: triage as DEGRADED/OFF on >1 equally sized primary view per frame, and document instanced stereo as unsupported | HIGH_CONFIDENCE |
| **WinGDK / Microsoft Store** | Better than folklore: since the March 2022 GDK/GRTS releases, *"modification of game resources is now enabled by default"*, titles install under `X:\XboxGames\…` (not ACL-locked `WindowsApps`), and *"all game resources, **outside of the game executable**, will be fully modifiable"*. So a proxy DLL next to the exe is a normal file write; IAT-patching the exe on disk is not possible (and not needed). Older true-UWP titles are worse: ACL edits can break the Store subsystem, and DLLs need R+X for `ALL APPLICATION PACKAGES` (`S-1-15-2-1`). **Store updates revert the game folder**, so any installer must be re-runnable | CONFIRMED (the doc) / HIGH_CONFIDENCE (the consequence) / LIKELY (revert) |
| **WinGDK integrity check** | **UNKNOWN** whether GRTS verifies per-file package hashes at launch in a way that notices an added `dxgi.dll`. The doc's phrasing and the thriving GDK-modding scene imply not. **Highest-value cheap experiment for this build** | UNKNOWN |
| **HUD-less colour — the unsolved field** | Every project surveyed fails here. OptiScaler ships `HUDFix` **off by default** and disables it entirely for ~20 titles; ReShade has no colour equivalent; dlssg-to-fsr3 relies on the game tagging it. In UE the UI is composed **straight into the backbuffer**, so this repo tags the NGX `Output` and null-tags the UI. NVIDIA's own summary of the failure mode: *"Because swapchain-level Frame Generation does not have access to separate HUDless render buffers, UI elements will be interpolated, causing ghosting."* Note also that an **untonemapped** "HUD-less" buffer is *worse than none* — dlssg-to-fsr3 force-nulls Dying Light 2's | CONFIRMED |
| **UE resource-barrier quirks** | The `D3D12_RESOURCE_STATES` of NGX-parameter-block buffers are not reliably what the API implies and **differ in UE**; OptiScaler needed six INI-overridable barrier states plus `DontUseUnrealMVBarriers` / `DontUseUnrealColorBarriers` because 8 named UE titles crash on upscaler init. Treat every "before" state as configurable | CONFIRMED |
| **Custom engine builds** | Most shipping UE5 titles are customised forks. Non-`++UE?+Release-x.y` branch names (`main-CL-89524`) should immediately downgrade confidence in any offset table. UE4SS needs bespoke overrides for 34 games whose layouts diverge from stock, and ~12% of titles fail its AOB scan outright | CONFIRMED |
| **D3D11** | **DLSS-G is D3D12 or Vulkan; D3D11 games cannot be served natively.** The DLSS-G guide contains zero D3D11 mentions. The route that does work is **interop, not `D3D11On12`**: a hidden window + private D3D12 device/queue + presenting swapchain on D3D12, with NT shared handles and shared fences (requires 11.3+/`ID3D11Device5`). Budget as a large separate work item — and note MV provenance is still unsolved for D3D11 games, so the adapter buys nothing unless the game already ships DLSS/FSR | CONFIRMED |
| **HDR** | UINT10/RGB10 + HDR10/BT.2100 only; **FP16 + scRGB unsupported** ⇒ `eFailHDRFormatNotSupported`. Substituting a swapchain also changes sRGB-mode handling — Special K tracks `flip_model.last_srgb_mode` because that is a documented source of breakage | CONFIRMED |
| **Multi-viewport / multi-swapchain** | Multiple viewports supported (all must write the same backbuffer); **multiple swapchains are not supported**. Use viewport 0. `ResizeBuffers1`'s per-back-buffer queue array must be detected and FG disabled rather than guessed | CONFIRMED |
| **Coexistence: Streamline itself** | Every pointer received may be an SL proxy (unwrap IID or `slGetNativeInterface`). DLSS-G hooks `Present` and executes it **asynchronously**, returning the "last known error" — so `Present`'s return is neither a sync point nor about your call. DLSS-G runs its own **pacer command queue**, so once FG is running "the swapchain's queue" is no longer the queue the game submits on. SL plugin loading is OTA-sensitive; keying off module filenames breaks after a driver update. OptiScaler inserts a **100 ms sleep** in `hkCreateDXGIFactory` when the caller is `sl.interposer.dll` — a frank admission that init ordering is racy | CONFIRMED |
| **Coexistence: overlays and other injectors** | Steam overlay uses `LoadLibrary` hooks and is ordering-sensitive — ReShade *changes its own hook mechanism* when it detects `SteamOverlayGameId`. ReShade needs `RESHADE_DISABLE_LOADING_CHECK=1` (and `RESHADE_DISABLE_GRAPHICS_HOOK=1` alongside Special K) to be chainloaded cleanly. Special K's presence stops OptiScaler's `CreateFileW` hook from firing. Epic/EOS overlay is actively suppressed by two projects. **Caller-based filtering** (`_ReturnAddress()` → module name → decline to wrap for overlays and `d3d11`/`d3d12`/`d3d12core`) removes an entire bug class cheaply. RTSS and the NVIDIA App overlay are **HIGH_CONFIDENCE/UNKNOWN** respectively and need a real conflict matrix | CONFIRMED / UNKNOWN |
| **Frame pacing under FG** | Special K — which has the most field exposure to this interaction — **stands down entirely** when DLSS-G is pacing (`should_wait = !(__SK_IsDLSSGActive && wantNativePacing())`), because fighting the pacer produces beat-frequency judder. Reflex sleep freshness, not Present timing, is the correct coupling signal | CONFIRMED |
| **Swapchain invalidation at FG activation** | DLSS-G re-creates/proxies the swapchain, silently killing existing vtable hooks. Mirror REFramework's `linkSwapchainToCmdQueue` unhook/re-hook dance (§4.6) | CONFIRMED |
| **Content-side MV holes** | WPO materials on static meshes do not reliably emit velocity even with the cvars forced; these propagate into the combined MV texture as camera-only motion. **Cannot be fixed from outside the process** | HIGH_CONFIDENCE |
| **Environment gates** | Win10 20H1+ **and HAGS on** (unless the plugin JSON's `external.hws.required` is patched); IFLIP needed for sane VSync latency; a 60 Hz display makes MFG above 4× latency-unsafe | CONFIRMED |

---

## 9. Open questions and contradictions

Explicit contradictions between the reports first. These are recorded, not smoothed over.

**9.1 — Do the camera matrices matter? (the central contradiction; the highest-value open experiment)**

- [03](./research/03-dlssg-inputs.md) §1.1: `cameraViewToClip` and `clipToPrevClip` are **"mandatory-effective"** — the former is forwarded to NGX as `DLSSG.CameraViewToClip` and is the *preferred* source for near/far/vFOV; the latter is the camera-motion channel, and the FG "Dynamic Objects" debug view (camera-induced motion must render black) requires FG to know camera motion analytically. `HIGH_CONFIDENCE`. It further enumerates six concrete failure modes of naive reconstruction and states that jitter contamination, handedness errors and frame-pairing skew produce specific artefacts.
- [04](./research/04-prior-art.md) §1.4: OptiScaler — shipping, widely used, source-read — **passes `clipToPrevClip = identity` and `prevClipToClip = identity`**, fabricates `cameraViewToClip` with `XMMatrixPerspectiveFovRH` from **hand-tuned INI constants** (`VerticalFov=60`, `CameraNear=0.1`, `CameraFar=10000`) when the game supplies no `FSR.*` NGX keys — which a plain DLSS-SR game never does — and sets a canonical camera basis. `CONFIRMED`. And DLSS-G *runs*.
- [02](./research/02-unreal-rendering.md) §9 ranks four reconstruction paths and recommends numeric recovery of `clipToPrevClip` from MV+depth as the top option — implicitly assuming accuracy is worth engineering for.

**Status: genuinely open empirical question.** OptiScaler proves DLSS-G *runs* with fabricated matrices; **nobody has published a quality comparison against true matrices**, and the artefacts predicted by report 03 (shear under pure rotation, ghost trails, wrong-direction warping) are exactly the kind that a "does it run?" test does not surface. Report 04's own open-items section says so verbatim. This repo is uniquely able to answer it, because it has *both* real `FSceneView` matrices and a working FG pipeline in one binary.

**Required experiment (A/B/C/D, on identical recorded camera motion):** (A) real matrices from the view hook; (B) `XMMatrixPerspectiveFovRH` from INI constants + identity `clipToPrevClip`; (C) real `cameraViewToClip` + identity `clipToPrevClip`, to separate the two contributions; and — since the rig is already set up — (D) **NVIDIA Smooth Motion on the same scene**, which is the cheapest way to test whether the whole SR-tap approach has a measurable quality advantage over the driver-level alternative (§3.8, §8). Evaluate with the `sl.imgui` "Dynamic Objects" view (camera motion must be black — this is the direct oracle for `clipToPrevClip` correctness), the "Alignment" view, the production-safe `DLSSG_IndicatorText=2` ASCD status, and frame captures during fast pans and camera cuts. **Until measured, treat matrix accuracy as an unquantified quality upgrade and the fabricated path as the mandatory fallback — never as a prerequisite for FG to run.** A derived sub-question, my own inference and therefore `SPECULATIVE`: OptiScaler's canonical camera basis *is* orthonormal, so ASCD stays enabled but sees a permanently static camera — meaning ASCD can probably never detect a scene change in that configuration, and every camera cut costs one badly warped frame. That is a concrete, testable prediction of a difference between the fabricated and real paths.

**9.2 — Is `cameraViewToClip` accuracy-critical or tolerance-class?** [03](./research/03-dlssg-inputs.md) classifies the matrix as mandatory-effective while simultaneously establishing that the scalars *derived from it* (near/far/FOV) are safe to approximate — NVIDIA's own UE plugin hardcodes `0.01`/`75000.0` with the explicit note *"does not need to match corresponding value used by engine"* (`CONFIRMED`). Meanwhile dlssg-to-fsr3's changelog lists *"Workarounds for games providing incorrect camera far, near, and field of view values"*, which implies they matter enough to need workarounds. Unresolved: whether DLSS-G tolerates an **approximate `cameraViewToClip` while `clipToPrevClip` is exact** — flagged `UNKNOWN` in [02](./research/02-unreal-rendering.md) §11, and it decides whether the numeric-recovery path alone suffices.

**9.3 — Dilated vs low-res motion vectors in UE: three sources, three positions.** [02](./research/02-unreal-rendering.md) reads `r.NGX.DLSS.DilateMotionVectors` default **1** from the DLSS plugin source (`CONFIRMED`) ⇒ what we observe at the NGX hook is dilated, output-resolution MVs. [03](./research/03-dlssg-inputs.md) states NVIDIA's UE **Streamline/FG** plugin defaults to **low-res** MVs (`r.Streamline.DilateMotionVectors = 0`) (`CONFIRMED`). These are two different CVars in two different plugins and are not formally contradictory — but they are trivially conflatable, and they mean the SR path and the FG path in the *same* engine disagree about MV resolution. On top of that, [07](./research/07-engines-candidates.md) quotes OptiScaler's wiki: **"Unreal Engine users must disable dilated motion vectors when using OptiFG with DLSS inputs"** (`CONFIRMED`). Action: never assume; read `motionVectorsDilated` from the feature flags the game set, and validate MV magnitude on GPU.

**9.4 — Is this repo's HUD-less tag actually contract-compliant?** [01](./research/01-repo-analysis.md) tags the NGX `Output` resource as `kBufferTypeHUDLessColor` after the evaluate returns, while also noting UE has no separate UI layer. [02](./research/02-unreal-rendering.md) §6 rates the NGX `Output` a *strong* HUD-less candidate but only `LIKELY`, warning that post-upscale post-processing (film grain, bloom-after, DOF-after, UMG-in-3D-widget content) happens after DLSS, and calls one PIX/RenderDoc capture "the highest-value cheap experiment". [03](./research/03-dlssg-inputs.md) states the contract: HUD-less must be **same colour space and post-processing as the backbuffer (i.e. tonemapped)**, same dimensions/extent, and `Blend(Hudless, UI) == FinalColor` — and that an **untonemapped HUD-less is worse than none**. Unresolved: whether the NGX `Output` in UE 5.4 satisfies tonemapping and extent. This is a plausible *active quality regression* in the current build, not merely a missed opportunity.

**9.5 — Is `ID3D12Device::CreateCommandQueue` interception mandatory?** [03](./research/03-dlssg-inputs.md) and [05](./research/05-generic-injection.md) both quote NVIDIA's manual-hooking list, where it is **mandatory** (`CONFIRMED`), on the reasoning that `sl.dlss_g` installs `slHookCreateCommandQueue` and needs the device before the queue exists. [01](./research/01-repo-analysis.md) records the field result: the repo's own docs mark this as **not strictly required** after Addendum 20 — swapchain-time hand-over proved sufficient, and hypothesis 15 was refuted. Reading: vendor "mandatory" is a superset of what this SL version needs on this path; keep all three device-capture routes and do not depend on the vendor list being minimal.

**9.6 — Minimum back-buffer count.** [01](./research/01-repo-analysis.md) states DLSS-G needs ≥3 back buffers (code comment) *and* that raising `BufferCount` above what the game requested caused an application out-of-bounds crash. [03](./research/03-dlssg-inputs.md) finds `DLSSGOptions::numBackBuffers` is **optional and only feeds the VRAM estimate**, with **no documented minimum** (`CONFIRMED` as an absence), and that SL keeps its own proxy buffers. Unresolved whether the ≥3 requirement is real, version-specific, or folklore. The operational rule is unaffected: never exceed what the game asked for.

**9.7 — VSync on or off under FG?** [06](./research/06-ue-versions.md) records NVIDIA's UE guidance to set **`r.vsync 0`** when FG is active (`CONFIRMED`). [03](./research/03-dlssg-inputs.md) records that app-controlled VSync only became supported in SL 2.11, is D3D12-only, and needs IFLIP or you get high latency — and [04](./research/04-prior-art.md) shows OptiScaler patching `vsync.supported = true` specifically to defeat the `eVSyncOffRequired` gate. Against that, [01](./research/01-repo-analysis.md) lesson 13 reports **`ForceVsync = 1` as the field-proven tearing fix** on this title, because with FG the presented rate exceeds refresh, G-Sync was fullscreen-only and the game runs windowed. Reading: not a true contradiction but a resolved trade-off that a portable layer must expose as policy, with IFLIP verification (FrameView `PresentMode`) as the missing measurement.

**9.8 — How hard is the Reflex requirement?** [02](./research/02-unreal-rendering.md) §7 explicitly downgrades it: *"treat the strength of the requirement as LIKELY"*, not having read the verbatim sentence. [03](./research/03-dlssg-inputs.md) settles it `CONFIRMED` from the header and guide: `eFailReflexNotDetectedAtRuntime`, pink overlay, and *"any existing regular Reflex SDK integration (not using Streamline) cannot be used by DLSS-G"*. **Report 03 supersedes report 02 here.**

**9.9 — `slDLSSGSetOptions` frequency: vendor doc vs field observation.** [03](./research/03-dlssg-inputs.md) §5.5 reads the guide as **not per-frame-required** (it takes effect in the next `Present` after the call; the real constraint is calling it on the presenting thread) (`CONFIRMED` as a quote). [01](./research/01-repo-analysis.md) lesson 1 reports the opposite empirically: `presentCommon` zero-initialises per-present options to `eOff` and looks them up by frame key, so send-on-change covers exactly one frame — and this was **the single root cause of "nothing generates"** (`CONFIRMED` as an observation). Reading: the documented contract and the observed 2.12.0 implementation disagree. Keep sending every frame; treat the per-frame send as a compatibility measure, not as documented behaviour.

**9.10 — Are this title's `FSceneView` offsets UE-5.4-generic or build-specific?** [01](./research/01-repo-analysis.md) rates the offset-sharing claim `LIKELY`, noting the repo only demonstrates sharing between two builds of *the same game*. [06](./research/06-ue-versions.md) is more pessimistic: fixed `FSceneView` offsets are a **per-minor** commitment in F4, and *"nothing in any of the four studied projects hardcodes FSceneView member offsets — that absence is itself evidence"*. Reading: treat report 06's pessimism as the planning assumption; the constructor/`FSceneViewInitOptions` route is the structural answer.

**9.11 — Reusable-share figures are not comparable.** [01](./research/01-repo-analysis.md) reports ~88% game-agnostic *code within this repo*; [07](./research/07-engines-candidates.md) reports 55–80% *core reuse across engines* and ~15–35% for hostile ones. Different denominators (intra-repo classification vs cross-engine portability). Both are cited above with their own framing; they do not contradict.

Remaining non-contradiction open questions, carried forward:

| # | Question | Status |
|---|---|---|
| 1 | NGX-level **DLSS-FG Programming Guide PDF** (31 MB) was never read — no poppler in that environment. Most likely place to find NVIDIA's own artefact↔input mapping and the in-game debug visualization tests | **UNKNOWN — re-read with poppler; cheap and high value** |
| 2 | Does a `dxgi.dll`/`version.dll` proxy load from `X:\XboxGames\<title>\Content\`, or does GRTS reject it? | **UNKNOWN — highest-value cheap experiment for this build** |
| 3 | Is the NGX `Output` resource genuinely pre-Slate and tonemapped in UE 5.4? (one PIX/RenderDoc capture) | LIKELY, needs the capture — see §9.4 |
| 4 | Do **DLSS-RR** eval params carry `WorldToViewMatrix`/`ViewToClipMatrix`? If so, an RR game hands you matrices directly | UNKNOWN — 20 minutes with `nvsdk_ngx_params_dlssd.h` |
| 5 | Does `sl.dlss_g` read `prevClipToClip`, `clipToCameraView`, `cameraAspectRatio`, `motionVectors3D` at all? | UNKNOWN — closed plugin, no corresponding NGX params |
| 6 | Does `sl.dlss_g` reconstruct camera motion when `cameraMotionIncluded == eFalse` (as `sl.dlss` does)? | No evidence that it does; assume not |
| 7 | `MultiFrameCountMax` answers 1 here with the engine identity. The `SlApplicationId` hypothesis was already refuted once; OptiScaler's evidence points at **GPU-architecture spoofing during `slOnPluginLoad`** as the actual lever | Open — new lead |
| 8 | UE 5.4 velocity RT format; `r.VelocityOutputPass` default per version (two AMD docs disagree); UE 5.4 swapchain buffer count / swap effect / tearing flag / `SetFullscreenState` usage | UNKNOWN — read at runtime, never assume |
| 9 | Unwrap-chain coverage beyond Streamline and ReShade (Lossless Scaling, DXVK/vkd3d-proton, GeForce NOW) | UNKNOWN |
| 10 | NVIDIA App overlay mechanism; empirical conflict matrix vs RTSS, Discord, Steam, ReShade | UNKNOWN |
| 11 | D3D11↔D3D12 shared-handle back-buffer copy cost per frame | Not measured — decides whether the D3D11 adapter is viable at all |
| 12 | EAC policy on proxy DLLs | UNKNOWN — blocking for any AC title |
| 13 | Silent Hill 2 Remake / Clair Obscur / Talos 2 Denuvo status; engine minor versions for most candidates (PCGW 403) | UNVERIFIED — each is a go/no-go gate; read `Engine/Binaries` version strings from installed games instead |
| 14 | Hard market numbers for the four UE buckets | UNKNOWN — the 1373-game corpus is a biased proxy |
| 15 | Simulation markers (`eSimulationStart/End`) are deliberately unimplemented here; named as the next lever if FG stutters | Open by choice |
| 16 | `Host SDK version` 2.11.1 (reference proxy) vs 2.12.0 (this mod) — unexplained residual difference | Not established as a cause |
| 17 | Vtable clone vs detours on function bodies (SL identifies its proxies by a private IID) | No evidence of harm; OptiScaler uses detours |
| 18 | RE Engine / REDengine / Anvil / Snowdrop / Frostbite MV encoding and reversed-Z conventions | UNKNOWN across the board — determine with PIX/RenderDoc if ever targeted |
| 19 | Does the per-frame order of `slSetTagForFrame` vs `slSetConstants` matter? | **UNKNOWN** — this repo tags first (§1.1 step G); nothing establishes either order as required, so no document should present its order as field-proven |
| 20 | When was OptiScaler's `FGOutput=dlssg` first released, and how much field history does it actually have? | **UNVERIFIED** — clone was shallow; the v0.9-line FG rewrite (2026) is the best available dating. Decides how much weight "already proven by third parties" carries for the DLSS-G output specifically (§4.2) |
| 21 | Do OptiScaler releases bundle the NVIDIA binaries, or does the user supply them? | **UNVERIFIED** — the INI wording reads as user-provisioned; no release artefact was inspected. Feeds directly into question 22 |
| 22 | Do NVIDIA's RTX-SDK / Streamline redistribution terms permit shipping the seven vendored NVIDIA DLLs next to a third party's game? What do the target titles' EULAs and the MS Store / GDK terms of use require? | **UNKNOWN — no legal review performed.** Blocking for public release; §8 "Legal / distribution". User-supplied binaries are the obvious alternative to cost out |
| 23 | Is the §8 hard rule against signature-check bypasses compatible with §3.1's route 1 (`nvngx.dll` proxy) and §11.8's `nvngx` HMODULE trick — and with the plugin-JSON patches that defeat NVIDIA's HAGS/VSync gates? | **Open decision**, currently an internal contradiction; §8 |
| 24 | Is the stock-plugin uniformity claim of §3.1 true beyond the two public plugin copies read — i.e. for modified DLSS plugins and NvRTX-branch titles? | **UNVERIFIED** — treat non-stock integrations as a triage/stand-down case rather than assuming conformance |
| 25 | Measured quality delta against **NVIDIA Smooth Motion** (and Lossless Scaling) on identical scenes | **UNKNOWN** — this is the actual product argument if the addressable market of §3.8 is already served driver-side. Add as a third arm to the §9.1 experiment |
| 26 | Lies of P's default renderer (DX11 or DX12); DRG's engine minor and native-SR status beyond Steam-forum sourcing | **UNVERIFIED** — both are load-bearing for the "controlled DX11↔DX12 experiment" framing; DRG reportedly defaults to **DX12**, so it is not an example of "DX11 is the default" |
| 27 | An **effort** metric per port (person-days, classified by cause) to replace the line-share figures | **Not defined** — §1.3 explains why line share is the wrong unit; no substitute exists yet |
| 28 | Does a DRS title require full DRS modelling, or does stand-down-on-subrect-variance suffice in practice? | **UNKNOWN** — untested; §2.1 |
| 29 | Two `sl.interposer` instances in one process (our injector inside a native-FG title): feasible at all? | **UNKNOWN** — required for the Satisfactory A/B of §7 and unbudgeted; Streamline issue #77 shows the engine plugin hooks Present even with DLSS-G disabled |

---

## 10. Sources

**Vendor documentation and SDKs**
- Streamline SDK 2.12.0 — `docs/ProgrammingGuideDLSS_G.md`, `ProgrammingGuide.md`, `ProgrammingGuideReflex.md`, `ProgrammingGuidePCL.md`, `ProgrammingGuideManualHooking.md`, `Debugging - SL ImGUI.md`, `changelog.txt`; source for `sl.common`, `sl.reflex`, `sl.pcl`, `sl.dlss`, `sl.interposer` (**`sl.dlss_g` is binary-only, not published**) — https://github.com/NVIDIA-RTX/Streamline
- Streamline issue #77 (`IDXGISwapChainProvider` / `PresentBefore` GPU hang in UE) — https://github.com/NVIDIA-RTX/Streamline/issues/77
- `docs/DLSS-FG Programming Guide.pdf` (31 MB, NGX-level) — **not read; recommended follow-up**
- NGX SDK headers — https://github.com/NVIDIA/DLSS (`nvsdk_ngx_defs.h`, `nvsdk_ngx_helpers.h`, `nvsdk_ngx_params.h`, `nvsdk_ngx_params_dlssd.h`)
- NVIDIA DLSS-FG Quick Start Guide (Streamline, UE) — https://d29g4g2dyqv443.cloudfront.net/sites/default/files/DLSS_Frame_Generation_Quick_Start_Guide.pdf
- NVIDIA blog, "Now Available: NVIDIA DLSS 3 for Unreal Engine 5" — https://developer.nvidia.com/blog/now-available-nvidia-dlss-3-for-unreal-engine-5/
- NGX programming guide — https://docs.nvidia.com/ngx/latest/programming-guide/index.html
- AMD FSR3 UE plugin — https://gpuopen.com/learn/ue-fsr3/ ; FSR2 UE plugin (velocity cvars) — https://gpuopen.com/learn/ue-fsr2/ , https://gpuopen.com/learn/fsr-2-1-unreal-engine-plugin-part1/ ; FSR FG swapchain — https://gpuopen.com/manuals/fsr_sdk/techniques/frame-interpolation-swap-chain/
- Epic API docs — `FSceneView`, `FInstancedViewUniformShaderParameters::ClipToPrevClip`, `FD3D12Viewport::Present`, `EVelocityOutputPass::Type`, `FSlateRenderer`, Slate post-buffers
- Microsoft Learn, *Mods support for PC GDK titles* — https://learn.microsoft.com/en-us/gaming/gdk/docs/features/common/packaging/packaging-mods
- BattlEye FAQ — https://www.battleye.com/support/faq/
- **NVIDIA RTX SDKs licence** (`sl-sdk/external/ngx-sdk/license.txt` in the SDK checkout) — the terms governing the vendored NGX binaries; **read, not legally assessed** (§8)
- **NVIDIA Smooth Motion** — driver-level FG for titles without native FG; RTX 50 at launch, later enabled for RTX 40, Vulkan added subsequently. **Press-sourced only** (TweakTown / PC Gamer / TechSpot, 2025–26); no first-party specification was read in this pass, hence `LIKELY`. Also referenced in this repo's own `docs/flicker-investigation-prompt.md` (R4)
- **Lossless Scaling** (LSFG) and **AMD AFMF** — the two other post-hoc/driver-level interpolators, cited as competition and quality baseline (§4.1); no source-level analysis performed

**Engine and plugin source**
- UE 4.22 public mirror (`VelocityRendering.{h,cpp}`, `D3D12Viewport.cpp`) — https://github.com/folgerwang/UnrealEngine
- NVIDIA DLSS UE plugin, public copies (`DLSSUpscaler.cpp`, `NGXRHI.{h,cpp}`, `NGXD3D12RHI.cpp`, `VelocityCombine.usf`, `Plugins/StreamlineCore/Docs/*`) — https://github.com/flygod1159/Nvidia-DLSS-Plugin , https://github.com/XPOL555/unreal-engine-5.7-dlss4

**Prior art (cloned and read at source level)**
- OptiScaler (**GPL-3.0**) — https://github.com/optiscaler/OptiScaler ; wikis: OptiFG, Frame-Generation-Options, Unreal-Engine-Tweaks, Compatibility-List, Lies-of-P, Palworld ; https://deepwiki.com/optiscaler/OptiScaler ; https://github.com/optiscaler/OptiScaler/blob/master/Spoofing.md
- dlssg-to-fsr3 (**GPL-3.0**) — https://github.com/Nukem9/dlssg-to-fsr3 , issue #37 https://github.com/Nukem9/dlssg-to-fsr3/issues/37
- Special K (**GPL-3.0**) — https://github.com/SpecialKO/SpecialK
- ReShade (**BSD-3**) — https://github.com/crosire/reshade (esp. `hook_manager.cpp`, `dxgi/dxgi.cpp`, `examples/09-depth/generic_depth_addon.cpp`)
- CyberFSR2 (**MIT**) — https://github.com/PotatoOfDoom/CyberFSR2
- fakenvapi (**MIT**) — https://github.com/FakeMichau/fakenvapi
- RE-UE4SS (**MIT**) — https://github.com/UE4SS-RE/RE-UE4SS (incl. `docs/patternsleuth-games.md`, the 1373-game corpus)
- patternsleuth — https://github.com/trumank/patternsleuth
- UEVR / UESDK — https://github.com/praydog/UEVR , https://github.com/praydog/UESDK ; praydog, "UEVR: An Exploration of Advanced Game Hacking Techniques" — https://praydog.com/reverse-engineering/2023/07/03/uevr.html
- Dumper-7 — https://github.com/Encryqed/Dumper-7
- REFramework — https://github.com/praydog/REFramework , https://reframework.dev/
- DLSS Enabler — https://github.com/artur-graniszewski/DLSS-Enabler
- DLSSTweaks issue #137 (NGX signed-library loading / registry override) — https://github.com/emoose/DLSSTweaks/issues/137
- Ultimate ASI Loader — https://github.com/ThirteenAG/Ultimate-ASI-Loader
- UE velocity encode/decode constants (unofficial) — https://gist.github.com/elliotttate/d0985ed09167529d7c04ea0c6679ecf6
- ReShade UWP guide — https://framedsc.com/ReshadeGuides/reshadeuwp.htm

**Engine / title research** (full URL lists in [07](./research/07-engines-candidates.md)): Unity HDRP DLSS docs and Unity render-pipeline strategy; RE Engine / Dragon's Dogma 2 / RE4R coverage; Cyberpunk 2077 DLSS 4 MFG support notes; NVIDIA/EA "Integrating DLSS in Frostbite" (GTC Fall 2021); Starfield 1.8.86 patch notes; PureDark Patreon posts and press coverage (Skyrim, FO4, Elden Ring, AC Mirage, Avatar, SH2, Clair Obscur); Doom: The Dark Ages DLSS 4 MFG; Satisfactory modding docs (`docs.ficsit.app`); FearLessRevolution engine-version threads; TechPowerUp / DSOGaming / PCGamesN performance analyses.

**Repository documents** — `docs/windgk_dlssg_investigation.md`, `docs/dlssg-status.md` (incl. refuted hypotheses 12 and 15, addenda 20/21/23), and the git history (`4125658` tearing/ForceVsync, `2e5220d` G-Sync fullscreen-only, `2ae3432` SlApplicationId refuted).

---

## 11. Preliminary answers

Short answers to the thirteen closing questions of the original investigation. Architecture details are deliberately deferred to the architecture document.

**1. Is the approach portable at all?** **Yes.** `CONFIRMED` at source level — OptiScaler implements the same architecture (upscaler-input tap → own Streamline → `sl.dlss_g`), and PureDark shipped NGX-tap FG mods for at least eight non-UE titles. Two precision points: the ~190-title / multi-engine track record belongs to OptiScaler as a whole (predominantly its **FSR-FG** output), while the `FGOutput=dlssg` configuration that matches ours is source-verified but **field-young** (§4.2, §9 q20); and OptiScaler's own INI concedes UI glitching for `FGInput=upscaler` without Hudfix. The hard precondition is not the engine but **D3D12 + the game already running an upscaler through a vendor API**.

**2. What share is reusable?** Within this repo, **~88% of FG-relevant *lines* are game-agnostic** (`CONFIRMED` inventory / `HIGH_CONFIDENCE` bucket boundaries): ~13% GENERIC, ~18% RENDER_API, ~57% NVIDIA_DLSS, ~9% UNREAL, **~3% GAME_SPECIFIC**. **Do not read this as a share of effort.** The denominator is diagnostics- and log-dominated, the actual mechanism is under 400 lines, and the ~3% GAME_SPECIFIC lines are the ones that recur per game and per patch and cost the most time — so the line ratio inverts the cost ordering (§1.3). A port budget needs person-days per port, classified by cause (§9 q27). Across engines the estimate is **55–80%** for DX12 + native-DLSS-SR engines, ~25–35% where SR must first be created, ~15% for Vulkan-only (`LIKELY` — these are engineering estimates, not measurements, and not comparable with the intra-repo figure; §9.11).

**3. Which parts are genuinely game-specific?** One component in the strict sense: **camera-matrix acquisition** — two byte signatures with known-good RVAs plus the `FSceneView`-family offset table (~450 lines total), already behind an INI override. Everything else that looks game-specific is either UE-specific-by-consequence (no separate UI layer, UE never calls `GetCurrentBackBufferIndex`, `r.*` CVars) and already handled generically, or belongs to unrelated game-fix features. `CONFIRMED`. Caveat for a **non-UE** port: the ~9% UNREAL_SPECIFIC bucket becomes work as well, so "one game-specific component" is true only within the UE family.

**4. Are there stable UE hook points?** **Yes, but not inside the renderer.** The stable surfaces are (a) DXGI/D3D12 COM vtables — an OS/ABI contract; (b) the NVIDIA DLSS plugin's NGX call and its vendored conventions — uniform across UE 4.26→5.6 **for titles shipping the stock plugin** (two public copies read; modified plugins and NvRTX builds `UNVERIFIED`, §9 q24); (c) UE reflection *data* (`GUObjectArray`/`FName`) discoverable by string anchors; (d) `r.*` CVar *names* as string anchors, via `IConsoleManager`. Everything engine-internal (RHI, `FSceneRenderer`, `FSceneView` members) is a moving target in monolithic Shipping builds with no symbols. `HIGH_CONFIDENCE` / `CONFIRMED` for (a) and (b).

**5. Can the hard-coded offsets be replaced by runtime discovery?** **Yes.** Ranked: numeric recovery of `clipToPrevClip` from MV+depth+jitter (`SPECULATIVE`, fully version-independent) > UEVR-style string-anchored discovery of the `FSceneView` **constructor** plus content-validated probing of `FSceneViewInitOptions` (`CONFIRMED` technique, `HIGH_CONFIDENCE` across 4.8–5.x with just float/double variants) > view-uniform-buffer scraping (`LIKELY`) > opportunistic `slSetConstants` hooking (`HIGH_CONFIDENCE`, but only in games that already have FG). Detect float-vs-double by **decoding instructions** (`MOVSD`/`ADDSD`), never by version number.

**6. Best architecture (sketch only)?** Variant D, two-tiered, on ABI-stable surfaces. **Tier A (required):** one binary under many proxy names → no hooking in `DllMain`, `LdrRegisterDllNotification` preferred with `LoadLibrary*` detours as the deliberate fallback when the Steam overlay is present → DXGI factory/swapchain capture with an unwrap chain (Streamline, ReShade) and dummy-swapchain filters → NGX(DLSS-SR) tap for depth/MV/scale/jitter/subrect/reset/HUD-less-candidate → own Streamline (`slInit` with `eUseDXGIFactoryProxy` + `eUseFrameBasedResourceTagging`, OTA stripped) → per-frame tag/constants/options/markers submitted **from Present** → own pacer that stands down when DLSS-G paces. **Tier B (optional, degradable):** camera provider behind an interface, with a fabricated-matrix fallback that provably works. Plus the three-tier config structure (auto-detect → user override → per-game profile) and a per-game quirk table from day one. `HIGH_CONFIDENCE` as a direction; details deferred.

**7. Which prior-art solutions exist?** OptiScaler (`FGInput=upscaler` × `FGOutput=dlssg`) is the only open project pushing **real DLSS-G into games that lack it** — `CONFIRMED` at source level. dlssg-to-fsr3 and DLSS Enabler go the opposite direction and require native DLSS-FG. CyberFSR2 pioneered the nvngx-impersonation tap and abandoned per-game camera scanning. Special K and ReShade are the references for injection, coexistence and pacing. UE4SS/UEVR are the references for UE discovery. PureDark and LukeFZ reportedly do per-game **closed-source** equivalents — LukeFZ distributes some of them free of charge, which makes them a black-box comparison target but never an implementation reference (`LIKELY`, secondary sources only). Missing from the earlier framing and added in §4.1: the driver-level class — **NVIDIA Smooth Motion**, Lossless Scaling, AMD AFMF — which is prior art *and* competition for the same use case. `CONFIRMED` for the open-source projects.

**8. Which techniques should be adopted?** The `sl.dlss_g` **plugin-JSON patches** (clear `hooks`/`exclusive_hooks`/`external.feature.tags`, `vsync.supported=true`, `external.hws.required=false`) and arch spoofing during `slOnPluginLoad`; returning our own `HMODULE` for `nvngx.dll`; `mvecScale = gameMvScale / mvTextureDim`; the double-typed NGX `Get`; reading semantics from the feature's own flags; the 5-state buffer-validity decomposition; bailing out when depth or MV is missing; **dlssg-to-fsr3's projection-matrix decomposition** plus its UE `sl.interposer` search list and OTA path normalisation; **REFramework's `linkSwapchainToCmdQueue` unhook/re-hook dance** (implement regardless of any port) and its `D3D12CreateDevice` byte-restore hygiene; ReShade's caller-filtering, delayed export hooks and `generic_depth` scoring as plan B; UE4SS's externalised signatures + version/offset override tiers; Special K's stand-down-under-DLSS-G pacing policy and its separation of *where you measure* from *where you wait*. **Licence caution: OptiScaler, dlssg-to-fsr3 and Special K are GPL-3.0 — reimplement from documented behaviour, do not transcribe.** `CONFIRMED`.

**9. Three test candidates?** **Deep Rock Galactic** (UE4.2x, DX11+DX12 in one binary — the API control; note it reportedly **defaults to DX12**, so it is a "both modes selectable" case, not a "DX11 is the default" case), **Lies of P** (UE4.27, Denuvo removed, an existing free-of-charge but closed-source third-party FG mod on the identical binary — a **black-box** benchmark, and its default renderer is `UNVERIFIED`), **Satisfactory** (UE5.3.2 customised fork, native FG present and toggleable — a quality **reference upper bound**, subject to the two-interposer coexistence problem of §7 / §9 q29). Promote **Silent Hill 2 Remake** into the top three the moment its Denuvo status is cleared. `HIGH_CONFIDENCE` on the classifications, with engine minor versions weakly sourced for candidate 1.

**10. Effort per additional game?** With inputs taken only from the game's DLSS-SR call and our own Streamline: expect **near-zero *input* quirks** (the dlssg-to-fsr3 end of the scale), but still pay for (a) UE resource-barrier states, (b) swapchain lifecycle, (c) which loader hook survives anti-tamper, and (d) HUD-less handling. Budget **1–4 config knobs per title** by analogy with OptiScaler's typical case, plus a camera-provider decision. If a per-game *camera signature* is required, that is a separate, much larger cost: one signature per game **and per patch**, plus the "install the matching UE version, build with PDBs, derive clean signatures" ritual. `LIKELY`.

**11. Universal approach or game profiles?** **Both, unavoidably.** Every mature project in this space ships a profile system: OptiScaler 55 flags / ~228 exe patterns / 306 INI settings; Special K 32 per-game plugin TUs; ReShade 8 depth knobs plus a manual override; UE4SS 28 version tables plus 34 per-game overrides. Even ReShade — the most generic layer in existence — carries per-title workarounds. Plan for a universal core **with** a profile table and a user-facing override, and expect this title to need the **three** quirks it already has in OptiScaler (`AlwaysCaptureFSRFGSwapchain`, `DisableFSR2Inputs`, `DisableFSR3Inputs`). One expectation to keep deliberately modest: an "INI-only profile per new game" target is *not* supported by the OptiScaler precedent — each of those 55 flags is a **core mechanism** added after a game broke, so a config line is cheap only when the mechanism already exists, and in our own target family the discovery failure rate is worst (UE4SS: 22% of a 9-title UE 5.4 sample, ~12% overall, 34 per-game overrides). Phrase the goal as "profile = INI where the mechanism exists; each new mechanism is core work and gets counted" (§4.4). `CONFIRMED`.

**12. What share is cross-engine?** The loader, presentation capture, pacing, Reflex/PCL discipline and the entire Streamline-driving half — roughly the GENERIC + RENDER_API + NVIDIA_DLSS buckets, ~88% of this repo's FG *lines* (again: lines, not effort — §1.3) — is engine-independent *given D3D12 and an upscaler to tap*. **Resource provenance is not cross-engine and never will be**; MV discovery has no prior art anywhere and the reasons are structural, not incidental. So "cross-engine" honestly means **agnostic about injection, not about MV provenance**. `HIGH_CONFIDENCE`.

**13. Next step?** Three things, in this order, all cheap relative to their information value. (i) **Run the matrix A/B/C experiment of §9.1** — it resolves the central contradiction in this entire body of research and determines whether Tier B is a quality feature or dead weight. (ii) **Take one PIX/RenderDoc capture** to settle whether the NGX `Output` is genuinely pre-Slate *and* tonemapped in UE 5.4 (§9.4) — this may be an active quality regression, not just an open question. (iii) **Test whether a proxy DLL loads from `X:\XboxGames\<title>\Content\`** (§8) — it gates the whole WinGDK deployment story. Then write the architecture document around the Tier A / Tier B split, and pick **Deep Rock Galactic** as the first port because its in-binary DX11↔DX12 switch is the only controlled experiment available for separating "our core is wrong" from "this game is weird" — noting that the switch must be set explicitly in both directions, since DRG reportedly defaults to DX12 (`UNVERIFIED`, §9 q26). `HIGH_CONFIDENCE` on the ordering; if a downstream plan orders the ports differently, that divergence needs stating and justifying rather than being left implicit. Two additions from the adversarial review that gate *release* rather than engineering, and should not wait for phase 5: **(iv)** settle the vendor-licence / redistribution question for the seven vendored NVIDIA DLLs and resolve the hard-rule-vs-`nvngx`-route contradiction (§8, §9 q22–q23), and **(v)** measure once against **NVIDIA Smooth Motion** so the product argument is a number rather than an assumption (§9 q25).
