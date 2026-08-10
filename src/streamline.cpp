#include "stdafx.h"
#include "globals.h"
#include "streamline.h"
// Only for the read-only observation of SL's own log lines (DlssG::OnStreamlineLogLine).
// dlssg.h deliberately names neither an SL nor a D3D type, so this costs no include.
#include "dlssg.h"

#include <winver.h>
#include <dxgi.h>

#include <chrono>
#include <cstdlib>
#include <mutex>
#include <unordered_map>
#include <vector>

// The official NVIDIA Streamline 2.12.0 headers (external/streamline/include, MIT).
// They match the shipped sl.interposer.dll 2.12.0.0 exactly, so every structure below
// is the real layout rather than something reconstructed from a disassembly.
//
// NOTE: sl_helpers.h (getResultAsStr etc.) is deliberately NOT included - it pulls in
// sl_nis.h and sl_dlss_d.h, which are not part of the header set in this repo. The
// small name tables further down are derived 1:1 from the enum declaration order in
// sl_result.h / sl_core_types.h, which are present.
#include "sl.h"

// version.lib is only needed here, and the manual build links a fixed library list, so the
// dependency is declared where it belongs instead of in the build command. dxgi.lib is
// deliberately NOT declared: CreateDXGIFactory1 is resolved from the already loaded
// dxgi.dll so the ASI gains no new static import.
#pragma comment(lib, "version.lib")

namespace Streamline
{
    namespace
    {
        // Same folder name the NativeDLSSG proxy uses, kept next to the ASI rather than in
        // the game's Binaries folder so nothing can be confused with a game file.
        constexpr const wchar_t* PayloadFolder = L"NativeDLSSG_Streamline";
        constexpr const wchar_t* Interposer    = L"sl.interposer.dll";

        // Our own project id. NOT the one of the Nexus mod (E34EDBED...) and not the
        // example from the SL header - this identifies our integration and nothing else.
        constexpr const char* ProjectId    = "7b3f1c48-0d2a-4a6e-9b51-2f8ec4d17a63";
        constexpr const char* EngineVersion = "5.4";

        struct PayloadFile
        {
            const wchar_t* name;
            const char*    role;
        };

        // The seven DLLs of the unmodified NVIDIA SL 2.12.0 payload.
        const PayloadFile PayloadFiles[] = {
            { L"sl.interposer.dll", "SL entry point (loaded directly)" },
            { L"sl.common.dll",     "SL plugin: shared runtime (loaded by slInit)" },
            { L"sl.dlss_g.dll",     "SL plugin: DLSS Frame Generation (loaded by slInit)" },
            { L"sl.reflex.dll",     "SL plugin: Reflex (loaded by slInit)" },
            { L"sl.pcl.dll",        "SL plugin: PC Latency (loaded by slInit)" },
            { L"nvngx_dlss.dll",    "NGX runtime: DLSS Super Resolution" },
            { L"nvngx_dlssg.dll",   "NGX runtime: DLSS Frame Generation" },
        };

        //
        // Resolved SL entry points. Everything goes through GetProcAddress with the real
        // typedefs from sl_core_api.h; the ASI never links against sl.lib, so a missing or
        // renamed export degrades into a log line instead of a failed process start.
        //
        struct SlApi
        {
            PFun_slInit*                   Init                   = nullptr;
            PFun_slShutdown*               Shutdown               = nullptr;
            PFun_slIsFeatureSupported*     IsFeatureSupported     = nullptr;
            PFun_slIsFeatureLoaded*        IsFeatureLoaded        = nullptr;
            PFun_slGetFeatureVersion*      GetFeatureVersion      = nullptr;
            PFun_slGetFeatureRequirements* GetFeatureRequirements = nullptr;
            PFun_slSetD3DDevice*           SetD3DDevice           = nullptr;
            PFun_slGetNewFrameToken*       GetNewFrameToken       = nullptr;
            PFun_slUpgradeInterface*       UpgradeInterface       = nullptr;
            PFun_slSetFeatureLoaded*       SetFeatureLoaded       = nullptr;
        };

        SlApi Sl{};

        struct ExportEntry
        {
            const char* name;
            void**      slot;
            const char* purpose;
        };

        const ExportEntry Exports[] = {
            { "slInit",                   reinterpret_cast<void**>(&Sl.Init),                   "SDK init - CALLED by this step" },
            { "slShutdown",               reinterpret_cast<void**>(&Sl.Shutdown),               "SDK teardown - resolved, deliberately NOT called (see the note at the end)" },
            { "slIsFeatureSupported",     reinterpret_cast<void**>(&Sl.IsFeatureSupported),     "per-feature support query - CALLED by this step" },
            { "slIsFeatureLoaded",        reinterpret_cast<void**>(&Sl.IsFeatureLoaded),        "per-feature plugin state - CALLED by this step" },
            { "slGetFeatureVersion",      reinterpret_cast<void**>(&Sl.GetFeatureVersion),      "plugin/NGX version of a feature - CALLED by this step" },
            { "slGetFeatureRequirements", reinterpret_cast<void**>(&Sl.GetFeatureRequirements), "OS/driver/API requirements of a feature - CALLED by this step" },
            { "slSetD3DDevice",           reinterpret_cast<void**>(&Sl.SetD3DDevice),           "hands the D3D12 device to SL (P3) - resolved only" },
            { "slGetNewFrameToken",       reinterpret_cast<void**>(&Sl.GetNewFrameToken),       "frame token for tagging and constants (P4) - resolved only" },
            { "slUpgradeInterface",       reinterpret_cast<void**>(&Sl.UpgradeInterface),       "turns a real DXGI object into an SL proxy in place (P6, FactoryMode = upgrade)" },
            { "slSetFeatureLoaded",       reinterpret_cast<void**>(&Sl.SetFeatureLoaded),       "marks a feature loaded before swapchain creation ([DLSSG] SlSetFeatureLoaded)" },
        };

        HMODULE interposerModule = nullptr;
        bool    probed = false;
        // Set only when slInit returned eOk. Everything that wants to push work into SL has
        // to check this, not just the module handle.
        std::atomic<bool> initialised{ false };
        // Set when an initialisation attempt ran and did not succeed. Without it every
        // wrapper call would retry the two-second load again and again.
        std::atomic<bool> initFailed{ false };
        // Guards the one and only initialisation. timed_mutex, not mutex: a second thread
        // must never be able to block the game indefinitely.
        std::timed_mutex  initMutex;
        std::atomic<unsigned long> initThread{ 0 };   // thread currently inside DoInitialise
        constexpr int InitWaitSeconds = 30;

        // The device slSetD3DDevice was called with, for the port steps after this one.
        std::atomic<void*> deviceForSl{ nullptr };

        // Default to a sink that swallows everything: every helper below calls this
        // unconditionally, and an empty std::function would throw.
        LogSink probeLog = [](std::string_view) {};

        // Everything sl::Preferences points at must outlive slInit, and SL keeps calling
        // the log callback long after Probe() returns. So all of it lives at namespace
        // scope, never on the stack.
        std::wstring pluginPathStorage;
        const wchar_t* pluginPathList[1]{};

        // How BuildPreferences composes flags and features (Addendum 20). Set through
        // SetInitTuning before the first EnsureInitialised; slInit runs once per process.
        InitTuning tuning{};

        // The features slInit is asked to load. kFeatureDLSS_G/Reflex/PCL are the port;
        // kFeatureDLSS is opt-in ([DLSSG] SlLoadDlssFeature) because the game's upscaler
        // runs through its own NGX, not through SL, and neither working reference loads
        // sl.dlss. Lives at namespace scope: sl::Preferences points into it and SL reads
        // it during slInit.
        std::vector<sl::Feature> featuresToLoadStorage;

