# DLSS-FG Injection — Target Architecture

Status: proposal, derived from the portability research (see
[dlssfg-portability-research.md](./dlssfg-portability-research.md) and the evidence
reports under [docs/research/](./research/)). Nothing in this document has been
implemented yet; confidence tags mark what is proven vs. designed.

Reviewed adversarially — see
[research/08-adversarial-review.md](./research/08-adversarial-review.md). The
quantitative claims, confidence tags and the gaps it identified (dynamic
resolution, legal/distribution, first-party competition) have been revised
accordingly.

Companion documents:
- [dlssfg-portability-research.md](./dlssfg-portability-research.md) — the evidence
- [dlssfg-integration-plan.md](./dlssfg-integration-plan.md) — the phased plan

---

## 1. The architectural thesis

Three research results dictate the shape (confidence noted per claim):

1. **The data tap generalises, the engine does not.** Depth, motion vectors, jitter,
   MV scale, subrect and reset flag all come out of the game's own
   `NVSDK_NGX_D3D12_EvaluateFeature` (DLSS-SR) call, whose conventions are defined by
   NVIDIA's UE plugin (CONFIRMED for the two plugin copies read;
   HIGH_CONFIDENCE for the 4.26→5.6 span — titles on modified plugins or NvRTX
   branches are unverified and must be treated as a triage case, research/02 §4).
   OptiScaler ships the same *input* concept (`FGInput=upscaler`) broadly — though
   its field history is mostly with the FSR-FG *output* backend; the
   `FGOutput=dlssg` path is source-verified but young (research/04 §1,
   review finding 6). No prior art was found for heuristic motion-vector
   discovery, and the structural reasons are strong (HIGH_CONFIDENCE,
   research/05 §3.2).
2. **UE renderer internals are not an ABI.** Shipping builds are monolithic and
   stripped; `FD3D12Viewport::Present*`/`FRHICustomPresent` are unreachable;
   `FSceneView` layout churns per minor version and broke wholesale at 5.0 (LWC).
   The stable surfaces are DXGI, D3D12, the NGX parameter block, UE reflection
   *data*, and CVar *names* (research/02 §8, research/06 §1).
3. **Only two inputs cannot be derived without engine knowledge: camera constants
   and HUD-less colour** (research/03, CONFIRMED). Both are quality inputs, not
   hard gates — OptiScaler runs real `sl.dlss_g` with identity `clipToPrevClip`
   and INI camera defaults (CONFIRMED that the code ships and runs;
   research/04 §1.4) — but OptiScaler's own INI warns that `FGInput=upscaler`
   without its HUD-fix machinery produces UI glitching, so "runs" is not "runs
   well". Whether true matrices measurably improve DLSS-G output is UNKNOWN and
   is the single most important open experiment (E1).

Therefore: **a mandatory, engine-agnostic core on ABI-stable surfaces (DXGI + D3D12 +
NGX + Streamline), plus strictly optional, gracefully degrading engine adapters for
the two quality inputs.** The engine adapter must never be able to take the core
down: every adapter output is validated before use and has a fallback.

Hard scope gate for v1 (matches the addressable market, research/06 §6):

```text
D3D12  +  game ships native DLSS Super Resolution  +  no native DLSS-FG
```

D3D11 titles and non-DLSS titles are out of scope for the core (DLSS-G itself is
D3D12/Vulkan-only, CONFIRMED); they would require an OptiScaler-style private-device
bridge and are deliberately deferred.

---

## 2. Module map

