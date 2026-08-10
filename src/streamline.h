#pragma once

#include <functional>
#include <string>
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

    // How sl::Preferences is filled, decided by the [DLSSG] INI switches (Addendum 20).
    // Must be set BEFORE the first EnsureInitialised(); slInit runs once per process and
    // a change afterwards has no effect (the module says so in the log if it happens).
    struct InitTuning
    {
        // Strip eAllowOTA | eLoadDownloadedPlugins from the header-default flags. With
        // them set, this process loaded the OTA 2.11 plugin set first, and that older
        // sl.common answered the NGX capability queries for DLSS-G before being replaced
        // by the local 2.12 build. The working reference strips both.
        bool stripOtaFlags = true;
        // Add eUseManualHooking. Both working references declare it, and it matches what
        // this port actually does: the game gets the real factory and we upgrade it via
        // slUpgradeInterface.
        bool manualHookingFlag = true;
        // Keep kFeatureDLSS in featuresToLoad. The game's upscaler runs through its own
        // NGX, not through SL; neither reference loads sl.dlss. Off by default.
        bool loadDlssFeature = false;

        // [DLSSG] SlLogLevel -> sl::Preferences::logLevel. "off" | "info" | "verbose",
        // case-insensitive; anything else falls back to verbose with a log line. Verbose is
        // what every session so far ran with and stays the default: the swapchain-buffer
        // verdict, the DLSS-G capability answers and the Reflex complaints are all only
        // visible at that level. "off" exists because SL's own log callback is a per-frame
        // cost of its own - it formats and hands over strings from inside the present path.
        std::string logLevel = "verbose";

        // [DLSSG] SlApplicationId -> sl::Preferences::applicationId, parsed with strtoul
        // (base 0, so decimal and 0x-hex both work). "0" (the default) keeps the engine
        // identity; anything else replaces it - see the note in BuildPreferences.
        std::string applicationId = "0";
    };
    void SetInitTuning(const InitTuning& tuning);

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
    //
    // `busy`, when given, distinguishes the two outcomes that say NOTHING about whether
    // Streamline works: the call came from the thread that is already inside slInit, or
    // another thread's initialisation did not finish inside the wait window. A caller must
    // degrade that ONE call and stay armed - treating it as an SDK failure is what killed
    // frame generation for a whole session in the first dxgi-proxy run (see the comment on
    // InitialisingOnThisThread below).
    bool EnsureInitialised(bool* busy = nullptr);

    // True when the calling thread is the one currently inside slInit.
    //
    // Why this is not a theoretical case: sl.common.dll STATICALLY IMPORTS
    // dxgi.dll!CreateDXGIFactory (checked in its import table). In dxgi.dll proxy mode that
    // import binds to our own export, so slInit's own adapter enumeration
    // (commonInterface.cpp getSystemCaps) calls straight back into us, on the init thread,
    // while slInit is still running. Such a call must get the plain system factory and must
    // never be interposed.
    bool InitialisingOnThisThread();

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

    // slSetFeatureLoaded(kFeatureDLSS_G, loaded). [DLSSG] SlSetFeatureLoaded calls this from
    // the swapchain creation detours, immediately before the creation is forwarded - the
    // placement OptiScaler's DLSS-G backend uses (DLSSG_Dx12.cpp:210), on the theory that a
    // feature explicitly marked loaded at that moment is what makes Streamline build its
    // frame-generation buffers into the chain.
    //
    // sl_core_api.h attaches two conditions to this entry point and both hold here: a D3D
    // device must exist (the caller has just handed one over) and no other DXGI/D3D call may
    // run in parallel (we are inside the game's own creation call, on its thread).
    //
    // Returns false when SL is not initialised or does not export the function, in which case
    // resultCode/resultName are untouched and nothing was called.
    bool SetDlssgFeatureLoaded(bool loaded, int& resultCode, const char*& resultName);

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
