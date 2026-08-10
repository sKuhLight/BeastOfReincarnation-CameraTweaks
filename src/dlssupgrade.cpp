#include "stdafx.h"
#include "globals.h"
#include "dlssupgrade.h"
// Only for the two INI round-trip functions at the bottom; the NGX detours read the
// atomics this module owns, never an INI item.
#include "config.h"

// d3d12.h FIRST, for the same reason dlssg.cpp does it: the NGX headers forward declare
// ID3D11Resource / ID3D12Resource as plain structs, which is only compatible with the real
// declarations if those are already visible. Only the parameter interface is used here.
#include <d3d12.h>

// Official NVIDIA NGX headers (external/ngx/include). Only the parameter interface, the
// parameter NAME constants and the two enums are used; not a single NGX entry point is
// called from here, so the ASI gains no static import.
#include "nvsdk_ngx_params.h"

#include <cstring>

namespace DlssUpgrade
{
    namespace
    {
        //
        // ---------------------------------------------------------------- configuration
        //

        // The folder the release package places next to the game executable. It already
        // carries the Streamline runtime for frame generation; nvngx_dlss.dll 310.7 rides
        // along in the same folder, which is why the DLL override needs no new payload.
        constexpr const wchar_t* PayloadFolder = L"NativeDLSSG_Streamline";

        // The one and only file name we ever redirect. Deliberately not a substring match:
        // nvngx_dlssg.dll (frame generation) and nvngx_dlssd.dll (ray reconstruction) live
        // in the same folder and must keep going wherever their caller wanted them.
        constexpr const wchar_t* TargetFileName = L"nvngx_dlss.dll";

        //
        // ---------------------------------------------------------------------- plumbing
        //

        LogSink logSink;
        std::mutex logMutex;

        void Log(std::string_view message)
        {
            // The sinks write to a shared file; the loader detours call this from whatever
            // thread the game happens to load a DLL on.
            std::lock_guard<std::mutex> lock(logMutex);
            if (logSink) logSink(message);
        }

        std::atomic<bool> armed{ false };

        // The runtime-tunable knobs. Read from the NGX callback (render thread) and written
        // from the overlay (present thread), so both are atomics rather than plain ints.
        std::atomic<int> qualityOverride{ -1 };
        std::atomic<int> presetOverride{ 0 };

        // What UltraPerformance drives r.ScreenPercentage to. See the header: the mode's real
        // 33 provably takes this game's DLSS pass out, so the value is configurable and
        // defaults to the lowest one that was measured to keep it.
        constexpr float UltraPerformanceRealRatio = 33.0f;
        constexpr float UltraPerformanceMin       = 33.0f;
        constexpr float UltraPerformanceMax       = 99.0f;
        constexpr float UltraPerformanceSafe      = 50.0f;

        // Written by Configure and by every F5 reload (ApplyConfigSnapshot), read from the game
        // thread every tick through QualityScreenPercentage.
        std::atomic<float> ultraPerformancePercentage{ UltraPerformanceSafe };

        // Clamped here as well as by the Config item: this is the value the render resolution
        // is derived from, and a NaN or a 5 out of a hand-edited INI would be a black screen.
        // The NaN case is why the test is a range and not a pair of min/max clamps - every
        // comparison against a NaN is false, so it falls through to the safe value.
        float SanitizeUltraPercentage(float value)
        {
            return (value >= UltraPerformanceMin && value <= UltraPerformanceMax)
                 ? value
                 : UltraPerformanceSafe;
        }

        // The engine bridge. The struct is only written by the game thread and read by the
        // overlay, but "only" is not "never", so it gets a lock like the resident-module
        // cache does; the flags next to it are on the hot path of neither.
        std::mutex   engineMutex;
        EngineBridge engineBridge;
        // Same owner, same lock: the game thread writes it, the overlay reads it.
        ScreenPercentage screenPercentage;

        // The lock-free half of the same publication, for the present-thread drought detector
        // in dlssg.cpp - see GetScreenPercentageStamp in the header.
        std::atomic<uint64_t> stampSerial{ 0 };
        std::atomic<uint64_t> stampTick{ 0 };
        std::atomic<int>      stampQuality{ -1 };
        std::atomic<float>    stampPercentage{ 0.0f };
        float                 stampLastWanted = 0.0f;   // game thread only, guarded by engineMutex
        std::atomic<bool>     rebuildRequested{ false };
        std::atomic<uint64_t> rebuildsRequested{ 0 };
        std::atomic<uint64_t> rebuildsPerformed{ 0 };

        // A-D were retired with the 310.x runtime. An INI that still names one keeps working
        // - ParsePreset answers it - but the runtime quietly substitutes its own default, and
        // a preset that silently does nothing is exactly the kind of thing a log should say
        // out loud. Once per session is enough; after that it is noise.
        std::atomic<bool> legacyPresetLogged{ false };

        bool IsRetiredPreset(int preset)
        {
            return preset >= 1 && preset <= 4;
        }

        void LogRetiredPresetOnce(int preset)
        {
            if (!IsRetiredPreset(preset) || legacyPresetLogged.exchange(true))
                return;

            try {
                Log(std::format("render preset {} was REMOVED from the 310.x runtime (the header says \"use preset J or "
                                "K\"). The hint is still written, but DLSS falls back to its own default and the image "
                                "will not change. Pick K (transformer) or, for the last CNN model, E or F.",
                    PresetName(preset)));
            }
            catch (...) {
            }
        }

        std::string WideToUtf8(const wchar_t* text)
        {
            if (!text || !*text) return {};

            const int size = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
            if (size <= 1) return {};

            std::string out(static_cast<size_t>(size) - 1, '\0');
            WideCharToMultiByte(CP_UTF8, 0, text, -1, out.data(), size, nullptr, nullptr);
            return out;
        }

        std::wstring ToLower(std::wstring value)
        {
            std::transform(value.begin(), value.end(), value.begin(),
                [](wchar_t c) { return static_cast<wchar_t>(::towlower(c)); });
            return value;
        }

