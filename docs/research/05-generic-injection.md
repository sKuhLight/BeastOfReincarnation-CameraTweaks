# Research 05 — Generic D3D11/D3D12/DXGI Injection Techniques as the Foundation of an Engine-Agnostic Layer

Research Agent 5. Date: 2026-08-11.
Scope: what a *generalized* version of our `dxgi.dll`-proxy DLSS-FG injector would need in order to work
outside the single UE/D3D12 title it targets today.

## 0. Method and evidence base

Confidence labels used throughout:

| Label | Meaning |
|---|---|
| CONFIRMED | Read directly in shipping source code, or stated in vendor documentation. Cited with file:line or URL. |
| HIGH_CONFIDENCE | Strongly implied by code/docs, or independently corroborated by two prior-art projects. |
| LIKELY | Consistent with the mechanism but not directly evidenced. |
| SPECULATIVE | My inference; needs an experiment. |
| UNKNOWN | Could not determine. Flagged as an open question. |

Primary evidence = source code of prior art already present in the scratchpad
(`scratchpad\prior-art\`), which I read directly:

- **ReShade** (`prior-art\reshade`) — the reference implementation of a full COM-proxy DXGI/D3D11/D3D12 layer.
- **OptiScaler** (`prior-art\OptiScaler`) — the reference implementation of a *generic* FG/upscaler injector
  (proxy + vtable hooks + descriptor-heap resource tracking + Streamline interop).
- **Special-K** (`prior-art\SpecialK`) — the reference implementation of *late* injection, queue discovery,
  and frame pacing.
- **dlssg-to-fsr3** (`prior-art\dlssg-to-fsr3`) — the reference implementation of minimal-footprint IAT
  redirection against the Streamline plugin chain.
- **Streamline SDK 2.12** (`scratchpad\sl-sdk`) — vendor documentation for the interposer and DLSS-G.

Note: the `dlssg-to-fsr3` working tree had an incomplete checkout (`source/`, `resources/` missing). I restored
it with `git config core.longpaths true; git checkout HEAD -- source resources`. If another agent looked at that
repo and concluded "no source available", that conclusion was wrong.

---

## 1. Injection vectors compared

### 1.1 The single hard constraint

Everything else is negotiable; this is not: **our code must be in the process and have its hooks armed before
the game calls `CreateDXGIFactory*` / `D3D12CreateDevice`.** Frame generation needs to see swapchain creation,
because the swapchain must either be wrapped or replaced. (CONFIRMED by construction in all four prior-art
projects: ReShade `source/dxgi/dxgi.cpp:412` wraps at `CreateSwapChain`; OptiScaler
`hooks/DxgiFactory_WrappedCalls.cpp:218` creates its FG swapchain *instead of* the game's.)

Special-K is the sole counter-example: it supports *late* injection and reconstructs the state afterwards.
That path is materially less reliable — see §2.4.

### 1.2 Vector comparison

| Vector | Loads before D3D? | Notes | Confidence |
|---|---|---|---|
| `dxgi.dll` proxy in exe dir | Yes, at static-import resolution time | Earliest possible for a DXGI-importing game, and you own the factory entry points. Most heavily fingerprinted name by anti-cheat (see §7). | CONFIRMED |
| `d3d12.dll` proxy | Yes | Same properties; misses games that get the factory before the device. Both OptiScaler modes exist (`WorkingMode::Dxgi` / `WorkingMode::D3d12`, `dllmain.cpp:717,777`). | CONFIRMED |
| `version.dll`, `winmm.dll`, `wininet.dll`, `winhttp.dll`, `dbghelp.dll` | Yes, and *earlier* than `dxgi.dll` in practice | These are imported by nearly every exe and by the CRT/loader early. You get control before the graphics stack exists, then install your own hooks on `dxgi.dll`. OptiScaler ships all of these (`dllmain.cpp:407,461,514,567,656`). dlssg-to-fsr3 ships `version.dll`, `winhttp.dll`, `dbghelp.dll` (README). | CONFIRMED |
| `dinput8.dll`, `dsound.dll` | Yes | Ultimate ASI Loader's traditional default is `dinput8.dll`. Risk: if the game genuinely uses DirectInput/DirectSound you must forward every export correctly. | CONFIRMED (UAL docs) |
| ASI loader (Ultimate ASI Loader) | Yes (it *is* a proxy DLL) | UAL is a proxy DLL that then loads `*.asi` plugins. ~17 supported proxy names incl. `d3d9/d3d11/d3d12/dinput8/dsound/version/winhttp/winmm/wininet/xlive/vorbisFile/binkw32`. Original DLL can be chainloaded as `<name>Hooked.dll`. OptiScaler supports being an `.asi` (`dllmain.cpp:612`). Buys you a well-tested loader + a plugin ecosystem, costs you an extra moving part. | CONFIRMED |
| `nvngx.dll` replacement (OptiScaler / dlssg-to-fsr3 style) | Yes, but *only if* the game uses NGX/Streamline | You are loaded by `sl.common.dll`/`_nvngx.dll` exactly when the game asks for DLSS. Perfect timing for *upscaler* interception, **too late for swapchain ownership** unless combined with another vector. Requires defeating NVIDIA's signature check (§1.4). Fundamentally *not* engine-agnostic: it requires the game to already ship DLSS. | CONFIRMED |
| Streamline interposer mode (`sl.interposer.dll` in place of `dxgi.dll`) | Yes | NVIDIA's own answer. In "automatic global hooking" mode the interposer replaces DXGI/D3D and proxies everything; in manual-hooking mode the app calls `slUpgradeInterface`. Docs: `sl-sdk/docs/ProgrammingGuideManualHooking.md`. This is a *legitimate integration path*, not a mod vector — but it tells us exactly which entry points NVIDIA considers mandatory (§2.1). | CONFIRMED |
| `SetWindowsHookEx` (WH_CBT) global injection | No — arrives whenever the target creates a window | Special-K's global injection service: system-wide CBT hook, DLL lands in every GUI process, then self-evaluates (`src/injection/injection.cpp:84` "CBT hook", `SKX_InstallCBTHook`, `CBTProc` at :1496). Enables installing into MS-Store/WindowsApps titles you cannot write files next to. Cost: you are late, so you need the discovery heuristics of §2.4, and you touch every process on the machine. | CONFIRMED |
| Detours/MinHook on factory functions from within an already-loaded DLL | Depends on host | This is the *second stage* of every vector above, not a vector itself. | CONFIRMED |
| IAT redirection of a specific target module | Depends on host | dlssg-to-fsr3's choice: it patches only `sl.interposer.dll` / `sl.common.dll` / `_nvngx.dll` import tables for `LoadLibraryW/ExW`, `FreeLibrary`, and optionally `GetProcAddress` (`source/wrapper_generic/DllMain.cpp:180-188`, `Hooking/Hooks.cpp` `RedirectImport` via `DetourEnumerateImportsEx`). No code bytes are modified anywhere — dramatically lower detection and conflict surface than inline detours. | CONFIRMED |

### 1.3 Recommended layering for a generic layer

HIGH_CONFIDENCE recommendation, matching what OptiScaler converged on after years of field exposure:

1. Ship **one binary, many names** (`dxgi.dll`, `d3d12.dll`, `version.dll`, `winmm.dll`, `wininet.dll`,
   `winhttp.dll`, `dbghelp.dll`, `optiscaler.asi`-equivalent). Detect at `DllMain` which name you were loaded
   as and switch behaviour accordingly. OptiScaler's `WorkingMode` enum plus `DllNames.h`'s
   `DEFINE_NAME_VECTORS` macro is a clean, copyable design.
2. When loaded as a *non-graphics* proxy, do **not** hook anything in `DllMain`. Instead hook
   `LoadLibrary*`/`LdrRegisterDllNotification` and install the DXGI/D3D12 hooks the moment those modules
   appear. ReShade does exactly this (`hook_manager.cpp:518-590`, "Delayed" path).
3. Always forward the real exports from `%SystemRoot%\System32\<name>.dll`, resolved explicitly, never from
   the app directory. OptiScaler loads with `LOAD_LIBRARY_SEARCH_SYSTEM32`
   (`proxies/Dxgi_Proxy.h:41`); dlssg-to-fsr3 builds the full `GetSystemDirectoryW` path
   (`source/wrapper_generic/Proxies.cpp:15-24`). SPECULATIVE but important: doing otherwise creates an
   infinite self-load loop when two mods claim the same name.

### 1.4 Signature-check realities for the nvngx vector

- NVIDIA's NGX loader verifies the signature of the DLLs it loads. Replacing `nvngx.dll` requires a registry
  override keyed by a GUID found by string-searching `sl.common.dll`: `HKLM\SOFTWARE\NVIDIA Corporation\Global`
  and `HKLM\SYSTEM\ControlSet001\Services\nvlddmkm`, value `{41FCC608-8496-4DEF-B43E-7D9BD675A6FF}` = 1.
  **CONFIRMED** — verbatim from `prior-art\dlssg-to-fsr3\resources\DisableNvidiaSignatureChecks.reg`, which
  even documents the discovery method ("Find `*** Signature override detected...` The call to `StringFromGUID2`
  contains the secret GUID").
- OptiScaler avoids the registry edit by hooking `WinVerifyTrust` and redirecting the verification of
  `nvngx.dll` to the *real* system nvngx path, plus unconditionally returning `ERROR_SUCCESS` for
  `amd_fidelityfx_dx12.dll` / `amd_fidelityfx_vk.dll` (**CONFIRMED**, `hooks/Wintrust_Hooks.h:15-50`). Note the
  comment at :35: with Special-K present, OptiScaler's `CreateFileW` hook doesn't fire, so the WinVerifyTrust
  hook is the fallback — a concrete example of hook-chain interference.
- Streamline itself expects the *app* to `WinVerifyTrust` the interposer, and the prebuilt interposer verifies
  the dual NVIDIA+Streamline signature of every plugin it loads. Signature checking can be disabled for
  development only. **CONFIRMED** (Streamline ProgrammingGuide security section; corroborated by the
  well-known Overwatch "failed to verify signature for sl.interposer.dll" crash reports).

**Assessment for us:** a generic layer should treat the nvngx/Streamline-plugin vector as an *optional add-on*
for games that already ship DLSS, and never as the primary vector. It requires machine-wide state changes
(registry) or API-verification hooks, both of which are exactly the behaviours anti-cheat flags.

---

## 2. Generic swapchain / queue capture

### 2.1 Which entry points are actually mandatory

NVIDIA publishes the definitive minimal list for DLSS-G, and it is short. From
`sl-sdk/docs/ProgrammingGuideManualHooking.md` (**CONFIRMED**):

```
Mandatory - IDXGIFactory*:   CreateSwapChain, CreateSwapChainForHwnd, CreateSwapChainForCoreWindow
Mandatory - IDXGISwapChain*: Present, Present1, GetBuffer, ResizeBuffers, ResizeBuffers1,
                             GetCurrentBackBufferIndex, SetFullscreenState
Mandatory - ID3D12Device*:   CreateCommandQueue
Mandatory - Vulkan:          Present, CreateSwapchainKHR, DestroySwapchainKHR, GetSwapchainImagesKHR,
                             AcquireNextImageKHR, DeviceWaitIdle, CreateWin32SurfaceKHR, DestroySurfaceKHR
```

Two things worth internalising:

- `GetBuffer` and `GetCurrentBackBufferIndex` are mandatory. If you present a *different* swapchain than the
  game created, every buffer the game retrieves must be remapped. This is the actual hard part of a
  replacement swapchain, and it is why OptiScaler's FG swapchain is such a large body of code.
- `ID3D12Device::CreateCommandQueue` is on NVIDIA's mandatory list. That is a strong hint that
  queue↔swapchain association cannot be solved from the DXGI side alone in the general case (§2.3).

### 2.2 Wrapping vs. vtable hooking — pick one, know why

Both approaches exist in the same codebase in OptiScaler, selectable by config
(`Config::Instance()->DxgiFactoryWrapping`, `hooks/Dxgi_Hooks.cpp:100,139`):

- **Full COM wrapper** (`new WrappedIDXGIFactory7(*ppFactory)`) — ReShade's exclusive approach
  (`DXGIFactory`, `DXGISwapChain`, `D3D12CommandQueue` classes). Robust against other hookers, survives
  interface version upgrades if you implement them all, and gives you a place to hang state. Cost: you must
  implement *every* method of *every* version of the interface, and third parties that `static_cast` or
  compare pointers break. NVIDIA explicitly warns about this: manual hooking exists because global
  interposition causes "problems with tools and 3rd party libraries which do not expect to receive SL proxies
  as inputs" (**CONFIRMED**, ProgrammingGuideManualHooking.md intro).
- **vtable detour** (`DetourAttach` on `pFactoryVTable[N]`) — cheaper, no identity change, but it is
  process-global: you hook the vtable of *all* factories of that class, and you fight whoever else detoured
  the same slot.

**Confirmed vtable indices** (two independent sources agree, which is worth a lot here):

| Interface::Method | Index | Sources |
|---|---|---|
| `IDXGIFactory::EnumAdapters` | 7 | OptiScaler `hooks/DxgiFactory_Hooks.cpp:88` |
| `IDXGIFactory::CreateSwapChain` | 10 | OptiScaler `:96`; ReShade `source/dxgi/dxgi.cpp:406` (`vtable_from_instance(pFactory) + 10`) |
| `IDXGIFactory1::EnumAdapters1` | 12 | OptiScaler `:109` |
| `IDXGIFactory2::CreateSwapChainForHwnd` | 15 | OptiScaler `:123`; ReShade `source/dxgi/dxgi.cpp:445` |
| `ID3D12CommandQueue::ExecuteCommandLists` | 10 | Special-K `src/render/d3d12/d3d12_command_queue.cpp:266` |

**Dummy device / dummy swapchain to obtain the vtable**: this is the standard technique when you are loaded
*without* owning the DXGI exports (late injection, or an overlay). Special-K uses exactly this for
`ExecuteCommandLists`: it creates a throwaway `ID3D12CommandQueue` from the game's device purely to read
vtable slot 10, then detours it (`_InstallCommandQueueHooksImpl`,
`src/render/d3d12/d3d12_command_queue.cpp:230-270`). **CONFIRMED.** The technique is sound because D3D12/DXGI
vtables are per-class, not per-instance.

### 2.3 The queue↔swapchain association problem — better than its reputation, with caveats

The concern in the brief ("`CreateSwapChain` gets the queue as `IUnknown` — how reliable is holding onto it")
turns out to have a clean answer for the *early-injection* case:

**CONFIRMED** (OptiScaler `hooks/DxgiFactory_WrappedCalls.cpp:186-215`): `pDevice->QueryInterface(IID_PPV_ARGS(&cq))`
for `ID3D12CommandQueue` succeeds on the `IUnknown` DXGI receives, and `cq->GetDevice(...)` then yields the
`ID3D12Device`. So a single hook on `CreateSwapChain`/`CreateSwapChainForHwnd` gives you **both** the queue and
the device, with no device wrapping required. The same `QueryInterface` probe distinguishes D3D12 from D3D11:
failure means D3D11, and OptiScaler branches to its D3D11 path at `:231`.

Caveats, all real:

1. **The `IUnknown` may be somebody else's proxy.** If Streamline is active, the pointer is an
   `sl.interposer` proxy. OptiScaler unwraps it with `QueryInterface` on the magic Streamline IID
   `{ADEC44E2-61F0-45C3-AD9F-1B37379284FF}` (**CONFIRMED**, `resource_tracking/ResTrack_dx12.cpp:183-198`,
   function literally named `CheckForRealObject`). Special-K uses the public
   `slGetNativeInterface` for the same purpose plus a ReShade-specific unwrap IID
   `{7F2C9A11-3B4E-4D6A-812F-5E9CD37A1B42}` (**CONFIRMED**, `include/SpecialK/plugin/reshade.h:101-116`).
   **Any generic layer must implement an "unwrap chain" against at least Streamline and ReShade.** This is
   non-obvious and is the single most valuable finding in this section.
2. **ReShade's own design shows the failure mode of the wrapper approach.** ReShade only recognises a D3D12
   swapchain if the `IUnknown` is *its own* `D3D12CommandQueue` proxy; otherwise it logs "Skipping swap chain
   because it was created without a proxy Direct3D device" and gives up entirely (**CONFIRMED**,
   `source/dxgi/dxgi.cpp:341,381`, `query_device()` at :293-343). That is why ReShade must proxy `d3d12.dll`
   as well as `dxgi.dll` — a DXGI-only proxy leaves it blind in D3D12. Our layer must not repeat this: probe
   the real interface, don't require our own wrapper.
3. **Multiple queues / multiple devices are legal and do occur.** `IDXGISwapChain3::ResizeBuffers1` takes a
   **per-back-buffer array** of present queues (`ppPresentQueue[BufferCount]`) — ReShade tracks
   `_direct3d_command_queue_per_back_buffer[]` for exactly this (**CONFIRMED**,
   `source/dxgi/dxgi_swapchain.cpp:98-99, 751, 808-820`). In practice this is the multi-GPU/node path and is
   rare, but a generic layer must at minimum *detect* it and disable FG rather than silently use the wrong
   queue. HIGH_CONFIDENCE.
4. **Dummy swapchains must be filtered out.** Engines and drivers create throwaway swapchains for capability
   probing. Special-K's filter is instructive and clearly battle-scarred (**CONFIRMED**,
   `src/render/dxgi/dxgi.cpp:6056-6062`): a dummy is a known dummy window class, **or** 176×1 (AMD's OpenGL
   interop), **or** 1×1 with window class `ScimitarEngineWindowClass` (Ubisoft). ReShade's equivalent filter
   is `(usage & DXGI_USAGE_RENDER_TARGET_OUTPUT) == 0 → skip` (`source/dxgi/dxgi.cpp:350`). Both filters
   should be implemented; they are cheap and prevent the classic "FG attached to the wrong swapchain" bug.
5. **`DXGI_USAGE` may be zero on legitimate swapchains.** ReShade carries a game-specific workaround: "Space
   Engineers 2 does not set any usage flags, change default to at least include render target output support"
   (**CONFIRMED**, `source/dxgi/dxgi.cpp:475-477`). Even the most generic layer in existence needs a
   per-title quirks table.

### 2.4 `ExecuteCommandLists` as queue discovery (the late-injection method)

Special-K's algorithm, read in full at `src/render/d3d12/d3d12_command_queue.cpp:44-150`. **CONFIRMED**, and
worth describing precisely because it is the honest upper bound on what late injection can achieve:

1. Detour `ID3D12CommandQueue::ExecuteCommandLists` (vtable slot 10) via a dummy queue.
2. For every submission on a `D3D12_COMMAND_LIST_TYPE_DIRECT` queue, set the bit corresponding to
   `pLazyD3D12Chain->GetCurrentBackBufferIndex()` in a 16-bit bitmap stored in that queue's
   `SetPrivateData`.
3. When a queue's bitmap has `CountSetBits(bitmap) == swapDesc.BufferCount` and more than `BufferCount` frames
   have elapsed, it has written to every back buffer → "it's probably our queue" (their words, :66-68).
4. **Then** additionally match the queue's D3D12 debug name: accept only names containing `"3D Queue (GPU"`.
5. Give up after 5 seconds and log "Could not find the correct D3D12 Command Queue for late injection".

Two consequences:

- The debug-name test is a **UE-ism**. `"3D Queue (GPU %d)"` is what Unreal's D3D12 RHI names its direct
  queue. HIGH_CONFIDENCE. A layer that copies this heuristic verbatim inherits UE-specificity — precisely
  what we are trying to escape. The bitmap test alone is engine-agnostic but weaker.
- **With Streamline active, the correct queue is not the game's queue.** Special-K inverts its own test:
  `if (bIsStreamline && nv_hardware) compatible_name = !compatible_name && StrStrIA(name, "pacer.cmdQueue")`
  (**CONFIRMED**, :96-100). DLSS-G creates its own *pacer* queue, and that is the one that actually presents.
  For our project this is a direct, actionable warning: **once DLSS-G is running, "the swapchain's queue" is no
  longer the queue the game submits its frame on.** Anything we measure or pace on the game's direct queue is
  measuring pre-FG frames.

**Assessment:** `ExecuteCommandLists` discovery is a legitimate *fallback* and a good *cross-check*, but it is
probabilistic, needs ~`BufferCount`+ frames of warm-up, and its most discriminating signal in the wild is an
engine-specific debug string. Early injection with the `QueryInterface` route (§2.3) is strictly better and
should always be the primary path.

---

## 3. Resource discovery without engine knowledge

### 3.1 ReShade `generic_depth`: how it works, and its actual limits

Read in full: `prior-art\reshade\examples\09-depth\generic_depth_addon.cpp` (1509 lines). **CONFIRMED.**

Mechanism: ReShade's addon layer emits events for every draw/dispatch and every depth-stencil binding. The
addon maintains, per depth-stencil resource, a `draw_stats { vertices, drawcalls, drawcalls_indirect,
last_viewport }` accumulated per frame and per clear-interval (`:55-90`). At present time it picks the "best"
candidate (`:956-978`) after applying these filters:

- skip if `drawcalls == 0`, or `vertices <= 3 && drawcalls_indirect == 0` (unused);
- skip if not used in the current frame, or first seen within the last frame (`:961`);
- skip multisampled unless the device can resolve depth-stencil;
- optional format filter;
- **aspect-ratio filter** (`check_aspect_ratio`, `:357-374`): `|Δ(w/h)| <= 0.1` and each of w/h within
  0.5×–1.85× of the presentation size, with alternate modes for exact-match and integer-multiple resolutions;
- then rank by `vertices`, except when `drawcalls_indirect >= drawcalls/3`, in which case rank by `drawcalls`
  because "vertices may not be accurate if application is using indirect draw calls" (`:64-73`).

Plus a manual escape hatch: `override_depth_stencil` and `DepthCopyAtClearIndex` — i.e. **the ship-quality
version of this heuristic still exposes a per-game UI for the user to pick the right buffer and the right
clear index.** That is the honest verdict on heuristic resource discovery: good enough to be useful, not good
enough to be automatic.

Known limit classes, all visible in the code as workarounds: reversed depth (`reversed_clear_value`,
`:88`), buffers cleared and reused multiple times per frame (the whole `clears[]` / `force_clear_index`
machinery, `:424-440`), upscaled/dynamic-resolution mismatch (hence three aspect-ratio modes and
`s_custom_resolution_filtering`), and indirect-draw-heavy renderers.

### 3.2 Can velocity / motion-vector buffers be found heuristically? Prior art says: nobody does it.

This is the most important negative result in this report.

**CONFIRMED**: OptiScaler — the most aggressive generic FG injector in existence, with a full D3D12
descriptor-heap tracker — **does not discover motion vectors or depth heuristically.** Its resource tracker is
used *exclusively* to find the HUD-less colour buffer. Evidence:

- `ResTrack_Dx12::CheckResource` (`resource_tracking/ResTrack_dx12.cpp:149-178`) accepts a candidate only if it
  is a `TEXTURE2D` whose dimensions equal the swapchain's (with an optional ±32 px "relaxed" tolerance behind
  `FGRelaxedResolutionCheck`). That is the entire filter. No format test, no render-pass analysis.
- Depth and Velocity arrive from the **upscaler API**, not from tracking: `framegen/dlssg/DLSSG_Dx12.cpp`
  requires `_resourceReady[fIndex]` for `FG_ResourceType::Depth` and `FG_ResourceType::Velocity` (`:329-332`)
  and these are populated from the intercepted NGX/FSR/XeSS evaluate calls. Only `HudlessColor`,
  `UIColor`, and `Distortion` come from the tracker.
- The tracker's whole reason for existing is HUD-fix (`hudfix/Hudfix_Dx12.cpp`), and `ResTrack_dx12.h`
  `#include <hudfix/Hudfix_Dx12.h>` at line 5 makes the coupling explicit.

Searching the entire OptiScaler tree for `R16G16_FLOAT` / `MotionVector` / velocity-format candidates returns
**only** a `Hotfix/MotionVectorResourceBarrier` config knob and Streamline constant plumbing
(`motionVectorsDilated`, `motionVectorsJittered`) — i.e. metadata *about* MVs the mod was *told* about, never
discovery of them.

Why heuristic MV discovery is qualitatively harder than depth (HIGH_CONFIDENCE reasoning, not merely my
opinion — it follows from what the DLSS-G contract requires):

1. **The format space is not discriminating.** `R16G16_FLOAT` is used for MVs, but also for normals, packed
   BRDF terms, SSR data, and half-res temporal buffers. Depth at least has a dedicated *binding slot*
   (`OMSetRenderTargets`'s `pDepthStencilDescriptor`) that no other resource can occupy — that binding, not
   the format, is what makes `generic_depth` work at all. MVs have no privileged binding.
2. **Semantics you cannot observe.** DLSS-G must be told, per the Streamline constants, whether MVs are
   dilated, jittered, 3D, low-res vs. display-res, their scale/`mvecScale`, and the invalid-value sentinel
   (`DLSSG_Dx12.cpp:524-528`). None of these are recoverable from a texture's descriptor. Guessing the scale
   wrong does not produce a degraded image; it produces garbage.
3. **Getting depth right is necessary but not sufficient.** Even a perfect depth guess is useless without a
   matching MV guess in the same coordinate/jitter convention.

**Verdict: SPECULATIVE-and-not-recommended.** Heuristic MV discovery has no prior art, and the reason is
structural rather than incidental. The practical routes to MVs are (a) intercept an existing upscaler API call
that already carries them (OptiScaler's route — requires the game to ship DLSS/FSR/XeSS), or (b) engine
knowledge (our current route), or (c) an engine plugin/RHI hook that taps the known buffer. A generic layer
should be honest that **"engine-agnostic" realistically means "agnostic about *injection*, not agnostic about
*MV provenance*."**

### 3.3 How hard is D3D12 bindless resource tracking, really?

Answer from code: **it is genuinely hard, and the cost is mostly in the hot path, not the logic.**
`ResTrack_Dx12` is 2239 lines of `.cpp` + 590 of `.h` and it hooks (**CONFIRMED**, `ResTrack_dx12.h:498-548`):

- `ID3D12Device`: `CreateDescriptorHeap`, `CreateRenderTargetView`, `CreateShaderResourceView`,
  `CreateUnorderedAccessView`, `CopyDescriptors`, `CopyDescriptorsSimple`
- `ID3D12GraphicsCommandList`: `OMSetRenderTargets`, `SetGraphicsRootDescriptorTable`,
  `SetComputeRootDescriptorTable`, `DrawInstanced`, `DrawIndexedInstanced`, `Dispatch`, `ExecuteBundle`,
  `Close`
- `ID3D12CommandQueue`: `ExecuteCommandLists`
- `ID3D12Resource`: `Release` (to invalidate tracked entries)

and it maintains CPU-handle→heap and GPU-handle→heap maps in both directions
(`GetGPUHandle`/`GetCPUHandle`/`GetHeapByCpuHandle*`/`GetHeapByGpuHandle*`).

The engineering tells:

- Because `Draw*`/`Dispatch` are per-draw-call hooks, the data structures are **16-way sharded by command-list
  pointer with hand-rolled `_mm_pause` spinlocks and explicit cache-line padding**
  (`SHARD_COUNT = 16`, `CommandListShard`, `alignas(CACHE_LINE_SIZE)`, `GetShardIndex(ptr) = (addr>>4) % 16`).
  You do not write code like that unless naive locking measurably cost you frames.
- `CopyDescriptors` must be intercepted at all, which is the essence of the bindless problem: a resource's
  identity at draw time is a *descriptor-table offset*, and the descriptor may have been copied there from a
  staging heap arbitrarily earlier. Reconstructing resource identity therefore requires shadowing heap
  contents, not just recording bindings.
- `ID3D12Resource::Release` must be hooked or the maps hold dangling pointers. Note that the header ships a
  `DEBUG_TRACKING`/`TestResource` path that re-reads `GetDesc()` and compares against the cached
  width/height/format to catch exactly that class of bug (`ResTrack_dx12.h:22-37`).

**Practical vs. theoretical assessment:**

| Task | Verdict |
|---|---|
| Track depth-stencil bindings (D3D11 or D3D12) | **Practical.** ReShade ships it. Uses the privileged DSV binding slot. |
| Track render targets at swapchain resolution to find HUD-less colour (D3D12) | **Practical but expensive.** OptiScaler ships it, at the cost of ~2800 lines and sharded spinlocks. Still needs per-game config knobs. |
| Full bindless SRV/UAV resource-identity tracking for arbitrary buffers | **Theoretically doable, practically a research project.** OptiScaler implements the machinery and still only uses it for one resolution-matched heuristic. |
| Heuristically identify motion vectors + their semantics | **Not practical.** No prior art, structural reasons (§3.2). |

---

## 4. D3D11 vs D3D12 for a shared abstraction

### 4.1 What DLSS-G actually supports

**CONFIRMED** from `sl-sdk`: DLSS-G's feature-requirement checks are
`FeatureRequirementFlags::eD3D12Supported` and `eVulkanSupported`
(`docs/ProgrammingGuideDLSS_G.md:180-181`). The generic Streamline guide does define an `eD3D11Supported`
flag (`docs/ProgrammingGuide.md:464`) — Streamline as a framework supports D3D11 for some features (Reflex,
NIS, DLSS-SR) — but the DLSS-G guide contains **zero** D3D11 mentions, and the DLSS-G resource-tagging
contract mandates resource *states*, which it notes are "MANDATORY unless using D3D11"
(`ProgrammingGuide.md:314`). Additional D3D12-only restrictions in the DLSS-G guide: dynamic multi-frame
generation is "limited to D3D12, only" (`:556`) and "VSync with Frame Generation is only supported on D3D12"
(`:1144`).

**Verdict: DLSS-G is D3D12 or Vulkan. D3D11 games cannot be served natively.** CONFIRMED.

### 4.2 Does dlssg-to-fsr3 have a D3D11 path?

**No. CONFIRMED by code.** Its interpolator backends are `FFFrameInterpolatorDX.cpp` (D3D12) and
`FFFrameInterpolatorVK.cpp` (Vulkan) only. `source/maindll/NGX/NvNGXDirectX11.cpp` exists but is the NGX
*export surface* (so the DLL can stand in for `nvngx.dll` completely), not a frame-generation path. A grep for
`D3D11`/`d3d11` across the non-dependency tree returns nothing in the FG implementation.

### 4.3 The route that does work for D3D11: interop, not D3D11On12

OptiScaler solves this, and it is *not* via `D3D11On12`. **CONFIRMED** from `OptiScaler/with_dx12/`:

- On `CreateSwapChain` where the `IUnknown` is an `ID3D11Device`, OptiScaler creates a **hidden window**
  (`CreateHiddenSwapchainWindow()`), spins up a **separate D3D12 device + direct queue**
  (`WithDx12::PrepareD3D12ForD3D11`), and creates the presenting swapchain on D3D12
  (`hooks/DxgiFactory_WrappedCalls.cpp:231-260`).
- Cross-API resource transfer uses **NT shared handles**: D3D11 textures created with
  `D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE`, `CreateSharedHandle`, then
  `ID3D12Device::OpenSharedHandle` (`with_dx12/dx11_with_dx12.cpp:394-443`).
- Cross-API synchronisation uses **shared fences**: an `ID3D11Fence`'s shared handle opened as an
  `ID3D12Fence` (`dx11_with_dx12.cpp:175-187`, `_sharedFenceHandle`/`_sharedFenceValue` in
  `dx11_with_dx12_sc.h:122-123`).

This is the honest shape of the answer to "what does a common abstraction mean":

| Concern | D3D11 | D3D12 | Implication for a shared layer |
|---|---|---|---|
| Submission | Immediate context (+ deferred contexts) | Explicit queues, explicit `ExecuteCommandLists` | The layer's "submit" concept must be D3D12-shaped; D3D11 is emulated by owning a private D3D12 queue. |
| Sync | Implicit, driver-managed; `ID3D11Fence` only on 11.3+ | Explicit `ID3D12Fence` | Shared-fence interop is mandatory and requires 11.3+/`ID3D11Device5`. A pre-11.3 D3D11 game is out. LIKELY. |
| Resource sharing | `MISC_SHARED_NTHANDLE` | `OpenSharedHandle` | Every frame costs at least one cross-API copy of the back buffer. HIGH_CONFIDENCE that this is a measurable cost, though I did not measure it. |
| Residency | Implicit | Explicit (`MakeResident`/`Evict`) | Only matters for the private D3D12 device; the game's D3D11 residency is untouched. |
| Deferred contexts | Real, and a tracking hazard: draws recorded on a deferred context are replayed later on the immediate context | N/A (command lists are explicit) | Any D3D11 resource tracker must handle `FinishCommandList`/`ExecuteCommandList` replay ordering or its per-frame draw statistics are wrong. HIGH_CONFIDENCE; ReShade handles this in its D3D11 device-context proxy. |

**Recommendation (HIGH_CONFIDENCE):** do not build a symmetric D3D11/D3D12 abstraction. Build the layer
D3D12-native, and treat D3D11 as an *optional adapter* that (a) creates a private D3D12 device/queue/swapchain
and (b) bridges via shared NT handles + shared fences. Budget it as a large, separate work item, and only after
the D3D12 story is solid — and note that even then, MV provenance (§3.2) is unsolved for D3D11 games, so the
adapter buys you nothing unless the game ships DLSS/FSR already.

---

## 5. Cascading hooks and coexistence

### 5.1 Hook ordering: the loader is the battlefield

ReShade's `register_module` (`source/hook_manager.cpp:518-590`) is the most instructive 70 lines in this whole
report. **CONFIRMED** behaviours:

- It prefers `LdrRegisterDllNotification` over `LoadLibrary*` detours (cleaner, no code patching).
- **But** it deliberately falls back to `LoadLibrary*` hooks when the Steam overlay is present, with this
  comment: *"The Steam overlay is using `LoadLibrary` hooks, so always use them too if it is used, to ensure
  that ReShade installs hooks after the Steam overlay already did so."* Detection is via the
  `SteamOverlayGameId` environment variable rather than looking for `GameOverlayRenderer64.dll`, "since
  ReShade may be injected before the Steam overlay DLL". This is a masterclass in the actual problem: **you do
  not control hook order, so you detect the other party and adapt your mechanism to land on the right side of
  them.**
- Export hooks are *delayed until the first call to an exported function*
  (`register_export_module` / `ensure_export_module_loaded`), because `LoadLibrary` is illegal from `DllMain`.
- And it explicitly plans for Streamline: it registers for function hooking as well as export hooking "in case
  a third party (like NVIDIA Streamline) explicitly loads the system library between now and the first call to
  an exported function" (`:573-575`).

### 5.2 Chainloading ReShade cleanly

OptiScaler does this in production and the recipe is short (**CONFIRMED**,
`hooks/Dxgi_Hooks.cpp:37-86`):

1. Look for `ReShade64.dll` next to the exe (not a renamed `dxgi.dll` — the real ReShade binary under its own
   name).
2. `SetEnvironmentVariableW(L"RESHADE_DISABLE_LOADING_CHECK", L"1")` before loading it. This is ReShade's own
   documented-by-behaviour opt-out for its "am I named like a system DLL" self-check.
3. If Special-K is present (`skModule != nullptr`), additionally set
   `RESHADE_DISABLE_GRAPHICS_HOOK=1` so ReShade does *not* install its own graphics hooks and instead runs as
   an addon layer on top of the existing one.
4. Load it with `State::EnableServeOriginal(201)` bracketing, i.e. temporarily make OptiScaler's own proxy
   exports forward straight to the system DLL so ReShade's initialisation sees a clean DXGI.
5. Load ReShade *after* any early D3D12 device creation the mod itself needs. OptiScaler has a specific
   ordering workaround for the Luma mod: create the D3D12 device first, *then* load ReShade, "to prevent
   conflicts" (`:70-71`).

Special-K's side of the same relationship: it detects ReShade proxies and unwraps them
(`reshade::UnwrapObject` with IID `{7F2C9A11-...}`) before touching device/queue/swapchain pointers, and it
has a `config.reshade.is_addon` / `is_addon_hookless` distinction it flips at runtime based on what it finds
(`src/render/d3d12/d3d12_command_queue.cpp:90-113, 100`).

### 5.3 Streamline's interposer vs. our hooks

**CONFIRMED** facts and their consequences:

- `sl.interposer.dll` proxies DXGI and D3D objects. Every pointer you receive may be an SL proxy. Unwrap IID:
  `{ADEC44E2-61F0-45C3-AD9F-1B37379284FF}` (OptiScaler `ResTrack_dx12.cpp:186`), or use the public
  `slGetNativeInterface` (Special-K).
- DLSS-G *itself* hooks `IDXGISwapChain::Present` and executes it **asynchronously**: "DLSS-G intercepts
  `IDXGISwapChain::Present` ... and executes them asynchronously. When calling these methods from the host
  side SL will return the 'last known error'" (`ProgrammingGuideDLSS_G.md:620-627`). **This is critical for
  §6:** with DLSS-G active, `Present`'s return is not a synchronisation point and its `HRESULT` is not about
  your call.
- DLSS-G runs its own **pacer command queue** ("pacer.cmdQueue", Special-K :99), so the presenting queue is
  not the game's queue.
- SL's plugin loading is version- and OTA-sensitive. dlssg-to-fsr3 must remap OTA plugin paths of the form
  `.../NGX/models/sl_dlss_g_.../versions/.../files/*.dll` back to logical names because "DLL/folder names
  aren't 100% consistent with plugin names" (**CONFIRMED**, `source/wrapper_generic/DllMain.cpp:76-101`).
  Any layer that keys off Streamline module *filenames* will silently break after a driver OTA update.
- OptiScaler hooks the SL API surface itself — `slInit`, `slSetTag`, `slSetTagForFrame`,
  `slGetNativeInterface`, plus the legacy `sl1::` equivalents (`hooks/Streamline_Hooks.cpp:26-39`). Its
  `hkslSetTag` explicitly bails on non-D3D12: "hkslSetTag only supports DX12" (:323). Note also that
  `hkslInit` walks the plugin list and **skips `sl.interposer.dll`** (:243-244).
- OptiScaler inserts a **100 ms sleep** in `hkCreateDXGIFactory` when the caller module is
  `sl.interposer.dll` (`hooks/Dxgi_Hooks.cpp:106-111`). That is a race-condition band-aid, and it is a fair
  warning that interposer-vs-proxy initialisation ordering is genuinely racy.

### 5.4 Caller-based filtering: the technique that makes coexistence tractable

**CONFIRMED**, and I consider this the second-most-valuable transferable idea in the report.

OptiScaler resolves `_ReturnAddress()` to a module name (`Util::WhoIsTheCaller`,
`Util::GetCallerModule`) and *declines to wrap* when the caller is an overlay or a D3D runtime component
(`hooks/Dxgi_Hooks.cpp:100-104`). The skip-list (`DllNames.h`, `skipDxgiWrappingNames`) is:

- Overlays: `eosovh-win32/win64-shipping` (Epic), `gameoverlayrenderer[64]` (Steam),
  `socialclubd3d12renderer` (Rockstar), `owclient`/`owutils` (Overwolf), `galaxy[64]` (GOG),
  `discordhook[64]`/`discordoverlay[64]` (Discord), `overlay[64]` (Ubisoft)
- DirectX: `d3d11`, `d3d12`, `d3d12core`

Separately, `blockedDllNamesW = { windhawk.dll, mactype.dll, mactype64.dll }` are outright refused load, and
`blockOverlayNames` lists overlays that can be blocked entirely. A commented-out entry for
`rtsshooks64.dll` sits at the top of `DllNames.h` — evidence that RTSS was considered for the same treatment.

Why this matters: an overlay that asks DXGI for a factory and receives *our FG wrapper* will misbehave. Giving
overlays the untouched system object costs nothing and removes an entire bug class.

### 5.5 Known conflicts, catalogued

| Party | Nature of conflict | Confidence |
|---|---|---|
| Steam overlay | `LoadLibrary` hooks; ordering-sensitive. ReShade changes its own hook mechanism when it detects `SteamOverlayGameId`. | CONFIRMED (ReShade source) |
| Streamline / DLSS-G | Proxies all D3D/DXGI objects; async `Present`; separate pacer queue; OTA-renamed plugins; init race. | CONFIRMED (SL docs + 3 prior-art projects) |
| ReShade | Wraps device/queue/swapchain; needs env-var opt-outs to be chainloaded; identity confusion unless unwrapped. | CONFIRMED |
| Special-K | Its own hooks displace others' — OptiScaler's `CreateFileW` hook stops firing when SK is present, forcing the `WinVerifyTrust` fallback. | CONFIRMED (OptiScaler `Wintrust_Hooks.h:35-37`) |
| Epic/EOS overlay | Actively suppressed. dlssg-to-fsr3 makes `LoadLibrary("EOSOVH-Win64-Shipping.dll")` fail with `ERROR_MOD_NOT_FOUND` (`DllMain.cpp:145-151`); OptiScaler lists it first in every skip/block list. | CONFIRMED |
| RTSS | Hooks `Present`; widely reported to conflict with other overlays and to crash some UE titles; mitigations are "set detection level to low" or exclude the process. Considered-then-shelved in OptiScaler's block list. | HIGH_CONFIDENCE (community reports + code comment; no authoritative source) |
| NVIDIA App overlay | Believed to hook Present similarly. I found no authoritative technical documentation, only community reports. | UNKNOWN — needs a real test matrix |
| Windhawk, MacType | Outright blocked by OptiScaler (DLL-injection frameworks that hook GDI/graphics). | CONFIRMED |
| Anti-tamper (Monster Hunter Wilds / RE Engine) | dlssg-to-fsr3 refuses to run without a workaround: MHW "does not support third-party modifications and will crash with dlssg-to-fsr3 loaded"; accepted workarounds are Special-K's ASI system or REFramework, which "goes as far as unlinking/renaming in the PEB to prevent anti-tamper detection". | CONFIRMED (`DllMain.cpp:258-300`) |

---

## 6. Frame pacing at the Present hook

### 6.1 Where prior art puts the wait

Special-K exposes this as an explicit, user-selectable policy —
`Render.FrameRate/LimitEnforcementPolicy`, described in its own config as *"Place Framerate Limiter Wait
Before/After Present, etc."* (**CONFIRMED**, `src/config.cpp:2132`). Mapping the values to call sites
(`src/core.cpp`):

| Policy | Wait site | UI name |
|---|---|---|
| 0 | `SK_BeginBufferSwap`, before begin-frame callbacks (`core.cpp:4060`) | — |
| 1 | `SK_BeginBufferSwap`, after begin-frame callbacks (`:4078`) | — |
| **4 (default)** | `SK_BeginBufferSwap`, last thing before Present is submitted (`:4094`) | "Normal" |
| 3 | `SK_EndBufferSwap`, first thing after Present (`:4725`) | — |
| 2 | `SK_EndBufferSwap`, after end-frame work (`:4772`) | "Low Latency" / "Reflex" |

So: **the default is pre-Present; the low-latency configuration is post-Present.** Pre-Present waiting keeps
the queue shallow relative to the game's own frame loop; post-Present waiting is what you want when you are
cooperating with Reflex, because Reflex's own sleep is the thing that should be gating the frame start.

Frame-*time measurement* is a separate, independently configurable decision
(`SK_FrametimeMeasures_PresentSubmit` — measured immediately before Present is issued,
`src/render/dxgi/dxgi.cpp:3548-3552`; vs `SK_FrametimeMeasures_NewFrameBegin` — measured after Present returns
*and* after the mod's own post-Present work, `:3628-3634`). Worth copying that separation: where you *measure*
and where you *wait* are different questions.

### 6.2 Waitable swapchains

**CONFIRMED** (`src/render/dxgi/dxgi.cpp:3590-3606`): after a successful Present, if
`config.render.framerate.swapchain_wait > 0` or the chain is implicitly waitable, SK does a zero-timeout
`WaitForSingleObject` on the frame-latency waitable handle; if that times out (queue is deep) it waits again,
for `INFINITE` if the chain is implicitly waitable, otherwise for `pLimiter->get_ms_to_next_tick()` — with the
comment *"Wait on the SwapChain for up to a frame to try and shrink the queue without a full-on stutter."*

That bounded-wait pattern is the practical trick: never block indefinitely on the waitable object unless the
application itself opted into waitable semantics, or you will convert a latency problem into a stutter problem.

SK also freely *adds and removes* `DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT` in
`CreateSwapChain`/`ResizeBuffers` descriptors (`dxgi.cpp:5420,5535,5813,5950-5954`;
`dxgi_swapchain.cpp:911-915`) — i.e. a generic layer can *upgrade* a non-waitable swapchain, but must then
handle `GetFrameLatencyWaitableObject` consistently and must strip the flag back out when the game does its own
`ResizeBuffers`.

### 6.3 The DLSS-G interaction — directly relevant to our current work

**CONFIRMED** and unambiguous in Special-K's source: when DLSS-G is active and native pacing is wanted, SK
**disables both its measurement and its wait**:

```
// src/core.cpp:4054
const bool should_wait = !(__SK_IsDLSSGActive && config.render.framerate.streamline.wantNativePacing());

// src/render/dxgi/dxgi.cpp:3549 (and again at :3629)
if (config.fps.getTimingMethod() == SK_FrametimeMeasures_PresentSubmit &&
    ((!__SK_IsDLSSGActive || !config.render.framerate.streamline.wantNativePacing() || __target_fps_now <= 0.0f)))
```

Three concrete consequences for our own FG frame limiter:

1. **Do not limit at the game's Present when DLSS-G is pacing.** SK — which has more field exposure to this
   exact interaction than anyone — chose to get out of the way entirely. Fighting the pacer produces
   beat-frequency judder.
2. **`Present`'s return tells you nothing under DLSS-G**, because SL executes it asynchronously and returns
   the "last known error" (`ProgrammingGuideDLSS_G.md:620`). Any pacing logic keyed on Present's return value
   or its return *time* is measuring the wrong event.
3. **Reflex is the correct coupling point.** SK calls `rb.driverSleepNV(0)` at frame begin and
   `driverSleepNV(1)` at frame end, and skips its own wait when a native Reflex sleep happened recently
   (`ReadULongAcquire(&SK_Reflex_LastNativeSleepTime)` freshness test, `core.cpp:4776`). It also emits latency
   markers (`SIMULATION_START/END`, `RENDERSUBMIT_START/END`, `PRESENT_END`) — and notably emits
   `SIMULATION_END`/`RENDERSUBMIT_START` from inside the `ExecuteCommandLists` hook on the identified queue
   (`d3d12_command_queue.cpp:152-168`), because that is where it can actually observe the game's submission
   boundary.

---

## 7. Anti-cheat / DRM reality

### 7.1 What is actually documented

- **BattlEye blocks `dxgi.dll` by name.** BattlEye's own FAQ position is that ReShade is generally supported
  *unless the game developer opts out*, and it is blocked in PUBG, Fortnite, and Islands of Nyne. Blocking
  manifests as a log line `[INFO] Blocked loading of file: dxgi.dll` and a kick, **not** a ban — BattlEye
  states it bans for actual cheats or deliberate protection bypasses. Official guidance to users is literally
  "ensure there is no `dxgi.dll` in your game directory". **CONFIRMED** (battleye.com/support/faq/ plus
  multiple ReShade-forum and PUBG-forum reports).
- **Easy Anti-Cheat:** I found **no** authoritative documentation of EAC's specific policy on proxy DLLs.
  Community experience is that EAC-protected titles vary by developer configuration. **UNKNOWN** — do not
  assert anything here without testing.
- **Denuvo / anti-tamper:** the documented failure mode is not "blocked" but "crashes". dlssg-to-fsr3's
  in-code warning for Monster Hunter Wilds is the best-evidenced case: the game "does not support third-party
  modifications and will crash with dlssg-to-fsr3 loaded", and the working mitigations are Special-K's ASI
  loading or REFramework, which "goes as far as unlinking/renaming in the PEB to prevent anti-tamper
  detection". **CONFIRMED** (`dlssg-to-fsr3/source/wrapper_generic/DllMain.cpp:258-300`).
- **Renaming does not defeat content-based detection**, but it does defeat filename-based blocklists. That is
  precisely why OptiScaler and dlssg-to-fsr3 both ship many proxy names. HIGH_CONFIDENCE.

### 7.2 Practical rules for a generic layer

HIGH_CONFIDENCE:

1. Never ship a multiplayer/anti-cheat-protected configuration. Both OptiScaler-adjacent projects carry
   explicit warnings; dlssg-to-fsr3's README says using it in multiplayer games "is ill advised and may lead
   to account bans".
2. Prefer IAT redirection (dlssg-to-fsr3 style) over inline detours where you have the choice — no code bytes
   modified means less to detect and fewer trampoline collisions.
3. Detect known anti-tamper executables and refuse to initialise with a clear message rather than crashing.
4. Do not implement PEB unlinking, signature-check bypasses beyond what the vendor's own dev workflow allows,
   or anything that would read as "designed to bypass protection". That is the line BattlEye explicitly draws
   between "kick" and "ban".

### 7.3 WinGDK / Microsoft Store specifics (we have a WinGDK build)

This is better news than the folklore suggests.

- **CONFIRMED** (Microsoft Learn, *Mods support for PC GDK titles*): "Starting with the March 2022 Microsoft
  Game Development Kit (GDK) and Gaming Runtime Services (GRTS) releases, modification of game resources is
  now enabled by default and no longer requires any configuration steps... After your title is installed, your
  game files will now live in a subfolder under the `[drive]:\XboxGames` folder and all game resources,
  **outside of the game executable**, will be fully modifiable."
- Read that carefully. Two implications:
  - **In favour:** modern PC-GDK titles install to `X:\XboxGames\...`, not the ACL-locked
    `C:\Program Files\WindowsApps`. Dropping a proxy DLL next to the exe is a normal file write. HIGH_CONFIDENCE
    that this is the path of least resistance for our WinGDK build, and it should be *tested first* before
    anyone invests in exotic vectors.
  - **Against:** the carve-out is "outside of the game executable". The executable itself is not modifiable,
    which rules out IAT patching of the exe on disk — but a proxy DLL does not need that.
- **Older/true-UWP titles** (installed under `WindowsApps`) are a different, worse case: modifying the folder's
  ACLs is documented as capable of breaking the Store subsystem, and DLLs to be loaded by a packaged app need
  R+X for the `ALL APPLICATION PACKAGES` SID (`S-1-15-2-1`). ReShade's community guidance for UWP is exactly
  this: rename `ReShade64.dll` to `dxgi.dll`, place it in the game folder, and fix the ACL. HIGH_CONFIDENCE
  (framedsc.com UWP guide + Microsoft Q&A threads); the SID detail is CONFIRMED as a general packaged-app
  requirement.
- **Store updates revert the game folder.** LIKELY (mechanism of Store servicing), so any installer must be
  re-runnable and must expect its files to vanish.
- **Open question / UNKNOWN:** whether the GRTS/Store integrity check verifies per-file hashes of the *package*
  at launch in a way that notices an added `dxgi.dll`. The Microsoft doc's "fully modifiable" phrasing implies
  not, and the existence of a thriving GDK-modding scene implies not, but I did not find a definitive
  statement. **This is the single highest-value experiment for our WinGDK build: drop the proxy in
  `XboxGames\<title>\Content\` and see whether it loads.**

---

## 8. Recommended architecture for an engine-agnostic layer

Synthesis. Confidence HIGH_CONFIDENCE unless noted.

**Stage 1 — Loader (engine-agnostic, low risk).**
One binary, many names; name detected at `DllMain`; system DLL resolved from System32 and all exports
forwarded; no hooking in `DllMain`; `LdrRegisterDllNotification` preferred, with `LoadLibrary*` detours as the
fallback *and* as the deliberate choice when the Steam overlay is detected. Copy ReShade's
`register_module`/`ensure_export_module_loaded` structure and OptiScaler's `DllNames.h` layout.

**Stage 2 — Presentation capture (engine-agnostic, medium risk).**
Hook `CreateDXGIFactory`/`1`/`2` exports; on the returned factory, either wrap or detour slots 10 and 15.
In `CreateSwapChain*`: run the unwrap chain (Streamline IID → ReShade IID → raw) on the `IUnknown`,
`QueryInterface` for `ID3D12CommandQueue` (→ `GetDevice`) else `ID3D11Device`; apply the dummy-swapchain
filters (usage flag, dummy window classes, 176×1, 1×1); record the queue *and* handle `ResizeBuffers1`'s
per-back-buffer queue array by bailing out of FG rather than guessing. Add `ExecuteCommandLists` bitmap
discovery only as a diagnostic cross-check, not as the primary path.

**Stage 3 — Pacing (engine-agnostic, low risk).**
Configurable wait site (pre-Present default, post-Present for Reflex cooperation); measurement site
configurable independently; bounded waits on the frame-latency waitable object; and — critically — **stand down
entirely when DLSS-G's own pacer is active**, keying off Reflex sleep freshness rather than Present timing.

**Stage 4 — Resource provenance (NOT engine-agnostic — be explicit about this).**
Three tiers, in descending order of reliability:
1. Intercept an existing upscaler API (NGX / FSR / XeSS / `slSetTag`) that already carries depth + MVs with
   their semantics. This is OptiScaler's tier and the only one that generalises across engines *given the game
   ships an upscaler*.
2. Engine-specific taps (our current UE approach), behind a per-engine plugin interface.
3. Heuristics — usable for depth (ReShade `generic_depth`) and for HUD-less colour (OptiScaler's
   resolution-match tracker), **not** usable for motion vectors. Always paired with a manual override UI,
   because that is what every shipping implementation does.

**The strategic conclusion:** stages 1–3 genuinely generalise and are worth building as a clean, reusable
layer. Stage 4 does not, and no amount of injection cleverness changes that. A realistic "generic" product is
therefore *"generic injection + generic pacing + a per-engine or per-upscaler-API resource provider"*, and the
per-engine providers are where the ongoing cost lives.

---

## 9. Open questions worth an experiment

1. **WinGDK proxy load.** Does a `dxgi.dll`/`version.dll` proxy in `X:\XboxGames\<title>\Content\` load, or
   does GRTS reject it? (UNKNOWN; highest value; cheap to test since we have the build.)
2. **Our title's queue topology.** Does it ever call `ResizeBuffers1`? Does it create more than one DIRECT
   queue? (Cheap to answer with logging; determines whether §2.3 caveat 3 is theoretical for us.)
3. **Unwrap-chain coverage.** Are there proxy layers beyond Streamline and ReShade that we will meet in the
   wild (Lossless Scaling, DXVK/vkd3d-proton translation layers, GeForce NOW)? (UNKNOWN.)
4. **NVIDIA App overlay mechanism.** No authoritative documentation found. Needs an empirical conflict matrix
   against RTSS, Discord, Steam, ReShade.
5. **D3D11 interop cost.** What does the shared-handle back-buffer copy actually cost per frame? (Not measured
   by me; determines whether §4.3 is viable at all.)
6. **EAC policy on proxy DLLs.** Genuinely UNKNOWN; treat as blocking for any anti-cheat title.

---

## Appendix — key file references

Local paths, all under
`C:\Users\peinelt.pascal\AppData\Local\Temp\claude\C--Daten-Repos-BeastOfReincarnation-CameraTweaks\f7b0d407-d2d5-40b6-a5e1-816b8c5b5009\scratchpad\`:

| Topic | File |
|---|---|
| DXGI proxy + export/vtable hook management | `prior-art\reshade\source\hook_manager.cpp` (esp. 505-660) |
| `CreateSwapChain` wrapping, `query_device`, dummy filter | `prior-art\reshade\source\dxgi\dxgi.cpp` (293-500) |
| Per-back-buffer present queues | `prior-art\reshade\source\dxgi\dxgi_swapchain.cpp` (83-104, 751-830) |
| Depth heuristic | `prior-art\reshade\examples\09-depth\generic_depth_addon.cpp` (55-90, 357-374, 940-1010) |
| Proxy names / working modes | `prior-art\OptiScaler\OptiScaler\DllNames.h`, `dllmain.cpp` (400-790) |
| System32 export forwarding | `prior-art\OptiScaler\OptiScaler\proxies\Dxgi_Proxy.h` |
| Factory vtable indices, caller filtering, ReShade chainload | `prior-art\OptiScaler\OptiScaler\hooks\DxgiFactory_Hooks.cpp`, `hooks\Dxgi_Hooks.cpp` |
| Queue/device extraction, D3D11 branch | `prior-art\OptiScaler\OptiScaler\hooks\DxgiFactory_WrappedCalls.cpp` (175-310) |
| D3D12 descriptor-heap tracking | `prior-art\OptiScaler\OptiScaler\resource_tracking\ResTrack_dx12.h` / `.cpp` |
| Streamline API hooks + unwrap IID | `prior-art\OptiScaler\OptiScaler\hooks\Streamline_Hooks.cpp`, `resource_tracking\ResTrack_dx12.cpp:183` |
| WinVerifyTrust bypass | `prior-art\OptiScaler\OptiScaler\hooks\Wintrust_Hooks.h` |
| D3D11↔D3D12 shared-handle interop | `prior-art\OptiScaler\OptiScaler\with_dx12\dx11_with_dx12.cpp` |
| `ExecuteCommandLists` queue discovery | `prior-art\SpecialK\src\render\d3d12\d3d12_command_queue.cpp` (44-270) |
| Frame-limiter policies | `prior-art\SpecialK\src\core.cpp` (4040-4105, 4683-4790) |
| Present wrapper / waitable swapchain | `prior-art\SpecialK\src\render\dxgi\dxgi.cpp` (3530-3660, 6040-6075) |
| Global CBT injection | `prior-art\SpecialK\src\injection\injection.cpp` |
| ReShade unwrap IID | `prior-art\SpecialK\include\SpecialK\plugin\reshade.h` (101-116) |
| IAT redirection | `prior-art\dlssg-to-fsr3\source\wrapper_generic\DllMain.cpp`, `Hooking\Hooks.cpp` |
| NVIDIA signature-check registry override | `prior-art\dlssg-to-fsr3\resources\DisableNvidiaSignatureChecks.reg` |
| Streamline mandatory hook list | `sl-sdk\docs\ProgrammingGuideManualHooking.md` |
| DLSS-G API support / async Present | `sl-sdk\docs\ProgrammingGuideDLSS_G.md` (180, 556, 620, 1144) |

External sources: <https://learn.microsoft.com/en-us/gaming/gdk/docs/features/common/packaging/packaging-mods>,
<https://www.battleye.com/support/faq/>, <https://github.com/ThirteenAG/Ultimate-ASI-Loader>,
<https://github.com/NVIDIA-RTX/Streamline/blob/main/docs/ProgrammingGuide.md>,
<https://framedsc.com/ReshadeGuides/reshadeuwp.htm>,
<https://github.com/optiscaler/OptiScaler/blob/master/Spoofing.md>.
