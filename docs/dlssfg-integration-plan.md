# DLSS-FG Injection — Integration Plan

Status: plan, not started. Grounded in
[dlssfg-portability-research.md](./dlssfg-portability-research.md) and
[dlssfg-architecture.md](./dlssfg-architecture.md), revised after the adversarial
review ([research/08-adversarial-review.md](./research/08-adversarial-review.md)).
Each phase lists exit criteria; a phase is not done until they hold. The plan is
deliberately experiment-first: the Phase-0 experiments decide how much of the
later work is even necessary.

Effort metric (review finding 1): progress is measured in **person-days per port,
classified by where the work landed** (core mechanism / adapter / profile /
diagnostics) — not in line counts. Each port phase ends with that number written
down.

Guiding constraints:
- The shipping mod for Beast of Reincarnation must keep working after every phase
  (it is the Game-A regression baseline).
- No GPL code is copied — OptiScaler / dlssg-to-fsr3 / Special K are concept
  sources only. Reusable code may come from ReShade (BSD-3), CyberFSR2 / fakenvapi
  (MIT) where noted, with attribution.
- Everything stays fail-closed: a discovery/validation failure disables the feature,
  never crashes the game and never publishes unvalidated data.

---

## Phase 0 — Instrumentation and decisive experiments (in the current mod)

**Objective:** Answer the three open questions that shape everything downstream,
using the game we already have running, before writing any new architecture code.

**Required changes:**
1. **Experiment E1 — camera-matrix A/B/C (the most important one).**
   Add `[DLSSG] CameraConstantsMode = real | approximated` where `approximated`
   feeds identity `clipToPrevClip` + INI near/far/FOV + canonical basis (the
   OptiScaler operating point) instead of the FSceneView-derived values.
   **Primary, objective exit criterion:** the SL ImGui "Dynamic Objects" view —
   with correct matrices, camera-induced motion must read as static (near-black);
   with identity matrices it must not (review finding 17.3). Captured footage
   (same scene, pan + strafe + fast rotation) is the secondary, subjective check.
   **Third arm (review finding 9):** NVIDIA Smooth Motion on the same scene, to
   measure the quality delta that is this project's entire product argument
   against driver-level FG. This decides whether the UE camera adapter (Tier B)
   is a quality requirement or optional polish — and whether the project beats
   the driver at all.
2. **Experiment E2 — NGX `Output` as HUD-less.** One PIX/RenderDoc capture of the
   frame: is the SR Output written before Slate/UMG composition? If yes, tag it as
   `kBufferTypeHUDLessColor` behind a switch and A/B UI ghosting on fast pans.
3. **Experiment E3 — DLSS-RR parameter probe.** Log whether the game's NGX
   parameter object ever carries the DLSS-RR view/projection parameters
   (`nvsdk_ngx_params_dlssd.h`) — if UE titles with Ray Reconstruction expose
   matrices through NGX, that is a free, engine-independent camera source for
   those titles.
4. Structured logging of: queue topology (multiple DIRECT queues? `ResizeBuffers1`
   ever called?), view cadence at the camera hook (how many distinct view objects
   per presented frame — also the split-screen/instanced-stereo stand-down
   signal), NGX evaluate cadence vs. present cadence, subrect variance over N
   frames (dynamic-resolution detection), and the live Streamline validator
   warnings (which `sl::Constants` fields this build is already being warned
   about — never checked so far).
5. **L1 — legal/distribution gate (review finding 8).** Before any generic
   release: analyse the NVIDIA RTX SDKs license against the seven vendored
   NVIDIA DLLs; decide bundle-vs-user-sourced distribution; write the decision
   down. Also fix the internal inconsistency: the "no signature-check bypasses"
   hard rule and the nvngx-proxy route cannot both stand — this plan drops the
   nvngx route and keeps the rule.