```text
dlssfg/
│
├── core/                     ← engine-agnostic, mandatory (Tier A)
│   ├── loader/               one binary, many proxy names; export forwarding;
│   │                         LdrRegisterDllNotification arming; ReShade chainload
│   ├── capture/              DXGI factory/swapchain hooks, queue+device capture,
│   │                         unwrap chain (SL IID → ReShade IID → raw),
│   │                         dummy-swapchain filters, ResizeBuffers(1)
│   ├── slfg/                 the Streamline FG driver:
│   │                         slInit flags, sl.dlss_g JSON patching, frame tokens,
│   │                         slSetConstants + slSetTagForFrame + slDLSSGSetOptions
│   │                         (every frame), Reflex/PCL marker chain, marker-only
│   │                         advance, self-healing tag retry
│   ├── pacing/               own FG frame limiter (waitable timer + spin),
│   │                         per-present vsync/tearing policy
│   └── config/               INI + overlay plumbing, fail-closed switches
│
├── taps/                     ← data providers for depth/MV/jitter/… (Tier A)
│   ├── ngx/                  hook NVSDK_NGX_D3D12_EvaluateFeature; read the game's
│   │                         parameter object (Depth, MotionVectors, Color, Output,
│   │                         Jitter_Offset, MV_Scale, Subrect, Reset); resource
│   │                         desc introspection; per-frame validity gating
│   └── slnative/             opportunistic: game ships sl.interposer → harvest
│                             slSetConstants/slSetTag (gives matrices for free)
│
├── providers/                ← the two engine-knowledge inputs (Tier B, optional)
│   ├── camera/
│   │   ├── static/           approximated constants (OptiScaler model): identity
│   │   │                     clipToPrevClip, INI near/far/FOV — always available
│   │   ├── fit/              numeric clipToPrevClip recovery from MV+depth
│   │   │                     (least-squares + RANSAC) — experimental
│   │   └── (engine adapters plug in here)
│   └── hudless/
│       ├── ngx-output/       treat the NGX SR Output as pre-UI colour (must be
│       │                     verified per family; cheap, already in hand)
│       └── off/              null tags — FG runs without HUD-less (CONFIRMED)
│
├── engines/                  ← thin, optional adapters (Tier B)
│   └── unreal/
│       ├── detect/           engine + version-family detection (PE VersionInfo,
│       │                     branch strings, FEngineVersion AOB, feature probing
│       │                     incl. float/double instruction decoding)
│       ├── camera/           FSceneView-constructor discovery by string anchors
│       │                     ("r.TranslucentSortPolicy" + "vr.InstancedStereo"),
│       │                     offset search + content validation; per-family offset
│       │                     packs as fast path; view filtering (primary view only)
│       ├── cvars/            IConsoleManager bridge by string anchors — replaces
│       │                     any SDK dump; drives r.NGX.*, r.ScreenPercentage,
│       │                     native-FG stand-down probe (r.Streamline.*)
│       └── quirks/           UE-motivated behaviours that are harmless elsewhere:
│                             GetCurrentBackBufferIndex substitution, UE barrier
│                             state overrides, irregular-evaluate marker-only path
│
├── discovery/                ← shared infrastructure
│   ├── scan/                 SIMD pattern scanner, string-xref resolver,
│   │                         disassembler-assisted anchoring (bddisasm/Capstone)
│   └── validate/             content validators: orthonormal 3×3, reversed-Z
│                             projection shape, ViewRect ⊆ NGX subrect, plausible
│                             near/far — nothing unvalidated is ever published
│
└── profiles/                 ← per-game INI, smallest possible surface
    └── <game>.ini            camera-site override, quirk flags, tuning defaults
```

Size expectation. Two honest caveats up front (review findings 1–2): the ~88 %
figure from research/01 §5 counts *lines*, not porting *effort* — the current
`dlssg.cpp` is diagnostics-dominated and the actual mechanism is under 400 lines,
while the 3 % game-specific camera resolver is where most debugging time went. And
"INI-only profiles" holds only *as long as the quirk mechanism a new game needs
already exists in core* — OptiScaler's 55 quirk flags are 55 code mechanisms
accumulated over years, and our own target title needs three of them (including
two that disable input auto-detection subsystems — a false-positive class our
taps/ layer shares).

