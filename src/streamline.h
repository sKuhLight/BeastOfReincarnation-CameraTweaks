#pragma once

#include <functional>
#include <string_view>

// P2b/P2c of the DLSS-G runtime port (docs/windgk_dlssg_investigation.md).
//
// P2b answered "can the Streamline runtime be brought into this process at all?".
// P2c answers the question that actually matters: "does this system support DLSS
// Frame Generation?" - by calling the real SL API with the official 2.12.0 headers
// instead of guessing at structure layouts.
//
// Scope of this step, still deliberately narrow:
//   - load sl.interposer.dll from the NativeDLSSG_Streamline folder next to the ASI,
//   - resolve the SL entry points through the header typedefs,
//   - call slInit with a correctly filled sl::Preferences,
//   - enumerate the DXGI adapters read-only and ask slIsFeatureSupported /
//     slGetFeatureVersion / slGetFeatureRequirements per feature.
//
// What this module still does NOT do: no frame generation, no swapchain
// interposition, no IAT hook, no slSetTagForFrame, no slSetConstants, no
// slSetD3DDevice. It initialises, asks and reports.
namespace Streamline
{
    // The probe does not know where the log goes; the caller supplies the sinks so this
    // module stays free of any dependency on the diagnostics plumbing.
    using LogSink = std::function<void(std::string_view)>;

    // Stores the two sinks for every later call, including the ones that happen on the
    // game's own threads. Call this once, as early as possible: EnsureInitialised() can be
    // triggered from a graphics wrapper long before Probe() would have run, and without the
    // sinks that initialisation would be silent.
    //
    // log      - the module's own narration.
    // slLog    - every message Streamline itself emits through its log callback. This one
    //            is kept alive for the whole process lifetime because SL keeps calling it
    //            after Probe() has returned (the SDK is deliberately not shut down).
    void SetLogSinks(const LogSink& log, const LogSink& slLog);

    // Loads sl.interposer.dll and calls slInit - exactly once for the whole process, no
    // matter how many threads ask. Returns true when the SDK is initialised.
    //
    // The first caller pays the full cost (a good two seconds); every later call is an
    // atomic load. A second thread arriving while the first is still working waits, but
    // never longer than a fixed timeout - it then returns false rather than blocking the
    // game forever. A re-entrant call from the same thread returns false immediately.
    //
    // This is the function the graphics wrappers use: the redirection can be armed at
    // process start and the expensive initialisation still happens exactly when the game
    // first needs a redirected entry point.
    bool EnsureInitialised();

    // EnsureInitialised() plus the full diagnostic narration: payload inventory, adapter
    // enumeration, per-feature support/version/requirement queries. There is only one
    // initialisation path - this one builds on EnsureInitialised().
    void Probe(const LogSink& log, const LogSink& slLog);

    // The loaded sl.interposer.dll as an HMODULE, or nullptr. Typed as void* so callers do
    // not have to agree with this module on any Windows or SL type.
    void* InterposerModule();

    // True when sl.interposer.dll exists in the payload folder next to the ASI. Answers
    // "would EnsureInitialised() have anything to load?" without loading anything, which is
    // what the redirection needs before the interposer is in the process.
    bool InterposerFilePresent();

    // True only after slInit returned eOk. "Interposer loaded" and "SDK initialised" are two
    // different states and the difference matters for anyone about to redirect calls into it.
    bool IsInitialised();

    // Hands the game's ID3D12Device to Streamline. Returns false when SL is not initialised
    // or does not export slSetD3DDevice - in that case resultCode/resultName are untouched.
    // Otherwise resultCode is the numeric sl::Result and resultName its enumerator name.
    bool SetD3DDevice(void* device, int& resultCode, const char*& resultName);

    // Turns a REAL DXGI object into a Streamline proxy in place: *object is replaced by SL's
    // wrapper. This is the route the reference run takes (docs, Addendum 14) - the game gets
    // the genuine factory and it is upgraded afterwards, instead of being handed the proxy
    // straight out of the interposer. Streamline logs "Upgrading IDXGIFactory to use SL
    // proxy" when it happens; that line never appeared on the interposer route, and the
    // swapchain Streamline then built was not expanded for frame generation.
    //
    // Returns false when SL is not initialised or does not export slUpgradeInterface, in
    // which case resultCode/resultName are untouched and *object is unchanged.
    bool UpgradeInterface(void** object, int& resultCode, const char*& resultName);

    // The ID3D12Device that was handed to Streamline, or nullptr. Typed as void* for the
    // same reason as InterposerModule(); the following port steps need it.
    void* Device();

    // Asks SL for the RUNTIME state of DLSS-G: is the plugin loaded, and which SL/NGX
    // versions does it report. Unlike slIsFeatureSupported this says nothing about the
    // hardware - it says whether the plugin is live in this process. Only meaningful once
    // a device has been set; the function states in its own output whether that is the case.
    void ReportDlssgRuntimeState(const LogSink& log);

    // Re-asks slIsFeatureSupported(kFeatureDLSS_G) for the adapter the given LUID belongs
    // to. Meant to be called right after slSetD3DDevice with the device's own adapter LUID:
    // that is the most trustworthy availability answer, because by then the SDK is
    // initialised AND has a device. `luid` points at an 8-byte LUID.
    // Returns false when SL is not initialised or the export is missing.
    bool CheckDlssgSupport(const void* luid, unsigned luidSize,
                           int& resultCode, const char*& resultName, const char*& meaning);
}
