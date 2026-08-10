#include "stdafx.h"
#include "camera.h"
#include "config.h"
// The runtime modules keep their live values in atomics of their own. The game thread is
// where the INI is read and written, so it is also where those two representations are
// reconciled - see SaveRuntimeSettings and LoadSettingsFromConfig.
#include "dlssg.h"
#include "dlssupgrade.h"
#include "focus.h"
#include "overlay.h"
#include "screen.h"
#include "swapchain.h"

#include <cmath>
#include <cstring>
#include <limits>

#include "SDK/BeastOfReincarnation_classes.hpp"
#include "SDK/CommonUI_classes.hpp"
// UDLSSLibrary and EUDLSSMode, for the RestoreDLSS fallback. Only the class declaration is
// used - every call below goes through ProcessEvent with a hand-resolved UFunction, so no
// generated DLSSBlueprint translation unit has to be linked in.
#include "SDK/DLSSBlueprint_classes.hpp"
#include "SDK/FXC_ACT_Bloom_RingRadialBlur_01_classes.hpp"
#include "SDK/FXC_ACT_PLY001_InConcentration_01_classes.hpp"
#include "SDK/UMG_classes.hpp"
#include "SDK/WBP_BossHealthGauge_classes.hpp"

namespace Camera
{
    namespace
    {
        constexpr float MinFOV = 30.0f;
        constexpr float MaxFOV = 170.0f;
        constexpr float MinCameraDistance = 50.0f;
        constexpr float MaxCameraDistance = 5000.0f;
        constexpr float MinPositionOffset = -10.0f;
        constexpr float MaxPositionOffset = 10.0f;
        constexpr float FreezeTimeDilation = 0.0001f;
        constexpr int FreezeSlomoPriority = (std::numeric_limits<int>::max)();
        constexpr ULONGLONG CameraSearchIntervalMs = 1000;
        constexpr ULONGLONG EffectSearchIntervalMs = 1000;
        constexpr ULONGLONG CombatLingerMs = 1500;
        constexpr ULONGLONG ObstructedLingerMs = 500;
        // GetTickCount64 advances in ~15.6 ms steps; an 8 ms threshold accepts
        // every step and still caps polling at the timer resolution.
        constexpr ULONGLONG InputPollIntervalMs = 8;

        struct Settings
        {
            float FOVOffset = 0.0f;
            float DistanceOffset = 0.0f;
            float HorizontalOffset = 0.0f;
            float VerticalOffset = 0.0f;
        };

        Settings RuntimeSettings{};
        Settings InitialSettings{};
        Settings CombatSettings{};
        Settings InitialCombatSettings{};
        Settings VehicleSettings{};
        Settings InitialVehicleSettings{};
        Settings ObstructedSettings{};
        Settings InitialObstructedSettings{};
        Settings KuAttackSettings{};
        Settings InitialKuAttackSettings{};
        Settings FinisherSettings{};
        Settings InitialFinisherSettings{};
        bool CombatUseGameplayValues = true;
        bool InitialCombatUseGameplayValues = true;
        bool VehicleUseGameplayValues = true;
        bool InitialVehicleUseGameplayValues = true;
        bool ObstructedUseGameplayValues = true;
        bool InitialObstructedUseGameplayValues = true;
        bool KuAttackUseGameplayValues = true;
        bool InitialKuAttackUseGameplayValues = true;
        bool FinisherUseGameplayValues = true;
        bool InitialFinisherUseGameplayValues = true;

        // Effective settings eased between the player-camera profiles.
        Settings BlendedSettings{};
        bool BlendInitialized = false;
        bool BlendPaceObstructed = false;

        enum class CameraProfile
        {
            None,
            Gameplay,
            Combat,
            Vehicle,
            Obstructed,
            KuAttack,
            Finisher,
            Unmodified,
        };

        CameraProfile LastCameraProfile = CameraProfile::None;

        SDK::AAibouPlayer* ActivePlayer = nullptr;
        SDK::UAibouPlayerCameraComponent* PlayerCamera = nullptr;
        SDK::APlayerCameraManager* PlayerCameraManager = nullptr;
        SDK::UCameraModifier* CameraModifier = nullptr;
        SDK::UAibouBattleStateSubsystem* BattleStateSubsystem = nullptr;
        SDK::UWorld* BattleStateWorld = nullptr;
        ULONGLONG LastInCombatTick = 0;
        bool PlayerInVehicleInterior = false;
        ULONGLONG LastObstructedTick = 0;
        // The player profile that would apply without the obstruction override;
        // the obstruction probe measures against its distance offset so the
        // profile cannot oscillate with its own (usually shorter) offset.
        const Settings* UnderlyingPlayerSettings = nullptr;
        int ActivePlayerIndex = -1;
        int PlayerCameraIndex = -1;
        int PlayerCameraManagerIndex = -1;
        int CameraModifierIndex = -1;
        int BattleStateSubsystemIndex = -1;
        ULONGLONG LastCameraSearch = 0;
        ULONGLONG LastInputPoll = 0;
        bool Initialized = false;
        bool ModifierEventSeen = false;
        bool ModifierCreationFailed = false;
        SDK::AActor* LatchedFinisherCamera = nullptr;
        int LatchedFinisherCameraIndex = -1;
        bool IsLatchedFinisherCamera = false;

        SafetyHookInline ProcessEventHook{};
        SDK::UFunction* BlueprintModifyCameraFunction = nullptr;

        bool F5WasDown = false;
        bool F11WasDown = false;
        bool F12WasDown = false;
        bool F6WasDown = false;
        bool F7WasDown = false;
        bool F8WasDown = false;
        bool F9WasDown = false;
        bool F10WasDown = false;
        bool Numpad2WasDown = false;
        bool Numpad4WasDown = false;
        bool Numpad6WasDown = false;
        bool Numpad8WasDown = false;
        bool ArrowLeftWasDown = false;
        bool ArrowRightWasDown = false;
        bool ArrowUpWasDown = false;
        bool ArrowDownWasDown = false;
        bool TimeFreezeActive = false;
        // Overlay requests, set on the render thread and drained in Tick.
        std::atomic<bool> OverlaySaveRequested{false};
        std::atomic<bool> OverlayReloadRequested{false};
        bool LastOverlayWantFreeze = false;
        SDK::UWorld* FrozenWorld = nullptr;
        SDK::UAibouSlomoSubsystem* FreezeSlomoSubsystem = nullptr;
        int FreezeSlomoSubsystemIndex = -1;
        SDK::FAibouSlomoHandle FreezeSlomoHandle{};
        // The blur effects and enemy gauge widgets are matched by FName in
        // HookedProcessEvent. Unresolved names stay None and can never equal a
        // real UFunction or UClass name.
        SDK::FName KuRadialBlurClassName{};
        SDK::FName KuRadialBlurStartName{};
        SDK::FName FinisherBlurClassName{};
        SDK::FName FinisherBlurStartName{};
        SDK::FName WidgetConstructName{};
        SDK::FName HealthWidgetClassName{};
        SDK::FName HealthUpdateEventName{};
        SDK::FName BuddyHealthGaugeClassName{};
        SDK::FName EnemyHealthGaugeClassName{};
        SDK::FName BossHealthGaugeClassName{};
        SDK::FName StaggerWidgetClassName{};
        SDK::FName StaggerUpdateEventName{};
        SDK::FName ConversationItemClassName{};
        SDK::FName ConversationContainerClassName{};
        SDK::FName DialogueWidgetClassName{};
        SDK::FName TelopStartEventName{};
        SDK::FName DialoguePlayEventName{};
        SDK::FName RichTextStyleRowStructName{};
        SDK::FName FillrateParamName{};
        SDK::FName DiffFillrateParamName{};
        SDK::FName DiffGaugeBodyColorParamName{};
        SDK::FName GaugeBodyColorParamName{};
        SDK::FName NoiseBaseColorParamName{};
        SDK::FName NoiseSecondaryColorParamName{};
        SDK::FName PredictionRatioParamName{};

        // Swapped gauge instances, tracked so the game's damage prediction
        // (PredictionRatio, unknown to the donor graph) can be rendered as a
        // full-height bright preview segment through the donor's diff layer.
        struct SwappedGaugeEntry
        {
            SDK::UMaterialInstanceDynamic* Material = nullptr;
            int Index = -1;
            float LastPrediction = 0.0f;
            float GameFillrate = -1.0f;
            bool PreviewActive = false;
            SDK::FLinearColor DiffColor{};
        };
        SwappedGaugeEntry SwappedGauges[16]{};
        int SwappedGaugeCount = 0;

        // The resolution-safe donor material captured from Ku's health gauge;
        // enemy and boss gauges are re-based onto it above 2560x1440.
        SDK::UMaterialInterface* GaugeDonorMaterial = nullptr;
        int GaugeDonorMaterialIndex = -1;
        bool EffectNamesResolved = false;
        ULONGLONG LastEffectNameResolve = 0;

        // StaticClass() caches only on success: a class that stops resolving
        // (say, renamed by a game patch) would re-scan the whole object array -
        // materializing a string per object compared - on every call. All
        // per-frame lookups go through this cache instead, which retries a
        // missing class at most once per second, so a lost class degrades the
        // feature instead of freezing the game.
        template <auto ResolveClass>
        SDK::UClass* CachedClass()
        {
            static SDK::UClass* cached = nullptr;
            static ULONGLONG lastAttempt = 0;
            if (cached)
                return cached;
            const ULONGLONG now = GetTickCount64();
            if (lastAttempt != 0 && now - lastAttempt < 1000)
                return nullptr;
            lastAttempt = now;
            cached = ResolveClass();
            return cached;
        }

        bool IsUsableObject(const SDK::UObject* object, int expectedIndex)
        {
            if (!object || expectedIndex < 0)
                return false;

            // The object array decides whether the pointer may be touched at
            // all: a freed object's page can already be returned to the OS,
            // so reading anything through a stale pointer access-violates
            // (cutscene crash in the subtitle registry compaction).
            if (SDK::UObject::GObjects->GetByIndex(expectedIndex) != object)
                return false;

            constexpr auto destroyedFlags = SDK::EObjectFlags::BeginDestroyed | SDK::EObjectFlags::FinishDestroyed;
            return object->Class && !(object->Flags & destroyedFlags);
        }

        template <typename T>
        bool IsUsableObjectOfClass(const T* object, int expectedIndex, const SDK::UClass* expectedClass)
        {
            return expectedClass
                && IsUsableObject(object, expectedIndex)
                && object->IsA(expectedClass);
        }

        bool IsUsableActivePlayer()
        {
            return IsUsableObjectOfClass(ActivePlayer, ActivePlayerIndex, CachedClass<&SDK::AAibouPlayer::StaticClass>());
        }

        bool IsUsablePlayerCamera()
        {
            return IsUsableObjectOfClass(
                PlayerCamera,
                PlayerCameraIndex,
                CachedClass<&SDK::UAibouPlayerCameraComponent::StaticClass>()
            );
        }

        bool IsUsableCameraManager()
        {
            return IsUsableObjectOfClass(
                PlayerCameraManager,
                PlayerCameraManagerIndex,
                CachedClass<&SDK::APlayerCameraManager::StaticClass>()
            );
        }

        bool IsUsableCameraModifier()
        {
            return IsUsableObjectOfClass(
                CameraModifier,
                CameraModifierIndex,
                CachedClass<&SDK::UCameraModifier::StaticClass>()
            );
        }

        void ResetActiveCamera()
        {
            ActivePlayer = nullptr;
            PlayerCamera = nullptr;
            PlayerCameraManager = nullptr;
            CameraModifier = nullptr;
            ActivePlayerIndex = -1;
            PlayerCameraIndex = -1;
            PlayerCameraManagerIndex = -1;
            CameraModifierIndex = -1;
            ModifierEventSeen = false;
            ModifierCreationFailed = false;
            LastCameraProfile = CameraProfile::None;
        }

        struct BlueprintModifyCameraParams
        {
            float DeltaTime = 0.0f;
            std::uint8_t Pad_4[0x4]{};
            SDK::FVector ViewLocation{};
            SDK::FRotator ViewRotation{};
            float FOV = 0.0f;
            std::uint8_t Pad_3C[0x4]{};
            SDK::FVector NewViewLocation{};
            SDK::FRotator NewViewRotation{};
            float NewFOV = 0.0f;
            std::uint8_t Pad_74[0x4]{};
        };
        static_assert(sizeof(BlueprintModifyCameraParams) == 0x78);

        void ResolveBattleStateSubsystem(SDK::UWorld* world)
        {
            // A subsystem from a previous world can stay "usable" until garbage
            // collection runs, so the cached pointer is keyed to its world.
            if (world == BattleStateWorld
                && IsUsableObjectOfClass(
                    BattleStateSubsystem,
                    BattleStateSubsystemIndex,
                    CachedClass<&SDK::UAibouBattleStateSubsystem::StaticClass>()
                ))
                return;

            BattleStateSubsystem = nullptr;
            BattleStateSubsystemIndex = -1;
            BattleStateWorld = nullptr;
            LastInCombatTick = 0;

            auto* subsystemClass = CachedClass<&SDK::UAibouBattleStateSubsystem::StaticClass>();
            auto* subsystem = subsystemClass
                ? SDK::USubsystemBlueprintLibrary::GetWorldSubsystem(world, subsystemClass)
                : nullptr;
            if (!subsystem || !subsystem->IsA(subsystemClass))
                return;

            BattleStateSubsystem = static_cast<SDK::UAibouBattleStateSubsystem*>(subsystem);
            BattleStateSubsystemIndex = BattleStateSubsystem->Index;
            BattleStateWorld = world;
            LOG_INFO("Combat Camera Adjustments: Found the battle state subsystem ({}).", BattleStateSubsystemIndex);
        }

        bool IsPlayerInCombat()
        {
            if (BattleStateWorld != SDK::UWorld::GetWorld()
                || !IsUsableObjectOfClass(
                    BattleStateSubsystem,
                    BattleStateSubsystemIndex,
                    CachedClass<&SDK::UAibouBattleStateSubsystem::StaticClass>()
                )) {
                LastInCombatTick = 0;
                return false;
            }

            // Direct member read of the array that also drives the game's battle
            // BGM and battle HUD. The buddy-only battle list is deliberately not
            // considered; it tracks fights the player is not part of.
            if (BattleStateSubsystem->EnemiesInBattleWithPlayer.Num() > 0) {
                LastInCombatTick = GetTickCount64();
                return true;
            }

            // Linger briefly after the last enemy disengages so aggro flicker
            // does not bounce the camera profile back and forth.
            return LastInCombatTick != 0
                && GetTickCount64() - LastInCombatTick < CombatLingerMs;
        }

        bool IsCombatProfileConfigured()
        {
            return Config::AdjustCombatCamera && !CombatUseGameplayValues;
        }

        bool IsObstructedProfileConfigured()
        {
            return Config::AdjustObstructedCamera && !ObstructedUseGameplayValues;
        }

        bool IsCameraObstructedRecently()
        {
            return LastObstructedTick != 0
                && GetTickCount64() - LastObstructedTick < ObstructedLingerMs;
        }

        const Settings* ActiveGameplaySettings()
        {
            return IsCombatProfileConfigured() && IsPlayerInCombat()
                ? &CombatSettings
                : &RuntimeSettings;
        }

        bool IsKuAttackTarget(const SDK::AActor* target)
        {
            const auto* buddyClass = CachedClass<&SDK::AAibouAIBuddy::StaticClass>();
            return target
                && target != ActivePlayer
                && buddyClass
                && target->IsA(buddyClass);
        }

        bool IsVehicleTarget(const SDK::AActor* target)
        {
            const auto* vehicleClass = CachedClass<&SDK::AAibouVehicle::StaticClass>();
            return target
                && vehicleClass
                && target->IsA(vehicleClass);
        }

        bool IsFinisherAbilityActive()
        {
            if (!IsUsableActivePlayer() || !ActivePlayer->AbilitySystemComponent)
                return false;

            const auto* finishAttackClass = CachedClass<&SDK::UAibouPlayerAbilityFinishAttack::StaticClass>();
            const auto* buddyFinishAttackClass = CachedClass<&SDK::UAibouPlayerAbilityBuddyFinishAttack::StaticClass>();
            if (!finishAttackClass || !buddyFinishAttackClass)
                return false;

            for (const auto& spec : ActivePlayer->AbilitySystemComponent->ActivatableAbilities.Items) {
                if (spec.ActiveCount == 0 || !spec.Ability || !spec.Ability->Class)
                    continue;

                if (spec.Ability->IsA(finishAttackClass)
                    || spec.Ability->IsA(buddyFinishAttackClass))
                    return true;
            }

            return false;
        }

        bool IsFinisherCameraTarget(const SDK::AActor* target)
        {
            const auto* cineCameraClass = CachedClass<&SDK::AAibouCineCameraActor::StaticClass>();
            if (!target || !cineCameraClass || !target->IsA(cineCameraClass)) {
                LatchedFinisherCamera = nullptr;
                LatchedFinisherCameraIndex = -1;
                IsLatchedFinisherCamera = false;
                return false;
            }

            if (target != LatchedFinisherCamera || target->Index != LatchedFinisherCameraIndex) {
                LatchedFinisherCamera = const_cast<SDK::AActor*>(target);
                LatchedFinisherCameraIndex = target->Index;
                IsLatchedFinisherCamera = false;
            }

            if (!IsLatchedFinisherCamera) {
                const auto* cineCamera = static_cast<const SDK::AAibouCineCameraActor*>(target);
                const auto* grappleClass = CachedClass<&SDK::AAibouGrappleLevelSequenceActor::StaticClass>();
                const bool isGrappleSequence = cineCamera->OLSA
                    && cineCamera->OLSA->Class
                    && grappleClass
                    && cineCamera->OLSA->IsA(grappleClass);

                // Finisher killcams use an Aibou CineCamera owned by a Grapple
                // Level Sequence while one of the player's finisher abilities is active.
                // Latch the result for the remainder of the camera blend because the
                // ability can end slightly before the CineCamera releases its view target.
                IsLatchedFinisherCamera = isGrappleSequence && IsFinisherAbilityActive();
            }

            return IsLatchedFinisherCamera;
        }

        const Settings* SelectCameraSettings(const SDK::AActor* target)
        {
            CameraProfile profile = CameraProfile::Unmodified;
            const Settings* settings = nullptr;
            const bool isFinisherCamera = IsFinisherCameraTarget(target);

            UnderlyingPlayerSettings = nullptr;
            if (target == ActivePlayer) {
                // The interior keeps the player as view target; its state flag
                // is polled in Tick. Only a configured profile takes over so an
                // inert one produces no transitions.
                if (PlayerInVehicleInterior) {
                    profile = CameraProfile::Vehicle;
                    settings = &VehicleSettings;
                }
                else {
                    if (IsCombatProfileConfigured() && IsPlayerInCombat()) {
                        profile = CameraProfile::Combat;
                        settings = &CombatSettings;
                    }
                    else {
                        profile = CameraProfile::Gameplay;
                        settings = &RuntimeSettings;
                    }
                    UnderlyingPlayerSettings = settings;

                    // Camera collision (wall, pillar) overrides the profile; the
                    // probe that feeds this state runs in ApplyModifierOutput.
                    if (IsObstructedProfileConfigured() && IsCameraObstructedRecently()) {
                        profile = CameraProfile::Obstructed;
                        settings = &ObstructedSettings;
                    }
                }
            }
            else if (IsKuAttackTarget(target)) {
                profile = CameraProfile::KuAttack;
                if (Config::AdjustKuAttackCamera) {
                    settings = KuAttackUseGameplayValues
                        ? ActiveGameplaySettings()
                        : &KuAttackSettings;
                }
            }
            else if (IsVehicleTarget(target)) {
                profile = CameraProfile::Vehicle;
                const auto* vehicle = static_cast<const SDK::AAibouVehicle*>(target);
                // The cockpit view is a tight interior framing; leave it alone.
                if (Config::AdjustVehicleCamera && !vehicle->IsCockpitView) {
                    settings = VehicleUseGameplayValues
                        ? ActiveGameplaySettings()
                        : &VehicleSettings;
                }
            }
            else if (isFinisherCamera) {
                profile = CameraProfile::Finisher;
                if (Config::AdjustFinisherCamera) {
                    settings = FinisherUseGameplayValues
                        ? ActiveGameplaySettings()
                        : &FinisherSettings;
                }
            }

            if (profile != LastCameraProfile) {
                LastCameraProfile = profile;
                if (profile == CameraProfile::Gameplay) {
                    LOG_INFO("Camera Adjustments: Activated gameplay camera profile.");
                }
                else if (profile == CameraProfile::Combat) {
                    LOG_INFO("Camera Adjustments: Activated combat camera profile.");
                }
                else if (profile == CameraProfile::Vehicle) {
                    LOG_INFO("Camera Adjustments: Activated vehicle camera profile.");
                }
                else if (profile == CameraProfile::Obstructed) {
                    LOG_INFO("Camera Adjustments: Activated obstructed camera profile.");
                }
                else if (profile == CameraProfile::KuAttack) {
                    LOG_INFO(
                        "Camera Adjustments: Activated Ku attack profile for {} ({}).",
                        target->GetName(),
                        target->Class->GetName()
                    );
                }
                else if (profile == CameraProfile::Finisher) {
                    const auto* cineCamera = static_cast<const SDK::AAibouCineCameraActor*>(target);
                    LOG_INFO(
                        "Camera Adjustments: Activated finisher profile for {} ({}) with sequence {} ({}).",
                        target->GetName(),
                        target->Class->GetName(),
                        cineCamera->OLSA ? cineCamera->OLSA->GetName() : "None",
                        cineCamera->OLSA && cineCamera->OLSA->Class
                            ? cineCamera->OLSA->Class->GetName()
                            : "None"
                    );
                }
                else if (target
                    && CachedClass<&SDK::AAibouCineCameraActor::StaticClass>()
                    && target->IsA(CachedClass<&SDK::AAibouCineCameraActor::StaticClass>())) {
                    const auto* cineCamera = static_cast<const SDK::AAibouCineCameraActor*>(target);
                    LOG_INFO(
                        "Camera Adjustments: Leaving CineCamera target {} ({}) with sequence {} ({}) unmodified; finisher ability active: {}.",
                        target->GetName(),
                        target->Class->GetName(),
                        cineCamera->OLSA ? cineCamera->OLSA->GetName() : "None",
                        cineCamera->OLSA && cineCamera->OLSA->Class
                            ? cineCamera->OLSA->Class->GetName()
                            : "None",
                        IsFinisherAbilityActive()
                    );
                }
                else if (target) {
                    LOG_INFO(
                        "Camera Adjustments: Leaving non-combat cinematic target {} ({}) unmodified.",
                        target->GetName(),
                        target->Class->GetName()
                    );
                }
            }

            return settings;
        }

        bool SettingsDiffer(const Settings& left, const Settings& right)
        {
            return left.FOVOffset != right.FOVOffset
                || left.DistanceOffset != right.DistanceOffset
                || left.HorizontalOffset != right.HorizontalOffset
                || left.VerticalOffset != right.VerticalOffset;
        }

        void BlendSettingsTowards(Settings& current, const Settings& target, float deltaTime, float transitionTime)
        {
            if (transitionTime <= 0.0f) {
                current = target;
                return;
            }
            // Negated comparison so a NaN delta cannot poison the blend state.
            if (!(deltaTime > 0.0f))
                return;

            // Exponential ease reaching ~98% of the way within transitionTime,
            // independent of frame rate. Snap each field once it is close so the
            // values return to exact rest (the distance guard tests == 0).
            const float alpha = 1.0f - std::exp(-deltaTime * (4.0f / transitionTime));
            const auto blend = [alpha](float& value, float targetValue, float snapThreshold) {
                value += (targetValue - value) * alpha;
                if (std::abs(targetValue - value) < snapThreshold)
                    value = targetValue;
            };
            blend(current.FOVOffset, target.FOVOffset, 0.01f);
            blend(current.DistanceOffset, target.DistanceOffset, 0.1f);
            blend(current.HorizontalOffset, target.HorizontalOffset, 0.0005f);
            blend(current.VerticalOffset, target.VerticalOffset, 0.0005f);
        }

        bool TraceCameraOffset(
            const SDK::FVector& viewLocation,
            const SDK::FVector& forward,
            float distanceOffset,
            SDK::USpringArmComponent* springArm,
            SDK::AActor* viewTarget,
            SDK::FVector* blockedLocation)
        {
            auto* world = SDK::UWorld::GetWorld();
            if (!world)
                return false;

            const SDK::FVector desiredLocation = viewLocation
                - (forward * static_cast<double>(distanceOffset));

            SDK::AActor* ignoredActors[2]{ActivePlayer, viewTarget};
            const int ignoredActorCount = viewTarget && viewTarget != ActivePlayer ? 2 : 1;
            const SDK::TArray<SDK::AActor*> actorsToIgnore(
                ignoredActors,
                ignoredActorCount,
                ignoredActorCount
            );

            SDK::FHitResult hit{};
            const auto traceChannel = springArm->ProbeChannel == SDK::ECollisionChannel::ECC_Visibility
                ? SDK::ETraceTypeQuery::TraceTypeQuery1
                : SDK::ETraceTypeQuery::TraceTypeQuery2;
            const bool blocked = SDK::UKismetSystemLibrary::SphereTraceSingle(
                world,
                viewLocation,
                desiredLocation,
                springArm->ProbeSize,
                traceChannel,
                false,
                actorsToIgnore,
                SDK::EDrawDebugTrace::None,
                &hit,
                true,
                {},
                {},
                0.0f
            );

            if (blocked && blockedLocation)
                *blockedLocation = static_cast<SDK::FVector>(hit.Location);
            return blocked;
        }


