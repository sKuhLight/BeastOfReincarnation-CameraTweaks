#include "stdafx.h"
#include "globals.h"
#include "logger.h"
#include "config.h"
#include "memory.h"
#include "screen.h"
#include "camera.h"

#include "SDK/Basic.hpp"
#include "SDK/Engine_classes.hpp"
#include "SDK/UMG_classes.hpp"

#include "SDK/WBP_InGameHUD_classes.hpp"
#include "SDK/WBP_HitDamage_classes.hpp"

#include <cmath>
#include <numbers>

namespace
{
    constexpr ULONGLONG SkillTreeSearchIntervalMs = 500;
    constexpr ULONGLONG SkillTreeSearchDurationMs = 15000;
    ULONGLONG SkillTreeFixPendingUntil = 0;
    ULONGLONG LastSkillTreeSearch = 0;

    bool SetWidgetSlotToFill(SDK::UWidget* widget)
    {
        if (!widget || !widget->Slot) return false;

        if (widget->Slot->IsA(SDK::UOverlaySlot::StaticClass())) {
            auto* slot = static_cast<SDK::UOverlaySlot*>(widget->Slot);
            slot->SetHorizontalAlignment(SDK::EHorizontalAlignment::HAlign_Fill);
            slot->SetVerticalAlignment(SDK::EVerticalAlignment::VAlign_Fill);
            return true;
        }

        if (widget->Slot->IsA(SDK::UCanvasPanelSlot::StaticClass())) {
            auto* slot = static_cast<SDK::UCanvasPanelSlot*>(widget->Slot);
            SDK::FAnchors anchors{};
            anchors.Minimum = SDK::FVector2D(0.0, 0.0);
            anchors.Maximum = SDK::FVector2D(1.0, 1.0);
            slot->SetAnchors(anchors);
            slot->SetOffsets(SDK::FMargin{});
            slot->SetAlignment(SDK::FVector2D(0.0, 0.0));
            slot->SetAutoSize(false);
            return true;
        }

        return false;
    }

    float CalculateHorPlusFOV(float originalFOV, float originalAspect, float targetAspect)
    {
        if (originalFOV <= 0.0f || originalAspect <= 0.0f || targetAspect <= originalAspect)
            return originalFOV;

        constexpr float DegreesToRadians = std::numbers::pi_v<float> / 180.0f;
        constexpr float RadiansToDegrees = 180.0f / std::numbers::pi_v<float>;
        const float halfFOV = originalFOV * DegreesToRadians * 0.5f;
        const float widenedFOV = 2.0f * std::atan(std::tan(halfFOV) * (targetAspect / originalAspect)) * RadiansToDegrees;
        return std::clamp(widenedFOV, 5.0f, 170.0f);
    }

    bool FixSkillTreeSceneCapture()
    {
        if (Screen::AspectRatio <= Screen::NativeAspect + 0.01f)
            return true;

        auto* sceneCaptureClass = SDK::AAibouSkillTreeSceneCapture::StaticClass();
        if (!sceneCaptureClass) return false;

        for (int i = 0; i < SDK::UObject::GObjects->Num(); ++i) {
            auto* object = SDK::UObject::GObjects->GetByIndex(i);
            if (!object || !object->Class) continue;

            constexpr auto destroyedFlags = SDK::EObjectFlags::BeginDestroyed | SDK::EObjectFlags::FinishDestroyed;
            if (object->Flags & destroyedFlags) continue;
            if (!object->IsA(sceneCaptureClass) || object->IsDefaultObject()) continue;

            auto* skillTreeCapture = static_cast<SDK::AAibouSkillTreeSceneCapture*>(object);
            auto* capture = skillTreeCapture->SceneCaptureComponent;
            if (!capture || !capture->TextureTarget) continue;

            auto* target = capture->TextureTarget;
            if (target->SizeX <= 0 || target->SizeY <= 0) continue;

            const float originalAspect = static_cast<float>(target->SizeX) / static_cast<float>(target->SizeY);
            if (originalAspect >= Screen::AspectRatio - 0.01f) {
                LOG_DEBUG("HUD: Skill Tree: Scene capture already matches the current aspect ratio ({}x{}).", target->SizeX, target->SizeY);
                return true;
            }

            const int originalWidth = target->SizeX;
            const int originalHeight = target->SizeY;
            const float originalFOV = capture->FOVAngle;
            const int targetWidth = std::clamp(
                static_cast<int>(std::lround(static_cast<float>(originalHeight) * Screen::AspectRatio)),
                originalWidth,
                8192
            );
            const float targetFOV = CalculateHorPlusFOV(originalFOV, originalAspect, Screen::AspectRatio);

            SDK::UKismetRenderingLibrary::ResizeRenderTarget2D(target, targetWidth, originalHeight);
            capture->FOVAngle = targetFOV;
            capture->CaptureScene();

            LOG_INFO(
                "HUD: Skill Tree: Removed capture black bars ({}x{} -> {}x{}, FOV {:.2f} -> {:.2f}).",
                originalWidth,
                originalHeight,
                targetWidth,
                originalHeight,
                originalFOV,
                targetFOV
            );
            return true;
        }

        return false;
    }

