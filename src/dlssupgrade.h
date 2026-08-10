#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

// The [Upscaler] "DLSS upgrade" package: everything that improves the game's own DLSS
// Super Resolution without touching a single file in the game folder.
//
// Three of the four parts live here, all of them hanging off machinery that already
// exists in gfxinit.cpp:
//
//   1. DLL override   - the game's DLSS plugin ships nvngx_dlss.dll 3.7.20. The NGX core
//                       (_nvngx.dll, the driver side loader) is what actually LoadLibrary's
//                       that snippet, so the loader detours are extended into _nvngx.dll's
//                       import table and the load is answered with the 310.7 copy from
//                       NativeDLSSG_Streamline.
//   2. Quality picker - NGX stores a "DLSSOptimalSettingsCallback" function pointer in every
//                       capability parameter object; the engine calls it to ask "what render
//                       resolution does quality mode X want?". That pointer is replaced with a
//                       wrapper that substitutes the quality mode BEFORE the original runs,
//                       and the same mode is written onto the parameters of every feature
//                       creation.
//                       MEASURED ON THIS BUILD, and the reason the wrapper is not the whole
//                       story: the engine asks that question a handful of times during
//                       start-up and then NEVER AGAIN (the delta log after the first rebuild
//                       nudge says "the feature was rebuilt but the engine did not re-query
//                       the optimal settings"), and it renders at a fixed 50% of the display
//                       resolution - 2560x720 out of 5120x1440 - whichever quality enum NGX
//                       is handed. So this game does not derive its render resolution from
//                       the NGX optimal settings, and a quality hint on its own is visually
//                       inert. The render resolution is therefore additionally driven through
//                       the engine's own r.ScreenPercentage, from the game thread in
//                       camera.cpp - see QualityScreenPercentage below.
//   3. Preset picker  - the NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_* parameters, forced
//                       on the parameter object before the feature is created.
//
// The fourth part - sharpening - is deliberately NOT here: the NGX "Sharpness" parameter has
// been a no-op since DLSS 2.5.1 and the 310.x runtime has no sharpener at all, so the only
// honest implementation is the engine's own r.Tonemapper.Sharpen. That is a console command
// and therefore belongs on the game thread, where camera.cpp already dispatches such things.
//
// Every entry point below is called from a loader or render detour. None of them may throw,
// none of them may prevent the original call, and any surprise (missing DLL, missing export,
// a parameter object that behaves unexpectedly) degrades into "log it once and pass through".
//
// The header mentions neither NGX nor D3D types so gfxinit.cpp gains no include from it.
namespace DlssUpgrade
{
    using LogSink = std::function<void(std::string_view)>;

    struct Settings
    {
        // [Upscaler] UpgradeDLSS.
        bool upgradeDll = true;

        // [Upscaler] QualityMode, already resolved to an NVSDK_NGX_PerfQuality_Value.
        // -1 means "leave the game's choice alone".
        int quality = -1;

        // [Upscaler] RenderPreset, already resolved to an NVSDK_NGX_DLSS_Hint_Render_Preset.
        // 0 is the NGX default, i.e. "do not force anything".
        int preset = 0;

        // [Upscaler] UltraPerformanceScreenPercentage - what QualityScreenPercentage answers
        // for UltraPerformance instead of the mode's real 33.3. MEASURED (Addendum 23.3): at
        // 33 this game abandons its DLSS pass entirely, so the default is the lowest value
        // that was seen to keep it. Clamped to [33, 99] by Configure.
        float ultraPerformancePercentage = 50.0f;
    };

    // INI string -> enum. Both are tolerant: an unknown name resolves to "off"/"default" and
    // the caller logs it. Free functions so the caller can decide whether the feature package
    // is wanted at all before anything is configured.
    //
    // ParseQuality: "off"/"" -> -1, otherwise NVSDK_NGX_PerfQuality_Value.
    // ParsePreset:  "default"/"" -> 0, otherwise NVSDK_NGX_DLSS_Hint_Render_Preset.
    //
    // ParsePreset still answers A-D even though the 310.x header lists them as removed. An
    // INI written for an older release must not stop loading because of a name change; the
    // runtime falls back to its own default for those four, and Configure/SetPreset say so
    // once in the log. The overlay no longer offers them.
    int ParseQuality(std::string_view name);
    int ParsePreset(std::string_view name);

    // Human readable inverse of the two above, for the log and the overlay.
    const char* QualityName(int quality);
    const char* PresetName(int preset);