        void ApplyModifierOutput(BlueprintModifyCameraParams& params)
        {
            // The base modifier has no Blueprint implementation. Supply an explicit
            // identity result first so non-gameplay cameras always pass through.
            params.NewViewLocation = params.ViewLocation;
            params.NewViewRotation = params.ViewRotation;
            params.NewFOV = params.FOV;

            if (!Config::AdjustCamera) {
                BlendInitialized = false;
                return;
            }

            if (!IsUsableActivePlayer() || !IsUsablePlayerCamera() || !IsUsableCameraManager()) {
                BlendInitialized = false;
                return;
            }

            const auto* settings = SelectCameraSettings(PlayerCameraManager->ViewTarget.Target);
            if (!settings) {
                BlendInitialized = false;
                return;
            }

            // The ease follows the settings SOURCE, not the profile: Ku and
            // finisher cameras that inherit the gameplay values keep blending
            // through the cut, so a fight ending mid-killcam eases instead of
            // popping on handback. Profiles with their own explicit values (and
            // cutscene passthrough) reset the ease and apply instantly.
            const bool blendableSource = settings == &RuntimeSettings
                || settings == &CombatSettings
                || settings == &ObstructedSettings;
            if (blendableSource && (IsCombatProfileConfigured() || IsObstructedProfileConfigured())) {
                // Snapping while frozen keeps hotkey tuning responsive: the
                // blend clock is the dilated DeltaTime, which stalls at the
                // freeze's 0.0001x rate.
                if (!BlendInitialized || TimeFreezeActive) {
                    BlendedSettings = *settings;
                    BlendInitialized = true;
                }
                else {
                    // Transitions in and out of the obstructed values run at
                    // their own pace until the ease has converged.
                    if (settings == &ObstructedSettings)
                        BlendPaceObstructed = true;
                    else if (!SettingsDiffer(BlendedSettings, *settings))
                        BlendPaceObstructed = false;
                    const float transitionTime = BlendPaceObstructed
                        ? Config::ObstructedTransitionTime.Get()
                        : Config::CombatTransitionTime.Get();
                    BlendSettingsTowards(BlendedSettings, *settings, params.DeltaTime, transitionTime);
                }
                settings = &BlendedSettings;
            }
            else {
                // Also covers the unconfigured case: hotkey edits stay instant
                // when no separate combat values exist.
                BlendInitialized = false;
                BlendPaceObstructed = false;
            }

            if (!ModifierEventSeen) {
                ModifierEventSeen = true;
                LOG_INFO("Camera Adjustments: Native camera modifier is active.");
            }

            constexpr double DegreesToRadians = 3.14159265358979323846 / 180.0;
            const double pitch = params.ViewRotation.Pitch * DegreesToRadians;
            const double yaw = params.ViewRotation.Yaw * DegreesToRadians;
            const double cosPitch = std::cos(pitch);
            const double sinPitch = std::sin(pitch);
            const double cosYaw = std::cos(yaw);
            const double sinYaw = std::sin(yaw);

            const SDK::FVector forward{cosPitch * cosYaw, cosPitch * sinYaw, sinPitch};
            const SDK::FVector right{-sinYaw, cosYaw, 0.0};
            const SDK::FVector up{-sinPitch * cosYaw, -sinPitch * sinYaw, cosPitch};

            auto* springArm = static_cast<SDK::USpringArmComponent*>(nullptr);
            float baseDistance = 300.0f;
            if ((LastCameraProfile == CameraProfile::Gameplay
                    || LastCameraProfile == CameraProfile::Combat
                    || LastCameraProfile == CameraProfile::Obstructed)
                && PlayerCamera->CameraBoom) {
                springArm = PlayerCamera->CameraBoom;
                baseDistance = springArm->TargetArmLength;
            }
            else if (const auto* target = PlayerCameraManager->ViewTarget.Target;
                target && target->IsA(CachedClass<&SDK::AAibouAIBuddy::StaticClass>())) {
                const auto* buddy = static_cast<const SDK::AAibouAIBuddy*>(target);
                if (buddy->BuddyCamera && buddy->BuddyCamera->CameraBoom) {
                    springArm = buddy->BuddyCamera->CameraBoom;
                    baseDistance = springArm->TargetArmLength;
                }
            }
            else if (const auto* vehicleTarget = PlayerCameraManager->ViewTarget.Target;
                vehicleTarget && vehicleTarget->IsA(CachedClass<&SDK::AAibouVehicle::StaticClass>())) {
                const auto* vehicle = static_cast<const SDK::AAibouVehicle*>(vehicleTarget);
                if (vehicle->VehicleCamera && vehicle->VehicleCamera->CameraBoom) {
                    springArm = vehicle->VehicleCamera->CameraBoom;
                    baseDistance = springArm->TargetArmLength;
                }
            }
            else if (LastCameraProfile == CameraProfile::Vehicle && PlayerCamera->CameraBoom) {
                // Interior: the player camera keeps rendering the view.
                springArm = PlayerCamera->CameraBoom;
                baseDistance = springArm->TargetArmLength;
            }

            // The arm's collision state and the probe trace feed both the
            // obstruction detection and the offset application below; evaluate
            // them once per frame.
            bool armCollisionFixedKnown = false;
            bool armCollisionFixedValue = false;
            const auto armCollisionFixed = [&]() {
                if (!armCollisionFixedKnown) {
                    armCollisionFixedKnown = true;
                    // The game's Spring Arm found an obstruction on its own
                    // segment; extending behind it would push through the wall.
                    armCollisionFixedValue = springArm->IsCollisionFixApplied();
                }
                return armCollisionFixedValue;
            };
            float probedOffset = -1.0f;
            bool probedBlocked = false;
            SDK::FVector probedBlockedLocation{};

            // Obstruction probe for the obstructed profile. It measures the
            // game's own arm plus the UNDERLYING profile's desired offset, never
            // the currently applied one - probing the applied offset would make
            // the profile release itself and oscillate against the wall.
            if (IsObstructedProfileConfigured()
                && UnderlyingPlayerSettings
                && (LastCameraProfile == CameraProfile::Gameplay
                    || LastCameraProfile == CameraProfile::Combat
                    || LastCameraProfile == CameraProfile::Obstructed)
                && springArm
                && springArm->bDoCollisionTest) {
                bool obstructedNow = armCollisionFixed();
                if (!obstructedNow && UnderlyingPlayerSettings->DistanceOffset != 0.0f) {
                    const float desiredOffset = std::clamp(
                        baseDistance + UnderlyingPlayerSettings->DistanceOffset,
                        MinCameraDistance,
                        MaxCameraDistance
                    ) - baseDistance;
                    if (desiredOffset > 0.0f) {
                        probedOffset = desiredOffset;
                        probedBlocked = TraceCameraOffset(
                            params.ViewLocation,
                            forward,
                            desiredOffset,
                            springArm,
                            PlayerCameraManager->ViewTarget.Target,
                            &probedBlockedLocation
                        );
                        obstructedNow = probedBlocked;
                    }
                }
                if (obstructedNow)
                    LastObstructedTick = GetTickCount64();
            }

            // A zero configured offset must never move the camera; without this
            // guard the clamp would manufacture an offset (and a per-frame
            // collision sweep) whenever the game's own arm length is outside
            // [MinCameraDistance, MaxCameraDistance].
            const float distanceOffset = settings->DistanceOffset == 0.0f
                ? 0.0f
                : std::clamp(
                    baseDistance + settings->DistanceOffset,
                    MinCameraDistance,
                    MaxCameraDistance
                ) - baseDistance;

            const float adjustedFOV = std::clamp(params.FOV + settings->FOVOffset, MinFOV, MaxFOV);
            const double halfViewWidth = static_cast<double>(baseDistance)
                * std::tan(static_cast<double>(adjustedFOV) * DegreesToRadians * 0.5);
            const double aspectRatio = Screen::AspectRatio > 0.0f
                ? static_cast<double>(Screen::AspectRatio)
                : static_cast<double>(Screen::NativeAspect);
            const double halfViewHeight = halfViewWidth / aspectRatio;

            // Collision-aware application of the distance offset, reusing the
            // probe's results where the offsets coincide (the steady state).
            SDK::FVector adjustedLocation = params.ViewLocation
                - (forward * static_cast<double>(distanceOffset));
            if (distanceOffset > 0.0f && springArm && springArm->bDoCollisionTest) {
                if (armCollisionFixed()) {
                    adjustedLocation = params.ViewLocation;
                }
                else if (distanceOffset == probedOffset) {
                    if (probedBlocked)
                        adjustedLocation = probedBlockedLocation;
                }
                else {
                    SDK::FVector blockedLocation{};
                    if (TraceCameraOffset(
                            params.ViewLocation,
                            forward,
                            distanceOffset,
                            springArm,
                            PlayerCameraManager->ViewTarget.Target,
                            &blockedLocation
                        ))
                        adjustedLocation = blockedLocation;
                }
            }

            params.NewViewLocation = adjustedLocation
                + (right * (static_cast<double>(settings->HorizontalOffset) * halfViewWidth))
                + (up * (static_cast<double>(settings->VerticalOffset) * halfViewHeight));
            params.NewFOV = adjustedFOV;
        }

        // Logs a material chain down to its base material, with every override
        // parameter per level - used once per gauge family to compare the
        // working buddy chain against the broken enemy chain.
        void LogMaterialChain(std::string_view label, const SDK::UObject* resource)
        {
            std::string chain;
            const auto* materialInstanceClass = SDK::UMaterialInstance::StaticClass();
            const SDK::UObject* node = resource;
            for (int depth = 0; node && depth < 5; ++depth) {
                if (node->IsA(materialInstanceClass)) {
                    const auto* instance = static_cast<const SDK::UMaterialInstance*>(node);
                    std::string parameters;
                    for (const auto& scalar : instance->ScalarParameterValues)
                        parameters += std::format("{}={:.3f} ", scalar.ParameterInfo.Name.ToString(), scalar.ParameterValue);
                    for (const auto& vector : instance->VectorParameterValues)
                        parameters += std::format(
                            "{}=({:.2f},{:.2f},{:.2f},{:.2f}) ",
                            vector.ParameterInfo.Name.ToString(),
                            vector.ParameterValue.R,
                            vector.ParameterValue.G,
                            vector.ParameterValue.B,
                            vector.ParameterValue.A
                        );
                    for (const auto& texture : instance->TextureParameterValues)
                        parameters += std::format(
                            "{}={} ",
                            texture.ParameterInfo.Name.ToString(),
                            texture.ParameterValue ? texture.ParameterValue->GetName() : "NULL"
                        );
                    chain += std::format("[{} ({}): {}] -> ", node->GetName(), node->Class->GetName(), parameters);
                    node = instance->Parent;
                }
                else {
                    chain += std::format("[{} ({})]", node->GetName(), node->Class->GetName());
                    break;
                }
            }
            LOG_INFO("Enemy Gauge Fix: {} chain: {}", label, chain);
        }

        struct KnownTextStyle
        {
            SDK::UClass* StyleClass = nullptr;
            int Index = -1;
            float OriginalSize = 0.0f;
        };
        KnownTextStyle KnownTextStyles[16]{};
        int KnownTextStyleCount = 0;

        // The game's text blocks are CommonUI text blocks: when a style class
        // is assigned, the block re-applies the font from that class's
        // defaults on every text/style refresh, which stomps a font set
        // directly on the block. Scaling the size inside the style's class
        // defaults instead makes every (re-)application come out scaled. The
        // shipped size is remembered per style class, so repeated calls
        // cannot compound and scale 1.0 restores the original.
        void ScaleTextStyleDefaults(SDK::UClass* styleClass, float scale)
        {
            auto* styleDefaults = static_cast<SDK::UCommonTextStyle*>(styleClass->ClassDefaultObject);
            if (!styleDefaults)
                return;

            float originalSize = styleDefaults->Font.Size;
            bool known = false;
            for (int i = 0; i < KnownTextStyleCount; ++i) {
                if (KnownTextStyles[i].StyleClass == styleClass && KnownTextStyles[i].Index == styleClass->Index) {
                    originalSize = KnownTextStyles[i].OriginalSize;
                    known = true;
                    break;
                }
            }
            if (!known) {
                if (KnownTextStyleCount >= static_cast<int>(std::size(KnownTextStyles))) {
                    // Compact entries whose style class has been unloaded.
                    int alive = 0;
                    for (int i = 0; i < KnownTextStyleCount; ++i) {
                        if (IsUsableObject(KnownTextStyles[i].StyleClass, KnownTextStyles[i].Index))
                            KnownTextStyles[alive++] = KnownTextStyles[i];
                    }
                    KnownTextStyleCount = alive;
                    if (KnownTextStyleCount >= static_cast<int>(std::size(KnownTextStyles)))
                        return; // fail safe: leave this style at its original size
                }
                KnownTextStyles[KnownTextStyleCount++] = {styleClass, styleClass->Index, originalSize};
                LOG_INFO("Subtitles: Scaling text style {} (font size {:.1f}).", styleClass->GetName(), originalSize);
            }

            styleDefaults->Font.Size = originalSize * scale;
        }

        void RestoreKnownTextStyles()
        {
            for (int i = 0; i < KnownTextStyleCount; ++i) {
                if (!IsUsableObject(KnownTextStyles[i].StyleClass, KnownTextStyles[i].Index))
                    continue;
                auto* styleDefaults = static_cast<SDK::UCommonTextStyle*>(KnownTextStyles[i].StyleClass->ClassDefaultObject);
                if (styleDefaults)
                    styleDefaults->Font.Size = KnownTextStyles[i].OriginalSize;
            }
            KnownTextStyleCount = 0;
        }

        float KnownStyleOriginalSize(SDK::UClass* styleClass)
        {
            if (!styleClass)
                return 0.0f;
            for (int i = 0; i < KnownTextStyleCount; ++i) {
                if (KnownTextStyles[i].StyleClass == styleClass && KnownTextStyles[i].Index == styleClass->Index)
                    return KnownTextStyles[i].OriginalSize;
            }
            return 0.0f;
        }

        // The dialogue window's text blocks have neither a resolvable default
        // style nor a style class: their styles live in the rows of a
        // TextStyleSet data table, which the rich text runs reference by
        // name. Scaling the row styles - with the shipped size remembered per
        // row - makes every style such a block can use come out scaled.
        struct KnownStyleRow
        {
            SDK::UDataTable* Table = nullptr;
            int TableIndex = -1;
            SDK::FName RowName{};
            float OriginalSize = 0.0f;
        };
        KnownStyleRow KnownStyleRows[64]{};
        int KnownStyleRowCount = 0;

        void ScaleTextStyleTable(SDK::UDataTable* table, float scale)
        {
            int newRows = 0;
            for (auto& pair : table->RowMap) {
                auto* row = reinterpret_cast<SDK::FRichTextStyleRow*>(pair.Value());
                if (!row)
                    continue;
                if (!row->TextStyle.Font.FontObject || !(row->TextStyle.Font.Size > 0.0f))
                    continue;

                float originalSize = row->TextStyle.Font.Size;
                bool known = false;
                for (int i = 0; i < KnownStyleRowCount; ++i) {
                    if (KnownStyleRows[i].Table == table && KnownStyleRows[i].TableIndex == table->Index
                        && KnownStyleRows[i].RowName == pair.Key()) {
                        originalSize = KnownStyleRows[i].OriginalSize;
                        known = true;
                        break;
                    }
                }
                if (!known) {
                    if (KnownStyleRowCount >= static_cast<int>(std::size(KnownStyleRows))) {
                        // Compact entries whose table has been unloaded.
                        int alive = 0;
                        for (int i = 0; i < KnownStyleRowCount; ++i) {
                            if (IsUsableObject(KnownStyleRows[i].Table, KnownStyleRows[i].TableIndex))
                                KnownStyleRows[alive++] = KnownStyleRows[i];
                        }
                        KnownStyleRowCount = alive;
                        if (KnownStyleRowCount >= static_cast<int>(std::size(KnownStyleRows)))
                            continue; // fail safe: leave this row at its original size
                    }
                    KnownStyleRows[KnownStyleRowCount++] = {table, table->Index, pair.Key(), originalSize};
                    ++newRows;
                }
                row->TextStyle.Font.Size = originalSize * scale;
            }
            if (newRows > 0)
                LOG_INFO("Subtitles: Scaling style table {} ({} rows registered).", table->GetName(), newRows);
        }

        void RestoreKnownStyleRows()
        {
            for (int i = 0; i < KnownStyleRowCount; ++i) {
                if (!IsUsableObject(KnownStyleRows[i].Table, KnownStyleRows[i].TableIndex))
                    continue;
                for (auto& pair : KnownStyleRows[i].Table->RowMap) {
                    if (!(pair.Key() == KnownStyleRows[i].RowName))
                        continue;
                    if (auto* row = reinterpret_cast<SDK::FRichTextStyleRow*>(pair.Value()))
                        row->TextStyle.Font.Size = KnownStyleRows[i].OriginalSize;
                    break;
                }
            }
            KnownStyleRowCount = 0;
        }

        // Widgets whose fonts are (or must become) scaled. The dialogue
        // window receives no per-line ProcessEvent call - the game sets its
        // text through native functions - so unresolved styles, F5 changes
        // and the restore to 1.0 can only reach it through a later sweep
        // over this registry.
        struct KnownSubtitleWidget
        {
            SDK::UWidget* Widget = nullptr;
            int Index = -1;
            bool Resolved = false;
        };
        KnownSubtitleWidget KnownSubtitleWidgets[16]{};
        int KnownSubtitleWidgetCount = 0;
        // Mirrors the number of unresolved registry entries so the maintenance
        // check on every ProcessEvent call stays two loads instead of a scan.
        int UnresolvedSubtitleWidgetCount = 0;
        float AppliedSubtitleScale = 1.0f;
        ULONGLONG LastSubtitleMaintenance = 0;

        void RecountUnresolvedSubtitleWidgets()
        {
            int unresolved = 0;
            for (int i = 0; i < KnownSubtitleWidgetCount; ++i) {
                if (!KnownSubtitleWidgets[i].Resolved)
                    ++unresolved;
            }
            UnresolvedSubtitleWidgetCount = unresolved;
        }

        void RegisterSubtitleWidget(SDK::UWidget* widget, bool resolved)
        {
            for (int i = 0; i < KnownSubtitleWidgetCount; ++i) {
                if (KnownSubtitleWidgets[i].Widget == widget && KnownSubtitleWidgets[i].Index == widget->Index) {
                    KnownSubtitleWidgets[i].Resolved = resolved;
                    RecountUnresolvedSubtitleWidgets();
                    return;
                }
            }
            // Compact on every add so a recycled object slot cannot linger
            // behind a stale entry (pooled conversation items come and go).
            int alive = 0;
            for (int i = 0; i < KnownSubtitleWidgetCount; ++i) {
                if (IsUsableObject(KnownSubtitleWidgets[i].Widget, KnownSubtitleWidgets[i].Index))
                    KnownSubtitleWidgets[alive++] = KnownSubtitleWidgets[i];
            }
            KnownSubtitleWidgetCount = alive;
            if (KnownSubtitleWidgetCount < static_cast<int>(std::size(KnownSubtitleWidgets)))
                KnownSubtitleWidgets[KnownSubtitleWidgetCount++] = {widget, widget->Index, resolved};
            // else fail safe: the per-event path still covers this widget
            RecountUnresolvedSubtitleWidgets();
        }

        // The dialogue window's layout does not adapt to the font size: the
        // text sits in SizeBoxes with fixed extents and the whole box hangs
        // at a fixed offset from the screen edge. Scale the box extents and
        // the canvas offsets along with the font so nothing clips and the
        // margins keep their proportions.
        struct KnownSizeBox
        {
            SDK::USizeBox* Box = nullptr;
            int Index = -1;
            float Width = 0.0f;
            float Height = 0.0f;
            float MinWidth = 0.0f;
            float MinHeight = 0.0f;
            float MaxWidth = 0.0f;
            float MaxHeight = 0.0f;
        };
        KnownSizeBox KnownSizeBoxes[16]{};
        int KnownSizeBoxCount = 0;

        struct KnownCanvasSlot
        {
            SDK::UCanvasPanelSlot* Slot = nullptr;
            int Index = -1;
            SDK::FMargin Offsets{};
        };
        KnownCanvasSlot KnownCanvasSlots[8]{};
        int KnownCanvasSlotCount = 0;

        void ScaleSizeBox(SDK::USizeBox* box, float scale)
        {
            KnownSizeBox* entry = nullptr;
            for (int i = 0; i < KnownSizeBoxCount; ++i) {
                if (KnownSizeBoxes[i].Box == box && KnownSizeBoxes[i].Index == box->Index) {
                    entry = &KnownSizeBoxes[i];
                    break;
                }
            }
            if (!entry) {
                if (scale == 1.0f)
                    return; // nothing to restore, nothing to remember
                int alive = 0;
                for (int i = 0; i < KnownSizeBoxCount; ++i) {
                    if (IsUsableObject(KnownSizeBoxes[i].Box, KnownSizeBoxes[i].Index))
                        KnownSizeBoxes[alive++] = KnownSizeBoxes[i];
                }
                KnownSizeBoxCount = alive;
                if (KnownSizeBoxCount >= static_cast<int>(std::size(KnownSizeBoxes)))
                    return; // fail safe: leave this box at its original extent
                KnownSizeBoxes[KnownSizeBoxCount] = {
                    box, box->Index,
                    box->WidthOverride, box->HeightOverride,
                    box->MinDesiredWidth, box->MinDesiredHeight,
                    box->MaxDesiredWidth, box->MaxDesiredHeight,
                };
                entry = &KnownSizeBoxes[KnownSizeBoxCount++];
                LOG_INFO(
                    "Subtitles: SizeBox {}: {}x{} (min {}x{}, max {}x{}).",
                    box->GetName(), entry->Width, entry->Height,
                    entry->MinWidth, entry->MinHeight, entry->MaxWidth, entry->MaxHeight
                );
            }

            if (box->bOverride_WidthOverride && entry->Width > 0.0f)
                box->SetWidthOverride(entry->Width * scale);
            if (box->bOverride_HeightOverride && entry->Height > 0.0f)
                box->SetHeightOverride(entry->Height * scale);
            if (box->bOverride_MinDesiredWidth && entry->MinWidth > 0.0f)
                box->SetMinDesiredWidth(entry->MinWidth * scale);
            if (box->bOverride_MinDesiredHeight && entry->MinHeight > 0.0f)
                box->SetMinDesiredHeight(entry->MinHeight * scale);
            if (box->bOverride_MaxDesiredWidth && entry->MaxWidth > 0.0f)
                box->SetMaxDesiredWidth(entry->MaxWidth * scale);
            if (box->bOverride_MaxDesiredHeight && entry->MaxHeight > 0.0f)
                box->SetMaxDesiredHeight(entry->MaxHeight * scale);
        }

        void ScaleCanvasSlot(SDK::UCanvasPanelSlot* slot, float scale)
        {
            KnownCanvasSlot* entry = nullptr;
            for (int i = 0; i < KnownCanvasSlotCount; ++i) {
                if (KnownCanvasSlots[i].Slot == slot && KnownCanvasSlots[i].Index == slot->Index) {
                    entry = &KnownCanvasSlots[i];
                    break;
                }
            }
            if (!entry) {
                if (scale == 1.0f)
                    return; // nothing to restore, nothing to remember
                int alive = 0;
                for (int i = 0; i < KnownCanvasSlotCount; ++i) {
                    if (IsUsableObject(KnownCanvasSlots[i].Slot, KnownCanvasSlots[i].Index))
                        KnownCanvasSlots[alive++] = KnownCanvasSlots[i];
                }
                KnownCanvasSlotCount = alive;
                if (KnownCanvasSlotCount >= static_cast<int>(std::size(KnownCanvasSlots)))
                    return; // fail safe: leave this slot at its original layout
                KnownCanvasSlots[KnownCanvasSlotCount] = {slot, slot->Index, slot->LayoutData.Offsets};
                entry = &KnownCanvasSlots[KnownCanvasSlotCount++];
                LOG_INFO(
                    "Subtitles: Canvas slot {}: offsets ({}, {}, {}, {}), anchors ({}, {})-({}, {}).",
                    slot->GetName(),
                    entry->Offsets.Left, entry->Offsets.Top, entry->Offsets.Right, entry->Offsets.Bottom,
                    slot->LayoutData.Anchors.Minimum.X, slot->LayoutData.Anchors.Minimum.Y,
                    slot->LayoutData.Anchors.Maximum.X, slot->LayoutData.Anchors.Maximum.Y
                );
            }

            // With point anchors the offsets are position and size; scale
            // both so the box grows and its distance to the screen edge
            // keeps its proportion. A stretched axis uses its offsets as
            // inner margins, where scaling up would shrink the box instead -
            // leave that axis alone.
            const SDK::FAnchors& anchors = slot->LayoutData.Anchors;
            SDK::FMargin offsets = slot->LayoutData.Offsets;
            if (anchors.Minimum.X == anchors.Maximum.X) {
                offsets.Left = entry->Offsets.Left * scale;
                offsets.Right = entry->Offsets.Right * scale;
            }
            if (anchors.Minimum.Y == anchors.Maximum.Y) {
                offsets.Top = entry->Offsets.Top * scale;
                offsets.Bottom = entry->Offsets.Bottom * scale;
            }
            slot->SetOffsets(offsets);
        }

        // Walks the dialogue widget and scales every fixed layout extent it
        // contains (nested user widgets included). skipBox stays at its shipped
        // extents: the telop container recomputes its item box from the line
        // count, and a scaled "original" captured mid-recompute would pin the
        // box to whatever line count happened to be on screen first.
        void ScaleSubtitleLayout(SDK::UWidget* widget, float scale, const SDK::USizeBox* skipBox = nullptr)
        {
            if (!widget)
                return;

            if (widget->Slot && widget->Slot->IsA(SDK::UCanvasPanelSlot::StaticClass()))
                ScaleCanvasSlot(static_cast<SDK::UCanvasPanelSlot*>(widget->Slot), scale);

            if (widget != skipBox && widget->IsA(SDK::USizeBox::StaticClass()))
                ScaleSizeBox(static_cast<SDK::USizeBox*>(widget), scale);

            if (widget->IsA(SDK::UUserWidget::StaticClass())) {
                auto* userWidget = static_cast<SDK::UUserWidget*>(widget);
                if (userWidget->WidgetTree && userWidget->WidgetTree->RootWidget)
                    ScaleSubtitleLayout(userWidget->WidgetTree->RootWidget, scale, skipBox);
                return;
            }

            if (widget->IsA(SDK::UPanelWidget::StaticClass())) {
                auto* panel = static_cast<SDK::UPanelWidget*>(widget);
                for (SDK::UPanelSlot* slot : panel->Slots) {
                    if (slot)
                        ScaleSubtitleLayout(slot->Content, scale, skipBox);
                }
            }
        }

        // Scales a text block's font size. Slate re-renders the glyphs at the
        // new size, so the text stays sharp (a render-transform scale would
        // just stretch the rasterized output). The original size is remembered
        // per block so repeated Construct calls cannot compound the scale.
        // Returns false while the block's font is not resolved yet; the
        // caller retries on a later event or maintenance sweep.
        bool ScaleTextBlockFont(SDK::UTextBlock* textBlock, float scale)
        {
            struct KnownBlock
            {
                SDK::UTextBlock* Block = nullptr;
                int Index = -1;
                float OriginalSize = 0.0f;
            };
            static KnownBlock knownBlocks[32]{};
            static int knownCount = 0;

            float originalSize = textBlock->Font.Size;
            bool known = false;
            for (int i = 0; i < knownCount; ++i) {
                if (knownBlocks[i].Block == textBlock && knownBlocks[i].Index == textBlock->Index) {
                    originalSize = knownBlocks[i].OriginalSize;
                    known = true;
                    break;
                }
            }

            if (scale == 1.0f && !known)
                return true; // nothing to restore, nothing to remember

            SDK::UClass* styleClass = nullptr;
            if (textBlock->IsA(SDK::UCommonTextBlock::StaticClass()))
                styleClass = static_cast<SDK::UCommonTextBlock*>(textBlock)->Style;

            if (!known) {
                // Never trust an unresolved font as the original: a default
                // FSlateFontInfo has no font asset, and pinning its size
                // would make the text invisible once the real font arrives.
                if (!textBlock->Font.FontObject || !(originalSize > 0.0f)) {
                    // Keep the style class defaults scaled anyway so a later
                    // derivation comes out at the right size (see the rich
                    // text path).
                    if (styleClass) {
                        auto* styleDefaults = static_cast<SDK::UCommonTextStyle*>(styleClass->ClassDefaultObject);
                        if (styleDefaults && styleDefaults->Font.FontObject && styleDefaults->Font.Size > 0.0f)
                            ScaleTextStyleDefaults(styleClass, scale);
                    }
                    return false;
                }
                // A block first seen after its style class was already
                // scaled presents the scaled size as its current value; the
                // class registry still knows the shipped size. Without this,
                // widgets created while a scale is active compound to
                // scale^2.
                if (float knownStyleSize = KnownStyleOriginalSize(styleClass); knownStyleSize > 0.0f)
                    originalSize = knownStyleSize;
                // Compact on every add so a recycled object slot cannot
                // inherit a stale original size.
                int alive = 0;
                for (int i = 0; i < knownCount; ++i) {
                    if (IsUsableObject(knownBlocks[i].Block, knownBlocks[i].Index))
                        knownBlocks[alive++] = knownBlocks[i];
                }
                knownCount = alive;
                if (knownCount >= static_cast<int>(std::size(knownBlocks)))
                    return true; // fail safe: leave this block at its original size
                knownBlocks[knownCount++] = {textBlock, textBlock->Index, originalSize};
            }

            // A styled CommonUI block re-derives its font from its style
            // class (stomping SetFont); keep those class defaults scaled
            // regardless of the block's own Font state.
            if (styleClass)
                ScaleTextStyleDefaults(styleClass, scale);

            SDK::FSlateFontInfo font = textBlock->Font;
            if (!font.FontObject)
                return false; // never push a font that cannot render
            if (std::fabs(font.Size - originalSize * scale) < 0.05f)
                return true; // already at the target size
            // Unreflected shared-pointer state hides in this padding; the
            // ProcessEvent parameter copy is destroyed through the real
            // destructor and must not release references the block still owns.
            std::memset(font.Pad_30, 0, sizeof(font.Pad_30));
            font.Size = originalSize * scale;
            textBlock->SetFont(font);
            return true;
        }

