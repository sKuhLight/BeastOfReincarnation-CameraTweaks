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

    inline Item<bool>  FixDLSSStartup           { "Upscaler", "FixDLSSStartup", true };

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
    // diagnostic. The NGX data pipeline (buffer tags + common constants) runs as soon as the
    // graphics redirection is on; this switch decides only whether slDLSSGSetOptions is ever
    // called with mode = eOn, i.e. whether frames are actually generated.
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

    inline Item<bool>  AdjustFinisherCamera { "Finisher Camera Adjustments", "Enabled", true };
    inline Item<bool>  FinisherUseGameplayValues { "Finisher Camera Adjustments", "UseGameplayValues", true };
    inline Item<float> FinisherFOVOffset { "Finisher Camera Adjustments", "FOVOffset", 0.0f, -60.0f, 60.0f };
    inline Item<float> FinisherDistanceOffset { "Finisher Camera Adjustments", "CameraDistanceOffset", 0.0f, -500.0f, 2000.0f };
    inline Item<float> FinisherHorizontalOffset { "Finisher Camera Adjustments", "HorizontalPositionOffset", 0.0f, -10.0f, 10.0f };
    inline Item<float> FinisherVerticalOffset { "Finisher Camera Adjustments", "VerticalPositionOffset", 0.0f, -10.0f, 10.0f };
    inline Item<bool>  DisableFinisherConcentrationBlur { "Finisher Camera Adjustments", "DisableConcentrationBlur", true };

    void Init();
    [[nodiscard]] bool Reload();
    [[nodiscard]] bool SaveCameraSettings(const CameraSaveState& state);
}
