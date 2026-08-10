#pragma once

#include <ini.h>

namespace Config
{
    struct CameraValues
    {
        float FOVOffset = 0.0f;
        float DistanceOffset = 0.0f;
        float HorizontalOffset = 0.0f;
        float VerticalOffset = 0.0f;
    };

    struct CameraProfileState
    {
        CameraValues Values{};
        bool UseGameplayValues = true;
    };

    struct CameraSaveState
    {
        CameraValues Gameplay{};
        CameraProfileState Combat{};
        CameraProfileState Vehicle{};
        CameraProfileState Obstructed{};
        CameraProfileState KuAttack{};
        CameraProfileState Finisher{};
    };

    struct IConfigItem {
        virtual void Parse(mINI::INIStructure& ini) = 0;

        // Introspection for the generic save path. SaveAllSettings walks the registry and
        // therefore has to be able to ask every item where it lives and what its current
        // value looks like as INI text - without knowing its type. Serialisation is the
        // exact inverse of Parse ("true"/"false", plain digits, three decimals for floats,
        // strings verbatim), because anything else would drift on a save/reload round trip.
        [[nodiscard]] virtual const std::string& Section() const = 0;
        [[nodiscard]] virtual const std::string& Key() const = 0;
        [[nodiscard]] virtual std::string SerializeValue() const = 0;

        virtual ~IConfigItem() = default;
    };

    inline std::vector<IConfigItem*>& Registry() {
        static std::vector<IConfigItem*> instance;
        return instance;
    }

    template <typename T>
    class Item : public IConfigItem {
    private:
        std::string m_section;
        std::string m_key;
        T m_default;
        T m_value;
        std::optional<T> m_min;
        std::optional<T> m_max;

    public:
        Item(std::string section, std::string key, T defaultValue)
            : m_section(std::move(section)), m_key(std::move(key)), m_default(defaultValue), m_value(defaultValue), m_min{}, m_max{}
        {
            Registry().push_back(this);
        }

        Item(std::string section, std::string key, T defaultValue, T min, T max) 
            : m_section(std::move(section)), m_key(std::move(key)), m_default(defaultValue), m_value(defaultValue), m_min(min), m_max(max)
        {
            Registry().push_back(this);
        }

        operator T() const { return m_value; }
        [[nodiscard]] T Get() const { return m_value; }

        void Set(T newValue) {
            if constexpr (std::is_same_v<T, int> || std::is_same_v<T, float>) {
                if (m_min)
                    newValue = std::clamp(newValue, *m_min, *m_max);
            }
            m_value = newValue;
        }

        Item& operator=(T newValue) {
            Set(newValue);
            return *this;
        }

        [[nodiscard]] const std::string& Section() const override { return m_section; }
        [[nodiscard]] const std::string& Key() const override { return m_key; }

        // Three decimals for floats is what every camera write has used since the first
        // version, so an INI saved by this build stays byte-comparable with the old ones
        // for the keys they share.
        [[nodiscard]] std::string SerializeValue() const override
        {
            if constexpr (std::is_same_v<T, bool>)
                return m_value ? "true" : "false";
            else if constexpr (std::is_same_v<T, float>)
                return std::format("{:.3f}", m_value);
            else if constexpr (std::is_same_v<T, std::string>)
                return m_value;
            else
                return std::format("{}", m_value);
        }

        void Parse(mINI::INIStructure& ini) override
        {
            if (!ini.has(m_section) || !ini[m_section].has(m_key)) {
                LOG_INFO("Config Parse: [{}]: {} not found, using default: {}", m_section, m_key, m_default);
                m_value = m_default;
                return;
            }

            const std::string& raw = ini[m_section][m_key];

            if constexpr (std::is_same_v<T, bool>) {
                std::string lowerRaw = raw; 
                std::transform(lowerRaw.begin(), lowerRaw.end(), lowerRaw.begin(), ::tolower);
                m_value = (lowerRaw == "true" || lowerRaw == "1");
            }
            else if constexpr (std::is_same_v<T, int> || std::is_same_v<T, float>) {
                if (std::from_chars(raw.data(), raw.data() + raw.size(), m_value).ec != std::errc{}) {
                    LOG_WARN("Config Parse: [{}]: {}: \"{}\" is invalid, using default: {}", m_section, m_key, raw, m_default);
                    m_value = m_default;
                    return;
                }
                if (m_min && (m_value < *m_min || m_value > *m_max)) {
                    T original = m_value;
                    m_value = std::clamp(m_value, *m_min, *m_max);
                    LOG_WARN("Config Parse: [{}]: {}: {} is out of range. Clamped to: {}", m_section, m_key, original, m_value);
                    return;
                }
            }
            else if constexpr (std::is_same_v<T, std::string>) {
                m_value = raw;
            }

            LOG_INFO("Config Parse: [{}]: {} = {}", m_section, m_key, m_value);
        }
    };

