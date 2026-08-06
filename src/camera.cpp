#include "stdafx.h"
#include "camera.h"
#include "config.h"
#include "screen.h"

#include <cmath>
#include <limits>

#include "SDK/BeastOfReincarnation_classes.hpp"
#include "SDK/FXC_ACT_Bloom_RingRadialBlur_01_classes.hpp"
#include "SDK/FXC_ACT_PLY001_InConcentration_01_classes.hpp"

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
        Settings KuAttackSettings{};
        Settings InitialKuAttackSettings{};
        Settings FinisherSettings{};
        Settings InitialFinisherSettings{};
        bool CombatUseGameplayValues = true;
        bool InitialCombatUseGameplayValues = true;
        bool VehicleUseGameplayValues = true;
        bool InitialVehicleUseGameplayValues = true;
        bool KuAttackUseGameplayValues = true;
        bool InitialKuAttackUseGameplayValues = true;
        bool FinisherUseGameplayValues = true;
        bool InitialFinisherUseGameplayValues = true;

        // Effective settings eased between the exploration and combat profiles.
        Settings BlendedSettings{};
        bool BlendInitialized = false;

        enum class CameraProfile
        {
            None,
            Gameplay,
            Combat,
            Vehicle,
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
        SDK::UWorld* FrozenWorld = nullptr;
        SDK::UAibouSlomoSubsystem* FreezeSlomoSubsystem = nullptr;
        int FreezeSlomoSubsystemIndex = -1;
        SDK::FAibouSlomoHandle FreezeSlomoHandle{};
        // The blur effects are matched by FName in HookedProcessEvent. Unresolved
        // names stay None and can never equal a real UFunction or UClass name.
        SDK::FName KuRadialBlurClassName{};
        SDK::FName KuRadialBlurStartName{};
        SDK::FName FinisherBlurClassName{};
        SDK::FName FinisherBlurStartName{};
        bool EffectNamesResolved = false;
        ULONGLONG LastEffectNameResolve = 0;

        bool IsUsableObject(const SDK::UObject* object, int expectedIndex)
        {
            if (!object || expectedIndex < 0 || object->Index != expectedIndex)
                return false;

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
            return IsUsableObjectOfClass(ActivePlayer, ActivePlayerIndex, SDK::AAibouPlayer::StaticClass());
        }

        bool IsUsablePlayerCamera()
        {
            return IsUsableObjectOfClass(
                PlayerCamera,
                PlayerCameraIndex,
                SDK::UAibouPlayerCameraComponent::StaticClass()
            );
        }

        bool IsUsableCameraManager()
        {
            return IsUsableObjectOfClass(
                PlayerCameraManager,
                PlayerCameraManagerIndex,
                SDK::APlayerCameraManager::StaticClass()
            );
        }

        bool IsUsableCameraModifier()
        {
            return IsUsableObjectOfClass(
                CameraModifier,
                CameraModifierIndex,
                SDK::UCameraModifier::StaticClass()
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
                    SDK::UAibouBattleStateSubsystem::StaticClass()
                ))
                return;

            BattleStateSubsystem = nullptr;
            BattleStateSubsystemIndex = -1;
            BattleStateWorld = nullptr;
            LastInCombatTick = 0;

            auto* subsystemClass = SDK::UAibouBattleStateSubsystem::StaticClass();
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
                    SDK::UAibouBattleStateSubsystem::StaticClass()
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

        const Settings* ActiveGameplaySettings()
        {
            return IsCombatProfileConfigured() && IsPlayerInCombat()
                ? &CombatSettings
                : &RuntimeSettings;
        }

        bool IsKuAttackTarget(const SDK::AActor* target)
        {
            const auto* buddyClass = SDK::AAibouAIBuddy::StaticClass();
            return target
                && target != ActivePlayer
                && buddyClass
                && target->IsA(buddyClass);
        }

        bool IsVehicleTarget(const SDK::AActor* target)
        {
            const auto* vehicleClass = SDK::AAibouVehicle::StaticClass();
            return target
                && vehicleClass
                && target->IsA(vehicleClass);
        }

        bool IsFinisherAbilityActive()
        {
            if (!IsUsableActivePlayer() || !ActivePlayer->AbilitySystemComponent)
                return false;

            const auto* finishAttackClass = SDK::UAibouPlayerAbilityFinishAttack::StaticClass();
            const auto* buddyFinishAttackClass = SDK::UAibouPlayerAbilityBuddyFinishAttack::StaticClass();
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
            const auto* cineCameraClass = SDK::AAibouCineCameraActor::StaticClass();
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
                const auto* grappleClass = SDK::AAibouGrappleLevelSequenceActor::StaticClass();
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

            if (target == ActivePlayer) {
                // The interior keeps the player as view target; its state flag
                // is polled in Tick. Only a configured profile takes over so an
                // inert one produces no transitions.
                if (PlayerInVehicleInterior) {
                    profile = CameraProfile::Vehicle;
                    settings = &VehicleSettings;
                }
                else if (IsCombatProfileConfigured() && IsPlayerInCombat()) {
                    profile = CameraProfile::Combat;
                    settings = &CombatSettings;
                }
                else {
                    profile = CameraProfile::Gameplay;
                    settings = &RuntimeSettings;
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
                    && SDK::AAibouCineCameraActor::StaticClass()
                    && target->IsA(SDK::AAibouCineCameraActor::StaticClass())) {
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

        void BlendSettingsTowards(Settings& current, const Settings& target, float deltaTime)
        {
            const float transitionTime = Config::CombatTransitionTime.Get();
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

        SDK::FVector ApplyCollisionAwareDistance(
            const SDK::FVector& viewLocation,
            const SDK::FVector& forward,
            float distanceOffset,
            SDK::USpringArmComponent* springArm,
            SDK::AActor* viewTarget)
        {
            const SDK::FVector desiredLocation = viewLocation
                - (forward * static_cast<double>(distanceOffset));

            if (distanceOffset <= 0.0f
                || !springArm
                || !springArm->bDoCollisionTest)
                return desiredLocation;

            // The game's Spring Arm already found an obstruction on its original
            // segment. Do not push its collision-corrected result behind it again.
            if (springArm->IsCollisionFixApplied())
                return viewLocation;

            auto* world = SDK::UWorld::GetWorld();
            if (!world)
                return desiredLocation;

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

            return blocked ? static_cast<SDK::FVector>(hit.Location) : desiredLocation;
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
            const bool blendableSource = settings == &RuntimeSettings || settings == &CombatSettings;
            if (blendableSource && IsCombatProfileConfigured()) {
                // Snapping while frozen keeps hotkey tuning responsive: the
                // blend clock is the dilated DeltaTime, which stalls at the
                // freeze's 0.0001x rate.
                if (!BlendInitialized || TimeFreezeActive) {
                    BlendedSettings = *settings;
                    BlendInitialized = true;
                }
                else {
                    BlendSettingsTowards(BlendedSettings, *settings, params.DeltaTime);
                }
                settings = &BlendedSettings;
            }
            else {
                // Also covers the unconfigured case: hotkey edits stay instant
                // when no separate combat values exist.
                BlendInitialized = false;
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
            if ((LastCameraProfile == CameraProfile::Gameplay || LastCameraProfile == CameraProfile::Combat)
                && PlayerCamera->CameraBoom) {
                springArm = PlayerCamera->CameraBoom;
                baseDistance = springArm->TargetArmLength;
            }
            else if (const auto* target = PlayerCameraManager->ViewTarget.Target;
                target && target->IsA(SDK::AAibouAIBuddy::StaticClass())) {
                const auto* buddy = static_cast<const SDK::AAibouAIBuddy*>(target);
                if (buddy->BuddyCamera && buddy->BuddyCamera->CameraBoom) {
                    springArm = buddy->BuddyCamera->CameraBoom;
                    baseDistance = springArm->TargetArmLength;
                }
            }
            else if (const auto* vehicleTarget = PlayerCameraManager->ViewTarget.Target;
                vehicleTarget && vehicleTarget->IsA(SDK::AAibouVehicle::StaticClass())) {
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

            params.NewViewLocation = ApplyCollisionAwareDistance(
                    params.ViewLocation,
                    forward,
                    distanceOffset,
                    springArm,
                    PlayerCameraManager->ViewTarget.Target
                )
                + (right * (static_cast<double>(settings->HorizontalOffset) * halfViewWidth))
                + (up * (static_cast<double>(settings->VerticalOffset) * halfViewHeight));
            params.NewFOV = adjustedFOV;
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

            EffectNamesResolved = !KuRadialBlurClassName.IsNone()
                && !KuRadialBlurStartName.IsNone()
                && !FinisherBlurClassName.IsNone()
                && !FinisherBlurStartName.IsNone();
            if (EffectNamesResolved)
                LOG_INFO("Camera Effects: Blur suppression event names resolved.");
            else
                LOG_WARN("Camera Effects: Blur suppression event names were not resolved; retrying.");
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

        bool IsGameWindowForeground()
        {
            const HWND foregroundWindow = GetForegroundWindow();
            if (!foregroundWindow)
                return false;

            DWORD processId = 0;
            GetWindowThreadProcessId(foregroundWindow, &processId);
            return processId == GetCurrentProcessId();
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

        bool SettingsDiffer(const Settings& left, const Settings& right)
        {
            return left.FOVOffset != right.FOVOffset
                || left.DistanceOffset != right.DistanceOffset
                || left.HorizontalOffset != right.HorizontalOffset
                || left.VerticalOffset != right.VerticalOffset;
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
            LastCameraProfile = CameraProfile::None;
            BlendInitialized = false;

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
            if (!Config::SaveCameraSettings(
                    ToConfigValues(RuntimeSettings),
                    CombatUseGameplayValues,
                    ToConfigValues(CombatSettings),
                    VehicleUseGameplayValues,
                    ToConfigValues(VehicleSettings),
                    KuAttackUseGameplayValues,
                    ToConfigValues(KuAttackSettings),
                    FinisherUseGameplayValues,
                    ToConfigValues(FinisherSettings)
                ))
                return;

            InitialSettings = RuntimeSettings;
            InitialCombatSettings = CombatSettings;
            InitialCombatUseGameplayValues = CombatUseGameplayValues;
            InitialVehicleSettings = VehicleSettings;
            InitialVehicleUseGameplayValues = VehicleUseGameplayValues;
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
                        SDK::UAibouSlomoSubsystem::StaticClass()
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

            auto* slomoClass = SDK::UAibouSlomoSubsystem::StaticClass();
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

            if (WasPressed(VK_F12, F12WasDown))
                ToggleTimeFreeze();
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

            // The vehicle profile takes its position offsets from Shift+Arrow
            // keys: Windows suppresses Shift+Numpad through the legacy NumLock
            // translation, so the numpad combination cannot be polled reliably.
            const bool vehicleModifier = shiftDown && !controlDown && !altDown;
            const bool effDecreaseHorizontal = decreaseHorizontal || (vehicleModifier && arrowLeft);
            const bool effIncreaseHorizontal = increaseHorizontal || (vehicleModifier && arrowRight);
            const bool effDecreaseVertical = decreaseVertical || (vehicleModifier && arrowDown);
            const bool effIncreaseVertical = increaseVertical || (vehicleModifier && arrowUp);
            const bool hasEffectiveAdjustment = decreaseFOV || increaseFOV
                || decreaseDistance || increaseDistance
                || effDecreaseHorizontal || effIncreaseHorizontal
                || effDecreaseVertical || effIncreaseVertical;

            // Bail before any profile mutation or warning: a bare arrow key
            // (or an arrow with the wrong modifier, e.g. Shift held while
            // navigating a menu) must stay a silent no-op.
            if (!reset && !hasEffectiveAdjustment)
                return false;

            if (shiftDown && (controlDown || altDown)) {
                LOG_WARN("Camera Adjustments: Shift cannot be combined with Ctrl or Alt; hotkey ignored.");
                return false;
            }

            Settings* settings = &RuntimeSettings;
            const Settings* initialSettings = &InitialSettings;
            bool* useGameplayValues = nullptr;
            const bool* initialUseGameplayValues = nullptr;
            std::string_view profile = "Gameplay";

            // Ctrl+Alt is also what AltGr reports on many layouts, which makes
            // the combat profile reachable with a single modifier key.
            if (controlDown && altDown) {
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
            else if (shiftDown) {
                if (!Config::AdjustVehicleCamera) {
                    // Arrows stay silent (they are plausible menu input); only
                    // a deliberate Shift+F-key press earns the warning.
                    if (reset || decreaseFOV || increaseFOV || decreaseDistance || increaseDistance)
                        LOG_WARN("Vehicle Camera Adjustments: Disabled in the INI; hotkey ignored.");
                    return false;
                }
                settings = &VehicleSettings;
                initialSettings = &InitialVehicleSettings;
                useGameplayValues = &VehicleUseGameplayValues;
                initialUseGameplayValues = &InitialVehicleUseGameplayValues;
                profile = "Vehicle";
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
                // combat/exploration transition is eased.
                if (profile == "Gameplay" || profile == "Combat")
                    BlendInitialized = false;

                if (profile == "Gameplay")
                    LogSettings(reset ? "F10 reset" : "hotkey");
                else
                    LogProfileSettings(profile, *settings, *useGameplayValues, reset ? "F10 reset" : "hotkey");

                if (profile == "Gameplay" && LastCameraProfile == CameraProfile::Combat)
                    LOG_INFO("Camera Adjustments: The combat profile is on screen; hold Ctrl+Alt (AltGr) to adjust it.");
                else if (profile == "Gameplay" && LastCameraProfile == CameraProfile::Vehicle && !VehicleUseGameplayValues)
                    LOG_INFO("Camera Adjustments: The vehicle profile is on screen; hold Shift to adjust it.");
            }
            return changed;
        }

        // The vehicle interior keeps the player as the view target and only
        // blends the camera, so the profile trigger is the game's own
        // "is in vehicle" flag, polled through its Lua command interface.
        void UpdateVehicleInteriorState()
        {
            PlayerInVehicleInterior = false;

            if (!Config::AdjustVehicleCamera || VehicleUseGameplayValues)
                return;
            if (!IsUsableActivePlayer())
                return;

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
            const auto* playerClass = SDK::AAibouPlayer::StaticClass();
            if (!character || !playerClass)
                return;

            // While driving, the possessed pawn is the vehicle; the player pawn
            // survives on board. Redirect so the camera caches stay fresh and
            // the modifier can be recreated mid-ride.
            if (const auto* vehicleClass = SDK::AAibouVehicle::StaticClass();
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
            const auto* cameraClass = SDK::UAibouPlayerCameraComponent::StaticClass();
            if (!camera || !cameraClass || !camera->IsA(cameraClass))
                return;

            auto* manager = SDK::UGameplayStatics::GetPlayerCameraManager(world, 0);
            const auto* managerClass = SDK::APlayerCameraManager::StaticClass();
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

    void Tick()
    {
        if (!Initialized)
            Init();

        if (Config::DisableKuAttackRadialBlur || Config::DisableFinisherConcentrationBlur) {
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
        HandleConfigHotkeys(gameWindowForeground);
        UpdateVehicleInteriorState();

        if (!Config::AdjustCamera) {
            ClearHotkeyState();
            // The finisher suppression's ability check needs the active player
            // even while camera adjustments are disabled.
            if (Config::DisableFinisherConcentrationBlur)
                FindActiveGameplayCamera();
            return;
        }

        HandleHotkeys(gameWindowForeground);
        FindActiveGameplayCamera();
    }
}
