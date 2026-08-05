#include "stdafx.h"
#include "camera.h"
#include "config.h"
#include "screen.h"

#include <cmath>
#include <vector>

#include "SDK/BeastOfReincarnation_classes.hpp"

namespace Camera
{
    namespace
    {
        constexpr float MinFOV = 30.0f;
        constexpr float MaxFOV = 170.0f;
        constexpr float MinCameraDistance = 50.0f;
        constexpr float MaxCameraDistance = 5000.0f;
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
        Settings CombatCinematicSettings{};

        struct CameraDistanceSnapshot
        {
            float CameraDistance = 0.0f;
            float MinPitchCameraDistance = 0.0f;
            float MaxPitchCameraDistance = 0.0f;
        };

        std::vector<std::vector<CameraDistanceSnapshot>> GameplayDistanceSnapshot{};

        enum class CameraProfile
        {
            None,
            Gameplay,
            CombatCinematic,
            Unmodified,
        };

        CameraProfile LastCameraProfile = CameraProfile::None;

        SDK::AAibouPlayer* ActivePlayer = nullptr;
        SDK::UAibouPlayerCameraComponent* PlayerCamera = nullptr;
        SDK::APlayerCameraManager* PlayerCameraManager = nullptr;
        SDK::UCameraModifier* CameraModifier = nullptr;
        SDK::UAibouPlayerCameraParameterDataAsset* CameraParameterAsset = nullptr;
        int ActivePlayerIndex = -1;
        int PlayerCameraIndex = -1;
        int PlayerCameraManagerIndex = -1;
        int CameraModifierIndex = -1;
        int CameraParameterAssetIndex = -1;
        ULONGLONG LastCameraSearch = 0;
        bool Initialized = false;
        bool ModifierEventSeen = false;
        bool ModifierCreationFailed = false;

        SafetyHookInline ProcessEventHook{};
        SDK::UFunction* BlueprintModifyCameraFunction = nullptr;

        bool F6WasDown = false;
        bool F7WasDown = false;
        bool F8WasDown = false;
        bool F9WasDown = false;
        bool F10WasDown = false;
        bool Numpad2WasDown = false;
        bool Numpad4WasDown = false;
        bool Numpad6WasDown = false;
        bool Numpad8WasDown = false;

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

        bool IsUsableCameraParameterAsset()
        {
            return IsUsableObjectOfClass(
                CameraParameterAsset,
                CameraParameterAssetIndex,
                SDK::UAibouPlayerCameraParameterDataAsset::StaticClass()
            );
        }

        bool DistanceSnapshotMatchesAsset()
        {
            if (!IsUsableCameraParameterAsset()
                || GameplayDistanceSnapshot.size() != static_cast<std::size_t>(CameraParameterAsset->CameraGroupList.Num()))
                return false;

            for (int groupIndex = 0; groupIndex < CameraParameterAsset->CameraGroupList.Num(); ++groupIndex) {
                const auto& parameters = CameraParameterAsset->CameraGroupList[groupIndex].CameraParameterList;
                if (GameplayDistanceSnapshot[groupIndex].size() != static_cast<std::size_t>(parameters.Num()))
                    return false;
            }

            return true;
        }

        void RestoreGameplayDistanceSnapshot()
        {
            if (!IsUsableCameraParameterAsset())
                return;

            const int groupCount = std::min(
                CameraParameterAsset->CameraGroupList.Num(),
                static_cast<int>(GameplayDistanceSnapshot.size())
            );
            for (int groupIndex = 0; groupIndex < groupCount; ++groupIndex) {
                auto& parameters = CameraParameterAsset->CameraGroupList[groupIndex].CameraParameterList;
                const int parameterCount = std::min(
                    parameters.Num(),
                    static_cast<int>(GameplayDistanceSnapshot[groupIndex].size())
                );
                for (int parameterIndex = 0; parameterIndex < parameterCount; ++parameterIndex) {
                    auto& parameter = parameters[parameterIndex];
                    const auto& original = GameplayDistanceSnapshot[groupIndex][parameterIndex];
                    parameter.CameraDistance = original.CameraDistance;
                    parameter.MinPitchCameraDistance = original.MinPitchCameraDistance;
                    parameter.MaxPitchCameraDistance = original.MaxPitchCameraDistance;
                }
            }
        }