    inline Item<bool> EnableConsole       { "Developer Console",        "Enabled", false };
    inline Item<bool> FixAspect           { "Fix Aspect Ratio",         "Enabled", false };
    inline Item<bool> FixHUD              { "Fix HUD",                  "Enabled", false };

    inline Item<float> SubtitleScale       { "Subtitles",                "Scale", 1.0f, 0.5f, 3.0f };

    inline Item<bool>  FixEnemyGauge       { "Enemy Gauge Fix",          "Enabled", true };
    inline Item<float> GaugeFillScaleX     { "Enemy Gauge Fix",          "FillScaleX", 0.92f, 0.05f, 2.0f };
    inline Item<float> GaugeFillScaleY     { "Enemy Gauge Fix",          "FillScaleY", 0.4f, 0.05f, 2.0f };
    inline Item<float> BossFillScaleX      { "Enemy Gauge Fix",          "BossFillScaleX", 0.92f, 0.05f, 2.0f };
    inline Item<float> BossFillScaleY      { "Enemy Gauge Fix",          "BossFillScaleY", 0.4f, 0.05f, 2.0f };
    inline Item<float> StaggerFillScaleX   { "Enemy Gauge Fix",          "StaggerFillScaleX", 0.92f, 0.05f, 2.0f };
    inline Item<float> StaggerFillScaleY   { "Enemy Gauge Fix",          "StaggerFillScaleY", 0.4f, 0.05f, 2.0f };

    inline Item<bool>  KeepRunningWhenUnfocused { "Background Behaviour", "KeepRunningWhenUnfocused", false };

    // Master switch for the in-game overlay (hooks are only installed when
    // enabled), and whether F12 (the overlay toggle) also freezes game time
    // while the overlay is open.
    inline Item<bool>  OverlayEnabled           { "Overlay", "Enabled", true };
    inline Item<bool>  OverlayFreeze            { "Overlay", "FreezeOnF12", true };

    // Spoofs the one start-up check that makes the game fall back to FSR 1. Dead since game
    // update 1.0.7 - the byte pattern it needs is gone - which is what RestoreDLSS below is
    // for. Kept because the pattern may well come back, and because a build that still has
    // it is fixed BEFORE the reset instead of after it.
    inline Item<bool>  FixDLSSStartup           { "Upscaler", "FixDLSSStartup", true };
    // The fallback for the same bug, through the DLSS plugin's own Blueprint API instead of
    // a byte pattern: once the game has a world, UDLSSLibrary is asked whether DLSS is
    // supported and switched off, and if both are true the start-up reset has struck and
    // DLSS is switched back on. Once per session, never retried - see UpdateDlssRestore in
    // camera.cpp. The mode cannot be the one that was selected before (the game has already
    // overwritten its saved graphics settings with the FSR 1 fallback), so a sensible
    // default is used and the log says so.
    inline Item<bool>  RestoreDLSS              { "Upscaler", "RestoreDLSS", true };
    // Loads the nvngx_dlss.dll shipped in NativeDLSSG_Streamline (310.7) instead of the
    // 3.7.20 the game's DLSS plugin carries. The swap happens at load time - no file in
    // the game folder is touched - so a game update cannot undo it and cannot break it.
    // Falls back to the game's own DLL, with a log line, whenever ours is missing.
    inline Item<bool>  UpgradeDLSS              { "Upscaler", "UpgradeDLSS", true };
    // Forces a DLSS quality mode regardless of what the graphics menu offers:
    // "Off" (the game decides), "DLAA", "Quality", "Balanced", "Performance",
    // "UltraPerformance". Applied by wrapping the optimal-settings callback NGX stores
    // in the parameter object, so the ENGINE renders at the overridden resolution -
    // this is not a post-hoc rescale.
    inline Item<std::string> UpscalerQuality    { "Upscaler", "QualityMode", "Off" };
    // What QualityMode = UltraPerformance really drives r.ScreenPercentage to. The mode's own
    // ratio is 1/3, and MEASURED on this game (Addendum 23.3) that value makes the engine drop
    // its DLSS pass altogether: no NGX evaluate, no further DLSS feature, no frame generation,
    // for as long as the mode is selected. 50 is the lowest value that was seen to keep DLSS,
    // so that is the default; the range allows walking it down to find the real threshold.
    inline Item<float> UpscalerUltraPerformance { "Upscaler", "UltraPerformanceScreenPercentage", 50.0f, 33.0f, 99.0f };
    // The DLSS render preset (the AI model): "Default" leaves the game's choice alone,
    // "E", "F" are the last CNN presets and "J".."M" the transformer family. "K" is the
    // one worth having - the 310.x transformer default and the reason to upgrade the DLL.
    // "A".."D" are still parsed so an older INI keeps loading, but 310.x removed them and
    // falls back to its own default; the log says so once. Presets are read when the DLSS
    // feature is CREATED, so the game thread asks the DLSS plugin for a rebuild whenever
    // this changes - see UpdateDlssFeatureRebuild in camera.cpp.
    inline Item<std::string> UpscalerPreset     { "Upscaler", "RenderPreset", "Default" };
    // Sharpening strength, 0 = do not touch anything. NGX's own "Sharpness" parameter has
    // been ignored since DLSS 2.5.1 and 310.x has no built-in sharpener at all, so this
    // drives the engine instead: r.Tonemapper.Sharpen, set from the game thread.
    inline Item<float> UpscalerSharpness        { "Upscaler", "Sharpness", 0.0f, 0.0f, 2.0f };

