# 06 — Unreal Engine Version Landscape for a Generic DLSS-FG Injection Layer

**Research Agent 6.** Scope: which UE version differences matter for a generic DLSS Frame-Generation
injection layer, and how to detect engine version + the few structures we actually need at runtime.

**Confidence tags:** `CONFIRMED` (read it in source / official docs), `HIGH_CONFIDENCE`,
`LIKELY`, `SPECULATIVE`, `UNKNOWN`.

**Scope correction received mid-task (from Agent 1):** the target game is **UE 5.4**, and our FG path
has **no UObject access at all** — it uses a *FSceneView-style pattern hook with fixed offsets* for the
camera matrices, plus CVar access in the neighbouring upscaler feature (`r.NGX.*`,
`r.ScreenPercentage` currently via UObjects). The minimal UE surface whose stability must be judged is
therefore:

* **(a)** camera matrices / FSceneView-ish layout across versions,
* **(b)** IConsoleManager / CVar access,
* **(c)** engine-version detection.

Sections 1–3 keep the broader version-family analysis (needed to know *which* games a generic layer
could ever cover), but the stability verdicts in **§3.5** and **§7** are written for exactly (a)/(b)/(c).

---

## 0. Sources actually read (not just searched)

Local clones under
`C:\Users\PEINEL~1.PAS\AppData\Local\Temp\claude\C--Daten-Repos-BeastOfReincarnation-CameraTweaks\f7b0d407-d2d5-40b6-a5e1-816b8c5b5009\scratchpad\ue-versions\`:

| dir | repo | commit read |
|---|---|---|
| `ue4ss/` | github.com/UE4SS-RE/RE-UE4SS | `1c1a149` (2026-08-08) |
| `dumper7/` | github.com/Encryqed/Dumper-7 | `b88241b` (2026-08-06) |
| `patternsleuth/` | github.com/trumank/patternsleuth | HEAD (UE4SS's AOB engine) |
| `uevr/` | github.com/praydog/UEVR | HEAD |
| `uesdk/` | github.com/praydog/UESDK | HEAD (UEVR's `sdk::` layer — **the single most relevant repo for us**) |
| `uml/` | UnrealEngineModLoader | HEAD |

`Re-UE4SS/UEPseudo` (UE4SS's UE-type library) could not be cloned — it is SSH-only / not public
(`fatal: could not read Username`). `UNKNOWN` whether it is private or renamed.

---

## 1. Version families

### 1.1 The break table

Everything below is a break that a *generic* UE injector has to branch on. "Relevance" is scored for
**our** FG layer (camera matrices + CVars + present-side FG), not for a full SDK.

| # | Break | Version | Evidence | Relevance to us |
|---|---|---|---|---|
| B1 | `FFixedUObjectArray` → `FChunkedFixedUObjectArray` for `GUObjectArray` | **4.21** | `CONFIRMED` — Dumper-7 `ObjectArray.cpp:18,28`: "Default UE4.11 - UE4.20" / "Default UE4.21 - UE5.7" | none (no UObject in FG path) |
| B2 | RDG (`FRDGBuilder`) introduced; renderer progressively ported | **4.22** intro, mostly complete **4.26**, total in UE5 | `LIKELY` (community/engine history; not verified in source this pass) | medium — determines whether an injected pass can be hooked at a stable place |
| B3 | `GNames` (`TStaticIndirectArrayThreadSafeRead<FNameEntry>`) → `FNamePool` | **4.23** | `CONFIRMED` — patternsleuth `fname.rs` `FNamePool` doc comment: "On UE 4.23+ this is the FNamePool struct's static address. On pre-4.23 this is the address of the static pointer to TStaticIndirectArrayThreadSafeRead<FNameEntry>" | none |
| B3b | pre-4.23 GNames indirect-array size 0x408 (4.07–4.21) → 0x808 (4.22) | 4.22 | `CONFIRMED` — same file, comment on the `B9 08 04 00 00` / `B9 08 08 00 00` patterns | none |
| B3c | `FName::Number` is `uint32` on ≤4.23, `int32` after | 4.24 | `CONFIRMED` — Dumper-7 `UnrealTypes.cpp:370` "The number is uint32 on versions <= UE4.23" | none |
| B4 | `UProperty` (a UObject) → `FProperty`/`FField` (not UObjects) | **4.25** | `CONFIRMED` — Epic/community; Dumper-7 branches on `Settings::Internal::bUseFProperty` everywhere | none directly; but it is *the* reason a full-SDK dumper needs two code paths |
| B5 | Official NVIDIA **DLSS-SR** UE plugin exists (mainline UE, not NvRTX branch) | **4.26** | `CONFIRMED` — NVIDIA announcement 2021-02-11 for UE 4.26 (§5.1) | high — tells us which games already have SR data |
| B5b | Official **DLSS-FG / Streamline** plugin ships with the engine version | **5.2** (5.0/5.1/4.27 only via source patch) | `CONFIRMED` — NVIDIA: *"Only the 5.2 version of DLSS contains the Streamline/Frame Generation plugin"* (§5.1) | **critical** — defines the "already has FG" boundary |
| B6 | **LWC**: `FVector`→`FVector3d`, `FMatrix`→`FMatrix44d` (double) | **5.0** | `CONFIRMED` — Epic LWC docs; Dumper-7 `Settings.cpp:38-57` detects it by testing whether reflection reports `FVector::X` as a `DoubleProperty`; UEVR carries two struct templates `FSceneViewInitOptionsT<float>` / `<double>` | **critical** — every offset past a matrix in FSceneView-family structs shifts |
| B7 | **TSR** becomes the default AA/upsampler | **5.0** | `CONFIRMED` — UE 5.0 release notes: "Temporal Super Resolution is the default anti-aliasing method and is enabled for all projects" | high — changes which upscaler owns jitter/history |
| B8 | `r.BasePassOutputsVelocity` → **`r.VelocityOutputPass`** | **5.0** | `HIGH_CONFIDENCE` — UE forum deprecation reports on 4.27→5.0 conversion | high — motion-vector completeness |
| B9 | `r.DefaultFeature.AntiAliasing` / `r.PostProcessAAQuality` joined by **`r.AntiAliasingMethod`** | **5.0** | `HIGH_CONFIDENCE` — UE5 AA docs | medium |
| B10 | **D3D12 becomes the default RHI** for new Windows projects | **5.0** | `CONFIRMED` — UE 5.0 release notes: "Newly created projects in Unreal Engine 5 will use DX12 by default… DX12 is now the recommended RHI for Windows PCs" | **critical** — DLSS-G/Streamline is DX12-only in practice |
| B11 | `FStructBaseChain` inserted into `UStruct` | **5.3** | `CONFIRMED` — Dumper-7 `OffsetFinder.cpp:784` "FStructBaseChain was added in UE5.3" | none |
| B12 | `UStruct::MinAlignment` `int32`→`int16` | **5.6** | `CONFIRMED` — Dumper-7 `UnrealObjects.h:213` | none |
| B13 | `UEnum::Names` becomes new `FNameData` container (two parallel arrays) | **5.6+** | `CONFIRMED` — Dumper-7 `OffsetFinder.cpp:600` "On UE5.6+ there are two arrays…", flag `bIsNewUE5EnumNamesContainer` | none |
| B14 | `EClassCastFlags` offset `0x10`→`0x18` | **5.7** | `CONFIRMED` — Dumper-7 `Offsets.h:148` "0x10; // 0x18 on UE5.7" | none |
| B15 | `FChunkedFixedUObjectArray` field order changed | **5.8 dev builds** | `CONFIRMED` — Dumper-7 `ObjectArray.cpp:36` "UE5.8 Developement Build" | none |
| B16 | `ProcessEvent` vtable index | drifts continuously, no single break | `CONFIRMED` — Dumper-7 never hardcodes it; it scans `UObject`'s vtable for a function whose body tests `UFunction::FunctionFlags` against `0x400` and `0x400000` (`Offsets.cpp:23-34`) | none for FG |

Optional compile-time flags cut *across* versions and are, for a reverse-engineer, indistinguishable
from version breaks: `WITH_CASE_PRESERVING_NAME` (adds `DisplayIndex` to FName, sizeof 0x8→0xC/0x10)
and `FNAME_OUTLINE_NUMBER` (moves `Number` into the FNameEntry, sizeof→0x4).
`CONFIRMED` — Dumper-7 `OffsetFinder::InitFNameSettings()` (`OffsetFinder.cpp:307-383`) distinguishes
all four combinations *statistically*, by counting how many object names have `Number ∈ [1..4]`
(≥3 % ⇒ normal names, <3 % ⇒ outline-number). This is the clearest available proof that **version
number alone does not determine layout** — Dumper-7 deliberately never asks for a version.

### 1.2 The families

Grouping the breaks by *what a generic FG layer has to do differently*:

**F0 — "Pre-modern UE4" (4.8 – 4.21)** — `HIGH_CONFIDENCE`
No RDG, legacy `GNames`, `FFixedUObjectArray`, `UProperty`, DX11 in practice, no DLSS plugin ever
existed. Float world. Camera path: `FSceneViewProjectionData` layout already the same as today
(see §3.4). **Verdict: out of scope for FG** — no upscaler, no DX12, no motion-vector guarantees.

**F1 — "Late UE4, pre-FProperty" (4.22 – 4.24)** — `HIGH_CONFIDENCE`
RDG appears (B2), `FNamePool` at 4.23 (B3), still `UProperty`. Float FSceneView. No official DLSS.
`r.BasePassOutputsVelocity` era. **Verdict: out of scope**; only reachable via a fully generic
"add an upscaler from scratch" approach, which is a different project.

**F2 — "UE4 DLSS-capable" (4.25 – 4.27)** — `HIGH_CONFIDENCE`
`FProperty` (B4), `FNamePool`, RDG mature by 4.26, **DLSS-SR plugin available** (B5), TAA/TAAU only,
**DX11 default with DX12 opt-in** (B10 is a UE5 change), float `FMatrix`/`FVector`.
4.27 is the last UE4 and by far the most-shipped UE4 minor (see §6). **This is the one UE4 family
worth supporting**, and its distinguishing feature for us is *float matrices + frequently DX11*.

**F3 — "UE5 early" (5.0 – 5.2)** — `HIGH_CONFIDENCE`
LWC/double matrices (B6), TSR default (B7), `r.VelocityOutputPass` (B8), `r.AntiAliasingMethod` (B9),
**DX12 default** (B10), Nanite/Lumen/VSM change depth+velocity semantics. **First family where FG is
realistic.** Note the internal split: **5.0/5.1 have no stock Streamline/FG plugin** (B5b) — so they
are pure injection targets — while **5.2** is the first version where a game *could* have shipped
native FG.

**F4 — "UE5 modern" (5.3 – 5.6)** — `HIGH_CONFIDENCE` — **our target family (5.4)**
Same double-precision world as F3, plus reflection-layer churn irrelevant to us (B11/B12/B13). What
*is* relevant: 5.3+ tightened the renderer (VSM/Lumen/substrate work), 5.4 reworked TSR and added
faster HWRT, and internal render-thread structs (`FSceneView`, `FViewInfo`, `FSceneViewState`) keep
changing shape between minors. **Fixed FSceneView offsets are a per-minor commitment here, not a
per-family one.**

**F5 — "UE5.7+ / future" (5.7, 5.8-dev)** — `LIKELY`
B14/B15 prove Epic is still moving core structs. Treat as "unknown until sampled".

**Recommended family count for our layer: 3 that matter (F2, F3, F4) + 1 "reject politely" bucket
(F0/F1) + 1 "unknown" bucket (F5).** The single hard split inside that is **B6 (float vs double)** —
it is the only break that changes the *stride* of the structures we touch.

---

## 2. Automatic engine-version detection

Five independent mechanisms exist. Ranked by cost/robustness for us:

### 2.1 PE VersionInfo resource (cheapest, do it first)
`LIKELY` (not verified against a corpus this pass). Shipped `<Game>-Win64-Shipping.exe` normally
carries `FileVersion`/`ProductVersion` like `4.27.2.0` or `5.4.4.0`, because UBT stamps the engine
version into the resource. Cost: one `GetFileVersionInfo` call, no scanning.
Caveats: publishers routinely overwrite it with the *game's* version (`1.0.3.0`), and modular builds
put the useful value on the DLLs, not the exe. **Use as a hint, never as the authority.**

### 2.2 `FEngineVersion` immediate-store AOB (what UE4SS actually uses) — **best single method**
`CONFIRMED` — patternsleuth `resolvers/unreal/engine_version.rs:54-110`. It scans ~34 byte patterns
that all match the *code that constructs* `FEngineVersion`, i.e. a `mov dword [reg+disp], imm32`
where the immediate is `major | (minor<<16)`, e.g.

```
"C7 47 20 | 04 00 ?? 00 66 89 6F 24"        // mov [rdi+0x20], 0x000?0004 ; mov [rdi+0x24], bp
"C7 05 ?? ?? ?? ?? | 05 00 ?? ?? 66 89 ..." // global variant, UE5
```

then reads `u16` at the capture (major) and `u16`+2 (minor), and rejects anything outside
`4.1–4.27` / `5.x`. Notably it **explicitly refuses UE 4.0** because that pattern false-positives
(`// TODO 4.0 can false positive so ignore it`).