    // Quality mode -> the percentage of the display resolution the ENGINE should render at,
    // i.e. the value for r.ScreenPercentage. 0 means "do not drive it" and covers both "Off"
    // and every mode without a published ratio.
    //
    // This table exists because of the measurement quoted at the top of this file: the game
    // ignores the NGX optimal settings and renders at a fixed percentage, so the only way a
    // quality mode can become a real render resolution here is the engine's own screen
    // percentage. The numbers are NVIDIA's published ratios - DLAA 1:1, Quality 1/1.5,
    // Balanced 1/1.7, Performance 1/2, Ultra Performance 1/3 - so the resolution the engine
    // renders at matches what the same mode would produce in a game that asks NGX properly.
    //
    // Lives here rather than in camera.cpp so the NVSDK_NGX_PerfQuality_Value numbering stays
    // in the one file that includes the NGX headers.
    //
    // ONE mode does not get its published ratio: UltraPerformance answers
    // [Upscaler] UltraPerformanceScreenPercentage (default 50) instead of 33. MEASURED
    // (Addendum 23.3, five switches in one session): with 33 in r.ScreenPercentage this game
    // stops calling NVSDK_NGX_D3D12_EvaluateFeature altogether and never creates another DLSS
    // feature - it drops its DLSS pass and upscales with its own temporal upsampler instead,
    // which is the only engine-visible difference between the UltraPerformance and the
    // Performance path in this module. Every mode at or above 50 keeps DLSS. The value is a
    // knob rather than a constant because the exact threshold is not known: the user can walk
    // it down (45? 40?) and read the answer off the log.
    float QualityScreenPercentage(int quality);

    // The real 1/3 ratio of the mode, i.e. what UltraPerformance would ask for if this game
    // tolerated it. Only for log lines and the overlay hint that name both numbers.
    float UltraPerformanceRealPercentage();

    // Must run before the loader detours are installed: the game resolves the NGX entry
    // points about eleven seconds in, but _nvngx.dll can be loaded at any time and the DLL
    // override only works if we are in place first.
    void Configure(const LogSink& log, const Settings& settings);

    // True once Configure() has run. gfxinit only hands over the NGX parameter entry points
    // and only consults the library redirection when this is true.
    bool Armed();

    // ---- loader side ------------------------------------------------------------------
    //
    // Called from the LoadLibraryW / LoadLibraryExW detours BEFORE the call is forwarded.
    // Returns the path to load instead of `requested`, or nullptr to load `requested`
    // unchanged. The returned string is owned by this module and lives until the process
    // ends, so the caller may hand it straight to the original loader function.
    const wchar_t* RedirectLibraryLoad(const wchar_t* requested) noexcept;

    // Called from the same detours AFTER the call returned, with the module the loader
    // produced. Only used to notice that nvngx_dlss.dll became resident and to record where
    // it came from; `requested` is the path as the caller wrote it.
    void OnLibraryLoaded(const wchar_t* requested, void* module) noexcept;

    // ---- NGX side ---------------------------------------------------------------------
    //
    // Called after NVSDK_NGX_D3D12_AllocateParameters / GetCapabilityParameters /
    // GetParameters returned successfully. `parameters` is the NVSDK_NGX_Parameter* the game
    // received; `source` names the export for the log. This is where the optimal-settings
    // callback is swapped and where the preset hints are seeded.
    void OnParametersCreated(void* parameters, const char* source) noexcept;

    // Called from the NVSDK_NGX_D3D12_CreateFeature detour BEFORE the original runs. Writes
    // the preset hints and the overridden PerfQualityValue onto the creation parameters -
    // presets are only ever read here, which is why a preset change needs the feature to be
    // rebuilt before it shows.
    void OnCreateFeature(void* parameters) noexcept;

    // Called from the NVSDK_NGX_D3D12_EvaluateFeature detour BEFORE the original runs.
    // Re-asserts the preset hints. Strictly speaking redundant - by evaluate time the model
    // is chosen - but harmless and it keeps the parameter object honest for anything that
    // reads it back.
    void OnEvaluateFeature(void* parameters) noexcept;

    // ---- overlay ----------------------------------------------------------------------

    struct Status
    {
        bool armed = false;