    inline Item<bool>  DisableCameraLag   { "Camera Smoothing",         "DisableCameraLag", false };
    inline Item<bool>  DisableMouseSmoothing { "Camera Smoothing",      "DisableMouseSmoothing", false };

    inline Item<bool>  AdjustCamera       { "Camera Adjustments",       "Enabled", true };
    inline Item<float> CameraFOVOffset     { "Camera Adjustments",       "FOVOffset", 0.0f, -60.0f, 60.0f };
    inline Item<float> CameraDistanceOffset { "Camera Adjustments",     "CameraDistanceOffset", 0.0f, -500.0f, 2000.0f };
    inline Item<float> CameraHorizontalOffset { "Camera Adjustments",   "HorizontalPositionOffset", 0.0f, -10.0f, 10.0f };
    inline Item<float> CameraVerticalOffset { "Camera Adjustments",     "VerticalPositionOffset", 0.0f, -10.0f, 10.0f };
    inline Item<bool>  CameraHotkeys       { "Camera Adjustments",       "EnableHotkeys", true };
    inline Item<float> CameraFOVStep       { "Camera Adjustments",       "FOVStep", 1.0f, 0.1f, 10.0f };
    inline Item<float> CameraDistanceStep  { "Camera Adjustments",       "CameraDistanceStep", 10.0f, 1.0f, 100.0f };
    inline Item<float> CameraPositionStep  { "Camera Adjustments",       "PositionStep", 0.01f, 0.001f, 1.0f };

    inline Item<bool>  AdjustCombatCamera { "Combat Camera Adjustments", "Enabled", true };
    inline Item<bool>  CombatUseGameplayValues { "Combat Camera Adjustments", "UseGameplayValues", true };
    inline Item<float> CombatFOVOffset { "Combat Camera Adjustments", "FOVOffset", 0.0f, -60.0f, 60.0f };
    inline Item<float> CombatDistanceOffset { "Combat Camera Adjustments", "CameraDistanceOffset", 0.0f, -500.0f, 2000.0f };
    inline Item<float> CombatHorizontalOffset { "Combat Camera Adjustments", "HorizontalPositionOffset", 0.0f, -10.0f, 10.0f };
    inline Item<float> CombatVerticalOffset { "Combat Camera Adjustments", "VerticalPositionOffset", 0.0f, -10.0f, 10.0f };
    inline Item<float> CombatTransitionTime { "Combat Camera Adjustments", "TransitionTime", 0.75f, 0.0f, 5.0f };

    inline Item<bool>  AdjustVehicleCamera { "Vehicle Camera Adjustments", "Enabled", true };
    inline Item<bool>  VehicleUseGameplayValues { "Vehicle Camera Adjustments", "UseGameplayValues", true };
    inline Item<float> VehicleFOVOffset { "Vehicle Camera Adjustments", "FOVOffset", 0.0f, -60.0f, 60.0f };
    inline Item<float> VehicleDistanceOffset { "Vehicle Camera Adjustments", "CameraDistanceOffset", 0.0f, -500.0f, 2000.0f };
    inline Item<float> VehicleHorizontalOffset { "Vehicle Camera Adjustments", "HorizontalPositionOffset", 0.0f, -10.0f, 10.0f };
    inline Item<float> VehicleVerticalOffset { "Vehicle Camera Adjustments", "VerticalPositionOffset", 0.0f, -10.0f, 10.0f };