**Affected modules:** `dlssg.cpp`, `viewstate.cpp`, `config.h`, overlay.
**Dependencies:** none.
**Technical risks:** low — all switches, no refactoring.
**Validation strategy:** archived diag logs + captured footage per experiment,
documented in `docs/research/` as E1/E2/E3 addenda with a verdict line each.
**Exit criteria:** E1–E3 each have a written CONFIRMED/REFUTED verdict against
their objective criteria; L1 has a written distribution decision.

---

## Phase 1 — Extract the FG core (library boundary inside this repo)

**Objective:** Separate the engine-agnostic 80–85 % from the rest without changing
behaviour. The mod becomes the first consumer of `dlssfg/core` + `dlssfg/taps`.

**Required changes:**
- Carve out `core/slfg` (SL lifecycle, frame tokens, constants/tags/options every
  frame, Reflex/PCL chain incl. marker-only advance, self-healing tag retry),
  `core/pacing`, `core/capture` (swapchain/factory hooks, device/queue capture),
  `taps/ngx` from `dlssg.cpp`/`gfxinit.cpp`/`swapchain.cpp`/`streamline.cpp`.
- Define the three interfaces from the architecture doc: `IFrameInputTap`,
  `ICameraProvider`, `IEngineAdapter`. The current FSceneView hook becomes the
  first `ICameraProvider` (`quality = EXACT`); the Phase-0 `approximated` mode
  becomes the `static` provider.
- The 16 field-proven design lessons (research/01 §6) move into the core as code +
  comments/asserts, so no port can silently drop one.
- xmake: build `dlssfg-core` as a static lib; the BoR mod links it.

**Affected modules:** all FG-related translation units; no gameplay/camera-tweak code.
**Dependencies:** Phase 0 (the providers exist as switches already).
**Technical risks:** regression risk in the working FG path — mitigate by A/B
against the pre-refactor build on the same scene (FG heartbeat + `[FG-time]`
instrumentation exist for exactly this).
**Validation strategy:** BoR runs with identical FG behaviour (heartbeat rates,
latency figures) before/after; fail-closed paths exercised by forcing each
provider/tap to fail.
**Exit criteria:** BoR ships from the refactored tree; `core/` and `taps/` have no
includes from game-specific or UE-specific headers.

---

## Phase 2 — Presentation-capture hardening (the OptiScaler/ReShade lessons)

**Objective:** Make `core/capture` survive environments other than this one game.

**Required changes:**
- Unwrap chain (Streamline IID / `slGetNativeInterface`, ReShade IID) on every
  captured factory/swapchain/queue.
- Dummy-swapchain filters (usage flags, 1×1/176×1, window-class checks).
- `ResizeBuffers1` per-buffer queue array: detect and bail out of FG rather than
  guess.
- `sl.dlss_g` JSON patching via `slOnPluginLoad` hook: clear `hooks`/
  `exclusive_hooks` + external tags, `vsync.supported=true`,
  `external.hws.required=false` (reimplemented from the documented mechanism, not
  copied).
- REFramework-style re-hook around DLSS-G swapchain recreation
  (`LdrRegisterDllNotification` + `linkSwapchainToCmdQueue` awareness).
- Caller-module filtering so overlays (Steam/Discord/RTSS/NV App) receive
  unwrapped objects; ReShade chainload kept as today.
- Multi-name loader (`dxgi`/`version`/`winmm`/`.asi`) with export forwarding from
  System32.

**Affected modules:** `core/loader`, `core/capture`, `core/slfg`.
**Dependencies:** Phase 1.
**Technical risks:** medium — hook-order bugs manifest as startup crashes in
someone else's environment, not ours. The conflict matrix (RTSS, overlays, ReShade)
needs actual machines/test time.
**Validation strategy:** BoR with ReShade + Steam overlay + RTSS + NVIDIA overlay
active simultaneously; synthetic dummy-swapchain unit tests against a headless
D3D12 app we control.
**Exit criteria:** BoR unaffected; the capture layer logs (not crashes) on every
filtered/unwrapped case; a minimal in-repo D3D12 test app runs the full capture →
slfg path.

