#include "stdafx.h"
#include "upscaler.h"
#include "config.h"
#include "memory.h"

#include "SDK/BeastOfReincarnation_classes.hpp"
#include "SDK/Engine_classes.hpp"

namespace Upscaler
{
    namespace
    {
        using MethodType = SDK::EAibouSettingWidgetUpscalingType;
        using QualityType = SDK::EAibouSettingWidgetPerformanceType;

        // Everything here runs from the shared ProcessEvent hook, never from
        // the per-frame mid-hook: that one sits inside the engine's view
        // calculation, which is no place to drive a settings change from.
        constexpr ULONGLONG LookupIntervalMs = 2000;

        std::string ConfiguredMethod;
        std::string ConfiguredQuality;
        bool MethodValid = false;
        bool QualityValid = false;
        // "Auto": restore whatever the player last saved.
        bool UseSavedMethod = false;
        MethodType TargetMethod = MethodType::None;
        QualityType TargetQuality = QualityType::Auto;

        // The subsystems never show up as the context of a dispatched event,
        // so they have to be looked up. That happens from the ProcessEvent
        // hook - an ordinary game-thread dispatch - and never from the
        // per-frame mid-hook inside the engine's view calculation.
        const SDK::UObject* Subsystem = nullptr;
        const SDK::UObject* SaveSubsystem = nullptr;
        ULONGLONG ArmedAt = 0;
        ULONGLONG LastLookup = 0;
        bool BootApplySeen = false;
        bool InApply = false;

        int AppliedCount = 0;

        SDK::FName SettingsClassName{};
        SDK::FName SaveClassName{};
        SDK::FName BootApplyName{};
        bool NamesResolved = false;

        std::string Lower(const std::string& raw)
        {
            std::string value = raw;
            std::transform(value.begin(), value.end(), value.begin(), ::tolower);
            return value;
        }

        bool ParseMethod(const std::string& raw, MethodType& out)
        {
            const std::string value = Lower(raw);
            UseSavedMethod = false;
            if (value.empty() || value == "off")
                return false; // the override itself is disabled

            if (value == "auto" || value == "saved")       { UseSavedMethod = true; return true; }
            if (value == "none" || value == "noupscaling") { out = MethodType::None; return true; }
            if (value == "taau")                           { out = MethodType::TAAU; return true; }
            if (value == "tsr")                            { out = MethodType::TSR; return true; }
            if (value == "fsr1" || value == "ffsr1")       { out = MethodType::AMD_FFSR1; return true; }
            if (value == "fsr3" || value == "ffsr3")       { out = MethodType::AMD_FFSR3; return true; }
            if (value == "dlss")                           { out = MethodType::NVIDIA_DLSS_SuperResolution3; return true; }
            if (value == "nis")                            { out = MethodType::NVIDIA_ImageScaling; return true; }
            if (value == "xess")                           { out = MethodType::Intel_XeSS; return true; }

            LOG_WARN("Upscaler: \"{}\" is not a known method; the override stays off.", raw);
            return false;
        }

        bool ParseQuality(const std::string& raw, QualityType& out)
        {
            const std::string value = Lower(raw);
            if (value.empty() || value == "keep")
                return false; // leave the quality alone

            if (value == "off")              { out = QualityType::Off; return true; }
            if (value == "ultraperformance") { out = QualityType::UltraPerformance; return true; }
            if (value == "performance")      { out = QualityType::Performance; return true; }
            if (value == "balance")          { out = QualityType::Balance; return true; }
            if (value == "quality")          { out = QualityType::Quality; return true; }
            if (value == "ultraquality")     { out = QualityType::UltraQuality; return true; }
            if (value == "auto")             { out = QualityType::Auto; return true; }

            LOG_WARN("Upscaler: \"{}\" is not a known quality; the game's own value is kept.", raw);
            return false;
        }

        // Each StaticClass() walks the object array once and caches, so this
        // costs one pass per class on the first successful attempt.
        bool ResolveSubsystems()
        {
            if (Subsystem && (SaveSubsystem || !UseSavedMethod))
                return true;

            auto* world = SDK::UWorld::GetWorld();
            if (!world) {
                LOG_WARN("Upscaler: No world yet; retrying.");
                return false;
            }

            if (!Subsystem) {
                auto* settingsClass = SDK::UAibouGameSettingsSubsystem::StaticClass();
                auto* found = settingsClass
                    ? SDK::USubsystemBlueprintLibrary::GetGameInstanceSubsystem(world, settingsClass)
                    : nullptr;
                if (!found || !found->IsA(settingsClass)) {
                    LOG_WARN("Upscaler: The game settings subsystem is not available yet; retrying.");
                    return false;
                }
                Subsystem = found;
                LOG_INFO("Upscaler: Found the game settings subsystem.");
            }

            if (UseSavedMethod && !SaveSubsystem) {
                auto* saveClass = SDK::UAibouSaveDataSubsystem::StaticClass();
                auto* found = saveClass
                    ? SDK::USubsystemBlueprintLibrary::GetGameInstanceSubsystem(world, saveClass)
                    : nullptr;
                if (!found || !found->IsA(saveClass)) {
                    LOG_WARN("Upscaler: The save data subsystem is not available yet; retrying.");
                    return false;
                }
                SaveSubsystem = found;
                LOG_INFO("Upscaler: Found the save data subsystem.");
            }

            return true;
        }

