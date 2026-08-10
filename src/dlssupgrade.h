#pragma once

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
//                       resolution does quality mode X want?". Replacing that pointer with a
//                       wrapper that substitutes the quality mode BEFORE the original runs
//                       means Unreal itself renders at the overridden resolution and creates
//                       the DLSS feature to match. No resampling, no second guess.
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

        // The preset picker.
        int      preset = 0;               // 0 = NGX default
        uint64_t featuresCreated = 0;      // DLSS features built since the game started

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

    // A flag, not a queue: one rebuild satisfies any number of changes made before it runs.
    // SetQuality and SetPreset raise it themselves, so the overlay combos and an F5 reload
    // get the live apply without knowing this exists.
    void RequestRebuild() noexcept;
    bool ConsumeRebuildRequest() noexcept;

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