    void QueueSkillTreeSceneCaptureFix()
    {
        const ULONGLONG now = GetTickCount64();
        SkillTreeFixPendingUntil = now + SkillTreeSearchDurationMs;
        LastSkillTreeSearch = 0;
    }

    void TickSkillTreeSceneCaptureFix()
    {
        if (!Config::FixHUD || SkillTreeFixPendingUntil == 0) return;

        const ULONGLONG now = GetTickCount64();
        if (now > SkillTreeFixPendingUntil) {
            SkillTreeFixPendingUntil = 0;
            LOG_WARN("HUD: Skill Tree: Timed out waiting for the scene capture render target.");
            return;
        }

        if (LastSkillTreeSearch != 0 && now - LastSkillTreeSearch < SkillTreeSearchIntervalMs)
            return;

        LastSkillTreeSearch = now;
        if (FixSkillTreeSceneCapture())
            SkillTreeFixPendingUntil = 0;
    }
}

SDK::UWidget* FindWidgetByName(SDK::UWidget* widget, std::string_view name)
{
    if (!widget) return nullptr;
    if (widget->GetName() == name) return widget;

    if (widget->IsA(SDK::UPanelWidget::StaticClass())) {
        auto* panel = static_cast<SDK::UPanelWidget*>(widget);
        for (int i = 0; i < panel->GetChildrenCount(); i++)
            if (auto* found = FindWidgetByName(panel->GetChildAt(i), name))
                return found;
    }
    return nullptr;
}

SDK::UOverlaySlot* GetOverlaySlotByName(SDK::UWidget* root, std::string_view name)
{
    auto* widget = FindWidgetByName(root, name);
    if (!widget || !widget->Slot) return nullptr;
    if (!widget->Slot->IsA(SDK::UOverlaySlot::StaticClass())) return nullptr;

    return static_cast<SDK::UOverlaySlot*>(widget->Slot);
}

void SetOverlaySlotAlignment(SDK::UOverlaySlot* slot, SDK::EHorizontalAlignment h, SDK::EVerticalAlignment v)
{
    if (!slot) return;
    slot->SetHorizontalAlignment(h);
    slot->SetVerticalAlignment(v);
}