        // Builds a style override from a zero-initialized struct and copies
        // only the reflected fields. A raw copy of the live style would also
        // duplicate unreflected internals (shared pointers hidden in the
        // padding of the font and the brushes); ProcessEvent destroys its
        // parameter copy through the struct's real destructor, which would
        // release references the original style still owns.
        void PushRichTextStyleSize(SDK::URichTextBlock* richBlock, const SDK::FTextBlockStyle& resolved, float size)
        {
            SDK::FTextBlockStyle style{};
            style.Font = resolved.Font;
            std::memset(style.Font.Pad_30, 0, sizeof(style.Font.Pad_30));
            style.Font.Size = size;
            style.ColorAndOpacity = resolved.ColorAndOpacity;
            style.ShadowOffset = resolved.ShadowOffset;
            style.ShadowColorAndOpacity = resolved.ShadowColorAndOpacity;
            style.TransformPolicy = resolved.TransformPolicy;
            style.OverflowPolicy = resolved.OverflowPolicy;
            richBlock->SetDefaultTextStyle(style);
        }

        // Rich text blocks (the dialogue and conversation subtitles use
        // UAibouLocalizeRichTextBlock) ignore the Font property entirely and
        // resolve their default style from a style table or style class into
        // DefaultTextStyle. SetDefaultTextStyle with a scaled copy of that
        // resolved style keeps colors and shadows intact, pushes the change
        // to the live Slate widget immediately, and wins over later style
        // re-resolution (the override it installs is the new default source).
        // Returns false while the block's style is not resolved yet; the
        // caller retries on a later event or maintenance sweep.
        bool ScaleRichTextBlockFont(SDK::URichTextBlock* richBlock, float scale)
        {
            struct KnownRichBlock
            {
                SDK::URichTextBlock* Block = nullptr;
                int Index = -1;
                float OriginalSize = 0.0f;
            };
            static KnownRichBlock knownBlocks[32]{};
            static int knownCount = 0;

            // Blocks styled purely through a TextStyleSet data table; tracks
            // which scale their Slate style instance was last rebuilt for.
            struct TableStyledBlock
            {
                SDK::URichTextBlock* Block = nullptr;
                int Index = -1;
                float RefreshedScale = 1.0f;
            };
            static TableStyledBlock tableBlocks[16]{};
            static int tableCount = 0;

            const auto findTableBlock = [&]() -> TableStyledBlock* {
                for (int i = 0; i < tableCount; ++i) {
                    if (tableBlocks[i].Block == richBlock && tableBlocks[i].Index == richBlock->Index)
                        return &tableBlocks[i];
                }
                return nullptr;
            };
            // Setting the same table is a no-op in the engine, so bounce it
            // through null: the second call rebuilds the block's Slate style
            // instance from the (re)scaled rows and refreshes the layout.
            const auto refreshTableStyles = [&]() {
                if (SDK::UDataTable* table = richBlock->TextStyleSet) {
                    richBlock->SetTextStyleSet(nullptr);
                    richBlock->SetTextStyleSet(table);
                }
            };

            const SDK::FTextBlockStyle& resolved = richBlock->DefaultTextStyle;

            float originalSize = resolved.Font.Size;
            bool known = false;
            for (int i = 0; i < knownCount; ++i) {
                if (knownBlocks[i].Block == richBlock && knownBlocks[i].Index == richBlock->Index) {
                    originalSize = knownBlocks[i].OriginalSize;
                    known = true;
                    break;
                }
            }

            if (scale == 1.0f) {
                if (known) {
                    // Push the original size so visible text reverts
                    // immediately, then drop the override so future style
                    // updates re-derive from the (restored) original source.
                    const SDK::FTextBlockStyle& base =
                        resolved.Font.FontObject ? resolved : richBlock->DefaultTextStyleOverride;
                    if (base.Font.FontObject)
                        PushRichTextStyleSize(richBlock, base, originalSize);
                    richBlock->ClearAllDefaultStyleOverrides();
                }
                if (TableStyledBlock* entry = findTableBlock(); entry && entry->RefreshedScale != 1.0f) {
                    RestoreKnownStyleRows();
                    refreshTableStyles();
                    entry->RefreshedScale = 1.0f;
                }
                return true;
            }

            SDK::UClass* styleClass = nullptr;
            if (richBlock->IsA(SDK::UCommonRichTextBlock::StaticClass()))
                styleClass = static_cast<SDK::UCommonRichTextBlock*>(richBlock)->DefaultTextStyleOverrideClass;

            if (!known) {
                // Only trust a resolved style: the per-line events can fire
                // before the widget has built its Slate content, and an
                // unresolved default style has no font asset yet. A later
                // event on the same block retries.
                if (!resolved.Font.FontObject || !(originalSize > 0.0f)) {
                    // Blueprint designers can style a block through the
                    // serialized override without the transient default style
                    // ever resolving. If that override carries a real font,
                    // it is the authoritative original look: push a scaled
                    // copy of it (SetDefaultTextStyle replaces whatever style
                    // the game installed at the Slate level).
                    const SDK::FTextBlockStyle& overrideStyle = richBlock->DefaultTextStyleOverride;
                    if (overrideStyle.Font.FontObject && overrideStyle.Font.Size > 0.0f) {
                        originalSize = overrideStyle.Font.Size;
                        int alive = 0;
                        for (int i = 0; i < knownCount; ++i) {
                            if (IsUsableObject(knownBlocks[i].Block, knownBlocks[i].Index))
                                knownBlocks[alive++] = knownBlocks[i];
                        }
                        knownCount = alive;
                        if (knownCount >= static_cast<int>(std::size(knownBlocks)))
                            return true; // fail safe: leave this block alone
                        knownBlocks[knownCount++] = {richBlock, richBlock->Index, originalSize};
                        LOG_INFO(
                            "Subtitles: Rich text {} ({}): base size {:.1f} from serialized override, font {}.",
                            richBlock->GetName(),
                            richBlock->Class->GetName(),
                            originalSize,
                            overrideStyle.Font.FontObject->GetName()
                        );
                        PushRichTextStyleSize(richBlock, overrideStyle, originalSize * scale);
                        return true;
                    }
                    // The block may derive its style from a class the moment
                    // its Slate content builds. Scale the class defaults now
                    // (the registry records the pristine size) so that
                    // derivation comes out scaled even if this block never
                    // reports a resolved style of its own.
                    if (styleClass) {
                        auto* styleDefaults = static_cast<SDK::UCommonTextStyle*>(styleClass->ClassDefaultObject);
                        if (styleDefaults && styleDefaults->Font.FontObject && styleDefaults->Font.Size > 0.0f)
                            ScaleTextStyleDefaults(styleClass, scale);
                    }
                    // Without a style class the block styles its runs from a
                    // TextStyleSet data table and its default style never
                    // resolves (no "Default" row). Scale the rows instead and
                    // rebuild this block's style instance from them.
                    SDK::UDataTable* table = richBlock->TextStyleSet;
                    if (!styleClass && table && table->RowStruct
                        && table->RowStruct->IsSubclassOf(RichTextStyleRowStructName)) {
                        ScaleTextStyleTable(table, scale);
                        TableStyledBlock* entry = findTableBlock();
                        if (!entry) {
                            // Compact on every add, same as the other registries.
                            int alive = 0;
                            for (int i = 0; i < tableCount; ++i) {
                                if (IsUsableObject(tableBlocks[i].Block, tableBlocks[i].Index))
                                    tableBlocks[alive++] = tableBlocks[i];
                            }
                            tableCount = alive;
                            if (tableCount >= static_cast<int>(std::size(tableBlocks)))
                                return false; // fail safe: retry once an entry frees up
                            tableBlocks[tableCount] = {richBlock, richBlock->Index, 1.0f};
                            entry = &tableBlocks[tableCount++];
                            LOG_INFO(
                                "Subtitles: {} ({}) styled by table {}.",
                                richBlock->GetName(),
                                richBlock->Class->GetName(),
                                table->GetName()
                            );
                        }
                        if (entry->RefreshedScale != scale) {
                            refreshTableStyles();
                            entry->RefreshedScale = scale;
                        }
                        return true;
                    }
                    static ULONGLONG lastUnresolvedLog = 0;
                    const ULONGLONG now = GetTickCount64();
                    if (now - lastUnresolvedLog > 5000) {
                        lastUnresolvedLog = now;
                        LOG_INFO(
                            "Subtitles: {} ({}) style not resolved yet (size {:.1f}, font {}, style class {}, table {}).",
                            richBlock->GetName(),
                            richBlock->Class->GetName(),
                            resolved.Font.Size,
                            resolved.Font.FontObject ? "set" : "null",
                            styleClass ? styleClass->GetName() : "none",
                            table ? table->GetName() : "none"
                        );
                    }
                    return false;
                }
                // A block first seen after its style class was already
                // scaled presents the scaled size as its current value; the
                // class registry still knows the shipped size. Without this,
                // widgets created while a scale is active compound to
                // scale^2.
                if (float knownStyleSize = KnownStyleOriginalSize(styleClass); knownStyleSize > 0.0f)
                    originalSize = knownStyleSize;
                // Compact on every add so a recycled object slot cannot
                // inherit a stale original size.
                int alive = 0;
                for (int i = 0; i < knownCount; ++i) {
                    if (IsUsableObject(knownBlocks[i].Block, knownBlocks[i].Index))
                        knownBlocks[alive++] = knownBlocks[i];
                }
                knownCount = alive;
                if (knownCount >= static_cast<int>(std::size(knownBlocks)))
                    return true; // fail safe: leave this block at its original size
                knownBlocks[knownCount++] = {richBlock, richBlock->Index, originalSize};
                LOG_INFO(
                    "Subtitles: Rich text {} ({}): base size {:.1f}, font {}.",
                    richBlock->GetName(),
                    richBlock->Class->GetName(),
                    originalSize,
                    resolved.Font.FontObject->GetName()
                );
            }

            if (!resolved.Font.FontObject) {
                // Known block whose transient style still is not resolved:
                // keep working through the serialized override if it renders.
                const SDK::FTextBlockStyle& overrideStyle = richBlock->DefaultTextStyleOverride;
                if (overrideStyle.Font.FontObject && overrideStyle.Font.Size > 0.0f) {
                    if (std::fabs(overrideStyle.Font.Size - originalSize * scale) >= 0.05f)
                        PushRichTextStyleSize(richBlock, overrideStyle, originalSize * scale);
                    return true;
                }
                return false; // never push a style that cannot render
            }

            // CommonUI rich blocks may re-derive their default style from a
            // style class; keep that class's defaults scaled so any
            // re-derivation comes out at the same size.
            if (styleClass)
                ScaleTextStyleDefaults(styleClass, scale);

            if (std::fabs(resolved.Font.Size - originalSize * scale) >= 0.05f)
                PushRichTextStyleSize(richBlock, resolved, originalSize * scale);
            return true;
        }

        // Walks a subtitle widget's tree (including nested user widgets) and
        // scales every text block it contains. Returns false while any
        // encountered block is not resolved yet.
        bool ScaleSubtitleTreeFonts(SDK::UWidget* widget, float scale)
        {
            if (!widget)
                return true;

            if (widget->IsA(SDK::UTextBlock::StaticClass()))
                return ScaleTextBlockFont(static_cast<SDK::UTextBlock*>(widget), scale);

            if (widget->IsA(SDK::URichTextBlock::StaticClass()))
                return ScaleRichTextBlockFont(static_cast<SDK::URichTextBlock*>(widget), scale);

            if (widget->IsA(SDK::UUserWidget::StaticClass())) {
                auto* userWidget = static_cast<SDK::UUserWidget*>(widget);
                if (userWidget->WidgetTree && userWidget->WidgetTree->RootWidget)
                    return ScaleSubtitleTreeFonts(userWidget->WidgetTree->RootWidget, scale);
                return true;
            }

            bool resolved = true;
            if (widget->IsA(SDK::UPanelWidget::StaticClass())) {
                auto* panel = static_cast<SDK::UPanelWidget*>(widget);
                for (SDK::UPanelSlot* slot : panel->Slots) {
                    if (slot)
                        resolved &= ScaleSubtitleTreeFonts(slot->Content, scale);
                }
            }
            return resolved;
        }

        // The exploration and cutscene subtitles ("telop") are pooled items
        // inside a conversation container. The container carries the placement
        // that has to move with the font, but it fires none of the matched
        // events itself, so it is reached from an item that does.
        SDK::UWidget* FindOwningTelopContainer(SDK::UWidget* widget)
        {
            if (ConversationContainerClassName.IsNone())
                return nullptr;

            SDK::UWidget* current = widget;
            for (int level = 0; level < 8 && current; ++level) {
                // Climb to the root of the widget tree this widget sits in.
                // Bounded: a parent chain that ever pointed back at itself
                // would otherwise hang the game thread.
                for (int hop = 0; hop < 32 && current->Slot && current->Slot->Parent; ++hop)
                    current = current->Slot->Parent;

                // A widget tree's outer is the user widget that owns it.
                SDK::UObject* tree = current->Outer;
                SDK::UObject* owner = tree ? tree->Outer : nullptr;
                if (!owner || !owner->IsA(SDK::UUserWidget::StaticClass()))
                    return nullptr;
                if (owner->IsA(ConversationContainerClassName))
                    return static_cast<SDK::UWidget*>(owner);

                current = static_cast<SDK::UWidget*>(owner);
            }
            return nullptr;
        }

        void ScaleTelopContainerLayout(SDK::UWidget* widget, float scale)
        {
            auto* container = static_cast<SDK::UAibouConversationContainerWidget*>(widget);

            static SDK::UWidget* loggedContainer = nullptr;
            if (loggedContainer != widget) {
                loggedContainer = widget;
                LOG_INFO(
                    "Subtitles: Telop container {} ({}): line height {}, max lines {}, container size {}x{}.",
                    widget->GetName(), widget->Class->GetName(),
                    container->LineHeight, container->MaxTextLine,
                    container->ContainerSize.X, container->ContainerSize.Y
                );
            }

            ScaleSubtitleLayout(widget, scale, container->ItemContainerSizeBox);
        }

        bool ScaleSubtitleWidget(SDK::UWidget* widget, float scale)
        {
            bool resolved = ScaleSubtitleTreeFonts(widget, scale);

            // A telop item carries no placement of its own; the container it
            // hangs in does, and it is reached from the item because it fires
            // none of the matched events itself.
            if (widget->IsA(ConversationItemClassName)) {
                if (auto* container = FindOwningTelopContainer(widget))
                    ScaleTelopContainerLayout(container, scale);
            }
            else if (widget->IsA(ConversationContainerClassName)) {
                ScaleTelopContainerLayout(widget, scale);
            }

            // The dialogue window exposes its text blocks as native members;
            // scale them directly so the fix cannot depend on how deeply the
            // Blueprint nests them (the per-block registry absorbs a second
            // visit through the tree walk). Members still unbound count as
            // unresolved so the maintenance sweep keeps retrying.
            if (widget->IsA(DialogueWidgetClassName)) {
                auto* dialogue = static_cast<SDK::UAibouDialogueWidget*>(widget);
                if (dialogue->Text_Dialogue)
                    resolved &= ScaleRichTextBlockFont(dialogue->Text_Dialogue, scale);
                else
                    resolved = false;
                if (dialogue->Text_Speaker)
                    resolved &= ScaleRichTextBlockFont(dialogue->Text_Speaker, scale);
                else
                    resolved = false;

                // The dialogue window's fixed extents and screen offset must
                // follow the font, or two lines at higher scales clip inside
                // the retainer boxes. The telop items are left alone: the
                // game manages their height itself (UpdateTelopHeight).
                ScaleSubtitleLayout(widget, scale);
            }
            return resolved;
        }

        void ApplySubtitleScale(SDK::UWidget* widget)
        {
            const float scale = Config::SubtitleScale.Get();
            const bool resolved = ScaleSubtitleWidget(widget, scale);
            // Track the widget even at scale 1.0: the dialogue window is a
            // long-lived widget that may never fire another matching event,
            // so a later F5 change can only reach it through the sweep.
            RegisterSubtitleWidget(widget, resolved || scale == 1.0f);

            // The telop container outlives the pooled items it shows, and it
            // fires no matched event of its own; registering it here (never
            // from inside the sweep, which iterates this registry) is what
            // lets an F5 change and the restore to 1.0 reach its placement.
            if (widget->IsA(ConversationItemClassName)) {
                if (auto* container = FindOwningTelopContainer(widget))
                    RegisterSubtitleWidget(container, true);
            }
            if (scale == 1.0f)
                return;

            static SDK::FName loggedClasses[4]{};
            static int loggedCount = 0;
            const SDK::FName className = widget->Class->Name;
            for (int i = 0; i < loggedCount; ++i) {
                if (loggedClasses[i] == className)
                    return;
            }
            if (loggedCount >= static_cast<int>(std::size(loggedClasses)))
                return;
            loggedClasses[loggedCount++] = className;
            LOG_INFO("Subtitles: Applied font scale {:.2f} to {} ({}).", scale, widget->GetName(), widget->Class->GetName());
        }

        // One-shot diagnostics for a subtitle widget that refuses to resolve:
        // dumps its widget tree and every live rich text block with its full
        // object path, to identify which widget actually renders the visible
        // dialogue text.
        void DumpSubtitleTree(SDK::UWidget* widget, int depth, int& lines)
        {
            if (!widget || lines >= 96)
                return;
            ++lines;
            std::string details;
            if (widget->IsA(SDK::URichTextBlock::StaticClass())) {
                auto* block = static_cast<SDK::URichTextBlock*>(widget);
                details = std::format(
                    " [size {:.1f}, font {}, table {}, override {} (size {:.1f}, font {}), decorators {}/{}]",
                    block->DefaultTextStyle.Font.Size,
                    block->DefaultTextStyle.Font.FontObject ? block->DefaultTextStyle.Font.FontObject->GetName() : "null",
                    block->TextStyleSet ? block->TextStyleSet->GetName() : "none",
                    block->bOverrideDefaultStyle ? "on" : "off",
                    block->DefaultTextStyleOverride.Font.Size,
                    block->DefaultTextStyleOverride.Font.FontObject ? block->DefaultTextStyleOverride.Font.FontObject->GetName() : "null",
                    block->DecoratorClasses.Num(),
                    block->InstanceDecorators.Num()
                );
            }
            else if (widget->IsA(SDK::UTextBlock::StaticClass())) {
                auto* block = static_cast<SDK::UTextBlock*>(widget);
                details = std::format(
                    " [size {:.1f}, font {}]",
                    block->Font.Size,
                    block->Font.FontObject ? block->Font.FontObject->GetName() : "null"
                );
            }
            LOG_INFO("Subtitles[tree]: {}{} ({}){}", std::string(static_cast<size_t>(depth) * 2, ' '), widget->GetName(), widget->Class->GetName(), details);

            if (widget->IsA(SDK::UUserWidget::StaticClass())) {
                auto* userWidget = static_cast<SDK::UUserWidget*>(widget);
                if (userWidget->WidgetTree && userWidget->WidgetTree->RootWidget)
                    DumpSubtitleTree(userWidget->WidgetTree->RootWidget, depth + 1, lines);
                return;
            }
            if (widget->IsA(SDK::UPanelWidget::StaticClass())) {
                auto* panel = static_cast<SDK::UPanelWidget*>(widget);
                for (SDK::UPanelSlot* slot : panel->Slots) {
                    if (slot)
                        DumpSubtitleTree(slot->Content, depth + 1, lines);
                }
            }
        }

        void DumpLiveRichTextBlocks()
        {
            constexpr auto destroyedFlags = SDK::EObjectFlags::BeginDestroyed | SDK::EObjectFlags::FinishDestroyed;
            const int num = SDK::UObject::GObjects->Num();
            int logged = 0;
            for (int i = 0; i < num && logged < 48; ++i) {
                SDK::UObject* object = SDK::UObject::GObjects->GetByIndex(i);
                if (!object || !object->Class)
                    continue;
                // Skip class defaults and asset templates; only live widget
                // instances say anything about what is on screen.
                if (object->Flags
                    & (destroyedFlags | SDK::EObjectFlags::ClassDefaultObject | SDK::EObjectFlags::ArchetypeObject))
                    continue;
                if (!object->IsA(SDK::URichTextBlock::StaticClass()))
                    continue;
                auto* block = static_cast<SDK::URichTextBlock*>(object);
                LOG_INFO(
                    "Subtitles[scan]: {} [size {:.1f}, font {}, table {}, override {} (size {:.1f}, font {})]",
                    object->GetFullName(),
                    block->DefaultTextStyle.Font.Size,
                    block->DefaultTextStyle.Font.FontObject ? block->DefaultTextStyle.Font.FontObject->GetName() : "null",
                    block->TextStyleSet ? block->TextStyleSet->GetName() : "none",
                    block->bOverrideDefaultStyle ? "on" : "off",
                    block->DefaultTextStyleOverride.Font.Size,
                    block->DefaultTextStyleOverride.Font.FontObject ? block->DefaultTextStyleOverride.Font.FontObject->GetName() : "null"
                );
                ++logged;
            }
            LOG_INFO("Subtitles[scan]: {} live rich text blocks listed.", logged);
        }

        // Re-applies the scale outside the subtitle trigger events: retries
        // widgets whose styles were not resolved yet, picks up F5 changes for
        // widgets that fire no further events, and restores everything -
        // including the shared style class defaults - when the scale returns
        // to 1.0, no matter which widget triggered the change. Runs from the
        // ProcessEvent hook, gated to widget events (game thread) and
        // throttled.
        void MaintainSubtitleScale(const SDK::UObject* context)
        {
            if (KnownSubtitleWidgetCount == 0)
                return;

            // This runs on every ProcessEvent call in the game; the steady
            // state must get out on these two compares alone.
            const float scale = Config::SubtitleScale.Get();
            if (scale == AppliedSubtitleScale
                && (scale == 1.0f || UnresolvedSubtitleWidgetCount == 0))
                return;

            const ULONGLONG now = GetTickCount64();
            if (LastSubtitleMaintenance != 0 && now - LastSubtitleMaintenance < 250)
                return;
            // Widgets must only be touched from the game thread. UMG widgets
            // receive their events there, and so does the mod's own camera
            // modifier, whose per-frame Blueprint event keeps the sweep
            // running during dialogue and cutscene scenes where no other
            // widget may fire an event at all.
            if (!context)
                return;
            if (!(CameraModifier && context == CameraModifier)
                && !context->IsA(SDK::UUserWidget::StaticClass()))
                return;
            LastSubtitleMaintenance = now;

            int alive = 0;
            for (int i = 0; i < KnownSubtitleWidgetCount; ++i) {
                if (IsUsableObject(KnownSubtitleWidgets[i].Widget, KnownSubtitleWidgets[i].Index))
                    KnownSubtitleWidgets[alive++] = KnownSubtitleWidgets[i];
            }
            KnownSubtitleWidgetCount = alive;

            for (int i = 0; i < KnownSubtitleWidgetCount; ++i) {
                KnownSubtitleWidgets[i].Resolved =
                    ScaleSubtitleWidget(KnownSubtitleWidgets[i].Widget, scale) || scale == 1.0f;
            }
            RecountUnresolvedSubtitleWidgets();
            if (scale == 1.0f) {
                RestoreKnownTextStyles();
                RestoreKnownStyleRows();
            }
            AppliedSubtitleScale = scale;

            // A widget that stays unresolved across ~3 s of retries needs
            // asset-level insight: dump diagnostics once per session.
            static int unresolvedSweeps = 0;
            static bool dumped = false;
            if (scale != 1.0f && !dumped) {
                bool anyUnresolved = false;
                for (int i = 0; i < KnownSubtitleWidgetCount && !anyUnresolved; ++i)
                    anyUnresolved = !KnownSubtitleWidgets[i].Resolved;
                if (anyUnresolved && ++unresolvedSweeps >= 12) {
                    dumped = true;
                    int lines = 0;
                    for (int i = 0; i < KnownSubtitleWidgetCount; ++i) {
                        if (!KnownSubtitleWidgets[i].Resolved)
                            DumpSubtitleTree(KnownSubtitleWidgets[i].Widget, 0, lines);
                    }
                    DumpLiveRichTextBlocks();
                }
            }
        }

        bool IsSwapTargetGauge(const SDK::UObject* object)
        {
            return object->IsA(EnemyHealthGaugeClassName)
                || object->IsA(BossHealthGaugeClassName);
        }


        void CaptureGaugeDonor(const SDK::UObject* object)
        {
            if (IsUsableObjectOfClass(GaugeDonorMaterial, GaugeDonorMaterialIndex, SDK::UMaterialInterface::StaticClass()))
                return;

            const auto* widget = static_cast<const SDK::UAibouHudHealthWidget*>(object);
            auto* gauge = widget->Gauge;
            auto* resource = gauge ? gauge->Brush.ResourceObject : nullptr;
            if (!resource)
                return;

            // At construct the brush still holds the material asset; after the
            // first update it holds the dynamic instance, whose parent is the
            // asset we want. Brushes can also hold plain textures - only a
            // material is a usable donor.
            SDK::UObject* donor = resource;
            if (resource->IsA(SDK::UMaterialInstanceDynamic::StaticClass()))
                donor = static_cast<SDK::UMaterialInstanceDynamic*>(resource)->Parent;
            if (!donor || !donor->IsA(SDK::UMaterialInterface::StaticClass()))
                return;

            GaugeDonorMaterial = static_cast<SDK::UMaterialInterface*>(donor);
            GaugeDonorMaterialIndex = GaugeDonorMaterial->Index;

            LOG_INFO("Enemy Gauge Fix: Captured donor material {}.", GaugeDonorMaterial->GetName());
            LogMaterialChain("buddy (working)", GaugeDonorMaterial);
        }

        struct GaugeSwapStyle
        {
            SDK::FLinearColor Body;
            SDK::FLinearColor Diff;
            SDK::FLinearColor NoiseBase;
            SDK::FLinearColor NoiseSecondary;
            float ScaleX;
            float ScaleY;
        };