        // File name of a path, whether it is absolute, relative or a bare name. Lower cased,
        // because everything that compares paths here compares them case-insensitively.
        std::wstring LowerFileName(const wchar_t* path)
        {
            if (!path || !*path) return {};

            const std::wstring_view view(path);
            const size_t slash = view.find_last_of(L"\\/");
            return ToLower(std::wstring(slash == std::wstring_view::npos ? view : view.substr(slash + 1)));
        }

        std::wstring ModulePath(HMODULE module)
        {
            wchar_t buffer[MAX_PATH * 2]{};
            const DWORD length = GetModuleFileNameW(module, buffer, static_cast<DWORD>(std::size(buffer)));
            if (length == 0 || length >= std::size(buffer)) return {};
            return std::wstring(buffer, length);
        }

        //
        // ------------------------------------------------------------------ file version
        //

        using PFN_GetFileVersionInfoSizeW = DWORD (WINAPI*)(LPCWSTR, LPDWORD);
        using PFN_GetFileVersionInfoW     = BOOL  (WINAPI*)(LPCWSTR, DWORD, DWORD, LPVOID);
        using PFN_VerQueryValueW          = BOOL  (WINAPI*)(LPCVOID, LPCWSTR, LPVOID*, PUINT);

        struct VersionApi
        {
            PFN_GetFileVersionInfoSizeW GetSize = nullptr;
            PFN_GetFileVersionInfoW     GetInfo = nullptr;
            PFN_VerQueryValueW          Query   = nullptr;

            [[nodiscard]] bool Valid() const { return GetSize && GetInfo && Query; }
        };

        // version.dll is resolved dynamically so the link command needs no version.lib -
        // the same trick diagnostics.cpp and streamline.cpp use.
        const VersionApi& Version()
        {
            static VersionApi api = [] {
                VersionApi result{};
                HMODULE module = LoadLibraryW(L"version.dll");
                if (!module) return result;

                result.GetSize = reinterpret_cast<PFN_GetFileVersionInfoSizeW>(GetProcAddress(module, "GetFileVersionInfoSizeW"));
                result.GetInfo = reinterpret_cast<PFN_GetFileVersionInfoW>(GetProcAddress(module, "GetFileVersionInfoW"));
                result.Query   = reinterpret_cast<PFN_VerQueryValueW>(GetProcAddress(module, "VerQueryValueW"));
                return result;
            }();
            return api;
        }

        std::string FileVersion(const std::wstring& path)
        {
            const VersionApi& api = Version();
            if (!api.Valid() || path.empty()) return "unknown";

            DWORD handle = 0;
            const DWORD size = api.GetSize(path.c_str(), &handle);
            if (size == 0) return "unknown";

            std::vector<std::byte> block(size);
            if (!api.GetInfo(path.c_str(), handle, size, block.data())) return "unknown";

            void* value = nullptr;
            UINT length = 0;
            if (!api.Query(block.data(), L"\\", &value, &length) || !value || length < sizeof(VS_FIXEDFILEINFO))
                return "unknown";

            const auto* fixed = static_cast<const VS_FIXEDFILEINFO*>(value);
            if (fixed->dwSignature != 0xFEEF04BD) return "unknown";

            return std::format("{}.{}.{}.{}",
                HIWORD(fixed->dwFileVersionMS), LOWORD(fixed->dwFileVersionMS),
                HIWORD(fixed->dwFileVersionLS), LOWORD(fixed->dwFileVersionLS));
        }

        //
        // ------------------------------------------------------------- the DLL override
        //

        // Everything the redirection needs, filled once in Configure and never written
        // again. The detours only read - they run on the game's threads and must not take
        // a lock for something that cannot change.
        std::wstring replacementPath;        // ...\NativeDLSSG_Streamline\nvngx_dlss.dll
        std::wstring replacementPathLower;
        std::string  replacementVersion;
        bool         replacementPresent = false;
        std::atomic<bool> upgradeWanted{ false };

        std::atomic<uint64_t> redirectCount{ 0 };
        std::atomic<bool>     redirectLogged{ false };
        std::atomic<bool>     missingLogged{ false };

        // What ended up resident, resolved lazily and cached: GetStatus runs once per
        // overlay frame and reading a version resource off disk every frame would be
        // absurd, but the module can appear at any time so it cannot be resolved once.
        std::mutex   residentMutex;
        HMODULE      residentModule = nullptr;
        std::string  residentVersion;
        std::string  residentPath;

        void RefreshResident()
        {
            const HMODULE module = GetModuleHandleW(TargetFileName);

            std::lock_guard<std::mutex> lock(residentMutex);
            if (module == residentModule) return;

            residentModule = module;
            if (!module) {
                residentVersion.clear();
                residentPath.clear();
                return;
            }

            const std::wstring path = ModulePath(module);
            residentPath    = WideToUtf8(path.c_str());
            residentVersion = FileVersion(path);
        }

        //
        // ------------------------------------------------------------- the quality picker
        //

        // The original NGX callback, captured the first time a parameter object hands one
        // over. One pointer for the whole process: it is a function inside nvngx_dlss.dll,
        // so every parameter object stores the same address. If that assumption is ever
        // violated the mismatch is logged and the first one keeps being used - calling the
        // wrong original would be worse than calling a stale one.
        std::atomic<void*> originalCallback{ nullptr };
        std::atomic<bool>  callbackHooked{ false };
        std::atomic<bool>  callbackMismatchLogged{ false };
        std::atomic<uint64_t> callbackCalls{ 0 };
        std::atomic<uint64_t> featuresCreated{ 0 };

        // What the wrapper last answered, purely for the overlay.
        std::atomic<uint32_t> lastRenderWidth{ 0 };
        std::atomic<uint32_t> lastRenderHeight{ 0 };
        std::atomic<uint32_t> lastDisplayWidth{ 0 };
        std::atomic<uint32_t> lastDisplayHeight{ 0 };