---

## Phase 3 — Unreal adapter v1 (kill the game-specific bytes)

**Objective:** Replace the two game-specific byte signatures + fixed offsets with
discovery that holds across UE titles of the same family.

**Required changes:**
- `engines/unreal/detect`: PE VersionInfo → branch string (`++UE5+Release-5.4`) →
  `FEngineVersion` AOB → feature probing (MOVSD/ADDSD float-vs-double decode) as a
  cascade; result is a *hint*, never a layout proof.
- `engines/unreal/camera`: FSceneView-constructor discovery via string anchors
  (`"r.TranslucentSortPolicy"` + `"vr.InstancedStereo"` xrefs, bddisasm-assisted),
  then offset *search* + content validation (orthonormal 3×3, reversed-Z projection
  shape, ViewRect == NGX subrect) instead of fixed offsets. Known-good per-family
  offset packs remain as the fast path; `CameraSiteOverride` remains as the escape
  hatch. View filtering: primary view only, previous-frame cache keyed by view.
- `engines/unreal/cvars`: IConsoleManager bridge via string anchors
  (`"r.DumpingMovie"` / `"vr.pixeldensity"` technique); migrate the
  `r.ScreenPercentage` / `r.NGX.*` usage off the Dumper-7 SDK; add the native-FG
  stand-down probe (`r.Streamline.*` present → default OFF).
- Delete the FG path's dependency on `src/SDK/` entirely (it is already zero except
  the optional self-kick — make that go through the CVar bridge).

**Affected modules:** `engines/unreal/*`, `providers/camera/*`, `discovery/*`.
**Dependencies:** Phase 1; E1 verdict decides how much effort the camera work
deserves (if `approximated` is visually equivalent, the offset search shrinks to a
nice-to-have).
**Technical risks:** high on the camera discovery — UEVR proves feasibility
(4.8–5.4) but the exhaustive-disassembly anchor walk is real engineering. Mitigated
by: the static provider is always beneath it, so failure degrades, never blocks.
**Validation strategy:** on BoR, the discovered site/offsets must equal the known
RVAs/offsets (ground truth); the validators must reject deliberately corrupted
candidates.
**Exit criteria:** BoR runs FG with **zero** game-specific byte patterns in the FG
path (profile INI empty), discovery report logged at startup.

---

## Phase 4 — Automatic discovery & stand-down as a product feature

**Objective:** A single binary that can be dropped next to an arbitrary UE title
and either arms itself or explains why not.

**Required changes:**
- Startup triage report: engine + version family, D3D12 yes/no, native DLSS-SR
  present (nvngx_dlss.dll / NGX activity), native FG present (stand down), Reflex
  capability, **plus the environment gates the review flagged as missing
  (finding 5): HAGS on, swapchain HDR format (FP16/scRGB unsupported), OS/driver
  minimums, dynamic-resolution detection, multi-view count** — verdict
  `ARMED / DEGRADED (static camera) / STOOD_DOWN (reason)`.
- Overlay surfaces the triage + provider quality tier (EXACT/FITTED/APPROXIMATED).
- Profile loader: `profiles/<exe-name>.ini` overrides, shipped empty.
- Optional: `providers/camera/fit` prototype (numeric clipToPrevClip recovery)
  behind a debug switch — only if E1 showed real matrices matter.

**Affected modules:** `discovery/`, `engines/unreal/detect`, overlay, profiles.
**Dependencies:** Phases 2–3.
**Technical risks:** low-medium; mostly integration and honest reporting.
**Validation strategy:** run against the Phase-5/6 candidates *before* porting —
triage must classify them correctly without any game work.
**Exit criteria:** the triage verdict is correct on ≥5 UE titles (including at
least one native-FG title that triggers stand-down and one non-DLSS title that
reports the missing precondition).

---

## Phase 5 — Second game: Lies of P (UE4.27 + DX12 + SR, no native DLSS-FG)

