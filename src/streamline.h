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

    // log      - the probe's own narration.
    // slLog    - every message Streamline itself emits through its log callback. This one
    //            is kept alive for the whole process lifetime because SL keeps calling it
    //            after Probe() has returned (the SDK is deliberately not shut down).
    void Probe(const LogSink& log, const LogSink& slLog);
}