        // Each method has its own quality setter next to the generic one, and
        // that is the one that actually switches the upscaler on. Setting only
        // the method left the game on its previous choice.
        const char* QualitySetterFor(MethodType method)
        {
            switch (method) {
            case MethodType::None:                         return "SetDisableUpscaling";
            case MethodType::TAAU:                         return "SetTAAUQuality";
            case MethodType::TSR:                          return "SetTSRQuality";
            case MethodType::AMD_FFSR1:                    return "SetFFSR1Quality";
            case MethodType::AMD_FFSR3:                    return "SetFFSR3Quality";
            case MethodType::NVIDIA_DLSS_SuperResolution3: return "SetDLSSQuality";
            case MethodType::NVIDIA_ImageScaling:          return "SetNISQuality";
            case MethodType::Intel_XeSS:                   return "SetXeSSQuality";
            default:                                       return nullptr;
            }
        }

        bool CallFunction(const SDK::UObject* object, const char* className, const char* name, void* params)
        {
            auto* target = const_cast<SDK::UObject*>(object);
            if (!target || !target->Class)
                return false;

            SDK::UFunction* function = target->Class->GetFunction(className, name);
            if (!function) {
                LOG_ERROR("Upscaler: {} not found on {}.", name, className);
                return false;
            }

            const auto flags = function->FunctionFlags;
            function->FunctionFlags |= 0x400;
            target->ProcessEvent(function, params);
            function->FunctionFlags = flags;
            return true;
        }

        // Reads the upscaler the player last confirmed. The returned config
        // carries one FString (the monitor id) that nothing here frees; this
        // runs at most twice per session, so the copy is left to leak rather
        // than reaching into the engine's string allocator.
        bool ReadSavedUpscaler(MethodType& method, QualityType& quality)
        {
            if (!SaveSubsystem) {
                LOG_WARN("Upscaler: The save data subsystem has not been seen yet; keeping the game's own choice.");
                return false;
            }

            struct Params { SDK::FAibouSaveData_LocalConfig ReturnValue{}; };
            Params params{};
            if (!CallFunction(SaveSubsystem, "AibouSaveDataSubsystem", "GetSaveData_LocalConfig", &params))
                return false;

            const auto& graphics = params.ReturnValue.SettingData.GraphicsSetting;
            method = graphics.UpscalingType;
            quality = graphics.UpscalingQualityType;
            if (static_cast<int>(method) >= static_cast<int>(MethodType::EAibouSettingWidgetUpscalingType_MAX)) {
                LOG_WARN("Upscaler: The saved method ({}) is out of range; keeping the game's own choice.", static_cast<int>(method));
                return false;
            }

            LOG_INFO(
                "Upscaler: The save holds method {}, quality {}.",
                static_cast<int>(method),
                static_cast<int>(quality)
            );
            return true;
        }

        // Drives the game's own settings path, exactly like picking the entry
        // in the graphics menu does, so the cached save data follows along.
        void Apply()
        {
            struct MethodParams { MethodType Mode; };
            struct QualityParams { QualityType PerformanceType; };

            MethodType method = TargetMethod;
            QualityType quality = TargetQuality;
            bool applyQuality = QualityValid;

            // Counted before the first call: a hang inside the engine must not
            // leave the next event trying the very same thing again.
            ++AppliedCount;

            if (UseSavedMethod) {
                QualityType savedQuality = QualityType::Auto;
                if (!ReadSavedUpscaler(method, savedQuality))
                    return;
                if (!applyQuality) {
                    quality = savedQuality;
                    applyQuality = true;
                }
            }

            // Without a quality of its own there is still one to hand to the
            // method's setter; Auto is what the menu offers for that.
            if (!applyQuality)
                quality = QualityType::Auto;

            const char* qualitySetter = QualitySetterFor(method);
            LOG_INFO(
                "Upscaler: Applying method {} via {}, quality {} [{}/{}].",
                static_cast<int>(method),
                qualitySetter ? qualitySetter : "no quality setter",
                static_cast<int>(quality),
                AppliedCount,
                Config::UpscalerApplyPasses.Get()
            );

            MethodParams methodParams{method};
            if (!CallFunction(Subsystem, "AibouGameSettingsSubsystem", "SetUpscalingMethod", &methodParams))
                return;

            QualityParams qualityParams{quality};
            if (qualitySetter)
                CallFunction(Subsystem, "AibouGameSettingsSubsystem", qualitySetter, &qualityParams);

            CallFunction(Subsystem, "AibouGameSettingsSubsystem", "SetUpscalingQuality", &qualityParams);
            CallFunction(Subsystem, "AibouGameSettingsSubsystem", "ApplyGraphicsSettings", nullptr);
            LOG_INFO("Upscaler: Applied.");
        }
    }