**Reliability, measured:** UE4SS ships `docs/patternsleuth-games.md`, a corpus of **1373 shipped
games** with per-resolver results. I parsed it (`CONFIRMED`, computed locally):

| | games |
|---|---|
| all AOBs resolved | **1212** |
| ≥1 AOB failed | **161** |

`EngineVersion` specifically failed on **32 / 1373 titles ≈ 2.3 %**. Per-version failure rate of the
*whole* resolver set:

```
ver     ok  fail   fail%          ver     ok  fail   fail%
4.10     0    20  100.0%          4.22    93     0    0.0%
4.11     0    25  100.0%          4.23    74     2    2.6%
4.12     1    25   96.2%          4.24    80     2    2.4%
4.13    35     0    0.0%          4.25    78     3    3.7%
4.14    23     1    4.2%          4.26    84     6    6.7%
4.15    36     2    5.3%          4.27   135    14    9.4%
4.16    37     2    5.1%          5.0     86    13   13.1%
4.17    34     4   10.5%          5.1     89     3    3.3%
4.18    56     3    5.1%          5.2     50     6   10.7%
4.19    73     0    0.0%          5.3     22     1    4.3%
4.20    60     2    3.2%          5.4      7     2   22.2%
4.21    59     3    4.8%
```

Two readings: (i) ≤4.12 is simply unsupported; (ii) **failure rate rises again at 4.27/5.0/5.2/5.4**,
which is where the large, custom-built AAA titles live. 5.4's 22 % is a 9-game sample — noisy, but
directionally consistent with "newer + bigger = more custom".