        // What the last feature CREATION was handed, which on this build is a different thing
        // entirely: the engine stops asking the callback after start-up, so the four values
        // above go stale while these keep telling the truth about the render resolution.
        std::atomic<uint32_t> createRenderWidth{ 0 };
        std::atomic<uint32_t> createRenderHeight{ 0 };
        std::atomic<uint32_t> createDisplayWidth{ 0 };
        std::atomic<uint32_t> createDisplayHeight{ 0 };

        using PFN_OptimalSettingsCallback = NVSDK_NGX_Result (NVSDK_CONV*)(NVSDK_NGX_Parameter*);

        // The SEH bodies below are separate functions with POD locals only: MSVC refuses
        // __try in any function that also needs C++ object unwinding, and a parameter object
        // that came out of a driver DLL is exactly the kind of pointer that deserves a guard.

        // Substitutes the quality mode, runs the original, and reports what came back.
        // Returns the NGX result, or NVSDK_NGX_Result_Fail if the original is gone.
        NVSDK_NGX_Result RunCallbackGuarded(PFN_OptimalSettingsCallback original,
                                            NVSDK_NGX_Parameter* parameters,
                                            int override,
                                            int* requestedOut,
                                            unsigned int* renderWidthOut,
                                            unsigned int* renderHeightOut,
                                            unsigned int* displayWidthOut,
                                            unsigned int* displayHeightOut) noexcept
        {
            __try {
                int requested = -1;
                parameters->Get(NVSDK_NGX_Parameter_PerfQualityValue, &requested);
                *requestedOut = requested;

                // The engine writes the display resolution into Width/Height before it calls
                // the callback; the original answers with OutWidth/OutHeight.
                parameters->Get(NVSDK_NGX_Parameter_Width,  displayWidthOut);
                parameters->Get(NVSDK_NGX_Parameter_Height, displayHeightOut);

                if (override >= 0 && override != requested)
                    parameters->Set(NVSDK_NGX_Parameter_PerfQualityValue, override);

                const NVSDK_NGX_Result result = original(parameters);

                parameters->Get(NVSDK_NGX_Parameter_OutWidth,  renderWidthOut);
                parameters->Get(NVSDK_NGX_Parameter_OutHeight, renderHeightOut);

                // PerfQualityValue is deliberately LEFT at the override. Unreal sets it
                // itself before every call, so nothing of the engine's is corrupted, and a
                // caller that creates the feature straight off this object then gets a mode
                // that matches the resolution it just read.
                return result;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return NVSDK_NGX_Result_Fail;
            }
        }

        NVSDK_NGX_Result NVSDK_CONV OptimalSettingsWrapper(NVSDK_NGX_Parameter* parameters)
        {
            const auto original = reinterpret_cast<PFN_OptimalSettingsCallback>(
                originalCallback.load(std::memory_order_acquire));

            // Cannot happen - the original is stored before the wrapper address is ever
            // written into a parameter object - but a null call here would take the game out.
            if (!original || !parameters) return NVSDK_NGX_Result_Fail;

            int          requested = -1;
            unsigned int renderWidth = 0, renderHeight = 0, displayWidth = 0, displayHeight = 0;

            const int override = qualityOverride.load(std::memory_order_relaxed);
            const NVSDK_NGX_Result result = RunCallbackGuarded(original, parameters, override,
                &requested, &renderWidth, &renderHeight, &displayWidth, &displayHeight);

            lastRenderWidth.store(renderWidth, std::memory_order_relaxed);
            lastRenderHeight.store(renderHeight, std::memory_order_relaxed);
            lastDisplayWidth.store(displayWidth, std::memory_order_relaxed);
            lastDisplayHeight.store(displayHeight, std::memory_order_relaxed);

            const uint64_t call = callbackCalls.fetch_add(1, std::memory_order_relaxed);

            // The engine asks for every mode it wants to offer, so this fires a handful of
            // times per resolution change. Only the first round is written out in full.
            // The try/catch is not decoration: this function returns into NGX, which is C
            // code, and an escaping C++ exception there would take the process down.
            if (call < 8) {
                try {
                    Log(std::format("optimal settings: game asked for {}, answered with {} -> render {}x{} for display {}x{} (NGX result 0x{:X})",
                        QualityName(requested), QualityName(override >= 0 ? override : requested),
                        renderWidth, renderHeight, displayWidth, displayHeight,
                        static_cast<unsigned>(result)));
                }
                catch (...) {
                }
            }

            return result;
        }

        // Reads the callback pointer out of a parameter object. Separate for the SEH guard.
        bool ReadCallbackGuarded(NVSDK_NGX_Parameter* parameters, void** out) noexcept
        {
            __try {
                void* value = nullptr;
                const NVSDK_NGX_Result result =
                    parameters->Get(NVSDK_NGX_Parameter_DLSSOptimalSettingsCallback, &value);
                *out = (result == NVSDK_NGX_Result_Success) ? value : nullptr;
                return result == NVSDK_NGX_Result_Success;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                *out = nullptr;
                return false;
            }
        }