bool GetSDKOffsets()
{
    if (auto* GObjects = Memory::FindPattern("Offsets: GObjects", "48 8B ?? ?? ?? ?? ?? 48 8B ?? ?? 48 8D ?? ?? EB ?? 33 ?? 8B ?? ?? C1 ??"))
        SDK::Offsets::GObjects = static_cast<uint32_t>(Memory::GetRelativeAddr(GObjects + 0x3) - reinterpret_cast<std::uint8_t*>(ExeModule));

    if (auto* AppendString = Memory::FindPattern("Offsets: AppendString", "48 8D ?? ?? ?? 48 89 ?? ?? ?? E8 ?? ?? ?? ?? 83 ?? ?? ?? 00 48 8D ?? ?? ?? ?? ?? 41 ?? 01 00 00 00 48 8B ??"))
        SDK::Offsets::AppendString = static_cast<uint32_t>(Memory::GetRelativeAddr(AppendString + 0xB) - reinterpret_cast<std::uint8_t*>(ExeModule));

    if (auto* ProcessEvent = Memory::FindPattern("Offsets: ProcessEvent", "80 3D ?? ?? ?? ?? 00 75 ?? ?? 8B ?? ?? 8B ?? ?? 8B ?? E8 ?? ?? ?? ?? 48 8B ?? ?? ??"))
        SDK::Offsets::ProcessEvent = static_cast<uint32_t>(Memory::GetRelativeAddr(ProcessEvent + 0x13) - reinterpret_cast<std::uint8_t*>(ExeModule));

    if (!SDK::Offsets::GObjects || !SDK::Offsets::AppendString || !SDK::Offsets::ProcessEvent) {
        LOG_ERROR("Offsets: Failed to retrieve offsets for the SDK!");
        return false;
    }

    LOG_INFO("Offsets: GObjects: 0x{:x}", SDK::Offsets::GObjects);
    LOG_INFO("Offsets: AppendString: 0x{:x}", SDK::Offsets::AppendString);
    LOG_INFO("Offsets: ProcessEvent: 0x{:x}", SDK::Offsets::ProcessEvent);

    return true;
}

void Resolution() 
{
    // Get current resolution
    MAKE_MIDHOOK(CurrentResolution_sh, "Current Resolution", "89 ?? ?? ?? 48 85 ?? 0F 84 ?? ?? ?? ?? 48 8B ?? ?? ?? ?? ?? 48 85 ?? 4C 8D ?? ??", 0xD, [](SafetyHookContext& ctx) {          
        int ResX = *reinterpret_cast<int*>(ctx.rdx + 0xA0);
        int ResY = *reinterpret_cast<int*>(ctx.rdx + 0xA4);

        Screen::CalculateAspectRatio(ResX, ResY);
    });

    // Adjust AspectRatioAxisConstraint
    MAKE_MIDHOOK(AspectRatioAxisConstraint_sh, "AspectRatioAxisConstraint", "48 ?? ?? ?? ?? 00 00 4C ?? ?? 4D ?? ?? E8 ?? ?? ?? ?? 48 8B ?? ?? ?? ?? ??", 0, [](SafetyHookContext& ctx) {          
        Camera::Tick();
        TickSkillTreeSceneCaptureFix();

        if (!Config::FixAspect) return;

        if (Screen::AspectRatio > Screen::NativeAspect) 
            ctx.rdx = 0;
    });

    // Disable bConstrainAspectRatio
    MAKE_MIDHOOK(ConstrainAspectRatio_sh, "ConstrainAspectRatio", "89 ?? ?? 0F B6 ?? ?? ?? ?? ?? D1 ?? 33 ?? 83 ?? 02 33 ?? 89 ?? ??", 0, [](SafetyHookContext& ctx) {          
        if (!Config::FixAspect) return;
        
        ctx.rcx = 0;
    }); 
}

