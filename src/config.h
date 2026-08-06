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

    inline Item<bool>  AdjustKuAttackCamera { "Ku Attack Camera Adjustments", "Enabled", true };
    inline Item<bool>  KuAttackUseGameplayValues { "Ku Attack Camera Adjustments", "UseGameplayValues", true };
    inline Item<float> KuAttackFOVOffset { "Ku Attack Camera Adjustments", "FOVOffset", 0.0f, -60.0f, 60.0f };
    inline Item<float> KuAttackDistanceOffset { "Ku Attack Camera Adjustments", "CameraDistanceOffset", 0.0f, -500.0f, 2000.0f };
    inline Item<float> KuAttackHorizontalOffset { "Ku Attack Camera Adjustments", "HorizontalPositionOffset", 0.0f, -10.0f, 10.0f };
    inline Item<float> KuAttackVerticalOffset { "Ku Attack Camera Adjustments", "VerticalPositionOffset", 0.0f, -10.0f, 10.0f };
    inline Item<bool>  DisableKuAttackRadialBlur { "Ku Attack Camera Adjustments", "DisableRadialBlur", true };

    inline Item<bool>  AdjustFinisherCamera { "Finisher Camera Adjustments", "Enabled", true };
    inline Item<bool>  FinisherUseGameplayValues { "Finisher Camera Adjustments", "UseGameplayValues", true };
    inline Item<float> FinisherFOVOffset { "Finisher Camera Adjustments", "FOVOffset", 0.0f, -60.0f, 60.0f };
    inline Item<float> FinisherDistanceOffset { "Finisher Camera Adjustments", "CameraDistanceOffset", 0.0f, -500.0f, 2000.0f };
    inline Item<float> FinisherHorizontalOffset { "Finisher Camera Adjustments", "HorizontalPositionOffset", 0.0f, -10.0f, 10.0f };
    inline Item<float> FinisherVerticalOffset { "Finisher Camera Adjustments", "VerticalPositionOffset", 0.0f, -10.0f, 10.0f };
    inline Item<bool>  DisableFinisherConcentrationBlur { "Finisher Camera Adjustments", "DisableConcentrationBlur", true };

    void Init();
    [[nodiscard]] bool Reload();
    [[nodiscard]] bool SaveCameraSettings(
        const CameraValues& gameplay,
        bool combatUseGameplayValues,
        const CameraValues& combat,
        bool vehicleUseGameplayValues,
        const CameraValues& vehicle,
        bool kuUseGameplayValues,
        const CameraValues& ku,
        bool finisherUseGameplayValues,
        const CameraValues& finisher
    );
}
