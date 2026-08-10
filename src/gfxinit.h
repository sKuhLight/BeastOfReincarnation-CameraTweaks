#pragma once

#include <functional>
#include <string_view>

// P3a of the DLSS-G runtime port (docs/windgk_dlssg_investigation.md, Addendum 5 §P3.2).
//
// Two questions have to be answered before Streamline can own the swapchain:
//   1. How does this build reach DXGI/D3D12 at all - through static imports (then an IAT
//      hook is enough) or dynamically through LoadLibrary + GetProcAddress (then an IAT
//      hook on the graphics entry points would never fire, because there is no IAT entry)?
//      Earlier module dumps showed d3d12.dll appearing only at ~22 s while the ASI is in
//      the process at +0 ms, which is a strong hint for the dynamic path - but a hint is
//      not a measurement, so mode 1 measures it.
//   2. Can we hand the creation calls to sl.interposer.dll without the game noticing?
//      That is mode 2.
//
// Both modes are separate INI switches and both default to off, so a single build can go
// from "watch only" to "redirect" without a rebuild.
//
// This header stays free of any Direct3D type on purpose: d3d12.h/dxgi1_6.h are included
// only inside gfxinit.cpp so they can never collide with the Dumper-7 SDK headers.
namespace GfxInit
{
    using LogSink = std::function<void(std::string_view)>;

    // Mode 1. Analyses the import table of the main executable and installs IAT hooks on
    // the kernel32 loader functions. The hooks pass everything through unchanged and only
    // log graphics-related traffic (deduplicated, counted). Must be called as early as
    // possible - before the game touches D3D. Safe to call once; further calls are ignored.
    void Observe(const LogSink& log);

    // Optional second sink for the SL runtime state watch (module list, DLSS-G plugin
    // state). Those lines arrive minutes after the rest and belong under their own tag, so
    // they can be grepped apart from the hook narration. Without it they go to the normal
    // sink. Call before Observe()/ArmRedirection().
    void SetStateLogSink(const LogSink& log);

    // Mode 2. Arms the redirection of the DXGI/D3D12 entry points to sl.interposer.dll.
    // Requires Observe() to have run (it owns the hooks) and Streamline to be initialised
    // (Streamline::Probe must have run successfully first). Without either it logs the
    // reason and stays off.
    void ArmRedirection(const LogSink& log);

    // [DLSSG] FactoryMode. Must be called before ArmRedirection.
    //   false (default) - "interpose": CreateDXGIFactory* is forwarded to sl.interposer.dll
    //                     and the game receives Streamline's proxy directly.
    //   true            - "upgrade": the call goes to the real dxgi.dll and the resulting
    //                     factory is upgraded in place with slUpgradeInterface. This is the
    //                     route the reference run takes; on it Streamline expands the
    //                     swapchain for frame generation, on the other one it does not
    //                     (docs/windgk_dlssg_investigation.md, Addendum 14).
    void SetFactoryUpgradeMode(bool enabled);

    //
    // ------------------------------------------------------------- dxgi.dll proxy mode
    //
    // Both functions exist for src/dxgiproxy.cpp and are no-ops in ASI mode.

    // Which module is the genuine System32\dxgi.dll. MUST be set before the first forwarded
    // call in proxy mode: our own module is named dxgi.dll there, so GetModuleHandleW
    // (L"dxgi.dll") answers with US and every wrapper would forward into its own export.
    void SetSystemDxgiModule(void* module);

    // Somebody called one of our exported CreateDXGIFactory* entry points. `version` is 0, 1
    // or 2 (matching CreateDXGIFactory / ...1 / ...2), `flags` only means anything for 2, and
    // `riid` is the caller's REFIID passed as an opaque pointer so this header stays free of
    // the COM/Direct3D headers.
    //
    // `returnAddress` MUST be the _ReturnAddress() of the exported function itself, i.e. the
    // address the real caller returns to. It is what separates a factory call made by the game
    // from one made by Streamline: sl.common.dll statically imports dxgi.dll!CreateDXGIFactory,
    // so in proxy mode Streamline's own calls land on our export too and must not be interposed.
    //
    // Returns true when the call was handled (the HRESULT is in `result`), false when the
    // redirection is not armed or has been switched off - the caller then forwards to the
    // system dxgi.dll itself, which is the pass-through the proxy mode degrades to.
    bool ProxyCreateFactory(int version, unsigned int flags, const void* riid, void** ppFactory, long* result,
                            const void* returnAddress);

    // 0 = not armed yet, 1 = armed, 2 = switched off permanently by an earlier failure. "Not
    // armed yet" is the only one worth waiting for; the other two are final answers.
    int RedirectionState();

    // Why ProxyCreateFactory said no, in words, for the log line the proxy writes.
    const char* RedirectionStateText();

    // True when this factory call comes out of Streamline itself - either off the thread that
    // is inside slInit right now, or from an sl.*.dll return address. Such a call must never be
    // interposed AND must never be made to wait for the redirection to be armed: it can be the
    // very thread that is supposed to arm it.
    bool FactoryCallIsFromStreamline(const void* returnAddress);
}