void HUD()
{
    // Fix HUD issues
    MAKE_MIDHOOK(ActivateWidget_sh, "HUD: Activate Widget", "48 8B ?? E8 ?? ?? ?? ?? 80 ?? ?? ?? ?? ?? 00 74 ?? 48 8B ?? E8 ?? ?? ?? ?? 48 8B ?? 48 85 ?? 0F 84 ?? ?? ?? ??", 0, [](SafetyHookContext& ctx) {
        if (!Config::FixHUD) return;

        auto obj = reinterpret_cast<SDK::UObject*>(ctx.rcx);
        if (!obj->Class || !obj->Class->Class) return;

        std::string objName = obj->GetName();
        LOG_DEBUG("HUD: Activate Widget: Activated {}", objName);

        if (obj->IsA(SDK::UWBP_InGameHUD_C::StaticClass())) {
            auto* hud = static_cast<SDK::UWBP_InGameHUD_C*>(obj);

            if (hud->WBP_HitDamage && hud->WBP_HitDamage->WidgetTree && hud->WBP_HitDamage->WidgetTree->RootWidget) {
                auto* rootOverlay = static_cast<SDK::UOverlay*>(hud->WBP_HitDamage->WidgetTree->RootWidget);
                if (auto* imageSlot = GetOverlaySlotByName(rootOverlay, "Image")) {
                    SetOverlaySlotAlignment(imageSlot, SDK::EHorizontalAlignment::HAlign_Fill, SDK::EVerticalAlignment::VAlign_Fill);
                    LOG_DEBUG("HUD: Activate Widget: Spanned damage vignette.");
                }
            }
        }
        else if (obj->IsA(SDK::UAibouSkillTreeWidget::StaticClass())) {
            auto* skillTree = static_cast<SDK::UAibouSkillTreeWidget*>(obj);

            if (skillTree->WidgetTree && skillTree->WidgetTree->RootWidget) {
                auto* rootOverlay = static_cast<SDK::UOverlay*>(skillTree->WidgetTree->RootWidget);
                if (auto* skillTreeSlot = GetOverlaySlotByName(rootOverlay, "TreeContainer")) {
                    SetOverlaySlotAlignment(skillTreeSlot, SDK::EHorizontalAlignment::HAlign_Center, SDK::EVerticalAlignment::VAlign_Center);
                    LOG_DEBUG("HUD: Activate Widget: Fixed offset skilltree.");
                }
            }

            bool viewerLayoutFixed = false;
            if (skillTree->SkillTreeViewer) {
                viewerLayoutFixed |= SetWidgetSlotToFill(skillTree->SkillTreeViewer);
                viewerLayoutFixed |= SetWidgetSlotToFill(skillTree->SkillTreeViewer->ViewerImage);
            }
            if (viewerLayoutFixed)
                LOG_DEBUG("HUD: Activate Widget: Spanned the skill-tree scene viewer.");

            QueueSkillTreeSceneCaptureFix();
        }
        else if (objName.starts_with("WBP_CampMenu_C")) { // Dump this class
            auto* campMenu = static_cast<SDK::UUserWidget*>(obj);

            if (campMenu->WidgetTree && campMenu->WidgetTree->RootWidget) {
                auto* rootOverlay = static_cast<SDK::UOverlay*>(campMenu->WidgetTree->RootWidget);

                if (auto* campMenuSlot = GetOverlaySlotByName(rootOverlay, "AibouOverlay_47")) {
                    SetOverlaySlotAlignment(campMenuSlot, SDK::EHorizontalAlignment::HAlign_Fill, SDK::EVerticalAlignment::VAlign_Fill);
                    LOG_DEBUG("HUD: Activate Widget: Spanned camp menu.");
                }
                if (auto* campBgSlot = GetOverlaySlotByName(rootOverlay, "BG_Pattern")) {
                    SetOverlaySlotAlignment(campBgSlot, SDK::EHorizontalAlignment::HAlign_Fill, SDK::EVerticalAlignment::VAlign_Fill);
                    LOG_DEBUG("HUD: Activate Widget: Spanned camp menu background.");
                }
            }
        }
    });
    
    // Fix stretched movies
    MAKE_MIDHOOK(VideoPlayerOpen_sh, "HUD: Movies", "48 8B ?? ?? ?? ?? ?? E8 ?? ?? ?? ?? 84 ?? 75 ?? 48 8B ?? E8 ?? ?? ?? ?? 48 8B ?? E8 ?? ?? ?? ?? 48 8B ?? ?? ?? ?? ?? E8 ?? ?? ?? ??", 0, [](SafetyHookContext& ctx) {
        if (!Config::FixHUD) return;

        auto obj = reinterpret_cast<SDK::UObject*>(ctx.rcx);
        if (!obj->Class || !obj->Class->Class) return;
        if (!obj->IsA(SDK::UAibouMoviePlayerWidget::StaticClass())) return;

        auto* movie = static_cast<SDK::UAibouMoviePlayerWidget*>(obj);
        if (!movie->VideoPlayer) return;

        auto* vp = static_cast<SDK::UCommonVideoPlayer*>(movie->VideoPlayer);
        if (!vp->Slot) return;

        auto* vpOverlaySlot = static_cast<SDK::UOverlaySlot*>(vp->Slot);
        if (Screen::AspectRatio > Screen::NativeAspect) {
            float width = (2160.0f * Screen::AspectRatio - 3840.0f) / 2.0f;
            vpOverlaySlot->SetPadding(SDK::FMargin(width, 0.0f, width, 0.0f));
        }
        else {
            float height = (3840.0f / Screen::AspectRatio - 2160.0f) / 2.0f;
            vpOverlaySlot->SetPadding(SDK::FMargin(0.0f, height, 0.0f, height));
        }  
        
        LOG_DEBUG("HUD: Movies: Fixed stretched video playback.");
    });
}