        void RegisterSwappedGauge(SDK::UMaterialInstanceDynamic* material, const SDK::FLinearColor& diffColor)
        {
            for (int i = 0; i < SwappedGaugeCount; ++i) {
                if (SwappedGauges[i].Material == material)
                    return;
            }

            if (SwappedGaugeCount >= static_cast<int>(std::size(SwappedGauges))) {
                // Compact dead entries (gauges are transient widgets).
                int alive = 0;
                for (int i = 0; i < SwappedGaugeCount; ++i) {
                    if (IsUsableObject(SwappedGauges[i].Material, SwappedGauges[i].Index))
                        SwappedGauges[alive++] = SwappedGauges[i];
                }
                SwappedGaugeCount = alive;
                if (SwappedGaugeCount >= static_cast<int>(std::size(SwappedGauges)))
                    return;
            }

            SwappedGauges[SwappedGaugeCount++] = {material, material->Index, 0.0f, -1.0f, false, diffColor};
        }

        // Keeps the preview baseline in sync when the game applies real damage.
        void UpdateRegisteredGaugeFill(SDK::UImage* gauge, float fill)
        {
            auto* resource = gauge ? gauge->Brush.ResourceObject : nullptr;
            if (!resource)
                return;
            for (int i = 0; i < SwappedGaugeCount; ++i) {
                if (SwappedGauges[i].Material == resource) {
                    SwappedGauges[i].GameFillrate = fill;
                    return;
                }
            }
        }

        // Reads a scalar parameter straight from the dynamic instance's
        // override array. K2_GetScalarParameterValue would dispatch through
        // ProcessEvent (re-entering the mod's own hook) on every read at the
        // input-poll rate; the game writes these parameters onto the instance
        // itself, so the override array is authoritative here. Returns
        // fallback while the game has not written the parameter yet.
        float ReadOverriddenScalar(const SDK::UMaterialInstanceDynamic* material, const SDK::FName& name, float fallback)
        {
            for (const auto& scalar : material->ScalarParameterValues) {
                if (scalar.ParameterInfo.Name == name)
                    return scalar.ParameterValue;
            }
            return fallback;
        }

        // The game keeps writing its damage prediction (aiming with the bow)
        // to PredictionRatio, which the donor graph does not know. Render the
        // preview through the donor's diff layer instead: drop the solid fill
        // to the post-hit value and show the would-be loss as a full-height
        // bright segment. Called from the input poll.
        void UpdateGaugePredictions()
        {
            if (!Config::FixEnemyGauge || SwappedGaugeCount == 0)
                return;

            for (int i = 0; i < SwappedGaugeCount; ++i) {
                auto& entry = SwappedGauges[i];
                if (!IsUsableObject(entry.Material, entry.Index))
                    continue;

                const float prediction = ReadOverriddenScalar(entry.Material, PredictionRatioParamName, 0.0f);
                if (prediction <= 0.0f) {
                    if (entry.PreviewActive) {
                        entry.PreviewActive = false;
                        entry.LastPrediction = 0.0f;
                        entry.Material->SetScalarParameterValue(FillrateParamName, entry.GameFillrate);
                        entry.Material->SetScalarParameterValue(DiffFillrateParamName, entry.GameFillrate);
                        entry.Material->SetVectorParameterValue(DiffGaugeBodyColorParamName, entry.DiffColor);
                    }
                    else {
                        // Track the authoritative fill while not previewing.
                        entry.GameFillrate = ReadOverriddenScalar(entry.Material, FillrateParamName, entry.GameFillrate);
                    }
                    continue;
                }

                if (entry.PreviewActive && prediction == entry.LastPrediction)
                    continue;
                entry.LastPrediction = prediction;
                entry.PreviewActive = true;
                if (entry.GameFillrate < 0.0f)
                    entry.GameFillrate = ReadOverriddenScalar(entry.Material, FillrateParamName, 0.0f);

                const float previewFill = entry.GameFillrate - prediction > 0.0f
                    ? entry.GameFillrate - prediction
                    : 0.0f;
                entry.Material->SetVectorParameterValue(DiffGaugeBodyColorParamName, SDK::FLinearColor{1.0f, 0.90f, 0.35f, 1.0f});
                entry.Material->SetScalarParameterValue(DiffFillrateParamName, entry.GameFillrate);
                entry.Material->SetScalarParameterValue(FillrateParamName, previewFill);
            }
        }

        // The enemy status gauge materials map their fill through view
        // coordinates and break above ~2560x1440 (the fill shrinks, shifts,
        // or vanishes - a game bug). Re-base those gauges onto the
        // resolution-safe material of the buddy gauge; when the swap happens
        // at construct time, the game builds its dynamic instance on top of
        // the donor and drives all parameters itself.
        void SwapGaugeMaterial(
            SDK::UObject* object,
            SDK::UImage* gauge,
            const GaugeSwapStyle& style,
            bool applyValues,
            float fillRate,
            float diffFillRate)
        {
            // The original material is healthy at common resolutions.
            if (Screen::ResX <= 2560 && Screen::ResY <= 1440)
                return;
            if (!IsUsableObjectOfClass(GaugeDonorMaterial, GaugeDonorMaterialIndex, SDK::UMaterialInterface::StaticClass()))
                return;
            if (!gauge)
                return;

            // Once swapped, the widget's own update events fetch the brush
            // instance via GetDynamicMaterial and drive Fillrate/DiffFillrate
            // themselves - no mirroring wanted (it would stomp the game's
            // easing logic). Style (colors, fit) is reapplied every time so
            // the INI values remain F5-tunable.
            auto* resource = gauge->Brush.ResourceObject;
            const bool alreadySwapped = resource
                && resource->IsA(SDK::UMaterialInstanceDynamic::StaticClass())
                && static_cast<SDK::UMaterialInstanceDynamic*>(resource)->Parent == GaugeDonorMaterial;

            SDK::UMaterialInstanceDynamic* material = nullptr;
            if (alreadySwapped) {
                material = static_cast<SDK::UMaterialInstanceDynamic*>(resource);
            }
            else {
                // One-shot comparison log of the broken original chain before
                // it is replaced.
                static bool originalChainLogged = false;
                if (!originalChainLogged && resource) {
                    originalChainLogged = true;
                    LogMaterialChain("enemy (broken, pre-swap)", resource);
                }

                gauge->SetBrushFromMaterial(GaugeDonorMaterial);
                material = gauge->GetDynamicMaterial();
                if (!material)
                    return;

                // Only a swap that happens mid-update (gauge existed before
                // the donor was captured) seeds the current values; from the
                // next update on the game drives them.
                if (applyValues) {
                    material->SetScalarParameterValue(FillrateParamName, fillRate);
                    material->SetScalarParameterValue(DiffFillrateParamName, diffFillRate);
                }

                static SDK::FName loggedClasses[8]{};
                static int loggedCount = 0;
                const SDK::FName className = object->Class->Name;
                bool seen = false;
                for (int i = 0; i < loggedCount; ++i) {
                    if (loggedClasses[i] == className) {
                        seen = true;
                        break;
                    }
                }
                if (!seen) {
                    if (loggedCount < 8)
                        loggedClasses[loggedCount++] = className;
                    LOG_INFO(
                        "Enemy Gauge Fix: Swapped gauge material of {} ({}).",
                        object->GetName(),
                        object->Class->GetName()
                    );
                }
            }

            RegisterSwappedGauge(material, style.Diff);

            // Recolor: the donor renders the buddy blue. Confirmed parameter
            // set of MIF_UI_HUD_BuddyHealthGauge_01: GaugeBodyColor (the blue
            // body), DiffGaugeBodyColor (damage diff), and two noise overlay
            // colors. The noise layers multiply into the fill - zeroing them
            // blacks the bar out - so they keep their original brightness and
            // alpha, only tinted toward the target color.
            material->SetVectorParameterValue(GaugeBodyColorParamName, style.Body);
            material->SetVectorParameterValue(DiffGaugeBodyColorParamName, style.Diff);
            material->SetVectorParameterValue(NoiseBaseColorParamName, style.NoiseBase);
            material->SetVectorParameterValue(NoiseSecondaryColorParamName, style.NoiseSecondary);

            // Fit: squeeze the fill visual into the gauge frame; tunable via
            // the INI and reapplied on every update for live F5 tuning.
            gauge->SetRenderTransformPivot(SDK::FVector2D(0.5, 0.5));
            gauge->SetRenderScale(SDK::FVector2D(
                static_cast<double>(style.ScaleX),
                static_cast<double>(style.ScaleY)
            ));
        }

        GaugeSwapStyle HealthGaugeStyle(bool isBossGauge)
        {
            return {
                .Body = {0.78f, 0.09f, 0.07f, 1.0f},
                .Diff = {1.0f, 0.30f, 0.23f, 1.0f},
                .NoiseBase = {0.29f, 0.10f, 0.08f, 0.30f},
                .NoiseSecondary = {0.20f, 0.08f, 0.06f, 0.40f},
                .ScaleX = isBossGauge ? Config::BossFillScaleX.Get() : Config::GaugeFillScaleX.Get(),
                .ScaleY = isBossGauge ? Config::BossFillScaleY.Get() : Config::GaugeFillScaleY.Get(),
            };
        }

        GaugeSwapStyle StaggerGaugeStyle()
        {
            return {
                .Body = {0.82f, 0.60f, 0.07f, 1.0f},
                .Diff = {1.0f, 0.85f, 0.30f, 1.0f},
                .NoiseBase = {0.30f, 0.24f, 0.06f, 0.30f},
                .NoiseSecondary = {0.22f, 0.18f, 0.05f, 0.40f},
                .ScaleX = Config::StaggerFillScaleX.Get(),
                .ScaleY = Config::StaggerFillScaleY.Get(),
            };
        }

        void HookedProcessEvent(const SDK::UObject* context, SDK::UFunction* function, void* params)
        {
            using ProcessEventFn = void (*)(const SDK::UObject*, SDK::UFunction*, void*);

            // This runs for every ProcessEvent call in the game. The FName
            // comparison comes first because it is the most selective check and
            // costs only two integer compares.
            if (context && function) {
                if (function->Name == KuRadialBlurStartName
                    && Config::DisableKuAttackRadialBlur
                    && context->IsA(KuRadialBlurClassName)) {
                    LOG_INFO("Ku Attack Effects: Suppressed ultrawide-incompatible radial blur {}.", context->GetName());
                    return;
                }

                if (function->Name == FinisherBlurStartName
                    && Config::DisableFinisherConcentrationBlur
                    && context->IsA(FinisherBlurClassName)
                    && (LastCameraProfile == CameraProfile::Finisher || IsFinisherAbilityActive())) {
                    LOG_INFO(
                        "Finisher Effects: Suppressed ultrawide-incompatible concentration blur {}.",
                        context->GetName()
                    );
                    return;
                }
            }

            ProcessEventHook.original<ProcessEventFn>()(context, function, params);

            // After the widget's own Construct logic so the swap wins. A swap
            // at construct time lets the game build its dynamic material on
            // top of the donor and drive every parameter itself.
            if (context && function
                && function->Name == WidgetConstructName
                && Config::FixEnemyGauge) {
                if (context->IsA(HealthWidgetClassName)) {
                    if (context->IsA(BuddyHealthGaugeClassName)) {
                        CaptureGaugeDonor(context);
                    }
                    else if (IsSwapTargetGauge(context)) {
                        auto* widget = static_cast<SDK::UAibouHudHealthWidget*>(const_cast<SDK::UObject*>(context));
                        SwapGaugeMaterial(
                            widget,
                            widget->Gauge,
                            HealthGaugeStyle(context->IsA(BossHealthGaugeClassName)),
                            false, 0.0f, 0.0f
                        );
                    }
                }
                else if (context->IsA(StaggerWidgetClassName)) {
                    auto* widget = static_cast<SDK::UAibouStatusStaggerGaugeWidget*>(const_cast<SDK::UObject*>(context));
                    SwapGaugeMaterial(widget, widget->Gauge, StaggerGaugeStyle(), false, 0.0f, 0.0f);
                }
            }

            // Subtitle scaling. Construct covers freshly created widgets; the
            // per-line events (telop start, dialogue play) cover pooled
            // conversation items that skip Construct on reuse and pick up
            // F5-changed values on the next spoken line.
            if (context && function
                && (function->Name == WidgetConstructName
                    || function->Name == TelopStartEventName
                    || function->Name == DialoguePlayEventName)
                && (context->IsA(ConversationItemClassName)
                    || context->IsA(ConversationContainerClassName)
                    || context->IsA(DialogueWidgetClassName))) {
                ApplySubtitleScale(static_cast<SDK::UWidget*>(const_cast<SDK::UObject*>(context)));
            }
            MaintainSubtitleScale(context);

            if (context && function
                && params
                && Config::FixEnemyGauge) {
                struct UpdateParams
                {
                    float NormalizedOldValue;
                    float NormalizedNewValue;
                    bool FlagA;
                    bool FlagB;
                };

                if (function->Name == HealthUpdateEventName
                    && context->IsA(HealthWidgetClassName)) {
                    if (context->IsA(BuddyHealthGaugeClassName)) {
                        CaptureGaugeDonor(context);
                    }
                    else if (IsSwapTargetGauge(context)) {
                        const auto* update = static_cast<const UpdateParams*>(params);
                        auto* widget = static_cast<SDK::UAibouHudHealthWidget*>(const_cast<SDK::UObject*>(context));
                        SwapGaugeMaterial(
                            widget,
                            widget->Gauge,
                            HealthGaugeStyle(context->IsA(BossHealthGaugeClassName)),
                            true,
                            update->NormalizedNewValue,
                            update->NormalizedOldValue
                        );
                        UpdateRegisteredGaugeFill(widget->Gauge, update->NormalizedNewValue);
                    }
                }
                else if (function->Name == StaggerUpdateEventName
                    && context->IsA(StaggerWidgetClassName)) {
                    const auto* update = static_cast<const UpdateParams*>(params);
                    auto* widget = static_cast<SDK::UAibouStatusStaggerGaugeWidget*>(const_cast<SDK::UObject*>(context));
                    SwapGaugeMaterial(
                        widget,
                        widget->Gauge,
                        StaggerGaugeStyle(),
                        true,
                        update->NormalizedNewValue,
                        update->NormalizedOldValue
                    );
                    UpdateRegisteredGaugeFill(widget->Gauge, update->NormalizedNewValue);
                }
            }

            if (context == CameraModifier && function == BlueprintModifyCameraFunction && params)
                ApplyModifierOutput(*static_cast<BlueprintModifyCameraParams*>(params));
        }

        bool EnsureProcessEventHook()
        {
            if (ProcessEventHook)
                return true;
            if (!SDK::Offsets::ProcessEvent)
                return false;

            auto* address = reinterpret_cast<std::uint8_t*>(GetModuleHandle(nullptr)) + SDK::Offsets::ProcessEvent;
            ProcessEventHook = safetyhook::create_inline(address, HookedProcessEvent);
            if (!ProcessEventHook) {
                LOG_ERROR("Camera Adjustments: Failed to hook ProcessEvent for the native camera modifier.");
                return false;
            }

            LOG_INFO("Camera Adjustments: Installed shared native event hook.");
            return true;
        }

        void ResolveCameraEffectNames()
        {
            if (EffectNamesResolved)
                return;

            const ULONGLONG now = GetTickCount64();
            if (LastEffectNameResolve != 0 && now - LastEffectNameResolve < EffectSearchIntervalMs)
                return;
            LastEffectNameResolve = now;

            // FName pool lookups through the game's own name system. Unlike the
            // Blueprint StaticClass()/GetFunction() lookups this replaced, these
            // never scan the object array and work before the effect assets load.
            KuRadialBlurClassName = SDK::UFXC_ACT_Bloom_RingRadialBlur_01_C::StaticName();
            KuRadialBlurStartName = SDK::BasicFilesImplUtils::StringToName(L"EV_PER_Start_Blur");
            FinisherBlurClassName = SDK::UFXC_ACT_PLY001_InConcentration_01_C::StaticName();
            FinisherBlurStartName = SDK::BasicFilesImplUtils::StringToName(L"EV_PER_Start");
            WidgetConstructName = SDK::BasicFilesImplUtils::StringToName(L"Construct");
            HealthWidgetClassName = SDK::UAibouHudHealthWidget::StaticName();
            HealthUpdateEventName = SDK::BasicFilesImplUtils::StringToName(L"OnUpdateHealthValue");
            BuddyHealthGaugeClassName = SDK::BasicFilesImplUtils::StringToName(L"WBP_BuddyHealthGauge_C");
            EnemyHealthGaugeClassName = SDK::BasicFilesImplUtils::StringToName(L"WBP_EnemyHealthGauge_C");
            BossHealthGaugeClassName = SDK::UWBP_BossHealthGauge_C::StaticName();
            StaggerWidgetClassName = SDK::UAibouStatusStaggerGaugeWidget::StaticName();
            StaggerUpdateEventName = SDK::BasicFilesImplUtils::StringToName(L"OnUpdateStaggerValue");
            ConversationItemClassName = SDK::UAibouConversationItemWidget::StaticName();
            ConversationContainerClassName = SDK::UAibouConversationContainerWidget::StaticName();
            DialogueWidgetClassName = SDK::UAibouDialogueWidget::StaticName();
            TelopStartEventName = SDK::BasicFilesImplUtils::StringToName(L"PlayStartTelop");
            DialoguePlayEventName = SDK::BasicFilesImplUtils::StringToName(L"BP_OnPlayDialogue");
            RichTextStyleRowStructName = SDK::BasicFilesImplUtils::StringToName(L"RichTextStyleRow");
            FillrateParamName = SDK::BasicFilesImplUtils::StringToName(L"Fillrate");
            DiffFillrateParamName = SDK::BasicFilesImplUtils::StringToName(L"DiffFillrate");
            DiffGaugeBodyColorParamName = SDK::BasicFilesImplUtils::StringToName(L"DiffGaugeBodyColor");
            GaugeBodyColorParamName = SDK::BasicFilesImplUtils::StringToName(L"GaugeBodyColor");
            NoiseBaseColorParamName = SDK::BasicFilesImplUtils::StringToName(L"NoiseBaseColor");
            NoiseSecondaryColorParamName = SDK::BasicFilesImplUtils::StringToName(L"NoiseSecondaryColor");
            PredictionRatioParamName = SDK::BasicFilesImplUtils::StringToName(L"PredictionRatio");

            EffectNamesResolved = !KuRadialBlurClassName.IsNone()
                && !KuRadialBlurStartName.IsNone()
                && !FinisherBlurClassName.IsNone()
                && !FinisherBlurStartName.IsNone()
                && !WidgetConstructName.IsNone()
                && !HealthWidgetClassName.IsNone()
                && !HealthUpdateEventName.IsNone()
                && !BuddyHealthGaugeClassName.IsNone()
                && !EnemyHealthGaugeClassName.IsNone()
                && !BossHealthGaugeClassName.IsNone()
                && !FillrateParamName.IsNone()
                && !DiffFillrateParamName.IsNone()
                && !DiffGaugeBodyColorParamName.IsNone();
            if (EffectNamesResolved)
                LOG_INFO("Camera Effects: Event match names resolved.");
            else
                LOG_WARN("Camera Effects: Event match names were not resolved; retrying.");
        }

        bool BeginFreezeSlomo(SDK::UAibouSlomoSubsystem* subsystem, SDK::FAibouSlomoHandle& handle)
        {
            struct Params
            {
                SDK::FAibouSlomoHandle Handle{};
                float Rate = 0.0f;
                int32_t Priority = 0;
            };
            static_assert(sizeof(Params) == 0x10);

            static SDK::UFunction* function = nullptr;
            if (!function && subsystem && subsystem->Class) {
                function = subsystem->Class->GetFunction("AibouSlomoSubsystem", "Begin");
            }
            if (!function)
                return false;

            Params params{
                .Rate = FreezeTimeDilation,
                .Priority = FreezeSlomoPriority,
            };
            const auto flags = function->FunctionFlags;
            function->FunctionFlags |= 0x400;
            subsystem->ProcessEvent(function, &params);
            function->FunctionFlags = flags;
            handle = params.Handle;
            return handle.Handle != 0;
        }

        bool EndFreezeSlomo(SDK::UAibouSlomoSubsystem* subsystem, const SDK::FAibouSlomoHandle& handle)
        {
            struct Params
            {
                SDK::FAibouSlomoHandle Handle{};
            };
            static_assert(sizeof(Params) == 0x8);

            static SDK::UFunction* function = nullptr;
            if (!function && subsystem && subsystem->Class) {
                function = subsystem->Class->GetFunction("AibouSlomoSubsystem", "End");
            }
            if (!function)
                return false;

            Params params{.Handle = handle};
            const auto flags = function->FunctionFlags;
            function->FunctionFlags |= 0x400;
            subsystem->ProcessEvent(function, &params);
            function->FunctionFlags = flags;
            return true;
        }

        std::optional<float> GetCurrentSlomoRate(SDK::UAibouSlomoSubsystem* subsystem)
        {
            struct Params
            {
                float ReturnValue = 0.0f;
            };
            static_assert(sizeof(Params) == 0x4);

            static SDK::UFunction* function = nullptr;
            if (!function && subsystem && subsystem->Class) {
                function = subsystem->Class->GetFunction("AibouSlomoSubsystem", "GetCurrentSlomoRate");
            }
            if (!function)
                return std::nullopt;

            Params params{};
            const auto flags = function->FunctionFlags;
            function->FunctionFlags |= 0x400;
            subsystem->ProcessEvent(function, &params);
            function->FunctionFlags = flags;
            return params.ReturnValue;
        }

        void EnsureCameraModifier()
        {
            if (IsUsableCameraModifier() || ModifierCreationFailed)
                return;
            if (!EnsureProcessEventHook() || !IsUsableCameraManager())
                return;

            BlueprintModifyCameraFunction = SDK::UCameraModifier::StaticClass()->GetFunction(
                "CameraModifier",
                "BlueprintModifyCamera"
            );
            if (!BlueprintModifyCameraFunction) {
                ModifierCreationFailed = true;
                LOG_ERROR("Camera Adjustments: Could not find BlueprintModifyCamera.");
                return;
            }

            CameraModifier = PlayerCameraManager->AddNewCameraModifier(SDK::UCameraModifier::StaticClass());
            if (!CameraModifier) {
                ModifierCreationFailed = true;
                CameraModifierIndex = -1;
                LOG_ERROR("Camera Adjustments: Failed to create the native camera modifier.");
                return;
            }

            CameraModifierIndex = CameraModifier->Index;
            ModifierEventSeen = false;
            LOG_INFO("Camera Adjustments: Created camera modifier {}.", CameraModifierIndex);
        }

        // One-shot dump of the engine's input settings plus a transition log of
        // the process's raw-input mouse registration. Unreal registers the
        // mouse for raw input only while the viewport captures it, so a
        // registration that appears during gameplay proves the game reads
        // WM_INPUT deltas (raw input) instead of legacy WM_MOUSEMOVE.
        ULONGLONG LastRawInputPoll = 0;
        int LastRawInputMouseState = -1;
        bool InputSettingsLogged = false;

        void LogInputDiagnostics()
        {
            const ULONGLONG now = GetTickCount64();
            if (LastRawInputPoll != 0 && now - LastRawInputPoll < 500)
                return;
            LastRawInputPoll = now;

            if (!InputSettingsLogged) {
                if (const auto* inputSettings = SDK::UInputSettings::GetDefaultObj()) {
                    InputSettingsLogged = true;
                    LOG_INFO(
                        "Input Diagnostics: InputSettings: MouseSmoothing={}, FOVScaling={} (FOVScale={:.5f}), "
                        "CaptureMouseOnLaunch={}, ViewportCaptureMode={}, ViewportLockMode={}.",
                        inputSettings->bEnableMouseSmoothing != 0,
                        inputSettings->bEnableFOVScaling != 0,
                        inputSettings->FOVScale,
                        inputSettings->bCaptureMouseOnLaunch != 0,
                        static_cast<int>(inputSettings->DefaultViewportMouseCaptureMode),
                        static_cast<int>(inputSettings->DefaultViewportMouseLockMode)
                    );
                }
            }

            RAWINPUTDEVICE devices[16]{};
            UINT deviceCount = static_cast<UINT>(std::size(devices));
            const UINT result = GetRegisteredRawInputDevices(devices, &deviceCount, sizeof(RAWINPUTDEVICE));
            if (result == static_cast<UINT>(-1))
                return; // more than 16 registrations or an API error; skip this poll

            int mouseState = 0;
            DWORD mouseFlags = 0;
            for (UINT i = 0; i < result; ++i) {
                // HID usage page 0x01 (Generic Desktop), usage 0x02 (Mouse).
                if (devices[i].usUsagePage == 0x01 && devices[i].usUsage == 0x02) {
                    mouseState = 1;
                    mouseFlags = devices[i].dwFlags;
                    break;
                }
            }

            if (mouseState == LastRawInputMouseState)
                return;
            LastRawInputMouseState = mouseState;
            if (mouseState == 1) {
                LOG_INFO(
                    "Input Diagnostics: Raw input mouse registration is ACTIVE (flags=0x{:X}); "
                    "the game reads raw WM_INPUT mouse deltas.",
                    mouseFlags
                );
            }
            else {
                LOG_INFO(
                    "Input Diagnostics: No raw input mouse registration; "
                    "the game is currently using legacy mouse input."
                );
            }
        }

        bool IsGameWindowForeground()
        {
            // Through Focus: with the background-behaviour option enabled the
            // game is handed its own window while it is in the background, and
            // the hotkeys must keep seeing the real state.
            return Focus::IsGameWindowForeground();
        }

        bool WasPressed(int virtualKey, bool& wasDown)
        {
            const bool isDown = (GetAsyncKeyState(virtualKey) & 0x8000) != 0;
            const bool pressed = isDown && !wasDown;
            wasDown = isDown;
            return pressed;
        }

        void ClearHotkeyState()
        {
            F6WasDown = F7WasDown = F8WasDown = F9WasDown = F10WasDown = false;
            Numpad2WasDown = Numpad4WasDown = Numpad6WasDown = Numpad8WasDown = false;
            ArrowLeftWasDown = ArrowRightWasDown = ArrowUpWasDown = ArrowDownWasDown = false;
        }

        void LogSettings(std::string_view reason)
        {
            LOG_INFO(
                "Camera Adjustments ({}): FOV {:+.2f} | Distance {:+.2f} | Position X {:+.3f}, Y {:+.3f}",
                reason,
                RuntimeSettings.FOVOffset,
                RuntimeSettings.DistanceOffset,
                RuntimeSettings.HorizontalOffset,
                RuntimeSettings.VerticalOffset
            );
        }

        void LogProfileSettings(
            std::string_view profile,
            const Settings& settings,
            bool useGameplayValues,
            std::string_view reason
        )
        {
            if (useGameplayValues) {
                LOG_INFO("{} Camera Adjustments ({}): Using current gameplay values.", profile, reason);
                return;
            }

            LOG_INFO(
                "{} Camera Adjustments ({}): FOV {:+.2f} | Distance {:+.2f} | Position X {:+.3f}, Y {:+.3f}",
                profile,
                reason,
                settings.FOVOffset,
                settings.DistanceOffset,
                settings.HorizontalOffset,
                settings.VerticalOffset
            );
        }