| Layer | Share of code (projection, not measurement) | Confidence |
|---|---|---|
| core/ + taps/ + discovery/ | ~80–85 % of lines | LIKELY (extrapolated from this repo's line split) |
| engines/unreal | ~10–15 % | LIKELY; expect a double-digit discovery failure rate on the UE 5.3+ family (UE4SS corpus, research/06 §2) |
| profiles/<game> | ~0–5 %; INI-only *if* the needed quirk mechanisms exist in core | LIKELY with that qualifier |

---

## 3. Key interfaces

### 3.1 `IFrameInputTap` (taps/)

Delivers per-frame FG inputs with their semantics. One implementation per source.

```cpp
struct FrameInputs {
    ID3D12Resource* depth;          // mandatory
    ID3D12Resource* motionVectors;  // mandatory
    ID3D12Resource* hudlessCandidate; // optional (NGX Output)
    sl::Extent      subrect;        // render-res rect
    sl::Extent      depthExtent, mvecExtent; // per-resource extents — mandatory
                                    // under dynamic resolution (research/03 §3.21)
    bool            dynamicRes;     // drives DLSSGFlags::eDynamicResolutionEnabled;
                                    // detected by subrect variance over N frames
    sl::float2      jitterOffset;
    sl::float2      mvecScale;      // from the game's own NGX params
    bool            mvecDilated, mvecJittered, depthInverted, reset;
    uint32_t        viewId;         // for multi-view filtering
};
// Tap publishes; core consumes at Present time. A frame without a fresh
// publication triggers the marker-only advance path, never a stale replay.
```

Design rule (research/01 lesson 9): **inputs are tagged at the NGX detour, but the
frame is submitted from the Present detour** — DLSS-G reads tags/constants for the
frame being presented.

Dynamic resolution is a first-class mode, not an edge case: UE5's target
population routinely runs DRS. The contract (research/03 §3.21, CONFIRMED):
`eDynamicResolutionEnabled` only while DRS is active, `dynamicResWidth/Height` set
to a *fixed* average render resolution (changing it per frame glitches pacing),
colour target fixed, per-resource extents mandatory. v1 may alternatively treat
detected DRS as a stand-down reason — but it must be *detected*, never silently
mis-tagged.

### 3.2 `ICameraProvider` (providers/camera/)

```cpp
struct CameraConstants {
    sl::float4x4 cameraViewToClip;   // un-jittered
    sl::float4x4 clipToPrevClip;     // derived per frame pair, view-keyed
    sl::float3   pos, right, up, fwd; // orthonormal basis (ASCD gate)
    float        near_, far_, fovRadians, aspect;
    Quality      quality;            // EXACT | FITTED | APPROXIMATED
};
```

Providers form a fallback chain: `engine adapter → fit → static`. The chain is
re-evaluated per frame; a provider that fails validation (orthonormality, reversed-Z
shape, ViewRect match) yields to the next. The `quality` field is surfaced in the
overlay so users can see which tier they are on. `cameraNear/Far/FOV` may be
approximated freely (CONFIRMED — NVIDIA's own UE plugin hardcodes them);
`clipToPrevClip`/`cameraViewToClip` accuracy impact is the open A/B experiment.

Six mandatory correctness rules for any provider, from research/03 §1.4:
view-keyed previous-frame cache (never `static`), frame-pairing under the same
token as the tags, un-jittered projection only, absolute (not translated) world
space, `reset=true` on discontinuities, handedness validated via the SL ImGui
alignment views.

### 3.3 `IEngineAdapter` (engines/)

```cpp
struct EngineAdapter {
    EngineInfo   detect(const ProcessImage&);       // family, version, upscaler set
    void         install(CoreServices&);            // register providers + quirks
    Verdict      standDown();                       // e.g. native FG present → OFF
};
```

Adapters may only *add* providers and quirk flags. They cannot touch the SL driver,
the swapchain, or pacing. If `detect()` finds nothing, the core still runs with
static camera constants — that is the OptiScaler operating point (CONFIRMED that
it runs; UI quality in that mode is contested, see §1.3).

Two operational hedges the UE adapter must carry from the evidence
(review finding 15): the CVar bridge needs game-thread dispatch and must handle
set-by-priority semantics (a lower-priority write is silently swallowed) — neither
comes for free with the string-anchor discovery; and the FSceneView heuristics
that hold on every UE4 build can silently change meaning on UE5 (UEVR ships an
explicit UE5 fallback for exactly this), so content validation is mandatory on
every family, not just unknown ones.

### 3.4 Game profile (profiles/)

Plain INI, no code. Contents: known-good camera-site RVA + register (escape hatch,
already exists today as `CameraSiteOverride`), quirk booleans, default tuning
(FPS limit, vsync policy), and a `Verified=` stamp. Target: a new UE title ships
with an **empty** profile and gets one only when field evidence demands it.
Honest qualifier (review finding 2): a profile can only *select* quirk mechanisms
that already exist in core; a game needing a new mechanism costs core code, and
that cost is tracked per port rather than hidden behind the INI framing.

---

## 4. Data flow (one frame, steady state)

```text
Game render thread                          Mod
──────────────────                          ───
DLSS-SR: NVSDK_NGX_D3D12_EvaluateFeature ─▶ taps/ngx: read Depth/MVec/Jitter/
                                            MVScale/Subrect/Reset from the game's
                                            parameter object; after the original
                                            call returns, capture Output as the
                                            HUD-less candidate
[UE renders Slate/UMG into backbuffer]
                                            providers/camera: snapshot view (engine
                                            adapter) or fit/static; validate;
                                            derive clipToPrevClip vs. previous
                                            snapshot of the SAME view
IDXGISwapChain::Present ──────────────────▶ core/slfg, in order:
                                              1. own pacer wait (if limiter on)
                                              2. slGetNewFrameToken (SL owns index)
                                              3. slSetConstants        (every frame)
                                              4. slSetTagForFrame ×4+  (null tags
                                                 for missing buffers)
                                              5. slDLSSGSetOptions     (every frame)
                                              6. PCL eRenderSubmitStart/End,
                                                 ePresentStart
                                                 (eSimulationStart/End: required by
                                                 the guide, but in this repo only
                                                 ever sent on the marker-only path
                                                 — EXPERIMENTAL on the real path,
                                                 see src/dlssg.cpp:4091-4097)
                                              7. GetCurrentBackBufferIndex (on the
                                                 engine's behalf)
                                              8. original Present (vsync policy)
                                              9. ePresentEnd + slReflexSleep
                                            No fresh NGX inputs this present?
                                            → marker-only advance (token + markers
                                              + sleep, no payload replay)
```

Every step above is field-proven in this repo (research/01 §6, lessons 1–16) with
one exception: the simulation-marker pair is only proven on the marker-only path
(review finding 4). Ordering note: whether constants are set before or after the
tags has not been shown to matter — both orders appear in working integrations;
what *is* load-bearing is that token, constants, tags, options and `ePresentStart`
all carry the same frame token.

---

## 5. Streamline ownership decisions

- **We are the Streamline application.** Own `sl.interposer.dll` loaded from the
  mod's folder; `slInit` with manual hooking, `eUseFrameBasedResourceTagging`, and
  **without** `eAllowOTA | eLoadDownloadedPlugins` (OTA plugin mixing caused a
  wrong-capability failure in the field).
- **Adopt OptiScaler's `sl.dlss_g` JSON patches — five edits** (concept, not code —
  GPL): clear `hooks` and `exclusive_hooks` (we own Present), clear external
  feature tags, `vsync.supported=true`, `external.hws.required=false` (HAGS gate).
  CONFIRMED mechanism via `slOnPluginLoad` hook. Risk note (review finding 8): the
  vsync/HAGS edits deliberately defeat vendor gates — the same class of
  NVIDIA-relations risk we cite when declining fakenvapi. Decision: the
  hooks/tags edits are integration-necessary and kept; the vsync/HAGS-gate edits
  ship OFF by default and are user-opt-in, documented as such.
- **Coexistence is a first-class requirement:** unwrap chain on every captured
  interface (Streamline IID, ReShade IID); caller-module filtering so overlays get
  the unwrapped object; mirror REFramework's `sl.dlss_g` swapchain-recreation
  re-hook pattern; stand down our pacer when DLSS-G's own pacer runs.
- **Stand-down logic:** if the title already ships native DLSS-FG (CVar probe
  `r.Streamline.*`, or `sl.dlss_g.dll` beside the exe), the mod defaults to OFF.
  Further stand-down/degrade signals the triage must check (review findings 5, 14):
  HAGS off (unless the opt-in gate patch is enabled), FP16/scRGB HDR swapchain
  (`eFailHDRFormatNotSupported`), OS/driver minimums, undetected-DRS ambiguity,
  and more than one equal-sized primary view per frame (split-screen /
  instanced stereo → DEGRADED/OFF; interpolating one backbuffer with one camera's
  constants is plausibly wrong with no diagnostic).
- **Legal/distribution boundary (open, must close before any generic release —
  review finding 8):** the mod currently redistributes seven NVIDIA binaries
  (SL 2.12.0 payload incl. `sl.dlss_g.dll`); Streamline source is MIT but the NGX
  components carry the NVIDIA RTX SDKs license (no stand-alone distribution, no
  reverse engineering). Options: legal review of bundling vs. having users source
  the NVIDIA DLLs themselves (OptiScaler's INI wording suggests the latter model).
  Unresolved; tracked in the integration plan as a Phase-0/1 gate.

---

## 6. Alternative architectures considered and rejected

| Variant | Verdict | Reason |
|---|---|---|
| A — UE-level hook as the primary integration | **Rejected as primary** | No stable ABI in shipped builds; struct churn per minor version; LWC break at 5.0. Acceptable only as optional Tier B (research/02 §8). |
| B — RHI-level hook (`FD3D12DynamicRHI`, `FRHICustomPresent`) | **Rejected** | Not exported, not installable from outside, monolithic/stripped builds (research/02 §1.3). |
| C — pure DXGI/D3D12 + full heuristic resource discovery | **Rejected** | MV discovery has no prior art and structural blockers; HUD-less heuristics cost ~3200 lines and still ship a ~20-game blacklist (research/04 §1.7, research/05 §3.2). |
| C′ — pure DXGI + upscaler tap, no engine adapter at all (exact OptiScaler model) | **Viable fallback**, kept as the degraded mode | Proven to run; camera quality impact unknown. Our Tier B exists precisely to beat this baseline — if the A/B shows no benefit, Tier B shrinks to nothing and we converge on C′. |
| D — hybrid: generic core + engine adapter + game profile | **Chosen** | Matches the evidence: 80–85 % core, thin adapter, INI-only profiles. |
| FSR3-FG output instead of DLSS-G | Out of scope | Different product; but the `slfg/` boundary would admit an alternative FG backend later (OptiScaler proves the seam exists). |

---

## 7. Trade-offs and accepted risks

- **The scope gate excludes real games** (D3D11 UE4 titles, non-DLSS titles, Vulkan
  titles). Accepted: DLSS-G's own API constraint plus the MV-provenance result make
  these categorically different products.
- **UE 5.3+ SR-without-FG titles are a thin population** (NVIDIA bundles SR+FG in
  one plugin from 5.2). The sweet spot is UE 5.0–5.1 plus 4.26/4.27-with-DLSS plus
  titles that shipped the SR-only plugin. Accepted and documented; the stand-down
  probe handles the rest.
- **Reflex is a hard runtime gate** (pink-overlay failure) and fakenvapi-style
  spoofing is explicitly not adopted (GPL + NVIDIA-relations risk). RTX 40+ only.
- **Anti-cheat titles are out of scope.** Proxy DLLs get kicked by BattlEye by
  filename; EAC policy UNKNOWN. The candidate list deliberately avoids both.
- **HUD-less remains unsolved in the general case** — everywhere, including for
  NVIDIA (in-engine cooperation) and OptiScaler (blacklist). We ship `off` as a
  safe default and treat `ngx-output` as the experiment with the best cost/benefit.
- **The camera A/B could invalidate Tier B.** If identity matrices are visually
  indistinguishable, the UE camera adapter becomes dead weight. That outcome is a
  *win* (simpler product); the architecture loses nothing by planning for it.
- **First-party competition is real and unaddressed by injection cleverness**
  (review finding 9): NVIDIA Smooth Motion delivers driver-level FG for DX11/DX12
  titles without native FG on RTX 40/50 — the same use case on the same hardware
  this project is gated to — and Lossless Scaling/AMD AFMF serve the same class
  commercially. The product argument for this project is therefore the *quality
  delta* from real depth/MV/(camera) inputs versus blind driver interpolation.
  That delta is unmeasured; E1 gains a third arm (Smooth Motion vs. our FG on the
  same scene) to measure it. If the delta is negligible, this project is a
  research artifact, not a product — better to know in Phase 0.
- **Maintenance load and payload drift** (review finding 16): `sl.dlss_g` is
  binary-only; the 16 field-proven lessons are proven against SL 2.12.0 with OTA
  off. Newer SL/driver payloads (flip metering, pacing changes) can invalidate
  behavioural lessons without any header change. The plan carries an explicit
  SL-payload update policy; the realistic load is one maintainer × N games ×
  game patches × SL/driver drift — OptiScaler's 55-quirk history is the curve to
  expect, not an anomaly.
