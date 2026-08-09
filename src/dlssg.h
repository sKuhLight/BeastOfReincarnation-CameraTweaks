#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

// P4 of the DLSS-G runtime port (docs/windgk_dlssg_investigation.md, Addendum 2).
//
// This is the last missing link between the two halves that already work:
//
//   ViewState  -> camera matrices, camera position, render rect  (live, verified)
//   Streamline -> initialised SDK, device set, DLSS-G plugin loaded, proxy swapchain
//
// What was still missing is the per-frame payload Streamline needs and only the
// renderer knows: the depth and motion vector RESOURCES, the TAA jitter, the motion
// vector scale and the reset flag. Exactly like the NativeDLSSG proxy we take those
// from the NGX parameters the game hands to DLSS Super Resolution, i.e. from
// NVSDK_NGX_D3D12_EvaluateFeature - an API level source that does not depend on the
// build (Addendum 2, "Aufrufort").
//
// Everything in here happens BEFORE the original EvaluateFeature call and can never
// prevent it: the caller in gfxinit.cpp always forwards and always returns the
// original result. This module is therefore free to fail; it just stops feeding SL.
//
// The header deliberately mentions neither NGX nor D3D nor Streamline types, so
// gfxinit.cpp does not gain a single new include from it.
namespace DlssG
{
    using LogSink = std::function<void(std::string_view)>;

    // Everything the [DLSSG] INI section controls, in one place so adding a switch does not
    // change the signature again.
    struct Settings
    {
        // The [DLSSG] Enable switch. When false the whole data pipeline still runs (tags +
        // constants are pushed to SL every frame) but slDLSSGSetOptions is never called with
        // eOn, so no frame is ever generated. That is the state the pipeline is verified in.
        bool enableFrameGeneration = false;

        // [DLSSG] EarlyEnable. WHEN slDLSSGSetOptions(eOn) is called for the first time.
        //
        // Streamline creates its frame-generation buffers ("fake swapchain buffers") while it
        // builds the proxy swapchain, and it keeps them only if DLSS-G is switched on at that
        // moment. The swapchain is created seconds before the user can select DLSS in the
        // menu, i.e. long before the first NGX EvaluateFeature - so a first eOn that waits for
        // that call arrives after the decision has already been made.
        //
        //   true  (default) - eOn is sent as soon as slSetD3DDevice succeeded, before the
        //                     swapchain exists, with only the mandatory fields set.
        //   false           - the old behaviour: the first eOn is the fully specified one from
        //                     the NGX path. Kept so the two orders can be compared.
        //
        // The fully specified call happens in BOTH cases; sl_dlss_g.h allows the options to
        // change at runtime, and everything the early call leaves out is marked "Optional".
        bool earlyEnable = true;

        // [DLSSG] FrameTokenMode. "sl" (default) hands nullptr to slGetNewFrameToken so
        // Streamline owns the frame index; "own" restores the pre-fix behaviour of passing
        // our own monotonic counter. Anything else falls back to "sl" with a log line.
        std::string frameTokenMode = "sl";

        // [DLSSG] EnableReflex. NVIDIA requires Reflex to be active while DLSS-G runs.
        bool enableReflex = true;

        // [DLSSG] StatePollSeconds. How long slDLSSGGetState is reported unconditionally
        // every two seconds. Afterwards it is still polled, but only changes are written.
        int statePollSeconds = 600;

        // [DLSSG] TagHudLess. Streamline registers FOUR required tags for kFeatureDLSS_G:
        // Depth, MotionVectors, HUDLessColor and UIColorAndAlpha. We only ever supplied the
        // first two, which is why DLSS-G accepted the options but never generated a frame.
        // The NGX "Output" resource - the finished upscaled image before the UI is composed
        // on top - is exactly what HUDLessColor asks for. This switch exists to turn that
        // one tag off again for an A/B test.
        bool tagHudLess = true;

        // [DLSSG] HudLessAfterEvaluate. Where the HUDLessColor tag is set relative to the
        // original NVSDK_NGX_D3D12_EvaluateFeature call.
        //   true  (default) - AFTER. The tag then names a resource whose content is the
        //                     upscaled image of THIS frame, and the eValidUntilPresent
        //                     promise ("this resource does not change until Present") is
        //                     actually true, because the only writer - the upscaler - has
        //                     already run.
        //   false           - BEFORE, bundled into the same slSetTagForFrame call as depth
        //                     and motion vectors, the way the NativeDLSSG proxy does it.
        bool hudLessAfterEvaluate = true;

        // [DLSSG] SubmitFromPresent. WHERE the frame token, the buffer tags, the common
        // constants and slDLSSGSetOptions are submitted.
        //
        //   true  (default) - from the Present detour, immediately before the frame is
        //                     presented. This is the order OptiScaler's working DLSS-G
        //                     backend uses: its Present() ends with the call that submits
        //                     all three. DLSS-G reads tags and constants back at present
        //                     time for the frame it is presenting, so submitting them there
        //                     is the only order in which they cannot be a pass out of date.
        //                     The NGX detour still reads the resources - it is the only
        //                     place they exist - but only stashes them.
        //   false           - the old order: everything from the NGX EvaluateFeature detour,
        //                     a whole render pass earlier. Kept for the A/B comparison.
        bool submitFromPresent = true;