**Objective:** First real portability test, deliberately crossing the biggest
version boundary (UE4 float world vs UE5 double world) while prior art (LukeFZ's
FG mod for the same binary) provides an external black-box reference.

Note on ordering (review finding 10): the research (§11.13) recommends Deep Rock
Galactic first, for its in-binary DX11↔DX12 switch. This plan deliberately
diverges: crossing the float/double family boundary early de-risks the largest
structural unknown of the UE adapter, and Lies of P is the only candidate with an
existing FG mod on the identical binary to compare against. DRG follows in
Phase 6 as the API-mode control. Precondition before committing: verify Lies of
P's engine version and default renderer from the installed binary (both currently
UNVERIFIED — the "DX11 default" claim in earlier drafts was unsupported); if the
preconditions fail, swap Phases 5 and 6.

**Required changes:** whatever the port demands — the *measurement* is how much
that is, in person-days classified core/adapter/profile. Target: profile-INI-only
*given existing quirk mechanisms*; accepted: small additions to the UE adapter
(float-family offset pack) or new quirk mechanisms (counted as core work);
failure: game-specific code in core.
**Dependencies:** Phase 4.
**Technical risks:** UE4.27 camera layout (float matrices) is the untested half of
the adapter; WinGDK lessons don't apply (Steam build, Denuvo removed).
**Validation strategy:** the Proof-of-Portability checklist (§below); black-box
comparison (output smoothness, pacing, UI artifacts) against the third-party FG
mod on identical scenes — it is closed source and replaces FSR2 inputs rather
than tapping DLSS-SR, so it bounds expectations, it does not define correctness.
**Exit criteria:** DLSS-G interpolates correctly (2x presented rate, no pink
overlay, UI ghosting no worse than the reference mod), with a written diff of
what the port actually required, classified GENERIC/UNREAL/GAME, plus the
person-day count.

---

## Phase 6 — Third game: Deep Rock Galactic (UE4 API control) or Silent Hill 2 Remake (UE5.1)

**Objective:** Break the remaining untested axis. DRG offers DX11↔DX12 in one
binary (API control + the "no DLSS active" negative case — note it defaults to
DX12, review finding 10); SH2R is the most on-profile UE5.1 target (SR, no native
FG) pending Denuvo verification. Pick by what Phase 5 left untested.