        // The DLL override.
        bool        upgradeRequested = false;
        bool        replacementPresent = false;   // our 310.7 copy exists on disk
        bool        redirected = false;           // at least one load was answered with it
        std::string replacementVersion;           // file version of the copy we hand out
        std::string loadedVersion;                // file version of the resident nvngx_dlss.dll
        std::string loadedPath;                   // where that resident copy came from

        // The quality picker.
        int      quality = -1;             // -1 = the game decides
        bool     callbackHooked = false;   // the optimal-settings wrapper is installed
        uint64_t callbackCalls = 0;
        uint32_t lastRenderWidth = 0;      // what the wrapper last answered
        uint32_t lastRenderHeight = 0;
        uint32_t lastDisplayWidth = 0;
        uint32_t lastDisplayHeight = 0;

        // What the last feature creation was really handed. Unlike the four values above -
        // which are the wrapper's ANSWERS, and this build stops asking after start-up - these
        // are the sizes the engine put on the creation parameters, i.e. the render resolution
        // that is actually being upscaled. This is the number that settles whether a quality
        // change did anything.
        uint32_t createRenderWidth = 0;
        uint32_t createRenderHeight = 0;
        uint32_t createDisplayWidth = 0;
        uint32_t createDisplayHeight = 0;

        // The preset picker.
        int      preset = 0;               // 0 = NGX default
        uint64_t featuresCreated = 0;      // DLSS features built since the game started

        // r.ScreenPercentage, driven from the quality mode by camera.cpp.
        bool  screenPercentageProbed = false;     // a write was attempted and read back
        bool  screenPercentageWritable = false;   // ...and the value took
        bool  screenPercentageDriven = false;     // the override currently owns the variable
        float screenPercentageWanted = 0.0f;      // what the selected quality mode asks for
        float screenPercentageValue = 0.0f;       // last readback, i.e. what is in effect

        // The engine bridge - see below. Folded into the status so the overlay needs a
        // single call per frame instead of two.
        bool        engineProbed = false;
        bool        rebuildAvailable = false;
        std::string rebuildVariable;       // the console variable the nudge uses
        std::string engineVariables;       // every r.NGX.* variable the survey found
        uint64_t    rebuildsRequested = 0;
        uint64_t    rebuildsPerformed = 0;
    };
    Status GetStatus();

    // Overlay knobs. Both only store a value; the next callback / feature creation picks it
    // up on whatever thread it happens to run on. Safe to call from the present thread.
    void SetQuality(int quality) noexcept;   // -1 = off, otherwise NVSDK_NGX_PerfQuality_Value
    void SetPreset(int preset) noexcept;     // 0 = NGX default

    // The quality override on its own, without the locks and the resident-module refresh
    // GetStatus does. The game thread polls this every tick to notice a change, so it has to
    // be a single relaxed load and nothing else.
    int GetQualityOverride() noexcept;

    // How many DLSS features the GAME has built since the process started - Status'
    // featuresCreated on its own, again without the locks and the resident-module refresh.
    //
    // The game thread polls this every tick as a GATE, which is why it is worth its own
    // single-relaxed-load entry point. A/B MEASURED ON THIS BUILD: with [Upscaler] QualityMode
    // set, camera.cpp wrote r.ScreenPercentage and fired the r.NGX.DLSS.Preset rebuild nudge on
    // the first UWorld - still in the main menu, with this counter at 0, i.e. before the game's
    // own DLSS plugin had ever created a feature - and the plugin then never created one at
    // all: no "DLSS feature created" line for the rest of the session unless the user changed
    // the quality mode by hand, hence no NGX evaluates and no frame generation. With
    // QualityMode=Off, frame generation attached by itself on the same build. So every
    // engine-side override in camera.cpp waits for this to answer non-zero. Any thread.
    uint64_t FeaturesCreated() noexcept;

    // ---- engine bridge ----------------------------------------------------------------
    //
    // Neither of the two knobs above reaches the image on its own. NGX reads a quality mode
    // and a render preset while the DLSS feature is BUILT, and nothing in this module can
    // build one - only the engine can. So the other half of "live" lives on the game thread:
    // camera.cpp surveys the DLSS plugin's own r.NGX.* console variables once, and whenever a
    // knob changes it moves one of them and puts it straight back. The plugin reconfigures
    // its upscaler, the reconfiguration runs through our optimal-settings wrapper and our
    // CreateFeature hook, and both values land in the same rebuild.
    //
    // Note what is deliberately NOT needed here: the numeric MEANING of the plugin's own
    // quality value. It is read, changed and restored, so the plugin's enum - which differs
    // between DLSS plugin versions - never has to be guessed at. The value we push through
    // NGX is our own, written by the wrapper.