        void CaptureGameplayDistanceSnapshot()
        {
            GameplayDistanceSnapshot.clear();
            GameplayDistanceSnapshot.reserve(CameraParameterAsset->CameraGroupList.Num());

            std::size_t parameterCount = 0;
            for (const auto& group : CameraParameterAsset->CameraGroupList) {
                std::vector<CameraDistanceSnapshot> groupSnapshot;
                groupSnapshot.reserve(group.CameraParameterList.Num());
                for (const auto& parameter : group.CameraParameterList) {
                    groupSnapshot.push_back({
                        .CameraDistance = parameter.CameraDistance,
                        .MinPitchCameraDistance = parameter.MinPitchCameraDistance,
                        .MaxPitchCameraDistance = parameter.MaxPitchCameraDistance,
                    });
                    ++parameterCount;
                }
                GameplayDistanceSnapshot.push_back(std::move(groupSnapshot));
            }

            LOG_INFO(
                "Camera Adjustments: Captured {} original distance parameter(s) from camera asset {}.",
                parameterCount,
                CameraParameterAssetIndex
            );
        }

        bool EnsureGameplayDistanceSnapshot()
        {
            if (!IsUsablePlayerCamera())
                return false;

            auto* asset = PlayerCamera->CameraParameterDataAsset;
            const auto* assetClass = SDK::UAibouPlayerCameraParameterDataAsset::StaticClass();
            if (!asset || !assetClass || !asset->IsA(assetClass))
                return false;

            if (asset != CameraParameterAsset || !IsUsableCameraParameterAsset()) {
                RestoreGameplayDistanceSnapshot();
                CameraParameterAsset = asset;
                CameraParameterAssetIndex = asset->Index;
                CaptureGameplayDistanceSnapshot();
            }
            else if (!DistanceSnapshotMatchesAsset()) {
                LOG_INFO("Camera Adjustments: Camera asset layout changed; refreshing the distance snapshot.");
                RestoreGameplayDistanceSnapshot();
                CaptureGameplayDistanceSnapshot();
            }

            return true;
        }

        bool ApplyGameplayDistanceOffset()
        {
            if (!EnsureGameplayDistanceSnapshot())
                return false;

            bool changed = false;
            for (int groupIndex = 0; groupIndex < CameraParameterAsset->CameraGroupList.Num(); ++groupIndex) {
                auto& parameters = CameraParameterAsset->CameraGroupList[groupIndex].CameraParameterList;
                for (int parameterIndex = 0; parameterIndex < parameters.Num(); ++parameterIndex) {
                    auto& parameter = parameters[parameterIndex];
                    const auto& original = GameplayDistanceSnapshot[groupIndex][parameterIndex];
                    const float cameraDistance = std::clamp(
                        original.CameraDistance + RuntimeSettings.DistanceOffset,
                        MinCameraDistance,
                        MaxCameraDistance
                    );
                    const float minPitchDistance = std::clamp(
                        original.MinPitchCameraDistance + RuntimeSettings.DistanceOffset,
                        MinCameraDistance,
                        MaxCameraDistance
                    );
                    const float maxPitchDistance = std::clamp(
                        original.MaxPitchCameraDistance + RuntimeSettings.DistanceOffset,
                        MinCameraDistance,
                        MaxCameraDistance
                    );

                    changed = changed
                        || parameter.CameraDistance != cameraDistance
                        || parameter.MinPitchCameraDistance != minPitchDistance
                        || parameter.MaxPitchCameraDistance != maxPitchDistance;
                    parameter.CameraDistance = cameraDistance;
                    parameter.MinPitchCameraDistance = minPitchDistance;
                    parameter.MaxPitchCameraDistance = maxPitchDistance;
                }
            }

            return changed;
        }

