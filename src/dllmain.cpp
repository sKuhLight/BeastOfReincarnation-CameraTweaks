#include "stdafx.h"
#include "globals.h"
#include "logger.h"
#include "config.h"
#include "memory.h"
#include "screen.h"
#include "camera.h"
#include "diagnostics.h"
#include "focus.h"
#include "overlay.h"
#include "upscaler.h"
#include "dxgiproxy.h"

#include "SDK/Basic.hpp"
#include "SDK/Engine_classes.hpp"
#include "SDK/UMG_classes.hpp"

#include "SDK/WBP_InGameHUD_classes.hpp"
#include "SDK/WBP_HitDamage_classes.hpp"

// Walks the widget tree through the Slots/Content members directly; the
// GetChildrenCount/GetChildAt accessors would cost a ProcessEvent dispatch per
// child, and FName comparison avoids materializing a string per widget.
SDK::UWidget* FindWidgetByName(SDK::UWidget* widget, const SDK::FName& name)
{
    if (!widget) return nullptr;
    if (widget->Name == name) return widget;

    if (widget->IsA(SDK::UPanelWidget::StaticClass())) {
        auto* panel = static_cast<SDK::UPanelWidget*>(widget);
        for (SDK::UPanelSlot* slot : panel->Slots)
            if (auto* found = slot ? FindWidgetByName(slot->Content, name) : nullptr)
                return found;
    }
    return nullptr;
}

SDK::UOverlaySlot* GetOverlaySlotByName(SDK::UWidget* root, const SDK::FName& name)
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
        Focus::Tick();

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

        LOG_DEBUG("HUD: Activate Widget: Activated {}", obj->GetName());

        // The Blueprint widget classes are matched by FName: their StaticClass()
        // would rescan the whole object array on every activation for as long as
        // the Blueprint is not loaded (title screen, menus).
        static const SDK::FName inGameHudClassName = SDK::UWBP_InGameHUD_C::StaticName();
        static const SDK::FName campMenuClassName = SDK::BasicFilesImplUtils::StringToName(L"WBP_CampMenu_C");
        static const SDK::FName imageName = SDK::BasicFilesImplUtils::StringToName(L"Image");
        static const SDK::FName treeContainerName = SDK::BasicFilesImplUtils::StringToName(L"TreeContainer");
        static const SDK::FName campMenuOverlayName = SDK::BasicFilesImplUtils::StringToName(L"AibouOverlay_47");
        static const SDK::FName campMenuBackgroundName = SDK::BasicFilesImplUtils::StringToName(L"BG_Pattern");

        if (obj->IsA(inGameHudClassName)) {
            auto* hud = static_cast<SDK::UWBP_InGameHUD_C*>(obj);

            if (hud->WBP_HitDamage && hud->WBP_HitDamage->WidgetTree && hud->WBP_HitDamage->WidgetTree->RootWidget) {
                auto* rootOverlay = static_cast<SDK::UOverlay*>(hud->WBP_HitDamage->WidgetTree->RootWidget);
                if (auto* imageSlot = GetOverlaySlotByName(rootOverlay, imageName)) {
                    SetOverlaySlotAlignment(imageSlot, SDK::EHorizontalAlignment::HAlign_Fill, SDK::EVerticalAlignment::VAlign_Fill);
                    LOG_DEBUG("HUD: Activate Widget: Spanned damage vignette.");
                }
            }
        }
        else if (obj->IsA(SDK::UAibouSkillTreeWidget::StaticClass())) {
            auto* skillTree = static_cast<SDK::UAibouSkillTreeWidget*>(obj);

            if (skillTree->WidgetTree && skillTree->WidgetTree->RootWidget) {
                auto* rootOverlay = static_cast<SDK::UOverlay*>(skillTree->WidgetTree->RootWidget);
                if (auto* skillTreeSlot = GetOverlaySlotByName(rootOverlay, treeContainerName)) {
                    SetOverlaySlotAlignment(skillTreeSlot, SDK::EHorizontalAlignment::HAlign_Center, SDK::EVerticalAlignment::VAlign_Center);
                    LOG_DEBUG("HUD: Activate Widget: Fixed offset skilltree.");
                }
            }
        }
        else if (obj->IsA(campMenuClassName)) { // Dump this class
            auto* campMenu = static_cast<SDK::UUserWidget*>(obj);

            if (campMenu->WidgetTree && campMenu->WidgetTree->RootWidget) {
                auto* rootOverlay = static_cast<SDK::UOverlay*>(campMenu->WidgetTree->RootWidget);

                if (auto* campMenuSlot = GetOverlaySlotByName(rootOverlay, campMenuOverlayName)) {
                    SetOverlaySlotAlignment(campMenuSlot, SDK::EHorizontalAlignment::HAlign_Fill, SDK::EVerticalAlignment::VAlign_Fill);
                    LOG_DEBUG("HUD: Activate Widget: Spanned camp menu.");
                }
                if (auto* campBgSlot = GetOverlaySlotByName(rootOverlay, campMenuBackgroundName)) {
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

        // Wait for GEngine. Each failed GetEngine() walks the whole object
        // array, so bail out of the loop the moment everything is ready
        // instead of sleeping once more.
        for (int i = 0; i < 200; ++i) { // 20s
            Engine = SDK::UEngine::GetEngine();
            if (Engine && Engine->ConsoleClass && Engine->GameViewport)
                break;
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
    // Only reports; the work happened in DllMain, where there was no log file yet.
    DxgiProxy::ReportStartup();
    Diagnostics::Init();
    Camera::Init();
    Focus::Init();
    // Overlay hooks install themselves on the first F12 (Overlay::SetOpen):
    // the game's fragile presentation stack (frame-generation proxies) must
    // not see a single patched byte during startup.

    if (GetSDKOffsets()) {
        LOG_INFO("----------");
        Resolution();
        HUD();
        Upscaler::InstallStartupFix();
        // The raised priority was for the pattern scans above; the console
        // wait loop and everything after must not preempt the game's own
        // loading threads.
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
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

        // dxgi.dll proxy mode, and only when this binary was deployed under that name. It has
        // to run here rather than on the Main thread: the loader is resolving the game's dxgi
        // imports right now, so the system DLL and ReShade have to be in place before this
        // function returns. A no-op in ASI mode, and it cannot fail the module load.
        DxgiProxy::OnProcessAttach();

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