        void LoadSettingsFromConfig(std::string_view reason)
        {
            InitialSettings = {
                .FOVOffset = Config::CameraFOVOffset.Get(),
                .DistanceOffset = Config::CameraDistanceOffset.Get(),
                .HorizontalOffset = Config::CameraHorizontalOffset.Get(),
                .VerticalOffset = Config::CameraVerticalOffset.Get(),
            };
            RuntimeSettings = InitialSettings;
            InitialCombatSettings = {
                .FOVOffset = Config::CombatFOVOffset.Get(),
                .DistanceOffset = Config::CombatDistanceOffset.Get(),
                .HorizontalOffset = Config::CombatHorizontalOffset.Get(),
                .VerticalOffset = Config::CombatVerticalOffset.Get(),
            };
            CombatSettings = InitialCombatSettings;
            InitialCombatUseGameplayValues = Config::CombatUseGameplayValues.Get();
            CombatUseGameplayValues = InitialCombatUseGameplayValues;
            InitialVehicleSettings = {
                .FOVOffset = Config::VehicleFOVOffset.Get(),
                .DistanceOffset = Config::VehicleDistanceOffset.Get(),
                .HorizontalOffset = Config::VehicleHorizontalOffset.Get(),
                .VerticalOffset = Config::VehicleVerticalOffset.Get(),
            };
            VehicleSettings = InitialVehicleSettings;
            InitialVehicleUseGameplayValues = Config::VehicleUseGameplayValues.Get();
            VehicleUseGameplayValues = InitialVehicleUseGameplayValues;
            InitialObstructedSettings = {
                .FOVOffset = Config::ObstructedFOVOffset.Get(),
                .DistanceOffset = Config::ObstructedDistanceOffset.Get(),
                .HorizontalOffset = Config::ObstructedHorizontalOffset.Get(),
                .VerticalOffset = Config::ObstructedVerticalOffset.Get(),
            };
            ObstructedSettings = InitialObstructedSettings;
            InitialObstructedUseGameplayValues = Config::ObstructedUseGameplayValues.Get();
            ObstructedUseGameplayValues = InitialObstructedUseGameplayValues;
            InitialKuAttackSettings = {
                .FOVOffset = Config::KuAttackFOVOffset.Get(),
                .DistanceOffset = Config::KuAttackDistanceOffset.Get(),
                .HorizontalOffset = Config::KuAttackHorizontalOffset.Get(),
                .VerticalOffset = Config::KuAttackVerticalOffset.Get(),
            };
            KuAttackSettings = InitialKuAttackSettings;
            InitialKuAttackUseGameplayValues = Config::KuAttackUseGameplayValues.Get();
            KuAttackUseGameplayValues = InitialKuAttackUseGameplayValues;
            InitialFinisherSettings = {
                .FOVOffset = Config::FinisherFOVOffset.Get(),
                .DistanceOffset = Config::FinisherDistanceOffset.Get(),
                .HorizontalOffset = Config::FinisherHorizontalOffset.Get(),
                .VerticalOffset = Config::FinisherVerticalOffset.Get(),
            };
            FinisherSettings = InitialFinisherSettings;
            InitialFinisherUseGameplayValues = Config::FinisherUseGameplayValues.Get();
            FinisherUseGameplayValues = InitialFinisherUseGameplayValues;

            // The counterpart of the write-back in SaveRuntimeSettings: a reload has just
            // replaced every item from disk, and the graphics modules would otherwise keep
            // running on the values they were configured with - the items and the runtime
            // would diverge without a single log line saying so. All three are no-ops while
            // their module is unarmed, which is also the case on the start-up call.
            DlssG::ApplyConfigSnapshot();
            SwapChainFix::ApplyConfigSnapshot();
            DlssUpgrade::ApplyConfigSnapshot();

            LastCameraProfile = CameraProfile::None;
            BlendInitialized = false;
            BlendPaceObstructed = false;
            LastObstructedTick = 0;

            if (Config::DisableCameraLag)
                LOG_INFO("Camera Smoothing ({}): Camera lag will be disabled; the camera follows input 1:1.", reason);
            if (Config::DisableMouseSmoothing)
                LOG_INFO("Camera Smoothing ({}): The engine's mouse smoothing will be disabled.", reason);

            if (!Config::AdjustCamera) {
                LOG_INFO("Camera Adjustments ({}): Disabled.", reason);
                return;
            }

            LogSettings(reason);
            if (!Config::AdjustCombatCamera) {
                LOG_INFO("Combat Camera Adjustments: Disabled.");
            }
            else {
                LogProfileSettings("Combat", CombatSettings, CombatUseGameplayValues, reason);
            }

            if (!Config::AdjustVehicleCamera) {
                LOG_INFO("Vehicle Camera Adjustments: Disabled.");
            }
            else {
                LogProfileSettings("Vehicle", VehicleSettings, VehicleUseGameplayValues, reason);
            }

            if (!Config::AdjustObstructedCamera) {
                LOG_INFO("Obstructed Camera Adjustments: Disabled.");
            }
            else {
                LogProfileSettings("Obstructed", ObstructedSettings, ObstructedUseGameplayValues, reason);
            }

            if (!Config::AdjustKuAttackCamera) {
                LOG_INFO("Ku Attack Camera Adjustments: Disabled.");
            }
            else if (KuAttackUseGameplayValues) {
                LOG_INFO("Ku Attack Camera Adjustments: Using current gameplay values.");
            }
            else {
                LOG_INFO(
                    "Ku Attack Camera Adjustments: FOV {:+.2f} | Distance {:+.2f} | Position X {:+.3f}, Y {:+.3f}",
                    KuAttackSettings.FOVOffset,
                    KuAttackSettings.DistanceOffset,
                    KuAttackSettings.HorizontalOffset,
                    KuAttackSettings.VerticalOffset
                );
            }

            if (!Config::AdjustFinisherCamera) {
                LOG_INFO("Finisher Camera Adjustments: Disabled.");
            }
            else if (FinisherUseGameplayValues) {
                LOG_INFO("Finisher Camera Adjustments: Using current gameplay values.");
            }
            else {
                LOG_INFO(
                    "Finisher Camera Adjustments: FOV {:+.2f} | Distance {:+.2f} | Position X {:+.3f}, Y {:+.3f}",
                    FinisherSettings.FOVOffset,
                    FinisherSettings.DistanceOffset,
                    FinisherSettings.HorizontalOffset,
                    FinisherSettings.VerticalOffset
                );
            }
        }

        Config::CameraValues ToConfigValues(const Settings& settings)
        {
            return {
                .FOVOffset = settings.FOVOffset,
                .DistanceOffset = settings.DistanceOffset,
                .HorizontalOffset = settings.HorizontalOffset,
                .VerticalOffset = settings.VerticalOffset,
            };
        }

        void SaveRuntimeSettings()
        {
            const Config::CameraSaveState state{
                .Gameplay = ToConfigValues(RuntimeSettings),
                .Combat = {ToConfigValues(CombatSettings), CombatUseGameplayValues},
                .Vehicle = {ToConfigValues(VehicleSettings), VehicleUseGameplayValues},
                .Obstructed = {ToConfigValues(ObstructedSettings), ObstructedUseGameplayValues},
                .KuAttack = {ToConfigValues(KuAttackSettings), KuAttackUseGameplayValues},
                .Finisher = {ToConfigValues(FinisherSettings), FinisherUseGameplayValues},
            };
            Config::ApplyCameraState(state);

            // Everything the overlay can change has to be in a Config item BEFORE the file
            // is written, or it is simply not part of the save. The camera keeps its values
            // in this module, the graphics modules keep theirs in atomics; each of the three
            // calls is a no-op while that module is unarmed, so an unconfigured module can
            // never overwrite the INI with its defaults.
            DlssG::WriteBackToConfig();
            SwapChainFix::WriteBackToConfig();
            DlssUpgrade::WriteBackToConfig();

            if (!Config::SaveAllSettings())
                return;

            InitialSettings = RuntimeSettings;
            InitialCombatSettings = CombatSettings;
            InitialCombatUseGameplayValues = CombatUseGameplayValues;
            InitialVehicleSettings = VehicleSettings;
            InitialVehicleUseGameplayValues = VehicleUseGameplayValues;
            InitialObstructedSettings = ObstructedSettings;
            InitialObstructedUseGameplayValues = ObstructedUseGameplayValues;
            InitialKuAttackSettings = KuAttackSettings;
            InitialKuAttackUseGameplayValues = KuAttackUseGameplayValues;
            InitialFinisherSettings = FinisherSettings;
            InitialFinisherUseGameplayValues = FinisherUseGameplayValues;
            LOG_INFO("Camera Adjustments: F11 save completed; these values are now the reset baseline.");
        }

        void ToggleTimeFreeze()
        {
            auto* world = SDK::UWorld::GetWorld();
            if (!world) {
                LOG_WARN("Camera Time Freeze: No active world was found.");
                return;
            }

            if (TimeFreezeActive) {
                if (world == FrozenWorld
                    && IsUsableObjectOfClass(
                        FreezeSlomoSubsystem,
                        FreezeSlomoSubsystemIndex,
                        CachedClass<&SDK::UAibouSlomoSubsystem::StaticClass>()
                    )) {
                    if (EndFreezeSlomo(FreezeSlomoSubsystem, FreezeSlomoHandle)) {
                        if (const auto currentRate = GetCurrentSlomoRate(FreezeSlomoSubsystem)) {
                            LOG_INFO(
                                "Camera Time Freeze: Removed the mod slomo layer; active game rate is now {:.4f}x.",
                                *currentRate
                            );
                        }
                        else {
                            LOG_INFO("Camera Time Freeze: Removed the mod slomo layer.");
                        }
                    }
                    else {
                        LOG_WARN("Camera Time Freeze: Could not call the game's slomo End function.");
                    }
                }
                else {
                    LOG_INFO("Camera Time Freeze: World or slomo subsystem changed; the stale freeze handle was discarded.");
                }

                TimeFreezeActive = false;
                FrozenWorld = nullptr;
                FreezeSlomoSubsystem = nullptr;
                FreezeSlomoSubsystemIndex = -1;
                FreezeSlomoHandle = {};
                return;
            }

            auto* slomoClass = CachedClass<&SDK::UAibouSlomoSubsystem::StaticClass>();
            auto* subsystem = slomoClass
                ? SDK::USubsystemBlueprintLibrary::GetWorldSubsystem(world, slomoClass)
                : nullptr;
            if (!subsystem || !subsystem->IsA(slomoClass)) {
                LOG_WARN("Camera Time Freeze: The game's slomo subsystem was not available.");
                return;
            }

            FrozenWorld = world;
            FreezeSlomoSubsystem = static_cast<SDK::UAibouSlomoSubsystem*>(subsystem);
            FreezeSlomoSubsystemIndex = FreezeSlomoSubsystem->Index;
            FreezeSlomoHandle = {};
            if (!BeginFreezeSlomo(FreezeSlomoSubsystem, FreezeSlomoHandle)) {
                LOG_WARN("Camera Time Freeze: The game did not create a slomo handle.");
                FrozenWorld = nullptr;
                FreezeSlomoSubsystem = nullptr;
                FreezeSlomoSubsystemIndex = -1;
                return;
            }

            TimeFreezeActive = true;
            LOG_INFO(
                "Camera Time Freeze: Added a removable {:.4f}x slomo layer (handle {}). Press F12 to resume.",
                FreezeTimeDilation,
                FreezeSlomoHandle.Handle
            );
        }

        void HandleConfigHotkeys(bool gameWindowForeground)
        {
            if (!gameWindowForeground) {
                F5WasDown = false;
                F11WasDown = false;
                F12WasDown = false;
                return;
            }

            if (WasPressed(VK_F5, F5WasDown) && Config::Reload())
                LoadSettingsFromConfig("F5 reload");

            if (WasPressed(VK_F11, F11WasDown))
                SaveRuntimeSettings();

            // F12 drives the overlay; the freeze follows the overlay state in
            // SyncOverlayRequests so Escape (handled on the render thread)
            // unfreezes exactly like a second F12.
            if (WasPressed(VK_F12, F12WasDown))
                Overlay::Toggle();
        }

        // Applies overlay-side state changes on the game thread: the freeze
        // uses engine calls and the save/reload do file I/O, neither of which
        // may run in the Present hook.
        void SyncOverlayRequests()
        {
            // Only desired-state transitions call the engine, so a freeze that
            // fails (no world yet) does not retry-spam every poll.
            const bool wantFreeze = Overlay::IsOpen() && Config::OverlayFreeze;
            if (wantFreeze != LastOverlayWantFreeze) {
                LastOverlayWantFreeze = wantFreeze;
                if (wantFreeze != TimeFreezeActive)
                    ToggleTimeFreeze();
            }

            if (OverlayReloadRequested.exchange(false) && Config::Reload())
                LoadSettingsFromConfig("overlay reload");

            if (OverlaySaveRequested.exchange(false))
                SaveRuntimeSettings();
        }

        // [Upscaler] Sharpness.
        //
        // NGX has ignored its own "Sharpness" parameter since DLSS 2.5.1 and the 310.x
        // runtime carries no sharpener at all, so the only place a DLSS image can still be
        // sharpened on this build is the engine's own tonemapper. r.Tonemapper.Sharpen is
        // reached through UKismetSystemLibrary, i.e. through a UObject call, and UObject
        // calls belong on the game thread - which is why this lives next to the other
        // overlay-driven engine work instead of in the overlay or in a render detour.
        constexpr const wchar_t* SharpenVariable = L"r.Tonemapper.Sharpen";
        constexpr ULONGLONG SharpenApplyIntervalMs = 150;

        float     LastAppliedSharpness = -1.0f;
        bool      SharpenOriginalKnown = false;
        float     SharpenOriginal = 0.0f;
        ULONGLONG LastSharpenApply = 0;

        void UpdateTonemapperSharpen()
        {
            const float wanted = Config::UpscalerSharpness.Get();
            if (wanted == LastAppliedSharpness)
                return;

            // The initial LastAppliedSharpness of -1 would otherwise make the first tick
            // "apply" the default 0 - a console command that sets the variable to its own
            // current value. An unused sharpness slider must cost zero engine calls.
            if (wanted == 0.0f && !SharpenOriginalKnown) {
                LastAppliedSharpness = 0.0f;
                return;
            }

            // Dragging the overlay slider changes the value on every frame; a console
            // command per frame would be pointless traffic through ProcessEvent.
            const ULONGLONG now = GetTickCount64();
            if (LastSharpenApply != 0 && now - LastSharpenApply < SharpenApplyIntervalMs)
                return;

            auto* world = SDK::UWorld::GetWorld();
            if (!world)
                return;   // no world yet - retry on the next tick, nothing is applied

            const SDK::FString variable(SharpenVariable);

            // Captured on the first write, never later: after that the variable holds OUR
            // value and reading it back would make the mod's own setting the "original".
            if (!SharpenOriginalKnown) {
                SharpenOriginal = SDK::UKismetSystemLibrary::GetConsoleVariableFloatValue(variable);
                SharpenOriginalKnown = true;
            }

            // 0 means "do not touch". Returning to it restores whatever the game had, so
            // the slider's zero position is a real undo and not a forced 0.0 sharpen.
            const float applied = (wanted == 0.0f) ? SharpenOriginal : wanted;

            const std::wstring command = std::format(L"{} {:g}", SharpenVariable, applied);
            SDK::UKismetSystemLibrary::ExecuteConsoleCommand(world, SDK::FString(command.c_str()), nullptr);

            LastAppliedSharpness = wanted;
            LastSharpenApply = now;

            if (wanted == 0.0f)
                LOG_INFO("Upscaler Sharpness: off; r.Tonemapper.Sharpen restored to {:g}.", SharpenOriginal);
            else
                LOG_INFO("Upscaler Sharpness: r.Tonemapper.Sharpen set to {:g}.", applied);
        }

        // [Upscaler] QualityMode / RenderPreset - the half of the live apply that needs the
        // engine.
        //
        // dlssupgrade.cpp can put any quality mode and any render preset into the NGX
        // parameter object, but NGX only READS them while it builds the DLSS feature, and
        // only the engine builds one. That is why both used to need a resolution change or a
        // restart. This closes the gap: the game is UE5 with NVIDIA's DLSS plugin, the plugin
        // keeps its own r.NGX.* console variables, and moving one of them makes the plugin
        // reconfigure its upscaler - which runs straight through our optimal-settings wrapper
        // and our CreateFeature hook.
        //
        // The value is moved and put back, so the plugin's own enum never has to be
        // interpreted. That matters: the numbering behind r.NGX.DLSS.Quality differs between
        // DLSS plugin versions, and guessing it wrong would leave the game in a mode nobody
        // asked for. What the rebuild renders is decided by OUR wrapper, not by the number.
        //
        // WHAT THE NUDGE ACTUALLY BUYS - and what it does not:
        //   * It triggers the plugin's FEATURE RE-CREATION. Our CreateFeature hook writes the
        //     render preset AND the quality hint onto the parameters of that very creation,
        //     so a PRESET change is live, within the nudge plus the restore delay below.
        //   * A QUALITY change is a different RENDER RESOLUTION, and the nudge alone does NOT
        //     deliver one: the delta log below measured that this build re-creates the feature
        //     without re-querying the optimal settings, i.e. it never asks our wrapper what
        //     resolution the new mode wants. That is what the r.ScreenPercentage driver above
        //     is for - it changes the resolution the engine renders at, and the nudge then only
        //     makes sure a feature is built to match. Hence the call order in
        //     UpdateDlssFeatureRebuild: percentage first, nudge second.
        //
        // Everything here is defensive. A build without the variable, a build that refuses
        // the write (a shipping build rejects cheat-flagged variables outright), or an
        // existence test that cannot be trusted all end in "log it once, never try again",
        // and the settings then behave exactly as they did before - they apply at the game's
        // own next upscaler reconfiguration.
        //
        // The trigger is the first of these that this build actually registers. THIS build
        // has no r.NGX.DLSS.Quality (the survey lists Preset but not Quality), which is what
        // the second entry is for; the order stays quality-first because where both exist the
        // quality variable is the one whose change the plugin reacts to most directly.
        constexpr const wchar_t* const DlssRebuildCandidates[] = {
            L"r.NGX.DLSS.Quality",
            L"r.NGX.DLSS.Preset",
        };

        // Resolved by the survey to one of the entries above, or left null when none of them
        // exists on this build. Never dereferenced while DlssRebuildUsable is false.
        const wchar_t* DlssRebuildVariable = nullptr;

        // Names surveyed once for the log and the overlay. This is deliberately generous:
        // NVIDIA renamed several of these between DLSS plugin releases, and the game's
        // executable cannot be read from disk (the Game Pass install denies it), so which
        // ones this build registers can only be found out from inside the process.
        constexpr const wchar_t* const NgxVariables[] = {
            L"r.NGX.Enable",
            L"r.NGX.LogLevel",
            L"r.NGX.DLSS.Enable",
            L"r.NGX.DLSS.Quality",
            L"r.NGX.DLSS.Preset",
            L"r.NGX.DLSS.DLAAPreset",
            L"r.NGX.DLSS.Preset.DLAA",
            L"r.NGX.DLSS.Preset.Quality",
            L"r.NGX.DLSS.Preset.Balanced",
            L"r.NGX.DLSS.Preset.Performance",
            L"r.NGX.DLSS.Preset.UltraPerformance",
            L"r.NGX.DLSS.EnableAutoExposure",
            L"r.NGX.DLSS.AutoExposure",
            L"r.NGX.DLSS.ReleaseMemoryOnDelete",
            L"r.NGX.DLSS.DilateMotionVectors",
            L"r.NGX.DLSS.MinimumWindowsBuildVersion",
        };

        // A name that cannot possibly be registered. If the existence test reports a value
        // for it, the test is measuring something other than registration and every positive
        // result from the same survey has to be thrown away.
        constexpr const wchar_t* NgxNegativeControl = L"r.NGX.BoR.DefinitelyNotRegistered";

        // The plugin is given a moment to notice the changed value before it is restored.
        // Both writes in the same tick would very likely collapse into one no-op.
        constexpr ULONGLONG DlssRebuildRestoreMs = 120;

        // How long the first nudge is watched before its verdict is written out. Long enough
        // for the plugin to have rebuilt (the restore is done after 120 ms), short enough to
        // be unambiguous about what caused the counters to move.
        constexpr ULONGLONG DlssRebuildProbeMs = 1000;

        bool      NgxSurveyDone = false;
        bool      DlssRebuildUsable = false;      // one of the candidates exists
        bool      DlssRebuildRefused = false;     // ...but a write to it did not take
        bool      DlssRebuildRestorePending = false;
        int32_t   DlssRebuildRestoreValue = 0;
        ULONGLONG DlssRebuildNudgeTime = 0;

        // One-shot measurement of what the very first nudge achieved, see the delta log in
        // UpdateDlssFeatureRebuild.
        bool      DlssRebuildProbePending = false;
        bool      DlssRebuildProbeTaken = false;
        uint64_t  DlssRebuildProbeCallbacks = 0;
        uint64_t  DlssRebuildProbeFeatures = 0;

        // Every name above is ASCII by construction, so widening is a cast per character.
        std::string NarrowAscii(const wchar_t* text)
        {
            std::string out;
            for (const wchar_t* c = text; *c; ++c)
                out.push_back(static_cast<char>(*c));
            return out;
        }

        // Dumper-7's generated wrappers dereference the UFunction they looked up without
        // checking it, so a name that is not in THIS build is a null dereference rather than
        // a failed call. The three functions used below are therefore resolved by hand first.
        // GetConsoleVariableFloatValue is not among them - the sharpness path above already
        // proves that one resolves - but the string and int variants are used nowhere else.
        bool KismetConsoleFunctionsResolved()
        {
            static bool resolved = false;
            if (resolved)
                return true;

            auto* kismet = SDK::UKismetSystemLibrary::StaticClass();
            resolved = kismet != nullptr
                && kismet->GetFunction("KismetSystemLibrary", "GetConsoleVariableStringValue") != nullptr
                && kismet->GetFunction("KismetSystemLibrary", "GetConsoleVariableIntValue") != nullptr
                && kismet->GetFunction("KismetSystemLibrary", "ExecuteConsoleCommand") != nullptr;
            return resolved;
        }

        // An unregistered console variable answers with an EMPTY string; a registered one
        // stringifies its value, and a numeric variable never stringifies to nothing. That
        // makes this a read-only existence test - no sentinel write, nothing to restore, and
        // nothing left behind if the game is closed halfway through. (diagnostics.cpp's
        // ProbeCVars does write a sentinel, because it also wants to know about writability.)
        bool ConsoleVariableExists(const wchar_t* name)
        {
            return !SDK::UKismetSystemLibrary::GetConsoleVariableStringValue(SDK::FString(name)).ToString().empty();
        }

        void SetConsoleVariable(SDK::UObject* world, const wchar_t* name, int32_t value)
        {
            const std::wstring command = std::format(L"{} {}", name, value);
            SDK::UKismetSystemLibrary::ExecuteConsoleCommand(world, SDK::FString(command.c_str()), nullptr);
        }

        // Float twin of the above, for r.ScreenPercentage. {:g} keeps 66.666 as "66.666" and
        // -1 as "-1", so a restore writes back the exact value that was read - including
        // Unreal's "let scalability decide" sentinels 0 and -1.
        void SetConsoleVariable(SDK::UObject* world, const wchar_t* name, float value)
        {
            const std::wstring command = std::format(L"{} {:g}", name, value);
            SDK::UKismetSystemLibrary::ExecuteConsoleCommand(world, SDK::FString(command.c_str()), nullptr);
        }

        // ---- [Upscaler] QualityMode -> r.ScreenPercentage --------------------------------
        //
        // THE MEASUREMENT THIS EXISTS FOR. The quality override writes NGX's PerfQualityValue
        // on every feature creation and wraps NGX's optimal-settings callback, and the preset
        // override provably lands live (the log shows a rebuilt feature running preset L right
        // after a nudge). The quality mode did not land: this build renders at a FIXED 50% of
        // the display resolution - 2560x720 out of 5120x1440 - no matter which quality enum
        // NGX is handed, and the delta log below reported "the feature was rebuilt but the
        // engine did not re-query the optimal settings". The engine asks our wrapper a handful
        // of times during start-up and never again, i.e. it does not derive its render
        // resolution from the NGX optimal settings at all. A quality hint with no resolution
        // behind it is visually nothing.
        //
        // What this engine does derive the render resolution from is its own screen
        // percentage. So the quality mode is mapped to a percentage
        // (DlssUpgrade::QualityScreenPercentage: DLAA 100, Quality 66.666, Balanced 58,
        // Performance 50, Ultra Performance [Upscaler] UltraPerformanceScreenPercentage - the
        // mode's real 33 provably makes this game drop its DLSS pass, see that function) and
        // written to r.ScreenPercentage from the game thread - the same route the sharpness
        // slider takes to r.Tonemapper.Sharpen.
        // DLSS then upscales from whatever the engine renders, and the "DLSS feature created"
        // line reports the render WxH that came out of it. That line is the verdict; nothing
        // here claims success on its own.
        //
        // Fail-safe the same three ways the rebuild nudge is:
        //   * the value the game had is captured before the first write and restored verbatim
        //     when QualityMode goes back to "Off" - including 0 or -1, which is Unreal's "let
        //     the scalability settings decide" and must not be normalised to a number;
        //   * the first write is read back, and a variable that does not take it turns the
        //     whole thing off with one log line (the override stays an NGX hint, and the
        //     overlay says so instead of promising a resolution change);
        //   * a value that later drifts away from ours - the graphics menu, the DLSS plugin or
        //     dynamic resolution writing it too - is re-asserted a few times and then conceded,
        //     again with one line. Fighting an engine that always wins would be a console
        //     command per second for the rest of the session.
        constexpr const wchar_t* ScreenPercentageVariable = L"r.ScreenPercentage";

        // The value travels out as a decimal string and comes back as a float, and Unreal may
        // round or clamp on the way, so the readback is compared with a tolerance.
        constexpr float ScreenPercentageEpsilon = 0.05f;

        // How long the FIRST write is left on its own before the rebuild nudge is allowed to
        // follow. Unreal normally re-creates an upscaler feature by itself when the view size
        // changes, in which case the nudge is redundant for a quality change - and the only
        // way to find that out is to give the percentage change a window of its own. Costs
        // this one delay once per session; every later change nudges in the same tick.
        constexpr ULONGLONG ScreenPercentageProbeMs = 600;

        // The drift watch: interval, and how many times a lost variable is taken back before
        // the mod concedes it.
        constexpr ULONGLONG ScreenPercentageWatchMs = 1000;
        constexpr int       ScreenPercentageReassertBudget = 3;

        bool      ScreenPercentageProbed = false;         // a write was attempted and read back
        bool      ScreenPercentageUsable = false;         // ...and it took
        bool      ScreenPercentageOriginalKnown = false;
        float     ScreenPercentageOriginal = 0.0f;
        float     ScreenPercentageWanted = 0.0f;          // 0 = not driving the variable
        float     ScreenPercentageEffective = 0.0f;       // last readback
        int       ScreenPercentageQuality = -2;           // -2 = nothing applied yet, ever
        int       ScreenPercentageReasserts = 0;
        bool      ScreenPercentageDriftLogged = false;
        ULONGLONG LastScreenPercentageWatch = 0;

