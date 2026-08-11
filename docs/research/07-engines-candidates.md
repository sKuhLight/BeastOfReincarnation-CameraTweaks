# Research Agent 7 — Engine Portability & Unreal Test Candidates

**Scope:** Generalising a DLSS Frame-Generation injection (current implementation: `dxgi` proxy that taps a UE game's DLSS-SR/NGX inputs and feeds them into Streamline / `sl.dlss_g`).

**Core concept under test (confirmed by Agent 1):** *tap the inputs of the game's own NGX/DLSS-SR call.* This makes **"does the engine call NGX for DLSS-SR?"** the single most important portability question. Everything else (MVec conventions, HUDless, depth) is secondary plumbing.

**Confidence legend:** CONFIRMED (primary source / read the code) · HIGH_CONFIDENCE (strong secondary source) · LIKELY (inference from good evidence) · SPECULATIVE · UNKNOWN.

---

## 0. Executive summary

| | Finding |
|---|---|
| **Best next adapter after Unreal** | **RE Engine** — but not via our NGX-tap: RE Engine exposes a *reflectable* `via.render.UpscalingInterface.DLSSInterface.DLSSGEnable` boolean. Flipping it is dramatically cheaper than injecting FG. (CONFIRMED from REFramework source) |
| **Best next adapter *for our actual technique*** | **Ubisoft Anvil / Snowdrop** — PureDark shipped NGX-tap-style FG mods for AC Mirage (Anvil) and Avatar (Snowdrop), both DX12 + native DLSS-SR + no native FG. Closest structural analogue to Unreal. (HIGH_CONFIDENCE) |
| **Worst targets** | Unity BiRP/URP (no NGX call to tap at all), id Tech (Vulkan-only → our whole DXGI-proxy layer is inapplicable), Creation Engine pre-Starfield (no DLSS-SR *and* no engine MVecs) |
| **Reusable core estimate** | 55–80 % across DX12 + native-DLSS-SR engines; drops to ~25–35 % where SR must first be *created* (Unity BiRP, Skyrim/FO4) and to ~15 % for Vulkan-only engines |
| **Recommended UE test trio** | **Deep Rock Galactic**, **Lies of P**, **Satisfactory** (full reasoning in §B.4) |
| **Refuted hypothesis** | REFramework does **not** contain a `TemporalUpscaler` / `PDPerfPlugin` interface. It contains something more directly useful to us: a `sl.dlss_g.dll` **coexistence hook**. See §A.2.1 |

---

# BLOCK A — Other engines: portability of a "DLSS-FG Core + Engine Adapter" model

## A.0 What the adapter boundary actually is

Reading our own prior-art clones (`scratchpad/prior-art/`: OptiScaler, DLSS-Enabler, dlssg-to-fsr3, CyberFSR2, fakenvapi, SpecialK) plus the OptiScaler wiki, the industry has converged on **three structurally different injection strategies**. Which one an engine admits decides the adapter cost.

| Strategy | Requires from game | Our reuse |
|---|---|---|
| **S1 — NGX/SR-input tap** (our approach; PureDark's approach) | native DLSS-SR (i.e. real `nvngx` / Streamline SR calls carrying colour+MVec+depth+jitter) | this is the Core; adapter = resource identification + convention fixes |
| **S2 — native-FG translation** (Nukem `dlssg-to-fsr3`) | native **DLSS-FG** already shipping | engine-agnostic but useless for our goal (game already has FG) |
| **S3 — blind/post-hoc FG** (OptiScaler OptiFG) | only a swapchain + best-effort HUDless | engine-agnostic, quality-limited, "last resort" |

- CONFIRMED (OptiScaler wiki, *Frame Generation Options*): Nukem's path "Demands DLSS FG activated in-game"; the wiki's dlssg-to-fsr3 page states verbatim **"ONLY FOR GAMES WITH NATIVE DLSS-FG!"**. → S2 is a *negative control* for us, not a portability route.
  - <https://github.com/optiscaler/OptiScaler/wiki/Frame-Generation-Options>, <https://github.com/optiscaler/OptiScaler/wiki/Nukem's-dlssg%E2%80%90to%E2%80%90fsr3>
- CONFIRMED (same wiki): OptiFG "Should only be used for games without any FG support, or as a last resort"; FSR3-FG "always requires HUDfix". → confirms HUDless acquisition is the dominant quality problem in engine-agnostic FG.
- CONFIRMED (same wiki): **"Unreal Engine users must disable dilated motion vectors when using OptiFG with DLSS inputs."** → direct evidence that *UE's MVec dilation is an engine-specific convention an adapter must know about.* Expect one such flag per engine.
- CONFIRMED (same wiki): DLSSG-via-Streamline is **DX12-exclusive** and needs **Streamline 2+** (Streamline 1 games incompatible). → hard portability gate; our Core inherits it.

**Therefore the adapter interface should be, at minimum:**
`{ get_color_in, get_mvec, get_depth, get_hudless, get_jitter, get_camera_near_far_fov, mvec_encoding(scale/sign/dilated?), depth_is_reversed?, api(DX12|DX11|VK) }`.

Supporting evidence that near/far/FoV must be adapter-supplied, not assumed: dlssg-to-fsr3's changelog lists "Workarounds for games providing incorrect camera far, near, and field of view values" (HIGH_CONFIDENCE, <https://github.com/Nukem9/dlssg-to-fsr3>).

---

## A.1 Unity (BiRP / URP / HDRP)

**1. Native DLSS-SR (is there an NGX call to tap)?**
- CONFIRMED: DLSS is an **HDRP-only** official feature. HDRP 12.0 (Unity 2021.2) shipped "production-ready integration and support for NVIDIA's DLSS v2.2".
  <https://docs.unity3d.com/Packages/com.unity.render-pipelines.high-definition@12.0/manual/deep-learning-super-sampling-in-hdrp.html>, <https://developer.nvidia.com/blog/nvidia-dlss-natively-supported-in-unity-2021-2>
- CONFIRMED: HDRP DLSS is Windows-x64 only, supported on **DX11, DX12 and Vulkan**; explicitly *not* Metal/Linux/Win32.
  <https://docs.unity3d.com/Packages/com.unity.render-pipelines.high-definition@14.0/manual/deep-learning-super-sampling-in-hdrp.html>
  → **Important for us:** a Unity HDRP game may be running DLSS-SR on **DX11**, where our DX12/Streamline FG Core cannot follow. API is per-game, not per-engine.
- HIGH_CONFIDENCE: **BiRP and URP have no official DLSS** for the era of shipped games; DLSS4 in HDRP arrives with Unity 6.3 and URP only gets a new upscaling framework in Unity 6.6.
  <https://unity.com/topics/render-pipelines-strategy-for-2026>
- HIGH_CONFIDENCE: a third-party Asset Store plugin later brought DLSS to Built-in/URP, so a *few* BiRP/URP titles could have NGX calls — but it is not the norm.
  <https://discussions.unity.com/t/released-nvidia-dlss-upscaling-for-unity-built-in-and-urp/925736>
- HIGH_CONFIDENCE: Contemporary reporting stresses that DLSS in Unity "requires using HDRP … and migrating existing games to it often requires significant work" — i.e. **most shipped Unity games have no NGX call at all.**
  <https://nofrag.com/le-dlss-disponible-sur-unity-escape-from-tarkov-gtfo-subnautica/>

**Games:** HIGH_CONFIDENCE — *Naraka: Bladepoint* is a documented Unity+DLSS collaboration (<https://blog.unity.com/games/the-impact-of-dlss-naraka-bladepoint>). LIKELY for *GTFO*, *Subnautica* (named in Unity-DLSS coverage). UNKNOWN/negative for *Escape from Tarkov* — repeatedly discussed, engine-upgrade-blocked, EfT Arena only slated for Unity 6 in April 2026 (<https://forum.escapefromtarkov.com/topic/152819-unity-2021-and-dlss/>). **Escape from Tarkov is additionally disqualified by BattlEye.**

**2. MVec / depth conventions**
- CONFIRMED: HDRP 12.0+ exposes the motion-vector buffer to shaders as **`_CameraMotionVectorsTexture`**.
  <https://docs.unity3d.com/Packages/com.unity.render-pipelines.high-definition@13.0/manual/whats-new-12.html>
- CONFIRMED: HDRP provides an automatic **mip-bias** path for DLSS ("Use Mip Bias" on the HDRP Asset, with `TextureInput`/`SamplerInput`/`UV`/`MipBias` for custom samplers) — an adapter concern if we ever change the render scale.
- UNKNOWN: exact MVec encoding (screen-space UV delta vs pixels, sign convention) and whether depth is reversed. Unity's HDRP is documented as reverse-Z on most platforms in general graphics literature, but I could not confirm this from a primary Unity source in this pass. **Do not assume.**
- SPECULATIVE: because Unity feeds NGX itself, tapping the NGX call means we inherit Unity's already-correct conventions and may not need to know them — the standard argument for the input-tap approach.

**3. Existing FG mods as feasibility proof**
- Weak. HIGH_CONFIDENCE: the community effort in Unity went toward *creating* upscaling where none existed — `ndepoel/FSR3Unity` (FSR 3.1 for BiRP, DX11, Mac/Linux/consoles) is a **source-level engine integration for developers**, not a runtime injection into a shipped binary.
  <https://github.com/ndepoel/FSR3Unity>
- LIKELY: LukeFZ's FSR2→FSR3 family covers some Unity titles, but this is again S2-style *replacement of an existing upscaler*, and the leaked-mod coverage frames it as "games that already incorporate FSR2 support".
  <https://videocardz.com/newz/leaked-fsr2-to-fsr3-mod-unlocks-frame-generation-in-many-officially-unsupported-games>
- **No credible prior art for injecting DLSS-FG into an arbitrary shipped Unity game.** This is the strongest negative signal in Block A.

**4. Reuse estimate**
- HDRP + DX12 + native DLSS-SR title: **~70 % core reuse**, adapter small (mostly resource tagging + jitter). But this population is *tiny*.
- HDRP + DX11 title: **~20 %** — DX11 kills the Streamline DX12 FG path outright.
- BiRP/URP: **~25 %** — you must first build SR (i.e. become PureDark on GTA V), and Unity's C# render loop is opaque to a native proxy. Additionally IL2CPP/Mono variance makes reflection-based discovery inconsistent.
- **Verdict: NOT the next adapter.** High game count, terrible hit rate.

---

## A.2 RE Engine

**1. Native DLSS-SR? — yes, and much more**

This is the most interesting finding in Block A.

- **CONFIRMED (read the source):** RE Engine has a **first-class, reflection-visible upscaling interface**. In `REFramework/csharp-api/test/Test/Test.cs` (cloned to `scratchpad/engines/REFramework/`):

```csharp
public static void TryEnableFrameGeneration() {
    var dlssInterface = via.render.UpscalingInterface.DLSSInterface;
    if (dlssInterface != null && dlssInterface.DLSSGEnable == false) {
        dlssInterface.DLSSGEnable = true;
    }
    var fsr3Interface = via.render.UpscalingInterface.FSR3Interface;
    if (fsr3Interface != null && fsr3Interface.EnableFrameGeneration == false) {
        fsr3Interface.EnableFrameGeneration = true;
    }
}
```

  → RE Engine ships `via.render.UpscalingInterface` with **`DLSSInterface.DLSSGEnable`** and **`FSR3Interface.EnableFrameGeneration`** as settable properties reachable through REVM reflection. **For RE Engine, "porting our mod" is largely replaced by "set a boolean".** Where the engine has the DLSS-G plumbing but the game's UI does not expose it, this is a one-line unlock.
- CONFIRMED: RE Engine game logic/scripting is C# on Capcom's own PVM (**REVM**) — which is *why* this reflection surface exists.
  <https://en.wikipedia.org/wiki/RE_Engine>
- HIGH_CONFIDENCE: later RE Engine iterations added DLSS, FSR, MetalFX and frame generation (NVIDIA FG/MFG and FSR-FG) natively; *Dragon's Dogma 2* shipped with DLSS 3.
  <https://gametyrant.com/news/dragons-dogma-2-is-launching-with-ray-tracing-and-dlss-3-support>
- HIGH_CONFIDENCE: earlier titles did **not** have DLSS — *Resident Evil 4 Remake* shipped FSR-only, and DLSS was added by mods.
  <https://www.nexusmods.com/residentevil42023/mods/5767>, <https://www.resetera.com/threads/so-you-guys-dont-know-about-this-dlss-mod-for-re-engine-games.695767/>
- HIGH_CONFIDENCE: modders have since driven RE Engine titles as far as DLSS 4.5 + path tracing.
  <https://en.gamegpu.com/news/igry/moddery-dobavili-podderzhku-dlss-4-5-i-trassirovku-puti-v-igry-na-dvizhke-re-engine>

**Rendering API:** HIGH_CONFIDENCE — mixed and per-title. *RE Village* is **DX12-only**; *RE2* supports DX11 **and** DX12; *Monster Hunter Wilds* is DX12-primary with a DX11 path forceable via launch options. REFramework itself supports both (it ships `D3D11Hook` and `D3D12Hook`).
<https://steamcommunity.com/app/1196590/discussions/0/3418809548712580722/>, <https://reframework.dev/>

**2.1 — REFramework's Streamline hook (hypothesis check + a gift for our project)**

The task asked whether REFramework has a `TemporalUpscaler` / `PDPerfPlugin` interface.

- **CONFIRMED — REFUTED.** `grep -r 'PDPerfPlugin|TemporalUpscaler|Upscaler'` over the whole cloned repo returns **no matches**. There is no upscaler abstraction in REFramework. PureDark's RE Engine upscaler mods are *separate* DLLs riding REFramework's generic plugin loader, not implementations of a REFramework upscaler API.
- CONFIRMED: REFramework's plugin ABI hands plugins only a very thin renderer surface — `include/reframework/API.h`:
  ```c
  #define REFRAMEWORK_RENDERER_D3D11 0
  #define REFRAMEWORK_RENDERER_D3D12 1
  typedef struct { int renderer_type; void* swapchain; void* command_queue; } REFrameworkRendererData;
  ```
  i.e. **renderer type + swapchain + command queue, and nothing else.** No MVec, no depth, no HUDless. Anything richer, a plugin must find itself (via REVM reflection or its own D3D hooks).
- CONFIRMED: `D3D11Hook` does keep `m_last_depthstencil_used` (captured by hooking `OMSetRenderTargets`) — the classic "grab depth from the last bound DSV" heuristic, used by its VR path. Evidence that even a mature framework falls back to heuristics for depth on DX11.

- **CONFIRMED — the genuinely valuable find.** REFramework contains a dedicated **`sl.dlss_g.dll` coexistence hook** (`src/REFramework.cpp:227`, `src/D3D12Hook.{hpp,cpp}`):
  - It registers an `LdrRegisterDllNotification` callback and, when a loaded module matches `sl.dlss_g.dll`, calls `D3D12Hook::hook_streamline(...)`.
  - `hook_streamline()` then does a **string-scan-based signature hunt inside `sl.dlss_g.dll`**: `utility::scan_string(dlssg_module, "linkSwapchainToCmdQueue")` → `scan_displacement_reference` → `find_function_start_with_call` → installs a `FunctionHook` on Streamline's internal `linkSwapchainToCmdQueue`.
  - In the hook body, before calling the original, it does `g_framework->on_reset(); g_d3d12_hook->unhook();` ("Needed to prevent a crash due to resources hanging around" / "Removes all vtable hooks"), lets Streamline create its proxy swapchain, then **immediately re-hooks** (`g_framework->hook_d3d12()`) rather than waiting for its hook monitor to notice the hooks went dead.
  - **Direct lesson for our project:** when DLSS-G is active it *re-creates / proxies the swapchain*, silently invalidating every existing Present/ResizeBuffers vtable hook. Any overlay, HUDless capture, or frame-limiter we hold across FG activation will break unless we do exactly this dance. Our `dxgi` proxy sits in the same blast radius. This is battle-tested code we can mirror.
  - Corroborating design detail: REFramework also temporarily **restores the original bytes of `D3D12CreateDevice`** before creating its dummy device, explicitly "to allow compatibility with ReShade and other overlays that hook it". Good hygiene to copy.

**2.2 MVec / depth conventions**
- UNKNOWN: I found **no** primary evidence for RE Engine's reversed-Z or MVec encoding. The task's premise ("RE Engine reversed-Z?") could not be confirmed or refuted from public sources or the REFramework tree in this pass. Mark as an open question; determine empirically with PIX/RenderDoc if RE Engine is ever targeted.
- LIKELY: irrelevant in the common case, because for RE Engine you would flip `DLSSGEnable` and let the engine supply its own inputs.

**3. FG mods as feasibility proof**
- CONFIRMED: REFramework is "Mod loader, scripting platform, and VR support for **all** RE Engine games" and covers DX11+DX12 (<https://github.com/praydog/REFramework>). Mature, actively maintained, permissive plugin loader.
- HIGH_CONFIDENCE: PureDark shipped DLSS/XeSS/FSR upscaler mods for RE Engine titles (RE2 Remake onward) *before* moving to Skyrim/FO4 — RE Engine was in fact his first platform.
- HIGH_CONFIDENCE: *Dragon's Dogma 2* got a community DLSS 3 / FG mod.
  <https://www.techradar.com/gaming/consoles-pc/dragons-dogma-2-players-can-now-enable-dlss-3-and-frame-generation-thanks-to-this-handy-mod>

**4. Reuse estimate**
- If the game's engine build has DLSS-G compiled in: **~5 % of our code needed** — set the flag via REVM reflection. Enormous win, but it is *a different technique than ours*, so it doesn't validate the Core.
- If the game has DLSS-SR but no DLSS-G in the engine build: **~70–75 % core reuse**, adapter ≈ REFramework plugin + resource discovery. Must implement the `linkSwapchainToCmdQueue` coexistence dance.
- If DX11-only title: **~20 %**.
- **Verdict: highest strategic value, lowest technical validation value.** Cheap wins, but it exercises little of our Core.

---

## A.3 REDengine 4 (Cyberpunk 2077, The Witcher 3 NG)

**1. Native DLSS-SR?** CONFIRMED yes, and it is one of NVIDIA's flagship integrations.
- CONFIRMED: Cyberpunk 2077 patch 2.21 added **DLSS 4 with Multi Frame Generation** (2×/3×/4×) plus the Transformer model for SR and Ray Reconstruction.
  <https://support.cdprojektred.com/en/cyberpunk/pc/sp-technical/issue/2774/dlss-4-multi-frame-generation-transformer-model>
- CONFIRMED: MFG requires **Streamline ≥ 2.7.2** — CP2077 is therefore a Streamline-2 title.
  <https://www.nvidia.com/en-us/geforce/news/dlss-4-multi-frame-generation-out-now/>
- CONFIRMED: update 2.3 added FSR 3.1 incl. frame generation.
  <https://www.notebookcheck.net/Cyberpunk-2077-update-2-3-brings-FSR-3-1-frame-generation-support-advanced-photo-mode-and-more-FSR-4-coming-later.1059833.0.html>
- LIKELY: Witcher 3 Next-Gen has DLSS-SR; its FG status I could not confirm this pass — UNKNOWN.

**2. MVec/depth:** UNKNOWN from public sources. Well-reversed by the modding scene (RED4ext/CET) but I did not verify conventions.

**3. FG mods:** CONFIRMED that the *reverse* direction is heavily modded — `DLSS Enabler 2077 Edition` brings FSR3 FG to CP2077 (<https://www.nexusmods.com/cyberpunk2077/mods/14726>). CONFIRMED that CyberFSR2 (in our own `prior-art/`) was **born** as a Cyberpunk `nvngx.dll` replacement — i.e. **REDengine 4 is the historical origin of the "impersonate nvngx and intercept the SR call" technique that our project uses.** That is a meaningful pedigree note: our S1 technique was first proven on REDengine, not Unreal.

**4. Reuse estimate:** **~75 % core reuse** in principle — DX12, Streamline 2, strong native SR, superb reversing community, no meaningful DRM friction (GOG builds are DRM-free). **But it already has native MFG, so there is nothing to inject.** Purely a *negative control / A-B rig*, and a very good one.

---

## A.4 Frostbite

**1. Native DLSS-SR?** HIGH_CONFIDENCE yes, at engine level.
- HIGH_CONFIDENCE: NVIDIA and EA presented "Integrating DLSS in Frostbite" at GTC Fall 2021 — an official, engine-level integration.
  <https://www.nvidia.com/en-us/on-demand/session/gtcfall21-a31269/>
- HIGH_CONFIDENCE: Frostbite gained DLSS 3 / frame generation integration by 2023.
  <https://en.wikipedia.org/wiki/Frostbite_(game_engine)>
- UNKNOWN per-title: I could **not** confirm the DLSS-SR/FG status of *Battlefield 2042*, *Dead Space Remake* or the *Need for Speed* titles individually in this pass. Do not assume.

**2. MVec/depth:** UNKNOWN. Frostbite is closed and essentially un-reversed publicly.

**3. FG mods:** **None found.** This is the key blocker.
- LIKELY: the absence is structural, not coincidental — Frostbite titles are overwhelmingly **live-service with kernel anti-cheat** (BF2042 → EA javelin/EAAC; FIFA/FC → EAAC), plus EA App DRM. Injection testing is legally and practically hostile.

**4. Reuse estimate:** **~60 % core reuse *if you could run it*** (DX12 + native SR + Streamline is a good substrate), but effective feasibility is near zero for the live-service majority. Single-player Frostbite titles (Dead Space Remake) are the only plausible entry.
- **Verdict: do not pursue.** Anti-cheat and zero reversing base outweigh a good technical substrate.

---

## A.5 Creation Engine (Skyrim SE, Fallout 4, Starfield)

This engine family splits cleanly into two very different cases.

**Case A — Starfield (Creation Engine 2)**
- CONFIRMED: Update **1.8.86** (Nov 2023) officially added **DLSS Super Resolution, DLAA, Reflex and DLSS Frame Generation**.
  <https://wccftech.com/starfield-update-1-8-86-dlss-3-support/>, <https://www.shacknews.com/article/137853/starfield-update-1886-patch-notes>, <https://www.techradar.com/gaming/consoles-pc/starfield-finally-adds-nvidia-dlss-support-in-latest-update>
- HIGH_CONFIDENCE: DX12. → Post-1.8.86 Starfield is a **negative control** (has both SR and FG natively).
- CONFIRMED: pre-patch, PureDark's paid DLSS-3/FG mod was *the* way to get FG, and it made him famous (and ~$40k/month on Patreon).
  <https://www.notebookcheck.net/Starfield-offers-a-smoother-space-odyssey-thanks-to-DLSS-3-and-Frame-Generation-mods.747313.0.html>, <https://forums.thefpsreview.com/threads/starfield-dlss-3-modder-is-making-over-40k-a-month-from-paid-mods-with-drm.13753/>

**Case B — Skyrim SE / Fallout 4 (Creation Engine 1)**
- CONFIRMED: no native DLSS whatsoever; PureDark had to inject **DLSS 2 SR first**, then FG on top.
  <https://wccftech.com/dlss-3-mod-for-tes-v-skyrim-is-out-now-alpha-build/>, <https://www.tweaktown.com/news/91080/someone-modded-dlss-3-and-frame-generation-into-the-elder-scrolls-skyrim/index.html>, <https://www.dsogaming.com/videotrailer-news/fallout-4-showcased-with-nvidias-dlss-3-frame-generation/>
- CONFIRMED performance proof: Skyrim FG-on-top-of-SR took 188 → 261 FPS (+39 %).
- HIGH_CONFIDENCE: these are **DX11** titles → our Streamline-DX12 FG Core is structurally inapplicable without an API bridge.
- **MVec is the crux.** HIGH_CONFIDENCE: Creation Engine 1 does not produce engine motion vectors usable for temporal upscaling out of the box. Corroborating signals: a dedicated Nexus mod literally called **"Motion Vector Fixes"** exists for Fallout 4 (<https://www.nexusmods.com/fallout4/mods/98544>); ENBSeries needed a helper mod for `TemporalAA` until v0.213 (<https://stepmodifications.org/wiki/SkyrimLE:ENBLocal_INI_Reference/Antialiasing>).
- CONFIRMED (analogous, same author): for **GTA V**, PureDark stated the game "has no motion vectors in the engine and required patching hundreds of shaders to inject motion vectors." HIGH_CONFIDENCE that Creation Engine 1 required comparable per-shader surgery.
- CONFIRMED (analogous): for **Elden Ring** (not Creation, but same author, same problem shape) the mod **requires the user to turn Motion Blur ON** — PureDark "skips the actual motion blur rendering but needs it on for the game to render motion vectors." A beautiful example of an *engine-specific adapter hack* that no generic Core could ever guess.
  <https://www.patreon.com/PureDark/posts/eldenringupscale-82406298>

**Reuse estimate**
- Starfield: ~70 % (but nothing to inject — negative control).
- Skyrim/FO4: **~25–30 %.** DX11 + no SR + no MVecs = you are not porting an adapter, you are writing a new upscaler and a shader-patching pipeline. Explicitly **out of scope** for a "Core + thin adapter" model.
- **Verdict: excellent *motivation* evidence (proves modders will pay for this), poor portability target.**

---

## A.6 Ubisoft Anvil / Snowdrop

**This is the best structural match to our Unreal case.**

**Anvil — Assassin's Creed Mirage**
- HIGH_CONFIDENCE: Anvil engine; native **DLSS-SR** present; **no native DLSS-FG**; PureDark shipped a DLSS-3 **FG** mod (Patreon-gated), reported ~50 % gains on a 4070 Ti, and it also strips chromatic aberration.
  <https://www.pcgamesn.com/assassins-creed-mirage/nvidia-dlss-3-mod>, <https://www.dsogaming.com/mods/assassins-creed-mirage-gets-a-dlss-3-frame-generation-mod/>, <https://www.thefpsreview.com/2023/10/09/assassins-creed-mirage-nvidia-dlss-3-mod-offers-major-performance-boost-turns-off-chromatic-abberation/>
- UNKNOWN: PCGamingWiki returned HTTP 403 to automated fetches this pass, so engine minor version / API / DRM could not be confirmed from PCGW. LIKELY DX12; LIKELY Denuvo + Ubisoft Connect (both hostile to injection testing).

**Snowdrop — Avatar: Frontiers of Pandora**
- CONFIRMED: built on an improved in-house Snowdrop; shipped **DLSS SR 3.5.10 with no NVIDIA Frame Generation**.
  <https://www.techpowerup.com/review/avatar-frontiers-of-pandora-dlss-2-vs-fsr-3-comparison/>
- CONFIRMED: PureDark released an FG mod for it *and* improved the SR 3.5 quality.
  <https://www.dsogaming.com/mods/avatar-frontiers-of-pandora-dlss-3-frame-generation-mod-released/>

**Why this matters:** two independent Ubisoft engines, both **DX12 + native DLSS-SR + no native FG**, both successfully FG-injected by the same author using the S1 technique. That is *exactly* our precondition set. It is the strongest evidence in Block A that a "Core + adapter" model generalises beyond Unreal.

**MVec/depth:** UNKNOWN — no public documentation.

**Reuse estimate: ~75–80 % core reuse**, adapter = resource identification + near/far/FoV correction. Highest of any engine for *our specific technique*.
**Caveat:** Denuvo + Ubisoft Connect + no open mod-loader ecosystem (no UE4SS/REFramework equivalent) makes iteration slow. Technically ideal, operationally annoying.

---

## A.7 id Tech (7 / 8 / "Motor")

**1. Native DLSS-SR?** CONFIRMED yes — and CONFIRMED native FG too.
- HIGH_CONFIDENCE: id Tech 7 / *Doom Eternal* went **Vulkan-only** on PC; a 2021 update added RT reflections and DLSS.
  <https://www.mycplus.com/game-development/game-engines/id-tech-game-engines/>, <https://grokipedia.com/page/Id_Tech_7>
- CONFIRMED: id Tech 8 / *Doom: The Dark Ages* (May 2025) uses **Vulkan**, mandatory RT, and ships DLSS/FSR/XeSS plus **DLSS 4 Multi Frame Generation** (4× at 4K on RTX 50, 2× on RTX 40).
  <https://www.nvidia.com/en-in/geforce/news/doom-the-dark-ages-dlss-4-multi-frame-generation-out-now/>, <https://www.xda-developers.com/doom-dark-ages-id-tech-hands-on/>
- HIGH_CONFIDENCE: *Indiana Jones and the Great Circle* runs on "Motor", a fork of id Tech 7, also Vulkan, with path tracing added.

**2. MVec/depth:** UNKNOWN.

**3. FG mods:** LIKELY-only, and instructive: community work here is *FSR4-via-Vulkan* mods for Doom TDA / Indiana Jones (<https://www.noobfeed.com/hardware/fsr4-vulkan-mod-doom-the-dark-ages>). HIGH_CONFIDENCE that Vulkan FG is a known-rough area — multiple reports of Vulkan/idTech frame-generation stutter, and "Vulkan support for some frame generation features remains limited".
  <https://www.pcgamer.com/hardware/doom-the-dark-ages-pc-performance-analysis-always-on-ray-tracing-isnt-a-problem-and-even-a-cheap-gaming-laptop-copes-just-fine/>

**4. Reuse estimate: ~15 %.** This is the **hard architectural stop** for us:
- Our entire delivery vehicle is a **`dxgi.dll` proxy**. Vulkan has no DXGI. We would need a Vulkan layer (`VK_LAYER_...` / `vkGetInstanceProcAddr` chain) — a completely different injection substrate.
- OptiScaler's own wiki puts DLSSG-via-Streamline as **DX12-exclusive**.
- And these titles already have native MFG anyway.
- **Verdict: do not port. Documents the boundary of our architecture.**

---

## A.8 Proprietary / other engines — quick pass

| Engine | Native DLSS-SR | Native FG | FG-mod prior art | Note |
|---|---|---|---|---|
| **Decima** (Horizon FW) | HIGH_CONFIDENCE yes | LIKELY yes (HFW) | dlssg-to-fsr3 discussion threads reference HFW (LIKELY) | DX12; negative control |
| **Northlight** (Alan Wake 2) | HIGH_CONFIDENCE yes | HIGH_CONFIDENCE yes (DLSS 3.5 flagship) | n/a | negative control |
| **Naughty Dog / TLOU Part I** | HIGH_CONFIDENCE yes | no at launch | CONFIRMED PureDark FG mod exists | another S1 success |
| **Divinity 4.0** (Baldur's Gate 3) | HIGH_CONFIDENCE yes | no at launch | CONFIRMED PureDark FG mod exists | DX11+Vulkan → API split risk |
| **RAGE** (RDR2) | HIGH_CONFIDENCE yes | no | CONFIRMED PureDark FG mod exists | DX12+Vulkan |
| **Dead Engine / FromSoft** (Elden Ring) | HIGH_CONFIDENCE yes | no | CONFIRMED PureDark FG mod (needs Motion Blur ON) | EAC — hostile |

PureDark's FG mod list (Skyrim, Fallout 4, Elden Ring, Jedi Survivor, TLOU Part I, RDR2, BG3, Starfield, AC Mirage, Avatar) is itself the single best portability dataset in existence: HIGH_CONFIDENCE, <https://wccftech.com/dlss-modder-puredark-says-he-wont-waste-time-putting-mines-against-pirates-in-his-mods-after-all/>. **Observation: every entry except Skyrim/FO4/GTA V had native DLSS-SR to tap.** That is a direct empirical endorsement of our core concept — and of its precondition.

---

## A.9 Block A verdict — which engine is the logical next adapter?

**Ranked:**

1. **Ubisoft Anvil / Snowdrop — best validation of *our* technique.** DX12, native DLSS-SR, no native FG, twice proven by PureDark. ~75–80 % core reuse. Adapter is genuinely thin. Cost: Denuvo/Ubisoft Connect friction, no mod-loader ecosystem, zero public engine docs.
2. **RE Engine — best return on effort, weakest validation.** A reflection-settable `DLSSGEnable` (CONFIRMED from source) makes many titles nearly free, and REFramework gives us a mature loader plus the already-solved `linkSwapchainToCmdQueue` coexistence problem. But it bypasses our Core.
3. **REDengine 4 — best A/B laboratory.** Historic home of the nvngx-impersonation technique (CyberFSR2), DRM-free on GOG, superb tooling, native MFG to benchmark against. Nothing to inject.
4. Unity HDRP — only worth it for a specific DX12 HDRP title; the wider Unity population is a trap.
5. Creation Engine 1, Frostbite, id Tech — **do not port** (no SR / anti-cheat / Vulkan respectively).

**Recommendation:** make **Anvil/Snowdrop** the reference "second engine" in the architecture document, because building for it forces the Core/adapter seam to be real. Ship **RE Engine** opportunistically as a cheap high-visibility win. Use **REDengine 4 / Cyberpunk** as the permanent regression rig.

**Immediate action item extracted from Block A, independent of any port:** implement REFramework's `sl.dlss_g.dll` → `linkSwapchainToCmdQueue` hook pattern in our own proxy. It solves a swapchain-invalidation bug class we will otherwise hit on *every* engine.

---

# BLOCK B — Unreal test candidates

**Note on sourcing:** PCGamingWiki consistently returned **HTTP 403** to automated fetches during this pass. Engine versions below therefore lean on FearLessRevolution's engine tags (which read the version string out of the shipped binary and are reliable for exact minor versions), NVIDIA/dev patch notes, and tech-press performance analyses. Where a minor version is unverified I say so rather than guessing.

**Prioritisation per the coordinator's update:** games with **native DLSS-SR but no native DLSS-FG** are the primary targets. UE4+DX11-without-DLSS is a boundary case only.

## B.1 Candidate matrix

### 1. Deep Rock Galactic — ★ primary
- **Game:** Deep Rock Galactic (1.0 in 2020, still updated)
- **Engine version:** Unreal Engine 4 — **exact minor version UNVERIFIED** (commonly cited as 4.27 after later updates; I could not confirm from a primary source). HIGH_CONFIDENCE it is UE4.2x.
- **Rendering API:** **DX11 *and* DX12, user-selectable via a launcher popup; defaults to DX12** if not chosen. HIGH_CONFIDENCE — <https://steamcommunity.com/app/548430/discussions/1/3279193518777029364/>
- **Existing DLSS support:** **CONFIRMED native, developer-added** ("thanks devs for DLSS!" thread; later FSR added for non-RTX users). Listed in OptiScaler's compatibility wiki as a DLSS game. <https://github.com/optiscaler/OptiScaler/wiki/Compatibility-List>
- **Existing FG support:** **None native** — HIGH_CONFIDENCE (no FG in any patch notes or coverage found; community reaches for OptiScaler instead: <https://steamcommunity.com/app/548430/discussions/1/591765454927753097/>)
- **Anti-cheat / DRM:** **No Denuvo, no kernel anti-cheat.** HIGH_CONFIDENCE — co-op PvE, no competitive integrity layer.
- **Modding ecosystem:** Very strong and *officially sanctioned* — first-party mod.io integration plus a Nexus presence; UE4SS-compatible (UE4.12+). HIGH_CONFIDENCE.
- **Expected integration difficulty:** **Low.**
- **Why useful:** The single most information-dense test case available. **DX11 and DX12 in the same binary with the same content** lets us isolate "does our Core work on DX12?" from "is this engine/game weird?" — a controlled API experiment inside one game. Native SR to tap, no native FG to conflict with, officially blessed modding, zero DRM. Also long-lived and stable, so results stay reproducible.

### 2. Lies of P — ★ primary
- **Game:** Lies of P (2023)
- **Engine version:** **UE 4.27** — HIGH_CONFIDENCE, <https://fearlessrevolution.com/viewtopic.php?p=315616>
- **Rendering API:** **DX11 and DX12** selectable. HIGH_CONFIDENCE.
- **Existing DLSS support:** Native **DLSS Super Resolution** present (community "DLSS Upgrade" mods swap the SR DLL to 3.5.2/3.6.0, which only makes sense if native SR exists). HIGH_CONFIDENCE — <https://www.gamepressure.com/download/lies-of-p-dlss-upgrade-v352-mod/z114b64>
- **Existing FG support:** **No native DLSS-FG.** HIGH_CONFIDENCE — LukeFZ's mod is literally titled *"Frame Generation — Replacing FSR2 with DLSS-FG"* (<https://www.nexusmods.com/liesofp/mods/26>), and press framed it as a mod adding what the game lacks (<https://overclock3d.net/news/software/lies-of-p-now-has-a-free-dlss-3-frame-generation-mod-on-pc/>). *Caveat: one search summary implied a native FG toggle; the weight of evidence (a free, popular, still-maintained FG mod) says no. **Verify in-game before committing.***
- **Anti-cheat / DRM:** **Denuvo REMOVED** officially in **February 2024** after NEOWIZ accidentally shipped a DRM-free build. CONFIRMED — <https://www.kitguru.net/desktop-pc/mustafa-mahmoud/lies-of-p-officially-removes-denuvo-following-accidental-leak/>, <https://www.dsogaming.com/news/neowiz-has-accidentally-removed-denuvo-from-lies-of-p/>. No anti-cheat (single-player).
- **Modding ecosystem:** Active Nexus page; UE4.27 is described by reversers as "very easy to mod"; UE4SS-compatible; a dedicated OptiScaler wiki page exists (<https://github.com/optiscaler/OptiScaler/wiki/Lies-of-P>).
- **Expected integration difficulty:** **Low.**
- **Why useful:** The **direct prior-art benchmark**. Someone has already solved exactly our problem on exactly this binary, for free, publicly. We can measure our injection against LukeFZ's and against OptiScaler's documented behaviour on the same game — a ground truth we get nowhere else. Plus UE4.27 + DX12 + native SR + genuinely no Denuvo is the cleanest UE4 substrate in the matrix.

### 3. Satisfactory — ★ primary (modern UE5 + negative control)
- **Game:** Satisfactory 1.0 (Sept 2024) / 1.1
- **Engine version:** **"a customized version of UE 5.3.2"** — CONFIRMED from the official modding docs, <https://docs.ficsit.app/satisfactory-modding/latest/Development/UnrealEngine/index.html>
- **Rendering API:** DX12 default, DX11 and Vulkan paths historically exposed. LIKELY (not fully verified this pass).
- **Existing DLSS support:** Native DLSS-SR. HIGH_CONFIDENCE.
- **Existing FG support:** **Native DLSS Frame Generation — CONFIRMED**, "the Frame Generation checkbox became available as of game patch 1.0.0.4". <https://questions.satisfactorygame.com/post/65402755d0053b102f18cd5e>
- **Anti-cheat / DRM:** No Denuvo, no anti-cheat. Steam DRM only (1.1 reportedly enforces the Steam wrapper). HIGH_CONFIDENCE for "no Denuvo/AC"; the Steam-DRM detail is LIKELY (<https://questions.satisfactorygame.com/post/68492b9b6b7c573196383d92>).
- **Modding ecosystem:** **Best-documented UE modding ecosystem in existence** — first-party-endorsed SML (SatisfactoryModLoader) with full public docs and versioned upgrade guides, an official mod repository, and CSS shipping editor support. CONFIRMED — <https://docs.ficsit.app/satisfactory-modding/latest/Development/ModLoader/index.html>, <https://github.com/satisfactorymodding/SatisfactoryModLoader>
- **Expected integration difficulty:** **Low-to-medium** (UE5.3 + custom engine fork; the fork is the only wildcard, and it is a *documented* fork).
- **Why useful:** Our **positive/negative control in one binary.** Because native DLSS-FG is present and toggleable, we can run our injected FG and the game's own FG on identical scenes and compare frame pacing, latency and artefacts directly — the cleanest possible correctness oracle. It also covers "UE5 modern (5.3+)" with a *known-exact* engine version (rare) and a custom fork (tests adapter robustness against engine modification). Zero DRM risk.

### 4. Silent Hill 2 Remake — ★ strong UE5 SR-without-FG candidate (with a DRM caveat)
- **Engine version:** Unreal Engine 5 — commonly reported as **5.1**; minor version UNVERIFIED from primary source.
- **Rendering API:** DX12. HIGH_CONFIDENCE.
- **Existing DLSS support:** Native DLSS-SR + DLAA. CONFIRMED — <https://www.techpowerup.com/review/silent-hill-2-remake-dlss-vs-fsr-vs-xess-comparison/>
- **Existing FG support:** **No official DLSS-FG or FSR-FG at launch** — CONFIRMED by TechPowerUp; FSR-FG can be *forced via config file*, and **PureDark shipped a DLSS-FG mod** (Patreon). <https://wccftech.com/silent-hill-2-mods-add-dlss-frame-generation-various-graphics-tweaks-and-remove-30fps-lock-in-cutscenes/>
- **Anti-cheat / DRM:** **LIKELY Denuvo** (Bloober/Konami title; widely reported). ⚠ Unverified this pass — this is the blocker.
- **Modding ecosystem:** Active Nexus presence, UE4SS works on UE5.1.
- **Expected integration difficulty:** Medium.
- **Why useful:** It is the textbook target profile — **UE5 + DX12 + native SR + no native FG + published proof that FG injection works here.** If the Denuvo status can be cleared (or a Denuvo-free build exists), promote it into the top three over Satisfactory.

### 5. Clair Obscur: Expedition 33 — useful as a *time-travel* case
- **Engine version:** Unreal Engine 5 (5.4 per common reports; **UNVERIFIED**).
- **Rendering API:** DX12. LIKELY.
- **Existing DLSS support:** DLSS 4 Super Resolution at launch. CONFIRMED.
- **Existing FG support:** **No DLSS FG at launch — then added officially in patch 1.4.0** (with XeSS), and later DLSS 4 MFG. CONFIRMED — <https://www.dsogaming.com/patches/clair-obscur-expedition-33-patch-1-4-0-released-adds-official-support-for-fsr-and-dlss-frame-generation/>, <https://www.nvidia.com/en-sg/geforce/news/dead-take-rune-factory-dlss-4-multi-frame-gen>
- **Prior art:** PureDark released a DLSS 4 FG mod *before* official support. CONFIRMED — <https://www.dsogaming.com/mods/clair-obscur-expedition-33-dlss-4-frame-gen-mod-released/>
- **DRM:** UNKNOWN (no Denuvo confirmation found either way).
- **Why useful:** The only candidate where the **same game exists in both states** (SR-only build vs SR+FG build). If older depots are reachable via Steam's `download_depot`, that is a perfect controlled experiment: inject into the pre-1.4.0 build, then validate against the post-1.4.0 native implementation. High value, medium confidence in the logistics.

### 6. The Talos Principle 2 — interesting edge case
- **Engine:** UE5 (5.1 commonly cited; **UNVERIFIED**). DX12.
- **DLSS:** Native DLSS-SR + **DLSS 3 FG at launch** — CONFIRMED, <https://www.nvidia.com/en-us/geforce/news/dlss-3-jusant-ripout-robocop-talos-principle-2-more/>
- **Twist:** HIGH_CONFIDENCE that native **DLSS-FG is effectively unavailable on modern drivers** — disabled outside ~535.xx–540.xx due to frequent crashes, leaving FSR 3.0 as the only working FG. <https://www.dsogaming.com/articles/the-talos-principle-2-amd-fsr-3-0-benchmarks-impressions/>
- **DRM:** No Denuvo/EAC for *Talos Principle: Reawakened*; **status for Talos 2 itself is UNKNOWN.**
- **Why useful:** A rare "native FG exists but is broken" case — a genuine *user-value* argument for our mod, and a stress test of coexisting with a half-initialised native Streamline FG path. Not a clean first test though.

### 7. Remnant II — negative control (UE5 early)
- **Engine:** **UE 5.2** per TechPowerUp (HIGH_CONFIDENCE, <https://www.techpowerup.com/review/remnant-2-benchmark-test-performance-analysis/3.html>). DX12.
- **DLSS:** Native SR **and native DLSS 3 FG from day one**. CONFIRMED — <https://wccftech.com/remnant-ii-now-supports-dlss-3-but-you-should-probably-leave-it-off/>
- **Note:** HIGH_CONFIDENCE that native FG force-caps framerate to monitor refresh with no override — another "native FG is worse than it should be" data point.
- **DRM:** LIKELY none. Modding: active Nexus + UE4SS.
- **Why useful:** Clean early-UE5 negative control; also documents a native-FG deficiency we could beat.

### 8. S.T.A.L.K.E.R. 2 — negative control (UE5.1)
- **Engine:** UE5.1 (commonly cited; **UNVERIFIED**). DX12.
- **DLSS:** Native **DLSS SR + DLSS Frame Generation 3.7.0**. CONFIRMED — <https://www.techpowerup.com/review/stalker-2-dlss-vs-fsr-vs-xess-comparison/>
- **DRM:** No Denuvo. HIGH_CONFIDENCE. Modding: very active Nexus, UE4SS widely used.
- **Notable:** native FG breaks in cutscenes/PDA — again, a real-world native-FG defect.
- **Why useful:** DRM-free UE5 negative control with an unusually open modding scene. Good secondary rig.

### 9. Black Myth: Wukong — ✗ deprioritise
- **Engine:** UE5 (5.0 commonly cited). DX12. **Native DLSS 3 (SR + FG)** — CONFIRMED, <https://www.nvidia.com/en-gb/geforce/news/black-myth-wukong-full-ray-tracing-dlss-3>
- **DRM:** **Denuvo on all versions, never removed** — CONFIRMED, <https://www.dsogaming.com/news/black-myth-wukong-will-have-denuvo-on-pc/>
- **Why not:** already has FG *and* has permanent Denuvo. Worst of both.

### 10. Stellar Blade (PC) — ✗ deprioritise
- **Engine:** Unreal Engine 4 (minor version UNVERIFIED). **Native DLSS 4 + Multi-Frame Generation at launch**, plus FSR 3. HIGH_CONFIDENCE — <https://www.kitguru.net/gaming/joao-silva/stellar-blade-pc-system-requirements-announced/>, <https://www.dsogaming.com/pc-performance-analyses/stellar-blade-4k-8k-dlss-4-multi-frame-gen-benchmarks/>
- **DRM:** **Denuvo** — CONFIRMED, <https://www.dsogaming.com/news/stellar-blade-gets-pc-requirements-will-have-denuvo/>
- **Why not:** native MFG + Denuvo. Only interesting as an MFG reference.

### 11. Star Wars Jedi: Survivor — ✗ deprioritise
- **Engine:** UE4 (minor UNVERIFIED). DX12.
- **DLSS:** LIKELY SR added post-launch (launched FSR2-first); **PureDark shipped an FG mod** (HIGH_CONFIDENCE, it is on his list).
- **DRM:** **Denuvo removed in Patch 9 (Sept 2024)** — CONFIRMED, <https://www.pcgamer.com/games/action/star-wars-jedi-survivor-finally-force-pushes-denuvo-out-the-airlock-in-patch-focused-on-performance-improvements/>
- **Why not first:** now DRM-clear and has prior art, but the game is notoriously unstable/stutter-prone, which pollutes frame-pacing measurements — the exact thing we need to measure.

### 12. Hogwarts Legacy — ✗ deprioritise
- **Engine:** UE4.27 (HIGH_CONFIDENCE). DX12. Native DLSS 3 **incl. FG** (HIGH_CONFIDENCE). **Denuvo** (LIKELY still present; removal unconfirmed).
- **Why not:** native FG + Denuvo.

### 13. Palworld — ✗ status changed, deprioritise
- **Engine:** UE5 (5.1 commonly cited; **UNVERIFIED**). DX11 and DX12.
- **DLSS:** Originally shipped **without** DLSS (was the ideal "UE5 + TSR, no DLSS" candidate). **As of 1.0 it supports DLSS 3 including Frame Generation, plus FSR 3** — HIGH_CONFIDENCE, <https://www.pcgamingwiki.com/wiki/Palworld> (via search index), <https://github.com/optiscaler/OptiScaler/wiki/Palworld>
- **Anti-cheat:** coming to **public servers only**; single-player/co-op unaffected. HIGH_CONFIDENCE.
- **Why not:** it moved out of the target bucket. Retained here as a warning: **verify current patch state, not launch state** — several 2024-era "no DLSS/FG" candidates have since been patched.

### 14. RoboCop: Rogue City — ✗ negative control only
- **Engine:** UE5 (5.1 commonly cited). Native **DLSS 3 FG at launch** — CONFIRMED via NVIDIA, <https://www.nvidia.com/en-us/geforce/news/dlss-3-jusant-ripout-robocop-talos-principle-2-more/>. LIKELY no Denuvo.

### 15. Days Gone (PC) — boundary case, low priority
- **Engine:** UE4 (early 4.1x; minor UNVERIFIED). **DX11 only** — LIKELY. No native DLSS at original PC launch — LIKELY.
- Days Gone **Remastered** (2025) is a separate SKU with different tech — status UNKNOWN.
- **Why low:** matches the coordinator's demoted "UE4+DX11 without DLSS" bucket. No NGX call to tap ⇒ tests nothing about our Core, only about a from-scratch SR path we are not building.

### 16. Atomic Heart — ✗ reclassified
- **Engine:** **UE 4.27.2** — HIGH_CONFIDENCE, <https://fearlessrevolution.com/viewtopic.php?f=4&t=23586>. **DX12 exclusively.**
- **DLSS:** Native **DLSS 3.1.1.0 SR *and* DLSS 3 Frame Generation 1.0.3.0**; FSR **1** only. HIGH_CONFIDENCE — <https://www.dsogaming.com/pc-performance-analyses/atomic-heart-pc-performance-analysis/>, <https://www.techpowerup.com/review/atomic-heart-benchmark-test-performance-analysis/>
- **Why reclassified:** initially expected as "SR without FG" — **it has native FG.** Now only a negative control, and with a thin modding scene it offers nothing the others don't.

## B.2 Coverage of the requested matrix

| Requested bucket | Best verified candidate | Confidence in the classification |
|---|---|---|
| UE4 + DX11, no native DLSS | Days Gone (or Hellblade/Mortal Shell) | LIKELY — and **demoted** by the coordinator's update |
| **UE4 + DX12 + DLSS-SR, no FG** | **Lies of P**, **Deep Rock Galactic** | HIGH_CONFIDENCE |
| UE5.0–5.1 + DLSS-SR, no FG | **Silent Hill 2 Remake** (Denuvo risk); Clair Obscur pre-1.4.0 | CONFIRMED for SH2's FG absence |
| UE5 + TSR, no DLSS | **gap** — Palworld filled this until 1.0 added DLSS-FG | see §B.3 |
| **UE5 modern (5.3+) + DLSS-SR** | **Satisfactory (UE5.3.2)** — but it also has native FG | CONFIRMED engine version |
| Native DLSS-FG reference / negative control | **Satisfactory**, Remnant II (5.2), STALKER 2, RoboCop | CONFIRMED |

## B.3 Honest gaps

1. **"UE5.3+ with DLSS-SR but *no* FG" is a genuinely thin population.** By UE5.3 NVIDIA shipped SR and FG in one plugin bundle, so studios that integrated SR usually got FG almost free. HIGH_CONFIDENCE inference from <https://developer.nvidia.com/blog/now-available-nvidia-dlss-3-for-unreal-engine-5/>. Consequence: for modern UE5 our mod's value proposition is narrower than for UE4/UE5.0-5.1 — **worth stating explicitly in the project's framing.**
2. **"UE5 + TSR, no DLSS at all"** — I could not verify a good candidate with an active modding scene that has not since been patched to add DLSS. Left open; needs a fresh sweep rather than a guess.
3. **Engine minor versions are weakly sourced** for most titles because PCGamingWiki blocked automated access (HTTP 403). Recommend a manual PCGW pass, or read `Engine/Binaries` version strings directly from the installed games — the latter is authoritative and cheap.
4. **Lies of P's native-FG status has one contradicting signal** (§B.1.2). Confirm in-game before relying on it as an SR-without-FG case.
5. Denuvo status for Silent Hill 2 Remake, Clair Obscur and Talos Principle 2 is **unverified** and each is a go/no-go gate.

## B.4 ★ Recommended top three

Chosen for **maximum diversity × minimum risk**, weighted toward the confirmed core concept (tap native DLSS-SR).

### 1. Deep Rock Galactic — the API control
UE4.2x · **DX11 + DX12 selectable in one binary** · native DLSS-SR · no native FG · no Denuvo · no anti-cheat · officially supported modding (mod.io) + UE4SS.
**Why:** it is the only candidate that gives us a *controlled* API comparison — same content, same engine, flip DX11↔DX12 — which cleanly separates "our DX12 Streamline Core is wrong" from "this game is weird". It has exactly the precondition our concept needs (a real NGX SR call), exactly the absence our mod needs (no native FG), and the lowest legal/technical friction of anything in the matrix. Long-lived and stable, so results remain reproducible.

### 2. Lies of P — the prior-art benchmark
UE4.27 · DX11 + DX12 · native DLSS-SR · no native DLSS-FG · **Denuvo confirmed removed (Feb 2024)** · active Nexus + UE4SS + a dedicated OptiScaler wiki page.
**Why:** the only candidate where a **free, public, still-maintained third-party FG injection already exists** for the identical binary (LukeFZ). That gives us something no other test case can: an external ground truth to diff our output, frame pacing and artefacts against, plus documented OptiScaler behaviour on the same game. Confirmed Denuvo removal makes it genuinely safe to instrument, and UE4.27 is the best-understood UE version in the reversing community.

### 3. Satisfactory — the modern-UE5 correctness oracle
**UE 5.3.2 (confirmed exact, customised fork)** · DX12 · native DLSS-SR · **native DLSS-FG present and toggleable** · no Denuvo/anti-cheat · the best-documented UE modding ecosystem anywhere (SML, first-party endorsed).
**Why:** the negative control is the *point*. Being able to A/B our injected FG against the game's own native FG on identical scenes is the strongest correctness oracle available — everywhere else we would be guessing whether an artefact is ours or the game's. It simultaneously covers the "UE5.3+" bucket with a **precisely known** engine version (rare in this matrix) and stress-tests the adapter against a *customised* engine fork, which is what most real UE5 shipping games actually are.

**Why not the obvious fourth:** *Silent Hill 2 Remake* is arguably the most on-profile target (UE5.1 + SR + no FG + PureDark proof) and should be promoted the moment its Denuvo status is cleared. It is excluded from the top three purely on unverified-DRM risk.

**Combined coverage of the trio:** UE4.2x + UE4.27 + UE5.3.2 · DX11 and DX12 · SR-without-FG (×2) and SR-with-FG (×1) · stock engine and customised fork · three independent modding ecosystems (mod.io, Nexus/UE4SS, SML) · **zero Denuvo, zero anti-cheat across all three.**

---

## Appendix — Artefacts produced

- `scratchpad/engines/REFramework/` — praydog/REFramework, shallow clone. Read for §A.2:
  - `src/D3D12Hook.cpp:97-151` — `hook_streamline()`, the `linkSwapchainToCmdQueue` signature hunt
  - `src/D3D12Hook.cpp:20-62` — the unhook / call-original / re-hook sequence
  - `src/REFramework.cpp:224-231` — `LdrRegisterDllNotification` detection of `sl.dlss_g.dll`
  - `src/D3D12Hook.cpp:209-237` — restoring original `D3D12CreateDevice` bytes for overlay coexistence
  - `include/reframework/API.h:13-14,97-101` — the entire renderer surface exposed to plugins
  - `csharp-api/test/Test/Test.cs:169-181` — `via.render.UpscalingInterface` / `DLSSGEnable`
- No `TemporalUpscaler` / `PDPerfPlugin` symbol exists anywhere in the repo (hypothesis refuted).