    inline Item<bool>  AdjustObstructedCamera { "Obstructed Camera Adjustments", "Enabled", true };
    inline Item<bool>  ObstructedUseGameplayValues { "Obstructed Camera Adjustments", "UseGameplayValues", true };
    inline Item<float> ObstructedFOVOffset { "Obstructed Camera Adjustments", "FOVOffset", 0.0f, -60.0f, 60.0f };
    inline Item<float> ObstructedDistanceOffset { "Obstructed Camera Adjustments", "CameraDistanceOffset", 0.0f, -500.0f, 2000.0f };
    inline Item<float> ObstructedHorizontalOffset { "Obstructed Camera Adjustments", "HorizontalPositionOffset", 0.0f, -10.0f, 10.0f };
    inline Item<float> ObstructedVerticalOffset { "Obstructed Camera Adjustments", "VerticalPositionOffset", 0.0f, -10.0f, 10.0f };
    inline Item<float> ObstructedTransitionTime { "Obstructed Camera Adjustments", "TransitionTime", 0.5f, 0.0f, 5.0f };

    inline Item<bool>  AdjustKuAttackCamera { "Ku Attack Camera Adjustments", "Enabled", true };
    inline Item<bool>  KuAttackUseGameplayValues { "Ku Attack Camera Adjustments", "UseGameplayValues", true };
    inline Item<float> KuAttackFOVOffset { "Ku Attack Camera Adjustments", "FOVOffset", 0.0f, -60.0f, 60.0f };
    inline Item<float> KuAttackDistanceOffset { "Ku Attack Camera Adjustments", "CameraDistanceOffset", 0.0f, -500.0f, 2000.0f };
    inline Item<float> KuAttackHorizontalOffset { "Ku Attack Camera Adjustments", "HorizontalPositionOffset", 0.0f, -10.0f, 10.0f };
    inline Item<float> KuAttackVerticalOffset { "Ku Attack Camera Adjustments", "VerticalPositionOffset", 0.0f, -10.0f, 10.0f };
    inline Item<bool>  DisableKuAttackRadialBlur { "Ku Attack Camera Adjustments", "DisableRadialBlur", true };

    // Read-only diagnostics for the DLSS-G investigation; everything defaults to off.
    inline Item<bool> DiagEnabled             { "Diagnostics", "Enabled", false };
    inline Item<bool> DiagDumpModules         { "Diagnostics", "DumpModules", false };
    inline Item<bool> DiagDumpPESections      { "Diagnostics", "DumpPESections", false };
    inline Item<bool> DiagScanCameraSignature { "Diagnostics", "ScanCameraSignature", false };
    inline Item<bool> DiagProbeCVars          { "Diagnostics", "ProbeCVars", false };
    // Static image analysis: resolves code addresses to functions via the exception
    // directory and ranks the functions that contain the inlined view-object accesses.
    inline Item<bool> DiagScanViewFunctions   { "Diagnostics", "ScanViewFunctions", false };
    inline Item<int>  DiagModuleWatchSeconds  { "Diagnostics", "ModuleWatchSeconds", 300, 0, 7200 };
    // The only diagnostic that installs a hook. It reads the camera object and
    // never writes to it, but it still touches game code, so it stays off.
    inline Item<bool> DiagValidateCameraObject { "Diagnostics", "ValidateCameraObject", false };
    inline Item<int>  DiagCameraDumpFrames     { "Diagnostics", "CameraDumpFrames", 5, 1, 20 };
    // Same read-only validation, but on hand-picked code addresses instead of a
    // signature, so candidate sites can be re-targeted by editing the INI only.
    inline Item<bool>        DiagValidateViewSites { "Diagnostics", "ValidateViewSites", false };
    // The second entry is deliberately the uncorrected address from the P1d run: it is one
    // byte inside a movsd, so it exercises the prefix correction and shows it in the log.
    inline Item<std::string> DiagViewSites         { "Diagnostics", "ViewSites",
        "0x2698223:rdi,0x26980b0:rdi" };
    // First component of the frame generation port rather than a pure diagnostic: resolves
    // the camera site by signature and keeps a validated view snapshot up to date.
    inline Item<bool> DiagCollectViewState    { "Diagnostics", "CollectViewState", false };
    // Loads the Streamline runtime shipped next to the ASI and reports what it exposes.
    // It only loads and queries: no slInit, no frame generation, no swapchain interposition.
    inline Item<bool> DiagStreamlineProbe     { "Diagnostics", "StreamlineProbe", false };
    // P3a mode 1: watches how the game reaches DXGI/D3D12 (import table + loader detours).
    // Passes every call through unchanged and only logs.
    inline Item<bool> DiagObserveGraphicsInit  { "Diagnostics", "ObserveGraphicsInit", false };
    // P3a mode 2: hands the DXGI/D3D12 entry points to sl.interposer.dll. Needs mode 1 and a
    // successful Streamline init; this is the first switch that changes what the game gets.
    inline Item<bool> DiagRedirectGraphicsInit { "Diagnostics", "RedirectGraphicsInit", false };