        bool      ScreenPercentageProbePending = false;
        bool      ScreenPercentageProbeTaken = false;
        ULONGLONG ScreenPercentageProbeTime = 0;
        uint64_t  ScreenPercentageProbeFeatures = 0;
        uint64_t  ScreenPercentageProbeCallbacks = 0;
        uint32_t  ScreenPercentageProbeRenderWidth = 0;
        uint32_t  ScreenPercentageProbeRenderHeight = 0;

        bool NearlyEqual(float a, float b)
        {
            return ((a > b) ? (a - b) : (b - a)) <= ScreenPercentageEpsilon;
        }

        // Dumper-7's wrappers null-dereference a function that is not in this build, so the
        // float getter is resolved by hand too. The sharpness path uses the same function and
        // works, but "works there" is not a guarantee that belongs in a fail-safe path.
        bool KismetFloatConsoleFunctionsResolved()
        {
            static bool resolved = false;
            if (resolved)
                return true;

            auto* kismet = SDK::UKismetSystemLibrary::StaticClass();
            resolved = kismet != nullptr
                && kismet->GetFunction("KismetSystemLibrary", "GetConsoleVariableFloatValue") != nullptr
                && kismet->GetFunction("KismetSystemLibrary", "ExecuteConsoleCommand") != nullptr;
            return resolved;
        }

        float ReadScreenPercentage()
        {
            return SDK::UKismetSystemLibrary::GetConsoleVariableFloatValue(SDK::FString(ScreenPercentageVariable));
        }

        void PublishScreenPercentageState()
        {
            DlssUpgrade::ScreenPercentage state;
            state.probed   = ScreenPercentageProbed;
            state.writable = ScreenPercentageProbed && ScreenPercentageUsable;
            state.driven   = ScreenPercentageWanted > 0.0f;
            state.wanted   = ScreenPercentageWanted;
            state.value    = ScreenPercentageEffective;
            DlssUpgrade::PublishScreenPercentage(state);
        }

        // Returns true while the one-shot probe after the first write is running, i.e. while
        // the caller should hold the rebuild nudge back so the measurement stays readable.
        // The pending rebuild request is not consumed in that window, so nothing is lost.
        bool UpdateScreenPercentage(SDK::UObject* world, ULONGLONG now)
        {
            if (!KismetFloatConsoleFunctionsResolved()) {
                // Without the float getter there is no readback, and without a readback
                // nothing here would be provable. One line, then never again.
                if (!ScreenPercentageProbed) {
                    ScreenPercentageProbed = true;
                    ScreenPercentageUsable = false;
                    PublishScreenPercentageState();
                    LOG_INFO("Upscaler: UKismetSystemLibrary has no GetConsoleVariableFloatValue on this build - "
                             "r.ScreenPercentage is left alone and the quality mode stays an NGX hint.");
                }
                return false;
            }

            // Verdict of the one-shot probe: did the resolution change alone make the engine
            // re-create the DLSS feature, and did it re-create it at the NEW render
            // resolution? Answered from the same counters the nudge's delta log uses, plus
            // the sizes the last creation was handed.
            if (ScreenPercentageProbePending && now - ScreenPercentageProbeTime >= ScreenPercentageProbeMs) {
                ScreenPercentageProbePending = false;

                const DlssUpgrade::Status after = DlssUpgrade::GetStatus();
                const uint64_t featureDelta  = after.featuresCreated - ScreenPercentageProbeFeatures;
                const uint64_t callbackDelta = after.callbackCalls - ScreenPercentageProbeCallbacks;
                const bool resolutionMoved = after.createRenderWidth != ScreenPercentageProbeRenderWidth
                    || after.createRenderHeight != ScreenPercentageProbeRenderHeight;

                LOG_INFO("Upscaler: {} ms after the first r.ScreenPercentage write ({:g}): {} DLSS feature(s) created, "
                         "{} optimal-settings callback(s), render {}x{} -> {}x{} - {}",
                         ScreenPercentageProbeMs, ScreenPercentageWanted, featureDelta, callbackDelta,
                         ScreenPercentageProbeRenderWidth, ScreenPercentageProbeRenderHeight,
                         after.createRenderWidth, after.createRenderHeight,
                         resolutionMoved
                             ? "the engine re-created the feature at the new render resolution on its own, so the "
                               "rebuild nudge is redundant for a quality change."
                         : featureDelta > 0
                             ? "the feature was re-created but at the SAME render resolution - the screen percentage "
                               "did not reach the renderer, so the quality mode stays an NGX hint on this build."
                             : "nothing was re-created in that window; the rebuild nudge follows now and the next "
                               "\"DLSS feature created\" line carries the answer.");
            }

            const int quality = DlssUpgrade::GetQualityOverride();

            // Derived FRESH every tick instead of being remembered alongside the quality mode:
            // UltraPerformance does not map to a constant, it maps to the [Upscaler]
            // UltraPerformanceScreenPercentage knob, and an F5 reload can move that knob without
            // the mode changing at all. Recomputing is what makes such a reload reach
            // r.ScreenPercentage - a "did the quality change?" test alone would swallow it and the
            // engine would keep rendering at the old percentage until the next mode switch. Every
            // other mode maps to a constant, so for those this value never moves and the two
            // comparisons below behave exactly as they did before.
            const float wanted = DlssUpgrade::QualityScreenPercentage(quality);

            if (quality != ScreenPercentageQuality || !NearlyEqual(wanted, ScreenPercentageWanted)) {
                ScreenPercentageQuality = quality;

                // "Off" while nothing was ever written: nothing to restore and nothing to set.
                // An unused quality override must cost zero engine calls, exactly like an
                // untouched sharpness slider.
                if (wanted == 0.0f && !ScreenPercentageOriginalKnown) {
                    ScreenPercentageWanted = 0.0f;
                    return false;
                }

                // A "not writable" verdict is final - nothing about this build changes while
                // it runs - so a later change only updates what the overlay shows.
                if (ScreenPercentageProbed && !ScreenPercentageUsable) {
                    ScreenPercentageWanted = wanted;
                    PublishScreenPercentageState();
                    return false;
                }

                // Captured on the first write, never later: after that the variable holds OUR
                // value and reading it back would make the mod's own setting the "original".
                if (!ScreenPercentageOriginalKnown) {
                    ScreenPercentageOriginal = ReadScreenPercentage();
                    ScreenPercentageOriginalKnown = true;
                }

                // 0 means "do not drive it". Returning to it restores whatever the game had,
                // so "Off" is a real undo and not a forced 100.
                const float applied = (wanted == 0.0f) ? ScreenPercentageOriginal : wanted;
                ScreenPercentageWanted = wanted;

                // Baseline BEFORE the write - the engine may react to the new view size
                // within the same console command.
                const bool firstWrite = !ScreenPercentageProbeTaken;
                if (firstWrite) {
                    const DlssUpgrade::Status before = DlssUpgrade::GetStatus();
                    ScreenPercentageProbeFeatures     = before.featuresCreated;
                    ScreenPercentageProbeCallbacks    = before.callbackCalls;
                    ScreenPercentageProbeRenderWidth  = before.createRenderWidth;
                    ScreenPercentageProbeRenderHeight = before.createRenderHeight;
                }

                SetConsoleVariable(world, ScreenPercentageVariable, applied);

                // Proof, not hope - the same rule the nudge follows. A console write loses
                // against a variable someone set at a higher priority, and it loses silently.
                const float readback = ReadScreenPercentage();
                const bool  took     = NearlyEqual(readback, applied);

                ScreenPercentageEffective = readback;
                LastScreenPercentageWatch = now;
                ScreenPercentageReasserts = 0;

                if (!ScreenPercentageProbed) {
                    ScreenPercentageProbed = true;
                    ScreenPercentageUsable = took;

                    if (took)
                        LOG_INFO("Upscaler: r.ScreenPercentage accepted {:g} (read back {:g}); a quality change now "
                                 "drives the engine's real render resolution. The game's own value was {:g} and is "
                                 "restored when QualityMode goes back to Off.",
                                 applied, readback, ScreenPercentageOriginal);
                    else
                        LOG_INFO("Upscaler: r.ScreenPercentage did not accept a write (wrote {:g}, read back {:g}). The "
                                 "quality mode stays an NGX hint; this build renders at a fixed percentage of its own, "
                                 "so expect no visible change from it.",
                                 applied, readback);
                }
                else {
                    LOG_INFO("Upscaler: r.ScreenPercentage set to {:g} for quality {} (read back {:g}){}.",
                             applied, DlssUpgrade::QualityName(quality), readback,
                             wanted == 0.0f ? " - the game's own value, restored" : "");
                }

                if (firstWrite && took) {
                    ScreenPercentageProbeTaken   = true;
                    ScreenPercentageProbePending = true;
                    ScreenPercentageProbeTime    = now;
                }

                PublishScreenPercentageState();
                return ScreenPercentageProbePending;
            }

            // No change to apply. While the override drives the variable, check now and then
            // that it is still ours: the graphics menu, the DLSS plugin and dynamic resolution
            // all write this variable, and losing it silently would make the overlay lie.
            if (ScreenPercentageWanted <= 0.0f || !ScreenPercentageProbed || !ScreenPercentageUsable)
                return ScreenPercentageProbePending;

            if (now - LastScreenPercentageWatch < ScreenPercentageWatchMs)
                return ScreenPercentageProbePending;
            LastScreenPercentageWatch = now;

            const float current = ReadScreenPercentage();
            ScreenPercentageEffective = current;
            PublishScreenPercentageState();

            // Against the freshly derived value, not the stashed one, for the same reason the
            // change test above uses it: the two agree here by construction (a moved knob went
            // through the write path already), and comparing the number that was just computed
            // keeps the watch from ever defending a percentage the config no longer asks for.
            if (NearlyEqual(current, wanted)) {
                ScreenPercentageReasserts = 0;   // the budget counts one drift episode
                return ScreenPercentageProbePending;
            }

            if (ScreenPercentageReasserts >= ScreenPercentageReassertBudget) {
                if (!ScreenPercentageDriftLogged) {
                    ScreenPercentageDriftLogged = true;
                    LOG_INFO("Upscaler: something else keeps writing r.ScreenPercentage (ours {:g}, now {:g}) and won "
                             "{} times in a row - the override stops taking it back. The render resolution belongs to "
                             "the game (graphics menu or dynamic resolution) and the quality mode is an NGX hint again.",
                             wanted, current, ScreenPercentageReasserts);
                }
                return ScreenPercentageProbePending;
            }

            ++ScreenPercentageReasserts;
            SetConsoleVariable(world, ScreenPercentageVariable, wanted);
            ScreenPercentageEffective = ReadScreenPercentage();
            PublishScreenPercentageState();

            if (!ScreenPercentageDriftLogged)
                LOG_INFO("Upscaler: r.ScreenPercentage had moved to {:g}; re-asserted {:g} (attempt {} of {}).",
                         current, wanted, ScreenPercentageReasserts, ScreenPercentageReassertBudget);
            return ScreenPercentageProbePending;
        }

        void SurveyNgxConsoleVariables()
        {
            NgxSurveyDone = true;

            DlssUpgrade::EngineBridge bridge;
            bridge.probed = true;

            if (!KismetConsoleFunctionsResolved()) {
                LOG_INFO("Upscaler: UKismetSystemLibrary does not expose all three console functions on this build - "
                         "the r.NGX.* survey is skipped and live apply stays off.");
                DlssUpgrade::PublishEngineBridge(bridge);
                return;
            }

            if (ConsoleVariableExists(NgxNegativeControl)) {
                LOG_INFO("Upscaler: the r.NGX.* survey's negative control reported a value - the existence test does not "
                         "mean what it should on this build. Live apply stays off.");
                DlssUpgrade::PublishEngineBridge(bridge);
                return;
            }

            std::string found;
            for (const wchar_t* name : NgxVariables) {
                if (!ConsoleVariableExists(name))
                    continue;
                if (!found.empty())
                    found += ", ";
                found += NarrowAscii(name);
            }

            bridge.found = found;

            // First candidate that this build registers wins; the survey above already
            // proved the existence test itself is meaningful (negative control).
            for (const wchar_t* candidate : DlssRebuildCandidates) {
                if (!ConsoleVariableExists(candidate))
                    continue;
                DlssRebuildVariable = candidate;
                break;
            }
            DlssRebuildUsable = DlssRebuildVariable != nullptr;
            bridge.available = DlssRebuildUsable;
            if (DlssRebuildUsable)
                bridge.variable = NarrowAscii(DlssRebuildVariable);

            DlssUpgrade::PublishEngineBridge(bridge);

            LOG_INFO("Upscaler: r.NGX.* survey found [{}].", found.empty() ? "nothing" : found);
            if (DlssRebuildUsable) {
                // Deliberately worded around the mechanism rather than around the variable's
                // name: nudging it re-creates the DLSS feature, and our CreateFeature hook
                // rides that creation with preset AND quality hint. So the preset applies
                // live; the quality mode only does if the engine re-asks for optimal settings
                // during the same rebuild, which the delta log after the first nudge answers.
                LOG_INFO("Upscaler: {} is registered - nudging it makes the DLSS plugin re-create its feature, and our "
                         "CreateFeature/OptimalSettings hooks inject preset and quality hint into that creation. A "
                         "render-preset change therefore applies live; a quality-mode change is a different render "
                         "resolution, which this build takes from r.ScreenPercentage rather than from the NGX optimal "
                         "settings - so that variable is driven from the quality mode as well.",
                         NarrowAscii(DlssRebuildVariable));
            }
            else {
                std::string candidates;
                for (const wchar_t* candidate : DlssRebuildCandidates) {
                    if (!candidates.empty())
                        candidates += ", ";
                    candidates += NarrowAscii(candidate);
                }
                LOG_INFO("Upscaler: none of [{}] is registered on this build. Quality and preset changes keep applying "
                         "at the game's next upscaler reconfiguration (resolution change, DLSS-mode change, restart).",
                         candidates);
            }
        }

        // ---- the gate: do not touch the DLSS plugin before its first feature exists --------
        //
        // A/B MEASURED ON THIS BUILD, and the reason every engine-side write below waits.
        // With [Upscaler] QualityMode set, the game thread wrote r.ScreenPercentage and fired
        // the r.NGX.DLSS.Preset rebuild nudge on the FIRST UWorld - still in the main menu,
        // with zero DLSS features created, i.e. BEFORE the game's own DLSS plugin had ever
        // built one. The plugin then never built one at all: the session log carried no "DLSS
        // feature created" line until the user changed the quality mode by hand in the graphics
        // menu, so there were no NGX evaluates and frame generation could never attach. With
        // QualityMode=Off, frame generation attached by itself - same build, same run. The
        // overrides are therefore held back until the GAME has created at least one feature;
        // after that the very same writes are harmless, because a plugin that has built a
        // feature rebuilds one instead of refusing to start.
        //
        // What is deliberately NOT gated: the read-only r.NGX.* survey above writes nothing,
        // and dlssg.cpp's RequestFeatureRebuild needs its verdict to be able to answer "no
        // bridge on this build" instead of waiting forever. Everything outside this function -
        // r.Tonemapper.Sharpen, the [Engine] CVars, RestoreDLSS - touches nothing the DLSS
        // plugin reads while it initialises.
        //
        // Nothing else has to be reset for the catch-up, and both halves were checked:
        //   * UpdateScreenPercentage's change detection compares against
        //     ScreenPercentageQuality and ScreenPercentageWanted, both of which are only ever
        //     written INSIDE that function, so they still hold their "nothing applied yet, ever"
        //     values (-2 and 0) when the gate opens - the first ungated tick sees a change and
        //     applies percentage plus nudge. Its one-shot 600 ms probe starts with that first
        //     write too, which is the point: before the gate it measured into the void
        //     ("0 features, render 0x0 -> 0x0").
        //   * a pending rebuild request is NOT consumed while the gate is shut - the flag stays
        //     raised and is honoured on the first tick after it opens. That matters for
        //     dlssg.cpp's FG kick, whose one request per session must not be thrown away
        //     silently (in practice it cannot even fire this early, because it needs an
        //     accepted eOn and a present sample first).
        //
        // Latched: the counter only ever grows, and the transition is worth exactly one line.
        bool DlssFeatureGateOpen = false;
        bool DlssFeatureGateDeferLogged = false;

        bool GameHasBuiltDlssFeature()
        {
            if (DlssFeatureGateOpen)
                return true;

            if (DlssUpgrade::FeaturesCreated() == 0) {
                // One line, and only where something is actually being held back: an untouched
                // QualityMode defers nothing a reader could be waiting for.
                if (!DlssFeatureGateDeferLogged && DlssUpgrade::GetQualityOverride() >= 0) {
                    DlssFeatureGateDeferLogged = true;
                    LOG_INFO("Upscaler: QualityMode is set, but the game has not created a DLSS feature yet - "
                             "r.ScreenPercentage and the rebuild nudge wait for it. Driving them first was measured to "
                             "stop the game's DLSS plugin from creating its feature at all, which also keeps frame "
                             "generation from attaching; they follow a few seconds into the world. A session that never "
                             "runs DLSS (FSR or TSR selected in the graphics menu) never creates one, and then the "
                             "override stays inert for that session - it is a DLSS quality mode.");
                }
                return false;
            }

            DlssFeatureGateOpen = true;

            const int quality = DlssUpgrade::GetQualityOverride();
            if (quality >= 0)
                LOG_INFO("Upscaler: the game built its first DLSS feature - the deferred [Upscaler] overrides apply now "
                         "(QualityMode {}, so r.ScreenPercentage goes to {:g} and a rebuild follows).",
                         DlssUpgrade::QualityName(quality), DlssUpgrade::QualityScreenPercentage(quality));
            return true;
        }

        void UpdateDlssFeatureRebuild()
        {
            if (!DlssUpgrade::Armed())
                return;

            auto* world = SDK::UWorld::GetWorld();
            if (!world)
                return;   // no world yet - the survey and any pending request wait for one

            if (!NgxSurveyDone)
                SurveyNgxConsoleVariables();

            // Everything past this point writes to the engine, and none of it may happen before
            // the game's own DLSS plugin has built its first feature - see the gate above. A
            // pending rebuild request is left raised on purpose while this returns.
            if (!GameHasBuiltDlssFeature())
                return;

            const ULONGLONG now = GetTickCount64();

            // The verdict on what the first nudge actually caused. Both counters are raised
            // by our own NGX detours, so this measures the plugin's reaction rather than our
            // intent: featuresCreated > 0 means the DLSS feature really was re-created (the
            // preset landed), callbackCalls > 0 means the engine additionally re-asked for
            // the optimal settings in the same rebuild - which is the only way a quality-mode
            // change (a different render resolution) can take effect without a resolution or
            // DLSS-mode change. Logged exactly once; after that the numbers are in the
            // overlay anyway.
            if (DlssRebuildProbePending && now - DlssRebuildNudgeTime >= DlssRebuildProbeMs) {
                DlssRebuildProbePending = false;

                const DlssUpgrade::Status after = DlssUpgrade::GetStatus();
                const uint64_t callbackDelta = after.callbackCalls - DlssRebuildProbeCallbacks;
                const uint64_t featureDelta = after.featuresCreated - DlssRebuildProbeFeatures;

                const char* verdict =
                    featureDelta == 0
                        ? "the plugin did NOT rebuild - neither preset nor quality applies live on this build."
                    : callbackDelta == 0
                        ? "the feature was rebuilt but the engine did not re-query the optimal settings: a PRESET "
                          "change applies live, and a QUALITY change only does because r.ScreenPercentage is driven "
                          "alongside it (see the r.ScreenPercentage lines)."
                        : "the engine re-queried the optimal settings AND the feature was rebuilt: preset and "
                          "quality both apply live on this build.";

                LOG_INFO("Upscaler: one second after the first {} nudge: {} optimal-settings callback(s), {} DLSS "
                         "feature(s) created - {}",
                         NarrowAscii(DlssRebuildVariable), callbackDelta, featureDelta, verdict);
            }

            // Second half of a nudge that is already under way. Restoring takes priority over
            // starting another one, so a burst of overlay changes cannot leave the plugin's
            // variable parked at the substitute value.
            if (DlssRebuildRestorePending) {
                if (now - DlssRebuildNudgeTime < DlssRebuildRestoreMs)
                    return;

                SetConsoleVariable(world, DlssRebuildVariable, DlssRebuildRestoreValue);
                DlssRebuildRestorePending = false;
                DlssUpgrade::NotifyRebuildPerformed();
                return;
            }

            // The render resolution FIRST, the rebuild second. A feature that is re-created
            // after the new screen percentage is in place is created at the new resolution; the
            // other order would build one at the old size and need a second rebuild. The
            // return only happens for the one-shot probe after the very first write, and the
            // rebuild request is untouched by it - the nudge follows one window later.
            if (UpdateScreenPercentage(world, now))
                return;

            if (!DlssUpgrade::ConsumeRebuildRequest())
                return;

            // The request is dropped rather than retried: nothing about this build is going
            // to change while it runs, so a request that cannot be honoured now never can.
            if (!DlssRebuildUsable || DlssRebuildRefused)
                return;

            const SDK::FString variable(DlssRebuildVariable);
            const int32_t original = SDK::UKismetSystemLibrary::GetConsoleVariableIntValue(variable);

            // Any different value does the job - it is restored either way - so the two that
            // are valid under every DLSS plugin numbering (and under every preset numbering)
            // are the safe choice. Nothing here has to mean anything to the plugin: the
            // preset and quality that get rendered are the ones our NGX hooks write.
            const int32_t nudged = (original == 0) ? 1 : 0;

            // Baseline BEFORE the write - the plugin may well rebuild synchronously inside
            // the console command.
            if (!DlssRebuildProbeTaken) {
                const DlssUpgrade::Status before = DlssUpgrade::GetStatus();
                DlssRebuildProbeCallbacks = before.callbackCalls;
                DlssRebuildProbeFeatures = before.featuresCreated;
            }

            SetConsoleVariable(world, DlssRebuildVariable, nudged);

            // Proof, not hope. A shipping build refuses cheat-flagged variables and a console
            // write loses against a variable the plugin set at a higher priority; in both
            // cases the command is swallowed without an error. If the value did not move
            // there is nothing to restore and no reason to try this again.
            if (SDK::UKismetSystemLibrary::GetConsoleVariableIntValue(variable) != nudged) {
                DlssRebuildRefused = true;

                DlssUpgrade::EngineBridge bridge = DlssUpgrade::GetEngineBridge();
                bridge.available = false;
                DlssUpgrade::PublishEngineBridge(bridge);

                LOG_INFO("Upscaler: {} exists but did not accept a write (read back {}, wrote {}). Live apply is off; "
                         "quality and preset changes wait for the game's own next upscaler reconfiguration.",
                         NarrowAscii(DlssRebuildVariable),
                         SDK::UKismetSystemLibrary::GetConsoleVariableIntValue(variable), nudged);
                return;
            }

            DlssRebuildRestoreValue = original;
            DlssRebuildRestorePending = true;
            DlssRebuildNudgeTime = now;

            // Only the first nudge is measured; later ones happen while the counters are
            // already moving for other reasons and would prove nothing.
            if (!DlssRebuildProbeTaken) {
                DlssRebuildProbeTaken = true;
                DlssRebuildProbePending = true;
            }
        }

        // ---- [Upscaler] RestoreDLSS - the plugin-API fallback for the start-up reset ------
        //
        // upscaler.cpp spoofs the game's own "may I use DLSS?" check so the answer is yes
        // before the DLSS plugin has finished initialising. Game update 1.0.7 changed the
        // code around that call site and the byte pattern no longer matches, so on 1.0.7 the
        // midhook is simply not installed: the game asks too early, gets a no, silently falls
        // back to FSR 1 and saves that as the player's choice. Without DLSS the mod's own
        // NGX hooks never see an evaluate either, so frame generation stays dead as well.
        //
        // This is the second route to the same result, and it needs no pattern at all. The
        // game ships NVIDIA's DLSS plugin, whose Blueprint library UDLSSLibrary is part of
        // the SDK, and that library is the plugin's OWN public API - it survives a game
        // update as long as the plugin is still there. Once the game has a world:
        //
        //   IsDLSSSupported()  says whether this machine could run DLSS at all (driver, GPU,
        //                      no capture tool). By now the plugin IS initialised, so unlike
        //                      the start-up check this answer is the true one.
        //   GetDLSSMode() / IsDLSSEnabled()
        //                      say whether DLSS is currently off. Supported AND off is the
        //                      fingerprint of the reset: nobody who can run DLSS ends up
        //                      with it disabled by accident on a fresh boot.
        //   EnableDLSS(true) + SetDLSSMode(world, mode)
        //                      switch it back on.
        //
        // WHICH MODE. Not the one the player had: the game persists its graphics settings in
        // FAibouSettingSaveData_Graphics (UpscalingType / UpscalingQualityType) and the reset
        // has already overwritten that with AMD_FFSR1 by the time we run - reading it back
        // would restore FSR 1, which is the bug. UAibouGameSettingsSubsystem::SetUpscalingMethod
        // would be the game's own route, but it is an instance method on a subsystem that
        // would have to be found by scanning the object array, and object searches from this
        // tick path are what froze the game before the logos once already. So: a sensible
        // default, chosen from what the plugin says it supports, and a log line that says in
        // plain words that the mode is ours and the menu is one click away.
        //
        // ONE ATTEMPT PER SESSION, and no fighting. The write is read back, and a second look
        // a few seconds later reports whether the game took DLSS off again (its own settings
        // pass running after ours) - both as a single line. Re-asserting would mean flipping
        // the upscaler under a player who deliberately chose FSR or TSR.
        //
        // Interaction with the rest of [Upscaler]: nothing here touches the render
        // resolution. If QualityMode is set, the r.ScreenPercentage driver above takes over as
        // soon as the restored DLSS has built its first feature - which is what the gate in
        // UpdateDlssFeatureRebuild waits for - and overrides whatever screen percentage the mode
        // restored here implies; if it is "Off", the restored mode's own percentage stands.
        // RenderPreset and UpgradeDLSS act on the DLSS feature when it is created, which is
        // exactly what
        // switching DLSS back on causes - so both apply to the restored DLSS without help.

        // How long the first world is left alone before the check runs. The game applies its
        // saved graphics settings during boot (ApplySettingsByBoot), and a restore that lands
        // BEFORE that pass would simply be overwritten by it. A single frame would be enough
        // for the API to be callable; this is about being last, not about being ready.
        constexpr ULONGLONG DlssRestoreSettleMs = 2000;

        // ...and how long after the restore the result is looked at once more. Purely a log
        // line: it decides between "restored" and "restored, then taken back", which are
        // completely different problems for whoever reads the log.
        constexpr ULONGLONG DlssRestoreVerifyMs = 3000;

        bool             DlssRestoreDone = false;            // the one attempt has happened
        bool             DlssRestoreVerifyPending = false;
        ULONGLONG        DlssRestoreFirstWorld = 0;
        ULONGLONG        DlssRestoreTime = 0;
        SDK::EUDLSSMode  DlssRestoreMode = SDK::EUDLSSMode::Off;

        const char* DlssModeName(SDK::EUDLSSMode mode)
        {
            switch (mode) {
            case SDK::EUDLSSMode::Off:              return "Off";
            case SDK::EUDLSSMode::Auto:             return "Auto";
            case SDK::EUDLSSMode::DLAA:             return "DLAA";
            case SDK::EUDLSSMode::UltraQuality:     return "Ultra Quality";
            case SDK::EUDLSSMode::Quality:          return "Quality";
            case SDK::EUDLSSMode::Balanced:         return "Balanced";
            case SDK::EUDLSSMode::Performance:      return "Performance";
            case SDK::EUDLSSMode::UltraPerformance: return "Ultra Performance";
            default:                                return "unknown";
            }
        }