Most-failing resolvers across the corpus: `FTextFString` (117), `GUObjectArray` (64),
`EngineVersion` (32), `FNameCtorWchar` (21), `StaticConstructObjectInternal` (16), `FNameToString` (9).
**Our needs are not on that list** except indirectly — see §3.5.

### 2.3 Branch-name strings (`"++UE4+Release-4.27"` / `"++UE5+Release-5.4"`)
`CONFIRMED` — patternsleuth `EngineVersionStrings` resolver, `engine_version.rs:118-226`. Comment:
*"currently seems to be 4.22+"*. On PE it does **not** scan for the literal; it scans for the
signature cluster of three trivial accessors emitted next to each other

```
48 8D 05 [rel] C3 CC…CC   48 8D 05 [rel] C3 CC…CC   48 8D 05 [rel] C3 CC…CC
```

(`BuildSettings::GetBranchName` / `GetBuildDate` / `GetBuildVersion`), then validates the middle one
by checking the pointed-to UTF-16 text starts with a month name. That yields
`{branch_name, build_date, build_version}` — branch name is the `++UE5+Release-5.4` string. There is a
separate `BuildChangeList` resolver that recovers e.g. `"++UE4+Release-4.22-CL-0"` or `"main-CL-89524"`
by finding the `"Build: %s"` format string and disassembling into `GetBuildVersion`.

**Custom builds show up exactly here:** a studio on a private branch gets `main-CL-89524` or
`++Fortnite+Release-…`, not `++UE5+Release-5.4`. That is a *useful signal*: a non-`Release-x.y` branch
name should immediately downgrade confidence in any hardcoded offset table.

### 2.4 Feature probing instead of version numbers (Dumper-7 & UEVR) — **most robust**
Two independent, very different implementations, both `CONFIRMED`:

* **Dumper-7 asks the game's own reflection data.** `Settings.cpp:38-57`
  (`InitLargeWorldCoordinateSettings`): find the `Vector` struct, find member `X`, and test
  `XProperty.IsA(EClassCastFlags::DoubleProperty)`. Comment: *"If it's double we're on UE5.0, or
  higher, and using large world coordinates."* Same pattern for `bIsWeakObjectPtrWithoutTag`
  (compares `sizeof(FSoftObjectPath)`), `bUseUint8ArrayDim` (looks for `ArrayDim >= 0x000F0001`),
  `bUseFProperty` (set as a side effect of which child-offset heuristic succeeded,
  `OffsetFinder.cpp:741`). **Dumper-7 has no engine-version variable at all.**
* **UEVR asks the machine code.** `FFakeStereoRenderingHook.cpp:70-96`:
  ```cpp
  bool is_using_double_precision(uintptr_t addr) {
      utility::exhaustive_decode((uint8_t*)addr, 50, [&](INSTRUX& ix, uintptr_t ip) {
          if (ix.Instruction == ND_INS_MOVSD && … ) { /* "[UE5 Detected]" */ }
          if (ix.Instruction == ND_INS_ADDSD)      { /* "[UE5 Detected]" */ }
      });
  }
  ```
  i.e. it decodes `CalculateStereoViewOffset` / `CalculateStereoProjectionMatrix` and looks for
  scalar-**double** SSE instructions. `m_has_double_precision` then selects float vs double struct
  templates for the rest of the run (`:1022`).

**This is the technique we should copy.** It answers the only question we actually care about
(float or double matrices?) without trusting a version number, and it degrades gracefully on custom
builds.

### 2.5 Non-binary artefacts (weak, but free)
`LIKELY`: presence of `Engine/Binaries/ThirdParty/…`, `<Game>/Content/Paks/*.utoc`+`.ucas` (IoStore,
UE4.27-optional/UE5-default) vs plain `.pak`; `<Game>/Binaries/Win64/` DLL set;
`Engine/Config/BaseEngine.ini`-derived keys shipped in `<Game>/Config/DefaultEngine.ini`
(`[/Script/WindowsTargetPlatform.WindowsTargetSettings] DefaultGraphicsRHI=DefaultGraphicsRHI_DX12`).
`UNKNOWN` how reliably `ProjectVersion` maps to an engine version — it is the *game's* version, so:
useless for engine detection. Presence of `nvngx_dlss.dll` / `sl.*.dll` is a far better artefact
signal (see §5).

### 2.6 UE4SS's actual policy — and the escape hatch
`CONFIRMED` — `UE4SS/src/UE4SSProgram.cpp:633-654`: UE4SS auto-detects via the patternsleuth
`version_finder`, but supports an **ini override**:

```ini
[EngineVersionOverride]
MajorVersion=5
MinorVersion=4
```

and when overridden it *replaces the finder with a no-op lambda*
(`config.ScanOverrides.version_finder = [](auto&, auto&){};`). It additionally supports
per-game `VTableLayout.ini`, `MemberVariableLayout.ini`, and Lua-scripted signature overrides
(`UE4SS_Signatures/FName_Constructor.lua`, …) shipped as `assets/CustomGameConfigs/<Game>/`
(`CONFIRMED` — `docs/custom-game-configs.md`, which names Kingdom Hearts 3 as an example).
Exposed to mods as `UnrealVersion.GetMajor()/IsAtLeast(5,4)` (`docs/lua-api/classes/unrealversion.md`).

**Lesson for us:** even the most mature generic UE tool ships (1) auto-detection, (2) a manual
version override, and (3) a per-game override directory. Any generic FG layer needs the same
three-tier structure; auto-detection alone is not a shippable plan.

---

## 3. Automatic structure discovery — and what *we* actually need