    // Frame generation. Its own section, because this is a feature and no longer a
    // diagnostic. true brings up the whole runtime on its own - graphics redirection,
    // NGX detour, Streamline, view state collector - independent of the [Diagnostics]
    // switches (which remain as dev overrides for running single pieces in isolation).
    inline Item<bool> DlssgEnable { "DLSSG", "Enable", false };
    // WHEN slDLSSGSetOptions(eOn) is called for the first time.
    //   true  - immediately after slSetD3DDevice succeeded, i.e. BEFORE the game creates its
    //           swapchain. Streamline allocates the frame-generation buffers while it builds
    //           the proxy swapchain, and it only keeps them if DLSS-G is on at that moment.
    //   false - only from the first NGX EvaluateFeature, i.e. once the user has switched DLSS
    //           on in the menu. That is the old behaviour, kept so the two can be compared.
    // The later, fully specified call happens in both cases.
    // Default flipped to false after the reference run (docs, Addendum 15): OptiScaler sends
    // its first slDLSSGSetOptions 23 seconds AFTER the swapchain is built and Streamline
    // expands the chain anyway, while our early eOn sits immediately before creation and the
    // chain comes out with two buffers. The premise the early call was built on is wrong.
    inline Item<bool> DlssgEarlyEnable { "DLSSG", "EarlyEnable", false };
    // Who owns the frame index behind slGetNewFrameToken.
    //   "sl"  - frameIndex = nullptr, Streamline counts frames itself. Constants and buffer
    //           tags then land on the same frame the DLSS-G present path reads them back on.
    //   "own" - our own monotonic counter (the pre-fix behaviour), kept for A/B comparison.
    inline Item<std::string> DlssgFrameTokenMode { "DLSSG", "FrameTokenMode", "sl" };
    // Reflex is a hard requirement of DLSS-G. This switch exists to isolate it: with it off
    // no slReflexSetOptions / slReflexSleep / slPCLSetMarker call is ever made.
    inline Item<bool> DlssgEnableReflex { "DLSSG", "EnableReflex", true };
    // How long the two-second slDLSSGGetState line keeps being written. After that the state
    // is still polled, but a line is only written when something actually changes.
    inline Item<int> DlssgStatePollSeconds { "DLSSG", "StatePollSeconds", 600, 0, 7200 };
    // Streamline registers four REQUIRED buffer tags for DLSS-G: Depth, MotionVectors,
    // HUDLessColor and UIColorAndAlpha. Only the first two were ever supplied, which is why
    // DLSS-G accepted mode = eOn but never presented a generated frame. This tags the NGX
    // "Output" resource - the upscaled image before the UI is composed onto it - as
    // HUDLessColor, and submits the two buffers we do not have with a null resource.
    inline Item<bool> DlssgTagHudLess { "DLSSG", "TagHudLess", true };
    // Where that tag is set: true = after the original EvaluateFeature (the resource then
    // really holds this frame's image), false = bundled into the pre-evaluate call.
    inline Item<bool> DlssgHudLessAfterEvaluate { "DLSSG", "HudLessAfterEvaluate", true };
    // WHERE the frame token, the tags, the constants and slDLSSGSetOptions are submitted:
    // true = from the Present detour immediately before the frame is presented (the order
    // OptiScaler's working DLSS-G backend uses), false = the old order from the NGX evaluate,
    // a render pass earlier. Kept as a switch so the two can be compared.
    inline Item<bool> DlssgSubmitFromPresent { "DLSSG", "SubmitFromPresent", true };
    // How the game's DXGI factory becomes a Streamline proxy. "upgrade" lets the game create
    // the real one and upgrades it with slUpgradeInterface (the route the reference run
    // takes, on which Streamline expands the swapchain for frame generation); "interpose"
    // hands the game sl.interposer.dll's factory directly (the old route, on which it does
    // not). Anything else falls back to "upgrade" with a log line.
    inline Item<std::string> DlssgFactoryMode { "DLSSG", "FactoryMode", "upgrade" };
    // P5. The minimum BufferCount forced onto every swapchain the redirected factory creates.
    // DLSS-G needs three back buffers to place a generated frame between two rendered ones;
    // the run that stopped the port reported a swapchain with two. 0 turns the correction off
    // while leaving the logging and the GetCurrentBackBufferIndex call in place, so the two
    // suspects from Addendum 6 can be tested apart from each other.
    inline Item<int> DlssgForceBackBufferCount { "DLSSG", "ForceBackBufferCount", 3, 0, 16 };
    // Whether Present calls IDXGISwapChain3::GetCurrentBackBufferIndex on the game's behalf.
    // sl_dlss_g.h reports eFailGetCurrentBackBufferIndexNotCalled when a D3D integration never
    // does; Unreal never does, and until the swapchain was hooked we could not do it for it.
    inline Item<bool> DlssgCallBackBufferIndex { "DLSSG", "CallBackBufferIndex", true };
    // Addendum 20 (disassembly of sl.dlss_g.dll): presentCommon zero-initialises its
    // per-present options struct to mode = eOff and fills it via a frame-keyed lookup. A
    // miss means "no interpolation this present" - silently, with DLSSGStatus 0. Both
    // working references (OptiScaler FGOutput=DLSSGWithNvngx, the NativeDLSSG Steam proxy)
    // send slDLSSGSetOptions every frame; sending it only on change covers ONE frame.
    inline Item<bool> DlssgOptionsEveryFrame { "DLSSG", "OptionsEveryFrame", true };
    // ePresentStart before / ePresentEnd after the forwarded Present plus slReflexSleep
    // after Present, all with the frame's token. The DLSS-G guide calls the present markers
    // required, sl.dlss_g reads sl.param.latency.markerPresentFrame, and both working
    // references send them.
    inline Item<bool> DlssgPresentMarkers { "DLSSG", "PresentMarkers", true };
    // DLSSGFlags::eRequestVRAMEstimate on slDLSSGSetOptions. Only feeds the VRAM display
    // value; neither working reference sets any flag. Kept as a switch for the overlay.
    inline Item<bool> DlssgRequestVramEstimate { "DLSSG", "RequestVramEstimate", false };
    // Generated frames between two rendered ones: 1 = 2x ... 5 = 6x. Clamped at runtime
    // against the numFramesToGenerateMax the driver reports (this machine answers 1).
    inline Item<int> DlssgFramesToGenerate { "DLSSG", "FramesToGenerate", 1, 1, 5 };
    // eLowLatencyWithBoost instead of eLowLatency: the driver holds GPU clocks up when the
    // GPU is not the bottleneck - slightly less latency for more power and heat.
    inline Item<bool> DlssgReflexBoost { "DLSSG", "ReflexBoost", false };
    // The frame cap as an FPS value, 0 = off. It ALWAYS means the rate the user SEES
    // (presented): with 2x frame generation a cap of 240 renders 120 and presents 240.
    // Enforced by our own present pacer while frame generation multiplies the presents
    // (OwnFgLimiter below) and by ReflexOptions::frameLimitUs otherwise.
    inline Item<int> DlssgReflexFpsLimit { "DLSSG", "ReflexFpsLimit", 0, 0, 500 };
    // DLSSGFlags::eEnableFullscreenMenuDetection: DLSS-G pauses interpolation while it
    // detects a full-screen menu, where artefacts are most visible.
    inline Item<bool> DlssgFullscreenMenuDetection { "DLSSG", "FullscreenMenuDetection", false };
    // DLSSGFlags::eShowOnlyInterpolatedFrame - the debug view. Every presented frame is a
    // generated one, so interpolation artefacts stand still instead of flashing by.
    inline Item<bool> DlssgShowOnlyInterpolatedFrame { "DLSSG", "ShowOnlyInterpolatedFrame", false };
    // DLSSGFlags::eRetainResourcesWhenOff on the eOff sent when the overlay toggles frame
    // generation off during play: Streamline keeps its working set, so eOn again is cheap.
    inline Item<bool> DlssgRetainResourcesWhenOff { "DLSSG", "RetainResourcesWhenOff", false };
    // Forces Constants::reset to eFalse even when the game's NGX reset flag fires (scene
    // cuts). A/B switch: DLSS-G restarts interpolation on every reset, and a game that
    // raises the flag too eagerly turns that into stutter around camera cuts.
    inline Item<bool> DlssgSkipReset { "DLSSG", "SkipReset", false };
    // DLSSGOptions::enableUserInterfaceRecomposition (struct version 4). Experimental: we
    // tag UIColorAndAlpha with a null resource - this asks DLSS-G to reconstruct the UI
    // region itself instead of interpolating straight through it (HUD ghosting).
    // OptiScaler never uses this field; it recomposes the UI with an own shader instead.
    inline Item<bool> DlssgUiRecomposition { "DLSSG", "UIRecomposition", false };
    // The escape hatch for a build whose camera routine both signatures miss (a Steam
    // build, a fresh patch): "<hex-rva>:<register>" - e.g. "0x2698223:rdi" - hooks that
    // site directly instead of scanning. The values come out of a diagnostic run's
    // [BoR][ViewState] log lines on the deviating build; empty (default) = scan.
    inline Item<std::string> DlssgCameraSiteOverride { "DLSSG", "CameraSiteOverride", "" };
    // Constants::motionVectorsDilated. "auto" (default) derives the flag per frame from
    // the MV resolution (MVs larger than the render rect = dilated); "on"/"off" force it.
    // A/B switch against disocclusion ghosting at distant geometry during camera pans.
    inline Item<std::string> DlssgMotionVectorsDilated { "DLSSG", "MotionVectorsDilated", "auto" };
    // Constants::motionVectorsJittered - whether the MVs are declared to carry the TAA
    // jitter. The game's DLSS-SR motion vectors are expected unjittered; A/B switch.
    inline Item<bool> DlssgMotionVectorsJittered { "DLSSG", "MotionVectorsJittered", false };
    // What the Present detour does to the sync interval: -1 = game decides, 1 = force
    // vsync ON (the tearing fix for FG: the presented rate easily exceeds the refresh
    // rate), 0 = force vsync OFF (uncapped; pairs with AllowTearing below).
    inline Item<int> DlssgForceVsync { "DLSSG", "ForceVsync", -1, -1, 1 };
    // Adds DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING when the swapchain is created (if the OS
    // reports support) and DXGI_PRESENT_ALLOW_TEARING on presents while ForceVsync = 0.
    // Off by default: the flag changes presentation behaviour at creation time.
    inline Item<bool> DlssgAllowTearing { "DLSSG", "AllowTearing", false };
    // slInit hygiene (Addendum 20). With the header-default eLoadDownloadedPlugins,
    // Streamline loaded the OTA 2.11 plugin set first and that older sl.common answered the
    // NGX capability queries for DLSS-G ("Multi-frame not supported ... NGX feature
    // supports 1") before being replaced by the local 2.12 build. The working reference
    // strips both OTA flags and gets "supports 5" from the same driver and snippet.
    inline Item<bool> DlssgSlNoOta { "DLSSG", "SlNoOta", true };
    // Adds PreferenceFlags::eUseManualHooking. Both working references declare it, and it
    // matches what this port actually does (real factory + slUpgradeInterface).
    inline Item<bool> DlssgSlManualHooking { "DLSSG", "SlManualHookingFlag", true };
    // Whether kFeatureDLSS is in featuresToLoad. The game's upscaler runs through its own
    // NGX, not through SL; neither reference loads sl.dlss, and in our process the OTA-2.11
    // sl.dlss was the one plugin never replaced by a 2.12 version.
    inline Item<bool> DlssgSlLoadDlssFeature { "DLSSG", "SlLoadDlssFeature", false };
    // sl::Preferences::logLevel - "off" | "info" | "verbose". Verbose is what every session so
    // far ran with and stays the default; it is also the only level at which Streamline writes
    // the cloneFakeBuffers / fake-swapchain-buffer lines the FG swapchain verdict is read from.
    // "off" is a performance A/B: SL's log callback formats and hands over strings from inside
    // the present path. Takes effect on the next game start (slInit runs once).
    inline Item<std::string> DlssgSlLogLevel { "DLSSG", "SlLogLevel", "verbose" };
    // sl::Preferences::applicationId, decimal or 0x-hex; "0" (default) keeps the engine
    // identity (eUnreal + our projectId). A non-zero id REPLACES that identity, because
    // sl_core_types.h presents the two as alternatives and because replicating OptiScaler's
    // proxy exactly is the point: it sends 0x0F71CA1E and no engine identity, and on this GPU
    // it was answered with MultiFrameCountMax = 5 and a six-buffer FG chain where we get 1 and
    // two buffers (Addendum 21). Takes effect on the next game start.
    inline Item<std::string> DlssgSlApplicationId { "DLSSG", "SlApplicationId", "0" };
    // slSetFeatureLoaded(kFeatureDLSS_G, true) immediately before every swapchain creation is
    // forwarded, the way OptiScaler's DLSS-G backend does it. Off by default: an extra
    // Streamline call in the creation path, and sl_core_api.h requires that no other DXGI/D3D
    // call runs in parallel with it.
    inline Item<bool> DlssgSlSetFeatureLoaded { "DLSSG", "SlSetFeatureLoaded", false };
    // Whether the two buffers we do not have (kBufferTypeBackbuffer, kBufferTypeUIColorAndAlpha)
    // are tagged with a null resource - the explicit "not provided" for two tags Streamline
    // registers as REQUIRED. true is the behaviour every session so far ran with; false drops
    // them from the tag list entirely.
    inline Item<bool> DlssgNullTags { "DLSSG", "NullTags", true };
    // The eRenderSubmitStart/End PCL pair around our own submission. That pair describes a
    // RENDER submission, and what it brackets on this port is the present-path payload - so it
    // is an A/B candidate. slReflexSleep and the present markers are unaffected.
    inline Item<bool> DlssgRenderSubmitMarkers { "DLSSG", "RenderSubmitMarkers", true };
    // Who enforces ReflexFpsLimit while frame generation multiplies the presents. true
    // (default): our own pacer waits out (interval x presents per rendered frame) at the start
    // of every client present and sl.reflex gets frameLimitUs = 0. false: the pre-Addendum-23
    // behaviour (divided interval to sl.reflex, sleep moved to the frame start) as an A/B door -
    // Addendum 23 measured that limiter blocking 13-16.6 ms per frame under FG no matter which
    // cap it was given. Without frame generation this switch changes nothing.
    inline Item<bool> DlssgOwnFgLimiter { "DLSSG", "OwnFgLimiter", true };