        // Dumper-7's generated UDLSSLibrary wrappers dereference the UFunction they looked up
        // without checking it, so a function that is not in THIS build's plugin - or a plugin
        // that is not loaded at all - would be a null dereference rather than a failed call.
        // Same reason and same shape as KismetConsoleFunctionsResolved above; the difference
        // is that here every single call is resolved individually, because which of these
        // functions exists depends on the DLSS plugin version the game shipped.
        //
        // Returns false when the call could not be made, so no caller ever mistakes a
        // zero-initialised parameter block for an answer. The FunctionFlags |= 0x400 dance is
        // what the generated wrappers do: it forces the native implementation to run.
        bool CallDlssLibrary(const char* name, void* params)
        {
            auto* library = SDK::UDLSSLibrary::StaticClass();
            if (!library)
                return false;

            SDK::UFunction* function = library->GetFunction("DLSSLibrary", name);
            auto* defaultObject = SDK::UDLSSLibrary::GetDefaultObj();
            if (!function || !defaultObject)
                return false;

            const auto flags = function->FunctionFlags;
            function->FunctionFlags |= 0x400;
            defaultObject->ProcessEvent(function, params);
            function->FunctionFlags = flags;
            return true;
        }

        // The three shapes the library's getters have. std::nullopt means "not on this
        // build", which is a different answer from false and has to stay distinguishable.
        std::optional<bool> DlssLibraryBool(const char* name)
        {
            struct Params
            {
                bool ReturnValue = false;
            };
            static_assert(sizeof(Params) == 0x1);

            Params params{};
            if (!CallDlssLibrary(name, &params))
                return std::nullopt;
            return params.ReturnValue;
        }

        std::optional<SDK::EUDLSSMode> DlssLibraryMode(const char* name)
        {
            struct Params
            {
                SDK::EUDLSSMode ReturnValue = SDK::EUDLSSMode::Off;
            };
            static_assert(sizeof(Params) == 0x1);

            Params params{};
            if (!CallDlssLibrary(name, &params))
                return std::nullopt;
            return params.ReturnValue;
        }

        std::optional<bool> DlssModeSupported(SDK::EUDLSSMode mode)
        {
            struct Params
            {
                SDK::EUDLSSMode DLSSMode{};
                bool            ReturnValue = false;
            };
            static_assert(sizeof(Params) == 0x2);

            Params params{ .DLSSMode = mode };
            if (!CallDlssLibrary("IsDLSSModeSupported", &params))
                return std::nullopt;
            return params.ReturnValue;
        }

        bool EnableDlss(bool enabled)
        {
            struct Params
            {
                bool bEnabled = false;
            };
            static_assert(sizeof(Params) == 0x1);

            Params params{ .bEnabled = enabled };
            return CallDlssLibrary("EnableDLSS", &params);
        }

        bool SetDlssMode(SDK::UObject* world, SDK::EUDLSSMode mode)
        {
            struct Params
            {
                SDK::UObject*   WorldContextObject = nullptr;
                SDK::EUDLSSMode DLSSMode{};
                uint8_t         Pad_9[0x7]{};
            };
            static_assert(sizeof(Params) == 0x10);

            Params params{ .WorldContextObject = world, .DLSSMode = mode };
            return CallDlssLibrary("SetDLSSMode", &params);
        }

        // Quality first because it is the mode a player who enables DLSS at all almost
        // always wants, and because it is the one every DLSS version supports. Auto lets the
        // plugin decide from the resolution, which is a fine second choice; the faster modes
        // follow so that even a machine whose plugin refuses Quality (it can, at very high
        // resolutions) still gets DLSS instead of a log line. DLAA is last: it is the one
        // mode that COSTS performance, and picking it for someone by accident would look
        // like the mod made the game slower.
        constexpr SDK::EUDLSSMode DlssRestoreCandidates[] = {
            SDK::EUDLSSMode::Quality,
            SDK::EUDLSSMode::Auto,
            SDK::EUDLSSMode::Balanced,
            SDK::EUDLSSMode::Performance,
            SDK::EUDLSSMode::UltraPerformance,
            SDK::EUDLSSMode::DLAA,
        };

        // What the plugin itself would default to is the better answer where it can be had -
        // it is what the game's own menu would have offered. Falls through to the list above
        // when that function is missing, answers Off, or names a mode this machine cannot do.
        SDK::EUDLSSMode ChooseDlssRestoreMode()
        {
            const std::optional<SDK::EUDLSSMode> pluginDefault = DlssLibraryMode("GetDefaultDLSSMode");
            if (pluginDefault && *pluginDefault != SDK::EUDLSSMode::Off) {
                const std::optional<bool> supported = DlssModeSupported(*pluginDefault);
                // No IsDLSSModeSupported on this build means the question cannot be asked,
                // not that the answer is no - the plugin's own default is trusted then.
                if (!supported || *supported)
                    return *pluginDefault;
            }

            for (const SDK::EUDLSSMode candidate : DlssRestoreCandidates) {
                const std::optional<bool> supported = DlssModeSupported(candidate);
                if (!supported)
                    return SDK::EUDLSSMode::Quality;   // cannot ask; the safe default it is
                if (*supported)
                    return candidate;
            }

            // Every mode reported unsupported although IsDLSSSupported said yes. Contradictory,
            // so the write is attempted anyway and the readback below decides.
            return SDK::EUDLSSMode::Quality;
        }

        void UpdateDlssRestore()
        {
            // Checked before the "done" flags so that turning the key off on an F5 reload
            // also cancels the pending verification - which would otherwise log about a
            // feature the user has just disabled.
            if (!Config::RestoreDLSS)
                return;
            if (DlssRestoreDone && !DlssRestoreVerifyPending)
                return;

            auto* world = SDK::UWorld::GetWorld();
            if (!world)
                return;   // no world yet - the plugin API needs one, and so does the check

            const ULONGLONG now = GetTickCount64();
            if (DlssRestoreFirstWorld == 0) {
                DlssRestoreFirstWorld = now;
                return;
            }

            // Second look at what the restore achieved. One line either way, then done.
            if (DlssRestoreVerifyPending) {
                if (now - DlssRestoreTime < DlssRestoreVerifyMs)
                    return;
                DlssRestoreVerifyPending = false;

                const std::optional<SDK::EUDLSSMode> mode = DlssLibraryMode("GetDLSSMode");
                if (!mode)
                    return;   // cannot ask any more; nothing useful to say

                if (*mode != SDK::EUDLSSMode::Off) {
                    LOG_INFO("Upscaler: DLSS is still on {} seconds after the restore (mode {}) - it held.",
                             DlssRestoreVerifyMs / 1000, DlssModeName(*mode));
                }
                else {
                    LOG_WARN("Upscaler: the game switched DLSS off again after the restore - its own graphics settings "
                             "pass ran later and won. Select DLSS once in the graphics menu; nothing is retried here, "
                             "because a mod that keeps re-enabling DLSS would flip the upscaler under a player who "
                             "chose FSR or TSR on purpose.");
                }
                return;
            }

            if (DlssRestoreDone)
                return;
            if (now - DlssRestoreFirstWorld < DlssRestoreSettleMs)
                return;

            // Recorded before the work, not after: whatever happens below, this runs once.
            DlssRestoreDone = true;

            const std::optional<bool> supported = DlssLibraryBool("IsDLSSSupported");
            if (!supported) {
                LOG_INFO("Upscaler: RestoreDLSS found no usable UDLSSLibrary on this build (the DLSS plugin's "
                         "Blueprint library did not answer) - nothing is restored. If the graphics menu offers DLSS, "
                         "select it there once.");
                return;
            }
            if (!*supported) {
                LOG_INFO("Upscaler: RestoreDLSS asked the DLSS plugin and it reports DLSS as not supported on this "
                         "machine (driver, GPU, or an API capture tool is active) - nothing to restore.");
                return;
            }

            const std::optional<bool>            enabled = DlssLibraryBool("IsDLSSEnabled");
            const std::optional<SDK::EUDLSSMode> mode = DlssLibraryMode("GetDLSSMode");
            if (!enabled && !mode) {
                LOG_WARN("Upscaler: RestoreDLSS cannot tell whether DLSS is on - neither IsDLSSEnabled nor GetDLSSMode "
                         "is in this build's DLSS plugin. Nothing is changed; a blind EnableDLSS would risk turning "
                         "DLSS on for someone who chose FSR or TSR deliberately.");
                return;
            }

            // The mode is the stronger signal where both exist: IsDLSSEnabled is a flag the
            // plugin keeps, the mode is what it will actually run.
            const bool dlssOff = mode ? (*mode == SDK::EUDLSSMode::Off) : !*enabled;
            if (!dlssOff) {
                LOG_INFO("Upscaler: RestoreDLSS - DLSS is already on (mode {}), the start-up reset did not strike. "
                         "Nothing changed.", mode ? DlssModeName(*mode) : "unknown");
                return;
            }

            const SDK::EUDLSSMode wanted = ChooseDlssRestoreMode();

            // EnableDLSS first, SetDLSSMode second: depending on plugin version EnableDLSS
            // restores whatever mode it remembers, so the explicit mode has to be the last
            // word. Both are optional - a build with only one of them still gets DLSS back.
            const bool enableCalled = EnableDlss(true);
            const bool modeCalled = SetDlssMode(world, wanted);
            if (!enableCalled && !modeCalled) {
                LOG_WARN("Upscaler: RestoreDLSS found neither EnableDLSS nor SetDLSSMode in this build's DLSS plugin - "
                         "DLSS cannot be switched on from here. Select DLSS once in the graphics menu.");
                return;
            }

            // Proof, not hope. The plugin can refuse both calls without an error - it does
            // exactly that while it considers DLSS unavailable - and a claim of success that
            // the player can see is false would be worse than no line at all.
            const std::optional<SDK::EUDLSSMode> after = DlssLibraryMode("GetDLSSMode");
            const std::optional<bool>            enabledAfter = DlssLibraryBool("IsDLSSEnabled");
            if (!after && !enabledAfter) {
                // Cannot happen while the check above found one of the two, so this is the
                // paranoid branch - and it must not claim either outcome.
                LOG_WARN("Upscaler: RestoreDLSS asked the plugin for DLSS (mode {}), and no getter is left to confirm "
                         "the result with. Whether it took shows in the overlay's \"DLSS runtime in use\" line.",
                         DlssModeName(wanted));
                return;
            }

            const bool onNow = after ? (*after != SDK::EUDLSSMode::Off) : *enabledAfter;
            if (!onNow) {
                LOG_WARN("Upscaler: RestoreDLSS asked the plugin for DLSS (mode {}) and it stayed off (readback {}). "
                         "Select DLSS once in the graphics menu - the mod does not try again.",
                         DlssModeName(wanted), after ? DlssModeName(*after) : "unknown");
                return;
            }

            DlssRestoreMode = after ? *after : wanted;
            DlssRestoreTime = now;
            DlssRestoreVerifyPending = true;

            LOG_INFO("Upscaler: restored DLSS (mode {}) - pick your preferred mode once in the graphics menu; the game "
                     "forgot it because of its own start-up bug. That mode is the mod's pick, not yours: the game had "
                     "already saved the FSR 1 fallback over your choice, so there was nothing left to read back.",
                     DlssModeName(DlssRestoreMode));
            if (DlssUpgrade::Armed() && DlssUpgrade::GetStatus().quality >= 0)
                LOG_INFO("Upscaler: [Upscaler] QualityMode is set, so the render resolution is taken over by the "
                         "r.ScreenPercentage driver from here on and the restored mode only decides what DLSS calls "
                         "itself.");
        }

        // ---- [Engine] CVars - survey and generic console-variable injector ---------------
        //
        // Two halves that share one mechanism (the game-thread console bridge above) and one
        // trigger (the first UWorld).
        //
        // The SURVEY is read-only and always runs, once per session: a fixed candidate list
        // of UE5 RHI/parallel-rendering variables is asked for its stringified value, and
        // every name that answers is written to the log with that value. An unregistered
        // variable answers with an EMPTY string, which is what makes this a pure read - no
        // sentinel write, nothing to restore, nothing left behind. The point is a factual
        // basis: which of these names exist in THIS Shipping build, and what are their
        // defaults, before anything is changed.
        //
        // The INJECTOR is the [Engine] CVars key. It is deliberately dumb: it does not know
        // what any of these variables mean, it does not validate ranges, and it does not
        // interpret values - the text right of the "=" is handed to the console verbatim.
        // What it does provide is the safety net around that: existence check before the
        // write, the game's own value captured once per name, a readback that turns a
        // swallowed write into a log line instead of a silent lie, and a restore of every
        // name that disappears from the list on an F5 reload. A wrong value can still glitch
        // or hang the game - that is the nature of a raw console write into a render-thread
        // configuration variable, and the INI says so.
        //
        // Everything below is per-entry isolated: a name that does not exist, a write that
        // is refused, a restore that fails - each costs one log line and leaves the other
        // entries alone.

        // The performance candidates. UE5 renamed and added several of these across 5.0-5.5
        // (r.RenderCommandPipe*, r.SceneCulling* are recent; r.RHICmd* go back to UE4), and
        // the game executable cannot be read from disk on a Game Pass install - so which of
        // them this build registers can only be found out from inside the process.
        constexpr const wchar_t* const EngineSurveyVariables[] = {
            L"r.RHICmdBypass",
            L"r.RHICmdWidth",
            L"r.RHICmdUseDeferredContexts",
            L"r.RHICmdUseParallelAlgorithms",
            L"r.RHICmdMergeSmallDeferredContexts",
            L"r.RHICmdMinCmdlistForParallelSubmit",
            L"r.RHICmdMinDrawsPerParallelCmdList",
            L"r.RHIThread.Enable",
            L"r.ParallelBasePass",
            L"r.ParallelPrePass",
            L"r.ParallelShadows",
            L"r.ParallelGatherShadowPrimitives",
            L"r.ParallelInitDynamicShadows",
            L"r.ParallelSingleLayerWaterPass",
            L"r.ParallelTranslucency",
            L"r.ParallelVelocity",
            L"r.ParallelShadowsNonWholeScene",
            L"r.RenderCommandPipeMode",
            L"r.RenderCommandPipe.SkeletalMesh",
            L"r.RenderCommandPipe.NiagaraDynamicData",
            L"r.SceneCulling",
            L"r.SceneCulling.Async.Query",
            L"r.SceneCulling.Async.Update",
            L"r.SceneRenderCleanUpMode",
            L"a.ParallelAnimEvaluation",
            L"a.ParallelAnimInterpolation",
            L"a.ParallelAnimUpdate",
            L"a.ParallelBlendPhysics",
            L"a.LerpBoneTransforms.ISPC",
            L"a.SkinnedAsset.ISPC",
            L"r.RHICmdFlushRenderThreadTasks",
            L"r.GTSyncType",
            L"r.OneFrameThreadLag",
            L"t.MaxFPS",
        };

        // Same idea as NgxNegativeControl: a name that cannot possibly be registered. If the
        // existence test reports a value for it, the test measures something other than
        // registration - every positive result from the same survey is worthless, and the
        // injector must not write anything on the strength of it.
        constexpr const wchar_t* EngineNegativeControl = L"r.BoR.DefinitelyNotRegistered";

        // A readback rarely comes back spelled the way it was written: an int variable
        // stringifies "8" as "8", a float one as "8.000000". Comparing as text would report
        // a refusal for a write that landed perfectly, so numbers are compared as numbers -
        // relative, because these values range from 0 to a frame-time cap.
        constexpr double ConsoleValueEpsilon = 1e-6;

        // What the game had before our first write, one entry per name we have touched.
        // Captured ONCE: after the first write the variable holds OUR value, and reading it
        // again would make the mod's own setting the "original". A handful of entries at
        // most, so a vector with a linear scan is the whole data structure.
        struct EngineCVarCapture
        {
            std::string key;        // lowercased name, for the case-insensitive lookup
            std::string name;       // as written in the INI, for the log
            std::string original;
        };

        std::vector<EngineCVarCapture> EngineCVarOriginals;

        // One parsed "name=value" pair.
        struct EngineCVarRequest
        {
            std::string key;
            std::string name;
            std::string value;
        };

        bool        EngineSurveyDone = false;
        bool        EngineConsoleUsable = false;   // survey ran AND the existence test is trustworthy
        bool        EngineSpecKnown = false;       // a list has been processed at least once
        std::string EngineSpecApplied;             // the list string that produced the current state

        // The reverse of NarrowAscii. Variable names and their values are ASCII by
        // construction here - the names are compiled in, and a value is rejected below
        // unless every character is printable ASCII - so widening is a cast per character.
        std::wstring WidenAscii(std::string_view text)
        {
            std::wstring out;
            out.reserve(text.size());
            for (const char c : text)
                out.push_back(static_cast<wchar_t>(static_cast<unsigned char>(c)));
            return out;
        }

        char LowerAsciiChar(char c)
        {
            return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
        }

        std::string LowerAscii(std::string_view text)
        {
            std::string out;
            out.reserve(text.size());
            for (const char c : text)
                out.push_back(LowerAsciiChar(c));
            return out;
        }

        bool EqualsAsciiNoCase(std::string_view a, std::string_view b)
        {
            if (a.size() != b.size())
                return false;
            for (size_t i = 0; i < a.size(); ++i) {
                if (LowerAsciiChar(a[i]) != LowerAsciiChar(b[i]))
                    return false;
            }
            return true;
        }

        std::string_view TrimAscii(std::string_view text)
        {
            const auto isSpace = [](char c) {
                return c == ' ' || c == '\t' || c == '\r' || c == '\n';
            };
            while (!text.empty() && isSpace(text.front()))
                text.remove_prefix(1);
            while (!text.empty() && isSpace(text.back()))
                text.remove_suffix(1);
            return text;
        }

        // Whole-string parse only: "8" and "-1" and "0.500000" are numbers, "8x" and "auto"
        // are not, and a partially parsed value must not be treated as one.
        bool ParseConsoleNumber(std::string_view text, double& out)
        {
            if (text.empty())
                return false;
            const char* last = text.data() + text.size();
            const auto result = std::from_chars(text.data(), last, out);
            return result.ec == std::errc{} && result.ptr == last;
        }

        bool ConsoleValuesEqual(std::string_view a, std::string_view b)
        {
            double x = 0.0;
            double y = 0.0;
            if (ParseConsoleNumber(a, x) && ParseConsoleNumber(b, y)) {
                const double magnitude = std::fabs(x) > 1.0 ? std::fabs(x) : 1.0;
                return std::fabs(x - y) <= ConsoleValueEpsilon * magnitude;
            }
            return EqualsAsciiNoCase(a, b);
        }

        // Empty means "not registered on this build" - see ConsoleVariableExists.
        std::string ReadConsoleVariable(const wchar_t* name)
        {
            return SDK::UKismetSystemLibrary::GetConsoleVariableStringValue(SDK::FString(name)).ToString();
        }

        // The string twin of the int/float SetConsoleVariable overloads above. Deliberately
        // named apart from them: the value must NOT go through a numeric round trip, because
        // that is exactly how "-1" turns into "-1.000000" and a string-valued variable turns
        // into garbage. Given a separate name so no implicit conversion can pick it by
        // accident either.
        void SetConsoleVariableRaw(SDK::UObject* world, const wchar_t* name, const std::string& value)
        {
            const std::wstring command = std::format(L"{} {}", name, WidenAscii(value));
            SDK::UKismetSystemLibrary::ExecuteConsoleCommand(world, SDK::FString(command.c_str()), nullptr);
        }

        void SurveyEngineConsoleVariables()
        {
            EngineSurveyDone = true;

            // Dumper-7's wrappers null-dereference a UFunction that is not in this build, so
            // the three console functions are resolved by hand before any of them is called.
            if (!KismetConsoleFunctionsResolved()) {
                LOG_INFO("Engine CVars: UKismetSystemLibrary does not expose all three console functions on this "
                         "build - the survey is skipped and [Engine] CVars stays inert.");
                return;
            }

            if (ConsoleVariableExists(EngineNegativeControl)) {
                LOG_INFO("Engine CVars: the survey's negative control reported a value - the existence test does not "
                         "mean what it should on this build. The survey and [Engine] CVars stay off.");
                return;
            }

            EngineConsoleUsable = true;

            LOG_INFO("Engine CVars: read-only survey of {} performance candidates - what THIS build registers, and "
                     "with which current value:", std::size(EngineSurveyVariables));

            int         found = 0;
            int         absent = 0;
            std::string missing;

            for (const wchar_t* name : EngineSurveyVariables) {
                const std::string value = ReadConsoleVariable(name);
                if (value.empty()) {
                    ++absent;
                    if (!missing.empty())
                        missing += ", ";
                    missing += NarrowAscii(name);
                    continue;
                }

                ++found;
                LOG_INFO("Engine CVars:   {} = {}", NarrowAscii(name), value);
            }

            if (found == 0)
                LOG_INFO("Engine CVars:   (none of them)");

            LOG_INFO("Engine CVars: not registered on this build ({} of {}): [{}]",
                     absent, std::size(EngineSurveyVariables), missing.empty() ? "none" : missing);
        }

        // Splits the INI string into pairs and drops everything that cannot be a console
        // write. The rejects are logged individually, because a silently ignored entry is
        // indistinguishable from a variable that had no effect.
        std::vector<EngineCVarRequest> ParseEngineCVarSpec(const std::string& spec)
        {
            std::vector<EngineCVarRequest> requests;

            // A console command is one line of space separated tokens, so a name or value
            // carrying whitespace or a control character would smuggle extra tokens into the
            // command. Names additionally have to look like names.
            const auto isPrintableValue = [](std::string_view text) {
                for (const char c : text) {
                    const auto byte = static_cast<unsigned char>(c);
                    if (byte <= ' ' || byte > '~')
                        return false;
                }
                return true;
            };
            const auto isVariableName = [](std::string_view text) {
                for (const char c : text) {
                    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
                        || (c >= '0' && c <= '9') || c == '.' || c == '_';
                    if (!ok)
                        return false;
                }
                return true;
            };

            size_t start = 0;
            while (start <= spec.size()) {
                const size_t comma = spec.find(',', start);
                const std::string_view entry =
                    TrimAscii(std::string_view(spec).substr(start, (comma == std::string::npos ? spec.size() : comma) - start));
                start = (comma == std::string::npos) ? spec.size() + 1 : comma + 1;

                if (entry.empty())
                    continue;   // trailing comma or "a=1,,b=2" - not worth a warning

                const size_t equals = entry.find('=');
                if (equals == std::string_view::npos) {
                    LOG_WARN("Engine CVars: \"{}\" is not a name=value pair - skipped.", entry);
                    continue;
                }

                const std::string_view name = TrimAscii(entry.substr(0, equals));
                const std::string_view value = TrimAscii(entry.substr(equals + 1));

                if (name.empty() || !isVariableName(name)) {
                    LOG_WARN("Engine CVars: \"{}\" is not a usable console variable name - skipped.", entry);
                    continue;
                }
                if (value.empty() || !isPrintableValue(value)) {
                    LOG_WARN("Engine CVars: \"{}\" has no single-token value - skipped. A value may not contain "
                             "spaces; one console write is one variable.", entry);
                    continue;
                }

                EngineCVarRequest request{ LowerAscii(name), std::string(name), std::string(value) };

                // A name listed twice would capture its own first write as the "original".
                const auto duplicate = std::find_if(requests.begin(), requests.end(),
                    [&](const EngineCVarRequest& other) { return other.key == request.key; });
                if (duplicate != requests.end()) {
                    LOG_WARN("Engine CVars: {} is listed more than once; the later value {} is ignored, {} stands.",
                             request.name, request.value, duplicate->value);
                    continue;
                }

                requests.push_back(std::move(request));
            }

            return requests;
        }

        void RestoreEngineCVar(SDK::UObject* world, const EngineCVarCapture& capture)
        {
            // Cannot happen while the capture is only taken after a positive existence test,
            // but writing an empty value would be a console command with no argument - which
            // PRINTS the variable rather than setting it, and would look like a success.
            if (capture.original.empty()) {
                LOG_WARN("Engine CVars: {} has no captured original value; it keeps the mod's value until the game "
                         "is restarted.", capture.name);
                return;
            }

            SetConsoleVariableRaw(world, WidenAscii(capture.name).c_str(), capture.original);

            const std::string after = ReadConsoleVariable(WidenAscii(capture.name).c_str());
            if (ConsoleValuesEqual(after, capture.original))
                LOG_INFO("Engine CVars: removed from the list - {} restored to {}.", capture.name, capture.original);
            else
                LOG_WARN("Engine CVars: {} could NOT be restored to {} (readback {}); it keeps that value until the "
                         "game is restarted.", capture.name, capture.original, after);
        }

        void ApplyEngineCVar(SDK::UObject* world, const EngineCVarRequest& request)
        {
            const std::wstring wideName = WidenAscii(request.name);

            if (!ConsoleVariableExists(wideName.c_str())) {
                LOG_WARN("Engine CVars: {} is not registered on this build - skipped. The survey block above lists "
                         "what is.", request.name);
                return;
            }

            const auto captured = std::find_if(EngineCVarOriginals.begin(), EngineCVarOriginals.end(),
                [&](const EngineCVarCapture& entry) { return entry.key == request.key; });

            std::string original;
            if (captured != EngineCVarOriginals.end()) {
                original = captured->original;
            }
            else {
                original = ReadConsoleVariable(wideName.c_str());
                EngineCVarOriginals.push_back(EngineCVarCapture{ request.key, request.name, original });
            }

            const std::string before = ReadConsoleVariable(wideName.c_str());
            if (ConsoleValuesEqual(before, request.value)) {
                LOG_INFO("Engine CVars: {} already reads {} - left alone (original {}).",
                         request.name, before, original);
                return;
            }

            SetConsoleVariableRaw(world, wideName.c_str(), request.value);

            // Proof, not hope. A Shipping build refuses cheat-flagged variables outright, a
            // render-thread variable can be guarded, and a value out of range is clamped -
            // all three are swallowed without an error, so the readback is the only verdict.
            const std::string after = ReadConsoleVariable(wideName.c_str());
            if (!ConsoleValuesEqual(after, request.value)) {
                LOG_WARN("Engine CVars: {} REFUSED {} (readback {}, original {}). A Shipping build rejects "
                         "cheat-flagged variables outright and clamps out-of-range values.",
                         request.name, request.value, after, original);

                // The variable did not move at all, so there is nothing to restore later and
                // keeping the capture would only produce a pointless write on the next
                // reload. A CLAMPED write did move it, and that capture is kept.
                if (ConsoleValuesEqual(after, original)) {
                    const auto stale = std::find_if(EngineCVarOriginals.begin(), EngineCVarOriginals.end(),
                        [&](const EngineCVarCapture& entry) { return entry.key == request.key; });
                    if (stale != EngineCVarOriginals.end())
                        EngineCVarOriginals.erase(stale);
                }
                return;
            }

            LOG_INFO("Engine CVars: applied {}: {} -> {}", request.name, original, after);
        }