    void InstallStartupFix()
    {
        // The actual cause of the upscaler falling back to FSR 1: on start-up
        // the game asks UDLSSLibrary::IsDLSSSupported() whether it may use
        // DLSS, and that check runs before the DLSS plugin has finished
        // initialising, so it answers no. The game then picks FSR 1 and saves
        // that as the player's choice. Spoofing this one call site is enough.
        // Taken from the upstream fix by Lyall.
        MAKE_MIDHOOK(StartupDLSSBug_sh, "Upscaler: DLSS Startup Bug",
            "45 33 ?? 84 ?? 0F 85 ?? ?? ?? ?? 48 8B ?? E8 ?? ?? ?? ?? 48 8B ?? E8 ?? ?? ?? ??", 0,
            [](SafetyHookContext& ctx) {
                if (!Config::FixDLSSStartup) return;

                ctx.rax = 1;
            });
    }

    bool WantsProcessEventHook()
    {
        return MethodValid && AppliedCount < Config::UpscalerApplyPasses.Get();
    }

    void OnProcessEvent(const SDK::UObject* context, SDK::UFunction* function)
    {
        if (!MethodValid || AppliedCount >= Config::UpscalerApplyPasses.Get() || !context || !function || !NamesResolved)
            return;
        if (InApply)
            return; // the override's own calls come back through this hook

        // Free of charge if the game ever does dispatch an event on them.
        if (const SDK::UClass* objectClass = context->Class) {
            if (!Subsystem && objectClass->Name == SettingsClassName)
                Subsystem = context;
            else if (!SaveSubsystem && objectClass->Name == SaveClassName)
                SaveSubsystem = context;
        }

        if (!BootApplySeen && function->Name == BootApplyName) {
            BootApplySeen = true;
            ArmedAt = GetTickCount64();
            LOG_INFO("Upscaler: The game applied its boot settings; the delay restarts from here.");
        }

        // Deliberately never applied from inside the boot call: waiting puts
        // the change on a later, ordinary event, clear of the engine's own
        // start-up work.
        const ULONGLONG now = GetTickCount64();
        const ULONGLONG delayMs = static_cast<ULONGLONG>(Config::UpscalerApplyDelay.Get()) * 1000;
        if (now - ArmedAt < delayMs)
            return;

        // Both the lookup and the apply run here, in an ordinary dispatch on
        // the game thread. The throttle keeps a failing lookup - which walks
        // the object array once per class - from repeating per event.
        if (LastLookup != 0 && now - LastLookup < LookupIntervalMs)
            return;
        LastLookup = now;

        InApply = true;
        if (ResolveSubsystems())
            Apply();
        InApply = false;

        ArmedAt = GetTickCount64();
    }

    void Tick()
    {
        // Config and name lookups only: no engine call belongs on the
        // per-frame mid-hook path, which sits inside the view calculation.
        const std::string& method = Config::UpscalerMethod.Get();
        const std::string& quality = Config::UpscalerQuality.Get();

        if (method != ConfiguredMethod || quality != ConfiguredQuality) {
            ConfiguredMethod = method;
            ConfiguredQuality = quality;
            MethodValid = ParseMethod(method, TargetMethod);
            QualityValid = ParseQuality(quality, TargetQuality);
            AppliedCount = 0;
            BootApplySeen = false;
            ArmedAt = GetTickCount64();
            LastLookup = 0;

            if (MethodValid)
                LOG_INFO(
                    "Upscaler: Armed to restore {} once the game is past its start-up, quality {}.",
                    UseSavedMethod ? std::string("the saved method") : std::format("method {}", method),
                    QualityValid ? quality : std::string(UseSavedMethod ? "as saved" : "game's own")
                );
        }

        // FName pool lookups; they never scan the object array and cost
        // nothing once they resolve.
        if (MethodValid && !NamesResolved) {
            SettingsClassName = SDK::BasicFilesImplUtils::StringToName(L"AibouGameSettingsSubsystem");
            SaveClassName = SDK::BasicFilesImplUtils::StringToName(L"AibouSaveDataSubsystem");
            BootApplyName = SDK::BasicFilesImplUtils::StringToName(L"ApplySettingsByBoot");
            NamesResolved = !SettingsClassName.IsNone() && !SaveClassName.IsNone() && !BootApplyName.IsNone();
            if (NamesResolved)
                LOG_INFO("Upscaler: Match names resolved.");
        }
    }
}