    struct EngineBridge
    {
        bool        probed = false;      // the survey has run
        bool        available = false;   // a variable was found AND proved writable
        std::string variable;            // its name, empty when the survey found nothing
        std::string found;               // every r.NGX.* variable the survey saw
    };

    // Game thread. Called once after the survey and again if the writability verdict changes.
    void PublishEngineBridge(const EngineBridge& bridge);

    // Any thread.
    EngineBridge GetEngineBridge();

    // The r.ScreenPercentage half of the bridge - the part that turns a quality mode into a
    // real render resolution on a game that ignores the NGX optimal settings. Owned by the
    // game thread, published so the overlay can be honest about which of the two the user is
    // getting: a live resolution change, or an NGX hint with nothing behind it.
    struct ScreenPercentage
    {
        bool  probed = false;      // a write was attempted and read back at least once
        bool  writable = false;    // ...and the value took
        bool  driven = false;      // a quality mode is currently driving the variable
        float wanted = 0.0f;       // what that mode asks for, 0 when the override is off
        float value = 0.0f;        // last readback
    };

    // Game thread.
    void PublishScreenPercentage(const ScreenPercentage& state);

    // The same event, lock-free, for the ONE reader that cannot take a lock: the FG heartbeat
    // in dlssg.cpp runs on the present thread and has to be able to say "the evaluates stopped
    // when the render resolution moved" - the failure mode UltraPerformance walked into (see
    // QualityScreenPercentage above). Four relaxed loads and nothing else; no lock, no engine
    // call, no allocation.
    //
    // `serial` counts the times the mod really took r.ScreenPercentage to a NEW value (a
    // readback-proven write, so a build where the variable is refused never stamps anything).
    // 0 means it has not happened yet. `tick` is the GetTickCount64 of that write.
    //
    // The four values are read one after another, so a stamp taken exactly while the game
    // thread writes one can pair a new serial with an old percentage. That is acceptable here
    // and nowhere else: the reader is a once-per-second diagnostic that sees the next stamp a
    // second later anyway.
    struct ScreenPercentageStamp
    {
        uint64_t serial = 0;
        uint64_t tick = 0;
        int      quality = -1;      // the mode that asked for it
        float    percentage = 0.0f; // what went into r.ScreenPercentage
    };
    ScreenPercentageStamp GetScreenPercentageStamp() noexcept;

    // A flag, not a queue: one rebuild satisfies any number of changes made before it runs.
    // SetQuality and SetPreset raise it themselves, so the overlay combos and an F5 reload
    // get the live apply without knowing this exists.
    void RequestRebuild() noexcept;
    bool ConsumeRebuildRequest() noexcept;

    // The same flag, for a caller OUTSIDE this module that wants the DLSS feature re-created
    // for its own reasons rather than because a quality or preset knob moved. Currently that
    // caller is the DLSS-G self-kick in dlssg.cpp: frame generation only ever attached on this
    // build after the GAME re-created its DLSS feature, and this is the one mechanism in the
    // mod that can produce such a creation.
    //
    // Unlike RequestRebuild it answers whether the request can be honoured at all, so the
    // caller can say so once instead of waiting for something that will never happen:
    //
    //   true  - the flag is up; the game thread nudges the console variable on its next tick.
    //   false - nothing was raised and `unavailable` holds a human readable reason (the
    //           package is not armed, the r.NGX.* survey has not run, no variable is
    //           registered, or the one that is refused a write).
    //
    // `reason` is logged verbatim through the [Upscaler] sink, so the log says who asked and
    // why. Any thread.
    bool RequestFeatureRebuild(const char* reason, std::string& unavailable);

    // Game thread, after a nudge went through - purely so the overlay can show that the mod
    // did its part even when the plugin decided not to rebuild anything.
    void NotifyRebuildPerformed() noexcept;

    // The INI round trip for those two. The overlay combos drive the atomics above, not the
    // items, so without WriteBackToConfig a saved INI would keep the start-up choice; and
    // without ApplyConfigSnapshot an F5 reload would change the item and leave the runtime
    // where it was. [Upscaler] Sharpness needs neither - its slider edits the item directly.
    //
    // Both do nothing while unarmed: the atomics then never received the configured values.
    // Game thread only, because the Config items are not atomic.
    void WriteBackToConfig();
    void ApplyConfigSnapshot();
}