        // [DLSSG] OptionsEveryFrame. sl.dlss_g's presentCommon zero-initialises a local
        // options struct (mode = eOff) and fills it through a frame-keyed lookup; a miss
        // means "off" for that present - silently, with DLSSGStatus 0 (Addendum 20, the
        // disassembly of dlfgPresent.cpp). Both working references send slDLSSGSetOptions
        // every frame; "only on change" covers exactly one frame and leaves every other
        // present without options.
        bool optionsEveryFrame = true;

        // [DLSSG] PresentMarkers. ePresentStart immediately before the forwarded Present,
        // ePresentEnd immediately after, then slReflexSleep - all with the same frame token
        // the tags and constants of that frame used. The DLSS-G programming guide calls the
        // present markers required ("provide correct frame indices matching those in common
        // constants"), sl.dlss_g reads sl.param.latency.markerPresentFrame, and both working
        // references send them. With this on, slReflexSleep moves from the submit phase to
        // after the Present, which is where OptiScaler calls it.
        bool presentMarkers = true;

        // [DLSSG] RequestVramEstimate. Whether slDLSSGSetOptions carries
        // DLSSGFlags::eRequestVRAMEstimate. Neither working reference sets any flag, and the
        // estimate only feeds a display value. Off by default since Addendum 20.
        bool requestVramEstimate = false;
    };

    // ngxLog     - "[BoR][NGX]"   : what we read out of the NGX parameters.
    // dlssgLog   - "[BoR][DLSSG]" : what Streamline does with it.
    void Configure(const LogSink& ngxLog, const LogSink& dlssgLog, const Settings& settings);

    // True once Configure() has run. gfxinit only hands over the NGX entry points
    // when this is true, so an unconfigured build behaves exactly as before.
    bool Armed();

    // What the overlay shows. Everything in here is read out of the mutex-guarded snapshot
    // the state poller keeps, WITHOUT consuming it: the poller resets its own counters when
    // it takes a snapshot for the log, and a UI that reads once per frame must not steal
    // that reset. Safe to call from the present thread.
    struct Status
    {
        bool        armed = false;              // Configure() has run
        bool        frameGenerationOn = false;  // what the switch currently asks for
        bool        slDisabled = false;         // an error took Streamline out for this session
        bool        everQueried = false;        // slDLSSGGetState has answered at least once
        bool        optionsAccepted = false;    // slDLSSGSetOptions(eOn) returned eOk
        uint32_t    framesPresented = 0;        // numFramesActuallyPresented, last sample
        uint32_t    framesPresentedPeak = 0;    // largest sample seen so far
        uint64_t    vramBytes = 0;              // estimatedVRAMUsageInBytes
        std::string statusText;                 // decoded DLSSGStatus bits, or "no failure bit"
    };
    Status GetStatus();

    // The overlay's frame-generation toggle. Takes effect on the next NGX evaluate call:
    // the per-frame options path notices the changed mode and sends eOn or eOff. Does
    // nothing before Configure() has run.
    void SetFrameGeneration(bool enabled) noexcept;

    // Called from the D3D12CreateDevice wrapper the moment slSetD3DDevice has returned eOk,
    // i.e. on the game's own thread and BEFORE the game creates its swapchain. This is the
    // only window in which switching DLSS-G on can still influence how Streamline builds
    // that swapchain. Does nothing unless [DLSSG] Enable and [DLSSG] EarlyEnable are both
    // true; never throws, never reports anything the caller has to act on.
    void OnStreamlineDeviceSet() noexcept;

    // Every message Streamline emits through its own log callback, forwarded here before it
    // is written out. Read-only observation: it counts the swapchain-buffer lifecycle lines
    // ("cloneFakeBuffers: ENTRY", "vram free ... fake-swapchain-buffer") so the log can state
    // afterwards whether the frame-generation buffers survived the swapchain creation.
    // Called from Streamline's threads; never throws.
    void OnStreamlineLogLine(std::string_view message) noexcept;

    // Called from the NVSDK_NGX_D3D12_EvaluateFeature wrapper, on the render thread,
    // before the original call. `commandList` is the ID3D12GraphicsCommandList and
    // `ngxParameters` the NVSDK_NGX_Parameter* of that call. Never throws, never
    // touches the parameters, never returns anything the caller has to act on.
    void OnEvaluateFeature(void* commandList, const void* ngxParameters) noexcept;

    // Called from the same wrapper immediately AFTER the original call returned, on the
    // same thread. Everything it needs was stashed by OnEvaluateFeature; when that one
    // bailed out, or [DLSSG] HudLessAfterEvaluate is false, this is a no-op.
    //
    // Its only job is the kBufferTypeHUDLessColor tag: the NGX "Output" resource only
    // holds this frame's upscaled image once the original EvaluateFeature has recorded
    // the upscaling pass into the command list. Depth and motion vectors are INPUTS and
    // must stay where they are - before the original call.
    void OnEvaluateFeatureDone() noexcept;

    // Called from the Present detour on the proxy swapchain (src/swapchain.cpp), on the
    // present thread, BEFORE the call is forwarded. With [DLSSG] SubmitFromPresent this is
    // where the frame token, the buffer tags, the constants and slDLSSGSetOptions go out,
    // using what the last NGX evaluate stashed. A present without a new evaluate submits
    // nothing rather than replaying the previous frame. Never throws.
    void OnPresent() noexcept;

    // Called from the same detour immediately AFTER the original Present returned, on the
    // same thread. With [DLSSG] PresentMarkers this sends ePresentEnd and slReflexSleep for
    // the token OnPresent stashed; without a stashed token (no new NGX frame, markers off)
    // it is a no-op. Never throws.
    void OnPresentCompleted() noexcept;
}