        bool WriteCallbackGuarded(NVSDK_NGX_Parameter* parameters, void* value) noexcept
        {
            __try {
                parameters->Set(NVSDK_NGX_Parameter_DLSSOptimalSettingsCallback, value);
                return true;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        //
        // -------------------------------------------------------------- the preset picker
        //

        // All five hints in one go. DLSS picks the model by the quality mode it is created
        // with, and we do not know at this point which one that will be, so forcing the same
        // preset on every mode is the only way to be sure the chosen one is covered.
        bool WritePresetsGuarded(NVSDK_NGX_Parameter* parameters, unsigned int preset) noexcept
        {
            __try {
                parameters->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA,             preset);
                parameters->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality,          preset);
                parameters->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced,         preset);
                parameters->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance,      preset);
                parameters->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance, preset);
                parameters->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraQuality,     preset);
                return true;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        bool WriteQualityGuarded(NVSDK_NGX_Parameter* parameters, int quality, int* previousOut) noexcept
        {
            __try {
                int previous = -1;
                parameters->Get(NVSDK_NGX_Parameter_PerfQualityValue, &previous);
                *previousOut = previous;

                parameters->Set(NVSDK_NGX_Parameter_PerfQualityValue, quality);
                return true;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                *previousOut = -1;
                return false;
            }
        }

        // The one thing a user selecting UltraPerformance has to be told, whether the mode came
        // from the INI or from the overlay combo: it does NOT run at 1/3 here, and why.
        // Written on every switch TO the mode rather than once per session - a knob whose value
        // is a workaround for a game bug is worth repeating at the moment it is used.
        void LogUltraPerformanceChoice(int quality)
        {
            if (quality != NVSDK_NGX_PerfQuality_Value_UltraPerformance)
                return;

            const float applied = ultraPerformancePercentage.load(std::memory_order_relaxed);

            try {
                if (applied > UltraPerformanceRealRatio) {
                    Log(std::format("UltraPerformance would drive {:g}% but this game abandons its DLSS pass below "
                                    "~50% - clamped to {:g}, see [Upscaler] UltraPerformanceScreenPercentage. "
                                    "MEASURED at {:g}%: no NVSDK_NGX_D3D12_EvaluateFeature at all, no further DLSS "
                                    "feature, and frame generation left with nothing to interpolate. Walk the value "
                                    "down (45? 40?) if you want to find the real threshold - the heartbeat says when "
                                    "you crossed it.",
                        UltraPerformanceRealRatio, applied, UltraPerformanceRealRatio));
                }
                else {
                    Log(std::format("UltraPerformance runs at the mode's real {:g}% because [Upscaler] "
                                    "UltraPerformanceScreenPercentage says so. MEASURED on this game: at {:g}% it "
                                    "stops calling DLSS entirely - expect no NGX evaluates, no new DLSS feature and "
                                    "no frame generation for as long as the mode is selected. Raise the value to 50 "
                                    "to get DLSS back.",
                        applied, UltraPerformanceRealRatio));
                }
            }
            catch (...) {
            }
        }

        bool ReadCreateSizeGuarded(NVSDK_NGX_Parameter* parameters,
                                   unsigned int* width, unsigned int* height,
                                   unsigned int* outWidth, unsigned int* outHeight) noexcept
        {
            __try {
                parameters->Get(NVSDK_NGX_Parameter_Width,     width);
                parameters->Get(NVSDK_NGX_Parameter_Height,    height);
                parameters->Get(NVSDK_NGX_Parameter_OutWidth,  outWidth);
                parameters->Get(NVSDK_NGX_Parameter_OutHeight, outHeight);
                return true;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }
    }

    //
    // -------------------------------------------------------------------- name mapping
    //

    int ParseQuality(std::string_view name)
    {
        std::string lower(name);
        std::transform(lower.begin(), lower.end(), lower.begin(),
            [](unsigned char c) { return static_cast<char>(::tolower(c)); });

        if (lower.empty() || lower == "off" || lower == "game" || lower == "default") return -1;
        if (lower == "dlaa")                                    return NVSDK_NGX_PerfQuality_Value_DLAA;
        if (lower == "quality")                                 return NVSDK_NGX_PerfQuality_Value_MaxQuality;
        if (lower == "balanced")                                return NVSDK_NGX_PerfQuality_Value_Balanced;
        if (lower == "performance")                             return NVSDK_NGX_PerfQuality_Value_MaxPerf;
        if (lower == "ultraperformance" || lower == "ultra performance")
                                                                return NVSDK_NGX_PerfQuality_Value_UltraPerformance;
        return -1;
    }

    int ParsePreset(std::string_view name)
    {
        std::string lower(name);
        std::transform(lower.begin(), lower.end(), lower.begin(),
            [](unsigned char c) { return static_cast<char>(::tolower(c)); });

        if (lower.empty() || lower == "default" || lower == "off") return 0;

        // A-D are gone from the 310.x header ("removed, use preset J or K") but the runtime
        // still accepts the numbers and silently falls back to its default, so they stay
        // parseable rather than being rejected here - an INI from an older release must not
        // fail to load. The overlay no longer offers them and the log names them once.
        if (lower == "a") return 1;
        if (lower == "b") return 2;
        if (lower == "c") return 3;
        if (lower == "d") return 4;

        // The two survivors of the CNN era, both marked "Deprecated" in the 310.x header.
        if (lower == "e") return NVSDK_NGX_DLSS_Hint_Render_Preset_E;
        if (lower == "f") return NVSDK_NGX_DLSS_Hint_Render_Preset_F;

        // The transformer family. G, H, I, N and O are "do not use, reverts to default
        // behavior" in the header and are therefore not offered at all - accepting a name
        // that provably does nothing would be a knob that lies.
        if (lower == "j") return NVSDK_NGX_DLSS_Hint_Render_Preset_J;
        if (lower == "k") return NVSDK_NGX_DLSS_Hint_Render_Preset_K;
        if (lower == "l") return NVSDK_NGX_DLSS_Hint_Render_Preset_L;
        if (lower == "m") return NVSDK_NGX_DLSS_Hint_Render_Preset_M;
        return 0;
    }

    const char* QualityName(int quality)
    {
        switch (quality) {
        case NVSDK_NGX_PerfQuality_Value_DLAA:             return "DLAA";
        case NVSDK_NGX_PerfQuality_Value_MaxQuality:       return "Quality";
        case NVSDK_NGX_PerfQuality_Value_Balanced:         return "Balanced";
        case NVSDK_NGX_PerfQuality_Value_MaxPerf:          return "Performance";
        case NVSDK_NGX_PerfQuality_Value_UltraPerformance: return "UltraPerformance";
        case NVSDK_NGX_PerfQuality_Value_UltraQuality:     return "UltraQuality";
        default:                                          return "the game's choice";
        }
    }

    float QualityScreenPercentage(int quality)
    {
        switch (quality) {
        case NVSDK_NGX_PerfQuality_Value_DLAA:             return 100.0f;
        // 1/1.5 = 66.666...; written out rather than rounded to 67 so the render resolution
        // matches the one a properly asking game would pick to the pixel.
        case NVSDK_NGX_PerfQuality_Value_MaxQuality:       return 66.666f;
        case NVSDK_NGX_PerfQuality_Value_Balanced:         return 58.0f;
        case NVSDK_NGX_PerfQuality_Value_MaxPerf:          return 50.0f;
        // NOT 33: this game abandons its DLSS pass below ~50% (Addendum 23.3), so the value is
        // the [Upscaler] UltraPerformanceScreenPercentage knob. Configure logs which one it is
        // and what it costs.
        case NVSDK_NGX_PerfQuality_Value_UltraPerformance:
            return ultraPerformancePercentage.load(std::memory_order_relaxed);
        // UltraQuality is unimplemented in every shipped DLSS runtime and has no published
        // ratio, so there is nothing honest to drive the resolution with. It is offered
        // neither by the INI nor by the overlay; 0 keeps r.ScreenPercentage untouched if it
        // ever turns up anyway.
        default:                                           return 0.0f;
        }
    }

    float UltraPerformanceRealPercentage()
    {
        return UltraPerformanceRealRatio;
    }

    const char* PresetName(int preset)
    {
        switch (preset) {
        case 1:  return "A";
        case 2:  return "B";
        case 3:  return "C";
        case 4:  return "D";
        case NVSDK_NGX_DLSS_Hint_Render_Preset_E: return "E";
        case NVSDK_NGX_DLSS_Hint_Render_Preset_F: return "F";
        case NVSDK_NGX_DLSS_Hint_Render_Preset_J: return "J";
        case NVSDK_NGX_DLSS_Hint_Render_Preset_K: return "K";
        case NVSDK_NGX_DLSS_Hint_Render_Preset_L: return "L";
        case NVSDK_NGX_DLSS_Hint_Render_Preset_M: return "M";
        default: return "Default";
        }
    }

    //
    // ------------------------------------------------------------------------- lifecycle
    //

    void Configure(const LogSink& log, const Settings& settings)
    {
        {
            std::lock_guard<std::mutex> lock(logMutex);
            logSink = log;
        }

        qualityOverride.store(settings.quality, std::memory_order_relaxed);
        presetOverride.store(settings.preset, std::memory_order_relaxed);
        upgradeWanted.store(settings.upgradeDll, std::memory_order_relaxed);

        ultraPerformancePercentage.store(SanitizeUltraPercentage(settings.ultraPerformancePercentage),
                                        std::memory_order_relaxed);

        // The payload folder sits next to the ASI, exactly like the Streamline runtime -
        // derived at runtime because the game can be installed anywhere.
        const std::wstring self = ModulePath(ThisModule);
        if (self.empty()) {
            Log("could not derive the ASI's own path; the DLL override is off for this session.");
        }
        else {
            const std::filesystem::path path =
                std::filesystem::path(self).remove_filename() / PayloadFolder / TargetFileName;
            replacementPath      = path.wstring();
            replacementPathLower = ToLower(replacementPath);

            std::error_code ec;
            replacementPresent = std::filesystem::exists(path, ec);
            if (replacementPresent)
                replacementVersion = FileVersion(replacementPath);
        }

        if (settings.upgradeDll) {
            if (replacementPresent) {
                Log(std::format("DLL override armed: every nvngx_dlss.dll load is answered with {} (version {}).",
                    WideToUtf8(replacementPath.c_str()), replacementVersion));
                Log("The game's own copy under Engine\\Plugins\\Marketplace\\DLSS is left on disk and untouched; "
                    "only the load is answered differently.");
            }
            else {
                Log(std::format("DLL override REQUESTED but {} does not exist - the game's own nvngx_dlss.dll is "
                                "loaded unchanged.", WideToUtf8(replacementPath.c_str())));
            }
        }

        const int quality = settings.quality;
        const int preset  = settings.preset;
        if (quality >= 0)
            Log(std::format("quality override: {} - the optimal-settings callback answers every mode with it and every "
                            "feature creation is given the same mode. Because this build never re-queries those optimal "
                            "settings and renders at a fixed percentage of its own, the game thread additionally drives "
                            "r.ScreenPercentage to {:g} so the ENGINE really renders at that resolution.",
                            QualityName(quality), QualityScreenPercentage(quality)));
        LogUltraPerformanceChoice(quality);
        if (preset != 0) {
            Log(std::format("render preset override: {} - written before every feature creation. A preset is only read "
                            "when the DLSS feature is BUILT; the game thread asks the DLSS plugin for such a rebuild "
                            "whenever the value changes (see the r.NGX.* survey further down).",
                            PresetName(preset)));
            LogRetiredPresetOnce(preset);
        }

        armed.store(true, std::memory_order_release);
    }

    bool Armed()
    {
        return armed.load(std::memory_order_acquire);
    }

    //
    // ----------------------------------------------------------------------- loader side
    //

    const wchar_t* RedirectLibraryLoad(const wchar_t* requested) noexcept
    {
        // Acquire, not relaxed: this is the load that makes Configure()'s plain writes
        // (replacementPath, replacementPresent) visible to the loader thread. x86 would
        // forgive a relaxed load; the C++ memory model would not.
        if (!armed.load(std::memory_order_acquire)) return nullptr;
        if (!upgradeWanted.load(std::memory_order_relaxed)) return nullptr;
        if (!replacementPresent || !requested || !*requested) return nullptr;

        try {
            if (LowerFileName(requested) != TargetFileName) return nullptr;

            // Our own copy asking for itself, or a second load of the path we already
            // handed out. Answering that with the same path would be a no-op with a log
            // line; leaving it alone is the same result without the noise.
            if (ToLower(std::wstring(requested)) == replacementPathLower) return nullptr;

            const uint64_t count = redirectCount.fetch_add(1, std::memory_order_relaxed);
            if (!redirectLogged.exchange(true)) {
                Log(std::format("REDIRECT nvngx_dlss.dll: \"{}\" -> \"{}\" (version {}).",
                    WideToUtf8(requested), WideToUtf8(replacementPath.c_str()), replacementVersion));
            }
            else if (count < 8) {
                Log(std::format("REDIRECT nvngx_dlss.dll (#{}): \"{}\".", count + 1, WideToUtf8(requested)));
            }

            return replacementPath.c_str();
        }
        catch (...) {
            return nullptr;   // an allocation failure must not cost the game its upscaler
        }
    }

    void OnLibraryLoaded(const wchar_t* requested, void* module) noexcept
    {
        if (!armed.load(std::memory_order_relaxed) || !module || !requested) return;

        try {
            if (LowerFileName(requested) != TargetFileName) return;
            RefreshResident();

            std::lock_guard<std::mutex> lock(residentMutex);
            Log(std::format("nvngx_dlss.dll is now resident: {} (version {}).",
                residentPath.empty() ? "<path unavailable>" : residentPath,
                residentVersion.empty() ? "unknown" : residentVersion));
        }
        catch (...) {
        }
    }

    //
    // -------------------------------------------------------------------------- NGX side
    //

    void OnParametersCreated(void* parameters, const char* source) noexcept
    {
        if (!armed.load(std::memory_order_relaxed) || !parameters) return;

        auto* ngx = static_cast<NVSDK_NGX_Parameter*>(parameters);

        try {
            // Presets first: seeding them here means an object that goes straight to
            // CreateFeature without passing through our own hook is still covered.
            if (const int preset = presetOverride.load(std::memory_order_relaxed); preset != 0)
                WritePresetsGuarded(ngx, static_cast<unsigned int>(preset));

            if (qualityOverride.load(std::memory_order_relaxed) < 0) return;

            void* current = nullptr;
            if (!ReadCallbackGuarded(ngx, &current) || !current) {
                // Expected for NVSDK_NGX_D3D12_AllocateParameters: the SDK header says the
                // callback only lives on objects from GetCapabilityParameters. Nothing is
                // wrong here, the object simply is not the one the engine asks with.
                return;
            }

            if (current == reinterpret_cast<void*>(&OptimalSettingsWrapper))
                return;   // already ours, e.g. the engine re-queried the same object

            void* expected = nullptr;
            if (!originalCallback.compare_exchange_strong(expected, current,
                    std::memory_order_release, std::memory_order_acquire)
                && expected != current
                && !callbackMismatchLogged.exchange(true)) {
                Log(std::format("WARNING: a second, different optimal-settings callback appeared "
                                "(0x{:016x} vs 0x{:016x}). The first one keeps being used.",
                    reinterpret_cast<uintptr_t>(expected), reinterpret_cast<uintptr_t>(current)));
            }

            if (!WriteCallbackGuarded(ngx, reinterpret_cast<void*>(&OptimalSettingsWrapper))) {
                Log("the optimal-settings callback could not be written back - the quality override is inactive.");
                return;
            }

            if (!callbackHooked.exchange(true)) {
                Log(std::format("optimal-settings callback wrapped on the object from {} "
                                "(original 0x{:016x}). The quality override is live.",
                    source ? source : "?", reinterpret_cast<uintptr_t>(current)));
            }
        }
        catch (...) {
        }
    }

    void OnCreateFeature(void* parameters) noexcept
    {
        if (!armed.load(std::memory_order_relaxed) || !parameters) return;

        auto* ngx = static_cast<NVSDK_NGX_Parameter*>(parameters);

        try {
            const uint64_t index = featuresCreated.fetch_add(1, std::memory_order_relaxed);

            const int preset  = presetOverride.load(std::memory_order_relaxed);
            const int quality = qualityOverride.load(std::memory_order_relaxed);

            if (preset != 0)
                WritePresetsGuarded(ngx, static_cast<unsigned int>(preset));

            int previousQuality = -1;
            if (quality >= 0)
                WriteQualityGuarded(ngx, quality, &previousQuality);

            // Read on every creation now, not only for the log: these are the sizes the
            // ENGINE chose, so they are the only proof that a quality change reached the
            // render resolution instead of staying an NGX hint. The overlay and the
            // r.ScreenPercentage verdict in camera.cpp both read them back out of the status.
            unsigned int width = 0, height = 0, outWidth = 0, outHeight = 0;
            ReadCreateSizeGuarded(ngx, &width, &height, &outWidth, &outHeight);

            const bool sizeChanged = width != createRenderWidth.load(std::memory_order_relaxed)
                || height != createRenderHeight.load(std::memory_order_relaxed)
                || outWidth != createDisplayWidth.load(std::memory_order_relaxed)
                || outHeight != createDisplayHeight.load(std::memory_order_relaxed);

            createRenderWidth.store(width, std::memory_order_relaxed);
            createRenderHeight.store(height, std::memory_order_relaxed);
            createDisplayWidth.store(outWidth, std::memory_order_relaxed);
            createDisplayHeight.store(outHeight, std::memory_order_relaxed);

            // The first few creations describe themselves; after that only a creation whose
            // resolution MOVED is worth a line - which is exactly the event a quality change
            // is supposed to cause, so it must not be swallowed by the index cap.
            if (index < 8 || sizeChanged) {
                Log(std::format("DLSS feature #{} created: render {}x{} -> display {}x{} ({:.1f}% of it), quality {}{}, "
                                "preset {}.",
                    index + 1, width, height, outWidth, outHeight,
                    outWidth > 0 ? 100.0 * static_cast<double>(width) / static_cast<double>(outWidth) : 0.0,
                    QualityName(quality >= 0 ? quality : previousQuality),
                    (quality >= 0 && previousQuality != quality)
                        ? std::format(" (game asked for {})", QualityName(previousQuality)) : std::string(),
                    PresetName(preset)));
            }
        }
        catch (...) {
        }
    }

    void OnEvaluateFeature(void* parameters) noexcept
    {
        if (!armed.load(std::memory_order_relaxed) || !parameters) return;

        const int preset = presetOverride.load(std::memory_order_relaxed);
        if (preset == 0) return;

        // No logging and no allocation: this is the per-frame path.
        WritePresetsGuarded(static_cast<NVSDK_NGX_Parameter*>(parameters), static_cast<unsigned int>(preset));
    }

    //
    // --------------------------------------------------------------------------- overlay
    //

    Status GetStatus()
    {
        Status status{};
        status.armed              = armed.load(std::memory_order_acquire);
        status.upgradeRequested   = upgradeWanted.load(std::memory_order_relaxed);
        status.replacementPresent = replacementPresent;
        status.replacementVersion = replacementVersion;
        status.redirected         = redirectCount.load(std::memory_order_relaxed) > 0;

        status.quality          = qualityOverride.load(std::memory_order_relaxed);
        status.preset           = presetOverride.load(std::memory_order_relaxed);
        status.callbackHooked   = callbackHooked.load(std::memory_order_relaxed);
        status.callbackCalls    = callbackCalls.load(std::memory_order_relaxed);
        status.featuresCreated  = featuresCreated.load(std::memory_order_relaxed);
        status.lastRenderWidth  = lastRenderWidth.load(std::memory_order_relaxed);
        status.lastRenderHeight = lastRenderHeight.load(std::memory_order_relaxed);
        status.lastDisplayWidth = lastDisplayWidth.load(std::memory_order_relaxed);
        status.lastDisplayHeight= lastDisplayHeight.load(std::memory_order_relaxed);

        status.createRenderWidth   = createRenderWidth.load(std::memory_order_relaxed);
        status.createRenderHeight  = createRenderHeight.load(std::memory_order_relaxed);
        status.createDisplayWidth  = createDisplayWidth.load(std::memory_order_relaxed);
        status.createDisplayHeight = createDisplayHeight.load(std::memory_order_relaxed);

        status.rebuildsRequested = rebuildsRequested.load(std::memory_order_relaxed);
        status.rebuildsPerformed = rebuildsPerformed.load(std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lock(engineMutex);
            status.engineProbed     = engineBridge.probed;
            status.rebuildAvailable = engineBridge.available;
            status.rebuildVariable  = engineBridge.variable;
            status.engineVariables  = engineBridge.found;

            status.screenPercentageProbed   = screenPercentage.probed;
            status.screenPercentageWritable = screenPercentage.writable;
            status.screenPercentageDriven   = screenPercentage.driven;
            status.screenPercentageWanted   = screenPercentage.wanted;
            status.screenPercentageValue    = screenPercentage.value;
        }

        // Cheap unless the module handle changed since the last frame.
        RefreshResident();
        {
            std::lock_guard<std::mutex> lock(residentMutex);
            status.loadedVersion = residentVersion;
            status.loadedPath    = residentPath;
        }
        return status;
    }

    void SetQuality(int quality) noexcept
    {
        if (quality < -1 || quality > NVSDK_NGX_PerfQuality_Value_DLAA) return;
        if (qualityOverride.exchange(quality, std::memory_order_relaxed) == quality) return;

        // Unconditionally: whether the rebuild request can be honoured is the game thread's
        // business, and asking costs one atomic store. When it cannot, the value still lands
        // the way it always did - at the engine's next own reconfiguration.
        RequestRebuild();

        try {
            // A quality mode is a render RESOLUTION, and this build takes its resolution from
            // its own screen percentage rather than from the NGX optimal settings (see the
            // measurement at the top of dlssupgrade.h). So the honest promise depends on
            // r.ScreenPercentage, which the game thread drives from this very value and which
            // reports back through PublishScreenPercentage.
            const float percentage = QualityScreenPercentage(quality);
            Log(std::format("quality override set to {}. The game thread will {} and ask the DLSS plugin for a rebuild; "
                            "the \"DLSS feature created\" line that follows shows the render resolution that came out "
                            "of it.",
                            QualityName(quality),
                            percentage > 0.0f
                                ? std::format("drive r.ScreenPercentage to {:g}", percentage)
                                : std::string("restore r.ScreenPercentage to the game's own value")));
        }
        catch (...) {
        }

        // After the line above, so the two read in the order they happen: the mode was
        // selected, and this is what the mode really means on this game.
        LogUltraPerformanceChoice(quality);
    }

    int GetQualityOverride() noexcept
    {
        return qualityOverride.load(std::memory_order_relaxed);
    }

    uint64_t FeaturesCreated() noexcept
    {
        // Deliberately not gated on `armed`: OnCreateFeature is the only writer and it already
        // is, so an unarmed run reads a counter that can only be 0 - which is the answer the
        // gate in camera.cpp wants anyway.
        return featuresCreated.load(std::memory_order_relaxed);
    }

    void SetPreset(int preset) noexcept
    {
        if (preset < 0 || preset > NVSDK_NGX_DLSS_Hint_Render_Preset_O) return;
        if (presetOverride.exchange(preset, std::memory_order_relaxed) == preset) return;

        RequestRebuild();

        try {
            // A preset needs nothing from the engine beyond the rebuild itself: the hints
            // are written onto the parameter object of that very creation, so this is the
            // one of the two knobs that is genuinely live once the bridge exists.
            Log(std::format("render preset set to {}. Presets are read when the DLSS feature is BUILT, so a rebuild was "
                            "requested; with the engine bridge available it applies within about a fifth of a second, "
                            "without one it waits for a resolution or quality change.",
                            PresetName(preset)));
            LogRetiredPresetOnce(preset);
        }
        catch (...) {
        }
    }

    //
    // --------------------------------------------------------------------- engine bridge
    //

    void PublishEngineBridge(const EngineBridge& bridge)
    {
        std::lock_guard<std::mutex> lock(engineMutex);
        engineBridge = bridge;
    }

    EngineBridge GetEngineBridge()
    {
        std::lock_guard<std::mutex> lock(engineMutex);
        return engineBridge;
    }

    void PublishScreenPercentage(const ScreenPercentage& state)
    {
        std::lock_guard<std::mutex> lock(engineMutex);
        screenPercentage = state;

        // The lock-free stamp, only for a value that really MOVED and really took. The game
        // thread republishes the same state once a second (the drift watch), and a stamp per
        // second would make the heartbeat's "the evaluates stopped at the switch" test
        // meaningless - every drought would look like it started at a switch.
        if (!state.writable || !state.driven || state.wanted == stampLastWanted)
            return;

        stampLastWanted = state.wanted;
        stampQuality.store(qualityOverride.load(std::memory_order_relaxed), std::memory_order_relaxed);
        stampPercentage.store(state.wanted, std::memory_order_relaxed);
        stampTick.store(GetTickCount64(), std::memory_order_relaxed);
        // Last, and the only one the reader compares: everything it might read is in place.
        stampSerial.fetch_add(1, std::memory_order_release);
    }

    ScreenPercentageStamp GetScreenPercentageStamp() noexcept
    {
        ScreenPercentageStamp stamp;
        stamp.serial     = stampSerial.load(std::memory_order_acquire);
        stamp.tick       = stampTick.load(std::memory_order_relaxed);
        stamp.quality    = stampQuality.load(std::memory_order_relaxed);
        stamp.percentage = stampPercentage.load(std::memory_order_relaxed);
        return stamp;
    }

    void RequestRebuild() noexcept
    {
        rebuildsRequested.fetch_add(1, std::memory_order_relaxed);
        rebuildRequested.store(true, std::memory_order_release);
    }

    bool ConsumeRebuildRequest() noexcept
    {
        return rebuildRequested.exchange(false, std::memory_order_acquire);
    }

    void NotifyRebuildPerformed() noexcept
    {
        rebuildsPerformed.fetch_add(1, std::memory_order_relaxed);
    }

    bool RequestFeatureRebuild(const char* reason, std::string& unavailable)
    {
        unavailable.clear();

        const char* why = reason ? reason : "no reason given";

        if (!armed.load(std::memory_order_acquire)) {
            unavailable = "the [Upscaler] package is not armed on this run, so the mod never surveyed the DLSS "
                          "plugin's r.NGX.* console variables and has no way to make the plugin re-create its "
                          "feature ([Upscaler] Enable)";
            return false;
        }

        EngineBridge bridge;
        {
            std::lock_guard<std::mutex> lock(engineMutex);
            bridge = engineBridge;
        }

        if (!bridge.probed) {
            unavailable = "the r.NGX.* survey has not run yet - it needs a UWorld, i.e. the game has to be past its "
                          "loading screens";
            return false;
        }

        if (!bridge.available) {
            try {
                unavailable = bridge.found.empty()
                    ? std::string("no r.NGX.* console variable is registered on this build, so nothing can force the "
                                  "DLSS plugin to re-create its feature")
                    : std::format("none of the r.NGX.* variables the survey found [{}] can be driven (either not one "
                                  "of the known rebuild candidates, or the write was refused)", bridge.found);
            }
            catch (...) {
                unavailable = "the engine bridge reports no usable r.NGX.* console variable";
            }
            return false;
        }

        RequestRebuild();

        try {
            Log(std::format("feature rebuild requested from outside the [Upscaler] knobs: {}. The game thread nudges {} "
                            "on its next tick, the DLSS plugin re-creates its feature, and our CreateFeature hook rides "
                            "that creation exactly as it does for a quality or preset change.",
                why, bridge.variable));
        }
        catch (...) {
        }
        return true;
    }

    void WriteBackToConfig()
    {
        if (!armed.load(std::memory_order_acquire))
            return;

        // QualityName(-1) answers "the game's choice" - readable in a log line, but not a
        // name ParseQuality knows. "Off" is the spelling the INI template and the overlay
        // combo use, so that is what goes back into the file.
        const int quality = qualityOverride.load(std::memory_order_relaxed);
        Config::UpscalerQuality = std::string(quality < 0 ? "Off" : QualityName(quality));
        Config::UpscalerPreset  = std::string(PresetName(presetOverride.load(std::memory_order_relaxed)));
    }

    void ApplyConfigSnapshot()
    {
        if (!armed.load(std::memory_order_acquire))
            return;

        const int wantedQuality = ParseQuality(Config::UpscalerQuality.Get());

        // UltraPerformanceScreenPercentage has no setter (it is not a mode, it is what ONE mode
        // means) and it is the knob whose whole purpose is being walked down between reloads, so
        // an F5 that moves it has to land. BEFORE SetQuality on purpose: a reload that changes
        // the mode AND the percentage must have SetQuality's LogUltraPerformanceChoice line read
        // the NEW value, and the game thread's screen-percentage driver picks the value up on its
        // next tick through QualityScreenPercentage (see camera.cpp, UpdateScreenPercentage).
        {
            const float ultra    = SanitizeUltraPercentage(Config::UpscalerUltraPerformance.Get());
            const float previous = ultraPerformancePercentage.exchange(ultra, std::memory_order_relaxed);

            // Only when the mode is NOT changing as well: a switch to UltraPerformance already
            // gets this line out of SetQuality below, and printing it twice would read as two
            // separate events.
            if (previous != ultra
                && wantedQuality == NVSDK_NGX_PerfQuality_Value_UltraPerformance
                && wantedQuality == qualityOverride.load(std::memory_order_relaxed)) {
                try {
                    Log(std::format("[Upscaler] UltraPerformanceScreenPercentage reloaded: {:g} -> {:g}. "
                                    "UltraPerformance is the selected mode, so the game thread drives "
                                    "r.ScreenPercentage to the new value on its next tick.", previous, ultra));
                }
                catch (...) {
                }
                LogUltraPerformanceChoice(wantedQuality);
            }
        }

        // Through the setters: they validate the range and log the change the way an
        // overlay edit does, including the reminder that a preset only shows after DLSS
        // rebuilds its feature.
        SetQuality(wantedQuality);
        SetPreset(ParsePreset(Config::UpscalerPreset.Get()));
    }
}
