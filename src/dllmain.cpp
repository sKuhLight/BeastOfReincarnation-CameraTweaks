#include "stdafx.h"
#include "globals.h"
#include "logger.h"
#include "config.h"
#include "memory.h"
#include "screen.h"


#include "SDK/Basic.hpp"
#include "SDK/Engine_classes.hpp"
#include "SDK/UMG_classes.hpp"

#include "SDK/WBP_OverallUILayout_classes.hpp"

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

void SkipIntro() 
{
    if (Config::IntroSkip) {
        // TODO
    }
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
    // Fix HUD layout issues
    MAKE_MIDHOOK(RegisterUILayer_sh, "HUD: Layers", "48 8B ?? C7 ?? ?? ?? 00 00 00 00 48 8D ?? ?? ?? ?? ?? 48 ?? ?? ?? ?? 49 ?? ?? ?? ?? ?? ?? 0F 28 ?? ?? ??", 0, [](SafetyHookContext& ctx) {
        if (!Config::FixHUD) return;

        auto obj = reinterpret_cast<SDK::UObject*>(ctx.rcx);
        if (!obj->Class || !obj->Class->Class) return;
        if (!obj->IsA(SDK::UWBP_OverallUILayout_C::StaticClass())) return;

        auto* layout = static_cast<SDK::UWBP_OverallUILayout_C*>(obj);
        if (!layout->Menu_Stack) return;
        if (!layout->Menu_Stack->Slot) return;

        // Adjust menus to 16:9
        auto* menuOverlaySlot = static_cast<SDK::UOverlaySlot*>(layout->Menu_Stack->Slot);
        
        if (Screen::AspectRatio > Screen::NativeAspect)
            menuOverlaySlot->SetHorizontalAlignment(SDK::EHorizontalAlignment::HAlign_Center);
        else 
            menuOverlaySlot->SetVerticalAlignment(SDK::EVerticalAlignment::VAlign_Center);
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

DWORD WINAPI HotkeyThread(LPVOID)
{
    bool last = false;
    while (true) {
        bool now = (GetAsyncKeyState(VK_F2) & 0x8000) != 0;
        if (now && !last) {
            Config::FixAspect = !Config::FixAspect;
            Config::FixHUD = !Config::FixHUD;
        }
        last = now;
        Sleep(50);
    }
}

DWORD __stdcall Main(void*)
{
    Logger::Init();
    Config::Init();

    if (GetSDKOffsets()) {
        LOG_INFO("----------");
        SkipIntro();
        Resolution();
        HUD();
        ConstructConsole();
        LOG_INFO("----------");
    }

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

        CreateThread(nullptr, 0, HotkeyThread, nullptr, 0, nullptr);

        break;
    }
    case DLL_THREAD_ATTACH:
    case DLL_THREAD_DETACH:
    case DLL_PROCESS_DETACH:
        break;
    }
    return TRUE;
}