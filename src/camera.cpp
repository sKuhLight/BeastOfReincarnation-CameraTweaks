#include "stdafx.h"
#include "camera.h"
#include "config.h"
#include "screen.h"

#include <cmath>

#include "SDK/BeastOfReincarnation_classes.hpp"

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
        constexpr ULONGLONG CameraSearchIntervalMs = 1000;

        struct Settings
        {
            float FOVOffset = 0.0f;
            float DistanceOffset = 0.0f;
            float HorizontalOffset = 0.0f;
            float VerticalOffset = 0.0f;
        };

        Settings RuntimeSettings{};
        Settings InitialSettings{};
        Settings KuAttackSettings{};
        Settings InitialKuAttackSettings{};
        Settings FinisherSettings{};
        Settings InitialFinisherSettings{};
        bool KuAttackUseGameplayValues = true;
        bool InitialKuAttackUseGameplayValues = true;
        bool FinisherUseGameplayValues = true;
        bool InitialFinisherUseGameplayValues = true;

        enum class CameraProfile
        {
            None,
            Gameplay,
            KuAttack,
            Finisher,
            Unmodified,
        };

        CameraProfile LastCameraProfile = CameraProfile::None;

        SDK::AAibouPlayer* ActivePlayer = nullptr;
        SDK::UAibouPlayerCameraComponent* PlayerCamera = nullptr;
        SDK::APlayerCameraManager* PlayerCameraManager = nullptr;
        SDK::UCameraModifier* CameraModifier = nullptr;
        int ActivePlayerIndex = -1;
        int PlayerCameraIndex = -1;
        int PlayerCameraManagerIndex = -1;
        int CameraModifierIndex = -1;
        ULONGLONG LastCameraSearch = 0;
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
        bool TimeFreezeActive = false;
        SDK::UWorld* FrozenWorld = nullptr;
        float TimeDilationBeforeFreeze = 1.0f;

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

        bool IsKuAttackTarget(const SDK::AActor* target)
        {
            const auto* buddyClass = SDK::AAibouAIBuddy::StaticClass();
            return target
                && target != ActivePlayer
                && buddyClass
                && target->IsA(buddyClass);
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
                profile = CameraProfile::Gameplay;
                settings = &RuntimeSettings;
            }
            else if (IsKuAttackTarget(target)) {
                profile = CameraProfile::KuAttack;
                if (Config::AdjustKuAttackCamera) {
                    settings = KuAttackUseGameplayValues
                        ? &RuntimeSettings
                        : &KuAttackSettings;
                }
            }
            else if (isFinisherCamera) {
                profile = CameraProfile::Finisher;
                if (Config::AdjustFinisherCamera) {
                    settings = FinisherUseGameplayValues
                        ? &RuntimeSettings
                        : &FinisherSettings;
                }
            }

            if (profile != LastCameraProfile) {
                LastCameraProfile = profile;
                if (profile == CameraProfile::Gameplay) {
                    LOG_INFO("Camera Adjustments: Activated gameplay camera profile.");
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

            if (!Config::AdjustCamera)
                return;

            if (!IsUsableActivePlayer() || !IsUsablePlayerCamera() || !IsUsableCameraManager())
                return;

            const auto* settings = SelectCameraSettings(PlayerCameraManager->ViewTarget.Target);
            if (!settings)
                return;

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
            if (LastCameraProfile == CameraProfile::Gameplay && PlayerCamera->CameraBoom) {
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

            const float distanceOffset = std::clamp(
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

            LOG_INFO("Camera Adjustments: Installed native camera modifier event hook.");
            return true;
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

            if (!Config::AdjustCamera) {
                LOG_INFO("Camera Adjustments ({}): Disabled.", reason);
                return;
            }

            LogSettings(reason);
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
                    KuAttackUseGameplayValues,
                    ToConfigValues(KuAttackSettings),
                    FinisherUseGameplayValues,
                    ToConfigValues(FinisherSettings)
                ))
                return;

            InitialSettings = RuntimeSettings;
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
                if (world == FrozenWorld) {
                    SDK::UGameplayStatics::SetGlobalTimeDilation(world, TimeDilationBeforeFreeze);
                    LOG_INFO(
                        "Camera Time Freeze: Resumed with the previous time dilation {:.4f}x.",
                        TimeDilationBeforeFreeze
                    );
                }
                else {
                    LOG_INFO("Camera Time Freeze: World changed while frozen; the new world was left unchanged.");
                }

                TimeFreezeActive = false;
                FrozenWorld = nullptr;
                TimeDilationBeforeFreeze = 1.0f;
                return;
            }

            float currentTimeDilation = SDK::UGameplayStatics::GetGlobalTimeDilation(world);
            if (!std::isfinite(currentTimeDilation) || currentTimeDilation <= 0.0f)
                currentTimeDilation = 1.0f;

            FrozenWorld = world;
            TimeDilationBeforeFreeze = currentTimeDilation;
            SDK::UGameplayStatics::SetGlobalTimeDilation(world, FreezeTimeDilation);
            TimeFreezeActive = true;
            LOG_INFO(
                "Camera Time Freeze: Frozen at {:.4f}x (previously {:.4f}x). Press F12 to resume.",
                FreezeTimeDilation,
                TimeDilationBeforeFreeze
            );
        }

        void HandleConfigHotkeys()
        {
            if (!IsGameWindowForeground()) {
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

        bool HandleHotkeys()
        {
            if (!Config::CameraHotkeys || !IsGameWindowForeground()) {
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
            const bool hasAdjustment = decreaseFOV || increaseFOV
                || decreaseDistance || increaseDistance
                || decreaseHorizontal || increaseHorizontal
                || decreaseVertical || increaseVertical;

            if (!reset && !hasAdjustment)
                return false;

            const bool controlDown = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
            const bool shiftDown = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
            if (controlDown && shiftDown) {
                LOG_WARN("Camera Adjustments: Ctrl and Shift were both held; hotkey ignored.");
                return false;
            }

            Settings* settings = &RuntimeSettings;
            const Settings* initialSettings = &InitialSettings;
            bool* useGameplayValues = nullptr;
            const bool* initialUseGameplayValues = nullptr;
            std::string_view profile = "Gameplay";

            if (controlDown) {
                settings = &KuAttackSettings;
                initialSettings = &InitialKuAttackSettings;
                useGameplayValues = &KuAttackUseGameplayValues;
                initialUseGameplayValues = &InitialKuAttackUseGameplayValues;
                profile = "Ku Attack";
            }
            else if (shiftDown) {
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
                    *settings = RuntimeSettings;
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
                if (decreaseHorizontal)
                    settings->HorizontalOffset = std::clamp(settings->HorizontalOffset - Config::CameraPositionStep.Get(), MinPositionOffset, MaxPositionOffset);
                if (increaseHorizontal)
                    settings->HorizontalOffset = std::clamp(settings->HorizontalOffset + Config::CameraPositionStep.Get(), MinPositionOffset, MaxPositionOffset);
                if (decreaseVertical)
                    settings->VerticalOffset = std::clamp(settings->VerticalOffset - Config::CameraPositionStep.Get(), MinPositionOffset, MaxPositionOffset);
                if (increaseVertical)
                    settings->VerticalOffset = std::clamp(settings->VerticalOffset + Config::CameraPositionStep.Get(), MinPositionOffset, MaxPositionOffset);
            }

            const bool changed = SettingsDiffer(*settings, previousSettings)
                || (useGameplayValues && *useGameplayValues != previousUseGameplayValues);
            if (changed) {
                if (profile == "Gameplay")
                    LogSettings(reset ? "F10 reset" : "hotkey");
                else
                    LogProfileSettings(profile, *settings, *useGameplayValues, reset ? "F10 reset" : "hotkey");
            }
            return changed;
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

            auto* character = SDK::UGameplayStatics::GetPlayerCharacter(world, 0);
            const auto* playerClass = SDK::AAibouPlayer::StaticClass();
            if (!character || !playerClass || !character->IsA(playerClass))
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

        HandleConfigHotkeys();

        if (!Config::AdjustCamera) {
            ClearHotkeyState();
            return;
        }

        HandleHotkeys();
        FindActiveGameplayCamera();
    }
}