**Satisfactory as reference upper bound, not "correctness oracle"
(review finding 7):** native FG has real engine matrices, engine HUD-less and its
own pacing — an A/B against it measures the sum of all differences, not our
integration's correctness. Method: sequential sessions (Session A native FG,
Session B our injection with the game's FG disabled), never simultaneous.
Prerequisite spike with its own go/no-go: **two Streamline instances in one
process** — a native-FG title loads StreamlineCore and hooks Present even with
`r.Streamline.Load.DLSSG=0` (Streamline issue #77), and our stand-down logic must
be explicitly overridden for the experiment. If the coexistence spike fails, the
comparison is done across titles instead, and that is written down.

**Required changes / risks / validation:** as Phase 5.
**Exit criteria:** two consecutive ports needed no core changes and no new
adapter *mechanisms* (new offset packs / profile-selectable quirk flags are
acceptable and counted); the Satisfactory reference comparison (or its documented
infeasibility) is written up.

---

## Phase 7 — Minimise game profiles

**Objective:** Convert everything learned in Phases 5–6 into discovery/validation
so the profile surface shrinks toward empty.

**Required changes:** promote recurring quirk flags into detected behaviours;
extend validators; HUD-less decision (adopt `ngx-output` per family, or keep
`off`); document the supported-title policy; write the SL-payload update policy
(when the vendored Streamline payload is lifted, all 16 lessons re-validate on
every supported title — budget it).
**Exit criteria:** fresh on-profile UE titles arm in DEGRADED or ARMED mode with
an empty profile in ≥4 of 5 documented attempts (review finding 2: a 2-of-3
sample is statistically meaningless); every failure case produces either a new
detected behaviour or a documented, honest limitation.

---

## Phase 8 — Other-engine evaluation (scouting, not porting)

**Objective:** Validate the `IEngineAdapter` boundary against a non-UE engine on
paper + a spike, before committing.

**Required changes:** none to core (that is the test). Spike: run the triage
binary against an Anvil/Snowdrop title (AC Mirage / Avatar) — both DX12 + SR
without FG; expected blockers: Denuvo/Ubisoft Connect injection, camera provider
= static-only.
**Exit criteria:** written go/no-go with the measured core-reuse percentage
(research estimate: 75–80 %); explicit non-goals list re-confirmed (Unity, id
Tech/Vulkan, Creation Engine).

---

## Proof of Portability — when may we call this portable?

Two similar games working is not proof. The claim "UE-generic" requires all of:

1. **Cross-family:** FG works on ≥1 title per family — F2 (4.26/4.27 float),
   F3 (5.0–5.2), F4 (5.3+) — with the same core binary.
2. **Cross-API-mode:** one title verified under DX12 where DX11 is an *available
   mode* in the same binary (DRG or Lies of P; note DRG defaults to DX12 —
   review finding 10), including the negative case (DX11 selected → clean
   stand-down).
3. **Discovery, not luck:** on every title, camera discovery either (a) finds the
   site with validators passing and *without* per-game patterns, or (b) cleanly
   degrades to `static` with the triage saying so. A silent wrong-but-plausible
   camera (the handedness trap) counts as a failure — verify with the SL ImGui
   alignment view per title.
4. **Negative controls behave:** a native-FG title stands down; a non-DLSS title
   reports the missing precondition; a Vulkan/D3D11 title refuses politely.
5. **Update survival:** at least one game update or DLSS-plugin-version change on
   a supported title without breakage (or with a triage-explained degradation).
6. **Coexistence:** one title verified with ReShade + Steam overlay + RTSS
   simultaneously active.

---

## Standing risks (tracked, not solved by planning)

- **E1 could invalidate the premise of Phase 3's hardest work** — that is why E1
  is Phase 0. Both outcomes are useful.
- **E1's third arm could invalidate the product premise:** NVIDIA Smooth Motion
  (driver-level FG, DX11/DX12, officially on RTX 40+) covers "add FG where there
  is none" on exactly this project's hardware population; Lossless Scaling and
  AMD AFMF serve the same class. If the measured quality delta from real
  depth/MV/camera inputs is negligible, the generic layer is not worth its
  maintenance cost (review finding 9).
- **Legal/distribution is unresolved** until L1 closes: seven vendored NVIDIA
  binaries vs. the RTX SDKs license, plus per-title game EULAs/ToS (a column the
  candidate matrix should carry). No public generic release before L1
  (review finding 8).
- **Reflex/HAGS/driver gates** shift with NVIDIA driver releases; the JSON-patch
  mechanism is an undocumented seam that NVIDIA may close (LIKELY stable short-term
  — OptiScaler depends on it publicly). The vsync/HAGS-gate patches are
  user-opt-in, mirroring the fakenvapi risk reasoning.
- **Maintenance reality:** one maintainer × N games × game patches × SL/driver
  drift. OptiScaler's 55 quirk mechanisms and ~190 title entries accumulated over
  years are the expected curve, not an anomaly (review findings 2, 16). The
  supported-title list stays small and curated; "works everywhere" is explicitly
  not the promise.
- **Input auto-detection false positives** are a real cost class: OptiScaler had
  to ship `DisableFSR2Inputs`/`DisableFSR3Inputs` for this very game. Our taps/
  layer needs the same kill switches per input source from day one
  (review finding 12).
- **Anti-cheat/Denuvo titles remain out of scope**; the candidate list is chosen
  to avoid them, and this must stay a documented product boundary.
- **UE 5.3+ SR-without-FG titles are scarce** (plugin bundling); market reality,
  not an engineering problem.
- **HUD-less quality ceiling** without engine cooperation is real and shared by
  every prior-art project; we do not promise to beat it.