### 3.1 Two philosophies

| | **Dumper-7** | **UE4SS / patternsleuth** | **UEVR / UESDK** |
|---|---|---|---|
| Approach | brute-force `.data` scan + structural validation; then derive *everything* from reflection | string-anchored AOB resolvers, async, cross-validated | string-anchored scans + **emulation** (bdshemu) + runtime struct probing |
| Version awareness | **none** — feature flags only | explicit `EngineVersion` + per-version offset tables | `has_double_precision()` only |
| Fails when | game encrypts/relocates GObjects, or is a tiny template project | new codegen shapes; obfuscated builds | heavy renderer customisation |

### 3.2 Dumper-7: how it finds the globals (`CONFIRMED`, source read)

* **GObjects**: `ObjectArray::Init` (`ObjectArray.cpp:200-330`) walks the `.data` section in
  4-byte steps (`Platform::IterateSectionWithCallback(GetSectionInfo(".data"), …, 0x4, 0x50)`) and at
  each address tests every known array layout with `IsAddressValidGObjects`. The validator is a
  cascade of invariants, not a signature:
  `NumChunks ∈ [1,0x14]`, `MaxChunks ∈ [6,0x5FF]`, `NumElements > 0x800`, `MaxElements > 0x10000`,
  `MaxElements % 0x10 == 0`, `ElementsPerChunk ∈ [0x8000,0x80000]`,
  `(NumElements / ElementsPerChunk) + 1 == NumChunks`, `MaxElements / ElementsPerChunk == MaxChunks`,
  and every chunk pointer readable. For the non-chunked layout it also asserts
  `Objects[5]->InternalIndex == 5`. If `.data` fails it retries over **all** sections.
  It carries 5 chunked layout variants — the two Epic defaults plus three game-specific field
  permutations named `Back4Blood`, `Mutliversus` [sic], `MindsEye`. It even supports a user-supplied
  pointer-decryption lambda (`ObjectArray::InitDecryption`).
* **`FUObjectItem` size/offset**: probed, not assumed — `InitializeFUObjectItem` scans `0..0x20` for
  the first readable pointer, then `..0x38` for the stride at which item[1] and item[2] are both
  valid objects (`ObjectArray.cpp:165-193`).
* **GWorld**: `Offsets.cpp:88-125` — iterate GObjects for a non-CDO `UWorld` instance, then
  `FindAllAlignedValuesInProcess(obj)` to find a pointer *to* it; if two candidates, it re-reads one
  over ~50 ms to see which keeps tracking. No signature at all.
* **ProcessEvent**: `Offsets.cpp:15-74` — walk `UObject`'s vtable, and for each entry look inside the
  first 0x400/0xF00 bytes for `TEST dword ptr [reg + UFunction::FunctionFlags], 0x400` **and**
  `… , 0x400000` (the `FUNC_Native` / `FUNC_HasOutParms` tests inside `UObject::ProcessEvent`).
  Fallback: find the wide string `L"Accessed None"`, take the next function start, and match it
  against the vtable.

### 3.3 patternsleuth: string-anchored resolvers (`CONFIRMED`, source read)

The pattern is always the same: `scan wide string` → `scan_xrefs` (which itself tries
`48 8d ?? [rip]`, `4c 8d ?? [rip]`, and `mov reg, imm32` forms for low-address/Linux builds) →
`get_root_function` → `ensure_one` (fail loudly if ambiguous). Anchors actually used:

| target | anchor |
|---|---|
| `StaticFindObjectFast` | `L"Illegal call to StaticFindObjectFast() while serializing object data or garbage collecting!"` |
| `FUObjectArray::AllocateUObjectIndex` | `L"Unable to add more objects to disregard for GC pool (Max: %d)"` |
| `FUObjectArray::FreeUObjectIndex` | `L"Removing object (0x%016llx) at index %d but the index points to a different object…"` + `L"Unexpected concurency while adding new object"`, minus the Allocate hit |
| `UObjectBaseShutdown` | `L"All UObject delete listeners should be unregistered when shutting down the UObject array"` |
| `GEngine` | `L"rhi.DumpMemory"` → xref → disassemble the enclosing function tracking which `rip`-relative value lands in `RCX` when the `R8` operand is reached |
| **`ConsoleManagerSingleton`** | `L"r.DumpingMovie"` **or** `L"vr.pixeldensity"` |
| `FEngineLoop::Tick` | intersection of xref-functions of `L"t.IdleWhenNotForeground"` and `L"r.OneFrameThreadLag"` |
| `UGameEngine::Tick` | `L"causeevent="` / `L"CAUSEEVENT "` |
| `Main` | `L"UnrealEngine4"` |
| `FName::ToString` | `L"  DrivingBone: %s\nDrivenParamet"` → last CALL above the ref |
| `FName::FName(wchar_t*)` | `L"TGPUSkinVertexFactoryUnlimited"` / `L"MovementComponent0"` |
| `FNamePool` | two orthogonal fingerprints, **intersected**: (a) the 64 KB `memset` shape at the top of `FNameEntryAllocator::FNameEntryAllocator` (`4? 89 ?? 08 41 b8 00 00 01 00` for MSVC, `4? 8d 4? 08 41 b8 08 00 01 00` for Clang, which folds `+8` into a `0x10008` memset) plus caller-walking, and (b) intersection of xref-functions of narrow `"\0ByteProperty\0"`, `"\0IntProperty\0"`, `"\0BoolProperty\0"`, `"\0FloatProperty\0"`; then filtered by the Meyers-singleton shape `lea rcx,[pool]; call ctor; mov byte [flag],1` |
| `GUObjectArray` | 7 PE + 2 ELF code patterns (no string anchor) |
| `BuildConfiguration` | presence of the dev-only string `L"Size,Name,PSysSize,ModuleSize,…"` ⇒ Development, else Shipping |