    // The generic engine console-variable injector: a comma separated list of "name=value"
    // pairs written to the engine console once a world exists, e.g.
    // "r.RHICmdWidth=8,r.ParallelTranslucency=1". Values are passed through VERBATIM - the
    // mod never interprets them - and an entry removed from the list is restored to the
    // value the game had before the first write. Empty (the default) makes the whole
    // feature inert: not one console command is issued.
    //
    // What this build actually registers, and with which defaults, is in the log: the
    // read-only survey block ("Engine CVars:") is written once per session regardless of
    // this key. Nothing here is validated against a whitelist, so a wrong value is the
    // engine's problem - see the warning in the INI.
    inline Item<std::string> EngineCVars { "Engine", "CVars", "" };

    inline Item<bool>  AdjustFinisherCamera { "Finisher Camera Adjustments", "Enabled", true };
    inline Item<bool>  FinisherUseGameplayValues { "Finisher Camera Adjustments", "UseGameplayValues", true };
    inline Item<float> FinisherFOVOffset { "Finisher Camera Adjustments", "FOVOffset", 0.0f, -60.0f, 60.0f };
    inline Item<float> FinisherDistanceOffset { "Finisher Camera Adjustments", "CameraDistanceOffset", 0.0f, -500.0f, 2000.0f };
    inline Item<float> FinisherHorizontalOffset { "Finisher Camera Adjustments", "HorizontalPositionOffset", 0.0f, -10.0f, 10.0f };
    inline Item<float> FinisherVerticalOffset { "Finisher Camera Adjustments", "VerticalPositionOffset", 0.0f, -10.0f, 10.0f };
    inline Item<bool>  DisableFinisherConcentrationBlur { "Finisher Camera Adjustments", "DisableConcentrationBlur", true };

    void Init();
    [[nodiscard]] bool Reload();

    // Pushes the camera module's live values into the matching items. Separate from the
    // save so the caller can collect every module's runtime state first and write the file
    // exactly once.
    void ApplyCameraState(const CameraSaveState& state);

    // Writes EVERY registered item back into the INI: an overlay knob that does not end up
    // in an item is a knob that does not survive a restart. Keys or sections a deployed INI
    // is missing are appended instead of aborting the save, and the file is rewritten in
    // place so a hard-linked INI keeps its identity. Game thread only (file I/O).
    [[nodiscard]] bool SaveAllSettings();
}
