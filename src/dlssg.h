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

        // [DLSSG] FramesToGenerate. Generated frames between two rendered ones: 1 = 2x,
        // 2 = 3x, ... 5 = 6x. sl_dlss_g.h forbids exceeding DLSSGState::
        // numFramesToGenerateMax, so the per-frame path clamps this against the value the
        // driver reports (on this machine the NGX identity answers 1, i.e. 2x only -
        // Addendum 21; [DLSSG] SlApplicationId exists to test whether the reference's
        // identity unlocks more).
        int framesToGenerate = 1;

        // [DLSSG] FullscreenMenuDetection -> DLSSGFlags::eEnableFullscreenMenuDetection.
        // DLSS-G then pauses interpolation while it detects a full-screen menu, which is
        // where interpolation artefacts are most visible. Neither reference sets it; off
        // by default and toggleable from the overlay.
        bool fullscreenMenuDetection = false;

        // [DLSSG] ShowOnlyInterpolatedFrame -> the debug flag of the same name. Every
        // presented frame is then a generated one, which makes interpolation artefacts
        // (ghosting) directly visible instead of flashing by at half rate.
        bool showOnlyInterpolatedFrame = false;

        // [DLSSG] RetainResourcesWhenOff -> DLSSGFlags::eRetainResourcesWhenOff on the
        // eOff sent when frame generation is toggled off during play. Streamline then
        // keeps its working set allocated, so toggling FG back on is cheap.
        bool retainResourcesWhenOff = false;

        // [DLSSG] ReflexBoost. eLowLatencyWithBoost instead of eLowLatency: the driver
        // holds GPU clocks up when the GPU is not the bottleneck - a bit less latency for
        // more power and heat.
        bool reflexBoost = false;

        // [DLSSG] ReflexFpsLimit (0 = off). The cap always means the PRESENTED rate, i.e.
        // the rate on screen: with 2x frame generation a cap of 120 renders 60 frames and
        // puts 120 up. WHO holds it, and what that does to the frame's single slReflexSleep
        // (Addendum 23):
        //
        //   frame generation requested - our own pacer. It waits out cap interval x the
        //     presents per rendered frame at the start of every client present and
        //     sl.reflex is given frameLimitUs 0, so the sleep STAYS after the Present where
        //     the first working generation was verified. The multiplier only applies once
        //     DLSS-G has provably attached; until then the cap is paced undivided.
        //   otherwise - ReflexOptions::frameLimitUs as before, with the interval divided by
        //     the presents per rendered frame because that limiter paces presents.
        //     sl_reflex.h documents it as independent of the Reflex mode. A non-zero value
        //     makes the sleep BLOCK, and a block behind the Present lets the render thread
        //     run an evaluate ahead until sl.dlss_g rejects the present markers as stale -
        //     which is why that combination, and only that one, moves the sleep to the
        //     start of the frame.
        int reflexFpsLimit = 0;

        // [DLSSG] SkipReset. Forces Constants::reset to eFalse even when the game's NGX
        // reset flag fires. DLSS-G restarts interpolation on every reset; a game that
        // raises the flag too eagerly turns that into stutter around camera cuts.
        bool skipReset = false;

        // [DLSSG] UIRecomposition -> DLSSGOptions::enableUserInterfaceRecomposition
        // (struct version 4). We tag UIColorAndAlpha with a null resource, so this asks
        // DLSS-G to reconstruct the UI region itself instead of interpolating straight
        // through it. Experimental: OptiScaler never sets the field.
        bool uiRecomposition = false;

        // [DLSSG] MotionVectorsDilated. "auto" (default) derives the flag per frame from
        // the MV resolution the way it always was; "on"/"off" force it. A/B switch
        // against disocclusion ghosting at distant geometry during camera pans.
        std::string motionVectorsDilated = "auto";

        // [DLSSG] MotionVectorsJittered -> Constants::motionVectorsJittered. Whether the
        // MVs are declared to carry the TAA jitter; was hard-coded false. A/B switch.
        bool motionVectorsJittered = false;

        // [DLSSG] NullTags. Whether the two buffers we do not have (kBufferTypeBackbuffer,
        // kBufferTypeUIColorAndAlpha) are tagged with a null resource - the explicit "not
        // provided" both of them are registered as REQUIRED for. true is what every session
        // so far ran with; false drops them from the tag list entirely, as the A/B test of
        // whether the two extra tags cost anything per frame. The self-disabling on a
        // rejected tag list is unaffected either way.
        bool nullTags = true;

        // [DLSSG] RenderSubmitMarkers. The eRenderSubmitStart/End PCL pair around our own
        // submission. What that pair describes is a RENDER submission, and on this port the
        // thing it brackets is the present-path payload instead - so it is a candidate for
        // an A/B run. slReflexSleep and the present markers are never affected by it.
        bool renderSubmitMarkers = true;

        // [DLSSG] OwnFgLimiter. Who enforces reflexFpsLimit while frame generation multiplies
        // the presents: true (default) = our own pacer at the start of every client present,
        // and sl.reflex gets frameLimitUs = 0; false = the pre-Addendum-23 behaviour (divided
        // interval to sl.reflex, sleep moved to the frame start). Addendum 23 measured the
        // driver limiter blocking 13-16.6 ms per frame under FG regardless of the cap value,
        // which is the whole reason this exists. Without frame generation nothing changes -
        // the driver limiter keeps the cap either way.
        bool ownFgLimiter = true;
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

        // The runtime-tunable knobs, so the overlay can render its widgets from one call.
        bool        reflexOn = false;           // [DLSSG] EnableReflex as it currently stands
        bool        reflexBoost = false;
        int         reflexFpsLimit = 0;         // 0 = off
        uint32_t    framesToGenerate = 1;       // requested (1 = 2x), before the clamp
        uint32_t    generateMax = 0;            // numFramesToGenerateMax, 0 = not reported yet
        bool        dynamicMfgSupported = false;
        bool        menuDetection = false;
        bool        showOnlyInterpolated = false;
        bool        skipReset = false;
        bool        uiRecomposition = false;
        int         mvDilated = -1;         // -1 auto, 0 forced off, 1 forced on
        bool        mvJittered = false;
    };
    Status GetStatus();

    // The overlay's frame-generation toggle. Takes effect on the next NGX evaluate call:
    // the per-frame options path notices the changed mode and sends eOn or eOff. Does
    // nothing before Configure() has run.
    void SetFrameGeneration(bool enabled) noexcept;

    // The remaining overlay knobs, same contract as SetFrameGeneration: they only flip an
    // atomic, and the per-frame path (render/present thread) notices the change and makes
    // the actual Streamline call there. Safe to call from the present thread.
    void SetReflex(bool enabled) noexcept;                    // eOff goes out on disable
    void SetReflexBoost(bool enabled) noexcept;
    void SetReflexFpsLimit(int fps) noexcept;                 // 0 = off, clamped to [0, 500]
    void SetFramesToGenerate(int frames) noexcept;            // 1 = 2x, clamped to [1, 5]
    void SetFullscreenMenuDetection(bool enabled) noexcept;
    void SetShowOnlyInterpolatedFrame(bool enabled) noexcept;
    void SetSkipReset(bool enabled) noexcept;
    void SetUiRecomposition(bool enabled) noexcept;
    void SetMotionVectorsDilated(int mode) noexcept;          // -1 auto, 0 off, 1 on
    void SetMotionVectorsJittered(bool enabled) noexcept;

    // The two halves of the INI round trip for exactly the knobs above. Everything else in
    // Settings is read once at start-up and cannot be changed at runtime, so re-applying it
    // mid-session would be meaningless at best.
    //
    // WriteBackToConfig  - atomics -> Config items, called right before the file is written.
    //                      Without it the INI would only ever be saved with the values the
    //                      session STARTED with, because the overlay talks to the atomics.
    // ApplyConfigSnapshot - Config items -> atomics, called after an F5 reload, without the
    //                      log wall Configure() writes. Without it a reload changes the
    //                      items and leaves the runtime on the old values, silently.
    //
    // BOTH do nothing unless the module is armed: an unarmed module never received the
    // configured values, so writing its defaults back would erase the user's INI settings.
    // Game thread only - they touch the Config items, which are not atomic.
    void WriteBackToConfig();
    void ApplyConfigSnapshot();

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
    // using what the last NGX evaluate stashed. A present without a new evaluate never
    // replays the previous frame's payload; it only keeps the Reflex/PCL chain alive with a
    // fresh frame token, the present markers and that frame's slReflexSleep, because the
    // game's evaluates break off for hundreds of milliseconds at a time and a broken chain
    // makes sl.dlss_g stop interpolating. Never throws.
    void OnPresent() noexcept;

    // Called from the same detour immediately AFTER the original Present returned, on the
    // same thread. With [DLSSG] PresentMarkers this sends ePresentEnd for the token OnPresent
    // stashed - from the full submission or from the marker-only path; without a stashed
    // token (markers off, Reflex off, nothing submitted yet) it is a no-op. The
    // frame's single slReflexSleep follows here only when [DLSSG] ReflexFpsLimit is 0 - with
    // a limit the sleep blocks, and the frame already took it at its start. Never throws.
    void OnPresentCompleted() noexcept;

    // [DLSSG] PresentTimingLog. Called from the Present detour with the four
    // QueryPerformanceCounter stamps of ONE presented frame, as the very last thing the detour
    // does (occlusion probes - DXGI_PRESENT_TEST - are not presents and must not report):
    //
    //   enter         - detour entry, before anything else happens
    //   beforeForward - immediately before the original Present is called
    //   afterForward  - immediately after it returned
    //   done          - after OnPresentCompleted() and the frame boundary
    //
    // Raw QPC ticks, not microseconds: the conversion needs the frequency and belongs on this
    // side. The function aggregates one second at a time on the calling thread and writes a
    // single [FG-time] line per window; it makes no Streamline, D3D or engine call, takes no
    // lock and allocates nothing per frame. With the switch off it returns on one relaxed
    // load. Never throws - a failure switches the instrumentation off, nothing else.
    void NotePresentTiming(int64_t enter, int64_t beforeForward, int64_t afterForward,
                           int64_t done) noexcept;

    // Whether [DLSSG] PresentTimingLog is currently on - one relaxed load of the same flag
    // NotePresentTiming checks itself. It exists so the caller can skip the four
    // QueryPerformanceCounter reads as well: the documentation promises that PresentTimingLog =
    // false costs the present path nothing, and four QPC reads per present are not nothing.
    // NotePresentTiming keeps its own check, so calling it unguarded stays correct. Never throws.
    bool PresentTimingActive() noexcept;
}
