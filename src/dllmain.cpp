#include "stdafx.h"
#include "globals.h"
#include "logger.h"
#include "config.h"
#include "memory.h"
#include "screen.h"

#include "SDK/Basic.hpp"
#include "SDK/Engine_classes.hpp"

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

    if (Config::FixAspect) {
        // Adjust AspectRatioAxisConstraint
        MAKE_MIDHOOK(AspectRatioAxisConstraint_sh, "AspectRatioAxisConstraint", "48 ?? ?? ?? ?? 00 00 4C ?? ?? 4D ?? ?? E8 ?? ?? ?? ?? 48 8B ?? ?? ?? ?? ??", 0, [](SafetyHookContext& ctx) {          
            if (Screen::AspectRatio > Screen::NativeAspect) 
                ctx.rdx = 0;
        });

        // Disable bConstrainAspectRatio
        MAKE_MIDHOOK(ConstrainAspectRatio_sh, "ConstrainAspectRatio", "89 ?? ?? 0F B6 ?? ?? ?? ?? ?? D1 ?? 33 ?? 83 ?? 02 33 ?? 89 ?? ??", 0, [](SafetyHookContext& ctx) {          
            ctx.rcx = 0;
        });
    }
}

void HUD()
{
    if (Config::FixHUD) {
        // TODO
    }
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
        
        if (NewObject = SDK::UGameplayStatics::SpawnObject(Engine->ConsoleClass, Engine->GameViewport)) {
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

        WCHAR path[MAX_PATH] = {0};
        GetModuleFileNameW(ThisModule, path, MAX_PATH);
        FixPath = std::filesystem::path(path).remove_filename();

        GetModuleFileNameW(ExeModule, path, MAX_PATH);
        ExePath = std::filesystem::path(path);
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