        const std::vector<sl::Feature>& FeaturesToLoad()
        {
            if (featuresToLoadStorage.empty()) {
                featuresToLoadStorage = { sl::kFeatureDLSS_G, sl::kFeatureReflex, sl::kFeaturePCL };
                if (tuning.loadDlssFeature)
                    featuresToLoadStorage.push_back(sl::kFeatureDLSS);
            }
            return featuresToLoadStorage;
        }

        LogSink slLogSink;

        std::string WideToUtf8(const std::wstring& text)
        {
            if (text.empty()) return {};

            const int size = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, nullptr, 0, nullptr, nullptr);
            if (size <= 1) return {};

            std::string out(static_cast<size_t>(size) - 1, '\0');
            WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, out.data(), size, nullptr, nullptr);
            return out;
        }

        //
        // Name tables. Derived from the enum declaration order in the headers listed above,
        // because sl_helpers.h cannot be included (see the note at the top of this file).
        //

        // sl_result.h, sl::Result, in declaration order.
        const char* ResultName(sl::Result value)
        {
            static const char* const names[] = {
                "eOk", "eErrorIO", "eErrorDriverOutOfDate", "eErrorOSOutOfDate",
                "eErrorOSDisabledHWS", "eErrorDeviceNotCreated", "eErrorNoSupportedAdapterFound",
                "eErrorAdapterNotSupported", "eErrorNoPlugins", "eErrorVulkanAPI",
                "eErrorDXGIAPI", "eErrorD3DAPI", "eErrorNRDAPI", "eErrorNVAPI",
                "eErrorReflexAPI", "eErrorNGXFailed", "eErrorJSONParsing", "eErrorMissingProxy",
                "eErrorMissingResourceState", "eErrorInvalidIntegration",
                "eErrorMissingInputParameter", "eErrorNotInitialized", "eErrorComputeFailed",
                "eErrorInitNotCalled", "eErrorExceptionHandler", "eErrorInvalidParameter",
                "eErrorMissingConstants", "eErrorDuplicatedConstants", "eErrorMissingOrInvalidAPI",
                "eErrorCommonConstantsMissing", "eErrorUnsupportedInterface", "eErrorFeatureMissing",
                "eErrorFeatureNotSupported", "eErrorFeatureMissingHooks", "eErrorFeatureFailedToLoad",
                "eErrorFeatureWrongPriority", "eErrorFeatureMissingDependency",
                "eErrorFeatureManagerInvalidState", "eErrorInvalidState", "eWarnOutOfVRAM",
            };

            const auto index = static_cast<size_t>(value);
            return index < std::size(names) ? names[index] : "<unknown result code>";
        }

        // Plain-language reading of the codes that actually show up in a support query.
        const char* ResultMeaning(sl::Result value)
        {
            switch (value) {
            case sl::Result::eOk:                          return "SUPPORTED";
            case sl::Result::eErrorDriverOutOfDate:        return "NOT supported: the graphics driver is older than the feature requires";
            case sl::Result::eErrorOSOutOfDate:            return "NOT supported: the Windows version is older than the feature requires";
            case sl::Result::eErrorOSDisabledHWS:          return "NOT supported: Hardware-accelerated GPU scheduling is off in Windows";
            case sl::Result::eErrorNoSupportedAdapterFound:return "NOT supported: no adapter in this system can run the feature";
            case sl::Result::eErrorAdapterNotSupported:    return "NOT supported: THIS adapter cannot run the feature (wrong vendor or GPU generation)";
            case sl::Result::eErrorFeatureMissing:         return "NOT available: the plugin for this feature was not loaded (missing DLL or wrong path)";
            case sl::Result::eErrorFeatureNotSupported:    return "NOT supported: the feature exists but reports itself unsupported here";
            case sl::Result::eErrorFeatureFailedToLoad:    return "NOT available: the plugin exists but failed to load";
            case sl::Result::eErrorNoPlugins:              return "NOT available: SL found no plugins at all in pathsToPlugins";
            case sl::Result::eErrorInitNotCalled:          return "call sequence error: slInit was not (successfully) called";
            case sl::Result::eErrorDeviceNotCreated:       return "call sequence error: SL has no D3D/VK device yet (slSetD3DDevice not called)";
            case sl::Result::eErrorNGXFailed:              return "NOT available: the NGX runtime rejected the request";
            case sl::Result::eErrorNVAPI:                  return "NOT available: an NVAPI call failed";
            case sl::Result::eErrorInvalidParameter:       return "call error: SL rejected one of the parameters";
            case sl::Result::eErrorInvalidIntegration:     return "call error: SL considers this integration invalid";
            default:                                       return "see sl_result.h";
            }
        }

        const char* FeatureName(sl::Feature feature)
        {
            switch (feature) {
            case sl::kFeatureDLSS:    return "DLSS (Super Resolution)";
            case sl::kFeatureNIS:     return "NIS";
            case sl::kFeatureReflex:  return "Reflex";
            case sl::kFeaturePCL:     return "PCL (PC Latency)";
            case sl::kFeatureDeepDVC: return "DeepDVC";
            case sl::kFeatureLatewarp: return "Latewarp";
            case sl::kFeatureDLSS_G:  return "DLSS-G (Frame Generation)";
            case sl::kFeatureDLSS_RR: return "DLSS-RR (Ray Reconstruction)";
            default:                  return "<unknown feature>";
            }
        }

        // Only the buffer types that can realistically appear in FeatureRequirements for
        // the four features we load; anything else is printed numerically.
        const char* BufferTypeName(sl::BufferType type)
        {
            switch (type) {
            case sl::kBufferTypeDepth:              return "Depth";
            case sl::kBufferTypeMotionVectors:      return "MotionVectors";
            case sl::kBufferTypeHUDLessColor:       return "HUDLessColor";
            case sl::kBufferTypeScalingInputColor:  return "ScalingInputColor";
            case sl::kBufferTypeScalingOutputColor: return "ScalingOutputColor";
            case sl::kBufferTypeUIColorAndAlpha:    return "UIColorAndAlpha";
            case sl::kBufferTypeBackbuffer:         return "Backbuffer";
            case sl::kBufferTypeHiResDepth:         return "HiResDepth";
            case sl::kBufferTypeLinearDepth:        return "LinearDepth";
            case sl::kBufferTypeNoWarpMask:         return "NoWarpMask";
            case sl::kBufferTypeUIAlpha:            return "UIAlpha";
            default:                                return nullptr;
            }
        }

        std::string DescribeRequirementFlags(sl::FeatureRequirementFlags flags)
        {
            const auto bits = static_cast<uint32_t>(flags);
            std::string out;

            const auto add = [&out](const char* text) {
                if (!out.empty()) out += " | ";
                out += text;
            };

            if (bits & static_cast<uint32_t>(sl::FeatureRequirementFlags::eD3D11Supported))  add("D3D11Supported");
            if (bits & static_cast<uint32_t>(sl::FeatureRequirementFlags::eD3D12Supported))  add("D3D12Supported");
            if (bits & static_cast<uint32_t>(sl::FeatureRequirementFlags::eVulkanSupported)) add("VulkanSupported");
            if (bits & static_cast<uint32_t>(sl::FeatureRequirementFlags::eVSyncOffRequired)) add("VSyncOffRequired");
            if (bits & static_cast<uint32_t>(sl::FeatureRequirementFlags::eHardwareSchedulingRequired)) add("HardwareSchedulingRequired");

            if (out.empty()) out = "<none>";
            return out;
        }

        std::string DescribePreferenceFlags(sl::PreferenceFlags flags)
        {
            const auto bits = static_cast<uint64_t>(flags);
            std::string out;

            const auto add = [&out](const char* text) {
                if (!out.empty()) out += " | ";
                out += text;
            };

            if (bits & static_cast<uint64_t>(sl::PreferenceFlags::eDisableCLStateTracking))       add("eDisableCLStateTracking");
            if (bits & static_cast<uint64_t>(sl::PreferenceFlags::eDisableDebugText))             add("eDisableDebugText");
            if (bits & static_cast<uint64_t>(sl::PreferenceFlags::eUseManualHooking))             add("eUseManualHooking");
            if (bits & static_cast<uint64_t>(sl::PreferenceFlags::eAllowOTA))                     add("eAllowOTA");
            if (bits & static_cast<uint64_t>(sl::PreferenceFlags::eBypassOSVersionCheck))         add("eBypassOSVersionCheck");
            if (bits & static_cast<uint64_t>(sl::PreferenceFlags::eUseDXGIFactoryProxy))          add("eUseDXGIFactoryProxy");
            if (bits & static_cast<uint64_t>(sl::PreferenceFlags::eLoadDownloadedPlugins))        add("eLoadDownloadedPlugins");
            if (bits & static_cast<uint64_t>(sl::PreferenceFlags::eUseFrameBasedResourceTagging)) add("eUseFrameBasedResourceTagging");

            if (out.empty()) out = "<none>";
            return out;
        }

        //
        // ------------------------------------------------------------- SL log deduplication
        //
        // Streamline at eVerbose writes several lines PER FRAME, and some of them repeat
        // unchanged for the entire session - "missing common constants" is the one that
        // matters here, because switching DLSS-G on before the first tag has ever been
        // submitted produces exactly that, once per frame, until the user selects DLSS.
        // Written out one by one those lines bury everything else in the log.
        //
        // The rule, chosen so nothing can be lost:
        //   * the FIRST occurrence of a message is always written, verbatim;
        //   * every repetition is counted and suppressed;
        //   * at most once per RepeatSummaryMs a repeated message is written again, with the
        //     number of suppressed occurrences appended.
        //
        // Two messages count as the same when they are equal after every run of digits has
        // been collapsed to '#', so lines that differ only in a frame number, a pointer or a
        // timestamp fold into one. The table is capped; beyond the cap nothing is folded and
        // every line is written, because silently dropping is worse than a long log.
        //
        constexpr uint64_t RepeatSummaryMs = 5000;
        constexpr size_t   RepeatMaxKeys   = 1024;

        struct RepeatEntry
        {
            uint64_t suppressed   = 0;
            uint64_t lastEmitTick = 0;
        };

        std::mutex                                  repeatMutex;
        std::unordered_map<std::string, RepeatEntry> repeats;
        uint64_t                                     repeatTableFull = 0;

        // The swapchain-buffer lifecycle lines are the evidence the whole ordering question
        // turns on, and consecutive ones differ only in numbers - exactly what the folding
        // above collapses. They are therefore never folded: whoever reads the log has to see
        // every single create and every single release, in order, with its timestamp.
        bool NeverFold(std::string_view text)
        {
            return text.find("cloneFakeBuffers")      != std::string_view::npos
                || text.find("fake-swapchain-buffer") != std::string_view::npos
                || text.find("Created swap-chain")    != std::string_view::npos;
        }

        std::string CollapseDigits(std::string_view text)
        {
            std::string key;
            key.reserve(text.size());

            bool inDigits = false;
            for (const char c : text) {
                const bool digit = (c >= '0' && c <= '9');
                if (!digit)          key += c;
                else if (!inDigits)  key += '#';
                inDigits = digit;
            }
            return key;
        }

        //
        // Streamline's own log callback. SL calls this from its own threads and keeps
        // calling it after Probe() has returned, so it must not touch anything with a
        // shorter lifetime than the process.
        //
        void SlLogCallback(sl::LogType type, const char* message)
        {
            if (!message) return;

            // SL terminates its messages with a newline; a log file with one message per
            // line is worth the two lines it costs to strip it.
            std::string_view text(message);
            while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
                text.remove_suffix(1);
            if (text.empty()) return;

            // The observation comes FIRST and is never deduplicated: it counts swapchain
            // buffer events, and a folded-up line is an event it would not see.
            DlssG::OnStreamlineLogLine(text);

            if (!slLogSink) return;

            const char* level = "info ";
            if (type == sl::LogType::eWarn)  level = "WARN ";
            if (type == sl::LogType::eError) level = "ERROR";

            if (NeverFold(text)) {
                slLogSink(std::format("{} {}", level, text));
                return;
            }

            const uint64_t now = GetTickCount64();
            std::string    line;
            bool           tableJustFilled = false;

            {
                std::lock_guard<std::mutex> lock(repeatMutex);

                std::string key = CollapseDigits(text);

                const auto it = repeats.find(key);
                if (it == repeats.end()) {
                    if (repeats.size() < RepeatMaxKeys) {
                        repeats.emplace(std::move(key), RepeatEntry{ 0, now });
                    }
                    else {
                        // The cap is reached. Nothing is folded from here on, and that is
                        // said once so a suddenly growing log is not mistaken for a change
                        // in Streamline's behaviour.
                        tableJustFilled = (repeatTableFull == 0);
                        ++repeatTableFull;
                    }
                    line = std::format("{} {}", level, text);
                }
                else {
                    ++it->second.suppressed;
                    if (now - it->second.lastEmitTick < RepeatSummaryMs) return;

                    line = std::format("{} {}   [this message repeated {} more time(s) in the last {} ms; identical "
                                       "repetitions are folded up]",
                        level, text, it->second.suppressed, now - it->second.lastEmitTick);
                    it->second.suppressed   = 0;
                    it->second.lastEmitTick = now;
                }
            }

            if (tableJustFilled)
                slLogSink(std::format("info  [BoR] the SL message table has reached its cap of {} distinct messages - "
                                      "from here on nothing is folded up and every line is written.", RepeatMaxKeys));

            slLogSink(line);
        }

        // Reads the version resource as a data file, without executing any code from it.
        std::string FileVersion(const std::wstring& path)
        {
            DWORD ignored = 0;
            const DWORD size = GetFileVersionInfoSizeW(path.c_str(), &ignored);
            if (size == 0) return "no version resource";

            std::vector<uint8_t> buffer(size);
            if (!GetFileVersionInfoW(path.c_str(), 0, size, buffer.data()))
                return "version resource unreadable";

            VS_FIXEDFILEINFO* info = nullptr;
            UINT length = 0;
            if (!VerQueryValueW(buffer.data(), L"\\", reinterpret_cast<void**>(&info), &length)
                || info == nullptr || length < sizeof(VS_FIXEDFILEINFO))
                return "no fixed file info";

            return std::format("{}.{}.{}.{}",
                HIWORD(info->dwFileVersionMS), LOWORD(info->dwFileVersionMS),
                HIWORD(info->dwFileVersionLS), LOWORD(info->dwFileVersionLS));
        }

        std::wstring ModulePath(HMODULE module)
        {
            wchar_t buffer[MAX_PATH * 2]{};
            const DWORD length = GetModuleFileNameW(module, buffer, static_cast<DWORD>(std::size(buffer)));
            if (length == 0 || length >= std::size(buffer)) return {};
            return std::wstring(buffer, length);
        }

        // Directory of the payload, derived from the ASI's own path at runtime exactly like
        // the proxy does it - the game can be installed anywhere.
        std::filesystem::path PayloadDirectory()
        {
            const std::wstring self = ModulePath(ThisModule);
            if (self.empty()) return {};

            std::filesystem::path directory = std::filesystem::path(self).remove_filename();
            return directory / PayloadFolder;
        }

        void ReportSystemNgx(const LogSink& log)
        {
            // Cheap, read-only environment signal. It does not answer "is DLSS-G usable",
            // but its absence would already answer "no" without any SL call.
            wchar_t systemDir[MAX_PATH]{};
            const UINT length = GetSystemDirectoryW(systemDir, static_cast<UINT>(std::size(systemDir)));
            if (length != 0 && length < std::size(systemDir)) {
                const std::filesystem::path dir(systemDir);
                for (const wchar_t* name : { L"nvngx.dll", L"_nvngx.dll", L"nvapi64.dll" }) {
                    std::error_code ec;
                    const std::filesystem::path file = dir / name;
                    const bool exists = std::filesystem::exists(file, ec);
                    log(std::format("driver runtime: {:<12} {}{}", WideToUtf8(name),
                        exists ? "present" : "MISSING",
                        exists ? std::format(", version {}", FileVersion(file.wstring())) : std::string()));
                }
            }
            else {
                log("driver runtime: could not read the system directory, skipping the NGX presence check.");
            }

            for (const wchar_t* name : { L"nvngx_dlss.dll", L"nvngx_dlssg.dll", L"sl.interposer.dll", L"sl.common.dll", L"sl.dlss_g.dll", L"nvapi64.dll", L"amd_fidelityfx_dx12.dll" }) {
                if (const HMODULE loaded = GetModuleHandleW(name))
                    log(std::format("loaded in this process: {} at 0x{:016x} ({})",
                        WideToUtf8(name), reinterpret_cast<uintptr_t>(loaded),
                        WideToUtf8(ModulePath(loaded))));
            }
        }

        //
        // DXGI adapter enumeration. Read-only, and dxgi.dll is taken from the process
        // rather than loaded, so this adds no import and no new module.
        //

        struct AdapterEntry
        {
            LUID         luid{};
            std::wstring description;
            UINT         vendorId = 0;
            UINT         deviceId = 0;
            SIZE_T       dedicatedVideoMemory = 0;
            bool         software = false;
        };

        using PFN_CreateDXGIFactory1 = HRESULT (WINAPI*)(REFIID, void**);

        const char* VendorName(UINT vendorId)
        {
            switch (vendorId) {
            case 0x10DE: return "NVIDIA";
            case 0x1002: return "AMD";
            case 0x8086: return "Intel";
            case 0x1414: return "Microsoft";
            default:     return "unknown vendor";
            }
        }

        std::vector<AdapterEntry> EnumerateAdapters(const LogSink& log)
        {
            std::vector<AdapterEntry> adapters;

            const HMODULE dxgi = GetModuleHandleW(L"dxgi.dll");
            if (!dxgi) {
                log("adapters: dxgi.dll is not loaded in this process - skipping the adapter enumeration (it is deliberately not loaded by this probe).");
                return adapters;
            }

            const auto createFactory = reinterpret_cast<PFN_CreateDXGIFactory1>(GetProcAddress(dxgi, "CreateDXGIFactory1"));
            if (!createFactory) {
                log("adapters: CreateDXGIFactory1 is missing from dxgi.dll - skipping the adapter enumeration.");
                return adapters;
            }

            IDXGIFactory1* factory = nullptr;
            const HRESULT hr = createFactory(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory));
            if (FAILED(hr) || !factory) {
                log(std::format("adapters: CreateDXGIFactory1 failed with HRESULT 0x{:08x}.", static_cast<uint32_t>(hr)));
                return adapters;
            }

            for (UINT index = 0;; ++index) {
                IDXGIAdapter1* adapter = nullptr;
                if (factory->EnumAdapters1(index, &adapter) == DXGI_ERROR_NOT_FOUND) break;
                if (!adapter) break;

                DXGI_ADAPTER_DESC1 desc{};
                if (SUCCEEDED(adapter->GetDesc1(&desc))) {
                    AdapterEntry entry{};
                    entry.luid = desc.AdapterLuid;
                    entry.description = desc.Description;
                    entry.vendorId = desc.VendorId;
                    entry.deviceId = desc.DeviceId;
                    entry.dedicatedVideoMemory = desc.DedicatedVideoMemory;
                    entry.software = (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0;

                    log(std::format("adapter {}: {} [{} 0x{:04X}, device 0x{:04X}] VRAM {} MB, LUID {:08X}:{:08X}{}",
                        index, WideToUtf8(entry.description), VendorName(entry.vendorId), entry.vendorId,
                        entry.deviceId, entry.dedicatedVideoMemory / (1024 * 1024),
                        static_cast<uint32_t>(entry.luid.HighPart), entry.luid.LowPart,
                        entry.software ? "  (SOFTWARE adapter, skipped for the feature query)" : ""));

                    adapters.push_back(std::move(entry));
                }
                else {
                    log(std::format("adapter {}: GetDesc1 failed.", index));
                }

                adapter->Release();
            }

            factory->Release();
            log(std::format("adapters: {} enumerated.", adapters.size()));
            return adapters;
        }

        //
        // The feature query itself.
        //

        void QueryFeature(const LogSink& log, sl::Feature feature, sl::AdapterInfo& adapterInfo, std::string_view adapterLabel)
        {
            const std::string label = std::format("{} (id {})", FeatureName(feature), feature);

            if (Sl.IsFeatureSupported) {
                const sl::Result result = Sl.IsFeatureSupported(feature, adapterInfo);
                log(std::format("  slIsFeatureSupported({}) on {} = {} ({}) -> {}",
                    label, adapterLabel, static_cast<int>(result), ResultName(result), ResultMeaning(result)));
            }
            else {
                log(std::format("  slIsFeatureSupported({}) SKIPPED - export not resolved.", label));
            }

            if (Sl.IsFeatureLoaded) {
                bool loaded = false;
                const sl::Result result = Sl.IsFeatureLoaded(feature, loaded);
                log(std::format("  slIsFeatureLoaded({}) = {} ({}), loaded = {}",
                    label, static_cast<int>(result), ResultName(result), loaded ? "yes" : "no"));
            }

            if (Sl.GetFeatureVersion) {
                sl::FeatureVersion version{};
                const sl::Result result = Sl.GetFeatureVersion(feature, version);
                log(std::format("  slGetFeatureVersion({}) = {} ({}), SL plugin {}, NGX {}",
                    label, static_cast<int>(result), ResultName(result),
                    version.versionSL.toStr(), version.versionNGX.toStr()));
            }
        }

        void QueryRequirements(const LogSink& log, sl::Feature feature)
        {
            if (!Sl.GetFeatureRequirements) {
                log("slGetFeatureRequirements is not exported by this interposer - the requirement details are unavailable.");
                return;
            }

            sl::FeatureRequirements requirements{};
            const sl::Result result = Sl.GetFeatureRequirements(feature, requirements);

            log(std::format("slGetFeatureRequirements({} , id {}) = {} ({})",
                FeatureName(feature), feature, static_cast<int>(result), ResultName(result)));
            if (result != sl::Result::eOk) {
                log(std::format("  no requirement data: {}", ResultMeaning(result)));
                return;
            }

            log(std::format("  flags               = 0x{:08x} [{}]",
                static_cast<uint32_t>(requirements.flags), DescribeRequirementFlags(requirements.flags)));
            log(std::format("  D3D12 supported     = {}",
                (static_cast<uint32_t>(requirements.flags) & static_cast<uint32_t>(sl::FeatureRequirementFlags::eD3D12Supported)) ? "YES" : "no"));
            log(std::format("  OS version          detected {}  required {}  -> {}",
                requirements.osVersionDetected.toStr(), requirements.osVersionRequired.toStr(),
                requirements.osVersionDetected >= requirements.osVersionRequired ? "OK" : "TOO OLD"));
            log(std::format("  driver version      detected {}  required {}  -> {}",
                requirements.driverVersionDetected.toStr(), requirements.driverVersionRequired.toStr(),
                requirements.driverVersionDetected >= requirements.driverVersionRequired ? "OK" : "TOO OLD"));
            log(std::format("  max CPU threads     = {}", requirements.maxNumCPUThreads));
            log(std::format("  max viewports       = {}", requirements.maxNumViewports));
            log(std::format("  required buffer tags = {}", requirements.numRequiredTags));

            for (uint32_t i = 0; i < requirements.numRequiredTags && requirements.requiredTags; ++i) {
                const sl::BufferType tag = requirements.requiredTags[i];
                const char* name = BufferTypeName(tag);
                log(std::format("    tag[{}] = {} ({})", i, tag, name ? name : "see sl_core_types.h"));
            }
        }

        // [DLSSG] SlLogLevel. Case-insensitive; an unrecognised value keeps verbose and says
        // so, because a silently lowered log level takes the swapchain-buffer verdict, the
        // DLSS-G capability answers and sl.dlss_g's own Reflex complaints with it - the three
        // things every finding of this port so far was read out of.
        sl::LogLevel ParseLogLevel(const LogSink& log, const std::string& value, const char*& name)
        {
            std::string lower = value;
            std::transform(lower.begin(), lower.end(), lower.begin(),
                           [](unsigned char c) { return static_cast<char>(::tolower(c)); });

            if (lower == "off")  { name = "eOff";     return sl::LogLevel::eOff; }
            if (lower == "info") { name = "eDefault"; return sl::LogLevel::eDefault; }

            if (lower != "verbose")
                log(std::format("[DLSSG] SlLogLevel = \"{}\" is not one of \"off\" / \"info\" / \"verbose\" - "
                                "falling back to \"verbose\".", value));

            name = "eVerbose";
            return sl::LogLevel::eVerbose;
        }

        // [DLSSG] SlApplicationId. strtoull with base 0, so "0x0F71CA1E" and "259115550" are
        // the same value. 0 = keep the engine identity. A non-numeric value parses to 0 and is
        // reported rather than guessed at; nothing here can fail in a way that stops slInit.
        //
        // 64-bit on purpose, even though the field is 32: unsigned long is 32 bits on MSVC, so
        // strtoul saturates at 0xFFFFFFFF and the range check below could never fire - a typo
        // with one digit too many would have gone out as 4294967295. strtoull saturates a full
        // 32 bits higher, which makes the check the real guard it was meant to be. A leading '-'
        // is rejected before the parse: strtoull is specified to WRAP a negative literal, so
        // "-1" would arrive as a value that looks perfectly plausible in the log.
        uint32_t ParseApplicationId(const LogSink& log, const std::string& value)
        {
            if (value.empty()) return 0;

            const size_t firstChar = value.find_first_not_of(" \t");
            if (firstChar != std::string::npos && value[firstChar] == '-') {
                log(std::format("[DLSSG] SlApplicationId = \"{}\" is negative - an application id is unsigned, so "
                                "this is treated as 0, i.e. the engine identity is kept.", value));
                return 0;
            }

            const unsigned long long parsed = std::strtoull(value.c_str(), nullptr, 0);
            if (parsed == 0 && value != "0" && value != "0x0" && value != "0X0") {
                log(std::format("[DLSSG] SlApplicationId = \"{}\" does not parse as a number (decimal or 0x-hex) - "
                                "treated as 0, i.e. the engine identity is kept.", value));
                return 0;
            }
            if (parsed > 0xFFFFFFFFull) {
                log(std::format("[DLSSG] SlApplicationId = \"{}\" does not fit in the 32-bit field - treated as 0.",
                    value));
                return 0;
            }
            return static_cast<uint32_t>(parsed);
        }

        // Fills sl::Preferences exactly as sl_core_types.h declares it and logs every
        // single field, so the log alone is enough to judge whether the call was right.
        sl::Preferences BuildPreferences(const LogSink& log, const std::filesystem::path& payloadDirectory)
        {
            pluginPathStorage = payloadDirectory.wstring();
            pluginPathList[0] = pluginPathStorage.c_str();

            const char*        logLevelName = "eVerbose";
            const sl::LogLevel logLevel     = ParseLogLevel(log, tuning.logLevel, logLevelName);

            sl::Preferences preferences{};
            preferences.showConsole        = false;
            preferences.logLevel           = logLevel;
            preferences.pathsToPlugins     = pluginPathList;
            preferences.numPathsToPlugins  = 1;
            preferences.pathToLogsAndData  = nullptr;   // no file logging by SL itself
            preferences.allocateCallback   = nullptr;
            preferences.releaseCallback    = nullptr;
            preferences.logMessageCallback = SlLogCallback;

            // Two flags on top of the header default (eDisableCLStateTracking | eAllowOTA |
            // eLoadDownloadedPlugins):
            //
            //   eUseDXGIFactoryProxy          - without it SL does not hand back a new object
            //     from CreateDXGIFactory*, it patches the v-table entries of the ORIGINAL dxgi
            //     object in place. sl_core_types.h names injected overlays - i.e. exactly this
            //     mod - as the case the flag exists for, and a real proxy object is both the
            //     more robust and the far more verifiable of the two.
            //   eUseFrameBasedResourceTagging - slSetTagForFrame (the next port step) requires
            //     it, and it can only be set at slInit time. Setting it now saves a restart.
            preferences.flags = preferences.flags
                              | sl::PreferenceFlags::eUseDXGIFactoryProxy
                              | sl::PreferenceFlags::eUseFrameBasedResourceTagging;

            // Addendum 20. With the header-default OTA flags this process loaded the OTA 2.11
            // plugin set first, and that OLDER sl.common answered the NGX capability queries
            // for DLSS-G ("Multi-frame not supported ... NGX feature supports 1") before the
            // local 2.12 build replaced it - the 2.12 build never repeats those queries. The
            // working reference strips both flags ("eLoadDownloadedPlugins flag not passed to
            // preferences, OTA'd plugins will not be loaded!") and the same driver + snippet
            // answer "supports 5".
            if (tuning.stripOtaFlags) {
                preferences.flags = static_cast<sl::PreferenceFlags>(
                    static_cast<uint64_t>(preferences.flags)
                    & ~(static_cast<uint64_t>(sl::PreferenceFlags::eAllowOTA)
                      | static_cast<uint64_t>(sl::PreferenceFlags::eLoadDownloadedPlugins)));
            }
            // Both working references declare eUseManualHooking, and it matches what this
            // port actually does: the game gets the REAL factory and we upgrade it with
            // slUpgradeInterface ([DLSSG] FactoryMode = upgrade).
            if (tuning.manualHookingFlag)
                preferences.flags = preferences.flags | sl::PreferenceFlags::eUseManualHooking;

            preferences.featuresToLoad     = FeaturesToLoad().data();
            preferences.numFeaturesToLoad  = static_cast<uint32_t>(FeaturesToLoad().size());

            //
            // WHO WE SAY WE ARE - and why it is one or the other, never both.
            //
            // sl_core_types.h documents the two fields as alternatives: applicationId is
            // "Optional - Id provided by NVIDIA, if not specified then engine type and version
            // are required", and engine is "Optional - Type of the rendering engine used, if
            // not specified then applicationId is required". Nothing in the header forbids
            // sending both, but the point of [DLSSG] SlApplicationId is to replicate
            // OptiScaler's Streamline proxy EXACTLY - it passes 0x0F71CA1E
            // (OptiScaler/proxies/Streamline_Proxy.h:301) and no engine identity at all - so an
            // id set here replaces the identity instead of joining it. On the same GPU that
            // proxy was answered with MultiFrameCountMax = 5 and a six-buffer FG chain, while
            // our engine identity gets 1 and two buffers (Addendum 21); which of the two
            // identities the driver profile keys on is precisely what this switch tests.
            //
            const uint32_t applicationId = ParseApplicationId(log, tuning.applicationId);
            if (applicationId != 0) {
                preferences.applicationId = applicationId;
                // engine stays eCustom (the header default) and engineVersion/projectId stay
                // nullptr - see above.
            }
            else {
                preferences.applicationId = 0;
                preferences.engine        = sl::EngineType::eUnreal;
                preferences.engineVersion = EngineVersion;
                preferences.projectId     = ProjectId;
            }
            preferences.renderAPI          = sl::RenderAPI::eD3D12;

            log("sl::Preferences (official 2.12.0 layout, every field explicit):");
            log(std::format("  structType/structVersion = {{1CA10965-BF8E-432B-8DA1-6716D879FB14}} / {}", preferences.structVersion));
            log(std::format("  showConsole        = false"));
            log(std::format("  logLevel           = {} ({}) - [DLSSG] SlLogLevel = \"{}\"{}",
                logLevelName, static_cast<uint32_t>(preferences.logLevel), tuning.logLevel,
                preferences.logLevel == sl::LogLevel::eVerbose
                    ? ""
                    : ". Below eVerbose Streamline stops writing the cloneFakeBuffers / fake-swapchain-buffer lines,"
                      " so the \"FG swapchain buffers:\" verdict will report NO VERDICT"));
            log(std::format("  pathsToPlugins[0]  = {}", WideToUtf8(pluginPathStorage)));
            log(std::format("  numPathsToPlugins  = {}", preferences.numPathsToPlugins));
            log("  pathToLogsAndData  = nullptr (SL writes no log file of its own; everything arrives through the callback)");
            log("  logMessageCallback = set -> every SL message is written with the [BoR][SL-log] tag");
            log(std::format("  flags              = 0x{:016x} [{}]",
                static_cast<uint64_t>(preferences.flags), DescribePreferenceFlags(preferences.flags)));
            log("    header default was eDisableCLStateTracking | eAllowOTA | eLoadDownloadedPlugins;");
            log("    ADDED eUseDXGIFactoryProxy      -> SL returns a real proxy factory instead of patching the");
            log("                                       v-table of the original dxgi object (the documented mode for");
            log("                                       overlays that operate via injection, which is what we are).");
            log("    ADDED eUseFrameBasedResourceTagging -> required by slSetTagForFrame in the next port step and");
            log("                                       settable only here, at slInit time.");
            log(tuning.stripOtaFlags
                ? "    REMOVED eAllowOTA | eLoadDownloadedPlugins ([DLSSG] SlNoOta = true) -> only the local 2.12"
                  " plugins load; the OTA 2.11 set answered the DLSS-G capability queries before (Addendum 20)."
                : "    eAllowOTA | eLoadDownloadedPlugins left ON ([DLSSG] SlNoOta = false) - the OTA 2.11 plugin set"
                  " will load first and answer the NGX capability queries (the pre-Addendum-20 behaviour).");
            log(tuning.manualHookingFlag
                ? "    ADDED eUseManualHooking ([DLSSG] SlManualHookingFlag = true) -> declares the integration style"
                  " this port actually uses (real factory + slUpgradeInterface); both working references set it."
                : "    eUseManualHooking NOT set ([DLSSG] SlManualHookingFlag = false).");
            log(std::format("  numFeaturesToLoad  = {}{}", preferences.numFeaturesToLoad,
                tuning.loadDlssFeature ? "" : " (kFeatureDLSS not requested: the game's upscaler runs through its own"
                                              " NGX, not through SL - [DLSSG] SlLoadDlssFeature)"));
            for (const sl::Feature feature : FeaturesToLoad())
                log(std::format("    feature {:<5} {}", feature, FeatureName(feature)));
            if (applicationId != 0) {
                log(std::format("  applicationId      = {} (0x{:08X}) - [DLSSG] SlApplicationId. This REPLACES the "
                                "engine identity: sl_core_types.h calls the two alternatives (\"if not specified then "
                                "engine type and version are required\" / \"...then applicationId is required\"), and "
                                "OptiScaler's Streamline proxy sends an id and nothing else.",
                    preferences.applicationId, preferences.applicationId));
                log(std::format("  engine             = eCustom ({}), engineVersion = nullptr, projectId = nullptr "
                                "(deliberately unset - the id above identifies us)",
                    static_cast<uint32_t>(preferences.engine)));
            }
            else {
                log(std::format("  applicationId      = {} (none; engine + projectId identify this integration - set "
                                "[DLSSG] SlApplicationId to send an id instead)", preferences.applicationId));
                log(std::format("  engine             = eUnreal ({}), engineVersion = \"{}\"",
                    static_cast<uint32_t>(preferences.engine), EngineVersion));
                log(std::format("  projectId          = {} (our own id, NOT the one of the Nexus proxy)", ProjectId));
            }
            log(std::format("  renderAPI          = eD3D12 ({})", static_cast<uint32_t>(preferences.renderAPI)));

            return preferences;
        }

        // Everything that needs an initialised SDK.
        void RunFeatureQuery(const LogSink& log)
        {
            const std::vector<AdapterEntry> adapters = EnumerateAdapters(log);

            // First without an adapter. Per sl_core_api.h this returns the general
            // compatibility with OS and driver, which separates "this machine is too old"
            // from "this particular GPU cannot do it".
            log("---- feature query WITHOUT an adapter (OS/driver compatibility only) ----");
            {
                sl::AdapterInfo adapterInfo{};
                adapterInfo.deviceLUID = nullptr;
                adapterInfo.deviceLUIDSizeInBytes = 0;
                adapterInfo.vkPhysicalDevice = nullptr;

                for (const sl::Feature feature : FeaturesToLoad())
                    QueryFeature(log, feature, adapterInfo, "no adapter");
            }

            for (size_t i = 0; i < adapters.size(); ++i) {
                const AdapterEntry& entry = adapters[i];
                if (entry.software) continue;

                const std::string label = std::format("adapter {} ({})", i, WideToUtf8(entry.description));
                log(std::format("---- feature query on {} ----", label));

                // sl::AdapterInfo::deviceLUID is a non-const uint8_t*, so the LUID needs a
                // mutable copy that outlives the call.
                LUID luid = entry.luid;
                sl::AdapterInfo adapterInfo{};
                adapterInfo.deviceLUID = reinterpret_cast<uint8_t*>(&luid);
                adapterInfo.deviceLUIDSizeInBytes = static_cast<uint32_t>(sizeof(luid));
                adapterInfo.vkPhysicalDevice = nullptr;

                for (const sl::Feature feature : FeaturesToLoad())
                    QueryFeature(log, feature, adapterInfo, label);
            }

            log("---- feature requirements ----");
            for (const sl::Feature feature : FeaturesToLoad())
                QueryRequirements(log, feature);
        }

        //
        // ------------------------------------------------------------ the initialisation
        //
        // Everything that has to happen exactly once: load the interposer, resolve the
        // exports, call slInit. Deliberately free of any diagnostic query, so it can also
        // run on a game thread inside a graphics wrapper without doing more than necessary.
        // Runs under initMutex; never call it directly.
        //
        bool DoInitialise()
        {
            const LogSink& log = probeLog;

            const std::filesystem::path directory = PayloadDirectory();
            if (directory.empty()) {
                log("aborted: GetModuleFileNameW(ThisModule) failed, the payload directory cannot be derived.");
                return false;
            }

            log(std::format("payload directory: {}", directory.string()));

            std::error_code ec;
            if (!std::filesystem::is_directory(directory, ec)) {
                log("aborted: the payload directory does not exist. Copy the seven SL 2.12.0 DLLs there and re-run.");
                return false;
            }

            // Inventory first, and deliberately without loading anything: if a file is missing
            // or is the wrong version, that has to be visible in the log even when the load
            // below succeeds by falling back to a copy somewhere else on the search path.
            size_t present = 0;
            for (const PayloadFile& file : PayloadFiles) {
                const std::filesystem::path path = directory / file.name;
                std::error_code sizeEc;
                const uintmax_t bytes = std::filesystem::file_size(path, sizeEc);

                if (sizeEc) {
                    log(std::format("payload: {:<20} MISSING   - {}", WideToUtf8(file.name), file.role));
                    continue;
                }

                ++present;
                log(std::format("payload: {:<20} {:>10} bytes, version {:<16} - {}",
                    WideToUtf8(file.name), bytes, FileVersion(path.wstring()), file.role));
            }
            log(std::format("payload: {} of {} expected files present.", present, std::size(PayloadFiles)));

            if (const HMODULE existing = GetModuleHandleW(Interposer))
                log(std::format("NOTE: an sl.interposer.dll is ALREADY loaded at 0x{:016x} ({}). LoadLibrary matches by module name, so the load below will return that one.",
                    reinterpret_cast<uintptr_t>(existing), WideToUtf8(ModulePath(existing))));

            const std::filesystem::path interposerPath = directory / Interposer;
            const std::wstring interposerWide = interposerPath.wstring();

            // LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR lets the interposer find its plugins next to
            // itself; DEFAULT_DIRS keeps the system DLLs resolvable. Nothing is added to the
            // process-wide search path.
            interposerModule = LoadLibraryExW(interposerWide.c_str(), nullptr,
                LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);

            if (!interposerModule) {
                log(std::format("LoadLibraryExW({}) FAILED, GetLastError = {}.", interposerPath.string(), GetLastError()));
                log("Without the interposer nothing else here can run; the remaining steps are skipped.");
                return false;
            }

            const std::wstring loadedPath = ModulePath(interposerModule);
            log(std::format("sl.interposer.dll loaded at 0x{:016x}, version {}",
                reinterpret_cast<uintptr_t>(interposerModule), FileVersion(interposerWide)));
            log(std::format("  requested: {}", interposerPath.string()));
            log(std::format("  actually loaded: {}{}", WideToUtf8(loadedPath),
                _wcsicmp(loadedPath.c_str(), interposerWide.c_str()) == 0
                    ? "  (identical - this is our copy)"
                    : "  !! DIFFERENT from the requested path, another copy was already loaded"));

            size_t resolved = 0;
            for (const ExportEntry& entry : Exports) {
                const FARPROC address = GetProcAddress(interposerModule, entry.name);
                *entry.slot = reinterpret_cast<void*>(address);

                if (address) {
                    ++resolved;
                    log(std::format("export {:<26} OK      at 0x{:016x} (interposer+0x{:x}) - {}",
                        entry.name, reinterpret_cast<uintptr_t>(address),
                        reinterpret_cast<uintptr_t>(address) - reinterpret_cast<uintptr_t>(interposerModule),
                        entry.purpose));
                }
                else {
                    log(std::format("export {:<26} MISSING (GetLastError = {}) - {}", entry.name, GetLastError(), entry.purpose));
                }
            }
            log(std::format("exports: {} of {} resolved.", resolved, std::size(Exports)));

            if (!Sl.Init) {
                log("aborted: slInit could not be resolved. Without it no feature query is possible.");
                ReportSystemNgx(log);
                return false;
            }

            const sl::Preferences preferences = BuildPreferences(log, directory);

            log(std::format("calling slInit(preferences, sdkVersion = 0x{:x} = SL {}.{}.{} + magic 0x{:x}) ...",
                sl::kSDKVersion, SL_VERSION_MAJOR, SL_VERSION_MINOR, SL_VERSION_PATCH, sl::kSDKVersionMagic));

            const sl::Result initResult = Sl.Init(preferences, sl::kSDKVersion);

            log(std::format("slInit returned {} ({}) - {}",
                static_cast<int>(initResult), ResultName(initResult), ResultMeaning(initResult)));

            if (initResult != sl::Result::eOk) {
                log("slInit did NOT succeed, so slIsFeatureSupported / slIsFeatureLoaded / slGetFeatureVersion /");
                log("slGetFeatureRequirements are skipped - they would all return eErrorInitNotCalled and tell us nothing.");
                log("Read the [BoR][SL-log] lines above this one: they contain SL's own reason for the failure.");
                ReportSystemNgx(log);
                return false;
            }

            initialised.store(true, std::memory_order_release);
            log("slInit succeeded. The four requested plugins should now be loaded.");
            return true;
        }
    }

    void SetLogSinks(const LogSink& log, const LogSink& slLog)
    {
        // The SL callback sink has to be live before slInit, because slInit is exactly the
        // call that produces the interesting messages (plugin discovery, signature checks,
        // NGX probing). It is stored, not referenced: SL keeps calling it afterwards, from
        // its own threads, long after any of our functions returned.
        if (log)   probeLog   = log;
        if (slLog) slLogSink = slLog;
    }

    void SetInitTuning(const InitTuning& newTuning)
    {
        // slInit runs once per process; a tuning that arrives after it can never take
        // effect and silently accepting it would misrepresent the log lines slInit wrote.
        if (initialised.load(std::memory_order_acquire) || !featuresToLoadStorage.empty()) {
            probeLog("SetInitTuning arrived AFTER the Streamline initialisation - ignored. The flags and "
                     "feature list slInit was given are the ones logged at slInit time.");
            return;
        }
        tuning = newTuning;
    }

    bool InitialisingOnThisThread()
    {
        return initThread.load(std::memory_order_acquire) == GetCurrentThreadId();
    }

    bool EnsureInitialised(bool* busy)
    {
        if (busy) *busy = false;

        if (initialised.load(std::memory_order_acquire)) return true;
        if (initFailed.load(std::memory_order_acquire))  return false;

        const unsigned long self = GetCurrentThreadId();
        if (initThread.load(std::memory_order_acquire) == self) {
            // slInit came back through one of our wrappers - sl.common.dll imports
            // dxgi.dll!CreateDXGIFactory and in dxgi.dll proxy mode that is us. It must not
            // deadlock and it must not recurse, so it degrades on the spot. This is BUSY, not
            // a failure: the SDK is mid-initialisation and will very likely succeed.
            probeLog("!! EnsureInitialised was re-entered on the thread that is already initialising - returning "
                     "\"busy\" instead of deadlocking. The caller has to serve this one call without Streamline.");
            if (busy) *busy = true;
            return false;
        }

        if (!initMutex.try_lock_for(std::chrono::seconds(InitWaitSeconds))) {
            probeLog(std::format("!! EnsureInitialised gave up after {} s waiting for another thread's initialisation. "
                                 "This call degrades to the real system function.", InitWaitSeconds));
            if (busy) *busy = true;
            return false;
        }

        // Plain scope guard - the body below must not leave the mutex locked, whatever it does.
        struct Release
        {
            ~Release() { initThread.store(0, std::memory_order_release); initMutex.unlock(); }
        } release;

        initThread.store(self, std::memory_order_release);

        // Re-check under the lock: the thread we waited for may have done the work already.
        if (initialised.load(std::memory_order_acquire)) return true;
        if (initFailed.load(std::memory_order_acquire))  return false;

        bool ok = false;
        try {
            ok = DoInitialise();
        }
        catch (...) {
            probeLog("!! the Streamline initialisation raised a C++ exception - treating it as failed.");
            ok = false;
        }

        if (!ok) initFailed.store(true, std::memory_order_release);
        return ok;
    }

    void Probe(const LogSink& log, const LogSink& slLog)
    {
        if (probed) return;
        probed = true;

        SetLogSinks(log, slLog);

        log("P2c: initialise Streamline for real and ask it honestly which features this system supports.");
        log("This step loads sl.interposer.dll, calls slInit and queries feature support. It does NOT enable frame");
        log("generation by itself and it evaluates no feature - it initialises, asks and reports.");

        if (!EnsureInitialised()) {
            log("Streamline is NOT initialised, so the feature queries are skipped - they would all return");
            log("eErrorInitNotCalled and tell us nothing. The reason is in the lines above.");
            ReportSystemNgx(log);
            return;
        }

        log("(if the initialisation lines above are missing, a graphics wrapper had already done the work on a game");
        log(" thread - the narration for it is then further up in this log.)");

        RunFeatureQuery(log);

        ReportSystemNgx(log);

        // slShutdown is deliberately NOT called. Two reasons: the whole point of the port
        // is to keep DLSS-G alive later, and a shutdown here would unload the plugins that
        // the very next step needs.
        log("slShutdown is deliberately NOT called: SL stays initialised for the following steps.");

        log("HOW TO READ THIS BLOCK: the answer to \"does DLSS-G run on this system\" is the");
        log("  slIsFeatureSupported(DLSS-G (Frame Generation) (id 1000)) line for the real GPU adapter.");
        log("  0 (eOk) = yes. Anything else is a no, and the text after the arrow names the reason.");
        log("  The slGetFeatureRequirements(DLSS-G ...) block right below states the required driver and OS");
        log("  version against the detected one, which is what distinguishes \"driver too old\" from \"wrong GPU\".");
    }

    void* InterposerModule()
    {
        return interposerModule;
    }

    bool InterposerFilePresent()
    {
        const std::filesystem::path directory = PayloadDirectory();
        if (directory.empty()) return false;

        std::error_code ec;
        return std::filesystem::exists(directory / Interposer, ec);
    }

    bool IsInitialised()
    {
        return initialised.load(std::memory_order_acquire);
    }

    bool SetD3DDevice(void* device, int& resultCode, const char*& resultName)
    {
        if (!device || !Sl.SetD3DDevice || !IsInitialised())
            return false;

        const sl::Result result = Sl.SetD3DDevice(device);
        resultCode = static_cast<int>(result);
        resultName = ResultName(result);

        if (result == sl::Result::eOk)
            deviceForSl.store(device, std::memory_order_release);

        return true;
    }

    void* Device()
    {
        return deviceForSl.load(std::memory_order_acquire);
    }

    bool SetDlssgFeatureLoaded(bool loaded, int& resultCode, const char*& resultName)
    {
        // Fail-closed on both preconditions: without an initialised SDK there is no feature
        // manager to talk to, and without the export there is nothing to call. The caller
        // logs the refusal once - see the note in the header about the two conditions
        // sl_core_api.h attaches to this entry point.
        if (!Sl.SetFeatureLoaded || !IsInitialised())
            return false;

        const sl::Result result = Sl.SetFeatureLoaded(sl::kFeatureDLSS_G, loaded);
        resultCode = static_cast<int>(result);
        resultName = ResultName(result);
        return true;
    }

    bool UpgradeInterface(void** object, int& resultCode, const char*& resultName)
    {
        if (!object || !*object || !Sl.UpgradeInterface || !IsInitialised())
            return false;

        const sl::Result result = Sl.UpgradeInterface(object);
        resultCode = static_cast<int>(result);
        resultName = ResultName(result);
        return true;
    }

    void ReportDlssgRuntimeState(const LogSink& log)
    {
        if (!log) return;

        if (!IsInitialised()) {
            log("slIsFeatureLoaded / slGetFeatureVersion skipped: slInit has not (yet) succeeded.");
            return;
        }

        const void* device = deviceForSl.load(std::memory_order_acquire);
        log(device
            ? std::format("device known to SL: 0x{:016x} - the two answers below are therefore meaningful.",
                reinterpret_cast<uintptr_t>(device))
            : std::string("device known to SL: NONE. slIsFeatureLoaded then answers about a feature manager that has "
                          "never seen a device, which says nothing about DLSS-G being usable."));

        if (Sl.IsFeatureLoaded) {
            bool loaded = false;
            const sl::Result result = Sl.IsFeatureLoaded(sl::kFeatureDLSS_G, loaded);
            log(std::format("slIsFeatureLoaded(kFeatureDLSS_G) = {} ({}), loaded = {}",
                static_cast<int>(result), ResultName(result), loaded ? "YES" : "no"));
        }
        else {
            log("slIsFeatureLoaded is not exported by this interposer.");
        }

        if (Sl.GetFeatureVersion) {
            sl::FeatureVersion version{};
            const sl::Result result = Sl.GetFeatureVersion(sl::kFeatureDLSS_G, version);
            log(std::format("slGetFeatureVersion(kFeatureDLSS_G) = {} ({}), SL plugin {}, NGX {}",
                static_cast<int>(result), ResultName(result),
                version.versionSL.toStr(), version.versionNGX.toStr()));
        }
        else {
            log("slGetFeatureVersion is not exported by this interposer.");
        }
    }

    bool CheckDlssgSupport(const void* luid, unsigned luidSize,
                           int& resultCode, const char*& resultName, const char*& meaning)
    {
        if (!Sl.IsFeatureSupported || !IsInitialised())
            return false;

        // sl::AdapterInfo::deviceLUID is a non-const uint8_t*, so the caller's LUID needs a
        // mutable copy that lives for the duration of the call.
        LUID copy{};
        const unsigned size = (luid && luidSize == sizeof(LUID)) ? luidSize : 0;
        if (size) memcpy(&copy, luid, size);

        sl::AdapterInfo adapterInfo{};
        adapterInfo.deviceLUID            = size ? reinterpret_cast<uint8_t*>(&copy) : nullptr;
        adapterInfo.deviceLUIDSizeInBytes = size;
        adapterInfo.vkPhysicalDevice      = nullptr;

        const sl::Result result = Sl.IsFeatureSupported(sl::kFeatureDLSS_G, adapterInfo);
        resultCode = static_cast<int>(result);
        resultName = ResultName(result);
        meaning    = ResultMeaning(result);
        return true;
    }
}