The `FNamePool` comment block is worth quoting as evidence of how much engineering robustness costs:
it names the MSVC-vs-Clang divergence, the inlined-vs-split constructor case, and *why* each of the
two fingerprints fails on its own ("Fails on builds where the ctor reads names indirectly via a
`GetEName(idx)` trampoline table — body shape covers those").

### 3.4 UEVR/UESDK: how a generic layer gets **camera matrices** — directly relevant to (a)

`CONFIRMED`, read `uesdk/src/sdk/FSceneView.hpp` and `.cpp`:

**Finding the anchor.** `FSceneView::get_constructor_address()` (`FSceneView.cpp:111-265`):
1. scan the `Engine` module for the wide string `L"r.TranslucentSortPolicy"`;
2. `scan_displacement_references` → `find_function_start_with_call` for each;
3. for each candidate function, **exhaustively disassemble up to 1000 instructions across all code
   paths** and check whether any `rip`-relative displacement points at data equal to
   `L"vr.InstancedStereo"` — comparing the *pointed-to bytes*, not the string's address, explicitly
   *"because modular builds have the string in a different DLL and hardcoding which DLL its in seems
   sloppy"*;
4. among the confirmed candidates, pick the one with the most inbound call references.

The code even documents the drift it survived: *"previously we naively checked if the
`vr.InstancedStereo` string ref was in the same function as one of the `r.TranslucentSortPolicy`
string refs; however, at some point, UE decided to move the `vr.InstancedStereo` string ref inside of
its own function"*. **`HIGH_CONFIDENCE`: this anchor works from ~UE4.8 through 5.x.**

**The layout it relies on.** UESDK does *not* model `FSceneView` members. It models the constructor's
**argument** — `FSceneViewInitOptions` — as a template over the scalar type:

```cpp
template <typename T> struct FSceneViewProjectionDataT : FSceneViewInitOptionsBase {
    glm::vec<3, T>                view_origin{};
    __declspec(align(16)) glm::mat<4,4,T> view_rotation_matrix{};
    __declspec(align(16)) glm::mat<4,4,T> projection_matrix{};
    int32_t view_rect[4];
    int32_t constrained_view_rect[4];
};
template <typename T> struct FSceneViewInitOptionsT : FSceneViewProjectionDataT<T> {
    FSceneViewFamily* family; FSceneViewStateInterface* scene_view_state;
    void* actor; int32_t player_index; void* view_element_drawer;
    float background_color[4], overlay_color[4], color_scale[4];
    uint32_t stereo_pass;
};
using FSceneViewInitOptionsUE4 = FSceneViewInitOptionsT<float>;
using FSceneViewInitOptionsUE5 = FSceneViewInitOptionsT<double>;
```

Two facts follow, both `HIGH_CONFIDENCE` and both important for us:

1. **The leading field order of `FSceneViewProjectionData` — view origin, view-rotation matrix,
   projection matrix, view rect, constrained view rect — is stable from ~4.8 to 5.x.** UEVR's
   `update_offsets` comment states the heuristic of skipping the first `0x80` bytes to get past the
   two matrices "holds true as far back as 4.8 as far as I can tell". So *the camera data itself* is
   the most stable thing in the whole renderer.
2. **Only the scalar type changes** (B6). Two variants suffice: float (F0–F2) and double (F3–F5).

**And even so, UEVR does not hardcode the trailing offsets.** `FSceneViewInitOptionsBase::update_offsets`
(`FSceneView.cpp:16-97`) probes the live object: from `+0x80` to `+0x200` in pointer steps, find the
first slot holding a pointer whose `*ptr` is a valid vtable inside a loaded module whose `vtable[0]`
is also a valid code pointer ⇒ that's `scene_view_state`; the slot before it is `family`;
`stereo_pass` is then derived as `family_offset + 0x58` with a `static_assert` guarding the
compile-time constant. It has an explicit UE5 fallback branch because *"On UE5, the
FSceneViewFamily has a virtual destructor instead of a normal one"* — i.e. in UE5 both neighbouring
pointers look like vtables, breaking the UE4 discriminator.

That last detail is the single best cautionary datum in this report: **a heuristic that is correct on
every UE4 build silently changes meaning at UE5**, and the only reason UEVR survives it is that it
kept a fallback.

### 3.5 What is the minimal UE access for our FG layer, and how stable is each piece?

Given the corrected scope, we need exactly three things. Verdicts:

**(a) Camera matrices — MEDIUM stability, and the weakest link.**

* If we read them from a **fixed offset inside `FSceneView`**: `LIKELY` **per-minor-version fragile**.
  `FSceneView` is a private render-thread type with no ABI contract; members are inserted between
  minors, and B6 doubles the stride of everything after a matrix. Nothing in any of the four studied
  projects hardcodes FSceneView member offsets — that absence is itself evidence.
* If we instead hook the **`FSceneView` constructor** and read `FSceneViewInitOptions`:
  `HIGH_CONFIDENCE` **stable across 4.8–5.x with two scalar variants**, per §3.4. Anchor strings
  `L"r.TranslucentSortPolicy"` + `L"vr.InstancedStereo"` are CVar names read in the ctor and have
  survived a decade.
* **Recommendation:** keep the current fixed-offset hook for the shipped UE 5.4 target, but structure
  it as *(anchor discovery) → (float/double selection via MOVSD/ADDSD probe) → (offset table keyed by
  detected family) → (sanity validation)*. Cheap sanity checks that cost nothing and catch a wrong
  table instantly: projection matrix `[3][3] == 0` and `[2][3] == 1` (reversed-Z perspective),
  rotation matrix rows unit-length, `view_rect` values within the swapchain extent, `view_origin`
  finite. Refuse to enable FG rather than feed DLSS-G garbage matrices.
* Jitter: `HIGH_CONFIDENCE` that `FSceneView::TemporalJitterPixels` stays a **float** pair even in
  UE5 (GPU-side view uniforms remain `FMatrix44f`/float per Epic's LWC-rendering docs), but its
  *offset* is not stable. `UNKNOWN` whether our FG path needs jitter at all — if it does, prefer
  deriving it from the projection matrix delta rather than reading the member.

**(b) IConsoleManager / CVar access — HIGH stability. The safest UE dependency we have.**

Two independent projects converge on *the same anchors*, which is strong evidence:
`patternsleuth` `ConsoleManagerSingleton` uses `L"r.DumpingMovie"` and `L"vr.pixeldensity"`
(`resolvers/unreal/mod.rs:243-283`); UESDK `FConsoleManager::get()` uses
`L"r.DumpingMovie"`, `L"vr.pixeldensity"`, `L"Current detail mode;"` in that order
(`ConsoleManager.cpp:104-135`). `CONFIRMED`, both source-read.

UESDK's method is the more complete one and is what I'd copy:
1. scan the **`Core`** module for the candidate string;
2. `find_function_start_with_call` on the xref (the CVar-registration function);
3. `exhaustive_decode` 20 instructions, stepping *over* CALLs, collecting every `rip`-relative
   displacement that points to a readable pointer-to-readable-pointer;
4. the **most-referenced** such global is `IConsoleManager**`. Comment: *"hinges on IConsoleManager
   actually being constructed and assigned"* — so it must run after engine init.
   Special case for `"Current detail mode;"`: if the ref sits in a virtual rather than a called
   function, it scans 20 bytes forward for an `E8` call whose target references `L"r.DumpingMovie"`.

Reading/writing values:
* `FConsoleManager`'s first member after the vtable is the CVar map. UESDK models it as
  `ConsoleObjectArray{ elements, count, capacity }` of
  `ConsoleObjectElement{ wchar_t* key; int32 unk[2]; IConsoleObject* value; int32 unk2[2] }`
  (32 bytes/elem) — i.e. a `TMap<FString, IConsoleObject*>` sparse array — and does a
  case-insensitive linear search. `HIGH_CONFIDENCE` stable 4.x–5.x (TMap/FString layout has not
  changed); `LIKELY` fragile only if a game is built with a custom allocator.
* `IConsoleObject`'s first four virtuals are fixed (`dtor`, `GetHelp`, `GetFlags`, `SetFlags`), and
  UESDK's header says verbatim *"Everything past this point needs to be dynamically scanned"*.
  `IConsoleObject::locate_vtable_indices()` (`CVar.cpp:817+`) finds the run of `AsCommand`/`AsVariable`
  stubs by matching `33 C0` / `31 C0` / `48 89 4C 24 08 33 C0` (`xor eax,eax; ret` — "returns
  nullptr"), then **emulates** each following vtable entry with bdshemu to find which one tail-calls
  into `vtable[0]` (the destructor), and derives `set_vtable_index`, `get_int_vtable_index`,
  `get_float_vtable_index` from there. Cached per-vtable. That is how you get `Set`/`GetInt`/`GetFloat`
  with **no version table at all**.
* UESDK additionally has `TConsoleVariableData<T>::set()` writing `values[0]` **and** `values[1]`
  (game-thread + render-thread copies), guarded by a check that the target isn't actually a vtable —
  *"Prevented corruption of memory"*. `CONFIRMED`. Copy that guard.

Residual CVar risks (`HIGH_CONFIDENCE`, from the code's own defences):
* the singleton must exist ⇒ don't scan before engine init;
* `Set` takes a `SetBy` priority; a value already set at a higher priority (scalability ini,
  device profile, command line) is silently ignored — writing via the raw `TConsoleVariableData`
  bypasses that but also bypasses the change sink;
* must be done on the game thread (UESDK has a `GameThreadWorker` for exactly this);
* obfuscated/packed builds make the string scan "insanely slow" (their words).

**(c) Engine-version detection — HIGH stability if you combine methods.**
`EngineVersion` AOB alone: ~2.3 % corpus failure (§2.2). Combined with PE VersionInfo, branch-name
strings, and a double-precision probe, and with an ini override as the escape hatch, the residual
risk is small. **But**: version is only an *input to a heuristic*, never a proof of layout —
Dumper-7 ships a fully working generic dumper with **no version detection whatsoever**, which is the
strongest possible evidence that feature probing beats version lookup.

**What we do NOT need (and should be glad about):** GObjects, GNames, FName↔string, ProcessEvent,
StaticConstructObject, FText — i.e. exactly the resolvers with the worst corpus failure rates
(`FTextFString` 117 failures, `GUObjectArray` 64). Our FG path is *structurally more robust than
UE4SS* because it needs less. The one place we still touch UObjects is the **upscaler** feature
(`r.ScreenPercentage` via UObjects) — that should be migrated to the CVar path (§4), which would
remove the last UObject dependency from both features.

---

## 4. CVars as the lever

### 4.1 Access mechanism
See §3.5(b) — resolved. The generic, version-free recipe is: string anchor → CVar-registration
function → most-referenced global = `IConsoleManager**` → linear search of the TMap → dynamically
located vtable indices for `Set`/`GetInt`/`GetFloat`.

Alternative, much cruder route (`LIKELY`, used by UObject-based loaders such as
UnrealEngineModLoader): call `UKismetSystemLibrary::ExecuteConsoleCommand` or
`APlayerController::ConsoleCommand` through `ProcessEvent`. Version-stable at the *name* level, but
requires the whole UObject stack — strictly worse for us than the direct IConsoleManager path.

### 4.2 CVars plausibly useful for an FG-injection layer

| CVar | Exists since | Why it matters |
|---|---|---|
| `r.VelocityOutputPass` | **5.0** (`HIGH_CONFIDENCE`, §1 B8) | forces velocities for *all* geometry rather than only WPO/skinned — DLSS-G needs complete MVs. Predecessor `r.BasePassOutputsVelocity` for F1/F2. |
| `r.BasePassOutputsVelocity` | ≤4.27, deprecated at 5.0 | same purpose, UE4 families |
| `r.Velocity.EnableVertexDeformation` | `UNKNOWN` exact intro (`LIKELY` 4.2x) | WPO velocities |
| `r.AntiAliasingMethod` | **5.0** (`HIGH_CONFIDENCE`) | pick/disable TSR so an injected upscaler owns the history |
| `r.DefaultFeature.AntiAliasing`, `r.PostProcessAAQuality` | 4.x (`HIGH_CONFIDENCE`) | UE4-family equivalent |
| `r.ScreenPercentage` | 4.x through 5.x (`HIGH_CONFIDENCE`) | **the one we currently set via UObjects — move it here** |
| `r.TemporalAA.Upsampling`, `r.TemporalAACurrentFrameWeight` | 4.19-ish (`LIKELY`) | TAAU behaviour in F2 |
| `r.NGX.Enable`, `r.NGX.DLSS.Quality`, `r.NGX.DLSS.DilateMotionVectors`, `r.NGX.ProjectIdentifier`, … | DLSS-SR plugin ⇒ UE **4.26+** (`CONFIRMED`, §5.2) | direct control of the game's own DLSS-SR; `DilateMotionVectors` is directly MV-quality relevant |
| `r.Streamline.DLSSG.Enable` | Streamline plugin ⇒ UE **5.2+** stock (`CONFIRMED`, §5.1/5.2) | **presence of this CVar = the game already has native FG ⇒ stand down** |
| `r.vsync` | 4.x (`CONFIRMED`) | NVIDIA instructs `r.vsync 0` while FG is active (§5.1) |
| `t.MaxFPS` | 4.x (`HIGH_CONFIDENCE`) | frame pacing / cap the base rate under FG |
| `r.VSync`, `rhi.SyncInterval`, `r.GTSyncType`, `r.OneFrameThreadLag`, `r.FinishCurrentFrame` | 4.x (`HIGH_CONFIDENCE`; `r.OneFrameThreadLag` is even used by patternsleuth as an `FEngineLoop::Tick` anchor) | latency/pacing knobs; relevant to the tearing/VSync findings already in this repo's history |
| `r.Reflex.*` | `UNKNOWN` (`LIKELY` Streamline-plugin-only) | Reflex is a DLSS-G prerequisite in the official integration |

`SPECULATIVE` but worth testing on 5.4: `r.SceneColorFringe*`/`r.Tonemapper.*`/`r.MotionBlurQuality`
as ways to get a cleaner (or HUD-less-ish) color input, and `r.Upscale.Quality` for the final blit.

> The `r.NGX.*` / `r.Streamline.*` / `r.vsync` rows were resolved in §5. Treat the remaining
> "exists since" values at the stated confidence, and re-verify `r.Velocity.EnableVertexDeformation`
> and `r.Reflex.*` on the actual 5.4 target before relying on them — the cheapest verification is to
> enumerate the resolved CVar map and grep it, which needs no external source at all.

---

## 5. NVIDIA plugin version landscape

### 5.1 Which UE versions get which plugin

* **DLSS Super Resolution: earliest mainline-UE plugin is UE 4.26.** `CONFIRMED` — NVIDIA announced
  the DLSS + Reflex plugins for Unreal Engine 4.26 on 2021-02-11
  ("NVIDIA DLSS Plugin and Reflex Now Available for Unreal Engine 4.26", developer.nvidia.com;
  NVIDIAGameDev on X: *"Developers using @UnrealEngine 4 can now access #DLSS as a plugin for UE4
  4.26"*). Before that, DLSS was only available via NVIDIA's own **RTX UE4 branch** (4.25/4.26
  NvRTX), i.e. a *custom engine build*, not a plugin. `HIGH_CONFIDENCE`.
  Support then continues unbroken through 4.27 and all of UE5. As of the DLSS/Streamline UE plugin
  release **8.2.0**, the stated support range is **UE 5.2 – 5.6** (`HIGH_CONFIDENCE`, NVIDIA
  "DLSS Streamline UE Plugins" release notes) — i.e. current plugin drops no longer target UE4 at all.
* **DLSS Frame Generation ships as the NVIDIA *Streamline* plugin and is effectively UE 5.2+.**
  `CONFIRMED` — NVIDIA's own blog post *"Now Available: NVIDIA DLSS 3 for Unreal Engine 5"* states:
  **"Only the 5.2 version of DLSS contains the Streamline/Frame Generation plugin"** and
  **"For prior versions of Unreal, you must build from the source and modify your source code with a
  small patch."** The DLSS Frame Generation Quick Start Guide correspondingly says the plugin is
  supported *out of the box* by UE 5.2 including Epic's packaged releases, while **5.1 and earlier
  require engine source changes**, with dedicated GitHub branches/patches for **UE 5.0 and UE 4.27**
  (`HIGH_CONFIDENCE`).
  → So a **4.27 DLSS-FG path technically exists but only for studios shipping a patched engine**.
  For our purposes: `HIGH_CONFIDENCE` that essentially **no stock-engine UE4 title ships native
  DLSS-FG**, and that native FG in the wild means UE 5.1-patched or 5.2+.
* **DLSS 4 / Multi Frame Generation**: a **DLSS 4.5 UE plugin** exists, adding dynamic multi-frame
  generation, a 6× FG mode, and second-gen transformer SR models (`LIKELY` — trade press summarising
  NVIDIA's release; exact UE range `UNKNOWN`, presumably 5.2–5.6+ in line with 8.2.0).
* **Practical consequence for a generic layer**: the engine-version axis and the
  "does-the-game-already-have-FG" axis are almost the same axis. UE ≤4.27 ⇒ no native FG worth
  detecting; UE 5.2+ ⇒ native FG *possible*, so detect and stand down.
* **A directly relevant NVIDIA instruction**: the DLSS 3 UE guidance tells developers to set
  **`r.vsync 0`** when Frame Generation is active (`CONFIRMED`, same blog post). That is the official
  confirmation that native UE DLSS-FG expects VSync off at the engine level — worth cross-checking
  against this repo's earlier tearing/`ForceVsync` findings.
* **On-disk detection of the game's DLSS integration** — this is cheap and reliable, and is the check
  we should do first:
  * `nvngx_dlss.dll` ⇒ DLSS Super Resolution present;
  * `nvngx_dlssg.dll` ⇒ DLSS Frame Generation present;
  * `nvngx_dlssd.dll` ⇒ Ray Reconstruction;
  * `sl.interposer.dll` + `sl.common.dll` + `sl.dlss.dll` / `sl.dlss_g.dll` ⇒ Streamline path
    (as opposed to the direct NGX path).
  Location is typically `<Game>/Binaries/Win64/` or the plugin's
  `…/Binaries/ThirdParty/Win64/` — `HIGH_CONFIDENCE` on the file names, `LIKELY` on exact paths.
### 5.2 CVar namespaces (confirmed names)

`CONFIRMED` per NVIDIA's UE plugin docs: **"DLSS Super Resolution console commands can be found under
`ngx`, while DLSS Frame Generation commands can be found under `streamline`."** Names verified in the
wild / in NVIDIA docs:

| CVar | Meaning | Notes |
|---|---|---|
| `r.NGX.Enable` | load the NGX library at all; default 1 | also `-ngxenable` / `-ngxdisable` on the command line |
| `r.NGX.DLSS.Quality` | SR quality preset | negative values used for DLAA/ultra modes |
| `r.NGX.DLSS.DenoiserMode` | Ray Reconstruction toggle | newer plugins |
| `r.NGX.DLSS.DilateMotionVectors` | MV dilation | relevant to MV quality for FG |
| `r.NGX.DLSS.EnableAlphaUpscaling` | alpha channel upscaling | newer plugins |
| `r.NGX.ProjectIdentifier` | 0 (default) or 2 | app-id vs project-id NGX identification |
| `r.NGX.LogLevel` | NGX logging | `LIKELY` |
| `r.Streamline.DLSSG.Enable` | native DLSS-FG on/off | **the single best runtime signal that a game has native FG** |
| `r.vsync 0` | required by NVIDIA when FG is active | `CONFIRMED`, see §5.1 |

`UNKNOWN`: the complete enumerations — NVIDIA ships them in the per-plugin
`DLSS_Super_Resolution_Quick_Start_Guide.pdf` / `DLSS_Frame_Generation_Quick_Start_Guide.pdf` rather
than in web docs. **This does not matter much for us**, because once `IConsoleManager` is resolved we
can simply enumerate the live CVar map by prefix (§3.5b) and get the authoritative list for whatever
plugin version the game actually shipped.

### 5.3 Detecting the integration

* **In-binary detection**: the presence of `r.NGX.` / `r.Streamline.` CVar name strings, and module
  names such as `DLSSBlueprint`, `NGXRHI`, `StreamlineCore`, `StreamlineDLSSG`, is a strong indicator
  that the plugin is compiled in. `HIGH_CONFIDENCE` as a technique — and note it composes perfectly
  with §3.5(b): once we have `IConsoleManager`, we can simply **enumerate the CVar map and look for
  the `r.ngx.`/`r.streamline.` prefixes**, which is more reliable than string scanning because it
  proves the CVars were actually *registered*, not merely linked.
* **What a non-plugin injector cannot get for free** (`HIGH_CONFIDENCE`, architectural): the official
  integration supplies DLSS-G with HUD-less color, depth, motion vectors *in NGX conventions*, the
  camera matrices/jitter, Reflex markers, and a proxied swapchain. An injector must synthesise each of
  those. Our layer already solves the swapchain/present side; the camera-matrix hook (§3.5a) is the
  piece with engine-version exposure.

---

## 6. Which combination do the games use?

No authoritative market census was completed in this pass (`UNKNOWN` for hard percentages; a subagent
was tasked with the NVIDIA/PCGamingWiki counts and had not reported). What *can* be stated:

**A defensible proxy for version distribution** is the UE4SS/patternsleuth corpus of 1373 shipped
Windows titles (`CONFIRMED` as a measurement of that corpus; `LIKELY` as a proxy for the market, and
biased toward older/smaller titles since it accreted over years):

* UE4 total ≈ 1180 titles; UE5 total ≈ 275.
* Largest single UE4 minor: **4.27 (149)**, then 4.22 (93), 4.26 (90), 4.25 (81), 4.24 (82).
* UE5: **5.0 (99), 5.1 (92), 5.2 (56), 5.3 (23), 5.4 (9)** — the tail thins purely because the corpus
  predates them.
* Anything ≤4.12 is a long tail of tiny VR/asset-flip titles (and unsupported by patternsleuth).

**Bucket reasoning** (`LIKELY`, derived rather than counted):

| bucket | rough share of shipped UE PC titles | notes |
|---|---|---|
| (a) UE4 + DX11, no DLSS | **largest by title count** | dominated by the 4.13–4.27 indie mass; no upscaler, no MVs guarantee, DX11 ⇒ **DLSS-G not viable** |
| (b) UE4 + DLSS-SR, no FG | small (only possible from **4.26**, B5) | has SR data; FG needs DX12 and (pre-5.2) a patched engine ⇒ almost always blocked |
| (c) UE5 + DLSS-SR *or* TSR, no native FG | **the interesting bucket** | DX12 default, MVs complete, but no FG shipped — *this is the injection target*. Includes **all of 5.0/5.1** (no stock FG plugin, B5b) plus every 5.2+ title that simply didn't integrate Streamline |
| (d) UE5 + native DLSS-FG | growing; **5.2+** stock, or 5.0/5.1/4.27 with NVIDIA's engine patch | nothing to inject — detect via `r.Streamline.DLSSG.Enable` / `nvngx_dlssg.dll` and stand down |

**Conclusion for path selection (`HIGH_CONFIDENCE` as an inference):** bucket (c) — **UE5, DX12,
DLSS-SR or TSR present, no native FG** — is where a generic FG-injection layer has both the required
inputs and a reason to exist. Our target (UE 5.4, DLSS-SR present, no FG) sits exactly there. Bucket
(a) is the biggest by count but is largely unreachable (DX11 + no MV/upscaler contract), and (d) needs
nothing from us. **Supporting F3+F4 (UE 5.0–5.6) therefore covers essentially the whole addressable
market; extending to F2 (UE 4.26/4.27 + DLSS) is a distinctly larger engineering step for a much
smaller payoff, because it adds the float-matrix variant, the DX11 problem, and the
`r.BasePassOutputsVelocity` era all at once.**

---

## 7. Recommendations

1. **Do not generalise beyond UE5 (F3/F4) in v1.** The float/double split (B6) plus DX11 is the whole
   cost of F2, for the smallest bucket that could benefit.
2. **Replace "fixed offsets into FSceneView" with "hook the FSceneView constructor, read
   FSceneViewInitOptions".** `HIGH_CONFIDENCE` that this is stable 4.8→5.x for the fields we need
   (view origin, view-rotation matrix, projection matrix, view rect), versus per-minor fragility for
   FSceneView members. Anchor on `L"r.TranslucentSortPolicy"` + `L"vr.InstancedStereo"` (UEVR-proven).
   Keep the existing pattern hook as the fast path for the known 5.4 build and this as the fallback.
3. **Detect float-vs-double by decoding instructions (MOVSD/ADDSD), not by version number** — UEVR's
   `is_using_double_precision`. It is ~50 instructions of work and immune to custom branches.
4. **Migrate `r.ScreenPercentage` (and any other CVar currently poked via UObjects) to direct
   IConsoleManager access.** That removes the last UObject dependency from both features and, with it,
   the resolvers that fail most often in the wild (`GUObjectArray`, `FTextFString`, `FName*`).
5. **Ship the three-tier structure UE4SS ships**: auto-detect → user version/offset override →
   per-game config directory. Auto-detection is ~97 % on a 1373-game corpus; the last 3 % is exactly
   the AAA custom builds anyone would actually want FG on.
6. **Validate before enabling.** Cheap invariants on the matrices (reversed-Z projection shape,
   orthonormal rotation rows, finite origin, view rect ⊆ swapchain) turn a wrong offset table from
   "corrupted FG output / crash" into "FG stays off, log a warning".
7. **Probe the CVar map for `r.ngx.` / `r.streamline.` prefixes** to classify the game's existing
   NVIDIA integration at runtime — more reliable than scanning for DLLs or strings, and it reuses
   machinery we need anyway. Concretely: `r.NGX.*` present ⇒ the game has DLSS-SR we can lean on;
   **`r.Streamline.DLSSG.Enable` present (or `nvngx_dlssg.dll` on disk) ⇒ native FG exists, stand
   down** rather than stacking two frame generators.
8. **Refuse gracefully** on F0/F1 and on non-`++UE?+Release-x.y` branch names: report "unsupported
   engine build" rather than attempting offsets.

---

## 8. Open questions / gaps in this pass

* Resolved during this pass (§5): DLSS-SR earliest mainline plugin = **UE 4.26**; DLSS-FG/Streamline
  ships in-engine from **UE 5.2**, with source-patch branches for 5.0/5.1/4.27; current plugin drops
  (8.2.0) target **UE 5.2–5.6**. Still `UNKNOWN`: the per-release matrix for every intermediate plugin
  version, and the exact UE range of the DLSS 4.5 / MFG plugin.
* `UNKNOWN`: complete `r.NGX.*` / `r.Streamline.*` enumerations (NVIDIA ships them only in the
  bundled PDFs). Mitigation: enumerate the live CVar map by prefix at runtime (§5.2).
* `UNKNOWN`: hard market numbers for the four buckets (§6) — the corpus proxy is biased.
* `UNKNOWN`: introduction versions for `r.Velocity.EnableVertexDeformation`, `r.Reflex.*`, and the
  full `r.NGX.*` / `r.Streamline.*` CVar lists (§4.2).
* `UNKNOWN`: how UUU v4/v5 (Frans Bouma) implements generic freecam/CVar access. Note that
  patternsleuth's README credits FransBouma *"for seeding the project with UUU patterns and many game
  dumps"* (`CONFIRMED`), so UUU's patterns are `LIKELY` an ancestor of the resolvers analysed in §3.3.
* `UNKNOWN`: exact `FSceneView` member offsets for 5.4 (we have them empirically in the shipped mod;
  they were not re-derived here).
* `Re-UE4SS/UEPseudo` not publicly clonable, so UE4SS's per-version *member* offset tables (generated
  by its `UVTD` tool from PDBs) were not inspected directly.