        void RefreshGameplayCameraMode()
        {
            if (!IsUsablePlayerCamera())
                return;

            struct GetCameraModeParams
            {
                SDK::FName ReturnValue{};
            };
            struct SetCameraModeParams
            {
                SDK::FName CameraName{};
                bool CameraInit = false;
                bool ReturnValue = false;
                std::uint8_t Pad_A[0x2]{};
            };
            static_assert(sizeof(GetCameraModeParams) == 0x8);
            static_assert(sizeof(SetCameraModeParams) == 0xC);

            static SDK::UFunction* getCameraMode = nullptr;
            static SDK::UFunction* setCameraMode = nullptr;
            if (!getCameraMode)
                getCameraMode = PlayerCamera->Class->GetFunction("AibouPlayerCameraComponent", "GetCameraMode");
            if (!setCameraMode)
                setCameraMode = PlayerCamera->Class->GetFunction("AibouPlayerCameraComponent", "SetCameraMode");
            if (!getCameraMode || !setCameraMode) {
                LOG_ERROR("Camera Adjustments: Could not resolve the camera-mode refresh functions.");
                return;
            }

            GetCameraModeParams getParams{};
            const auto getFlags = getCameraMode->FunctionFlags;
            getCameraMode->FunctionFlags |= 0x400;
            PlayerCamera->ProcessEvent(getCameraMode, &getParams);
            getCameraMode->FunctionFlags = getFlags;

            SetCameraModeParams setParams{
                .CameraName = getParams.ReturnValue,
                .CameraInit = false,
            };
            const auto setFlags = setCameraMode->FunctionFlags;
            setCameraMode->FunctionFlags |= 0x400;
            PlayerCamera->ProcessEvent(setCameraMode, &setParams);
            setCameraMode->FunctionFlags = setFlags;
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

        bool IsCombatCinematicTarget(const SDK::AActor* target)
        {
            const auto* battleCharacterClass = SDK::AAibouBattleCharacter::StaticClass();
            return target
                && target != ActivePlayer
                && battleCharacterClass
                && target->IsA(battleCharacterClass);
        }

        const Settings* SelectCameraSettings(const SDK::AActor* target)
        {
            CameraProfile profile = CameraProfile::Unmodified;
            const Settings* settings = nullptr;

            if (target == ActivePlayer) {
                profile = CameraProfile::Gameplay;
                settings = &RuntimeSettings;
            }
            else if (IsCombatCinematicTarget(target)) {
                profile = CameraProfile::CombatCinematic;
                if (Config::AdjustCombatCinematicCamera) {
                    settings = Config::CombatCinematicUseGameplayValues
                        ? &RuntimeSettings
                        : &CombatCinematicSettings;
                }
            }

            if (profile != LastCameraProfile) {
                LastCameraProfile = profile;
                if (profile == CameraProfile::Gameplay) {
                    LOG_INFO("Camera Adjustments: Activated gameplay camera profile.");
                }
                else if (profile == CameraProfile::CombatCinematic) {
                    LOG_INFO(
                        "Camera Adjustments: Activated combat cinematic profile for {} ({}).",
                        target->GetName(),
                        target->Class->GetName()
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

        void ApplyModifierOutput(BlueprintModifyCameraParams& params)
        {
            // The base modifier has no Blueprint implementation. Supply an explicit
            // identity result first so non-gameplay cameras always pass through.
            params.NewViewLocation = params.ViewLocation;
            params.NewViewRotation = params.ViewRotation;
            params.NewFOV = params.FOV;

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

            float baseDistance = 300.0f;
            if (LastCameraProfile == CameraProfile::Gameplay && PlayerCamera->CameraBoom)
                baseDistance = PlayerCamera->CameraBoom->TargetArmLength;
            else if (const auto* target = PlayerCameraManager->ViewTarget.Target;
                target && target->IsA(SDK::AAibouAIBuddy::StaticClass())) {
                const auto* buddy = static_cast<const SDK::AAibouAIBuddy*>(target);
                if (buddy->BuddyCamera && buddy->BuddyCamera->CameraBoom)
                    baseDistance = buddy->BuddyCamera->CameraBoom->TargetArmLength;
            }

            // Gameplay distance is applied to the game's camera parameters so its
            // Spring Arm performs the normal collision test over the full adjusted
            // length. Short combat cameras still use the output-space fallback.
            const float distanceOffset = LastCameraProfile == CameraProfile::Gameplay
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

            params.NewViewLocation = params.ViewLocation
                - (forward * static_cast<double>(distanceOffset))
                - (right * (static_cast<double>(settings->HorizontalOffset) * halfViewWidth))
                - (up * (static_cast<double>(settings->VerticalOffset) * halfViewHeight));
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

        bool SettingsDiffer(const Settings& left, const Settings& right)
        {
            return left.FOVOffset != right.FOVOffset
                || left.DistanceOffset != right.DistanceOffset
                || left.HorizontalOffset != right.HorizontalOffset
                || left.VerticalOffset != right.VerticalOffset;
        }

        bool HandleHotkeys()
        {
            if (!Config::CameraHotkeys || !IsGameWindowForeground()) {
                ClearHotkeyState();
                return false;
            }

            const Settings previousSettings = RuntimeSettings;

            if (WasPressed(VK_F10, F10WasDown)) {
                RuntimeSettings = InitialSettings;
                if (SettingsDiffer(RuntimeSettings, previousSettings)) {
                    LogSettings("F10 reset");
                    return true;
                }
                return false;
            }

            if (WasPressed(VK_F6, F6WasDown))
                RuntimeSettings.FOVOffset = std::clamp(RuntimeSettings.FOVOffset - Config::CameraFOVStep.Get(), -60.0f, 60.0f);
            if (WasPressed(VK_F7, F7WasDown))
                RuntimeSettings.FOVOffset = std::clamp(RuntimeSettings.FOVOffset + Config::CameraFOVStep.Get(), -60.0f, 60.0f);
            if (WasPressed(VK_F8, F8WasDown))
                RuntimeSettings.DistanceOffset = std::clamp(RuntimeSettings.DistanceOffset - Config::CameraDistanceStep.Get(), -500.0f, 2000.0f);
            if (WasPressed(VK_F9, F9WasDown))
                RuntimeSettings.DistanceOffset = std::clamp(RuntimeSettings.DistanceOffset + Config::CameraDistanceStep.Get(), -500.0f, 2000.0f);
            if (WasPressed(VK_NUMPAD4, Numpad4WasDown))
                RuntimeSettings.HorizontalOffset = std::clamp(RuntimeSettings.HorizontalOffset - Config::CameraPositionStep.Get(), -1.0f, 1.0f);
            if (WasPressed(VK_NUMPAD6, Numpad6WasDown))
                RuntimeSettings.HorizontalOffset = std::clamp(RuntimeSettings.HorizontalOffset + Config::CameraPositionStep.Get(), -1.0f, 1.0f);
            if (WasPressed(VK_NUMPAD2, Numpad2WasDown))
                RuntimeSettings.VerticalOffset = std::clamp(RuntimeSettings.VerticalOffset + Config::CameraPositionStep.Get(), -1.0f, 1.0f);
            if (WasPressed(VK_NUMPAD8, Numpad8WasDown))
                RuntimeSettings.VerticalOffset = std::clamp(RuntimeSettings.VerticalOffset - Config::CameraPositionStep.Get(), -1.0f, 1.0f);

            const bool changed = SettingsDiffer(RuntimeSettings, previousSettings);
            if (changed)
                LogSettings("hotkey");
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
                if (ApplyGameplayDistanceOffset())
                    RefreshGameplayCameraMode();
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
            if (ApplyGameplayDistanceOffset())
                RefreshGameplayCameraMode();
        }

    }

    void Init()
    {
        InitialSettings = {
            .FOVOffset = Config::CameraFOVOffset.Get(),
            .DistanceOffset = Config::CameraDistanceOffset.Get(),
            .HorizontalOffset = Config::CameraHorizontalOffset.Get(),
            .VerticalOffset = Config::CameraVerticalOffset.Get(),
        };
        RuntimeSettings = InitialSettings;
        CombatCinematicSettings = {
            .FOVOffset = Config::CombatCinematicFOVOffset.Get(),
            .DistanceOffset = Config::CombatCinematicDistanceOffset.Get(),
            .HorizontalOffset = Config::CombatCinematicHorizontalOffset.Get(),
            .VerticalOffset = Config::CombatCinematicVerticalOffset.Get(),
        };
        Initialized = true;

        if (Config::AdjustCamera) {
            LogSettings("config");
            if (Config::AdjustCombatCinematicCamera) {
                if (Config::CombatCinematicUseGameplayValues) {
                    LOG_INFO("Combat Cinematic Camera Adjustments: Using current gameplay values.");
                }
                else {
                    LOG_INFO(
                        "Combat Cinematic Camera Adjustments: FOV {:+.2f} | Distance {:+.2f} | Position X {:+.3f}, Y {:+.3f}",
                        CombatCinematicSettings.FOVOffset,
                        CombatCinematicSettings.DistanceOffset,
                        CombatCinematicSettings.HorizontalOffset,
                        CombatCinematicSettings.VerticalOffset
                    );
                }
            }
        }
    }

    void Tick()
    {
        if (!Config::AdjustCamera)
            return;

        if (!Initialized)
            Init();

        const bool settingsChanged = HandleHotkeys();
        FindActiveGameplayCamera();
        if (settingsChanged && ApplyGameplayDistanceOffset())
            RefreshGameplayCameraMode();
    }
}