void ConstructConsole()
{
    if (Config::EnableConsole) {
        SDK::UEngine* Engine = nullptr;

        // Wait for GEngine
        for (int i = 0; i < 200 && (!Engine || !Engine->ConsoleClass || !Engine->GameViewport); ++i) { // 20s
            Engine = SDK::UEngine::GetEngine();
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }

        if (!Engine || !Engine->ConsoleClass || !Engine->GameViewport) {
            LOG_ERROR("Enable Console:Failed to find GEngine address after 20 seconds.");
            return;
        }

        // Construct console
        auto* NewObject = SDK::UGameplayStatics::SpawnObject(Engine->ConsoleClass, Engine->GameViewport);
        if (!NewObject) {
            LOG_ERROR("Enable Console: Failed to construct console object.");
            return;
        }

        Engine->GameViewport->ViewportConsole = static_cast<SDK::UConsole*>(NewObject);
        LOG_INFO("Enable Console: Console object constructed successfully.");

        // Check console keybind
        if (auto* InputSettings = SDK::UInputSettings::GetDefaultObj()) {
            if (InputSettings->ConsoleKeys && InputSettings->ConsoleKeys.Num() > 0)
                LOG_INFO("Enable Console: Accessible via the '{}' key.", InputSettings->ConsoleKeys[0].KeyName.ToString());
            else
                LOG_WARN("Enable Console: Enabled, but no console keybind was found.");
        } 
        else {
            LOG_ERROR("Enable Console: Failed to retrieve default InputSettings.");
        }
    }
}

DWORD WINAPI Hotkey(LPVOID)
{
    bool last = false;
    while (true) {
        bool now = (GetAsyncKeyState(VK_F2) & 0x8000) != 0;
        if (now && !last) {
            Config::FixAspect = Config::FixHUD = !Config::FixHUD;
            LOG_DEBUG("Hotkey: FixAspect/FixHUD {}.", Config::FixAspect ? "enabled" : "disabled");
        }
        last = now;
        Sleep(50);
    }
    return 0;
}

DWORD __stdcall Main(void*)
{
    Logger::Init();
    Config::Init();
    Camera::Init();

    if (GetSDKOffsets()) {
        LOG_INFO("----------");
        Resolution();
        HUD();
        ConstructConsole();
        LOG_INFO("----------");
    }

    #ifdef _DEBUG
    HANDLE hotkeyHandle = CreateThread(NULL, 0, Hotkey, 0, NULL, 0);
    if (hotkeyHandle) CloseHandle(hotkeyHandle);
    #endif

    return 0;
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID lpReserved)
{
    switch (ul_reason_for_call) {
    case DLL_PROCESS_ATTACH: { 
        DisableThreadLibraryCalls(hModule);
        
        ThisModule = hModule;
        ExeModule = GetModuleHandle(NULL);

        FixPath = Logger::GetModulePath(ThisModule).remove_filename();
        ExePath = Logger::GetModulePath(ExeModule);

        ExeName = ExePath.filename().string();
        ExePath = ExePath.remove_filename();

        HANDLE mainHandle = CreateThread(NULL, 0, Main, 0, NULL, 0);
        if (mainHandle) {
            SetThreadPriority(mainHandle, THREAD_PRIORITY_HIGHEST);
            CloseHandle(mainHandle);
        }
        break;
    }
    case DLL_THREAD_ATTACH:
    case DLL_THREAD_DETACH:
    case DLL_PROCESS_DETACH:
        break;
    }
    return TRUE;
}