        void ApplyEngineCVarSpec(SDK::UObject* world, const std::string& spec)
        {
            // Recorded before the work, not after: a list that somehow throws must not be
            // retried on every single tick.
            EngineSpecApplied = spec;
            EngineSpecKnown = true;

            const std::vector<EngineCVarRequest> wanted = ParseEngineCVarSpec(spec);

            if (!EngineConsoleUsable) {
                if (!wanted.empty())
                    LOG_WARN("Engine CVars: [Engine] CVars lists {} entries, but the console bridge is unusable on "
                             "this build - nothing is applied.", wanted.size());
                return;
            }

            // Restore FIRST. An entry that disappeared from the list has to go back before a
            // new entry is written, and if the same variable is both removed and re-added
            // with a different value, the restore must not undo the fresh write.
            for (size_t i = EngineCVarOriginals.size(); i > 0; --i) {
                const EngineCVarCapture& capture = EngineCVarOriginals[i - 1];
                const bool stillWanted = std::any_of(wanted.begin(), wanted.end(),
                    [&](const EngineCVarRequest& request) { return request.key == capture.key; });
                if (stillWanted)
                    continue;

                RestoreEngineCVar(world, capture);
                EngineCVarOriginals.erase(EngineCVarOriginals.begin() + static_cast<ptrdiff_t>(i - 1));
            }

            for (const EngineCVarRequest& request : wanted)
                ApplyEngineCVar(world, request);
        }

        void UpdateEngineCVars()
        {
            const std::string spec = Config::EngineCVars.Get();
            const bool specChanged = !EngineSpecKnown || spec != EngineSpecApplied;

            // The steady state of an untouched INI: two comparisons and out, no engine call
            // at all. The survey has run, the list is empty, and there is nothing to watch -
            // this deliberately does NOT re-assert its values, because a variable the engine
            // takes back is the engine's decision and fighting it would be a console command
            // per second for the rest of the session.
            if (EngineSurveyDone && !specChanged)
                return;

            auto* world = SDK::UWorld::GetWorld();
            if (!world)
                return;   // no world yet - the survey and the apply both wait for one

            if (!EngineSurveyDone)
                SurveyEngineConsoleVariables();

            if (specChanged)
                ApplyEngineCVarSpec(world, spec);
        }

        bool HandleHotkeys(bool gameWindowForeground)
        {
            if (!Config::CameraHotkeys || !gameWindowForeground) {
                ClearHotkeyState();
                return false;
            }

            const bool reset = WasPressed(VK_F10, F10WasDown);
            const bool decreaseFOV = WasPressed(VK_F6, F6WasDown);
            const bool increaseFOV = WasPressed(VK_F7, F7WasDown);
            const bool decreaseDistance = WasPressed(VK_F8, F8WasDown);
            const bool increaseDistance = WasPressed(VK_F9, F9WasDown);
            const bool decreaseHorizontal = WasPressed(VK_NUMPAD4, Numpad4WasDown);
            const bool increaseHorizontal = WasPressed(VK_NUMPAD6, Numpad6WasDown);
            const bool decreaseVertical = WasPressed(VK_NUMPAD2, Numpad2WasDown);
            const bool increaseVertical = WasPressed(VK_NUMPAD8, Numpad8WasDown);
            const bool arrowLeft = WasPressed(VK_LEFT, ArrowLeftWasDown);
            const bool arrowRight = WasPressed(VK_RIGHT, ArrowRightWasDown);
            const bool arrowUp = WasPressed(VK_UP, ArrowUpWasDown);
            const bool arrowDown = WasPressed(VK_DOWN, ArrowDownWasDown);
            const bool hasAdjustment = decreaseFOV || increaseFOV
                || decreaseDistance || increaseDistance
                || decreaseHorizontal || increaseHorizontal
                || decreaseVertical || increaseVertical
                || arrowLeft || arrowRight || arrowUp || arrowDown;

            if (!reset && !hasAdjustment)
                return false;

            const bool controlDown = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
            const bool altDown = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
            const bool shiftDown = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;

            // The Shift-based profiles take their position offsets from the
            // arrow keys: Windows suppresses Shift+Numpad through the legacy
            // NumLock translation, so that combination cannot be polled reliably.
            const bool shiftProfileModifier = shiftDown && !altDown;
            const bool effDecreaseHorizontal = decreaseHorizontal || (shiftProfileModifier && arrowLeft);
            const bool effIncreaseHorizontal = increaseHorizontal || (shiftProfileModifier && arrowRight);
            const bool effDecreaseVertical = decreaseVertical || (shiftProfileModifier && arrowDown);
            const bool effIncreaseVertical = increaseVertical || (shiftProfileModifier && arrowUp);
            const bool hasEffectiveAdjustment = decreaseFOV || increaseFOV
                || decreaseDistance || increaseDistance
                || effDecreaseHorizontal || effIncreaseHorizontal
                || effDecreaseVertical || effIncreaseVertical;

            // Bail before any profile mutation or warning: a bare arrow key
            // (or an arrow with the wrong modifier, e.g. Shift held while
            // navigating a menu) must stay a silent no-op.
            if (!reset && !hasEffectiveAdjustment)
                return false;

            if (shiftDown && altDown) {
                LOG_WARN("Camera Adjustments: Shift cannot be combined with Alt; hotkey ignored.");
                return false;
            }

            Settings* settings = &RuntimeSettings;
            const Settings* initialSettings = &InitialSettings;
            bool* useGameplayValues = nullptr;
            const bool* initialUseGameplayValues = nullptr;
            std::string_view profile = "Gameplay";

            // The warning is reserved for deliberate F-key presses; arrows stay
            // silent because they are plausible menu input.
            const bool deliberateKey = reset || decreaseFOV || increaseFOV
                || decreaseDistance || increaseDistance;

            if (shiftDown && controlDown) {
                if (!Config::AdjustObstructedCamera) {
                    if (deliberateKey)
                        LOG_WARN("Obstructed Camera Adjustments: Disabled in the INI; hotkey ignored.");
                    return false;
                }
                settings = &ObstructedSettings;
                initialSettings = &InitialObstructedSettings;
                useGameplayValues = &ObstructedUseGameplayValues;
                initialUseGameplayValues = &InitialObstructedUseGameplayValues;
                profile = "Obstructed";
            }
            else if (shiftDown) {
                if (!Config::AdjustVehicleCamera) {
                    if (deliberateKey)
                        LOG_WARN("Vehicle Camera Adjustments: Disabled in the INI; hotkey ignored.");
                    return false;
                }
                settings = &VehicleSettings;
                initialSettings = &InitialVehicleSettings;
                useGameplayValues = &VehicleUseGameplayValues;
                initialUseGameplayValues = &InitialVehicleUseGameplayValues;
                profile = "Vehicle";
            }
            // Ctrl+Alt is also what AltGr reports on many layouts, which makes
            // the combat profile reachable with a single modifier key.
            else if (controlDown && altDown) {
                if (!Config::AdjustCombatCamera) {
                    LOG_WARN("Combat Camera Adjustments: Disabled in the INI; hotkey ignored.");
                    return false;
                }
                settings = &CombatSettings;
                initialSettings = &InitialCombatSettings;
                useGameplayValues = &CombatUseGameplayValues;
                initialUseGameplayValues = &InitialCombatUseGameplayValues;
                profile = "Combat";
            }
            else if (controlDown) {
                settings = &KuAttackSettings;
                initialSettings = &InitialKuAttackSettings;
                useGameplayValues = &KuAttackUseGameplayValues;
                initialUseGameplayValues = &InitialKuAttackUseGameplayValues;
                profile = "Ku Attack";
            }
            else if (altDown) {
                settings = &FinisherSettings;
                initialSettings = &InitialFinisherSettings;
                useGameplayValues = &FinisherUseGameplayValues;
                initialUseGameplayValues = &InitialFinisherUseGameplayValues;
                profile = "Finisher";
            }

            const Settings previousSettings = *settings;
            const bool previousUseGameplayValues = useGameplayValues && *useGameplayValues;

            if (reset) {
                *settings = *initialSettings;
                if (useGameplayValues)
                    *useGameplayValues = *initialUseGameplayValues;
            }
            else {
                if (useGameplayValues && *useGameplayValues) {
                    // Seed from what is currently rendered so the first edit
                    // does not pop (during a fight that is the combat profile).
                    *settings = *ActiveGameplaySettings();
                    *useGameplayValues = false;
                }

                if (decreaseFOV)
                    settings->FOVOffset = std::clamp(settings->FOVOffset - Config::CameraFOVStep.Get(), -60.0f, 60.0f);
                if (increaseFOV)
                    settings->FOVOffset = std::clamp(settings->FOVOffset + Config::CameraFOVStep.Get(), -60.0f, 60.0f);
                if (decreaseDistance)
                    settings->DistanceOffset = std::clamp(settings->DistanceOffset - Config::CameraDistanceStep.Get(), -500.0f, 2000.0f);
                if (increaseDistance)
                    settings->DistanceOffset = std::clamp(settings->DistanceOffset + Config::CameraDistanceStep.Get(), -500.0f, 2000.0f);
                if (effDecreaseHorizontal)
                    settings->HorizontalOffset = std::clamp(settings->HorizontalOffset - Config::CameraPositionStep.Get(), MinPositionOffset, MaxPositionOffset);
                if (effIncreaseHorizontal)
                    settings->HorizontalOffset = std::clamp(settings->HorizontalOffset + Config::CameraPositionStep.Get(), MinPositionOffset, MaxPositionOffset);
                if (effDecreaseVertical)
                    settings->VerticalOffset = std::clamp(settings->VerticalOffset - Config::CameraPositionStep.Get(), MinPositionOffset, MaxPositionOffset);
                if (effIncreaseVertical)
                    settings->VerticalOffset = std::clamp(settings->VerticalOffset + Config::CameraPositionStep.Get(), MinPositionOffset, MaxPositionOffset);
            }

            const bool changed = SettingsDiffer(*settings, previousSettings)
                || (useGameplayValues && *useGameplayValues != previousUseGameplayValues);
            if (changed) {
                // Hotkey edits must read as instant; only the automatic
                // profile transitions are eased.
                if (profile == "Gameplay" || profile == "Combat" || profile == "Obstructed")
                    BlendInitialized = false;

                if (profile == "Gameplay")
                    LogSettings(reset ? "F10 reset" : "hotkey");
                else
                    LogProfileSettings(profile, *settings, *useGameplayValues, reset ? "F10 reset" : "hotkey");

                if (profile == "Gameplay" && LastCameraProfile == CameraProfile::Combat)
                    LOG_INFO("Camera Adjustments: The combat profile is on screen; hold Ctrl+Alt (AltGr) to adjust it.");
                else if (profile == "Gameplay" && LastCameraProfile == CameraProfile::Vehicle && !VehicleUseGameplayValues)
                    LOG_INFO("Camera Adjustments: The vehicle profile is on screen; hold Shift to adjust it.");
                else if (profile == "Gameplay" && LastCameraProfile == CameraProfile::Obstructed)
                    LOG_INFO("Camera Adjustments: The obstructed profile is on screen; hold Ctrl+Shift to adjust it.");
            }
            return changed;
        }

        // The vehicle interior keeps the player as the view target and only
        // blends the camera, so the profile trigger is the game's own
        // "is in vehicle" flag, polled through its Lua command interface.
        ULONGLONG LastVehicleInteriorPoll = 0;

        void UpdateVehicleInteriorState()
        {
            if (!Config::AdjustVehicleCamera || VehicleUseGameplayValues || !IsUsableActivePlayer()) {
                PlayerInVehicleInterior = false;
                return;
            }

            // The poll is a ProcessEvent dispatch through the game's Lua
            // command interface; entering or leaving the interior is not a
            // sub-200 ms event, so it does not need the full input-poll rate.
            const ULONGLONG now = GetTickCount64();
            if (LastVehicleInteriorPoll != 0 && now - LastVehicleInteriorPoll < 200)
                return;
            LastVehicleInteriorPoll = now;

            auto* commandDefault = SDK::UAibouLuaObjectVehicleCommand::GetDefaultObj();
            if (!commandDefault || !commandDefault->Class)
                return;

            static SDK::UFunction* function = nullptr;
            if (!function)
                function = commandDefault->Class->GetFunction("AibouLuaObjectVehicleCommand", "GetIsInVehicle");
            if (!function)
                return;

            struct Params
            {
                bool ReturnValue = false;
            };
            static_assert(sizeof(Params) == 0x1);

            Params params{};
            const auto flags = function->FunctionFlags;
            function->FunctionFlags |= 0x400;
            commandDefault->ProcessEvent(function, &params);
            function->FunctionFlags = flags;
            PlayerInVehicleInterior = params.ReturnValue;
        }

        // The engine's global mouse smoothing lives on the UInputSettings CDO;
        // PlayerInput re-reads the flag every input tick, so flipping the CDO
        // bit applies immediately. The original value is kept for the F5
        // toggle back to false.
        SDK::UInputSettings* MouseSmoothingSettings = nullptr;
        int MouseSmoothingSettingsIndex = -1;
        bool OriginalMouseSmoothing = false;
        bool MouseSmoothingOverridden = false;

        void UpdateMouseSmoothingOverride()
        {
            const bool settingsUsable = MouseSmoothingOverridden
                && IsUsableObjectOfClass(
                    MouseSmoothingSettings,
                    MouseSmoothingSettingsIndex,
                    CachedClass<&SDK::UInputSettings::StaticClass>()
                );

            if (!Config::DisableMouseSmoothing) {
                if (settingsUsable) {
                    MouseSmoothingSettings->bEnableMouseSmoothing = OriginalMouseSmoothing;
                    LOG_INFO("Camera Smoothing: Restored the game's mouse smoothing setting.");
                }
                MouseSmoothingOverridden = false;
                MouseSmoothingSettings = nullptr;
                MouseSmoothingSettingsIndex = -1;
                return;
            }

            if (settingsUsable) {
                // Reassert every poll in case the game rewrites its settings.
                MouseSmoothingSettings->bEnableMouseSmoothing = false;
                return;
            }

            auto* settings = SDK::UInputSettings::GetDefaultObj();
            if (!settings)
                return;

            MouseSmoothingSettings = settings;
            MouseSmoothingSettingsIndex = settings->Index;
            OriginalMouseSmoothing = settings->bEnableMouseSmoothing != 0;
            MouseSmoothingOverridden = true;
            LOG_INFO(
                "Camera Smoothing: Disabled the engine's mouse smoothing (was {}).",
                OriginalMouseSmoothing
            );
            settings->bEnableMouseSmoothing = false;
        }

        // Spring arms whose lag flags are overridden, with the game's original
        // flag values so an F5 toggle back to false restores them exactly.
        struct LagOverrideEntry
        {
            SDK::USpringArmComponent* Arm = nullptr;
            int Index = -1;
            bool OriginalCameraLag = false;
            bool OriginalRotationLag = false;
        };
        LagOverrideEntry LagOverrides[4]{};
        int LagOverrideCount = 0;

        void OverrideSpringArmLag(SDK::USpringArmComponent* arm)
        {
            if (!arm)
                return;

            for (int i = 0; i < LagOverrideCount; ++i) {
                if (LagOverrides[i].Arm == arm && LagOverrides[i].Index == arm->Index) {
                    // Reassert every poll: the game re-enables lag on its own
                    // (e.g. after lift rides via SetPlayerCameraLagEnabled).
                    arm->bEnableCameraLag = false;
                    arm->bEnableCameraRotationLag = false;
                    return;
                }
            }

            // Compact on every add so a recycled object slot cannot restore
            // flags captured from a previous arm.
            int alive = 0;
            for (int i = 0; i < LagOverrideCount; ++i) {
                if (IsUsableObject(LagOverrides[i].Arm, LagOverrides[i].Index))
                    LagOverrides[alive++] = LagOverrides[i];
            }
            LagOverrideCount = alive;
            if (LagOverrideCount >= static_cast<int>(std::size(LagOverrides)))
                return;

            LagOverrides[LagOverrideCount++] = {
                arm,
                arm->Index,
                arm->bEnableCameraLag != 0,
                arm->bEnableCameraRotationLag != 0,
            };
            LOG_INFO(
                "Camera Smoothing: Disabled camera lag on {} (position lag was {}, rotation lag was {}).",
                arm->GetName(),
                arm->bEnableCameraLag != 0,
                arm->bEnableCameraRotationLag != 0
            );
            arm->bEnableCameraLag = false;
            arm->bEnableCameraRotationLag = false;
        }

        void RestoreSpringArmLag()
        {
            if (LagOverrideCount == 0)
                return;

            for (int i = 0; i < LagOverrideCount; ++i) {
                if (!IsUsableObject(LagOverrides[i].Arm, LagOverrides[i].Index))
                    continue;
                LagOverrides[i].Arm->bEnableCameraLag = LagOverrides[i].OriginalCameraLag;
                LagOverrides[i].Arm->bEnableCameraRotationLag = LagOverrides[i].OriginalRotationLag;
            }
            LagOverrideCount = 0;
            LOG_INFO("Camera Smoothing: Restored the game's camera lag settings.");
        }

        // Clears the spring-arm lag flags so the camera follows input 1:1
        // instead of easing behind it (the "sway" that is most noticeable
        // with mouse input). Runs from the input poll on the game thread.
        void UpdateCameraLagOverride()
        {
            if (!Config::DisableCameraLag) {
                RestoreSpringArmLag();
                return;
            }

            if (IsUsablePlayerCamera() && PlayerCamera->CameraBoom)
                OverrideSpringArmLag(PlayerCamera->CameraBoom);

            if (!IsUsableCameraManager())
                return;

            // The buddy and vehicle cameras render through their own booms
            // while they hold the view target.
            auto* target = PlayerCameraManager->ViewTarget.Target;
            if (!target)
                return;
            if (const auto* buddyClass = CachedClass<&SDK::AAibouAIBuddy::StaticClass>();
                buddyClass && target->IsA(buddyClass)) {
                const auto* buddy = static_cast<const SDK::AAibouAIBuddy*>(target);
                if (buddy->BuddyCamera)
                    OverrideSpringArmLag(buddy->BuddyCamera->CameraBoom);
            }
            else if (const auto* vehicleClass = CachedClass<&SDK::AAibouVehicle::StaticClass>();
                vehicleClass && target->IsA(vehicleClass)) {
                const auto* vehicle = static_cast<const SDK::AAibouVehicle*>(target);
                if (vehicle->VehicleCamera)
                    OverrideSpringArmLag(vehicle->VehicleCamera->CameraBoom);
            }
        }

        void FindActiveGameplayCamera()
        {
            const ULONGLONG now = GetTickCount64();
            if (now - LastCameraSearch < CameraSearchIntervalMs)
                return;
            LastCameraSearch = now;

            auto* world = SDK::UWorld::GetWorld();
            if (!world)
                return;

            if (Config::AdjustCamera && Config::AdjustCombatCamera)
                ResolveBattleStateSubsystem(world);

            auto* character = SDK::UGameplayStatics::GetPlayerCharacter(world, 0);
            const auto* playerClass = CachedClass<&SDK::AAibouPlayer::StaticClass>();
            if (!character || !playerClass)
                return;

            // While driving, the possessed pawn is the vehicle; the player pawn
            // survives on board. Redirect so the camera caches stay fresh and
            // the modifier can be recreated mid-ride.
            if (const auto* vehicleClass = CachedClass<&SDK::AAibouVehicle::StaticClass>();
                vehicleClass && character->IsA(vehicleClass)) {
                auto* playerPawn = static_cast<SDK::AAibouVehicle*>(character)->PlayerPawn;
                if (!playerPawn)
                    return;
                character = playerPawn;
            }

            if (!character->IsA(playerClass))
                return;

            auto* player = static_cast<SDK::AAibouPlayer*>(character);
            auto* camera = player->PlayerCamera;
            const auto* cameraClass = CachedClass<&SDK::UAibouPlayerCameraComponent::StaticClass>();
            if (!camera || !cameraClass || !camera->IsA(cameraClass))
                return;

            auto* manager = SDK::UGameplayStatics::GetPlayerCameraManager(world, 0);
            const auto* managerClass = CachedClass<&SDK::APlayerCameraManager::StaticClass>();
            if (!manager || !managerClass || !manager->IsA(managerClass))
                return;

            if (player == ActivePlayer && camera == PlayerCamera && manager == PlayerCameraManager)
            {
                if (Config::AdjustCamera)
                    EnsureCameraModifier();
                return;
            }

            if (manager != PlayerCameraManager) {
                CameraModifier = nullptr;
                CameraModifierIndex = -1;
                ModifierEventSeen = false;
                ModifierCreationFailed = false;
            }

            ActivePlayer = player;
            PlayerCamera = camera;
            PlayerCameraManager = manager;
            ActivePlayerIndex = player->Index;
            PlayerCameraIndex = camera->Index;
            PlayerCameraManagerIndex = manager->Index;

            LOG_INFO(
                "Camera Adjustments: Found active local player {}, camera {}, and camera manager {}.",
                ActivePlayerIndex,
                PlayerCameraIndex,
                PlayerCameraManagerIndex
            );
            if (Config::AdjustCamera)
                EnsureCameraModifier();
        }

    }

    void Init()
    {
        LoadSettingsFromConfig("config");
        Initialized = true;
    }

    namespace
    {
        Settings* OverlayProfileSettings(OverlayProfile profile)
        {
            switch (profile) {
            case OverlayProfile::Gameplay:   return &RuntimeSettings;
            case OverlayProfile::Combat:     return &CombatSettings;
            case OverlayProfile::Vehicle:    return &VehicleSettings;
            case OverlayProfile::Obstructed: return &ObstructedSettings;
            case OverlayProfile::KuAttack:   return &KuAttackSettings;
            case OverlayProfile::Finisher:   return &FinisherSettings;
            default:                         return nullptr;
            }
        }

        bool* OverlayUseGameplayFlag(OverlayProfile profile)
        {
            switch (profile) {
            case OverlayProfile::Combat:     return &CombatUseGameplayValues;
            case OverlayProfile::Vehicle:    return &VehicleUseGameplayValues;
            case OverlayProfile::Obstructed: return &ObstructedUseGameplayValues;
            case OverlayProfile::KuAttack:   return &KuAttackUseGameplayValues;
            case OverlayProfile::Finisher:   return &FinisherUseGameplayValues;
            default:                         return nullptr;
            }
        }
    }

    OverlayProfileValues GetProfileValues(OverlayProfile profile)
    {
        const Settings* settings = OverlayProfileSettings(profile);
        if (!settings)
            return {};
        return {
            settings->FOVOffset,
            settings->DistanceOffset,
            settings->HorizontalOffset,
            settings->VerticalOffset,
        };
    }

    void SetProfileValues(OverlayProfile profile, const OverlayProfileValues& values)
    {
        Settings* settings = OverlayProfileSettings(profile);
        if (!settings)
            return;
        settings->FOVOffset = std::clamp(values.FOVOffset, -60.0f, 60.0f);
        settings->DistanceOffset = std::clamp(values.DistanceOffset, -500.0f, 2000.0f);
        settings->HorizontalOffset = std::clamp(values.HorizontalOffset, MinPositionOffset, MaxPositionOffset);
        settings->VerticalOffset = std::clamp(values.VerticalOffset, MinPositionOffset, MaxPositionOffset);

        // Overlay edits must read as instant, exactly like the hotkeys; only
        // the automatic profile transitions are eased.
        if (profile == OverlayProfile::Gameplay
            || profile == OverlayProfile::Combat
            || profile == OverlayProfile::Obstructed)
            BlendInitialized = false;
    }

    bool GetUseGameplayValues(OverlayProfile profile)
    {
        const bool* flag = OverlayUseGameplayFlag(profile);
        return flag && *flag;
    }

    void SetUseGameplayValues(OverlayProfile profile, bool value)
    {
        bool* flag = OverlayUseGameplayFlag(profile);
        if (!flag || *flag == value)
            return;

        if (!value) {
            // Seed from what is currently rendered so the first edit does not
            // pop - the hotkey path does the same. Deliberately no engine
            // calls here (this runs on the render thread): the combat check is
            // the last profile the game thread reported.
            const Settings* seed = LastCameraProfile == CameraProfile::Combat
                ? &CombatSettings
                : &RuntimeSettings;
            if (Settings* settings = OverlayProfileSettings(profile); settings && settings != seed)
                *settings = *seed;
        }
        *flag = value;
        BlendInitialized = false;
    }

    int GetActiveProfile()
    {
        if (!Config::AdjustCamera)
            return -1;
        switch (LastCameraProfile) {
        case CameraProfile::Gameplay:   return static_cast<int>(OverlayProfile::Gameplay);
        case CameraProfile::Combat:     return static_cast<int>(OverlayProfile::Combat);
        case CameraProfile::Vehicle:    return static_cast<int>(OverlayProfile::Vehicle);
        case CameraProfile::Obstructed: return static_cast<int>(OverlayProfile::Obstructed);
        case CameraProfile::KuAttack:   return static_cast<int>(OverlayProfile::KuAttack);
        case CameraProfile::Finisher:   return static_cast<int>(OverlayProfile::Finisher);
        default:                        return -1;
        }
    }

    bool IsTimeFreezeActive()
    {
        return TimeFreezeActive;
    }

    void RequestConfigSave()
    {
        OverlaySaveRequested.store(true);
    }

    void RequestConfigReload()
    {
        OverlayReloadRequested.store(true);
    }

    void Tick()
    {
        if (!Initialized)
            Init();

        if (Config::DisableKuAttackRadialBlur || Config::DisableFinisherConcentrationBlur
            || Config::FixEnemyGauge || Config::SubtitleScale.Get() != 1.0f) {
            EnsureProcessEventHook();
            ResolveCameraEffectNames();
        }

        // The mid-hook driving Tick can fire more than once per frame. Input and
        // window-focus polling never needs to run faster than the frame rate.
        const ULONGLONG now = GetTickCount64();
        if (now - LastInputPoll < InputPollIntervalMs)
            return;
        LastInputPoll = now;

        const bool gameWindowForeground = IsGameWindowForeground();
        LogInputDiagnostics();
        HandleConfigHotkeys(gameWindowForeground);
        SyncOverlayRequests();
        UpdateTonemapperSharpen();
        UpdateDlssFeatureRebuild();
        // After UpdateDlssFeatureRebuild on purpose: the r.NGX.* survey happens in there, and
        // it is read-only, so RestoreDLSS runs with the engine bridge's verdict already known.
        // The first r.ScreenPercentage write no longer precedes the restore - it waits for the
        // game's first DLSS feature (see the gate in UpdateDlssFeatureRebuild), which on a
        // 1.0.7 boot is the one this restore causes. So the feature is built once at the game's
        // own resolution and rebuilt at the override's; that extra rebuild is the price of not
        // writing to the plugin before it has initialised, which was measured to stop it from
        // creating a feature at all.
        UpdateDlssRestore();
        UpdateEngineCVars();
        UpdateVehicleInteriorState();
        UpdateGaugePredictions();
        UpdateMouseSmoothingOverride();

        if (!Config::AdjustCamera) {
            ClearHotkeyState();
            // The finisher suppression's ability check and the lag override
            // need the active player even while camera adjustments are disabled.
            if (Config::DisableFinisherConcentrationBlur || Config::DisableCameraLag)
                FindActiveGameplayCamera();
            UpdateCameraLagOverride();
            return;
        }

        HandleHotkeys(gameWindowForeground);
        FindActiveGameplayCamera();
        UpdateCameraLagOverride();
    }
}
