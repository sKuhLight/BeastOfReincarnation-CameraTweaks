#include "stdafx.h"
#include "globals.h"
#include "dlssg.h"
// Only for WriteBackToConfig / ApplyConfigSnapshot at the very bottom: the per-frame path
// never reads an INI item, it reads the atomics this module owns.
#include "config.h"
#include "streamline.h"
#include "viewstate.h"
// Only for RequestFeatureRebuild - the self-kick below needs the ONE mechanism in the mod
// that can make the game re-create its DLSS feature. The include direction is deliberate and
// one way: dlssupgrade.h names no Streamline and no DLSS-G type and does not include this
// header, so there is no cycle.
#include "dlssupgrade.h"

// d3d12.h FIRST: the NGX headers forward declare ID3D12Resource / D3D12_RESOURCE_DESC as
// plain structs, which is only compatible with the real declarations if those are already
// visible. Nothing here links against d3d12.lib - only interface methods are called.
#include <d3d12.h>

// Official NVIDIA Streamline 2.12.0 headers (external/streamline/include).
#include "sl.h"
#include "sl_dlss_g.h"
#include "sl_matrix_helpers.h"
// Reflex is a hard requirement of DLSS-G, and sl_reflex.h pulls in sl_pcl.h for the marker
// enum. Only the PFun_* typedefs are used; every entry point is reached through
// slGetFeatureFunction, so the inline SL_FEATURE_FUN_IMPORT_STATIC helpers stay unused and
// the ASI gains no static import.
#include "sl_reflex.h"
#include "sl_pcl.h"

// Official NVIDIA NGX headers (external/ngx/include). Only the parameter interface and the
// parameter NAME constants are used; the entry points themselves are reached through the
// GetProcAddress detour in gfxinit.cpp, so nothing here needs nvsdk_ngx.h and nothing gains
// a static import.
#include "nvsdk_ngx_params.h"

#include <chrono>
#include <cmath>

namespace DlssG
{
    namespace
    {
        //
        // ---------------------------------------------------------------- configuration
        //

        // D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE. Named by value rather than by the
        // d3d12.h enum so the number in the log is the number Streamline receives - this is
        // the state the NativeDLSSG proxy tags depth and motion vectors with.
        constexpr uint32_t TagResourceState = 0x40;

        // D3D12_RESOURCE_STATE_UNORDERED_ACCESS, the state of the NGX "Output" resource we
        // tag as kBufferTypeHUDLessColor.
        //
        // Why this one and not the 0x40 the other two use: depth and motion vectors are
        // INPUTS to the upscaler and the renderer hands them over as shader resources.
        // "Output" is the upscaler's WRITE target - NGX/DLSS requires it to be a resource
        // with the ALLOW_UNORDERED_ACCESS flag and expects it in UNORDERED_ACCESS when
        // EvaluateFeature is called, and NGX leaves it in that state when it returns. Since
        // we tag it right after that return (see HudLessAfterEvaluate), UNORDERED_ACCESS is
        // the state the resource genuinely is in. Streamline uses this value to emit the
        // barrier that moves the resource into whatever state its own copy/compute pass
        // needs and to move it back afterwards - a wrong value here means a wrong "before"
        // state in that barrier, which the D3D12 debug layer flags and the driver may hang
        // on. 0x40 (NON_PIXEL_SHADER_RESOURCE) would be that wrong value.
        constexpr uint32_t HudLessResourceState = 0x8;

        // The viewport DLSS-G is configured for. One swapchain, one viewport, id 0.
        constexpr uint32_t ViewportId = 0;

        // Periodic logging budget. The hot path must stay cheap, so a line is written at
        // most every two seconds. The NGX line stops after 30 lines; the DLSS-G state line
        // runs for [DLSSG] StatePollSeconds and afterwards only reports changes.
        constexpr uint64_t ReportIntervalMs = 2000;
        constexpr int      MaxNgxLines      = 30;

        // How often slDLSSGGetState is actually CALLED. Deliberately shorter than the report
        // interval, and deliberately separated from it.
        //
        // sl_dlss_g.h documents numFramesActuallyPresented as "Number of frames presented
        // since the last 'slDLSSGGetState' call", i.e. the call itself is what resets the
        // counter, and the same header says of inputsProcessingCompletionFence: "It must call
        // slDLSSGGetState on the present thread". The query is therefore a measurement that
        // has to happen on the thread that presents and at a known cadence - not whenever a
        // log line happens to be due. Every sample is accumulated and the two-second report
        // then states the SUM, so the reported number is "frames presented in the last two
        // seconds" no matter how the samples fall.
        constexpr uint64_t StateSampleIntervalMs = 500;

        // How long DLSS-G is given to settle before the one-off verdict is written.
        constexpr uint64_t VerdictDelayMs = 30000;

        // The self-kick (see MaybeKickFeatureRebuild).
        //
        // KickDelayMs   - how long after the accepted slDLSSGSetOptions(eOn) frame generation
        //                 is given to attach on its own. Six state samples at 500 ms; the
        //                 measured session had FG either running within the first sample after
        //                 a feature creation or not at all.
        // KickVerdictMs - how long after the kick the result line waits. The rebuild itself is
        //                 a console-variable nudge that the game thread restores ~200 ms later,
        //                 so three seconds covers the nudge, the plugin's re-creation and
        //                 several state samples on top.
        constexpr uint64_t KickDelayMs   = 3000;
        constexpr uint64_t KickVerdictMs = 3000;

        // How long after the last "cloneFakeBuffers: ENTRY" the frame-generation buffers have
        // to survive before they count as RETAINED. Ten seconds is far longer than the burst
        // of create/free/create Streamline does while the game settles on its swapchain.
        constexpr uint64_t SwapchainVerdictDelayMs = 10000;

        // If no swapchain-buffer line has been seen at all this long after Configure(), that
        // is itself the finding and it is written once.
        constexpr uint64_t SwapchainSilenceMs = 120000;

        // Anything outside this is not a render resolution and the frame is skipped.
        constexpr uint32_t MinDimension = 16;
        constexpr uint32_t MaxDimension = 16384;

        constexpr double Pi = 3.14159265358979323846;

        //
        // ---------------------------------------------------------------------- plumbing
        //

        LogSink ngxSink;
        LogSink dlssgSink;

        void LogNgx(std::string_view message)   { if (ngxSink)   ngxSink(message); }
        void LogDlssg(std::string_view message) { if (dlssgSink) dlssgSink(message); }

        std::atomic<bool> armed{ false };
        std::atomic<bool> frameGenerationRequested{ false };

        // [DLSSG] EarlyEnable, and the one-shot guard for the early call.
        std::atomic<bool> earlyEnableRequested{ true };
        std::atomic<bool> earlyEnableAttempted{ false };
        std::atomic<bool> earlyEnableSucceeded{ false };

        // [DLSSG] FrameTokenMode. false (default) = SL owns the frame index.
        std::atomic<bool> useOwnFrameToken{ false };
        // [DLSSG] EnableReflex / ReflexBoost / ReflexFpsLimit. All three are runtime
        // tunable from the overlay; the per-frame path re-sends slReflexSetOptions when
        // the resulting (mode, frameLimitUs) pair changes.
        //
        // reflexFrameLimitUs holds the interval of the rate the user SEES, i.e. of the
        // PRESENTED frames (Addendum 23 collapsed the old "cap = rendered" reading: the
        // driver limiter never honoured it under frame generation, so there was no working
        // behaviour to preserve). Without frame generation presented == rendered and nothing
        // about this changed. Who enforces it:
        //
        //   own pacer active  - nobody sends frameLimitUs at all; PaceOwnFrameLimit waits out
        //                       the interval at the start of every present (see the pacer
        //                       section below), and the sleep stays where it was verified.
        //   otherwise         - sl.reflex gets the interval divided by the presents per
        //                       rendered frame, because its limiter paces presents, and a
        //                       non-zero frameLimitUs turns the frame's single slReflexSleep
        //                       into a real block that must not sit behind the Present - see
        //                       EffectiveReflexLimitUs and the note above ReflexBeginFrame.
        std::atomic<bool> reflexRequested{ true };
        std::atomic<bool> reflexBoostRequested{ false };
        std::atomic<uint32_t> reflexFrameLimitUs{ 0 };
        // [DLSSG] OwnFgLimiter. true (default) = the pacer below owns the cap whenever frame
        // generation multiplies the presents; false = the pre-Addendum-23 behaviour (divided
        // frameLimitUs to sl.reflex plus the sleep moved to the frame start) as the A/B door.
        std::atomic<bool> ownFgLimiter{ true };
        // [DLSSG] FramesToGenerate (1 = 2x). Clamped per frame against the
        // numFramesToGenerateMax the driver reports - see DesiredGenerateCount().
        std::atomic<uint32_t> framesToGenerateRequested{ 1 };
        // The last numFramesToGenerateMax slDLSSGGetState reported; 0 until the first
        // successful query. Mirrored out of the mutex-guarded snapshot so the options
        // path can clamp without taking the state lock.
        std::atomic<uint32_t> generateMaxSeen{ 0 };
        // [DLSSG] FullscreenMenuDetection / ShowOnlyInterpolatedFrame /
        // RetainResourcesWhenOff - the DLSSGFlags the options carry.
        std::atomic<bool> menuDetectionRequested{ false };
        std::atomic<bool> showOnlyInterpolatedRequested{ false };
        std::atomic<bool> retainResourcesRequested{ false };
        // [DLSSG] SkipReset / UIRecomposition. SkipReset is read where the constants are
        // built; UIRecomposition rides on every eOn options call (struct version 4 field,
        // not a DLSSGFlags bit, so it is tracked next to the flags in ApplyOptions).
        std::atomic<bool> skipResetRequested{ false };
        std::atomic<bool> uiRecompositionRequested{ false };
        // [DLSSG] MotionVectorsDilated / MotionVectorsJittered - the two MV declarations
        // in the common constants, as A/B switches against disocclusion ghosting.
        // Dilated: -1 = auto (per frame from the MV resolution), 0 = off, 1 = on.
        std::atomic<int>  mvDilatedMode{ -1 };
        std::atomic<bool> mvJitteredRequested{ false };
        // [DLSSG] StatePollSeconds, already in milliseconds.
        std::atomic<uint64_t> statePollWindowMs{ 600ull * 1000ull };
        // [DLSSG] TagHudLess / HudLessAfterEvaluate.
        std::atomic<bool> tagHudLessRequested{ true };
        std::atomic<bool> hudLessAfterEvaluate{ true };

        // The two "we do not have this buffer" tags (kBufferTypeBackbuffer and
        // kBufferTypeUIColorAndAlpha, both with resource = nullptr). If Streamline ever
        // rejects a tag list because of them, they are dropped permanently and the list is
        // retried without them - see TagCore below. Never turned back on.
        std::atomic<bool> nullTagsEnabled{ true };

        // The emergency brake demanded by the task: on ANY Streamline error in the chain the
        // feature switches itself off, states the reason once, and the data collection (the
        // cheap part) keeps running so the log still shows what the renderer delivers.
        std::atomic<bool> slDisabled{ false };

        void DisableSl(std::string_view reason)
        {
            if (slDisabled.exchange(true)) return;
            LogDlssg(std::format("!! Streamline feeding DISABLED: {}. The NGX data collection keeps running; "
                                 "no further slSetTagForFrame / slSetConstants / slDLSSGSetOptions call is made.", reason));
        }

        // The gate in front of every DisableSl that reacts to a Streamline result.
        // sl_result.h routes eWarnOutOfVRAM - a WARNING - through the same channel as
        // the real errors, and the brake used to treat it as fatal: one VRAM-pressure
        // warning from slDLSSGSetOptions took the whole feeding pipeline down for the
        // session, which froze the Reflex frame counter and made DLSS-G report
        // eDLSSGStatusFailReflexNotDetectedAtRuntime once per present from then on.
        // A warning means the call did its work; it is logged once and feeding goes on.
        bool IsFatalResult(sl::Result result, const char* origin)
        {
            if (result == sl::Result::eOk)
                return false;
            if (result == sl::Result::eWarnOutOfVRAM) {
                static std::atomic<bool> warned{ false };
                if (!warned.exchange(true)) {
                    LogDlssg(std::format("{} returned eWarnOutOfVRAM - Streamline predicts VRAM pressure. Not an "
                                         "error: the call succeeded and feeding continues. Logged once; expect "
                                         "possible stutter or paused interpolation until VRAM frees up.", origin));
                }
                return false;
            }
            return true;
        }

        //
        // ------------------------------------------------------------ Streamline entry points
        //

        using PFun_slGetFeatureFunction_t = sl::Result(sl::Feature feature, const char* functionName, void*& function);

        struct SlApi
        {
            PFun_slGetNewFrameToken*    GetNewFrameToken   = nullptr;
            PFun_slSetTagForFrame*      SetTagForFrame     = nullptr;
            PFun_slSetConstants*        SetConstants       = nullptr;
            PFun_slGetFeatureFunction*  GetFeatureFunction = nullptr;
            PFun_slDLSSGSetOptions*     DlssgSetOptions    = nullptr;
            PFun_slDLSSGGetState*       DlssgGetState      = nullptr;
            PFun_slReflexSetOptions*    ReflexSetOptions   = nullptr;
            PFun_slReflexSleep*         ReflexSleep        = nullptr;
            PFun_slPCLSetMarker*        PclSetMarker       = nullptr;
        };

        SlApi Sl{};
        std::atomic<bool> slResolved{ false };
        std::atomic<bool> featureFunctionsResolved{ false };

        // Same tables as streamline.cpp - sl_helpers.h cannot be included here either
        // (it pulls in sl_nis.h / sl_dlss_d.h, which are not part of the header set).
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

        // DLSSGState::status is a BIT FIELD, not an enum value. "eOk" is simply the absence of
        // every failure bit, so a status that prints as "eOk" says nothing more than "none of
        // the six documented complaints applies" - it is NOT a statement that frames are being
        // generated. The raw value is therefore always printed as hex next to the names, and
        // every set bit is spelled out, including the ones NVIDIA reserved and any bit that is
        // not in the header at all.
        std::string DescribeDlssgStatus(sl::DLSSGStatus status)
        {
            const auto bits = static_cast<uint32_t>(status);
            if (bits == 0)
                return "raw 0x00000000 - no failure bits set (eOk: DLSS-G reports no failure. "
                       "This is NOT proof that it generates frames - see FRAMES PRESENTED)";

            std::string names;
            uint32_t    known = 0;

            const auto add = [&](sl::DLSSGStatus bit, const char* text) {
                const auto value = static_cast<uint32_t>(bit);
                if ((bits & value) == 0) return;
                known |= value;
                if (!names.empty()) names += " | ";
                names += text;
            };

            add(sl::DLSSGStatus::eFailResolutionTooLow,
                "eFailResolutionTooLow (bit 0: the swapchain back buffers are below "
                "DLSSGState::minWidthOrHeight - raise the resolution)");
            add(sl::DLSSGStatus::eFailReflexNotDetectedAtRuntime,
                "eFailReflexNotDetectedAtRuntime (bit 1: Reflex is not active. NVIDIA makes Reflex a hard "
                "precondition of DLSS-G - check [DLSSG] EnableReflex and whether slReflexSleep really runs)");
            add(sl::DLSSGStatus::eFailHDRFormatNotSupported,
                "eFailHDRFormatNotSupported (bit 2: the swapchain back buffer format is not one DLSS-G accepts)");
            add(sl::DLSSGStatus::eFailCommonConstantsInvalid,
                "eFailCommonConstantsInvalid (bit 3: the sl::Constants WE send are wrong or never arrived for the "
                "frame the present path looked at - this one is ours to fix)");
            add(sl::DLSSGStatus::eFailGetCurrentBackBufferIndexNotCalled,
                "eFailGetCurrentBackBufferIndexNotCalled (bit 4: nobody calls "
                "IDXGISwapChain3::GetCurrentBackBufferIndex on the proxy swapchain)");
            add(sl::DLSSGStatus::eReserved5,
                "eReserved5 (bit 5: reserved by NVIDIA, no documented meaning)");

            if (const uint32_t unknown = bits & ~known; unknown != 0) {
                if (!names.empty()) names += " | ";
                names += std::format("<bits 0x{:08x} are not documented in sl_dlss_g.h>", unknown);
            }

            return std::format("raw 0x{:08x} -> {}", bits, names);
        }

        // eFailGetCurrentBackBufferIndexNotCalled deserves its own block: unlike the other
        // bits it names something we could actually do ourselves.
        bool backBufferIndexWarned = false;

        void WarnAboutBackBufferIndex(uint32_t bits)
        {
            if (backBufferIndexWarned) return;
            if ((bits & static_cast<uint32_t>(sl::DLSSGStatus::eFailGetCurrentBackBufferIndexNotCalled)) == 0) return;
            backBufferIndexWarned = true;

            LogDlssg("################################################################################");
            LogDlssg("DLSS-G STATUS BIT 4 IS SET: eFailGetCurrentBackBufferIndexNotCalled.");
            LogDlssg("  sl_dlss_g.h: \"D3D integrations must use SwapChain::GetCurrentBackBufferIndex API\".");
            LogDlssg("  Streamline's proxy swapchain uses that call to learn which back buffer the frame belongs to.");
            LogDlssg("  Unreal presents without ever asking for the index, so DLSS-G refuses to interpolate.");
            LogDlssg("  THIS IS A CONCRETE, FIXABLE CAUSE - not a vague \"something is off\".");
            LogDlssg("  The fix would be to call IDXGISwapChain3::GetCurrentBackBufferIndex() on the PROXY swapchain");
            LogDlssg("  once per frame ourselves, on the present thread, and throw the result away.");
            LogDlssg("################################################################################");
        }

        void* ResolveExport(const char* name)
        {
            const auto interposer = static_cast<HMODULE>(Streamline::InterposerModule());
            if (!interposer) return nullptr;
            return reinterpret_cast<void*>(GetProcAddress(interposer, name));
        }

        // Resolved once, lazily, on the first EvaluateFeature. Not at Configure() time: the
        // interposer is loaded by the graphics wrapper, which may not have run yet.
        bool EnsureSlResolved()
        {
            if (slResolved.load(std::memory_order_acquire)) return Sl.SetConstants != nullptr;
            if (!Streamline::IsInitialised()) return false;

            Sl.GetNewFrameToken   = reinterpret_cast<PFun_slGetNewFrameToken*>(ResolveExport("slGetNewFrameToken"));
            Sl.SetTagForFrame     = reinterpret_cast<PFun_slSetTagForFrame*>(ResolveExport("slSetTagForFrame"));
            Sl.SetConstants       = reinterpret_cast<PFun_slSetConstants*>(ResolveExport("slSetConstants"));
            Sl.GetFeatureFunction = reinterpret_cast<PFun_slGetFeatureFunction*>(ResolveExport("slGetFeatureFunction"));

            LogDlssg(std::format("Streamline exports: slGetNewFrameToken {}, slSetTagForFrame {}, slSetConstants {}, slGetFeatureFunction {}.",
                Sl.GetNewFrameToken   ? "OK" : "MISSING",
                Sl.SetTagForFrame     ? "OK" : "MISSING",
                Sl.SetConstants       ? "OK" : "MISSING",
                Sl.GetFeatureFunction ? "OK" : "MISSING"));

            slResolved.store(true, std::memory_order_release);

            if (!Sl.GetNewFrameToken || !Sl.SetTagForFrame || !Sl.SetConstants) {
                DisableSl("the interposer does not export the three functions the per-frame path needs");
                return false;
            }
            return true;
        }

        // slDLSSGSetOptions / slDLSSGGetState are FEATURE functions: they only exist once a
        // device has been set, and they are reached through slGetFeatureFunction rather than
        // through an export (sl_dlss_g.h says so at the SL_FEATURE_FUN_IMPORT macro).
        bool EnsureFeatureFunctions()
        {
            if (featureFunctionsResolved.load(std::memory_order_acquire))
                return Sl.DlssgSetOptions != nullptr;

            if (!Sl.GetFeatureFunction) return false;
            if (!Streamline::Device()) return false;      // no device yet - ask again next frame

            void* setOptions   = nullptr;
            void* getState     = nullptr;
            void* reflexSet    = nullptr;
            void* reflexSleep  = nullptr;
            void* pclSetMarker = nullptr;

            const sl::Result r1 = Sl.GetFeatureFunction(sl::kFeatureDLSS_G, "slDLSSGSetOptions", setOptions);
            const sl::Result r2 = Sl.GetFeatureFunction(sl::kFeatureDLSS_G, "slDLSSGGetState",   getState);
            const sl::Result r3 = Sl.GetFeatureFunction(sl::kFeatureReflex, "slReflexSetOptions", reflexSet);
            const sl::Result r4 = Sl.GetFeatureFunction(sl::kFeatureReflex, "slReflexSleep",      reflexSleep);
            const sl::Result r5 = Sl.GetFeatureFunction(sl::kFeaturePCL,    "slPCLSetMarker",     pclSetMarker);

            Sl.DlssgSetOptions  = reinterpret_cast<PFun_slDLSSGSetOptions*>(setOptions);
            Sl.DlssgGetState    = reinterpret_cast<PFun_slDLSSGGetState*>(getState);
            Sl.ReflexSetOptions = reinterpret_cast<PFun_slReflexSetOptions*>(reflexSet);
            Sl.ReflexSleep      = reinterpret_cast<PFun_slReflexSleep*>(reflexSleep);
            Sl.PclSetMarker     = reinterpret_cast<PFun_slPCLSetMarker*>(pclSetMarker);

            featureFunctionsResolved.store(true, std::memory_order_release);

            LogDlssg(std::format("slGetFeatureFunction(kFeatureDLSS_G, slDLSSGSetOptions) = {} ({}), address 0x{:016x}",
                static_cast<int>(r1), ResultName(r1), reinterpret_cast<uintptr_t>(setOptions)));
            LogDlssg(std::format("slGetFeatureFunction(kFeatureDLSS_G, slDLSSGGetState)   = {} ({}), address 0x{:016x}",
                static_cast<int>(r2), ResultName(r2), reinterpret_cast<uintptr_t>(getState)));
            LogDlssg(std::format("slGetFeatureFunction(kFeatureReflex, slReflexSetOptions) = {} ({}), address 0x{:016x}",
                static_cast<int>(r3), ResultName(r3), reinterpret_cast<uintptr_t>(reflexSet)));
            LogDlssg(std::format("slGetFeatureFunction(kFeatureReflex, slReflexSleep)      = {} ({}), address 0x{:016x}",
                static_cast<int>(r4), ResultName(r4), reinterpret_cast<uintptr_t>(reflexSleep)));
            LogDlssg(std::format("slGetFeatureFunction(kFeaturePCL,    slPCLSetMarker)     = {} ({}), address 0x{:016x}",
                static_cast<int>(r5), ResultName(r5), reinterpret_cast<uintptr_t>(pclSetMarker)));

            return Sl.DlssgSetOptions != nullptr;
        }

        //
        // ------------------------------------------------------------- NGX parameter access
        //
        // Everything below runs on the game's render thread with a parameter object that
        // belongs to the NGX runtime. It is read through the official C++ interface (the same
        // way Unreal itself fills it), never written, and wrapped in SEH at the boundary.
        //

        // Plain old data - the SEH frames must not require object unwinding.
        struct NgxRaw
        {
            ID3D12Resource* depth;
            ID3D12Resource* mvec;
            ID3D12Resource* output;
            ID3D12Resource* color;

            float    jitterX;
            float    jitterY;
            float    mvScaleX;
            float    mvScaleY;
            uint32_t subrectW;
            uint32_t subrectH;
            uint32_t reset;

            bool hasDepth;
            bool hasMvec;
            bool hasOutput;
            bool hasColor;
            bool hasJitter;
            bool hasMvScale;
            bool hasSubrect;
            bool hasReset;
        };

        struct ResourceInfo
        {
            uint32_t width;
            uint32_t height;
            uint32_t format;
            uint32_t dimension;
            bool     ok;
        };

        bool ReadNgxRaw(const NVSDK_NGX_Parameter* parameters, NgxRaw* out) noexcept
        {
            __try {
                auto* p = const_cast<NVSDK_NGX_Parameter*>(parameters);

                out->hasDepth  = (p->Get(NVSDK_NGX_Parameter_Depth,         &out->depth)  == NVSDK_NGX_Result_Success) && out->depth  != nullptr;
                out->hasMvec   = (p->Get(NVSDK_NGX_Parameter_MotionVectors, &out->mvec)   == NVSDK_NGX_Result_Success) && out->mvec   != nullptr;
                out->hasOutput = (p->Get(NVSDK_NGX_Parameter_Output,        &out->output) == NVSDK_NGX_Result_Success) && out->output != nullptr;
                out->hasColor  = (p->Get(NVSDK_NGX_Parameter_Color,         &out->color)  == NVSDK_NGX_Result_Success) && out->color  != nullptr;

                const bool jx = (p->Get(NVSDK_NGX_Parameter_Jitter_Offset_X, &out->jitterX) == NVSDK_NGX_Result_Success);
                const bool jy = (p->Get(NVSDK_NGX_Parameter_Jitter_Offset_Y, &out->jitterY) == NVSDK_NGX_Result_Success);
                out->hasJitter = jx && jy;

                const bool sx = (p->Get(NVSDK_NGX_Parameter_MV_Scale_X, &out->mvScaleX) == NVSDK_NGX_Result_Success);
                const bool sy = (p->Get(NVSDK_NGX_Parameter_MV_Scale_Y, &out->mvScaleY) == NVSDK_NGX_Result_Success);
                out->hasMvScale = sx && sy;

                const bool rw = (p->Get(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width,  &out->subrectW) == NVSDK_NGX_Result_Success);
                const bool rh = (p->Get(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, &out->subrectH) == NVSDK_NGX_Result_Success);
                out->hasSubrect = rw && rh;

                out->hasReset = (p->Get(NVSDK_NGX_Parameter_Reset, &out->reset) == NVSDK_NGX_Result_Success);
                return true;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        void ReadResourceInfo(ID3D12Resource* resource, ResourceInfo* out) noexcept
        {
            __try {
                const D3D12_RESOURCE_DESC desc = resource->GetDesc();
                out->width     = static_cast<uint32_t>(desc.Width);
                out->height    = desc.Height;
                out->format    = static_cast<uint32_t>(desc.Format);
                out->dimension = static_cast<uint32_t>(desc.Dimension);
                out->ok        = true;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                out->ok = false;
            }
        }

        ResourceInfo DescribeResource(ID3D12Resource* resource)
        {
            ResourceInfo info{};
            if (resource) ReadResourceInfo(resource, &info);
            return info;
        }

        //
        // ------------------------------------------------------------- matrices / constants
        //

        void ToFloat4x4(const double* source, sl::float4x4& target)
        {
            for (uint32_t row = 0; row < 4; ++row) {
                target[row].x = static_cast<float>(source[row * 4 + 0]);
                target[row].y = static_cast<float>(source[row * 4 + 1]);
                target[row].z = static_cast<float>(source[row * 4 + 2]);
                target[row].w = static_cast<float>(source[row * 4 + 3]);
            }
        }

        void SetIdentity(sl::float4x4& target)
        {
            for (uint32_t row = 0; row < 4; ++row) {
                target[row].x = (row == 0) ? 1.0f : 0.0f;
                target[row].y = (row == 1) ? 1.0f : 0.0f;
                target[row].z = (row == 2) ? 1.0f : 0.0f;
                target[row].w = (row == 3) ? 1.0f : 0.0f;
            }
        }

        bool AllFinite(const sl::float4x4& m)
        {
            const float* values = &m.row[0].x;
            for (int i = 0; i < 16; ++i)
                if (!std::isfinite(values[i])) return false;
            return true;
        }

        //
        // ----------------------------------------------------------------- per-frame state
        //

        // Only used in FrameTokenMode = "own". Deliberately NOT ViewState::FrameIndex():
        // that one counts view groups (Addendum 5, known limitation).
        uint32_t frameCounter = 0;

        uint64_t callsSinceLine   = 0;
        uint64_t tokensSinceLine  = 0;
        uint64_t skippedNoView    = 0;
        uint64_t skippedNoPrev    = 0;
        uint64_t skippedBadData   = 0;
        uint64_t taggedFrames     = 0;
        uint64_t constantsFrames  = 0;
        uint64_t hudLessTags      = 0;
        uint64_t tagsPerCall      = 0;   // how many tags the last slSetTagForFrame carried

        uint64_t lastNgxLineTick   = 0;
        uint64_t lastStateLineTick = 0;
        uint64_t firstCallTick     = 0;
        int      ngxLines          = 0;
        bool     firstCallLogged   = false;

        // The options currently applied, so slDLSSGSetOptions is called on change only.
        bool     optionsApplied      = false;
        uint32_t appliedRenderW      = 0;
        uint32_t appliedRenderH      = 0;
        uint32_t appliedColorW       = 0;
        uint32_t appliedColorH       = 0;
        uint32_t appliedMode         = 0;
        uint32_t appliedGenerate     = 0;
        uint32_t appliedFlags        = 0;
        bool     appliedRecomposition = false;
        // The three formats the last options call was made with. They are NOT part of the
        // change comparison (nothing is sent to DLSS-G from them - they only appear in the
        // "for the record, what we would have claimed" log line); they are cached so a mode
        // change that has no new frame behind it can reuse the whole argument list. See
        // ApplyModeChangeWithoutFrame.
        uint32_t appliedColorFormat  = 0;
        uint32_t appliedMvecFormat   = 0;
        uint32_t appliedDepthFormat  = 0;
        // One-shot marker for the "mode change applied from a no-frame present" line. Plain
        // bool, like optionsApplied above: both belong to the thread that owns ApplyOptions.
        bool     noFrameModeChangeLogged = false;
        // Tick of the first successful slDLSSGSetOptions(eOn); 0 while DLSS-G has never
        // been switched on. The verdict below is timed from this, not from process start.
        uint64_t dlssgOnTick         = 0;
        // Atomic mirror of "slDLSSGSetOptions(eOn) was accepted". The three variables above
        // belong to the render thread and are deliberately not atomic; the overlay reads this
        // one instead, from the present thread, once per frame.
        std::atomic<bool> dlssgOnAccepted{ false };
        // Atomic mirror of dlssgOnTick, for the same reason: the self-kick times its wait from
        // the accepted eOn, and it runs from the state poller rather than from ApplyOptions.
        // 0 = DLSS-G has never been switched on (or was switched off again).
        std::atomic<uint64_t> dlssgOnAcceptedTick{ 0 };

        // Reflex / PCL. The applied (mode, frameLimitUs) pair replaces the old one-shot
        // "options applied" flag: the overlay can now flip EnableReflex / ReflexBoost /
        // ReflexFpsLimit at runtime, and the per-frame path re-sends slReflexSetOptions
        // whenever the pair it wants differs from the pair that was accepted. -1 = never
        // applied, which is what keeps a session with EnableReflex = false from ever
        // touching the plugin (the A/B isolation the switch is documented to provide).
        int      appliedReflexMode    = -1;
        uint32_t appliedReflexLimitUs = 0;
        bool     reflexGapsLogged     = false;

        // slDLSSGGetState bookkeeping for the change detection and the verdict.
        bool     stateSeen              = false;
        uint32_t lastStatusBits         = 0;
        uint64_t lastPresentedCount     = 0;
        uint64_t maxPresentedCount      = 0;
        uint64_t lastVramBytes          = 0;
        uint64_t maxVramBytes           = 0;
        uint32_t statePolls             = 0;
        bool     verdictWritten         = false;
        uint64_t lastStateSampleTick    = 0;

        //
        // ------------------------------------------------------- thread identity / frame rate
        //
        // Which thread everything runs on is not cosmetic here. sl_dlss_g.h requires
        // slDLSSGGetState to be called "on the present thread", and Streamline's own log names
        // the thread its presentCommon runs on. Both numbers are written out so they can be
        // compared without a debugger.
        std::atomic<uint32_t> evaluateThreadId{ 0 };
        bool                  extraEvaluateThreadLogged = false;
        bool                  stateThreadNoteWritten    = false;

        // The independent counter-check: how many times NVSDK_NGX_D3D12_EvaluateFeature is
        // entered per second. That is the number of REALLY RENDERED frames, measured by us,
        // completely outside anything Streamline reports.
        using SteadyClock = std::chrono::steady_clock;

        SteadyClock::time_point lastEvaluateTime{};
        SteadyClock::time_point rateWindowStart{};
        bool     haveLastEvaluate     = false;
        uint64_t evaluatesInWindow    = 0;
        double   minEvaluateGapMs     = -1.0;
        double   maxEvaluateGapMs     = -1.0;

        // The render thread's half of the FG heartbeat (see HeartbeatNotePresent). The
        // per-second line is written on the PRESENT thread and needs the evaluate gap, which
        // only this thread can measure - hence two atomics rather than shared state under a
        // lock in a per-frame path.
        //
        //   hbEvalGapMaxMs    - largest gap between two evaluates since the heartbeat last
        //                       consumed it (exchange(0) on read).
        //   hbLastEvaluateTick- GetTickCount64 of the last evaluate, so the heartbeat can also
        //                       see a drought that is still RUNNING when the second ends.
        std::atomic<uint32_t> hbEvalGapMaxMs{ 0 };
        std::atomic<uint64_t> hbLastEvaluateTick{ 0 };

        // The [FG-time] window's evaluate count (see the present-timing section below).
        // Declared up here because CountEvaluate is the only writer and it sits above that
        // section; the flush consumes it with exchange(0) on the present thread, which is why
        // this is an atomic and not the plain counter evaluatesInWindow next to it.
        std::atomic<uint32_t> timingEvaluates{ 0 };

        // Called first thing in every EvaluateFeature, before any gate can skip the frame -
        // the whole point is to count what the renderer really does.
        void CountEvaluate()
        {
            const auto now = SteadyClock::now();

            hbLastEvaluateTick.store(GetTickCount64(), std::memory_order_relaxed);
            timingEvaluates.fetch_add(1, std::memory_order_relaxed);

            if (haveLastEvaluate) {
                const double gapMs = std::chrono::duration<double, std::milli>(now - lastEvaluateTime).count();
                if (minEvaluateGapMs < 0.0 || gapMs < minEvaluateGapMs) minEvaluateGapMs = gapMs;
                if (gapMs > maxEvaluateGapMs) maxEvaluateGapMs = gapMs;

                // std::atomic has no fetch_max; the CAS loop is the standard stand-in and is
                // uncontended here (one writer, one reader).
                const uint32_t gap = static_cast<uint32_t>(gapMs < 0.0 ? 0.0 : gapMs);
                uint32_t seen = hbEvalGapMaxMs.load(std::memory_order_relaxed);
                while (gap > seen && !hbEvalGapMaxMs.compare_exchange_weak(seen, gap, std::memory_order_relaxed)) {}
            }
            else {
                rateWindowStart = now;
            }

            lastEvaluateTime  = now;
            haveLastEvaluate  = true;
            ++evaluatesInWindow;

            const uint32_t tid = GetCurrentThreadId();
            uint32_t expected = 0;
            if (evaluateThreadId.compare_exchange_strong(expected, tid, std::memory_order_relaxed)) return;
            if (expected == tid || extraEvaluateThreadLogged) return;

            extraEvaluateThreadLogged = true;
            LogDlssg(std::format("NOTE: NVSDK_NGX_D3D12_EvaluateFeature was entered on thread {} as well as on thread {}. "
                                 "More than one render thread means our per-frame state is shared across threads and the "
                                 "\"present thread\" requirement of slDLSSGGetState can only be met on one of them.",
                tid, expected));
        }

        // Consumes the rate window and returns the line for it. Called once per report.
        std::string TakeRateLine()
        {
            const auto   now       = SteadyClock::now();
            const double elapsedMs = std::chrono::duration<double, std::milli>(now - rateWindowStart).count();
            const double fps       = (elapsedMs > 1.0)
                                   ? static_cast<double>(evaluatesInWindow) * 1000.0 / elapsedMs
                                   : 0.0;

            auto line = std::format(
                "real rendered frames/s: {:.1f} ({} EvaluateFeature calls in {:.0f} ms, gap between calls "
                "{:.2f} - {:.2f} ms) - compare this with your FPS overlay: if the overlay shows about {:.0f} "
                "fps, frame generation is working; if it shows about {:.0f} fps, it is not.",
                fps, evaluatesInWindow, elapsedMs,
                minEvaluateGapMs < 0.0 ? 0.0 : minEvaluateGapMs,
                maxEvaluateGapMs < 0.0 ? 0.0 : maxEvaluateGapMs,
                fps * 2.0, fps);

            rateWindowStart   = now;
            evaluatesInWindow = 0;
            minEvaluateGapMs  = -1.0;
            maxEvaluateGapMs  = -1.0;
            return line;
        }

        // The one-off, fully spelled out tag dumps. Written on the first frame that actually
        // reaches slSetTagForFrame, never again. The deferred HUDLessColor call has its own
        // flag because it is a separate slSetTagForFrame with its own result code.
        bool     tagDumpWritten         = false;
        bool     hudLessDumpWritten     = false;

        //
        // ------------------------------------------------------------ the HUDLessColor tag
        //
        // Streamline registers four REQUIRED tags for kFeatureDLSS_G (visible in the SL log
        // as "Registering required tag ..."): Depth, MotionVectors, HUDLessColor and
        // UIColorAndAlpha. Depth and motion vectors are inputs of the upscaler and have to be
        // tagged BEFORE the original EvaluateFeature. HUDLessColor is the upscaler's RESULT,
        // so it is tagged after it - see the comment on Settings::hudLessAfterEvaluate.
        //
        // thread_local because this state belongs to exactly one EvaluateFeature call. The
        // detour is only ever entered from the render thread, but a second one would silently
        // corrupt a shared copy, and a TLS slot costs nothing.
        //
        struct PendingHudLess
        {
            sl::FrameToken* token       = nullptr;
            void*           resource    = nullptr;   // ID3D12Resource*
            void*           commandList = nullptr;
            uint32_t        width       = 0;
            uint32_t        height      = 0;
            uint32_t        format      = 0;
            bool            valid       = false;
        };
        thread_local PendingHudLess pendingHudLess{};

        //
        // ------------------------------------------------------ the present-path hand-over
        //
        // Everything one frame needs, built in the NGX detour and submitted from the Present
        // detour. See docs/windgk_dlssg_investigation.md, Addendum 10: OptiScaler's working
        // DLSS-G backend ends its Present() with "return Dispatch();", and Dispatch is what
        // submits options, constants and tags. All three go out immediately before the frame
        // is presented. We used to submit them from the NGX evaluate, a whole render pass
        // earlier, and DLSS-G reads them back at present time for the frame it is presenting.
        //
        // The resources themselves are only reachable from the NGX call, so that half stays
        // where it is; only the submission moves. Passing a null command buffer is explicitly
        // allowed by sl_core_api.h "if ALL tags are null or have eValidUntilPresent
        // life-cycle" - which is true for every tag we set. The same header requires the GPU
        // payload behind a tag to be submitted before the command buffer that carries it, and
        // at present time the upscaling pass is long submitted, so this order is stricter
        // than the old one rather than looser.
        //
        struct PendingFrame
        {
            bool valid = false;

            void* depth  = nullptr;   // ID3D12Resource*
            void* mvec   = nullptr;
            void* output = nullptr;

            ResourceInfo depthInfo{};
            ResourceInfo mvecInfo{};
            ResourceInfo outputInfo{};

            uint32_t renderW = 0, renderH = 0;
            uint32_t mvecW   = 0, mvecH   = 0;
            uint32_t colorW  = 0, colorH  = 0;

            bool hudLessUsable = false;

            sl::Constants constants{};
        };

        // The NGX detour and the Present detour are the same thread on this build (the log
        // prints both ids on the first frame), but nothing guarantees that, so the hand-over
        // is guarded. It is one copy of a small POD per frame.
        std::mutex    pendingFrameMutex;
        PendingFrame  pendingFrame;

        std::atomic<bool>     submitFromPresent{ true };
        std::atomic<uint64_t> presentSubmissions{ 0 };
        std::atomic<uint64_t> presentsWithoutFrame{ 0 };

        // Of those presents without a new NGX frame, how many still carried the Reflex/PCL
        // marker pair (see SubmitPresentMarkersOnly). markerOnlyDisabled is the local
        // fail-safe: a broken gap filler switches ITSELF off and never calls DisableSl,
        // because the real submissions must survive it.
        std::atomic<uint64_t> markerOnlyPresents{ 0 };
        std::atomic<bool>     markerOnlyDisabled{ false };
        std::atomic<bool>     markerOnlyExplained{ false };

        //
        // ------------------------------------------------------- frame token instrumentation
        //
        // Why the raw token INDEX is worth logging: sl.dlss_g compares the frame its Reflex
        // chain last saw against the frame it is presenting and refuses to interpolate while
        // the two drift apart - "eDLSSGStatusFailReflexNotDetectedAtRuntime - sl.reflex must
        // be enabled and active 7747 != 7748", then "7747 != 8330" for 10.4 s. The left-hand
        // number is OUR side of that pair. Nothing in the mod's own log could say whether it
        // moved, so the two numbers below are recorded and printed with the periodic line.
        //
        // sl::FrameToken is an opaque SL-owned object with exactly one accessor,
        // "virtual operator uint32_t() const" (sl_core_types.h), which returns the frame
        // index the token stands for. That cast is the only thing done with it here.
        //
        //   lastRealTokenIndex   - index of the last token taken for a present that carried a
        //                          real frame (tags + constants).
        //   lastMarkerTokenIndex - index of the last token taken on the marker-only path.
        //   markerOnlyRun        - marker-only presents since the last real frame. 0 means the
        //                          evaluate chain is running; a rising value is a drought.
        //
        std::atomic<uint32_t> lastRealTokenIndex{ 0 };
        std::atomic<uint32_t> lastMarkerTokenIndex{ 0 };
        std::atomic<bool>     haveRealTokenIndex{ false };
        std::atomic<bool>     haveMarkerTokenIndex{ false };
        std::atomic<uint64_t> markerOnlyRun{ 0 };

        // Freeze detector: how often in a row the marker-only path was handed the SAME index.
        // Reset when a real frame returns, so the counter describes ONE drought episode and
        // the "frozen" line is written once per episode instead of once per present.
        std::atomic<uint64_t> frozenTokenRepeats{ 0 };
        std::atomic<bool>     frozenTokenLogged{ false };

        // Log budgets. Droughts happen hundreds of times per session (875 marker-only presents
        // in the reference run), so both diagnostic lines are capped and say so on their last
        // line rather than filling the log.
        constexpr uint32_t    MaxTokenDiagLines = 12;
        std::atomic<uint32_t> frozenTokenLines{ 0 };
        std::atomic<uint32_t> resumeLines{ 0 };

        // [DLSSG] MarkerOnlyAdvance. Declared here rather than in config.h because it is a
        // switch of this module alone: Config::Item registers itself with Config::Registry()
        // from its constructor, so it is parsed, hot-reloaded and saved exactly like every
        // other key without any other translation unit having to know about it.
        // markerOnlyAdvanceFailed latches the one-time fallback to the old
        // frameIndex = nullptr behaviour when the explicit call is rejected.
        Config::Item<bool> markerOnlyAdvanceItem{ "DLSSG", "MarkerOnlyAdvance", false };

        std::atomic<bool> markerOnlyAdvance{ false };
        std::atomic<bool> markerOnlyAdvanceFailed{ false };
        std::atomic<bool> markerOnlyAdvanceExplained{ false };

        // Called with every token that belongs to a REAL frame (both submission paths). It
        // closes a drought episode: it reports how far the marker-only path had carried the
        // numbering and what Streamline handed back afterwards, which is the one measurement
        // that shows whether the index jumps BACKWARDS across a drought.
        void NoteRealFrameToken(uint32_t index)
        {
            const uint64_t run = markerOnlyRun.exchange(0, std::memory_order_relaxed);

            if (run > 0 && haveMarkerTokenIndex.load(std::memory_order_relaxed)) {
                const uint32_t lastMarker = lastMarkerTokenIndex.load(std::memory_order_relaxed);
                const uint32_t expected   = lastMarker + 1;

                // Only interesting for a real drought, and only while there is log budget.
                if (run >= 2 && resumeLines.load(std::memory_order_relaxed) < MaxTokenDiagLines) {
                    const uint32_t line = resumeLines.fetch_add(1, std::memory_order_relaxed) + 1;
                    LogDlssg(std::format(
                        "token chain resumed after {} marker-only presents: real token {}, expected {} "
                        "(delta {}{}). A delta of 0 means the numbering ran through the drought; a NEGATIVE "
                        "delta is the backwards jump that makes sl.dlss_g answer \"sl.reflex must be enabled "
                        "and active <ours> != <its present frame>\".{}",
                        run, index, expected,
                        index >= expected ? "+" : "-",
                        index >= expected ? index - expected : expected - index,
                        line == MaxTokenDiagLines ? " [last of these lines - the rest is folded away]" : ""));
                }
            }

            lastRealTokenIndex.store(index, std::memory_order_relaxed);
            haveRealTokenIndex.store(true, std::memory_order_relaxed);
            frozenTokenRepeats.store(0, std::memory_order_relaxed);
            frozenTokenLogged.store(false, std::memory_order_relaxed);
        }

        //
        // ------------------------------------------------------------------- the FG heartbeat
        //
        // What it is for: the visible glitches (frame generation dropping to 1x for a moment)
        // are far more frequent than the two Reflex error episodes in the SL log, so most of
        // them leave no trace at all today. The state poller cannot see them either - it takes
        // a 500 ms sample every 2 s and averages exactly the sub-second stalls away.
        //
        // So the present path aggregates ONE second at a time and writes a single line for a
        // second that was CONSPICUOUS - at least one marker-only present, or a present gap or
        // an evaluate gap above 50 ms. A quiet second writes nothing; the point is that the
        // number of lines can be compared against the number of glitches the player counts.
        // If those two numbers match, a glitch IS a game hitch starving frame generation, and
        // the next step is bridging short droughts with data rather than more marker logic.
        //
        // Everything below is plain (non-atomic) state on purpose: it is only ever touched
        // from the present thread - SubmitFromPresent and the marker-only path it calls. The
        // one value that comes from the render thread arrives through hbEvalGapMaxMs.
        //
        // NOTE: with [DLSSG] SubmitFromPresent = false there is no present-side submission at
        // all and therefore no heartbeat; that A/B mode is unaffected by this.
        //
        constexpr uint64_t HeartbeatWindowMs = 1000;   // one line covers one second
        constexpr uint64_t HeartbeatGapMs    = 50;     // "conspicuous" threshold for both gaps
        constexpr uint32_t MaxHeartbeatLines = 600;    // ~10 minutes of solid trouble, then quiet

        uint64_t hbWindowStart     = 0;
        uint64_t hbLastPresentTick = 0;
        uint32_t hbPresents        = 0;
        uint32_t hbWithFrame       = 0;
        uint32_t hbMarkerOnly      = 0;
        uint64_t hbMaxPresentGapMs = 0;
        uint32_t hbLines           = 0;

        // How long our own frame limiter deliberately held the CURRENT present back, in
        // milliseconds. Written by PaceOwnFrameLimit (see the pacer section far below), which
        // SubmitFromPresent runs immediately before HeartbeatNotePresent, and consumed there -
        // both on the present thread, both plain state, no synchronisation for the same reason
        // none of the counters above have any. It lives up here only because the heartbeat is
        // declared first and has to be able to read it.
        uint64_t pacerPlannedWaitMs = 0;

        // The last DLSSGStatus the state poller saw. Read here instead of taking the state
        // lock: a stale bit field is good enough to answer "did this second happen while
        // DLSS-G was complaining?", and the per-present path must not block.
        std::atomic<uint32_t> statusBitsSeen{ 0 };

        // The last numFramesActuallyPresented the state poller got out of slDLSSGGetState,
        // mirrored lock-free for exactly the same reason as statusBitsSeen. This is the ONE
        // number that answers what "presents" cannot: "presents" is counted on the proxy
        // swapchain and is therefore one per RENDERED frame whether or not DLSS-G interpolated
        // anything, while this value is 2 while generation is running and 1 while it is not.
        //
        // NoPresentedSample keeps the pre-first-poll state distinguishable from a real 0
        // ("nothing presented at all"), so the very first second cannot report a bogus 0->2
        // transition.
        constexpr uint32_t NoPresentedSample = 0xFFFFFFFFu;

        std::atomic<uint32_t> lastPresentedSample{ NoPresentedSample };

        // The high-water mark of the same value, never reset. maxPresentedCount already tracks
        // this, but it belongs to the REPORT (folded in every two seconds, from the per-report
        // peak) and the self-kick has to answer "has frame generation EVER attached?" at the
        // sample cadence and without the state lock. 0 = no sample has been taken yet, 1 =
        // polled and never generating, >= 2 = generation was running at least once.
        std::atomic<uint32_t> peakPresentedSample{ 0 };

        // min/max of lastPresentedSample over the current second, sampled once per present.
        // Reset with the rest of the window in HeartbeatFlush; min > max means "no poll result
        // was visible in this second at all".
        uint32_t hbPresentedMin = NoPresentedSample;
        uint32_t hbPresentedMax = 0;

        // ---- the quality-override drought detector ------------------------------------------
        //
        // The failure it names, MEASURED (Addendum 23.3): [Upscaler] QualityMode =
        // UltraPerformance takes r.ScreenPercentage to 33, the game thereupon drops its DLSS
        // pass entirely - no NVSDK_NGX_D3D12_EvaluateFeature for the next 72 s, no further DLSS
        // feature - and frame generation is left presenting marker-only frames with nothing to
        // interpolate. Every number in the [FG-hb] line above is consistent with a game hitch,
        // so without this the log says "evaluate gap 40000 ms" and never says why.
        //
        // Why HERE and not in the 500 ms poller inside the evaluate detour: during a drought
        // that detour does not run at all. The present side does, and it already holds both
        // halves of the evidence - the evaluate gap and the fact that presents keep coming.
        //
        // Reads two counters and one lock-free stamp. No engine call, no D3D call, no lock.
        constexpr uint64_t DroughtMs      = 3000;   // "and stays at 0 for more than 3 s"
        constexpr uint64_t DroughtLinkMs  = 1000;   // the last evaluate has to sit AT the switch
        constexpr uint32_t MaxDroughtLines = 5;     // the budget for the whole session

        // The percentage at or above which the measured "this game drops its DLSS pass" failure
        // was never seen (Addendum 23.3). Only a switch BELOW it - or the UltraPerformance mode,
        // whose whole percentage is the knob in question - gets the advice about that knob.
        constexpr float DroughtLowPercentage = 50.0f;

        uint64_t hbDroughtSerial = 0;      // the switch the current verdict belongs to
        bool     hbDroughtLogged = false;  // one line per switch, not one per second
        uint32_t hbDroughtLines  = 0;

        void HeartbeatFlush(uint64_t now)
        {
            // Consume the render thread's maximum, and fold in a drought that is still going
            // on right now: a 3 s stall then shows up in each of the three seconds it covers,
            // growing, instead of only in the second it finally ends in.
            uint32_t       evalGapMs = hbEvalGapMaxMs.exchange(0, std::memory_order_relaxed);
            const uint64_t lastEval  = hbLastEvaluateTick.load(std::memory_order_relaxed);
            if (lastEval != 0 && now > lastEval && (now - lastEval) > evalGapMs)
                evalGapMs = static_cast<uint32_t>(now - lastEval);

            // A state change of DLSS-G itself is conspicuous on its own: min < max means the
            // poller saw both "generating" and "not generating" inside this one second, and
            // that 2x->1x transition is precisely the glitch we are counting. It needs no gap
            // above the threshold to be worth a line.
            const bool havePresented = hbPresentedMin <= hbPresentedMax;
            const bool fgStateChange = havePresented && hbPresentedMin < hbPresentedMax;

            const bool conspicuous = hbMarkerOnly > 0
                                  || hbMaxPresentGapMs > HeartbeatGapMs
                                  || evalGapMs         > HeartbeatGapMs
                                  || fgStateChange;

            if (conspicuous && hbLines < MaxHeartbeatLines) {
                ++hbLines;
                const uint32_t status = statusBitsSeen.load(std::memory_order_relaxed);
                const std::string presented = havePresented
                    ? std::format("min {} max {}", hbPresentedMin, hbPresentedMax)
                    : std::string("min n/a max n/a (no poll result yet)");
                LogDlssg(std::format(
                    "[FG-hb] presents {} (with frame {}, marker-only {}) | max present gap {} ms | max evaluate "
                    "gap {} ms | token real {} marker {} | DLSSG status 0x{:08x}{} | dlssg presented/sample {}{}",
                    hbPresents, hbWithFrame, hbMarkerOnly, hbMaxPresentGapMs, evalGapMs,
                    lastRealTokenIndex.load(std::memory_order_relaxed),
                    lastMarkerTokenIndex.load(std::memory_order_relaxed),
                    status, status == 0 ? " (no failure bit)" : " FAILURE BIT SET", presented,
                    hbLines == MaxHeartbeatLines ? " [last heartbeat line - the budget is used up]" : ""));
            }

            // The drought verdict, after the line it explains. A new switch re-arms it, so a
            // session that toggles the quality mode ten times gets one line per occurrence up
            // to the budget - and nothing at all while the mode is left alone.
            const DlssUpgrade::ScreenPercentageStamp stamp = DlssUpgrade::GetScreenPercentageStamp();
            if (stamp.serial != hbDroughtSerial) {
                hbDroughtSerial = stamp.serial;
                hbDroughtLogged = false;
            }

            // The link is the timing, and it is bounded on BOTH sides: the last evaluate has to
            // sit within a second of the switch. Later than that and the drought started on its
            // own - a hitch, not the switch's fault. EARLIER than that and the evaluates had
            // already stopped before the switch happened, so the switch either fell into a
            // running drought or ended one, and blaming it would be exactly the kind of guess
            // this log does not make. The window is deliberately symmetric: what makes a switch
            // the suspect is that the evaluates were still running when it went out.
            const bool droughtAtSwitch = stamp.serial != 0
                                      && lastEval != 0
                                      && lastEval <= stamp.tick + DroughtLinkMs
                                      && lastEval + DroughtLinkMs >= stamp.tick
                                      && evalGapMs > DroughtMs
                                      && hbPresents > 0;

            if (droughtAtSwitch && !hbDroughtLogged && hbDroughtLines < MaxDroughtLines) {
                hbDroughtLogged = true;
                ++hbDroughtLines;

                // WHICH advice depends on the switch. The measured failure belongs to the low
                // percentages: UltraPerformance, whose percentage IS the knob, and anything a
                // user hand-set below the threshold. Telling somebody who just picked Quality to
                // raise UltraPerformanceScreenPercentage would be advice about a knob that is not
                // in play, and a wrong pointer is worse than none.
                const bool lowPercentage =
                    stamp.quality == NVSDK_NGX_PerfQuality_Value_UltraPerformance
                    || stamp.percentage < DroughtLowPercentage;

                const std::string advice = lowPercentage
                    ? std::format("This build was measured to do exactly that below ~{:g}% - raise [Upscaler] "
                                  "UltraPerformanceScreenPercentage (or pick another quality mode) and the evaluates "
                                  "come back.", DroughtLowPercentage)
                    : std::format("{:g}% for quality {} is NOT the measured low-percentage failure (that one was only "
                                  "ever seen below ~{:g}%), so the screen percentage is not the obvious suspect here: "
                                  "check whether the graphics menu moved the upscaler off DLSS, and compare against a "
                                  "run with [Upscaler] QualityMode = Off.",
                                  stamp.percentage, DlssUpgrade::QualityName(stamp.quality), DroughtLowPercentage);

                LogDlssg(std::format(
                    "[FG-hb] DLSS SUPER RESOLUTION HAS STOPPED: no NVSDK_NGX_D3D12_EvaluateFeature for {} ms while "
                    "{} presents went out in the last second, and the last one was the moment r.ScreenPercentage "
                    "went to {:g} for quality {}. The game has dropped its DLSS pass, so frame generation has no "
                    "upscaled frame to interpolate and every present is marker-only. {}{}",
                    evalGapMs, hbPresents, stamp.percentage, DlssUpgrade::QualityName(stamp.quality), advice,
                    hbDroughtLines == MaxDroughtLines ? " [last of these lines - the budget is used up]" : ""));
            }

            hbPresents        = 0;
            hbWithFrame       = 0;
            hbMarkerOnly      = 0;
            hbMaxPresentGapMs = 0;
            hbPresentedMin    = NoPresentedSample;
            hbPresentedMax    = 0;
            hbWindowStart     = now;
        }

        // Called once per present from SubmitFromPresent, before anything else happens.
        void HeartbeatNotePresent(bool haveFrame)
        {
            const uint64_t now = GetTickCount64();

            if (hbWindowStart == 0) hbWindowStart = now;
            if (now - hbWindowStart >= HeartbeatWindowMs) HeartbeatFlush(now);

            if (hbLastPresentTick != 0) {
                // The gap measures UNPLANNED holes - a hitch, an evaluate drought, a present
                // thread that lost the CPU. Our own frame limiter opens a planned one right
                // before this runs (PaceOwnFrameLimit is the first thing SubmitFromPresent does),
                // and counting that as a gap made every healthy capped run "conspicuous": at 60
                // fps presented the pacer waits ~33 ms per client present, six times
                // HeartbeatGapMs, so the 600-line budget was gone in ten minutes with nothing
                // whatsoever wrong. Clamped rather than signed: the tick counter's 15.6 ms
                // granularity can put the gap below the wait it contains.
                const uint64_t gap    = now - hbLastPresentTick;
                const uint64_t paced  = pacerPlannedWaitMs;
                const uint64_t unplanned = gap > paced ? gap - paced : 0;
                if (unplanned > hbMaxPresentGapMs) hbMaxPresentGapMs = unplanned;
            }
            hbLastPresentTick = now;

            // One relaxed load per present. The value only changes at the poller's cadence, so
            // this reads the same number many times over - min/max is what makes that cheap
            // repetition harmless and still catches the one poll that differed.
            const uint32_t presented = lastPresentedSample.load(std::memory_order_relaxed);
            if (presented != NoPresentedSample) {
                // NoPresentedSample is the largest uint32 there is, so the empty window loses
                // the first comparison on its own - no separate "have I seen one yet?" flag.
                if (presented < hbPresentedMin) hbPresentedMin = presented;
                if (presented > hbPresentedMax) hbPresentedMax = presented;
            }

            ++hbPresents;
            if (haveFrame) ++hbWithFrame;
        }

        //
        // ---------------------------------------------------------- present timing [FG-time]
        //
        // WHY the numbers cannot come from a frame-time overlay. The forward inside the
        // Present detour goes into Streamline's proxy swapchain, i.e. it IS the whole DLSS-G
        // composition plus sl.reflex's pacing. "The frame took 14 ms" therefore sums up at
        // least four unrelated costs, and only the detour can separate them. The caller
        // (swapchain.cpp, both Present detours) takes four QPC stamps per present:
        //
        //   t0 detour entry            -> t1 immediately before the forward = submit
        //   t1                         -> t2 immediately after the forward  = present
        //   t2                         -> t3 after BeginFrame               = post
        //   t3 of the PREVIOUS present -> t0                                = gap
        //
        // gap is the only one of the four that is NOT ours: it is the time the game had the
        // thread for. submit is our submission (tags, constants, options, markers) - on a
        // present without a fresh evaluate that is the marker-only gap filler, so submit then
        // contains the PCL markers and the frame token of that path instead. present is
        // Streamline, post is the marker/sleep tail plus the camera frame boundary.
        //
        // gap is measured from the moment this aggregator RETURNS, not from t3: the flush
        // writes its line through LogDlssg, i.e. under the diagnostics mutex and with an
        // ofstream flush behind it, and that is our cost, not the game's. Taking the stamp at
        // the very end of NoteTimingFrame keeps the flush - and everything else this section
        // does per present - structurally out of the gap series instead of turning it into one
        // multi-millisecond gap sample per second.
        //
        // The sub-series measure single Streamline calls at their own call sites - plus `pace`,
        // the one wait that is OURS (the frame limiter of Addendum 23; it is taken before t1, so
        // it is also part of `submit`) - so a slow phase can be attributed instead of guessed
        // at. They share this aggregator through
        // RecordTimingSample. Each of them prints its OWN sample count (name[N]), because none
        // of them is sampled once per present: Reflex off means no sleep, OptionsEveryFrame
        // decides how often setopt goes out, and a second without a single evaluate has no
        // tags or constants at all. Reading their percentiles against the line's n= would
        // quietly mean the wrong thing.
        //
        // COST, because this sits in the per-present path of a frame-generation build: per
        // present four QueryPerformanceCounter reads (in the caller), a few comparisons and
        // one array store per series. No allocation, no lock, no engine and no D3D call. The
        // expensive half - percentiles, GetThreadTimes, one NtQuerySystemInformation - runs in
        // the flush, once per second.
        //
        // THREADING is not assumed, it is ENFORCED, because two of the writers really can be
        // another thread: with [DLSSG] SubmitFromPresent = false the sleep and setopt scopes
        // run on the NGX evaluate thread, and a second hooked swapchain would bring its own
        // present thread. The aggregator is plain, non-atomic state, so it takes an owner: the
        // thread of the FIRST timed present claims it, and from then on
        //
        //   - RecordTimingSample drops a sample from any other thread and counts it in
        //     foreignSamples (the line grows a "| foreign N" field), instead of racing it into
        //     the array,
        //   - NoteTimingFrame returns immediately for any other thread and says so once, so
        //     gap, thread busy and the present count keep describing ONE thread rather than
        //     interleaving two - the state above is then only ever written by its owner.
        //
        // The check costs a GetCurrentThreadId per sample, which is a read out of the TEB - no
        // syscall, no lock, cheaper than the QPC read the sample already paid for.
        //
        // HOW TO READ THAT: on this build every writer is the present thread, so nothing is
        // dropped and no field appears. In a [DLSSG] SubmitFromPresent = false run the sleep and
        // setopt series will read "-" and the line will carry "| foreign N" instead - those calls
        // simply do not happen on the timed thread there, and the honest answer to that is a
        // visible count, not a percentile stitched together from two threads.
        //
        constexpr uint64_t TimingWindowUs  = 1000000;   // one line covers one second
        constexpr uint32_t TimingCapacity  = 1024;      // samples per series and window
        constexpr uint32_t MaxTimingLines  = 900;       // ~15 minutes, then quiet

        // [DLSSG] PresentTimingLog. Module-owned like markerOnlyAdvanceItem above: a
        // Config::Item registers itself with Config::Registry() from its constructor, so the
        // key is parsed, hot-reloaded and saved without any other translation unit knowing it.
        Config::Item<bool> presentTimingItem{ "DLSSG", "PresentTimingLog", true };

        // The ONE gate. Deliberately independent of armed / submitFromPresent / the FG state:
        // the A/B runs without frame generation have to produce the same line.
        std::atomic<bool> presentTimingEnabled{ true };

        // Set when the switch is turned back on during play (F5 reload). Without it the first
        // present after the pause would turn the last t3 from BEFORE the pause into a gap
        // sample of the whole off period - a number that describes the switch, not the game.
        std::atomic<bool> timingRestartPending{ false };

        enum TimingSeries : uint32_t
        {
            TsGap = 0, TsSubmit, TsPresent, TsPost,
            TsSleep, TsPace, TsSetOptions, TsTags, TsConstants, TsToken,
            TsCount
        };

        struct TimingSeriesData
        {
            uint32_t samples[TimingCapacity]{};
            uint32_t count   = 0;
            uint32_t dropped = 0;    // samples that arrived after the array was full
        };

        TimingSeriesData timingSeries[TsCount];

        int64_t  timingWindowStart = 0;   // QPC of the first present of this window
        int64_t  timingLastEnd     = 0;   // when the previous present LEFT this section, 0 = none
        uint32_t timingPresents    = 0;
        uint32_t timingLines       = 0;

        // The thread that owns everything above (see THREADING). Claimed by the first timed
        // present and never given back. Atomic and not a plain uint32 although only the owner
        // ever writes it: BOTH readers (RecordTimingSample and NoteTimingFrame) can be reached
        // by a foreign thread, and a plain read of a value another thread wrote is exactly the
        // race this owner check exists to close. A relaxed load of an aligned uint32 is a plain
        // mov on x86-64, so the correctness is free.
        std::atomic<uint32_t> timingOwnerThreadId{ 0 };

        // Samples dropped because they came from another thread, per window. Its own counter,
        // not `dropped`: a full array and a foreign writer are two different findings.
        std::atomic<uint32_t> timingForeignSamples{ 0 };

        // One line per session for the second present thread, from whichever thread finds it.
        std::atomic<bool> timingForeignPresentLogged{ false };

        // One clock for the window boundary and for every sample, so the busy percentages and
        // the percentiles cannot disagree about how long a second was. QueryPerformanceCounter
        // is documented as monotonic and lock-free; the frequency is fixed for the process
        // lifetime and read once here.
        int64_t QueryQpcFrequency() noexcept
        {
            LARGE_INTEGER frequency{};
            if (!QueryPerformanceFrequency(&frequency) || frequency.QuadPart <= 0) return 1;
            return frequency.QuadPart;
        }
        const int64_t QpcFrequency = QueryQpcFrequency();

        int64_t QpcNow() noexcept
        {
            LARGE_INTEGER value{};
            QueryPerformanceCounter(&value);
            return value.QuadPart;
        }

        uint64_t QpcDeltaUs(int64_t from, int64_t to) noexcept
        {
            if (to <= from) return 0;
            return static_cast<uint64_t>((to - from) * 1000000ll / QpcFrequency);
        }

        // The one writer of every series. Overflow drops the sample and counts it rather than
        // growing the array or blocking: a window with more than 1024 presents is a window
        // whose percentiles the first 1024 already describe.
        void RecordTimingSample(uint32_t series, uint64_t microseconds) noexcept
        {
            if (series >= TsCount) return;

            // Only the owner may write. Before the owner exists the sample is taken: the FIRST
            // present records its own token/tags/const scopes before it ever reaches
            // NoteTimingFrame, and dropping those would cost the first window its first frame
            // without telling anybody anything.
            const uint32_t owner = timingOwnerThreadId.load(std::memory_order_relaxed);
            if (owner != 0 && GetCurrentThreadId() != owner) {
                timingForeignSamples.fetch_add(1, std::memory_order_relaxed);
                return;
            }

            TimingSeriesData& data = timingSeries[series];

            const uint32_t index = data.count;
            if (index >= TimingCapacity) { ++data.dropped; return; }

            data.samples[index] = microseconds > 0xFFFFFFFFull
                                ? 0xFFFFFFFFu
                                : static_cast<uint32_t>(microseconds);
            data.count = index + 1;
        }

        // Measures ONE call. Two QPC reads and one array store, and only while the switch is
        // on - an off run pays a relaxed load per measured call and nothing else.
        struct TimingScope
        {
            uint32_t series;
            int64_t  start;

            explicit TimingScope(uint32_t s) noexcept
                : series(s)
                , start(presentTimingEnabled.load(std::memory_order_relaxed) ? QpcNow() : 0)
            {
            }
            ~TimingScope() noexcept
            {
                if (start != 0) RecordTimingSample(series, QpcDeltaUs(start, QpcNow()));
            }

            TimingScope(const TimingScope&) = delete;
            TimingScope& operator=(const TimingScope&) = delete;
        };

        struct TimingStats
        {
            uint32_t n       = 0;
            uint32_t dropped = 0;
            uint32_t p50     = 0;
            uint32_t p95     = 0;
            uint32_t max     = 0;
        };

        // Consumes one series. std::nth_element on the used prefix only, in place, no
        // allocation - the array is namespace scope and is reused every window.
        TimingStats TakeTimingSeries(uint32_t series)
        {
            TimingSeriesData& data = timingSeries[series];

            TimingStats stats{};
            stats.n       = data.count;
            stats.dropped = data.dropped;

            if (data.count > 0) {
                uint32_t* const first = data.samples;
                uint32_t* const last  = data.samples + data.count;

                const uint32_t median = data.count / 2;
                std::nth_element(first, first + median, last);
                stats.p50 = data.samples[median];

                // 95th percentile by nearest rank, clamped so a window of one sample reports
                // that sample rather than reading past the prefix.
                const uint32_t rank = static_cast<uint32_t>(
                    std::min<uint64_t>(data.count - 1, static_cast<uint64_t>(data.count) * 95 / 100));
                std::nth_element(first, first + rank, last);
                stats.p95 = data.samples[rank];

                stats.max = *std::max_element(first, last);
            }

            data.count   = 0;
            data.dropped = 0;
            return stats;
        }

        // p50/p95/max, or "-" for a series that got no sample in this window (Reflex off, no
        // options call, a second without a single evaluate behind it).
        std::string TimingUs(const TimingStats& stats)
        {
            if (stats.n == 0) return "-";
            return std::format("{}/{}/{}", stats.p50, stats.p95, stats.max);
        }

        // Two decimals, i.e. 10 us of resolution: the reference run is the one WITHOUT frame
        // generation, where present and gap are the interesting pair and a tenth of a
        // millisecond is coarse enough to hide the whole difference.
        std::string TimingMs(const TimingStats& stats)
        {
            if (stats.n == 0) return "-";
            return std::format("{:.2f}/{:.2f}/{:.2f}",
                static_cast<double>(stats.p50) / 1000.0,
                static_cast<double>(stats.p95) / 1000.0,
                static_cast<double>(stats.max) / 1000.0);
        }

        // 'name[N] p50/p95/max us' for a sub-series. N is that series' own sample count for the
        // window - see the note about n= in the section header.
        std::string TimingSub(const char* name, const TimingStats& stats)
        {
            return std::format("{}[{}] {} us", name, stats.n, TimingUs(stats));
        }

        //
        // ------------------------------------------------------------- CPU load, once a flush
        //
        // Why per-core and not process-wide: a present path that is starved does not look busy
        // in a process total. One core pinned at 100 % while the others idle is the signature
        // of a serialised pipeline, and it is invisible in every average.
        //
        // winternl.h declares NtQuerySystemInformation but not this structure, so it is
        // spelled out here, in the documented layout: five 64-bit tick counters in 100 ns
        // units plus the interrupt count. KernelTime INCLUDES IdleTime, hence
        // busy = (Kernel - Idle) + User over total = Kernel + User.
        //
        // The entry point is resolved once through GetProcAddress - but NOT from the present
        // path. GetModuleHandleW and GetProcAddress both take the loader lock, and the first
        // present of the process is the single worst moment to do that: it is the frame in
        // which the graphics stack, sl.interposer and its plugins are still loading DLLs on
        // other threads. So ResolveCoreQuery() is called from DlssG::Configure (diagnostics
        // thread, long before any of this matters) and the present path only ever loads the
        // finished pointer. No pointer means the line drops its "core max" field - which is
        // also what a run whose Configure has not happened yet gets - and a failure of the
        // query itself degrades the same way, with one log line, never to a missing [FG-time]
        // line.
        //
        struct ProcessorPerformanceInformation
        {
            LARGE_INTEGER IdleTime;
            LARGE_INTEGER KernelTime;
            LARGE_INTEGER UserTime;
            LARGE_INTEGER DpcTime;
            LARGE_INTEGER InterruptTime;
            ULONG         InterruptCount;
        };

        using NtQuerySystemInformationFn = LONG(NTAPI*)(ULONG systemInformationClass,
                                                        void* systemInformation,
                                                        ULONG systemInformationLength,
                                                        ULONG* returnLength);

        constexpr ULONG    SystemProcessorPerformanceInformationClass = 8;
        constexpr uint32_t MaxTimedCores = 128;
        constexpr uint32_t HotCorePercent = 90;

        // Written once by ResolveCoreQuery on the Configure thread, read by the present thread:
        // the count goes out first and the pointer with a release store, so a non-null pointer
        // always comes with a valid count. The present thread's own state (below) it never
        // shares.
        std::atomic<NtQuerySystemInformationFn> ntQuerySystemInformation{ nullptr };
        std::atomic<uint32_t>                   timedCoreCount{ 0 };
        bool coreQueryResolved = false;   // Configure thread only

        bool corePrimed  = false;         // present thread only
        bool coreQueryOff = false;        // present thread only: a failed query, switched off

        ProcessorPerformanceInformation coreSample[MaxTimedCores]{};
        uint64_t corePrevIdle[MaxTimedCores]{};
        uint64_t corePrevTotal[MaxTimedCores]{};

        struct CoreCpuResult
        {
            bool     have       = false;
            uint32_t maxPercent = 0;
            uint32_t maxIndex   = 0;
            uint32_t hotCores   = 0;   // cores above HotCorePercent
        };

        // Called from DlssG::Configure ONLY - never from a present. See the loader-lock note in
        // the section header above.
        void ResolveCoreQuery()
        {
            if (coreQueryResolved) return;
            coreQueryResolved = true;

            SYSTEM_INFO info{};
            GetSystemInfo(&info);
            timedCoreCount.store(std::min<uint32_t>(MaxTimedCores,
                                                    info.dwNumberOfProcessors == 0 ? 1u : info.dwNumberOfProcessors),
                                 std::memory_order_relaxed);

            NtQuerySystemInformationFn query = nullptr;
            const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
            if (ntdll)
                query = reinterpret_cast<NtQuerySystemInformationFn>(
                    GetProcAddress(ntdll, "NtQuerySystemInformation"));

            // Release, so the count above is visible to whoever sees the pointer.
            ntQuerySystemInformation.store(query, std::memory_order_release);

            if (!query)
                LogDlssg("[FG-time] per-core CPU load is NOT available: ntdll.dll!NtQuerySystemInformation could not "
                         "be resolved. The [FG-time] line drops its \"core max\" field; nothing else is affected. "
                         "Logged once.");
        }

        // One query per flush (and one at the start of the first window, for the baseline).
        // `result` is only filled when a previous sample exists to diff against.
        void SampleCoreCpu(CoreCpuResult& result)
        {
            if (coreQueryOff) return;

            // Acquire pairs with the release store in ResolveCoreQuery: a pointer implies a
            // count. Nothing is resolved from here - a null pointer simply means Configure has
            // not run yet, or ntdll did not give us the export.
            const NtQuerySystemInformationFn query = ntQuerySystemInformation.load(std::memory_order_acquire);
            const uint32_t coreCount = timedCoreCount.load(std::memory_order_relaxed);
            if (!query || coreCount == 0) return;

            const ULONG bytes = static_cast<ULONG>(coreCount * sizeof(ProcessorPerformanceInformation));
            ULONG returned = 0;
            const LONG status = query(
                SystemProcessorPerformanceInformationClass, coreSample, bytes, &returned);

            if (status < 0 || returned < bytes) {
                coreQueryOff = true;
                LogDlssg(std::format("[FG-time] per-core CPU load switched OFF: NtQuerySystemInformation"
                                     "(SystemProcessorPerformanceInformation) returned status 0x{:08x} for {} core(s) "
                                     "({} of {} bytes written). The line drops its \"core max\" field from here on. "
                                     "Logged once.",
                    static_cast<uint32_t>(status), coreCount, returned, bytes));
                return;
            }

            for (uint32_t core = 0; core < coreCount; ++core) {
                const uint64_t idle  = static_cast<uint64_t>(coreSample[core].IdleTime.QuadPart);
                const uint64_t total = static_cast<uint64_t>(coreSample[core].KernelTime.QuadPart)
                                     + static_cast<uint64_t>(coreSample[core].UserTime.QuadPart);

                if (corePrimed && total > corePrevTotal[core]) {
                    const uint64_t totalDelta = total - corePrevTotal[core];
                    const uint64_t idleDelta  = idle > corePrevIdle[core] ? idle - corePrevIdle[core] : 0;
                    const uint64_t busyDelta  = totalDelta > idleDelta ? totalDelta - idleDelta : 0;
                    const uint32_t percent    = static_cast<uint32_t>(busyDelta * 100 / totalDelta);

                    if (!result.have || percent > result.maxPercent) {
                        result.maxPercent = percent;
                        result.maxIndex   = core;
                    }
                    if (percent > HotCorePercent) ++result.hotCores;
                    result.have = true;
                }

                corePrevIdle[core]  = idle;
                corePrevTotal[core] = total;
            }

            corePrimed = true;
        }

        //
        // The present thread's OWN cpu time, which is the one measurement that separates the
        // two shapes of a slow present: a thread at ~100 % busy inside a 5 ms present is
        // SPINNING (a Streamline/driver wait loop, a pacer burning the core), a thread near
        // 0 % is BLOCKED on a fence or a vblank. Both look identical in the present series.
        //
        bool     threadCpuPrimed = false;
        bool     threadCpuUsable = true;
        uint64_t threadPrevBusy100ns = 0;

        uint64_t FileTimeTo100ns(const FILETIME& value) noexcept
        {
            return (static_cast<uint64_t>(value.dwHighDateTime) << 32) | value.dwLowDateTime;
        }

        // Returns false while there is nothing to compare against yet (or the call failed).
        bool SampleThreadCpu(uint64_t windowUs, uint32_t& percent)
        {
            if (!threadCpuUsable) return false;

            FILETIME creation{}, exit{}, kernel{}, user{};
            if (!GetThreadTimes(GetCurrentThread(), &creation, &exit, &kernel, &user)) {
                threadCpuUsable = false;
                LogDlssg(std::format("[FG-time] present-thread CPU time switched OFF: GetThreadTimes failed, "
                                     "GetLastError = {}. The line drops its \"thread busy\" field. Logged once.",
                    GetLastError()));
                return false;
            }

            const uint64_t busy100ns = FileTimeTo100ns(kernel) + FileTimeTo100ns(user);
            const bool     havePrev  = threadCpuPrimed && busy100ns >= threadPrevBusy100ns;
            const uint64_t deltaUs   = havePrev ? (busy100ns - threadPrevBusy100ns) / 10 : 0;

            threadPrevBusy100ns = busy100ns;
            threadCpuPrimed     = true;

            if (!havePrev || windowUs == 0) return false;

            // Kernel+user time can exceed the wall clock by a tick of rounding; clamped so
            // the field never reads above 100 %.
            percent = static_cast<uint32_t>(std::min<uint64_t>(100, deltaUs * 100 / windowUs));
            return true;
        }

        void ResetTimingWindow(int64_t now) noexcept
        {
            for (uint32_t series = 0; series < TsCount; ++series) {
                timingSeries[series].count   = 0;
                timingSeries[series].dropped = 0;
            }
            timingPresents    = 0;
            timingWindowStart = now;
        }

        void TimingFlush(int64_t now)
        {
            const uint64_t windowUs = QpcDeltaUs(timingWindowStart, now);

            // The budget is spent: the samples are still consumed (cheaply, without the
            // percentile work) so the window keeps describing one second instead of drifting.
            if (timingLines >= MaxTimingLines) {
                timingEvaluates.exchange(0, std::memory_order_relaxed);
                timingForeignSamples.exchange(0, std::memory_order_relaxed);
                uint32_t unusedPercent = 0;
                SampleThreadCpu(windowUs, unusedPercent);
                ResetTimingWindow(now);
                return;
            }

            const TimingStats gap       = TakeTimingSeries(TsGap);
            const TimingStats submit    = TakeTimingSeries(TsSubmit);
            const TimingStats present   = TakeTimingSeries(TsPresent);
            const TimingStats post      = TakeTimingSeries(TsPost);
            const TimingStats sleep     = TakeTimingSeries(TsSleep);
            const TimingStats pace      = TakeTimingSeries(TsPace);
            const TimingStats setOpts   = TakeTimingSeries(TsSetOptions);
            const TimingStats tags      = TakeTimingSeries(TsTags);
            const TimingStats constants = TakeTimingSeries(TsConstants);
            const TimingStats token     = TakeTimingSeries(TsToken);

            const uint32_t presents  = timingPresents;
            const uint32_t evaluates = timingEvaluates.exchange(0, std::memory_order_relaxed);
            const uint32_t foreign   = timingForeignSamples.exchange(0, std::memory_order_relaxed);

            uint32_t threadPercent = 0;
            const bool haveThread = SampleThreadCpu(windowUs, threadPercent);

            CoreCpuResult cores{};
            SampleCoreCpu(cores);

            const uint32_t dropped = gap.dropped + submit.dropped + present.dropped + post.dropped
                                   + sleep.dropped + pace.dropped + setOpts.dropped + tags.dropped
                                   + constants.dropped + token.dropped;

            ++timingLines;
            LogDlssg(std::format(
                "[FG-time] n={} eval={} | gap {} ms | submit {} us | present {} ms | post {} us | {} | {} | {} | "
                "{} | {} | {} | thread busy {}{}{}{}{}",
                presents, evaluates,
                TimingMs(gap), TimingUs(submit), TimingMs(present), TimingUs(post),
                TimingSub("sleep", sleep), TimingSub("pace", pace),
                TimingSub("setopt", setOpts), TimingSub("tags", tags),
                TimingSub("const", constants), TimingSub("token", token),
                haveThread ? std::format("{}%", threadPercent) : std::string("n/a"),
                cores.have ? std::format(" | core max {}% (#{}), cores>{}%: {}",
                                         cores.maxPercent, cores.maxIndex, HotCorePercent, cores.hotCores)
                           : std::string(""),
                dropped != 0 ? std::format(" | dropped {}", dropped) : std::string(""),
                foreign != 0 ? std::format(" | foreign {}", foreign) : std::string(""),
                timingLines == MaxTimingLines ? " [last [FG-time] line - the budget is used up]" : ""));

            ResetTimingWindow(now);
        }

        // Called once per REAL present, from the Present detour, with that present's four
        // stamps. The flush runs before this present's samples are recorded - the same order
        // HeartbeatNotePresent uses - so a window never mixes two seconds.
        void NoteTimingFrame(int64_t enter, int64_t beforeForward, int64_t afterForward, int64_t done)
        {
            // The owner check comes first, before a single piece of state is touched: a second
            // hooked swapchain presenting on its own thread would otherwise interleave two
            // present streams into one gap series and one thread-busy percentage.
            const uint32_t thisThread = GetCurrentThreadId();
            const uint32_t owner      = timingOwnerThreadId.load(std::memory_order_relaxed);
            if (owner == 0) {
                timingOwnerThreadId.store(thisThread, std::memory_order_relaxed);
            }
            else if (owner != thisThread) {
                if (!timingForeignPresentLogged.exchange(true, std::memory_order_relaxed))
                    LogDlssg(std::format("[FG-time] second present thread {} observed - its presents are not timed. "
                                         "The line keeps describing thread {}, the one that took the first present; "
                                         "mixing two present streams would make gap, thread busy and n= meaningless. "
                                         "Logged once.",
                        thisThread, owner));
                return;
            }

            // A re-enable starts from scratch: no half-full window, no gap across the pause,
            // and no evaluate or foreign-sample backlog from the off period either - the first
            // line after the switch has to describe the second it covers, nothing else.
            if (timingRestartPending.exchange(false, std::memory_order_relaxed)) {
                ResetTimingWindow(0);
                timingLastEnd = 0;
                timingEvaluates.exchange(0, std::memory_order_relaxed);
                timingForeignSamples.exchange(0, std::memory_order_relaxed);
            }

            if (timingWindowStart == 0) {
                timingWindowStart = enter;
                // Baselines for the two CPU measurements, so even the first line carries real
                // percentages instead of "n/a".
                uint32_t discard = 0;
                SampleThreadCpu(0, discard);
                CoreCpuResult prime{};
                SampleCoreCpu(prime);
            }
            else if (QpcDeltaUs(timingWindowStart, enter) >= TimingWindowUs) {
                TimingFlush(enter);
            }

            RecordTimingSample(TsSubmit,  QpcDeltaUs(enter,         beforeForward));
            RecordTimingSample(TsPresent, QpcDeltaUs(beforeForward, afterForward));
            RecordTimingSample(TsPost,    QpcDeltaUs(afterForward,  done));
            if (timingLastEnd != 0)
                RecordTimingSample(TsGap, QpcDeltaUs(timingLastEnd, enter));

            ++timingPresents;

            // The gap clock starts HERE, not at t3: everything above - and once a second the
            // flush with its log mutex and its stream flush - is our cost, and a gap series that
            // contained it would report one huge "the game stalled" sample per second that only
            // ever described this function. One extra QPC read per present buys a gap series
            // that means what it says.
            timingLastEnd = QpcNow();
        }

        // [DLSSG] OptionsEveryFrame / PresentMarkers / RequestVramEstimate (Addendum 20).
        std::atomic<bool> optionsEveryFrame{ true };
        std::atomic<bool> presentMarkersRequested{ true };
        std::atomic<bool> requestVramEstimate{ false };

        // [DLSSG] RenderSubmitMarkers. The eRenderSubmitStart/End pair ReflexBeginFrame and
        // ReflexEndFrame put around our own submission. They describe the RENDER submission of
        // a frame, and on this port the "render submission" they bracket is the present-path
        // payload, not the game's render pass - so the pair is an A/B candidate. Neither
        // slReflexSleep nor the present markers are touched by this switch; those two are what
        // sl.dlss_g's pacing actually reads.
        std::atomic<bool> renderSubmitMarkers{ true };

        // The token of the frame currently between "submitted" and "presented". Written by
        // SubmitFromPresent (present thread, before the forward), consumed by
        // OnPresentCompleted (same thread, after the forward). A FrameToken is an SL-owned
        // object that stays valid for its frame, so holding the pointer across the original
        // Present is exactly its intended use.
        std::atomic<sl::FrameToken*> pendingPresentToken{ nullptr };

        // Whether OnPresentCompleted still owes THIS frame its slReflexSleep. Written by
        // ReflexBeginFrame (present thread, before the forward) from the limiter state it
        // just read, consumed after the forward.
        //
        // It exists so the overlay changing [DLSSG] ReflexFpsLimit mid-frame cannot make a
        // frame sleep twice or not at all: the placement is decided ONCE, at the start of
        // the frame, and carried across the Present instead of being read a second time.
        std::atomic<bool> presentSleepOwed{ false };

        // How many slDLSSGSetOptions went out since the last periodic NGX line - with
        // OptionsEveryFrame this must track the tagged-frame counter, and the log line is
        // where that is checked.
        uint64_t optionsSinceLine = 0;

        const char* BufferTypeName(sl::BufferType type)
        {
            switch (type) {
                case sl::kBufferTypeDepth:            return "kBufferTypeDepth";
                case sl::kBufferTypeMotionVectors:    return "kBufferTypeMotionVectors";
                case sl::kBufferTypeHUDLessColor:     return "kBufferTypeHUDLessColor";
                case sl::kBufferTypeUIColorAndAlpha:  return "kBufferTypeUIColorAndAlpha";
                case sl::kBufferTypeBackbuffer:       return "kBufferTypeBackbuffer";
                default:                              return "<other>";
            }
        }

        // The per-tag line of the one-off dump. Everything Streamline was told, in the exact
        // units it was told it in, so a mismatch can be spotted without a debugger.
        void LogTag(const sl::ResourceTag& tag)
        {
            const sl::Resource* r = tag.resource;
            if (!r || !r->native) {
                LogDlssg(std::format("    type {:>2} {:<24} resource = nullptr (explicit \"this buffer is not "
                                     "provided\"), lifecycle {}",
                    tag.type, BufferTypeName(tag.type), static_cast<int>(tag.lifecycle)));
                return;
            }
            LogDlssg(std::format("    type {:>2} {:<24} resource 0x{:016x}, state 0x{:x}, {}x{} fmt {}, "
                                 "extent top {} left {} {}x{}, lifecycle {}",
                tag.type, BufferTypeName(tag.type), reinterpret_cast<uintptr_t>(r->native),
                r->state, r->width, r->height, r->nativeFormat,
                tag.extent.top, tag.extent.left, tag.extent.width, tag.extent.height,
                static_cast<int>(tag.lifecycle)));
        }

        // The single choke point for slSetTagForFrame. Returns the raw result so the caller
        // can log the number; logs the full tag list once and then only counts.
        //
        // `label` names the call site ("pre-evaluate" / "post-evaluate HUDLessColor") so the
        // two calls of a frame can be told apart in the log.
        sl::Result SubmitTags(const char* label, sl::FrameToken& token, const sl::ViewportHandle& viewport,
                              const sl::ResourceTag* tags, uint32_t count, void* commandList, bool dump)
        {
            const sl::Result result = Sl.SetTagForFrame(token, viewport, tags, count, commandList);

            if (dump) {
                LogDlssg(std::format("  slSetTagForFrame [{}]: {} tag(s), frame token {}, viewport {}, "
                                     "command list 0x{:016x}",
                    label, count, static_cast<uint32_t>(token), ViewportId,
                    reinterpret_cast<uintptr_t>(commandList)));
                for (uint32_t i = 0; i < count; ++i) LogTag(tags[i]);
                LogDlssg(std::format("  slSetTagForFrame [{}] = {} ({})", label,
                    static_cast<int>(result), ResultName(result)));
            }
            return result;
        }

        void LogFirstCall(const NgxRaw& raw, const ResourceInfo& depth, const ResourceInfo& mvec,
                          const ResourceInfo& output, void* commandList)
        {
            LogNgx("FIRST NVSDK_NGX_D3D12_EvaluateFeature seen. Full dump of everything the game hands to DLSS");
            LogNgx("Super Resolution that DLSS-G needs. This block appears exactly once; after it only a compact");
            LogNgx("line every 2 s. The original EvaluateFeature is called unchanged right after this.");

            LogNgx(std::format("  command list        0x{:016x}", reinterpret_cast<uintptr_t>(commandList)));
            LogNgx(std::format("  Depth               {} 0x{:016x}{}", raw.hasDepth ? "present" : "MISSING",
                reinterpret_cast<uintptr_t>(raw.depth),
                depth.ok ? std::format("  {}x{}, DXGI_FORMAT {}, dimension {}", depth.width, depth.height, depth.format, depth.dimension)
                         : std::string("  (descriptor unreadable)")));
            LogNgx(std::format("  MotionVectors       {} 0x{:016x}{}", raw.hasMvec ? "present" : "MISSING",
                reinterpret_cast<uintptr_t>(raw.mvec),
                mvec.ok ? std::format("  {}x{}, DXGI_FORMAT {}, dimension {}", mvec.width, mvec.height, mvec.format, mvec.dimension)
                        : std::string("  (descriptor unreadable)")));
            LogNgx(std::format("  Output              {} 0x{:016x}{}", raw.hasOutput ? "present" : "absent ",
                reinterpret_cast<uintptr_t>(raw.output),
                output.ok ? std::format("  {}x{}, DXGI_FORMAT {}", output.width, output.height, output.format)
                          : std::string("  (descriptor unreadable)")));
            LogNgx(std::format("  Color               {} 0x{:016x}", raw.hasColor ? "present" : "absent ",
                reinterpret_cast<uintptr_t>(raw.color)));
            LogNgx(std::format("  Jitter.Offset.X/Y   {}  {: .6f} / {: .6f}", raw.hasJitter ? "present" : "MISSING", raw.jitterX, raw.jitterY));
            LogNgx(std::format("  MV.Scale.X/Y        {}  {: .6f} / {: .6f}", raw.hasMvScale ? "present" : "MISSING", raw.mvScaleX, raw.mvScaleY));
            LogNgx(std::format("  Render.Subrect.WxH  {}  {} x {}", raw.hasSubrect ? "present" : "MISSING", raw.subrectW, raw.subrectH));
            LogNgx(std::format("  Reset               {}  {}", raw.hasReset ? "present" : "MISSING", raw.reset));
            LogNgx("HOW TO READ THIS: Depth and MotionVectors must both be present and their descriptors readable -");
            LogNgx("  they are the two buffers DLSS-G is tagged with. Jitter and MV.Scale feed sl::Constants directly.");
            LogNgx("  A missing subrect is not fatal: the depth resource dimensions are used instead.");
        }

        //
        // --------------------------------------------------------------- the per-frame work
        //

        // How many frames to generate, after the clamp sl_dlss_g.h demands: the value
        // "cannot exceed DLSSGState::numFramesToGenerateMax", and an options call that
        // does would fail - which the emergency brake would turn into a dead pipeline.
        // Until the first state query has answered, the max is unknown and 1 (plain 2x)
        // is the only value every DLSS-G capable driver accepts.
        uint32_t DesiredGenerateCount()
        {
            const uint32_t wanted = framesToGenerateRequested.load(std::memory_order_relaxed);
            const uint32_t max    = generateMaxSeen.load(std::memory_order_relaxed);
            const uint32_t limit  = max == 0 ? 1u : max;
            return std::clamp(wanted, 1u, limit);
        }

        // The DLSSGFlags the next options call carries, assembled from the switches.
        uint32_t DesiredFlagBits()
        {
            uint32_t flags = 0;
            if (requestVramEstimate.load(std::memory_order_relaxed))
                flags |= static_cast<uint32_t>(sl::DLSSGFlags::eRequestVRAMEstimate);
            if (menuDetectionRequested.load(std::memory_order_relaxed))
                flags |= static_cast<uint32_t>(sl::DLSSGFlags::eEnableFullscreenMenuDetection);
            if (showOnlyInterpolatedRequested.load(std::memory_order_relaxed))
                flags |= static_cast<uint32_t>(sl::DLSSGFlags::eShowOnlyInterpolatedFrame);
            if (retainResourcesRequested.load(std::memory_order_relaxed))
                flags |= static_cast<uint32_t>(sl::DLSSGFlags::eRetainResourcesWhenOff);
            return flags;
        }

        void ApplyOptions(uint32_t renderW, uint32_t renderH, uint32_t colorW, uint32_t colorH,
                          uint32_t colorFormat, uint32_t mvecFormat, uint32_t depthFormat)
        {
            const bool wantOn = frameGenerationRequested.load(std::memory_order_relaxed);
            const uint32_t mode = wantOn ? static_cast<uint32_t>(sl::DLSSGMode::eOn)
                                         : static_cast<uint32_t>(sl::DLSSGMode::eOff);
            const uint32_t wantGenerate = DesiredGenerateCount();
            const uint32_t wantFlags    = DesiredFlagBits();
            const bool wantRecomposition = uiRecompositionRequested.load(std::memory_order_relaxed);

            const bool unchanged = optionsApplied
                && appliedMode == mode && appliedRenderW == renderW && appliedRenderH == renderH
                && appliedColorW == colorW && appliedColorH == colorH
                && appliedGenerate == wantGenerate && appliedFlags == wantFlags
                && appliedRecomposition == wantRecomposition;

            // Addendum 20, the central fix: sl.dlss_g's presentCommon zero-initialises its
            // per-present options (mode = eOff) and fills them through a frame-keyed lookup.
            // Options that were sent once cover ONE frame; every later present misses the
            // lookup and runs as eOff - silently, with DLSSGStatus 0. So while frame
            // generation is requested, the SAME options are re-sent for every frame. The
            // repeat is deliberately quiet: it is counted ("options" in the periodic NGX
            // line), not logged.
            if (unchanged) {
                const bool repeat = optionsEveryFrame.load(std::memory_order_relaxed)
                                 && wantOn
                                 && dlssgOnAccepted.load(std::memory_order_relaxed)
                                 && Sl.DlssgSetOptions != nullptr;
                if (!repeat) return;

                sl::DLSSGOptions options{};
                options.mode                 = sl::DLSSGMode::eOn;
                options.numFramesToGenerate  = wantGenerate;
                options.flags                = static_cast<sl::DLSSGFlags>(wantFlags);
                options.queueParallelismMode = sl::DLSSGQueueParallelismMode::eBlockPresentingClientQueue;
                options.enableUserInterfaceRecomposition
                    = wantRecomposition ? sl::Boolean::eTrue : sl::Boolean::eFalse;

                const sl::ViewportHandle viewport(ViewportId);
                sl::Result result = sl::Result::eOk;
                {
                    // [FG-time] setopt. THIS is the options call that matters for the frame
                    // time: it goes out for every present while frame generation runs, while
                    // the full call below happens on change only.
                    TimingScope setOptionsTiming(TsSetOptions);
                    result = Sl.DlssgSetOptions(viewport, options);
                }
                if (IsFatalResult(result, "the per-frame slDLSSGSetOptions repeat")) {
                    DisableSl(std::format("the per-frame slDLSSGSetOptions repeat returned {} ({})",
                        static_cast<int>(result), ResultName(result)));
                    return;
                }
                ++optionsSinceLine;
                return;
            }

            if (!wantOn) {
                // Two different situations reach this point, and only one of them may call
                // into DLSS-G.
                //
                // Never switched on: nothing is sent, not even eOff. An untouched DLSS-G has
                // never been configured and "off" is its default state, so calling into it
                // would be the first behaviour change - exactly what the switch prevents.
                //
                // Switched on and now switched off again: eOff HAS to go out, or Streamline
                // keeps generating. This case did not exist while the switch was read once at
                // startup; it appeared the moment the overlay could flip it during play.
                const bool wasOn = optionsApplied && appliedMode == static_cast<uint32_t>(sl::DLSSGMode::eOn);

                if (wasOn && EnsureFeatureFunctions()) {
                    sl::DLSSGOptions options{};
                    options.mode = sl::DLSSGMode::eOff;
                    // eRetainResourcesWhenOff rides on exactly this call: it tells DLSS-G
                    // to keep its working set although the mode goes to eOff, so the next
                    // eOn does not pay the full reallocation.
                    const bool retain = retainResourcesRequested.load(std::memory_order_relaxed);
                    if (retain)
                        options.flags = sl::DLSSGFlags::eRetainResourcesWhenOff;

                    const sl::ViewportHandle viewport(ViewportId);
                    const sl::Result result = Sl.DlssgSetOptions(viewport, options);

                    LogDlssg(std::format("slDLSSGSetOptions (viewport 0, mode eOff{}) = {} ({}) - frame generation was "
                                         "switched off during play.", retain ? ", flags eRetainResourcesWhenOff" : "",
                        static_cast<int>(result), ResultName(result)));

                    if (IsFatalResult(result, "slDLSSGSetOptions(eOff)")) {
                        DisableSl(std::format("slDLSSGSetOptions(eOff) returned {} ({})",
                            static_cast<int>(result), ResultName(result)));
                        return;
                    }

                    dlssgOnTick = 0;
                    dlssgOnAccepted.store(false, std::memory_order_relaxed);
                    dlssgOnAcceptedTick.store(0, std::memory_order_relaxed);
                }
                else if (!optionsApplied) {
                    LogDlssg("[DLSSG] Enable = false: slDLSSGSetOptions is NOT called. Tags and constants are still");
                    LogDlssg("  pushed every frame, so the data pipeline can be verified before a single frame is generated.");
                }

                optionsApplied = true;
                appliedMode = mode;
                appliedRenderW = renderW; appliedRenderH = renderH;
                appliedColorW = colorW;   appliedColorH = colorH;
                appliedGenerate = wantGenerate;
                appliedFlags    = wantFlags;
                appliedRecomposition = wantRecomposition;
                appliedColorFormat = colorFormat;
                appliedMvecFormat  = mvecFormat;
                appliedDepthFormat = depthFormat;
                return;
            }

            if (!EnsureFeatureFunctions()) return;

            // A zero here is what produced the "Invalid backbuffer resource extent (0 x 0)"
            // class of warning in SL, so it is refused rather than sent. colorW/colorH come
            // from the NGX "Output" resource, which IS the swapchain sized target.
            if (colorW < MinDimension || colorW > MaxDimension
                || colorH < MinDimension || colorH > MaxDimension) {
                LogDlssg(std::format("slDLSSGSetOptions NOT called: the back buffer extent would be {} x {}. "
                                     "DLSS-G is only configured once the NGX Output resource reports a real size.",
                    colorW, colorH));
                return;
            }

            //
            // EVERY optional field is left at zero. That is not laziness, it is a
            // correction - see docs/windgk_dlssg_investigation.md, Addendum 11.
            //
            // sl_dlss_g.h marks numBackBuffers, the two mvecDepth sizes, the two color sizes
            // and the three format fields "Optional". We used to fill them all in, and two of
            // them were provably WRONG:
            //
            //   numBackBuffers = 3, while Streamline's own log reports the native chain it
            //     built behind its proxy as "buffers 2 (requested 3)".
            //   colorBufferFormat = the NGX "Output" format (10, R16G16B16A16_FLOAT), while
            //     the actual back buffer is format 24, R10G10B10A2_UNORM. The field is
            //     documented as "native format used for the SWAP-CHAIN back buffers", not the
            //     format of whatever we hand over as HUDLessColor.
            //
            // OptiScaler's working DLSS-G backend sets exactly three fields - mode,
            // numFramesToGenerate and queueParallelismMode - and lets the runtime measure the
            // rest off the swapchain it already owns. An optional field we get wrong is
            // strictly worse than one we leave unset: it is a claim DLSS-G has no reason to
            // doubt and every reason to plan around.
            //
            sl::DLSSGOptions options{};
            options.mode                 = sl::DLSSGMode::eOn;
            // 1 = 2x. Everything above rides on the numFramesToGenerateMax clamp in
            // DesiredGenerateCount(); the flags come from the [DLSSG] switches (VRAM
            // estimate, fullscreen menu detection, interpolated-only debug view).
            options.numFramesToGenerate  = wantGenerate;
            options.flags                = static_cast<sl::DLSSGFlags>(wantFlags);
            options.queueParallelismMode = sl::DLSSGQueueParallelismMode::eBlockPresentingClientQueue;
            options.enableUserInterfaceRecomposition
                = wantRecomposition ? sl::Boolean::eTrue : sl::Boolean::eFalse;

            const sl::ViewportHandle viewport(ViewportId);
            sl::Result result = sl::Result::eOk;
            {
                // [FG-time] setopt, same series as the repeat above: an extent or flag change
                // lands here, and this is the call that reconfigures DLSS-G rather than just
                // re-stating the mode - so its cost belongs in the same distribution.
                TimingScope setOptionsTiming(TsSetOptions);
                result = Sl.DlssgSetOptions(viewport, options);
            }

            LogDlssg(std::format("slDLSSGSetOptions [FULL] (viewport 0, mode eOn, generate {} ({}x, requested {}, "
                                 "driver max {}), flags 0x{:x}, uiRecomposition {}, queueParallelism "
                                 "eBlockPresentingClientQueue; every optional size/format field left at 0 on "
                                 "purpose) = {} ({})",
                wantGenerate, wantGenerate + 1,
                framesToGenerateRequested.load(std::memory_order_relaxed),
                generateMaxSeen.load(std::memory_order_relaxed),
                wantFlags, wantRecomposition ? "on" : "off",
                static_cast<int>(result), ResultName(result)));
            LogDlssg(std::format("  For the record, what we would have claimed: backBuffers 3, mvecDepth {}x{}, "
                                 "color {}x{}, formats color {} / mvec {} / depth {}. The back buffer format is the "
                                 "telling one - the swapchain is format 24, not {}.",
                renderW, renderH, colorW, colorH, colorFormat, mvecFormat, depthFormat, colorFormat));
            if (earlyEnableSucceeded.load(std::memory_order_relaxed))
                LogDlssg("  This is the SECOND slDLSSGSetOptions of the process: the first one went out before the "
                         "swapchain existed (\"EARLY\" above). sl_dlss_g.h allows the options to be changed at runtime.");

            if (IsFatalResult(result, "slDLSSGSetOptions [FULL]")) {
                DisableSl(std::format("slDLSSGSetOptions returned {} ({})", static_cast<int>(result), ResultName(result)));
                return;
            }

            if (dlssgOnTick == 0) dlssgOnTick = GetTickCount64();
            dlssgOnAccepted.store(true, std::memory_order_relaxed);
            dlssgOnAcceptedTick.store(dlssgOnTick, std::memory_order_relaxed);
            ++optionsSinceLine;

            optionsApplied = true;
            appliedMode = mode;
            appliedRenderW = renderW; appliedRenderH = renderH;
            appliedColorW = colorW;   appliedColorH = colorH;
            appliedGenerate = wantGenerate;
            appliedFlags    = wantFlags;
            appliedRecomposition = wantRecomposition;
            appliedColorFormat = colorFormat;
            appliedMvecFormat  = mvecFormat;
            appliedDepthFormat = depthFormat;
        }

        //
        // ------------------------------------------------- the EARLY slDLSSGSetOptions(eOn)
        //
        // WHY this exists at all.
        //
        // Streamline does not decide "is frame generation on?" once per frame - it decides it
        // when it BUILDS the proxy swapchain. Its own log shows the sequence: at swapchain
        // creation dlfgSwapchain.cpp[linkSwapchainToCmdQueue] runs, cloneFakeBuffers allocates
        // the frame-generation buffers, and if DLSS-G is off at that moment they are freed
        // again right away ("vram free ... 'nv.sl.dlss_g.tex2d.fake-swapchain-buffer'").
        //
        // The game creates its swapchain a few seconds into the process. The first NGX
        // EvaluateFeature - the only per-frame callback we own, and until now the only place
        // slDLSSGSetOptions was ever called from - happens far later, when the user selects
        // DLSS in the menu. By then the swapchain is long built.
        //
        // So the mode is announced HERE, in the one window that is both late enough (a device
        // exists, so the DLSS-G feature functions resolve) and early enough (no swapchain yet).
        //
        // WHAT IS LEFT OUT, AND WHY THAT IS ALLOWED.
        //
        // At this point no resolution and no format is known - nothing has been rendered. Only
        // two fields of sl::DLSSGOptions are not marked "Optional" in sl_dlss_g.h: `mode` and
        // `numFramesToGenerate`. Every size and format field (mvecDepthWidth/Height,
        // colorWidth/Height, numBackBuffers, the three *BufferFormat fields) carries an
        // explicit "//! Optional - ..." comment, so leaving them at their zero default is the
        // documented way of saying "not known yet" rather than a guess. numBackBuffers is set
        // regardless because 3 is what the game requests and it costs nothing to be right.
        //
        // WHAT THIS COSTS, AND WHY IT IS NOT AN ERROR.
        //
        // From this call until the user actually switches DLSS on, DLSS-G is enabled but no
        // tag and no constant has ever been submitted. Streamline will therefore complain
        // once per frame about missing common constants. That is EXPECTED and harmless - it
        // is the direct consequence of announcing the mode before the data exists, and the SL
        // log sink folds those repetitions up instead of writing every one of them.
        //
        void EnableEarly()
        {
            if (!armed.load(std::memory_order_acquire)) return;
            if (earlyEnableAttempted.exchange(true)) return;      // one shot, ever

            if (!frameGenerationRequested.load(std::memory_order_relaxed)) {
                LogDlssg("EARLY slDLSSGSetOptions skipped: [DLSSG] Enable = false, so DLSS-G is never switched on.");
                return;
            }
            if (!earlyEnableRequested.load(std::memory_order_relaxed)) {
                LogDlssg("EARLY slDLSSGSetOptions skipped: [DLSSG] EarlyEnable = false. The first eOn will be the fully "
                         "specified one from the NGX path, i.e. AFTER the swapchain has been created. Whether the "
                         "frame-generation buffers survive that creation is the thing this switch changes - see the "
                         "\"FG swapchain buffers:\" line below.");
                return;
            }
            if (slDisabled.load(std::memory_order_relaxed)) return;

            if (!EnsureSlResolved()) {
                LogDlssg("EARLY slDLSSGSetOptions NOT called: the Streamline exports could not be resolved yet.");
                return;
            }
            if (!EnsureFeatureFunctions() || !Sl.DlssgSetOptions) {
                LogDlssg("EARLY slDLSSGSetOptions NOT called: slGetFeatureFunction(kFeatureDLSS_G, slDLSSGSetOptions) "
                         "did not yield an address even though the device is set. The later, fully specified call from "
                         "the NGX path will try again.");
                return;
            }

            sl::DLSSGOptions options{};
            options.mode                 = sl::DLSSGMode::eOn;
            options.numFramesToGenerate  = 1;
            options.flags                = sl::DLSSGFlags::eRequestVRAMEstimate;
            options.queueParallelismMode = sl::DLSSGQueueParallelismMode::eBlockPresentingClientQueue;
            // numBackBuffers is deliberately left at 0 - see ApplyOptions.

            const sl::ViewportHandle viewport(ViewportId);
            const sl::Result result = Sl.DlssgSetOptions(viewport, options);

            LogDlssg(std::format("slDLSSGSetOptions [EARLY, before swapchain creation] (viewport 0, mode eOn, "
                                 "generate 1, flags eRequestVRAMEstimate, all size/format fields left at 0 - "
                                 "sl_dlss_g.h marks every one of them \"Optional\") = {} ({})",
                static_cast<int>(result), ResultName(result)));

            if (result != sl::Result::eOk) {
                // Deliberately NOT DisableSl(): this call is an experiment about ORDER, not a
                // part of the per-frame chain. If it is refused, the pipeline is untouched and
                // the fully specified call from the NGX path still gets its chance.
                LogDlssg("  The EARLY call was refused. Nothing is disabled by this - the per-frame pipeline and the "
                         "later, fully specified slDLSSGSetOptions are unaffected. Set [DLSSG] EarlyEnable = false to "
                         "stop attempting it.");
                return;
            }

            earlyEnableSucceeded.store(true, std::memory_order_release);

            LogDlssg("  DLSS-G is now ON, before the game has created its swapchain. From here until DLSS is selected in "
                     "the game menu, Streamline has a feature that is enabled but has never been given a tag or a "
                     "constant, so it will warn about missing common constants once per frame. THAT IS EXPECTED AND NOT "
                     "AN ERROR - it is the price of announcing the mode early, and the [BoR][SL-log] sink folds the "
                     "repetitions up instead of writing one line per frame.");
            LogDlssg("  What to watch next: the \"FG swapchain buffers:\" line. It reports whether the buffers Streamline "
                     "allocates in cloneFakeBuffers survive the swapchain creation this time instead of being freed "
                     "again immediately. That is the direct test of the ordering hypothesis.");
            LogDlssg("  KNOWN GAP, stated rather than papered over: sl_dlss_g.h lists "
                     "eFailGetCurrentBackBufferIndexNotCalled as a possible failure, and the fix would be to call "
                     "IDXGISwapChain3::GetCurrentBackBufferIndex() on the PROXY swapchain once per frame. We do not "
                     "hold that swapchain: the factory we hand out is Streamline's own proxy, so its CreateSwapChain* "
                     "calls never pass through our wrapper, and neither slSetD3DDevice nor any other SL entry point "
                     "hands a swapchain back. Nothing is implemented on suspicion here; if status bit 4 ever shows up "
                     "in a state line, the block above it says so explicitly.");
        }

        //
        // ------------------------------------------- did the FG swapchain buffers survive?
        //
        // Streamline's own log is the only place that says what happened to the
        // frame-generation buffers, and it says it in three line shapes:
        //
        //   dlfgSwapchain.cpp[cloneFakeBuffers] cloneFakeBuffers: ENTRY - width=... bufferCount=...
        //   generic.cpp[manageVRAM] vram free [sl.dlss_g ...] - 'nv.sl.dlss_g.tex2d.fake-swapchain-buffer'
        //   generic.cpp[collectGarbage] Destroyed 0x...(nv.sl.dlss_g.tex2d.fake-swapchain-buffer)
        //
        // Note what is NOT usable: the matching "vram alloc" lines name the resource 'Unknown'
        // (Streamline names the texture only after the allocation), so allocations cannot be
        // attributed to the fake buffers by name. Only the releases can. The question is
        // therefore asked the other way round and answered honestly:
        //
        //   after the LAST cloneFakeBuffers, was any fake-swapchain-buffer released again?
        //
        // No release within SwapchainVerdictDelayMs = the buffers are still there = the early
        // eOn did what it was meant to do. A release = they were handed back and frame
        // generation has no buffers to present into.
        //
        // Streamline creates, frees and re-creates these buffers in a burst while the game
        // settles on its swapchain (the free of generation N is followed immediately by the
        // clone of generation N+1). Counting frees globally would call that a release; timing
        // them against the LAST clone does not. That distinction is the whole point.
        //
        std::mutex slWatchMutex;
        uint64_t   cloneEntries          = 0;
        uint64_t   fakeBufferReleases    = 0;   // over the whole process
        uint64_t   releasesSinceClone    = 0;   // since the last cloneFakeBuffers: ENTRY
        uint64_t   allocsSinceClone      = 0;   // sl.dlss_g VRAM allocations since that clone
        uint64_t   swapchainsCreated     = 0;
        uint64_t   firstCloneTick        = 0;
        uint64_t   lastCloneTick         = 0;
        uint64_t   lastReleaseTick       = 0;
        std::string lastCloneLine;
        bool       swapchainVerdictWritten = false;
        // The lock-free front door for the flag above. MaybeWriteSwapchainVerdict is called
        // once per SL log line AND once per two-second report, and after the verdict is out
        // every one of those calls used to take slWatchMutex only to read a bool that can
        // never change again. Same semantics, no contention: the mutex still owns the
        // decision (the store below happens under it), this only answers "already done?".
        std::atomic<bool> swapchainVerdictDone{ false };
        uint64_t   configureTick           = 0;

        bool Contains(std::string_view haystack, std::string_view needle)
        {
            return haystack.find(needle) != std::string_view::npos;
        }

        // Writes the one-off verdict when it is due. Called both from the SL log observation
        // (which is where the ticks come from) and from the two-second report, so a silent SL
        // log cannot swallow the line.
        void MaybeWriteSwapchainVerdict(uint64_t now)
        {
            // Before the lock, on purpose: see swapchainVerdictDone.
            if (swapchainVerdictDone.load(std::memory_order_relaxed)) return;

            std::string verdict;
            std::string detail;
            std::string cloneLine;
            bool        silence = false;

            {
                std::lock_guard<std::mutex> lock(slWatchMutex);
                if (swapchainVerdictWritten) return;

                if (cloneEntries == 0) {
                    if (configureTick == 0 || now - configureTick < SwapchainSilenceMs) return;
                    swapchainVerdictWritten = true;
                    swapchainVerdictDone.store(true, std::memory_order_relaxed);
                    silence = true;
                }
                else {
                    if (now - lastCloneTick < SwapchainVerdictDelayMs) return;
                    swapchainVerdictWritten = true;
                    swapchainVerdictDone.store(true, std::memory_order_relaxed);

                    const bool retained = (releasesSinceClone == 0);
                    verdict = retained ? "RETAINED" : "RELEASED AGAIN";
                    detail  = std::format("{} cloneFakeBuffers: ENTRY line(s) and {} swap-chain creation(s) seen; "
                                          "{} fake-swapchain-buffer release(s) in total, {} of them after the LAST "
                                          "clone ({} ms ago); {} sl.dlss_g VRAM allocation(s) followed that clone",
                        cloneEntries, swapchainsCreated, fakeBufferReleases, releasesSinceClone,
                        now - lastCloneTick, allocsSinceClone);
                    cloneLine = lastCloneLine;
                }
            }

            if (silence) {
                LogDlssg(std::format("FG swapchain buffers: NO VERDICT - not one \"cloneFakeBuffers\" or "
                                     "\"fake-swapchain-buffer\" line arrived through Streamline's log callback in the "
                                     "first {} s. Either the game never created a swapchain through the SL proxy, or "
                                     "SL's log level is not verbose enough to say. This is a measurement gap, not a "
                                     "result.", SwapchainSilenceMs / 1000));
                return;
            }

            LogDlssg(std::format("FG swapchain buffers: {} ({})", verdict, detail));
            if (!cloneLine.empty())
                LogDlssg(std::format("  last clone was: {}", cloneLine));

            if (verdict == "RETAINED") {
                LogDlssg("  => Streamline allocated the frame-generation buffers and did NOT hand them back. DLSS-G was "
                         "on when the swapchain was built, which is exactly what the early slDLSSGSetOptions is for. If "
                         "FRAMES PRESENTED still stays at 1 from here on, the ordering hypothesis is REFUTED and the "
                         "cause lies elsewhere.");
            }
            else {
                LogDlssg("  => the buffers were released again after the last clone. Streamline decided frame generation "
                         "is off at swapchain build time. If [DLSSG] EarlyEnable was true and the EARLY "
                         "slDLSSGSetOptions returned eOk above, then eOn alone is not what that decision is made on.");
            }
        }

        // The observation itself. Runs on Streamline's threads, once per SL log line, so it
        // does nothing but a handful of substring searches on the common path.
        void ObserveSlLine(std::string_view message)
        {
            const bool clone   = Contains(message, "cloneFakeBuffers: ENTRY");
            const bool fake    = Contains(message, "fake-swapchain-buffer");
            const bool created = Contains(message, "Created swap-chain");
            const bool alloc   = Contains(message, "vram alloc [sl.dlss_g");

            const uint64_t now = GetTickCount64();

            if (clone || fake || created || alloc) {
                std::lock_guard<std::mutex> lock(slWatchMutex);

                if (created) ++swapchainsCreated;

                if (clone) {
                    ++cloneEntries;
                    lastCloneTick      = now;
                    if (firstCloneTick == 0) firstCloneTick = now;
                    releasesSinceClone = 0;
                    allocsSinceClone   = 0;
                    lastCloneLine.assign(message);
                }
                else if (alloc) {
                    ++allocsSinceClone;
                }
                else if (fake && (Contains(message, "vram free") || Contains(message, "Destroyed"))) {
                    ++fakeBufferReleases;
                    ++releasesSinceClone;
                    lastReleaseTick = now;
                }
            }

            MaybeWriteSwapchainVerdict(now);
        }

        //
        // ------------------------------------------------------------------------ Reflex
        //
        // NVIDIA makes Reflex a precondition of DLSS-G: without it the DLSS-G state reports
        // eFailReflexNotDetectedAtRuntime and the frame pacer has no latency budget to work
        // with. The Reflex plugin has been loaded since P2c but was never called.
        //
        // What we can drive honestly from an NGX EvaluateFeature hook is limited, and the
        // limits are logged once instead of being papered over with invented timestamps.
        //

        const char* ReflexModeName(sl::ReflexMode mode)
        {
            switch (mode) {
                case sl::ReflexMode::eOff:                return "eOff";
                case sl::ReflexMode::eLowLatency:         return "eLowLatency";
                case sl::ReflexMode::eLowLatencyWithBoost: return "eLowLatencyWithBoost";
                default:                                  return "<unknown>";
            }
        }

        // eLowLatency is the mode NVIDIA's own DLSS-G samples use; "boost" additionally
        // holds the GPU clocks up whenever the GPU is not the bottleneck - a little less
        // latency for more power and heat, so it is opt-in ([DLSSG] ReflexBoost).
        sl::ReflexMode DesiredReflexMode()
        {
            if (!reflexRequested.load(std::memory_order_relaxed)) return sl::ReflexMode::eOff;
            return reflexBoostRequested.load(std::memory_order_relaxed)
                 ? sl::ReflexMode::eLowLatencyWithBoost
                 : sl::ReflexMode::eLowLatency;
        }

        //
        // ---------------------------------------- the frame limiter counts PRESENTS, not frames
        //
        // Measured: with ReflexFpsLimit set so that frameLimitUs came out at 8771 us (~114
        // fps), the independently counted evaluate rate - the REALLY RENDERED frames, our own
        // number, nothing Streamline reports - sat at a rock steady 49.0-49.7 per second with
        // 2x frame generation on. That is ~114/2 minus the usual overhead. With the limit back
        // at 0 the same session rendered 53-67 per second, freely fluctuating. So sl.reflex
        // paces every PRESENT, and sl.dlss_g presents (numFramesToGenerate + 1) times per
        // rendered frame: the interval the user asked for has to be divided by exactly that
        // count before it goes to sl.reflex. OptiScaler's DLSS-G backend does the same thing
        // (it divides its limit interval by numFramesToGenerate + 1).
        //
        // reflexFrameLimitUs itself is left alone: the INI value, the overlay slider and
        // GetStatus() all keep meaning the PRESENTED rate - the rate on screen, which is the one
        // a user sets a cap for. On this path the division is what makes that true; under frame
        // generation our own pacer holds the same number from the other side, by MULTIPLYING its
        // interval by the presents per rendered frame (Addendum 23, see the pacer section below).
        //

        // How many presents one rendered frame turns into.
        //
        // Gated on frameGenerationRequested rather than on dlssgOnAccepted on purpose: the
        // request flips the instant the overlay is used, while "accepted" only catches up on
        // the next options call. Being early here makes the effective interval SHORTER than
        // the presents need, i.e. the cap goes soft for a frame or two; being late would pace
        // renders at half the requested rate - the very defect this fixes.
        uint32_t ReflexPresentsPerFrame()
        {
            if (!frameGenerationRequested.load(std::memory_order_relaxed)) return 1u;
            return DesiredGenerateCount() + 1u;
        }

        //
        // ------------------------------------------------- our own frame limiter (Addendum 23)
        //
        // WHY sl.reflex's limiter cannot hold the cap under frame generation, measured over one
        // instrumented session (Addendum 23.2): with ANY frameLimitUs > 0 the frame-start
        // slReflexSleep blocks 13-16.6 ms per frame REGARDLESS of the value - a 240 fps cap
        // (which would allow 480 presents/s) paced to ~83 presents/s just like a 111 fps one,
        // and the block crept upwards over seconds like an integrating controller while the GPU
        // fell to 70-85 %. With frameLimitUs = 0 everything is healthy. The division by the
        // presents per frame (the earlier fix) was necessary but does not touch this: the sleep
        // itself paces wrong. So under frame generation the driver limiter is switched OFF and
        // the cap is held here.
        //
        // WHAT it paces: the CLIENT presents, i.e. the frames the game really renders - that is
        // the only rate we can influence, because the generated frames are presented by
        // sl.dlss_g behind our back. Interval = user interval x presents per rendered frame, so
        // the cap keeps meaning PRESENTED fps: cap 240 with 2x FG waits out 8333 us per client
        // present (120 rendered, 240 on screen).
        //
        // THE MULTIPLIER IS GATED ON A PROVEN ATTACH, not on the request: peakPresentedSample -
        // the high-water mark of numFramesActuallyPresented that the 500 ms state poller feeds -
        // has to have reached 2 at least once this session, and the Streamline brake must not
        // have fired (slDisabled). Otherwise the multiplier is 1 and the cap is paced UNDIVIDED.
        // What that buys and what it costs:
        //
        //   * the cost is bounded and it is early: between the moment frame generation is
        //     requested and the moment the poller sees the first generated frame (0.5-2.5 s) the
        //     pacer holds the CLIENT presents at the full cap, so as soon as generation really
        //     starts the presented rate can reach up to multiplier x cap for the rest of that
        //     window.
        //   * what it avoids is unbounded: an FG request that never attaches - no driver support,
        //     DLSS-G stuck in an eFail state, the game's upscaler dropped so there is nothing to
        //     interpolate - used to halve the paced rate for the WHOLE session, and nothing in
        //     the frame rate said why. A couple of seconds of a soft cap is the cheaper error.
        //   * after slDisabled the gate closes again on the next present and the pacer holds the
        //     full cap, which is the honest interval when nobody is generating anything.
        //
        // KNOWN CAVEAT that survives the gate (KISS): once FG HAS attached, a later stretch in
        // which it is requested but not interpolating - fullscreen menus, an evaluate drought, a
        // paused DLSS-G - keeps the multiplier, so the visible rate halves to cap / multiplier for
        // as long as that lasts. peakPresentedSample is a high-water mark on purpose: following
        // the live interpolation state per frame would mean pacing off a value that lags the
        // poller and flip-flops. Switching FG off in menus is the user's lever.
        //
        // COST in the present path: one QPC read plus a few atomic loads per present when the
        // pacer is off, and when it is on one SetWaitableTimer + one wait + a 500 us spin (two
        // waits and 2 ms on a kernel without high-resolution timers - see PacerWaitUntil). No
        // lock, no engine call, no D3D call, no Streamline call. Everything below the wait
        // primitive is plain state owned by the present thread.
        //

        // Older Windows 10 SDKs do not carry the flag although the kernel does.
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

        // How much of the interval is spun out instead of slept away. A high-resolution
        // waitable timer is documented to the 100 ns tick but scheduled like any wait, so the
        // last stretch is the difference between "< 100 us off" and "one scheduler quantum off".
        constexpr int64_t PacerSpinUs = 500;

        // The same tail for a COARSE timer, which only exists on kernels that reject the
        // high-resolution flag. Such a timer never fires early but can fire up to a scheduler
        // tick late, so the request goes out one tick EARLY (PacerCoarseTickUs) and whatever is
        // left is re-armed rather than spun: 2 ms of spin is the price of not burning up to a
        // whole tick of CPU per frame. See PacerWaitUntil.
        constexpr int64_t PacerCoarseSpinUs = 2000;
        constexpr int64_t PacerCoarseTickUs = 16000;

        // Bound on the re-arm loop in PacerWaitUntil. A high-resolution timer uses exactly one
        // pass; the coarse path needs two in the normal case (the tick of lead, then the
        // remainder) and this leaves room for one more before it gives up and spins.
        constexpr int PacerMaxWaits = 4;

        // The wait primitive, created ONCE from Configure (CreateWaitableTimerExW takes the
        // loader path and a kernel object - neither belongs in a present). Null means the pacer
        // stands down entirely and the driver limiter keeps the cap, which is why every
        // activation check reads this handle.
        std::atomic<void*> pacerTimer{ nullptr };
        std::atomic<bool>  pacerTimerHighRes{ false };
        bool               pacerTimerCreated = false;   // Configure thread only

        // Present thread only, no synchronisation of any kind - see pacerOwnerThreadId, which is
        // what makes "the present thread" a single thread instead of an assumption.
        int64_t  pacerNextDeadline = 0;   // QPC of the deadline of the NEXT client present
        uint32_t pacerIntervalUs   = 0;   // the interval this deadline series was built on
        bool     pacerEngaged      = false;

        // The thread that owns the three values above, pacerPlannedWaitMs up in the heartbeat
        // section and the timer's due time. Claimed by the first present that reaches
        // PaceOwnFrameLimit and never given back - the same pattern
        // and the same reason as timingOwnerThreadId (a second hooked swapchain brings a second
        // present thread). Atomic although only the owner writes it, because the READER can be a
        // foreign thread and that is exactly the race this closes.
        std::atomic<uint32_t> pacerOwnerThreadId{ 0 };
        std::atomic<bool>     pacerForeignThreadLogged{ false };

        // The multiplier OwnPacerIntervalUs applies, i.e. how many presents one paced client
        // present really turns into ON SCREEN. ReflexPresentsPerFrame answers what was REQUESTED;
        // this answers what is happening, and the difference is deliberate - see "THE MULTIPLIER
        // IS GATED ON A PROVEN ATTACH" above. Three relaxed loads.
        uint32_t OwnPacerMultiplier()
        {
            const uint32_t presents = ReflexPresentsPerFrame();
            if (presents <= 1) return 1;                                   // FG not even requested
            if (slDisabled.load(std::memory_order_relaxed)) return 1;      // nothing is generating
            // The high-water mark of numFramesActuallyPresented: >= 2 means frame generation
            // really attached at least once this session. 0 = not polled yet, 1 = polled and
            // never generating - both pace the cap undivided.
            if (peakPresentedSample.load(std::memory_order_relaxed) < 2) return 1;
            return presents;
        }

        // The interval the own pacer enforces, or 0 when it is not the one holding the cap.
        // Cheap enough to call per frame: a handful of relaxed loads and a multiply.
        uint32_t OwnPacerIntervalUs(uint32_t userLimitUs)
        {
            if (userLimitUs == 0) return 0;
            if (!ownFgLimiter.load(std::memory_order_relaxed)) return 0;
            // No present-path submission means no site to pace from (legacy A/B run).
            if (!submitFromPresent.load(std::memory_order_relaxed)) return 0;
            if (!pacerTimer.load(std::memory_order_acquire)) return 0;
            // Covers frameGenerationRequested as well - the helper returns 1 without it. The
            // pacer only takes the cap over from the driver limiter while frame generation is
            // REQUESTED; whether it has attached decides the multiplier, not the ownership,
            // because the driver limiter is the thing measured to block 13-16.6 ms per frame the
            // moment DLSS-G is in the chain at all.
            const uint32_t presents = ReflexPresentsPerFrame();
            if (presents <= 1) return 0;
            // 1e6 us (1 fps) x 6 presents is 6e6 - nowhere near the 32-bit range.
            return userLimitUs * OwnPacerMultiplier();
        }

        // Called from Configure ONLY.
        void CreatePacerTimer()
        {
            if (pacerTimerCreated) return;
            pacerTimerCreated = true;

            HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr,
                                                  CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                                  TIMER_ALL_ACCESS);
            bool highRes = timer != nullptr;

            if (!timer) {
                // Pre-1803 kernels reject the flag with ERROR_INVALID_PARAMETER. A coarse timer
                // still beats no cap at all, but it is worth being precise about what it costs.
                const DWORD error = GetLastError();
                timer = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
                LogDlssg(std::format("own FG limiter: CREATE_WAITABLE_TIMER_HIGH_RESOLUTION was rejected "
                                     "(GetLastError = {}) - falling back to a normal waitable timer{}. Such a timer "
                                     "fires on a scheduler tick and never early, so the wait is requested one tick "
                                     "({} us) ahead, re-armed once and then spun out for at most {} us. What the spin "
                                     "tail CANNOT absorb is a wait that comes back LATE: the cap may undershoot by up "
                                     "to one scheduler tick per frame on such a kernel.",
                    error, timer ? "" : ", and that failed too", PacerCoarseTickUs, PacerCoarseSpinUs));
            }

            if (!timer) {
                LogDlssg(std::format("own FG limiter DISABLED: no waitable timer could be created "
                                     "(GetLastError = {}). [DLSSG] ReflexFpsLimit falls back to sl.reflex's own "
                                     "limiter for this session - which is the limiter Addendum 23 measured as "
                                     "blocking 13-16.6 ms per frame under frame generation.", GetLastError()));
                return;
            }

            pacerTimerHighRes.store(highRes, std::memory_order_relaxed);
            // Release, so a present that sees the handle also sees the flag above it.
            pacerTimer.store(timer, std::memory_order_release);
        }

        // The mid-session fail-closed exit, the exact mirror of what CreatePacerTimer does when no
        // timer can be made: the handle goes to null, which closes the gate in OwnPacerIntervalUs,
        // so the pacer disengages on the next present and ApplyReflexOptions sends the DIVIDED
        // driver limit again (the effective limit moves off 0, so its own change test triggers
        // that re-send by itself). Idempotent - the exchange decides who logs and who closes.
        void DisablePacerTimer(std::string_view reason)
        {
            void* timer = pacerTimer.exchange(nullptr, std::memory_order_acq_rel);
            if (!timer) return;

            LogDlssg(std::format("own FG limiter DISABLED mid-session: {}. [DLSSG] ReflexFpsLimit goes back to "
                                 "sl.reflex's own limiter from the next frame on - the limiter Addendum 23 measured "
                                 "blocking 13-16.6 ms per frame under frame generation. Logged once; the pacer does "
                                 "not try this timer again.", reason));

            CloseHandle(static_cast<HANDLE>(timer));
        }

        // Waits until `deadline` (QPC). Timer first, then a short spin - see PacerSpinUs and, for
        // the coarse fallback, PacerCoarseSpinUs / PacerCoarseTickUs.
        void PacerWaitUntil(int64_t deadline)
        {
            const HANDLE timer   = static_cast<HANDLE>(pacerTimer.load(std::memory_order_relaxed));
            const bool   highRes = pacerTimerHighRes.load(std::memory_order_relaxed);

            const int64_t spinQpc = (highRes ? PacerSpinUs : PacerCoarseSpinUs) * QpcFrequency / 1000000;
            // A coarse timer fires on a scheduler tick boundary, i.e. at or AFTER the requested
            // time, so the first request is placed a tick early. Only the first: once that lead
            // has been consumed the remainder is aimed straight at the spin tail.
            const int64_t leadQpc = highRes ? 0 : PacerCoarseTickUs * QpcFrequency / 1000000;

            for (int pass = 0; timer && pass < PacerMaxWaits; ++pass) {
                const int64_t now        = QpcNow();
                const int64_t sleepUntil = deadline - spinQpc - (pass == 0 ? leadQpc : 0);
                if (sleepUntil <= now) break;

                // Negative duetime = relative, in 100 ns units.
                const int64_t hundredNs = (sleepUntil - now) * 10000000ll / QpcFrequency;
                if (hundredNs <= 0) break;

                LARGE_INTEGER due{};
                due.QuadPart = -hundredNs;
                if (!SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) {
                    // NOT the spin: falling through to the tail here would busy-spin a whole
                    // frame interval on the present thread, every frame, for the rest of the
                    // session - far worse than the missed cap. So the pacer stands down for
                    // good and hands the cap back, and this present does not wait at all.
                    DisablePacerTimer(std::format("SetWaitableTimer failed (GetLastError = {})", GetLastError()));
                    return;
                }

                // Bounded, never INFINITE: a wait that does not come back would hang the
                // present thread, and a missed cap is the cheaper failure.
                const DWORD timeoutMs = static_cast<DWORD>(hundredNs / 10000ll) + 2;
                WaitForSingleObject(timer, timeoutMs);

                // One pass is all a high-resolution timer needs; the coarse one comes back
                // somewhere inside its tick and re-arms for whatever is left.
                if (highRes) break;
            }

            // The tail. Bounded by the deadline itself, so a timer that overslept costs
            // nothing here.
            while (QpcNow() < deadline)
                _mm_pause();
        }

        // One line per STATE CHANGE, never per frame - the same contract the
        // slReflexSetOptions lines follow. The attach gate needs no line of its own: flipping it
        // changes the interval, and a changed interval is a RE-SYNC by definition.
        void LogPacerEngaged(bool wasEngaged, uint32_t intervalUs, uint32_t userLimitUs, uint32_t multiplier)
        {
            const bool highRes  = pacerTimerHighRes.load(std::memory_order_relaxed);
            const bool attached = multiplier > 1;

            LogDlssg(std::format("own FG limiter {} (interval {} us, cap {} fps, {} present(s) per rendered frame -> "
                                 "{} fps rendered) - frame generation is {}. sl.reflex gets frameLimitUs 0 from here "
                                 "on. The wait happens at the start of every client present, with a {} waitable timer "
                                 "plus a {} us spin tail; the frame's slReflexSleep stays where it was verified, "
                                 "after the Present.{}",
                wasEngaged ? "RE-SYNCED" : "ENGAGED",
                intervalUs, 1000000u / userLimitUs, multiplier, 1000000u / intervalUs,
                attached ? "ATTACHED (numFramesActuallyPresented reached 2), so the cap counts PRESENTED frames"
                         : "requested but NOT attached yet, so the cap is paced UNDIVIDED and counts client presents",
                highRes ? "high-resolution" : "coarse",
                highRes ? PacerSpinUs : PacerCoarseSpinUs,
                attached ? ""
                         : " Until the state poller sees the first generated frame (0.5-2.5 s) the presented rate can "
                           "therefore reach the multiplier above the cap; a session paced at half rate because frame "
                           "generation never attached is the worse of the two errors, so this is the deliberate one."));
        }

        void LogPacerDisengaged()
        {
            LogDlssg("own FG limiter DISENGAGED - the cap is back with sl.reflex, or gone. Reason: frame generation "
                     "stopped multiplying the presents, the limit was removed, or [DLSSG] OwnFgLimiter is off.");
        }

        // The FIRST thing every present does (see the call site in SubmitFromPresent), so both
        // the real-frame branch and the marker-only branch are paced. [FG-time]: the wait shows
        // up as pace[N] and, because t0 is taken before this runs, inside "submit" as well.
        void PaceOwnFrameLimit()
        {
            // The owner check comes FIRST, before a single piece of state is touched - the same
            // pattern and the same reason as NoteTimingFrame: a second hooked swapchain
            // presenting on its own thread would otherwise interleave two deadline series into
            // one, and both threads would wait on the same timer handle whose due time the other
            // one had just overwritten.
            const uint32_t thisThread = GetCurrentThreadId();
            const uint32_t owner      = pacerOwnerThreadId.load(std::memory_order_relaxed);
            if (owner == 0) {
                pacerOwnerThreadId.store(thisThread, std::memory_order_relaxed);
            }
            else if (owner != thisThread) {
                if (!pacerForeignThreadLogged.exchange(true, std::memory_order_relaxed))
                    LogDlssg(std::format("own FG limiter: second present thread {} observed - its presents are NOT "
                                         "paced. The cap keeps describing thread {}, the one that took the first "
                                         "present; one deadline series and one timer cannot serve two present "
                                         "streams. Logged once.", thisThread, owner));
                return;
            }

            const uint32_t userLimitUs = reflexFrameLimitUs.load(std::memory_order_relaxed);
            const uint32_t intervalUs  = OwnPacerIntervalUs(userLimitUs);

            // Cleared on EVERY path through this function, so the heartbeat can never subtract a
            // wait from a frame that did not wait - see HeartbeatNotePresent.
            pacerPlannedWaitMs = 0;

            if (intervalUs == 0) {
                if (pacerEngaged) {
                    pacerEngaged      = false;
                    pacerIntervalUs   = 0;
                    pacerNextDeadline = 0;
                    LogPacerDisengaged();
                }
                return;
            }

            const int64_t now         = QpcNow();
            const int64_t intervalQpc = static_cast<int64_t>(intervalUs) * QpcFrequency / 1000000;

            // Engage or re-sync. A changed interval (cap edited, FG toggled, multiplier moved)
            // invalidates the whole deadline series, and carrying the old one over would either
            // burst or stall for one frame.
            if (!pacerEngaged || intervalUs != pacerIntervalUs) {
                const bool wasEngaged = pacerEngaged;
                pacerEngaged      = true;
                pacerIntervalUs   = intervalUs;
                pacerNextDeadline = now + intervalQpc;
                LogPacerEngaged(wasEngaged, intervalUs, userLimitUs, OwnPacerMultiplier());
                return;
            }

            // Late. NO catch-up: after a hitch the missed frames are gone, and paying them back
            // as a burst is exactly the stutter the cap is supposed to prevent.
            if (now >= pacerNextDeadline) {
                pacerNextDeadline = now + intervalQpc;
                return;
            }

            // What the heartbeat has to discount. The PLANNED wait, not the measured one: it
            // costs nothing (the deadline and `now` are both already here), and the difference -
            // the timer's overshoot past the deadline - is real lateness that the heartbeat may
            // keep. Not read from the TsPace series because that one only exists while [DLSSG]
            // PresentTimingLog is on.
            pacerPlannedWaitMs = QpcDeltaUs(now, pacerNextDeadline) / 1000;

            {
                TimingScope paceTiming(TsPace);
                PacerWaitUntil(pacerNextDeadline);
            }

            // The one case in which the wait above did NOT happen: it found the timer unarmable
            // and stood the pacer down for good. Nothing may be discounted from a present that
            // never waited, so the planned figure is taken back.
            if (!pacerTimer.load(std::memory_order_relaxed)) pacerPlannedWaitMs = 0;

            // Absolute, not "now + interval": the deadline series is what keeps the average rate
            // exact instead of drifting by the wait error of every single frame.
            pacerNextDeadline += intervalQpc;
        }

        // The frameLimitUs that actually goes into ReflexOptions.
        uint32_t EffectiveReflexLimitUs(uint32_t userLimitUs)
        {
            if (userLimitUs == 0) return 0;                 // no limit stays no limit
            // Our own pacer holds the cap - the driver limiter has to be OFF, not merely
            // generous, because it blocks whatever value it is given (Addendum 23).
            if (OwnPacerIntervalUs(userLimitUs) != 0) return 0;
            const uint32_t presents = ReflexPresentsPerFrame();
            if (presents <= 1) return userLimitUs;
            // The floor matters: a 0 would read as "limiter off" and silently drop the cap
            // the user set. 500 fps x 6 presents is still 333 us, so this is a guard against
            // a future clamp change, not against today's values.
            return std::max(1u, userLimitUs / presents);
        }

        void ApplyReflexOptions()
        {
            if (!Sl.ReflexSetOptions) return;

            const sl::ReflexMode mode  = DesiredReflexMode();
            // The limiter is documented as independent of the mode (sl_reflex.h: "can even
            // be used with mode == ReflexMode::eOff"), so it survives a Reflex-off toggle.
            const uint32_t userLimitUs = reflexFrameLimitUs.load(std::memory_order_relaxed);
            const uint32_t presents    = ReflexPresentsPerFrame();
            const uint32_t limitUs     = EffectiveReflexLimitUs(userLimitUs);

            // Nothing wanted and nothing ever sent: stay away from the plugin entirely.
            if (appliedReflexMode < 0 && mode == sl::ReflexMode::eOff && limitUs == 0) return;
            // Compared against the EFFECTIVE value, never against the user's: an FG toggle or
            // a FramesToGenerate change leaves reflexFrameLimitUs untouched and changes only
            // the number of presents it is divided by. Comparing the user value would swallow
            // exactly that re-send, and the limiter would stay paced for the old multiplier.
            if (appliedReflexMode == static_cast<int>(mode) && appliedReflexLimitUs == limitUs) return;

            sl::ReflexOptions options{};
            options.mode                 = mode;
            // We do not own the game's marker placement (see the gap list below), so telling
            // Reflex to optimise based on our markers would be optimising on bad data.
            options.useMarkersToOptimize = false;
            options.virtualKey           = 0;   // no latency-ping hot key
            options.frameLimitUs         = limitUs;
            options.idThread             = 0;

            // Both numbers are named in the line, because they differ under frame generation
            // and a log that showed only one of them is what hid the halved render rate.
            std::string capNote;
            if (userLimitUs != 0) {
                const uint32_t userFps  = 1000000u / userLimitUs;
                const uint32_t pacerUs  = OwnPacerIntervalUs(userLimitUs);
                if (pacerUs != 0)
                    capNote = std::format(" (frameLimitUs is 0 ON PURPOSE: the {} fps cap is held by our own pacer at "
                                          "{} us per client present, i.e. the interval x{} - the multiplier stays 1 "
                                          "until frame generation has provably attached, and the cap counts PRESENTED "
                                          "frames from then on. sl.reflex's limiter blocks 13-16.6 ms per frame under "
                                          "frame generation whatever value it is given - Addendum 23)",
                                          userFps, pacerUs, OwnPacerMultiplier());
                else if (presents <= 1)
                    capNote = std::format(" (~{} fps cap; without frame generation presented == rendered, so this "
                                          "is the driver limiter doing exactly what the user asked for)", userFps);
                else
                    capNote = std::format(" (own pacer OFF - [DLSSG] OwnFgLimiter = false or SubmitFromPresent = "
                                          "false: the pre-Addendum-23 behaviour, user interval {} us divided by {} "
                                          "presents. LIMITATION of this fallback: the cap then means RENDERED fps "
                                          "again ({} rendered, {} presented) and sl.reflex will hold neither - it "
                                          "exists to reproduce the old measurement, not to be used)",
                                          userLimitUs, presents, userFps, userFps * presents);
            }

            const sl::Result result = Sl.ReflexSetOptions(options);
            LogDlssg(std::format("slReflexSetOptions(mode {}, useMarkersToOptimize false, virtualKey 0, "
                                 "frameLimitUs {}{}) = {} ({})", ReflexModeName(mode), limitUs, capNote,
                static_cast<int>(result), ResultName(result)));

            if (result == sl::Result::eOk) {
                appliedReflexMode    = static_cast<int>(mode);
                appliedReflexLimitUs = limitUs;
            }
        }

        // Addendum 20: OptiScaler initialises the Reflex plugin with mode = eOff right after
        // slSetD3DDevice, BEFORE the swapchain exists, and treats the result as an init
        // gate. Mirrored here so sl.reflex has a defined state when Streamline links the
        // swapchain to the command queue; ApplyReflexOptions still switches to eLowLatency
        // on the first real frame.
        std::atomic<bool> earlyReflexOffAttempted{ false };

        void EarlyReflexOff()
        {
            if (!reflexRequested.load(std::memory_order_relaxed)) return;
            if (earlyReflexOffAttempted.exchange(true)) return;
            if (!EnsureSlResolved()) return;
            EnsureFeatureFunctions();   // resolves Sl.ReflexSetOptions; its own result is
                                        // about slDLSSGSetOptions and does not matter here
            if (!Sl.ReflexSetOptions) return;

            sl::ReflexOptions options{};
            options.mode                 = sl::ReflexMode::eOff;
            options.useMarkersToOptimize = false;

            const sl::Result result = Sl.ReflexSetOptions(options);
            LogDlssg(std::format("slReflexSetOptions [EARLY, before swapchain creation] (mode eOff) = {} ({}) - the "
                                 "Reflex plugin now has a defined state when Streamline links the swapchain to the "
                                 "command queue; the working reference does exactly this. eLowLatency follows with "
                                 "the first frame.", static_cast<int>(result), ResultName(result)));
        }

        void LogReflexGaps()
        {
            if (reflexGapsLogged) return;
            reflexGapsLogged = true;

            const bool markers = presentMarkersRequested.load(std::memory_order_relaxed);

            LogDlssg("Reflex/PCL placement, and how honest it is:");
            if (markers) {
                LogDlssg("    ePresentStart / ePresentEnd - around the ORIGINAL Present of the proxy swapchain, with the");
                LogDlssg("      same frame token the tags and constants of that frame used ([DLSSG] PresentMarkers = true).");
                LogDlssg("      The DLSS-G guide requires this pair with frame indices matching the common constants, and");
                LogDlssg("      sl.dlss_g reads sl.param.latency.markerPresentFrame (Addendum 20).");
                LogDlssg("    slReflexSleep(frameToken)  - immediately AFTER the original Present, where OptiScaler's");
                LogDlssg("      working backend calls it, BUT only while sl.reflex gets no frameLimitUs. A driver limit");
                LogDlssg("      makes the sleep block instead of return, and a block behind the Present lets the render");
                LogDlssg("      thread run an evaluate ahead until the present markers name a frame sl.dlss_g is no longer");
                LogDlssg("      on; the sleep then moves to the start of the frame. Under frame generation our own pacer");
                LogDlssg("      holds the cap and sl.reflex gets 0, so the sleep stays here ([DLSSG] OwnFgLimiter). The");
                LogDlssg("      exact placement in use is logged whenever it changes.");
            }
            else {
                LogDlssg("    slReflexSleep(frameToken)  - called once per submission, BEFORE our own work. The correct");
                LogDlssg("      place is the very start of the CPU frame, before input sampling; we sit on the render thread");
                LogDlssg("      instead. This is an APPROXIMATION and it is the one thing here that can cost frame time.");
                LogDlssg("    ePresentStart / ePresentEnd - NOT set ([DLSSG] PresentMarkers = false, the pre-Addendum-20");
                LogDlssg("      behaviour, kept for the A/B comparison).");
            }
            LogDlssg("    eRenderSubmitStart / eRenderSubmitEnd - set around our per-frame work. That is genuinely inside");
            LogDlssg("      the frame's render submission, but it is a NARROWER window than the real one.");
            LogDlssg("  What is deliberately NOT set, because we have no honest timestamp for it (KNOWN GAPS):");
            LogDlssg("    eSimulationStart / eSimulationEnd - the game thread's simulation boundary is invisible from an");
            LogDlssg("      NGX render-thread callback. No fake marker is emitted for it. (The NativeDLSSG Steam proxy");
            LogDlssg("      fakes both at the render boundary and generates; kept in reserve, OptiScaler generates");
            LogDlssg("      without them.)");
            LogDlssg("    eInputSample / eTriggerFlash / eDeltaTCalculation - no source for any of them.");
            LogDlssg("  Set [DLSSG] EnableReflex = false to take this whole block out and compare.");
        }

        // Where the frame's single slReflexSleep last went: -1 nothing logged yet,
        // 0 after the Present (no limit anywhere), 1 at the start of the frame, 2 after the
        // Present with our own pacer holding the cap. Only ever touched from the per-frame
        // path, like reflexGapsLogged.
        int loggedSleepPlacement = -1;

        // limitUs is the EFFECTIVE driver limit, not the user's cap: it is the blocking sleep
        // that forces the move to the frame start, and with the own pacer engaged the driver
        // limit is 0, so the sleep can stay where the first working frame generation was
        // verified.
        void LogSleepPlacement(bool atFrameStart, uint32_t limitUs, uint32_t pacerIntervalUs)
        {
            const int placement = atFrameStart ? 1 : (pacerIntervalUs != 0 ? 2 : 0);
            if (placement == loggedSleepPlacement) return;
            loggedSleepPlacement = placement;

            if (placement == 2) {
                LogDlssg(std::format("slReflexSleep placement: own pacer active, driver limiter off, sleep stays "
                                     "after the Present (OnPresentCompleted). frameLimitUs is 0, so the sleep "
                                     "returns instead of blocking and cannot push the PCL present markers behind "
                                     "sl.dlss_g's presents; the {} us cap is waited out at the START of the present "
                                     "instead, before any Streamline call of this frame.", pacerIntervalUs));
                return;
            }

            if (!atFrameStart) {
                LogDlssg("slReflexSleep placement: AFTER the original Present (OnPresentCompleted), where OptiScaler's "
                         "working backend calls it. Without a frame limit the sleep returns immediately, so there it is "
                         "a pure companion of the present markers - and that is the placement the first working frame "
                         "generation was verified with.");
                return;
            }

            if (limitUs == 0) {
                LogDlssg("slReflexSleep placement: at the START of the frame (ReflexBeginFrame, before our own "
                         "submission) - [DLSSG] PresentMarkers is off, so there is no post-Present site to call it "
                         "from at all.");
                return;
            }

            LogDlssg(std::format("slReflexSleep placement: moved to the START of the frame (ReflexBeginFrame, before "
                                 "our own submission) because the Reflex FPS limiter is on ({} us effective, ~{} "
                                 "presents/s). "
                                 "With a limit the sleep really BLOCKS, and blocking behind the Present stalls the "
                                 "present thread while the render thread runs one evaluate ahead - the PCL present "
                                 "markers then carry a frame id one behind the frame sl.dlss_g is presenting, it "
                                 "answers \"sl.reflex must be enabled and active <n> != <n+1>\" and stops "
                                 "interpolating for seconds at a time. NVIDIA's Reflex guide puts the sleep at the "
                                 "frame start (simulation start) for exactly this reason. OnPresentCompleted keeps "
                                 "sending ePresentEnd but makes no second sleep.", limitUs, 1000000u / limitUs));
        }

        // Called with the ONE frame token of this EvaluateFeature. Returns silently when
        // Reflex is off or its entry points are missing.
        void ReflexBeginFrame(sl::FrameToken& token)
        {
            // Deliberately NOT gated on frameGenerationRequested (changed after the first
            // successful FG run): Reflex is a feature of its own, and the smoother feel of
            // the mod without frame generation comes exactly from this per-frame path. The
            // old gate meant the overlay's FG-off toggle silently took Reflex down with it.
            //
            // ApplyReflexOptions runs BEFORE the enabled check: it is the call that sends
            // eOff when the overlay switches Reflex off during play (the old early-out
            // left the driver latched in eLowLatency with the sleeps gone - exactly the
            // shape of the ~46 fps pacer suspect from Addendum 21.3), and the FPS limiter
            // it carries is documented to work with mode eOff.
            ApplyReflexOptions();
            if (!reflexRequested.load(std::memory_order_relaxed)) return;

            LogReflexGaps();

            // EXACTLY ONE slReflexSleep per frame - here or after the Present, never both.
            //
            //   markers off            - here, the old placement, so the A/B comparison stays
            //                            clean (there is no post-Present site then).
            //   markers on, no limit   - after the Present (OnPresentCompleted), where
            //                            OptiScaler calls it. The sleep returns immediately,
            //                            and that placement is verified working.
            //   markers on, limit set  - here. frameLimitUs > 0 makes the sleep BLOCK, and a
            //                            block behind the Present desynchronises the PCL
            //                            present markers from the frame sl.dlss_g presents
            //                            ("sl.reflex must be enabled and active <n> != <n+1>",
            //                            frame generation off for as long as it lasts). The
            //                            Reflex guide's own placement is the frame start.
            //
            // The decision hangs on the EFFECTIVE driver limit, not on the user's cap: with our
            // own pacer engaged sl.reflex gets 0, nothing blocks in here, and the sleep stays at
            // the reference-verified post-Present site (Addendum 23).
            const bool     markers   = presentMarkersRequested.load(std::memory_order_relaxed);
            const uint32_t userLimit = reflexFrameLimitUs.load(std::memory_order_relaxed);
            const uint32_t limitUs   = EffectiveReflexLimitUs(userLimit);
            const bool     sleepHere = !markers || limitUs > 0;

            LogSleepPlacement(sleepHere, limitUs, OwnPacerIntervalUs(userLimit));

            // Handed over as a flag rather than re-read after the Present: the overlay may
            // change the limit in between, and a second read could double the sleep or drop
            // it. One frame around a live toggle may still land on the "other" placement -
            // that is a single frame, not a lasting state.
            presentSleepOwed.store(!sleepHere, std::memory_order_release);

            if (sleepHere) {
                // [FG-time] sleep. With the limiter on this call really BLOCKS, which is
                // exactly what the series is here to show - a blocking sleep in front of the
                // forward and a returning one behind it are the same call with two costs.
                TimingScope sleepTiming(TsSleep);
                if (Sl.ReflexSleep) Sl.ReflexSleep(token);
            }
            if (renderSubmitMarkers.load(std::memory_order_relaxed))
                if (Sl.PclSetMarker) Sl.PclSetMarker(sl::PCLMarker::eRenderSubmitStart, token);
        }

        void ReflexEndFrame(sl::FrameToken& token)
        {
            if (!reflexRequested.load(std::memory_order_relaxed)) return;
            if (!renderSubmitMarkers.load(std::memory_order_relaxed)) return;
            if (Sl.PclSetMarker) Sl.PclSetMarker(sl::PCLMarker::eRenderSubmitEnd, token);
        }

        //
        // ------------------------------------------------------------------ state polling
        //
        // WHERE this runs matters more than what it reads.
        //
        // sl_dlss_g.h is explicit on two points:
        //   * numFramesActuallyPresented is "Number of frames presented since the last
        //     'slDLSSGGetState' call" - the call CONSUMES the counter, so a second reader
        //     anywhere in the process steals frames from the first and both see nonsense.
        //   * "It must call slDLSSGGetState on the present thread to retrieve the fence value"
        //     - the fence fields (and, by the same mechanism, the frame counter) are only
        //     filled in for the thread Streamline presents on.
        //
        // Both are satisfied here because this is the ONLY slDLSSGGetState call site in the
        // whole ASI and it sits inside the NVSDK_NGX_D3D12_EvaluateFeature detour, i.e. on the
        // game's render thread - the same thread Streamline's presentCommon runs on. The
        // thread ids are logged once so that can be checked rather than assumed.
        //
        // The QUERY (every 500 ms) and the REPORT (every 2 s) are deliberately separate. The
        // query is the measurement and has to keep its own cadence; the report only reads the
        // accumulated result. The handover goes through a mutex-guarded snapshot: today both
        // ends sit on the same thread, but the snapshot is the thing any other thread is
        // allowed to read, and nothing else may ever call slDLSSGGetState itself.
        //

        struct StateSnapshot
        {
            bool       everQueried      = false;
            uint32_t   samples          = 0;   // eOk queries since the last report
            uint32_t   failures         = 0;   // non-eOk queries since the last report
            sl::Result lastResult       = sl::Result::eOk;
            uint32_t   threadId         = 0;   // thread the last query was made from

            uint32_t   statusBits       = 0;
            uint32_t   presentedLast    = 0;   // numFramesActuallyPresented of the last sample
            uint64_t   presentedSum     = 0;   // sum over all samples since the last report
            uint32_t   presentedPeak    = 0;   // largest single sample since the last report
            uint32_t   minWidthOrHeight = 0;
            uint32_t   generateMax      = 0;
            uint64_t   vramBytes        = 0;
            bool       vsyncSupport     = false;
            bool       dynamicMfg       = false;
            uintptr_t  fence            = 0;
            uint64_t   fenceValue       = 0;
        };

        std::mutex    stateMutex;
        StateSnapshot sharedState;

        std::string DescribePresented(const StateSnapshot& snap, uint64_t previousSum, bool havePrevious, uint64_t maxPeak)
        {
            std::string delta = "first read";
            if (havePrevious) {
                if (snap.presentedSum > previousSum)      delta = std::format("+{}", snap.presentedSum - previousSum);
                else if (snap.presentedSum < previousSum) delta = std::format("-{}", previousSum - snap.presentedSum);
                else                                      delta = "unchanged";
            }

            // One sample covers 500 ms. Without generation DLSS-G's present path reports 0 or
            // 1; with generation running it has to report roughly half the on-screen frame
            // rate per sample, i.e. a two-digit number at 60 fps.
            const char* verdict = (snap.presentedPeak >= 2)
                ? "  <<<<< DLSS-G's present path IS pushing more than one frame per sample >>>>>"
                : "  <<<<< still <=1 per sample - NOTHING generated >>>>>";

            return std::format("FRAMES PRESENTED {} over {} sample(s) (peak {} per {} ms sample, last sample {}, "
                               "{} vs previous report, all-time peak {}){}",
                snap.presentedSum, snap.samples, snap.presentedPeak, StateSampleIntervalMs, snap.presentedLast,
                havePrevious ? delta : std::string("first read"), maxPeak, verdict);
        }

        std::string DescribeState(const StateSnapshot& snap)
        {
            return std::format("status {} | maxGenerate {} | minWidthOrHeight {} | "
                               "estimated VRAM {} bytes ({} MB) | vsyncSupportAvailable {} | dynamicMFGSupported {} | "
                               "inputsFence 0x{:016x} value {} | queried from thread {}",
                DescribeDlssgStatus(static_cast<sl::DLSSGStatus>(snap.statusBits)),
                snap.generateMax, snap.minWidthOrHeight,
                snap.vramBytes, snap.vramBytes / (1024 * 1024),
                snap.vsyncSupport ? "yes" : "no",
                snap.dynamicMfg   ? "yes" : "no",
                snap.fence, snap.fenceValue, snap.threadId);
        }

        // One line, once, 30 s after DLSS-G was switched on. Everything the user needs to
        // decide "is it generating" without reading Streamline's own log.
        void WriteVerdict(uint64_t now)
        {
            if (verdictWritten) return;
            if (dlssgOnTick == 0) return;
            if (now - dlssgOnTick < VerdictDelayMs) return;
            if (statePolls == 0) return;

            verdictWritten = true;

            // Corrected after the first successful FG run (Addendum 21): in 2x mode
            // numFramesActuallyPresented reads as 2 per query - one real plus one generated
            // frame per present cycle - NOT as a per-interval sum. 2 IS generation. The old
            // verdict additionally demanded VRAM > 0 and called a working run "NOT
            // generating"; the estimate is only filled with [DLSSG] RequestVramEstimate and
            // its absence is by design.
            const bool presenting  = maxPresentedCount >= 2;
            const bool vramClaimed = maxVramBytes > 0;

            if (presenting) {
                LogDlssg(std::format("FG VERDICT: generating - numFramesActuallyPresented reached {} per query "
                                     "(2 = one real + one generated frame per present, i.e. 2x mode).{} Cross-check: "
                                     "the FPS overlay should show roughly double the \"real rendered frames/s\" line.",
                    maxPresentedCount,
                    vramClaimed
                        ? std::format(" DLSS-G claims {} MB of VRAM.", maxVramBytes / (1024 * 1024))
                        : " The VRAM estimate is 0 because [DLSSG] RequestVramEstimate is off - by design, not a "
                          "failure."));
                return;
            }

            std::string reason = std::format(
                "numFramesActuallyPresented stayed at {} (a generating 2x run reads 2 = one real + one generated "
                "frame per present)", maxPresentedCount);

            if (lastStatusBits != 0)
                reason += std::format("; last status was {}", DescribeDlssgStatus(static_cast<sl::DLSSGStatus>(lastStatusBits)));

            LogDlssg(std::format("FG VERDICT: NOT generating ({}). The number to watch is FRAMES PRESENTED at the front "
                                 "of every state line - it has to climb well above 1. Check the [BoR][SL-log] lines: "
                                 "\"missing common constants\" means our tags/constants sit on a different frame index "
                                 "than the present path reads (try [DLSSG] FrameTokenMode), and any complaint about a "
                                 "missing required tag means one of Depth / MotionVectors / HUDLessColor / "
                                 "UIColorAndAlpha did not arrive (see [DLSSG] TagHudLess and HudLessAfterEvaluate).",
                reason));
        }

        // The one-off note that names the threads. Written on the very first query, because
        // that is the moment the "is this the present thread?" question becomes answerable.
        void LogQueryThreadOnce(uint32_t queryThreadId)
        {
            if (stateThreadNoteWritten) return;
            stateThreadNoteWritten = true;

            const uint32_t evalThreadId = evaluateThreadId.load(std::memory_order_relaxed);

            LogDlssg(std::format("slDLSSGGetState is queried from inside the NVSDK_NGX_D3D12_EvaluateFeature detour, "
                                 "i.e. from the GAME's render thread (thread {}), every {} ms. EvaluateFeature itself "
                                 "runs on thread {} - {}.",
                queryThreadId, StateSampleIntervalMs, evalThreadId,
                queryThreadId == evalThreadId
                    ? "the same thread, as expected"
                    : "DIFFERENT threads, which should not be possible from this call site"));
            LogDlssg("  This is the ONLY slDLSSGGetState call site in the ASI. That matters twice over:");
            LogDlssg("    sl_dlss_g.h documents numFramesActuallyPresented as \"Number of frames presented since the last");
            LogDlssg("      'slDLSSGGetState' call\" - the call CONSUMES the counter, so a second reader would steal");
            LogDlssg("      frames from the first and both would report nonsense.");
            LogDlssg("    sl_dlss_g.h also says \"It must call slDLSSGGetState on the present thread\" - only there are the");
            LogDlssg("      fence fields (and the counter behind them) filled in at all.");
            LogDlssg(std::format("  HOW TO CHECK: Streamline prints the thread its own presentCommon runs on in the "
                                 "[BoR][SL-log] lines. If that thread id is {}, this query IS on the present thread and "
                                 "every number below can be taken at face value. If it is a different id, the numbers "
                                 "below are meaningless and that - not the values themselves - is the finding.",
                queryThreadId));
        }

        // The measurement. Runs on the game's render thread, at its own 500 ms cadence,
        // independent of when a line is due. Writes nothing but the snapshot.
        void SampleState(uint64_t now)
        {
            if (now - lastStateSampleTick < StateSampleIntervalMs) return;
            if (slDisabled.load(std::memory_order_relaxed)) return;
            if (!EnsureFeatureFunctions() || !Sl.DlssgGetState) return;

            lastStateSampleTick = now;

            const uint32_t queryThreadId = GetCurrentThreadId();
            LogQueryThreadOnce(queryThreadId);

            sl::DLSSGState state{};
            const sl::ViewportHandle viewport(ViewportId);
            const sl::Result result = Sl.DlssgGetState(viewport, state, nullptr);

            std::lock_guard<std::mutex> lock(stateMutex);

            sharedState.everQueried = true;
            sharedState.lastResult  = result;
            sharedState.threadId    = queryThreadId;

            if (result != sl::Result::eOk) {
                ++sharedState.failures;
                return;
            }

            ++sharedState.samples;
            // Mirrored for the options path: it clamps numFramesToGenerate against this
            // without taking the state lock.
            generateMaxSeen.store(state.numFramesToGenerateMax, std::memory_order_relaxed);
            sharedState.statusBits       = static_cast<uint32_t>(state.status);
            // Lock-free mirror for the FG heartbeat, which runs on this same thread but must
            // not take the state lock in the per-present path.
            statusBitsSeen.store(static_cast<uint32_t>(state.status), std::memory_order_relaxed);
            sharedState.presentedLast    = state.numFramesActuallyPresented;
            // Second lock-free mirror for the FG heartbeat: the per-present path aggregates
            // min/max of this over its second and can therefore say whether DLSS-G actually
            // stopped generating in that second, which the present count alone cannot.
            lastPresentedSample.store(state.numFramesActuallyPresented, std::memory_order_relaxed);
            // Third mirror, never reset: the self-kick asks whether generation was EVER seen.
            if (state.numFramesActuallyPresented > peakPresentedSample.load(std::memory_order_relaxed))
                peakPresentedSample.store(state.numFramesActuallyPresented, std::memory_order_relaxed);
            sharedState.presentedSum    += state.numFramesActuallyPresented;
            if (state.numFramesActuallyPresented > sharedState.presentedPeak)
                sharedState.presentedPeak = state.numFramesActuallyPresented;
            sharedState.minWidthOrHeight = state.minWidthOrHeight;
            sharedState.generateMax      = state.numFramesToGenerateMax;
            sharedState.vramBytes        = state.estimatedVRAMUsageInBytes;
            sharedState.vsyncSupport     = state.bIsVsyncSupportAvailable == sl::Boolean::eTrue;
            sharedState.dynamicMfg       = state.bIsDynamicMFGSupported   == sl::Boolean::eTrue;
            sharedState.fence            = reinterpret_cast<uintptr_t>(state.inputsProcessingCompletionFence);
            sharedState.fenceValue       = state.lastPresentInputsProcessingCompletionFenceValue;
        }

        // The report. Reads the snapshot and writes the lines; never calls into Streamline.
        void ReportState(uint64_t now)
        {
            if (now - lastStateLineTick < ReportIntervalMs) return;
            lastStateLineTick = now;

            // Consumed exactly once per report, whether or not the line ends up being written -
            // otherwise the rate window would grow without bound and the number would drift.
            const std::string rateLine = TakeRateLine();

            StateSnapshot snap{};
            {
                std::lock_guard<std::mutex> lock(stateMutex);
                snap = sharedState;
                sharedState.samples       = 0;
                sharedState.failures      = 0;
                sharedState.presentedSum  = 0;
                sharedState.presentedPeak = 0;
            }

            // The unconditional window: every report is written for [DLSSG] StatePollSeconds.
            // Afterwards sampling continues at the same 500 ms cadence (the counter has to be
            // read to stay meaningful) but only a real change produces a line, so a multi-hour
            // session does not drown the log.
            const uint64_t window   = statePollWindowMs.load(std::memory_order_relaxed);
            const bool     inWindow = (firstCallTick != 0) && (now - firstCallTick < window);

            if (!snap.everQueried) {
                if (inWindow) LogDlssg(std::format("no slDLSSGGetState sample yet | {}", rateLine));
                return;
            }

            if (snap.samples == 0) {
                if (inWindow || snap.failures != 0)
                    LogDlssg(std::format("slDLSSGGetState = {} ({}) on {} attempt(s) - no state available. | {}",
                        static_cast<int>(snap.lastResult), ResultName(snap.lastResult), snap.failures, rateLine));
                return;
            }

            ++statePolls;

            // The status bit field is the most important thing in this line, so it is also the
            // one thing that gets its own escalation when the actionable bit shows up.
            WarnAboutBackBufferIndex(snap.statusBits);

            const bool changed = !stateSeen
                              || snap.statusBits   != lastStatusBits
                              || snap.presentedSum != lastPresentedCount;

            const uint64_t peakAfter = (std::max<uint64_t>)(maxPresentedCount, snap.presentedPeak);

            if (inWindow || changed) {
                LogDlssg(std::format("{}state: {} | {}", (changed && !inWindow) ? "CHANGE " : "",
                    DescribePresented(snap, lastPresentedCount, stateSeen, peakAfter),
                    DescribeState(snap)));
                LogDlssg(std::format("  {}", rateLine));
            }

            stateSeen          = true;
            lastStatusBits     = snap.statusBits;
            lastPresentedCount = snap.presentedSum;
            lastVramBytes      = snap.vramBytes;
            if (snap.presentedPeak > maxPresentedCount) maxPresentedCount = snap.presentedPeak;
            if (snap.vramBytes     > maxVramBytes)      maxVramBytes      = snap.vramBytes;

            WriteVerdict(now);
        }

        //
        // ------------------------------------------------------------------- the self-kick
        //
        // WHAT WAS MEASURED, AND WHY THIS EXISTS.
        //
        // On a fresh game start everything on our side is in place - slDLSSGSetOptions(eOn) is
        // accepted, the four tags, the common constants and the options go out on every single
        // frame - and slDLSSGGetState still reports numFramesActuallyPresented = 1: DLSS-G is
        // configured but not attached, and nothing in the log says why.
        //
        // In the session that settled this, the FIRST "FRAMES PRESENTED ... 2 per sample" line
        // appeared immediately after a quality mode was picked in the overlay at +76 s - i.e.
        // right after the GAME re-created its own DLSS feature. Nothing about our submission
        // changed across that boundary; the only new event was an NGX feature creation. (Note
        // what this rules out: Streamline's native chain reports "buffers 2 (requested 3)" both
        // before and after, so the buffer count is not what was holding generation back.)
        //
        // So DLSS-G attaches when the DLSS feature is built, and the mod can build one: the
        // [Upscaler] package already nudges the DLSS plugin's r.NGX.* console variable from the
        // game thread to force exactly that re-creation, which is how a render-preset change
        // applies live. This asks for one such rebuild when FG demonstrably did not attach.
        //
        // EXACTLY ONCE PER SESSION, and no retries. A rebuild costs the player a visible hitch,
        // and if one does not attach frame generation a second one will not either - the +76 s
        // finding is that the first creation after eOn is the one that counts.
        //

        // Owned by the state poller's thread. kickFired is an atomic only so the "once, ever"
        // promise survives the evaluate detour being entered from a second render thread (which
        // the thread-identity note above already watches for); the rest is only ever touched
        // after that exchange has been won.
        std::atomic<bool> kickFired{ false };
        bool     kickVerdictPending = false;
        uint64_t kickTick           = 0;

        void MaybeKickFeatureRebuild(uint64_t now)
        {
            // The result of a kick that already went out. One line, then never again.
            if (kickVerdictPending && now - kickTick >= KickVerdictMs) {
                kickVerdictPending = false;

                const uint32_t peak = peakPresentedSample.load(std::memory_order_relaxed);
                if (peak >= 2)
                    LogDlssg(std::format("FG KICK RESULT: attached - numFramesActuallyPresented reached {} within {} ms "
                                         "of the requested DLSS feature rebuild. This confirms what the +76 s quality "
                                         "change showed: DLSS-G latches on at an NGX feature CREATION, not at the "
                                         "accepted options call.", peak, KickVerdictMs));
                else
                    LogDlssg(std::format("FG KICK RESULT: still not attached - numFramesActuallyPresented is {} ({} ms "
                                         "after the requested rebuild). No retry is made; look at whether the rebuild "
                                         "happened at all (\"DLSS feature created\" / the [Upscaler] rebuild counters in "
                                         "the overlay) before looking any further at the DLSS-G payload.",
                        peak, KickVerdictMs));
                return;
            }

            if (kickFired.load(std::memory_order_relaxed)) return;

            // (a) DLSS-G was switched on and Streamline accepted it, and (b) it has had its
            // time. Both come off the atomic mirrors ApplyOptions keeps, so this needs nothing
            // from the render thread's own state.
            if (!dlssgOnAccepted.load(std::memory_order_relaxed)) return;

            const uint64_t onTick = dlssgOnAcceptedTick.load(std::memory_order_relaxed);
            if (onTick == 0 || now < onTick || now - onTick < KickDelayMs) return;

            // The state has to have been read at least once, otherwise "never generated" is a
            // statement about our own poller rather than about DLSS-G. peakPresentedSample
            // cannot answer that - a not-generating run legitimately reports 0 - so the
            // "have I polled?" question goes to the sample mirror with its own sentinel.
            if (lastPresentedSample.load(std::memory_order_relaxed) == NoPresentedSample) return;

            // (c) generation was never seen. A single sample of 2 is proof that FG attached on
            // its own, and then there is nothing to fix - disarm and stop looking.
            const uint32_t peakBefore = peakPresentedSample.load(std::memory_order_relaxed);
            if (peakBefore >= 2) {
                kickFired.store(true, std::memory_order_relaxed);
                return;
            }

            // (d) once per session.
            if (kickFired.exchange(true, std::memory_order_relaxed)) return;

            std::string unavailable;
            if (!DlssUpgrade::RequestFeatureRebuild("DLSS-G accepted eOn but never attached - "
                                                    "numFramesActuallyPresented stayed at 1", unavailable)) {
                LogDlssg(std::format("FG did not attach; the automatic rebuild kick is unavailable because {}. Frame "
                                     "generation should start on its own the next time the GAME re-creates its DLSS "
                                     "feature - changing the DLSS quality mode or the resolution in the game's own "
                                     "options does that.", unavailable));
                return;
            }

            kickTick           = now;
            kickVerdictPending = true;

            LogDlssg(std::format("FG KICK: {} ms after the accepted slDLSSGSetOptions(eOn) numFramesActuallyPresented is "
                                 "still {} - DLSS-G is configured but not generating. Asking the [Upscaler] engine "
                                 "bridge for ONE DLSS feature rebuild, because the only thing that ever attached frame "
                                 "generation on this build was the game re-creating its DLSS feature. Result follows in "
                                 "{} ms; this happens once per session and is never retried.",
                now - onTick, peakBefore, KickVerdictMs));
        }

        // The whole per-frame job, already inside the caller's try/catch.
        //
        // 3. Common constants. Mapping is documented in docs/windgk_dlssg_investigation.md,
        //    Addendum 2 ("sl::Constants-Herkunft") and follows the proxy field by field.
        //
        // Extracted from Process() so both submission orders build them from exactly the same
        // code: the old one submits from the NGX evaluate, the new one stashes them for the
        // Present detour. Returns false when the result would not be finite - garbage in the
        // matrices is an eFailCommonConstantsInvalid at best and a crash at worst.
        //
        bool BuildConstants(const NgxRaw& raw, const ViewState::Snapshot& current,
                            const ViewState::Snapshot& previous, uint32_t renderW, uint32_t renderH,
                            uint32_t mvecW, uint32_t mvecH, const ResourceInfo& mvecInfo,
                            sl::Constants& constants)
        {
            ToFloat4x4(current.projectionNoJitter, constants.cameraViewToClip);
            sl::matrixFullInvert(constants.clipToCameraView, constants.cameraViewToClip);
            SetIdentity(constants.clipToLensClip);

            // clipToPrevClip = clipToView * viewToPrevView * prevViewToPrevClip.
            // calcCameraToPrevCamera does the middle term in a translation-free way, which
            // matters because UE world coordinates are far from the origin.
            sl::float4x4 viewMatrix{};
            sl::float4x4 prevViewMatrix{};
            ToFloat4x4(current.viewMatrix,  viewMatrix);
            ToFloat4x4(previous.viewMatrix, prevViewMatrix);

            sl::float4x4 cameraToWorld{};
            sl::float4x4 prevCameraToWorld{};
            sl::matrixOrthoNormalInvert(cameraToWorld,     viewMatrix);
            sl::matrixOrthoNormalInvert(prevCameraToWorld, prevViewMatrix);

            sl::float4x4 prevViewToClip{};
            ToFloat4x4(previous.projectionNoJitter, prevViewToClip);

            sl::float4x4 viewToPrevView{};
            sl::calcCameraToPrevCamera(viewToPrevView, cameraToWorld, prevCameraToWorld);

            sl::float4x4 clipToPrevView{};
            sl::matrixMul(clipToPrevView, constants.clipToCameraView, viewToPrevView);
            sl::matrixMul(constants.clipToPrevClip, clipToPrevView, prevViewToClip);
            sl::matrixFullInvert(constants.prevClipToClip, constants.clipToPrevClip);

            constants.jitterOffset = sl::float2(raw.hasJitter ? raw.jitterX : 0.0f,
                                                raw.hasJitter ? raw.jitterY : 0.0f);

            const float mvScaleX = (raw.hasMvScale && raw.mvScaleX != 0.0f) ? raw.mvScaleX : 1.0f;
            const float mvScaleY = (raw.hasMvScale && raw.mvScaleY != 0.0f) ? raw.mvScaleY : 1.0f;
            constants.mvecScale = sl::float2(mvScaleX / static_cast<float>(mvecW),
                                             mvScaleY / static_cast<float>(mvecH));

            constants.cameraPinholeOffset = sl::float2(0.0f, 0.0f);

            constants.cameraPos = sl::float3(static_cast<float>(current.cameraPos[0]),
                                             static_cast<float>(current.cameraPos[1]),
                                             static_cast<float>(current.cameraPos[2]));

            // The view matrix is world -> view and its 3x3 is orthonormal, so its COLUMNS are
            // the camera basis vectors in world space (Addendum 4: the proxy transposes the
            // 3x3 for exactly this reason).
            const double* v = current.viewMatrix;
            constants.cameraRight = sl::float3(static_cast<float>(v[0]), static_cast<float>(v[4]), static_cast<float>(v[8]));
            constants.cameraUp    = sl::float3(static_cast<float>(v[1]), static_cast<float>(v[5]), static_cast<float>(v[9]));
            constants.cameraFwd   = sl::float3(static_cast<float>(v[2]), static_cast<float>(v[6]), static_cast<float>(v[10]));

            constants.cameraNear = static_cast<float>(current.nearPlane);
            constants.cameraFar  = 1.0e8f;
            // sl_consts.h: "camera field of view in RADIANS". ViewState reports degrees.
            constants.cameraFOV  = static_cast<float>(current.fovY * Pi / 180.0);
            constants.cameraAspectRatio = static_cast<float>(current.aspect);
            constants.motionVectorsInvalidValue = 0.0f;

            constants.depthInverted          = sl::Boolean::eTrue;    // reversed Z, P[3][2] = near
            constants.cameraMotionIncluded   = sl::Boolean::eTrue;
            constants.motionVectors3D        = sl::Boolean::eFalse;
            constants.orthographicProjection = sl::Boolean::eFalse;
            // [DLSSG] SkipReset overrides the game's NGX reset flag: DLSS-G restarts
            // interpolation on every reset, and a flag raised too eagerly (every camera
            // cut) turns that into stutter. The suppressed resets are still visible in
            // the periodic NGX line, which logs raw.reset.
            constants.reset                  = (raw.hasReset && raw.reset != 0
                                                    && !skipResetRequested.load(std::memory_order_relaxed))
                                                   ? sl::Boolean::eTrue : sl::Boolean::eFalse;
            // The auto path is the original heuristic (MVs larger than the render rect
            // = dilated); the forced modes exist as A/B switches against disocclusion
            // ghosting at distant geometry during camera pans.
            const int  dilatedMode = mvDilatedMode.load(std::memory_order_relaxed);
            const bool dilatedAuto = mvecInfo.ok && (mvecInfo.width > renderW || mvecInfo.height > renderH);
            const bool dilated     = dilatedMode < 0 ? dilatedAuto : dilatedMode != 0;
            constants.motionVectorsDilated   = dilated ? sl::Boolean::eTrue : sl::Boolean::eFalse;
            constants.motionVectorsJittered  = mvJitteredRequested.load(std::memory_order_relaxed)
                                                   ? sl::Boolean::eTrue : sl::Boolean::eFalse;

            return AllFinite(constants.cameraViewToClip) && AllFinite(constants.clipToCameraView)
                && AllFinite(constants.clipToPrevClip)   && AllFinite(constants.prevClipToClip)
                && std::isfinite(constants.cameraNear)   && std::isfinite(constants.cameraFOV)
                && std::isfinite(constants.cameraAspectRatio);
        }

        void Process(void* commandList, const NVSDK_NGX_Parameter* parameters)
        {
            ++callsSinceLine;

            // Before ANY gate below can skip the frame: one EvaluateFeature is one really
            // rendered frame, and that count is the reference the user compares their FPS
            // overlay against. It must not depend on whether our Streamline work succeeded.
            CountEvaluate();

            // Cleared first thing: every path out of this function below is a path that must
            // NOT leave a previous frame's HUDLessColor tag armed for OnEvaluateFeatureDone.
            pendingHudLess = PendingHudLess{};

            NgxRaw raw{};
            if (!ReadNgxRaw(parameters, &raw)) {
                ++skippedBadData;
                return;
            }

            const ResourceInfo depthInfo  = DescribeResource(raw.depth);
            const ResourceInfo mvecInfo   = DescribeResource(raw.mvec);
            const ResourceInfo outputInfo = DescribeResource(raw.output);

            const uint64_t now = GetTickCount64();

            if (!firstCallLogged) {
                firstCallLogged = true;
                lastNgxLineTick = now;
                lastStateLineTick = now;
                firstCallTick = now;
                LogFirstCall(raw, depthInfo, mvecInfo, outputInfo, commandList);
            }

            //
            // Render resolution. The subrect is authoritative; 0 or an implausible value
            // (NGX returns 0xBAD00000-style sentinels for parameters that were never set)
            // falls back to the depth resource, which is always render sized.
            //
            uint32_t renderW = raw.hasSubrect ? raw.subrectW : 0;
            uint32_t renderH = raw.hasSubrect ? raw.subrectH : 0;
            if (renderW < MinDimension || renderW > MaxDimension || renderH < MinDimension || renderH > MaxDimension) {
                renderW = depthInfo.ok ? depthInfo.width  : 0;
                renderH = depthInfo.ok ? depthInfo.height : 0;
            }

            const bool haveBuffers = raw.hasDepth && raw.hasMvec && depthInfo.ok && mvecInfo.ok;
            const bool haveExtent  = renderW >= MinDimension && renderW <= MaxDimension
                                  && renderH >= MinDimension && renderH <= MaxDimension;

            // Motion vector extent: the render subrect if it fits inside the buffer,
            // otherwise the whole buffer (a full resolution, already dilated MVec target).
            uint32_t mvecW = renderW;
            uint32_t mvecH = renderH;
            if (mvecInfo.ok && (mvecInfo.width < renderW || mvecInfo.height < renderH)) {
                mvecW = mvecInfo.width;
                mvecH = mvecInfo.height;
            }

            //
            // The periodic compact line. Written before the Streamline work so it is present
            // even when the frame is skipped further down.
            //
            if (ngxLines < MaxNgxLines && now - lastNgxLineTick >= ReportIntervalMs) {
                lastNgxLineTick = now;
                ++ngxLines;
                // "evaluates" vs "frame tokens" is the ratio that says whether one
                // EvaluateFeature really is one frame. They must stay equal; a token count
                // that runs ahead means the game evaluates several views per frame and every
                // one of them would be announced to SL as a new frame.
                // "options" counts every accepted slDLSSGSetOptions since the last line.
                // With [DLSSG] OptionsEveryFrame it has to track "tagged"; a value of 0 or 1
                // here while frames are tagged is exactly the pre-Addendum-20 failure mode.
                // "no-frame presents" and "marker-only" are session totals, not per-line
                // deltas: they count on the PRESENT path, which keeps running exactly while
                // this NGX path is stalled, and the gap between two lines is the interesting
                // number. Their difference is how many presents dropped out of the Reflex
                // chain entirely (marker-only presents deliberately do NOT raise the frame
                // token counter above, so "evaluates == frame tokens" stays the invariant it
                // was meant to be).
                // "token real/marker" are the raw sl::FrameToken indices (operator uint32_t)
                // of the last real submission and of the last marker-only present. They are
                // OUR side of sl.dlss_g's "sl.reflex must be enabled and active <a> != <b>":
                // as long as both climb by roughly the frame rate, the Reflex chain is being
                // numbered; a value standing still is the chain standing still.
                LogNgx(std::format("jitter {: .4f}/{: .4f} | mvscale {: .3f}/{: .3f} | subrect {}x{} | depth {}x{} fmt {} | "
                                   "mvec {}x{} fmt {} | reset {} | evaluates since last line {} | frame tokens {} | "
                                   "tagged {} ({} tags/call, hudless {}) constants {} options {} | skipped: view {} prev {} data {} | "
                                   "no-frame presents {} (marker-only {}{}) | token real {} marker {}",
                    raw.jitterX, raw.jitterY, raw.mvScaleX, raw.mvScaleY, renderW, renderH,
                    depthInfo.width, depthInfo.height, depthInfo.format,
                    mvecInfo.width, mvecInfo.height, mvecInfo.format, raw.reset,
                    callsSinceLine, tokensSinceLine, taggedFrames, tagsPerCall, hudLessTags, constantsFrames,
                    optionsSinceLine, skippedNoView, skippedNoPrev, skippedBadData,
                    presentsWithoutFrame.load(std::memory_order_relaxed),
                    markerOnlyPresents.load(std::memory_order_relaxed),
                    markerOnlyDisabled.load(std::memory_order_relaxed) ? ", OFF" : "",
                    lastRealTokenIndex.load(std::memory_order_relaxed),
                    lastMarkerTokenIndex.load(std::memory_order_relaxed)));
                callsSinceLine = 0;
                tokensSinceLine = 0;
                taggedFrames = 0;
                hudLessTags = 0;
                constantsFrames = 0;
                optionsSinceLine = 0;
                skippedNoView = 0;
                skippedNoPrev = 0;
                skippedBadData = 0;
            }

            //
            // The DLSS-G state. Queried and reported HERE, above every early return below,
            // for two reasons:
            //
            //   1. sl_dlss_g.h requires slDLSSGGetState on the present thread. This is that
            //      thread; a frame we skip for a missing camera snapshot is still a frame the
            //      present path ran on, so skipping the query with it would drop samples and
            //      make numFramesActuallyPresented (which counts "since the last call") lie.
            //   2. The rendered-frames-per-second report has to keep running even when the
            //      Streamline chain is disabled - that is exactly when it is needed.
            //
            SampleState(now);
            ReportState(now);

            // Reads the two atomic mirrors and returns; the one session in which it does more
            // than that is the one in which frame generation never attached. Deliberately here
            // rather than inside SampleState: the sample has to keep its own 500 ms cadence,
            // while this only ever compares tick counts.
            MaybeKickFeatureRebuild(now);

            // The swapchain-buffer verdict is normally written from the SL log observation.
            // It is nudged from here as well so a Streamline that has gone quiet cannot
            // swallow the line - the check is a mutex and two comparisons once it has fired.
            MaybeWriteSwapchainVerdict(now);

            if (slDisabled.load(std::memory_order_relaxed)) return;
            if (!haveBuffers || !haveExtent) { ++skippedBadData; return; }
            if (!EnsureSlResolved()) return;
            if (!Streamline::Device()) return;      // slSetD3DDevice has not happened yet

            //
            // The camera side. Both snapshots have to exist, otherwise there is no
            // clipToPrevClip and DLSS-G would warp against garbage.
            //
            ViewState::Snapshot current{};
            ViewState::Snapshot previous{};
            if (!ViewState::GetCurrent(current))  { ++skippedNoView; return; }
            if (!ViewState::GetPrevious(previous)) { ++skippedNoPrev; return; }

            //
            // The present-path hand-over. Everything below this branch - frame token, Reflex,
            // tags, constants, options - then happens in OnPresent() instead, immediately
            // before the frame is presented. Addendum 10.
            //
            if (submitFromPresent.load(std::memory_order_relaxed)) {
                PendingFrame frame{};
                if (!BuildConstants(raw, current, previous, renderW, renderH, mvecW, mvecH,
                                    mvecInfo, frame.constants)) {
                    ++skippedBadData;
                    return;
                }

                frame.depth      = raw.depth;
                frame.mvec       = raw.mvec;
                frame.output     = raw.output;
                frame.depthInfo  = depthInfo;
                frame.mvecInfo   = mvecInfo;
                frame.outputInfo = outputInfo;
                frame.renderW    = renderW;
                frame.renderH    = renderH;
                frame.mvecW      = mvecW;
                frame.mvecH      = mvecH;
                frame.colorW     = outputInfo.ok ? outputInfo.width  : mvecW;
                frame.colorH     = outputInfo.ok ? outputInfo.height : mvecH;

                frame.hudLessUsable = tagHudLessRequested.load(std::memory_order_relaxed)
                                   && raw.hasOutput && outputInfo.ok
                                   && outputInfo.width  >= MinDimension && outputInfo.width  <= MaxDimension
                                   && outputInfo.height >= MinDimension && outputInfo.height <= MaxDimension;

                frame.valid = true;

                {
                    std::scoped_lock lock(pendingFrameMutex);
                    pendingFrame = frame;
                }
                return;
            }

            //
            // 1. Frame token. EXACTLY ONE per EvaluateFeature, and the same one is used for
            //    slReflexSleep, slPCLSetMarker, slSetTagForFrame and slSetConstants below -
            //    a second token would put the tags and the constants on two different frames.
            //
            //    In the default mode frameIndex is nullptr, i.e. Streamline counts frames
            //    itself. That is the whole point: DLSS-G's present path looks the constants
            //    and tags up by ITS OWN frame index, so a counter of ours that starts at 1
            //    the moment the feature is switched on can never line up with an SL counter
            //    that has been running since slInit. "own" restores the old behaviour for
            //    an A/B comparison and is expected to reproduce SL's
            //    "missing common constants - Frame Generation will be disabled for the frame".
            //
            sl::FrameToken* token = nullptr;
            sl::Result result;
            if (useOwnFrameToken.load(std::memory_order_relaxed)) {
                const uint32_t frameIndex = ++frameCounter;
                result = Sl.GetNewFrameToken(token, &frameIndex);
            }
            else {
                result = Sl.GetNewFrameToken(token, nullptr);
            }
            if (IsFatalResult(result, "slGetNewFrameToken") || !token) {
                DisableSl(std::format("slGetNewFrameToken returned {} ({})", static_cast<int>(result), ResultName(result)));
                return;
            }
            ++tokensSinceLine;
            NoteRealFrameToken(static_cast<uint32_t>(*token));

            const sl::ViewportHandle viewport(ViewportId);

            // 1b. Reflex. Needs the token, so it cannot happen any earlier than here.
            //     The scope guard makes sure eRenderSubmitEnd is paired with its Start even
            //     when one of the calls below bails out early.
            ReflexBeginFrame(*token);
            struct ReflexScope
            {
                sl::FrameToken* token;
                ~ReflexScope() { if (token) ReflexEndFrame(*token); }
            } reflexScope{ token };

            //
            // 2. Buffer tags. Streamline registers FOUR required tags for kFeatureDLSS_G;
            //    the SL log names them on startup:
            //
            //      kBufferTypeDepth           - the render sized depth buffer   (we have it)
            //      kBufferTypeMotionVectors   - the render sized MVec target    (we have it)
            //      kBufferTypeHUDLessColor    - the NGX "Output", i.e. the upscaled image
            //                                   before the UI is composed on top of it
            //      kBufferTypeUIColorAndAlpha - a separate UI layer              (we do NOT
            //                                   have one; UE composes the UI straight into
            //                                   the back buffer)
            //
            //    For the two we cannot deliver - UIColorAndAlpha and Backbuffer - a tag with
            //    resource = nullptr is submitted. That is an explicit "this buffer is not
            //    provided" and is what the NativeDLSSG proxy did as well (it tagged type 53,
            //    kBufferTypeBackbuffer, with a null resource). It matters because Streamline
            //    otherwise keeps waiting for a tag that is never going to arrive.
            //
            //    Everything lives on the stack for the duration of the call.
            //
            sl::Resource depthResource(sl::ResourceType::eTex2d, raw.depth, TagResourceState);
            depthResource.width        = depthInfo.width;
            depthResource.height       = depthInfo.height;
            depthResource.nativeFormat = depthInfo.format;

            sl::Resource mvecResource(sl::ResourceType::eTex2d, raw.mvec, TagResourceState);
            mvecResource.width        = mvecInfo.width;
            mvecResource.height       = mvecInfo.height;
            mvecResource.nativeFormat = mvecInfo.format;

            // The HUDLessColor candidate. Only usable when the game actually handed us an
            // Output resource with a readable, plausible descriptor.
            const uint32_t hudLessW = outputInfo.ok ? outputInfo.width  : 0;
            const uint32_t hudLessH = outputInfo.ok ? outputInfo.height : 0;
            const bool hudLessUsable = tagHudLessRequested.load(std::memory_order_relaxed)
                                    && raw.hasOutput && outputInfo.ok
                                    && hudLessW >= MinDimension && hudLessW <= MaxDimension
                                    && hudLessH >= MinDimension && hudLessH <= MaxDimension;
            const bool hudLessAfter = hudLessAfterEvaluate.load(std::memory_order_relaxed);

            sl::Resource hudLessResource(sl::ResourceType::eTex2d, raw.output, HudLessResourceState);
            hudLessResource.width        = hudLessW;
            hudLessResource.height       = hudLessH;
            hudLessResource.nativeFormat = outputInfo.ok ? outputInfo.format : 0;

            const sl::Extent depthExtent  { 0, 0, renderW,  renderH  };
            const sl::Extent mvecExtent   { 0, 0, mvecW,    mvecH    };
            const sl::Extent hudLessExtent{ 0, 0, hudLessW, hudLessH };

            // Built in one array so the whole frame goes out in a single call whenever it
            // can. Only the HUDLessColor tag is ever split off, and only when it is
            // deliberately deferred past the original EvaluateFeature.
            sl::ResourceTag tags[5] = {
                sl::ResourceTag(&depthResource, sl::kBufferTypeDepth,         sl::ResourceLifecycle::eValidUntilPresent, &depthExtent),
                sl::ResourceTag(&mvecResource,  sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilPresent, &mvecExtent),
            };
            uint32_t tagCount = 2;

            if (hudLessUsable && !hudLessAfter) {
                tags[tagCount++] = sl::ResourceTag(&hudLessResource, sl::kBufferTypeHUDLessColor,
                                                   sl::ResourceLifecycle::eValidUntilPresent, &hudLessExtent);
            }

            const uint32_t coreTagCount = tagCount;
            const bool     withNullTags = nullTagsEnabled.load(std::memory_order_relaxed);
            if (withNullTags) {
                tags[tagCount++] = sl::ResourceTag(nullptr, sl::kBufferTypeBackbuffer,
                                                   sl::ResourceLifecycle::eValidUntilPresent, nullptr);
                tags[tagCount++] = sl::ResourceTag(nullptr, sl::kBufferTypeUIColorAndAlpha,
                                                   sl::ResourceLifecycle::eValidUntilPresent, nullptr);
            }

            const bool dump = !tagDumpWritten;
            if (dump) {
                tagDumpWritten = true;
                LogDlssg("FIRST TAG SUBMISSION - every tag Streamline is given, spelled out once. After this only the");
                LogDlssg("  tag count appears in the two-second [BoR][NGX] line.");
                LogDlssg(std::format("  [DLSSG] TagHudLess = {} -> kBufferTypeHUDLessColor {}.",
                    tagHudLessRequested.load(std::memory_order_relaxed) ? "true" : "false",
                    hudLessUsable ? "IS tagged (NGX \"Output\" = the upscaled image before UI composition)"
                                  : "is NOT tagged (switch off, or no usable NGX Output resource)"));
                LogDlssg(std::format("  [DLSSG] HudLessAfterEvaluate = {} -> the HUDLessColor tag is set {} the original "
                                     "NVSDK_NGX_D3D12_EvaluateFeature.", hudLessAfter ? "true" : "false",
                    hudLessAfter ? "AFTER" : "BEFORE"));
                LogDlssg(hudLessAfter
                    ? "    AFTER is the honest order: only once the upscaler has recorded its pass does \"Output\" hold "
                      "THIS frame's image, and only then is the eValidUntilPresent promise (\"does not change until "
                      "Present\") actually true. Depth and MotionVectors stay BEFORE - they are inputs of that very pass."
                    : "    BEFORE bundles all tags into one call, the way the NativeDLSSG proxy did it. The Output "
                      "resource then still holds the PREVIOUS frame's image at tag time, and the upscaler writes into it "
                      "afterwards, which contradicts eValidUntilPresent. Kept only for the A/B comparison.");
                LogDlssg(std::format("  kBufferTypeBackbuffer (53) and kBufferTypeUIColorAndAlpha (23) are submitted with "
                                     "resource = nullptr{}: an explicit \"not provided\", so Streamline stops waiting for "
                                     "buffers this game never produces (there is no separate UI layer - UE composes the "
                                     "HUD straight into the back buffer).",
                    withNullTags ? "" : " - DISABLED, an earlier call was rejected with them"));
            }

            result = SubmitTags(hudLessUsable && !hudLessAfter ? "pre-evaluate, incl. HUDLessColor" : "pre-evaluate",
                                *token, viewport, tags, tagCount, commandList, dump);

            // The null tags are the only speculative part of the list. If Streamline refuses
            // the call, they are dropped once and for all and the core tags are retried, so
            // one bad guess cannot cost us the whole pipeline.
            if (IsFatalResult(result, "slSetTagForFrame (pre-evaluate)") && withNullTags) {
                LogDlssg(std::format("slSetTagForFrame with the two nullptr tags returned {} ({}) - dropping "
                                     "kBufferTypeBackbuffer and kBufferTypeUIColorAndAlpha permanently and retrying "
                                     "with the {} real tag(s).",
                    static_cast<int>(result), ResultName(result), coreTagCount));
                nullTagsEnabled.store(false, std::memory_order_relaxed);
                result = SubmitTags("pre-evaluate, retry without nullptr tags", *token, viewport,
                                    tags, coreTagCount, commandList, true);
                tagCount = coreTagCount;
            }

            if (IsFatalResult(result, "slSetTagForFrame (pre-evaluate)")) {
                DisableSl(std::format("slSetTagForFrame returned {} ({})", static_cast<int>(result), ResultName(result)));
                return;
            }
            ++taggedFrames;
            tagsPerCall = tagCount;
            if (hudLessUsable && !hudLessAfter) ++hudLessTags;

            // Hand the deferred HUDLessColor tag over to OnEvaluateFeatureDone. Same frame
            // token, same viewport, same command list - only the moment differs.
            if (hudLessUsable && hudLessAfter) {
                pendingHudLess.token       = token;
                pendingHudLess.resource    = raw.output;
                pendingHudLess.commandList = commandList;
                pendingHudLess.width       = hudLessW;
                pendingHudLess.height      = hudLessH;
                pendingHudLess.format      = outputInfo.ok ? outputInfo.format : 0;
                pendingHudLess.valid       = true;
            }

            sl::Constants constants{};
            if (!BuildConstants(raw, current, previous, renderW, renderH, mvecW, mvecH, mvecInfo, constants)) {
                ++skippedBadData;
                return;
            }

            result = Sl.SetConstants(constants, *token, viewport);
            if (IsFatalResult(result, "slSetConstants (pre-evaluate)")) {
                DisableSl(std::format("slSetConstants returned {} ({})", static_cast<int>(result), ResultName(result)));
                return;
            }
            ++constantsFrames;

            //
            // 4. DLSS-G itself. Only reaches slDLSSGSetOptions when [DLSSG] Enable = true.
            //
            const uint32_t colorW = outputInfo.ok ? outputInfo.width  : mvecW;
            const uint32_t colorH = outputInfo.ok ? outputInfo.height : mvecH;
            ApplyOptions(renderW, renderH, colorW, colorH,
                         outputInfo.ok ? outputInfo.format : 0, mvecInfo.format, depthInfo.format);
        }

        //
        // ------------------------------------------------- the marker-only present
        //
        // What this fixes: our whole submission hangs off the last NGX EvaluateFeature, so a
        // present WITHOUT a new stashed frame used to do nothing at all. The game, however,
        // stalls its evaluates for 200-650 ms at a time (streaming and shader hitches; in
        // menus for seconds) while the swapchain keeps presenting. The Reflex/PCL chain then
        // simply stops: sl.dlss_g compares the last Reflex frame against the frame it is
        // presenting on EVERY present, finds them apart ("sl.reflex must be enabled and
        // active 5790 != 5791"), raises eDLSSGStatusFailReflexNotDetectedAtRuntime and takes
        // a visible while to resume interpolating afterwards - the periodic flicker, and it
        // lasts longer with ReShade in the present path because that path is slower.
        //
        // So a present with no new frame still advances the chain: a fresh frame token, the
        // present markers around the forwarded Present and that frame's single slReflexSleep.
        // Deliberately NOTHING else - no tags, no constants, no slDLSSGSetOptions. There is
        // no new camera, no new depth and no new motion vector for this present, and feeding
        // the previous frame's payload again under a new token would be a lie DLSS-G would
        // interpolate on. This path keeps the heartbeat, it does not fake a frame.
        //
        void SubmitPresentMarkersOnly()
        {
            if (markerOnlyDisabled.load(std::memory_order_relaxed)) return;
            if (slDisabled.load(std::memory_order_relaxed)) return;
            if (!presentMarkersRequested.load(std::memory_order_relaxed)) return;
            if (!reflexRequested.load(std::memory_order_relaxed)) return;

            // At least one REAL submission must have gone out. Before the first DLSS frame
            // there is no chain to keep alive, and the idle stretch between start-up and the
            // first evaluate has to behave exactly as it did before this path existed.
            if (presentSubmissions.load(std::memory_order_relaxed) == 0) return;

            if (!EnsureSlResolved()) return;
            if (!Streamline::Device()) return;
            if (!EnsureFeatureFunctions() || !Sl.PclSetMarker) return;

            // How many marker-only presents this drought has already produced. Read BEFORE the
            // token is taken because the synthetic index below is derived from it.
            const uint64_t priorRun = markerOnlyRun.load(std::memory_order_relaxed);

            //
            // Token. Two ways to get one, and the difference is the whole point of
            // [DLSSG] MarkerOnlyAdvance:
            //
            //   default        - frameIndex = nullptr, even with [DLSSG] FrameTokenMode = own:
            //                    our own counter is bumped by the evaluate path, and this path
            //                    runs precisely when that path is not running. Letting
            //                    Streamline count is the only source that stays consistent
            //                    with what sl.dlss_g sees at present time.
            //   MarkerOnlyAdvance - the index is computed here as
            //                    lastRealTokenIndex + <marker-only presents in this drought> + 1
            //                    and passed explicitly, so the numbering keeps walking forward
            //                    at exactly one step per present even if Streamline's internal
            //                    counter should turn out to hang on the real frame chain. This
            //                    is the experiment against "sl.reflex must be enabled and
            //                    active 7747 != 8330"; see the INI comment for why it is OFF
            //                    by default (that particular episode was Reflex switched off
            //                    from the overlay, not a frozen token).
            //
            const bool wantAdvance = markerOnlyAdvance.load(std::memory_order_relaxed)
                                  && !markerOnlyAdvanceFailed.load(std::memory_order_relaxed)
                                  && haveRealTokenIndex.load(std::memory_order_relaxed);

            sl::FrameToken* token  = nullptr;
            sl::Result      result = sl::Result::eOk;

            // [FG-time] token, exactly as on the real submission path: this present pays for a
            // frame token too, and it is measured per CALL rather than per branch so the log
            // line's one-off fallback below cannot end up inside the measurement.
            if (wantAdvance) {
                const uint32_t synthetic = lastRealTokenIndex.load(std::memory_order_relaxed)
                                         + static_cast<uint32_t>(priorRun) + 1u;
                {
                    TimingScope tokenTiming(TsToken);
                    result = Sl.GetNewFrameToken(token, &synthetic);
                }

                // Fail-safe: an explicit index Streamline does not accept must not cost us the
                // heartbeat. Fall back to the old behaviour for the rest of the session and
                // say so once - a switch that silently does nothing is worse than one that is
                // known to be off.
                if (IsFatalResult(result, "slGetNewFrameToken (marker-only present, explicit index)") || !token) {
                    markerOnlyAdvanceFailed.store(true, std::memory_order_relaxed);
                    LogDlssg(std::format("[DLSSG] MarkerOnlyAdvance: slGetNewFrameToken(frameIndex = {}) returned "
                                         "{} ({}). The marker-only path falls back to frameIndex = nullptr for the "
                                         "rest of the session; the heartbeat itself keeps running.",
                        synthetic, static_cast<int>(result), ResultName(result)));
                    token = nullptr;

                    TimingScope tokenTiming(TsToken);
                    result = Sl.GetNewFrameToken(token, nullptr);
                }
            }
            else {
                TimingScope tokenTiming(TsToken);
                result = Sl.GetNewFrameToken(token, nullptr);
            }

            if (IsFatalResult(result, "slGetNewFrameToken (marker-only present)") || !token) {
                markerOnlyDisabled.store(true, std::memory_order_relaxed);
                LogDlssg(std::format("slGetNewFrameToken returned {} ({}) on a marker-only present - that path is "
                                     "switched OFF for this session. Streamline feeding as a whole stays up on "
                                     "purpose: the real per-frame submission gets its token from its own call, and "
                                     "a gap filler must never be able to take the main path down.",
                    static_cast<int>(result), ResultName(result)));
                return;
            }

            //
            // The freeze detector. It answers one question and nothing else: does the index we
            // are stamping the markers with actually move while the game's evaluates are gone?
            // If slGetNewFrameToken(nullptr) hangs on the real frame chain, every present of a
            // drought carries the SAME number, and sl.dlss_g compares that standing number
            // against its own present counter - exactly the shape of "7747 != 8330".
            //
            const uint32_t index      = static_cast<uint32_t>(*token);
            const uint32_t lastMarker = lastMarkerTokenIndex.load(std::memory_order_relaxed);
            const bool     sameAsLast = priorRun > 0
                                     && haveMarkerTokenIndex.load(std::memory_order_relaxed)
                                     && index == lastMarker;

            if (sameAsLast) {
                const uint64_t repeats = frozenTokenRepeats.fetch_add(1, std::memory_order_relaxed) + 1;
                if (repeats >= 2
                    && !frozenTokenLogged.exchange(true, std::memory_order_relaxed)
                    && frozenTokenLines.load(std::memory_order_relaxed) < MaxTokenDiagLines) {
                    const uint32_t line = frozenTokenLines.fetch_add(1, std::memory_order_relaxed) + 1;
                    LogDlssg(std::format(
                        "MARKER-ONLY TOKEN FROZEN at {} for {} presents - slGetNewFrameToken(nullptr) does not "
                        "advance without the real frame chain. Every present of this drought stamps the Reflex/PCL "
                        "markers with the same frame index, which is what sl.dlss_g reports as \"sl.reflex must be "
                        "enabled and active <this number> != <its own present counter>\". [DLSSG] MarkerOnlyAdvance "
                        "= true numbers the drought itself and is the counter-test.{}",
                        index, repeats + 1,
                        line == MaxTokenDiagLines ? " [last of these lines - the rest is folded away]" : ""));
                }
            }
            else {
                frozenTokenRepeats.store(0, std::memory_order_relaxed);
            }

            lastMarkerTokenIndex.store(index, std::memory_order_relaxed);
            haveMarkerTokenIndex.store(true, std::memory_order_relaxed);
            markerOnlyRun.store(priorRun + 1, std::memory_order_relaxed);

            if (!markerOnlyExplained.exchange(true, std::memory_order_relaxed)) {
                LogDlssg("FIRST MARKER-ONLY PRESENT: this present has no new NGX evaluate behind it, so it carries "
                         "the frame token, ePresentStart/ePresentEnd and slReflexSleep - and nothing else. Reason: "
                         "the game's evaluates break off for hundreds of milliseconds (streaming/shader hitches, "
                         "seconds in menus) while presents continue. A Reflex chain that stops there makes sl.dlss_g "
                         "report eDLSSGStatusFailReflexNotDetectedAtRuntime once per present and resume "
                         "interpolation only slowly afterwards. No tags, no constants and no slDLSSGSetOptions go "
                         "out here - there is no new frame data to send.");
            }

            // Same placement decision ReflexBeginFrame makes for a real frame, taken locally
            // because there is no ReflexBeginFrame on this path: markers are on (gated above),
            // so the sleep belongs after the Present while the DRIVER limiter is off, and in
            // front of the Present as soon as sl.reflex really gets a frameLimitUs. With our own
            // pacer engaged that value is 0 - the cap was already waited out at the start of
            // this present.
            const uint32_t limitUs   = EffectiveReflexLimitUs(
                                           reflexFrameLimitUs.load(std::memory_order_relaxed));
            const bool     sleepHere = limitUs > 0;

            // With MarkerOnlyAdvance the present markers are preceded by a simulation pair on
            // the SAME token. Rationale: Streamline's internal frame counting is fed from the
            // frame chain, and eSimulationStart is the marker that opens a frame in NVIDIA's
            // own Reflex ordering (the guide puts the sleep there). If the internal counter
            // hangs on that marker rather than on the present, this is what makes it step
            // forward during a drought, so the evaluate path - which keeps asking for
            // frameIndex = nullptr - gets a continuous index back afterwards instead of one
            // that jumps backwards over the whole gap.
            //
            // Deliberately NOT sent on the real path: that one opens its frame with
            // eRenderSubmitStart/End (ReflexBeginFrame/ReflexEndFrame) and has never sent a
            // simulation pair, and mirroring an untested marker into the working path is not
            // something a gap filler gets to decide. The asymmetry is the experiment.
            if (wantAdvance) {
                Sl.PclSetMarker(sl::PCLMarker::eSimulationStart, *token);
                Sl.PclSetMarker(sl::PCLMarker::eSimulationEnd,   *token);

                if (!markerOnlyAdvanceExplained.exchange(true, std::memory_order_relaxed)) {
                    LogDlssg(std::format(
                        "[DLSSG] MarkerOnlyAdvance is ACTIVE: this marker-only present asked for frame index {} "
                        "(last real token {} + {} marker-only present(s) + 1) and sends eSimulationStart/End before "
                        "the present markers. Watch \"token real/marker\" in the periodic [BoR][NGX] line and the "
                        "\"token chain resumed after ...\" line: with the switch working, marker keeps climbing "
                        "during a drought and the resume delta is 0.",
                        index, lastRealTokenIndex.load(std::memory_order_relaxed), priorRun));
                }
            }

            // Order mirrors the real path, where ePresentStart also precedes the sleep.
            Sl.PclSetMarker(sl::PCLMarker::ePresentStart, *token);
            pendingPresentToken.store(token, std::memory_order_release);
            presentSleepOwed.store(!sleepHere, std::memory_order_release);

            if (sleepHere) {
                // [FG-time] sleep, same series as the real path: a drought must not be able to
                // hide a blocking sleep just because it carries no frame.
                TimingScope sleepTiming(TsSleep);
                if (Sl.ReflexSleep) Sl.ReflexSleep(*token);
            }

            // ePresentEnd and, when it is owed, the sleep follow in OnPresentCompleted - the
            // same consumer the real path uses, which is why nothing else is needed here.
            markerOnlyPresents.fetch_add(1, std::memory_order_relaxed);
            ++hbMarkerOnly;   // present thread only, same second window as the present above
        }

        //
        // ------------------------------------- a mode change with no new frame behind it
        //
        // What this fixes, measured: the overlay logged "switched frame generation OFF" at
        // +248859 ms and the matching slDLSSGSetOptions(eOff) only left at +265281 ms - 16.4
        // seconds later. ApplyOptions ran exclusively from a present that carried a NEW
        // stashed frame, and the game had stopped evaluating (a menu; the same shape appears
        // on every multi-hundred-millisecond streaming hitch), so frame generation kept
        // running for the whole drought and the toggle looked broken.
        //
        // A present without a new frame can still change the MODE: eOn/eOff needs no camera,
        // no depth and no motion vector - only the extent DLSS-G was configured with, and
        // that is exactly what the applied* cache holds from the last real options call. So
        // the mode change goes out here with the CACHED sizes and formats, and nothing else
        // about this present changes: still no tags, no constants, no replayed payload. That
        // restriction is the same one the marker-only path documents above.
        //
        // Threading: ApplyOptions and the whole applied* set belong to ONE thread. On the
        // present path that thread is the present thread, the one running this; the legacy
        // NGX path (SubmitFromPresent = false) applies its options from the evaluate thread
        // and never gets here, because OnPresent returns early for it. The submitFromPresent
        // check states that dependency locally instead of trusting the caller for it.
        //
        void ApplyModeChangeWithoutFrame()
        {
            if (!submitFromPresent.load(std::memory_order_relaxed)) return;
            if (slDisabled.load(std::memory_order_relaxed)) return;

            // Nothing ever applied: there is no mode to change away from and no cached extent
            // to change it with. The FIRST options call stays the business of a real frame.
            if (!optionsApplied) return;

            const bool wantOn = frameGenerationRequested.load(std::memory_order_relaxed);
            const bool isOn   = appliedMode == static_cast<uint32_t>(sl::DLSSGMode::eOn);
            if (wantOn == isOn) return;

            // The same extent sanity check ApplyOptions makes before an eOn. A cached 0 x 0
            // would only reproduce SL's "Invalid backbuffer resource extent" warning, so the
            // fast path stands down and the next real frame does the switch.
            if (appliedColorW < MinDimension || appliedColorW > MaxDimension
                || appliedColorH < MinDimension || appliedColorH > MaxDimension) return;

            // Copied out before the call: ApplyOptions writes the applied* set at the end.
            const uint32_t renderW     = appliedRenderW;
            const uint32_t renderH     = appliedRenderH;
            const uint32_t colorW      = appliedColorW;
            const uint32_t colorH      = appliedColorH;
            const uint32_t colorFormat = appliedColorFormat;
            const uint32_t mvecFormat  = appliedMvecFormat;
            const uint32_t depthFormat = appliedDepthFormat;

            if (!noFrameModeChangeLogged) {
                noFrameModeChangeLogged = true;
                LogDlssg(std::format("mode change applied from a no-frame present (cached sizes {}x{} render, "
                                     "{}x{} color): frame generation was switched {} while the game was not "
                                     "evaluating. Waiting for the next evaluate cost 16.4 s in the measured case "
                                     "(toggle at +248859 ms, eOff at +265281 ms). Only the mode goes out on this "
                                     "path - no tags, no constants, no replayed frame.",
                    renderW, renderH, colorW, colorH, wantOn ? "ON" : "OFF"));
            }

            ApplyOptions(renderW, renderH, colorW, colorH, colorFormat, mvecFormat, depthFormat);

            // The present multiplier changed with the mode, so the Reflex frame limiter has to
            // be recomputed in the same breath (see EffectiveReflexLimitUs) - otherwise an
            // FG toggle in a menu would leave the halved present interval in place until the
            // next real frame, and the render rate with it. Returns immediately unless the
            // (mode, effective limit) pair really moved, and it runs on the same thread
            // ReflexBeginFrame calls it from.
            ApplyReflexOptions();
        }

        //
        // The whole Streamline submission for one frame, out of the Present detour.
        //
        // This is the order OptiScaler's working DLSS-G backend uses: its Present() ends with
        // "return Dispatch();", and Dispatch is what sets options, constants and tags. The
        // deliberate simplification against the old path is that the HUDLessColor tag no
        // longer needs its own second call - at present time EVERY tag is already past the
        // upscaling pass, so the whole frame goes out in one slSetTagForFrame.
        //
        // The command buffer is null. sl_core_api.h allows that "if ALL tags are null or have
        // eValidUntilPresent life-cycle", and every tag here does.
        //
        void SubmitFromPresent()
        {
            // The frame limiter, FIRST - ahead of the hand-over lock and ahead of the
            // heartbeat, so BOTH branches below (real frame and marker-only) are paced and the
            // wait sits in front of every Streamline call of this present rather than between
            // two of them. Returns after a handful of atomic loads unless it owns the cap.
            PaceOwnFrameLimit();

            PendingFrame frame{};
            bool haveFrame = false;
            {
                std::scoped_lock lock(pendingFrameMutex);
                if (pendingFrame.valid) {
                    frame = pendingFrame;
                    pendingFrame.valid = false; // one shot: a present without a new NGX
                    haveFrame = true;           // evaluate must not replay the last frame
                }
            }

            // Per-second aggregation for the [FG-hb] line. Deliberately the first thing after
            // the hand-over and BEFORE any of the gates below: a present that is skipped for a
            // disabled feature is still a present the swapchain made, and the gap between two
            // of them is the number the heartbeat exists for.
            HeartbeatNotePresent(haveFrame);

            // No new frame: the payload is NOT replayed, but the Reflex/PCL chain still has
            // to advance or sl.dlss_g declares Reflex missing for every present of the hitch.
            // Outside the lock - the marker-only path calls into Streamline.
            if (!haveFrame) {
                presentsWithoutFrame.fetch_add(1, std::memory_order_relaxed);
                // BEFORE the heartbeat, and deliberately not inside it: a pending eOn/eOff
                // must not sit behind the marker-only path's own gates ([DLSSG]
                // PresentMarkers, EnableReflex, MarkerOnly*), which have nothing to do with
                // whether frame generation is supposed to be running.
                ApplyModeChangeWithoutFrame();
                SubmitPresentMarkersOnly();
                return;
            }

            if (slDisabled.load(std::memory_order_relaxed)) return;
            if (!EnsureSlResolved()) return;
            if (!Streamline::Device()) return;

            sl::FrameToken* token = nullptr;
            sl::Result result;
            {
                // [FG-time] token. Both branches are the same single Streamline call; it is
                // measured because it is the FIRST SL call of every present and sl.common does
                // its frame bookkeeping inside it.
                TimingScope tokenTiming(TsToken);
                if (useOwnFrameToken.load(std::memory_order_relaxed)) {
                    const uint32_t frameIndex = ++frameCounter;
                    result = Sl.GetNewFrameToken(token, &frameIndex);
                }
                else {
                    result = Sl.GetNewFrameToken(token, nullptr);
                }
            }
            if (IsFatalResult(result, "slGetNewFrameToken (present)") || !token) {
                DisableSl(std::format("slGetNewFrameToken returned {} ({})",
                    static_cast<int>(result), ResultName(result)));
                return;
            }
            ++tokensSinceLine;
            NoteRealFrameToken(static_cast<uint32_t>(*token));

            const sl::ViewportHandle viewport(ViewportId);

            // Addendum 20: ePresentStart goes out BEFORE the submission and ePresentEnd +
            // slReflexSleep AFTER the original Present (OnPresentCompleted) - the order
            // OptiScaler's working backend uses, and the marker pair the DLSS-G guide calls
            // required ("provide correct frame indices matching those in common constants").
            // Same token as the tags and constants below, which is exactly that matching.
            // NOT gated on frameGenerationRequested (Addendum 21): the markers and the sleep
            // are Reflex infrastructure and keep running when FG is toggled off.
            if (presentMarkersRequested.load(std::memory_order_relaxed)
                && reflexRequested.load(std::memory_order_relaxed)
                && EnsureFeatureFunctions() && Sl.PclSetMarker) {
                Sl.PclSetMarker(sl::PCLMarker::ePresentStart, *token);
                pendingPresentToken.store(token, std::memory_order_release);
            }

            ReflexBeginFrame(*token);
            struct ReflexScope
            {
                sl::FrameToken* token;
                ~ReflexScope() { if (token) ReflexEndFrame(*token); }
            } reflexScope{ token };

            sl::Resource depthResource(sl::ResourceType::eTex2d, frame.depth, TagResourceState);
            depthResource.width        = frame.depthInfo.width;
            depthResource.height       = frame.depthInfo.height;
            depthResource.nativeFormat = frame.depthInfo.format;

            sl::Resource mvecResource(sl::ResourceType::eTex2d, frame.mvec, TagResourceState);
            mvecResource.width        = frame.mvecInfo.width;
            mvecResource.height       = frame.mvecInfo.height;
            mvecResource.nativeFormat = frame.mvecInfo.format;

            sl::Resource hudLessResource(sl::ResourceType::eTex2d, frame.output, HudLessResourceState);
            hudLessResource.width        = frame.outputInfo.ok ? frame.outputInfo.width  : 0;
            hudLessResource.height       = frame.outputInfo.ok ? frame.outputInfo.height : 0;
            hudLessResource.nativeFormat = frame.outputInfo.ok ? frame.outputInfo.format : 0;

            const sl::Extent depthExtent  { 0, 0, frame.renderW, frame.renderH };
            const sl::Extent mvecExtent   { 0, 0, frame.mvecW,   frame.mvecH   };
            const sl::Extent hudLessExtent{ 0, 0, hudLessResource.width, hudLessResource.height };

            sl::ResourceTag tags[5] = {
                sl::ResourceTag(&depthResource, sl::kBufferTypeDepth,         sl::ResourceLifecycle::eValidUntilPresent, &depthExtent),
                sl::ResourceTag(&mvecResource,  sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilPresent, &mvecExtent),
            };
            uint32_t tagCount = 2;

            if (frame.hudLessUsable) {
                tags[tagCount++] = sl::ResourceTag(&hudLessResource, sl::kBufferTypeHUDLessColor,
                                                   sl::ResourceLifecycle::eValidUntilPresent, &hudLessExtent);
            }

            const uint32_t coreTagCount = tagCount;
            const bool     withNullTags = nullTagsEnabled.load(std::memory_order_relaxed);
            if (withNullTags) {
                tags[tagCount++] = sl::ResourceTag(nullptr, sl::kBufferTypeBackbuffer,
                                                   sl::ResourceLifecycle::eValidUntilPresent, nullptr);
                tags[tagCount++] = sl::ResourceTag(nullptr, sl::kBufferTypeUIColorAndAlpha,
                                                   sl::ResourceLifecycle::eValidUntilPresent, nullptr);
            }

            const bool dump = !tagDumpWritten;
            if (dump) {
                tagDumpWritten = true;
                LogDlssg("FIRST TAG SUBMISSION - from the PRESENT path ([DLSSG] SubmitFromPresent = true).");
                LogDlssg("  All tags go out in ONE call, with a null command buffer: at this point the upscaling pass");
                LogDlssg("  is submitted, so every tag is past its only writer and eValidUntilPresent actually holds.");
                LogDlssg(std::format("  kBufferTypeHUDLessColor {}.", frame.hudLessUsable
                    ? "IS tagged (NGX \"Output\" = the upscaled image before UI composition)"
                    : "is NOT tagged (switch off, or no usable NGX Output resource)"));
            }

            {
                // [FG-time] tags. The one-off dump above is inside the window for exactly one
                // frame; the retry path below is not measured because it happens at most once
                // per session and would only widen the distribution with a log write.
                TimingScope tagsTiming(TsTags);
                result = SubmitTags("present", *token, viewport, tags, tagCount, nullptr, dump);
            }

            if (IsFatalResult(result, "slSetTagForFrame (present)") && withNullTags) {
                LogDlssg(std::format("slSetTagForFrame with the two nullptr tags returned {} ({}) - dropping them "
                                     "permanently and retrying with the {} real tag(s).",
                    static_cast<int>(result), ResultName(result), coreTagCount));
                nullTagsEnabled.store(false, std::memory_order_relaxed);
                result = SubmitTags("present, retry without nullptr tags", *token, viewport,
                                    tags, coreTagCount, nullptr, true);
                tagCount = coreTagCount;
            }

            if (IsFatalResult(result, "slSetTagForFrame (present)")) {
                DisableSl(std::format("slSetTagForFrame returned {} ({})",
                    static_cast<int>(result), ResultName(result)));
                return;
            }
            ++taggedFrames;
            tagsPerCall = tagCount;
            if (frame.hudLessUsable) ++hudLessTags;

            {
                // [FG-time] const. One call per present with a real frame behind it.
                TimingScope constantsTiming(TsConstants);
                result = Sl.SetConstants(frame.constants, *token, viewport);
            }
            if (IsFatalResult(result, "slSetConstants (present)")) {
                DisableSl(std::format("slSetConstants returned {} ({})",
                    static_cast<int>(result), ResultName(result)));
                return;
            }
            ++constantsFrames;

            ApplyOptions(frame.renderW, frame.renderH, frame.colorW, frame.colorH,
                         frame.outputInfo.ok ? frame.outputInfo.format : 0,
                         frame.mvecInfo.format, frame.depthInfo.format);

            presentSubmissions.fetch_add(1, std::memory_order_relaxed);
        }

        // The deferred half of the tag work. Runs after the original EvaluateFeature has
        // recorded the upscaling pass, i.e. once "Output" is this frame's image.
        void ProcessAfterEvaluate()
        {
            const PendingHudLess pending = pendingHudLess;
            pendingHudLess = PendingHudLess{};      // one shot, never replayed

            if (!pending.valid || !pending.token || !pending.resource) return;
            if (slDisabled.load(std::memory_order_relaxed)) return;
            if (!Sl.SetTagForFrame) return;

            sl::Resource hudLess(sl::ResourceType::eTex2d, pending.resource, HudLessResourceState);
            hudLess.width        = pending.width;
            hudLess.height       = pending.height;
            hudLess.nativeFormat = pending.format;

            const sl::Extent extent{ 0, 0, pending.width, pending.height };
            const sl::ResourceTag tags[] = {
                sl::ResourceTag(&hudLess, sl::kBufferTypeHUDLessColor,
                                sl::ResourceLifecycle::eValidUntilPresent, &extent),
            };

            const bool dump = !hudLessDumpWritten;
            if (dump) hudLessDumpWritten = true;

            const sl::ViewportHandle viewport(ViewportId);
            const sl::Result result = SubmitTags("post-evaluate HUDLessColor", *pending.token, viewport,
                                                 tags, 1, pending.commandList, dump);

            if (IsFatalResult(result, "slSetTagForFrame(kBufferTypeHUDLessColor)")) {
                DisableSl(std::format("slSetTagForFrame(kBufferTypeHUDLessColor) returned {} ({}). Set "
                                      "[DLSSG] TagHudLess = false to take this tag out again.",
                    static_cast<int>(result), ResultName(result)));
                return;
            }
            ++hudLessTags;
        }
    }

    void Configure(const LogSink& ngxLog, const LogSink& dlssgLog, const Settings& settings)
    {
        if (ngxLog)   ngxSink   = ngxLog;
        if (dlssgLog) dlssgSink = dlssgLog;

        const bool enableFrameGeneration = settings.enableFrameGeneration;

        // Case-insensitive, and anything unrecognised falls back to the safe default
        // instead of silently behaving like the other mode.
        std::string mode = settings.frameTokenMode;
        std::transform(mode.begin(), mode.end(), mode.begin(),
                       [](unsigned char c) { return static_cast<char>(::tolower(c)); });

        bool own = false;
        if (mode == "own")      own = true;
        else if (mode == "sl")  own = false;
        else {
            LogDlssg(std::format("[DLSSG] FrameTokenMode = \"{}\" is not one of \"sl\" / \"own\" - falling back to \"sl\".",
                settings.frameTokenMode));
        }

        useOwnFrameToken.store(own, std::memory_order_release);
        earlyEnableRequested.store(settings.earlyEnable, std::memory_order_release);
        reflexRequested.store(settings.enableReflex, std::memory_order_release);
        reflexBoostRequested.store(settings.reflexBoost, std::memory_order_release);
        reflexFrameLimitUs.store(settings.reflexFpsLimit > 0
                                     ? 1000000u / static_cast<uint32_t>(std::clamp(settings.reflexFpsLimit, 1, 500))
                                     : 0u, std::memory_order_release);
        framesToGenerateRequested.store(static_cast<uint32_t>(std::clamp(settings.framesToGenerate, 1, 5)),
                                        std::memory_order_release);
        menuDetectionRequested.store(settings.fullscreenMenuDetection, std::memory_order_release);
        showOnlyInterpolatedRequested.store(settings.showOnlyInterpolatedFrame, std::memory_order_release);
        retainResourcesRequested.store(settings.retainResourcesWhenOff, std::memory_order_release);
        skipResetRequested.store(settings.skipReset, std::memory_order_release);
        uiRecompositionRequested.store(settings.uiRecomposition, std::memory_order_release);

        // "auto" / "on" / "off" (true/false and 1/0 are accepted aliases); anything
        // unrecognised falls back to auto with a log line instead of a silent guess.
        {
            std::string dilated = settings.motionVectorsDilated;
            std::transform(dilated.begin(), dilated.end(), dilated.begin(),
                           [](unsigned char c) { return static_cast<char>(::tolower(c)); });
            int dilatedMode = -1;
            if (dilated == "on" || dilated == "true" || dilated == "1")        dilatedMode = 1;
            else if (dilated == "off" || dilated == "false" || dilated == "0") dilatedMode = 0;
            else if (dilated != "auto")
                LogDlssg(std::format("[DLSSG] MotionVectorsDilated = \"{}\" is not one of \"auto\" / \"on\" / "
                                     "\"off\" - falling back to \"auto\".", settings.motionVectorsDilated));
            mvDilatedMode.store(dilatedMode, std::memory_order_release);
        }
        mvJitteredRequested.store(settings.motionVectorsJittered, std::memory_order_release);
        tagHudLessRequested.store(settings.tagHudLess, std::memory_order_release);
        hudLessAfterEvaluate.store(settings.hudLessAfterEvaluate, std::memory_order_release);
        submitFromPresent.store(settings.submitFromPresent, std::memory_order_release);
        optionsEveryFrame.store(settings.optionsEveryFrame, std::memory_order_release);
        presentMarkersRequested.store(settings.presentMarkers, std::memory_order_release);
        requestVramEstimate.store(settings.requestVramEstimate, std::memory_order_release);
        // The initial state of the two nullptr tags. The self-disabling on a rejected tag list
        // (TagCore) is untouched by this and can still take them out mid-session.
        nullTagsEnabled.store(settings.nullTags, std::memory_order_release);
        renderSubmitMarkers.store(settings.renderSubmitMarkers, std::memory_order_release);
        ownFgLimiter.store(settings.ownFgLimiter, std::memory_order_release);
        // Not part of Settings: these keys are owned by this module (see markerOnlyAdvanceItem
        // and presentTimingItem).
        markerOnlyAdvance.store(markerOnlyAdvanceItem.Get(), std::memory_order_release);
        presentTimingEnabled.store(presentTimingItem.Get(), std::memory_order_release);
        statePollWindowMs.store(static_cast<uint64_t>(settings.statePollSeconds < 0 ? 0 : settings.statePollSeconds) * 1000ull,
                                std::memory_order_release);

        frameGenerationRequested.store(enableFrameGeneration, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lock(slWatchMutex);
            configureTick = GetTickCount64();
        }
        armed.store(true, std::memory_order_release);

        LogNgx("P4: NGX EvaluateFeature detour armed. It reads Depth, MotionVectors, Jitter, MV.Scale, the render");
        LogNgx("subrect and the reset flag out of the parameters the game passes to DLSS Super Resolution.");
        LogNgx("The original call is always made and its result always returned - the upscaler is not affected.");

        LogDlssg(std::format("[DLSSG] SubmitFromPresent = {}. {}", settings.submitFromPresent ? "true" : "false",
            settings.submitFromPresent
                ? "Frame token, tags, constants and slDLSSGSetOptions go out from the Present detour, immediately "
                  "before the frame is presented - the order OptiScaler's working DLSS-G backend uses (its Present() "
                  "ends with the call that submits all three). The NGX detour only reads the resources and stashes "
                  "them. All tags go out in ONE call with a null command buffer, which sl_core_api.h allows because "
                  "every tag has the eValidUntilPresent life-cycle."
                : "The old order: everything is submitted from the NGX EvaluateFeature detour, a whole render pass "
                  "before the frame is presented. Kept for the A/B comparison; DLSS-G reads tags and constants back "
                  "at present time, so this is the order under which it never generated a frame."));

        if (!settings.nullTags)
            LogDlssg("[DLSSG] NullTags = false: kBufferTypeBackbuffer and kBufferTypeUIColorAndAlpha are NOT tagged at "
                     "all instead of being tagged with a null resource. Streamline registers both as REQUIRED for "
                     "kFeatureDLSS_G, so this is the A/B counter-test of \"an explicit null is better than silence\".");
        if (!settings.renderSubmitMarkers)
            LogDlssg("[DLSSG] RenderSubmitMarkers = false: no eRenderSubmitStart/End pair is sent around our own "
                     "submission. slReflexSleep and the ePresentStart/End pair are unaffected - only the marker pair "
                     "that describes a RENDER submission we do not actually own is dropped.");
        LogDlssg(std::format("[DLSSG] PresentTimingLog = {}. {}", presentTimingItem.Get() ? "true" : "false",
            presentTimingItem.Get()
                ? "One [FG-time] line per second, from the Present detour: p50/p95/max of the four phases of a present "
                  "(gap, submit, present, post), of the single Streamline calls inside them (sleep, setopt, tags, "
                  "const, token), of our own frame-limiter wait (pace), the present thread's own busy percentage and "
                  "the busiest CPU core. It costs four "
                  "QueryPerformanceCounter reads per present and no Streamline, D3D or engine call at all, and it is "
                  "written whether or not frame generation is running so A/B runs stay comparable."
                : "No [FG-time] line; the timing hooks return on a single relaxed load."));

        // Here and nowhere else: the per-core query needs GetModuleHandleW + GetProcAddress, and
        // those take the loader lock. This runs on the diagnostics thread while the game is
        // still starting up, which is the exact opposite of "inside the first present, next to a
        // graphics stack that is still loading its DLLs". Unconditional on purpose - the switch
        // can be turned on later by an INI reload, and this side must not depend on it.
        ResolveCoreQuery();

        // Same reasoning for the pacer's wait primitive: CreateWaitableTimerExW creates a kernel
        // object and may take the loader path, so it happens HERE, on the diagnostics thread,
        // and the present path only ever loads the finished handle. Unconditional on purpose -
        // the switch below and the FG state can both change later, and a missing handle would
        // silently hand the cap back to the limiter Addendum 23 measured.
        CreatePacerTimer();

        LogDlssg(std::format("[DLSSG] Enable = {}. {}", enableFrameGeneration ? "true" : "false",
            enableFrameGeneration
                ? "slDLSSGSetOptions will be called with mode = eOn once the first valid frame arrives."
                : "The data pipeline runs (slSetTagForFrame + slSetConstants every frame) but frame generation "
                  "stays OFF - this is the verification mode."));
        LogDlssg("Requires: DLSS active in the game menu (otherwise there is no NGX call at all). The graphics");
        LogDlssg("  redirection and the Streamline proxy swapchain are brought up automatically with [DLSSG] Enable.");

        LogDlssg(own
            ? "[DLSSG] FrameTokenMode = own: slGetNewFrameToken is called with OUR monotonic counter. The DLSS-G "
              "present path uses Streamline's internal frame index, so the tags and constants of a frame are looked "
              "up under a different number than they were stored under. This is the pre-fix behaviour and is expected "
              "to produce \"missing common constants\" in the SL log."
            : "[DLSSG] FrameTokenMode = sl: slGetNewFrameToken is called with frameIndex = nullptr, so Streamline owns "
              "the frame index. Tags and constants are then stored under exactly the index the DLSS-G present path "
              "reads them back with - this is the fix for \"missing common constants\".");
        LogDlssg("  Exactly one token is taken per NVSDK_NGX_D3D12_EvaluateFeature and reused for slReflexSleep, the PCL");
        LogDlssg("  markers, slSetTagForFrame and slSetConstants. The \"evaluates since last line\" and \"frame tokens\"");
        LogDlssg("  counters in the [BoR][NGX] line must stay equal; if the token count runs ahead, the game evaluates");
        LogDlssg("  more than one view per frame and each of them is being announced to SL as its own frame.");

        LogDlssg(std::format("[DLSSG] EarlyEnable = {}. {}", settings.earlyEnable ? "true" : "false",
            settings.earlyEnable
                ? "slDLSSGSetOptions(eOn) goes out as soon as slSetD3DDevice has succeeded - BEFORE the game creates "
                  "its swapchain, with only mode and numFramesToGenerate set (sl_dlss_g.h marks every size and format "
                  "field \"Optional\"). Reason: Streamline allocates its frame-generation buffers while it builds the "
                  "proxy swapchain and frees them again immediately if DLSS-G is off at that moment, and the first NGX "
                  "EvaluateFeature - the old and only call site - happens seconds after that."
                : "The first slDLSSGSetOptions is the fully specified one from the NGX path, i.e. it arrives AFTER the "
                  "swapchain has been built. This is the old order, kept for the A/B test."));
        LogDlssg("  Both calls are logged and tell each other apart: \"[EARLY, before swapchain creation]\" and "
                 "\"[FULL, with real resolutions]\". Between the two, DLSS-G is on without ever having been given a tag "
                 "or a constant, so Streamline warns about missing common constants once per frame - expected, not an "
                 "error, and folded up by the [BoR][SL-log] sink.");
        LogDlssg(std::format("  A one-off \"FG swapchain buffers: RETAINED / RELEASED AGAIN\" line is written {} s after "
                             "the last \"cloneFakeBuffers: ENTRY\" in Streamline's own log. RETAINED means the frame "
                             "generation buffers survived the swapchain creation - that is the direct test of whether "
                             "the ordering was the problem.", SwapchainVerdictDelayMs / 1000));

        LogDlssg(std::format("[DLSSG] OptionsEveryFrame = {}. {}", settings.optionsEveryFrame ? "true" : "false",
            settings.optionsEveryFrame
                ? "slDLSSGSetOptions is re-sent for EVERY submitted frame once eOn was accepted. Reason (Addendum 20, "
                  "disassembly of dlfgPresent.cpp): presentCommon zero-initialises its per-present options to mode = "
                  "eOff and fills them via a frame-keyed lookup; a miss means no interpolation for that present - "
                  "silently, with DLSSGStatus 0. Both working references send the options every frame. The repeats "
                  "are counted as \"options\" in the periodic [BoR][NGX] line, not logged individually."
                : "slDLSSGSetOptions goes out on change only - the pre-Addendum-20 behaviour, kept for the A/B test. "
                  "Expected result: no frame is ever generated, without any error."));
        LogDlssg(std::format("[DLSSG] PresentMarkers = {}. {}", settings.presentMarkers ? "true" : "false",
            settings.presentMarkers
                ? "ePresentStart goes out immediately before the original Present and ePresentEnd immediately after, "
                  "with the frame's own token. The DLSS-G guide requires the pair with frame indices matching the "
                  "common constants; sl.dlss_g reads sl.param.latency.markerPresentFrame. slReflexSleep follows "
                  "ePresentEnd only while ReflexFpsLimit is 0 - with a limit it blocks and would push the markers a "
                  "frame behind, so it runs at the start of the frame instead."
                : "No present markers - the pre-Addendum-20 behaviour, kept for the A/B test."));

        LogDlssg(std::format("[DLSSG] MarkerOnlyAdvance = {}. {}", markerOnlyAdvanceItem.Get() ? "true" : "false",
            markerOnlyAdvanceItem.Get()
                ? "A marker-only present numbers ITSELF: the frame index is computed as lastRealToken + "
                  "<marker-only presents in this drought> + 1 and passed explicitly to slGetNewFrameToken, and an "
                  "eSimulationStart/End pair goes out on that token before the present markers. This is an "
                  "EXPERIMENT against the hypothesis that Streamline's internal frame counting hangs on the real "
                  "frame chain and stamps every present of a drought with the same index. If the explicit call is "
                  "rejected the path falls back to frameIndex = nullptr and says so once."
                : "The marker-only present takes its token with frameIndex = nullptr, i.e. Streamline keeps owning "
                  "the numbering (the default). Turn this on only if the log actually shows \"MARKER-ONLY TOKEN "
                  "FROZEN\": the one episode that motivated it - \"sl.reflex must be enabled and active 7747 != "
                  "8330\", 31 times over 10.4 s - was Reflex being switched OFF from the overlay for exactly that "
                  "stretch, with the evaluates running at ~55/s throughout. That is a marker chain that was never "
                  "sent, not a frozen token."));
        LogDlssg("  Two numbers settle it in this log: \"token real <n> marker <m>\" in the periodic [BoR][NGX] "
                 "line (the raw sl::FrameToken indices, sl::FrameToken::operator uint32_t) and the one-off \"token "
                 "chain resumed after <k> marker-only presents\" line after every drought. A resume delta of 0 "
                 "means the numbering survived the gap; a negative delta is the backwards jump sl.dlss_g rejects.");
        LogDlssg(std::format("  Per-second FG heartbeat: a \"[FG-hb]\" line is written for every second that had at "
                             "least one marker-only present, a present gap above {} ms, an evaluate gap above {} "
                             "ms, or a change of the frame-generation state (see below). Quiet seconds write "
                             "nothing, so the number of these lines can be counted against the number of visible "
                             "frame-generation glitches. Needs SubmitFromPresent = true and stops after {} lines.",
                             HeartbeatGapMs, HeartbeatGapMs, MaxHeartbeatLines));
        LogDlssg(std::format("    The same line carries the ONE verdict frame generation cannot give itself: if the "
                             "evaluates stop within {} ms of the mod driving r.ScreenPercentage to a new value and "
                             "stay away for more than {} ms while presents keep going, a \"DLSS SUPER RESOLUTION HAS "
                             "STOPPED\" line names the switch, the percentage and [Upscaler] "
                             "UltraPerformanceScreenPercentage. That is this game dropping its own DLSS pass at a low "
                             "screen percentage, not frame generation failing - one line per switch, {} for the "
                             "session.",
                             DroughtLinkMs, DroughtMs, MaxDroughtLines));
        LogDlssg(std::format("    \"dlssg presented/sample min <a> max <b>\" is the blind spot of \"presents\" being "
                             "closed. \"presents\" is counted on the proxy swapchain: one per RENDERED frame, whether "
                             "or not DLSS-G interpolated anything. min/max are instead the smallest and largest "
                             "numFramesActuallyPresented the {} ms state poll returned during that second - 2 while "
                             "frame generation runs, 1 while it does not, 0 for nothing at all.",
                             StateSampleIntervalMs));
        LogDlssg("    HOW TO READ IT: min 2 = frame generation ran through the whole second, so the glitch the "
                 "player saw in it was a pure GAME HITCH, not FG dropping out. min 1 with max 2 = FG cut out and "
                 "came back inside that second, and that 2x->1x->2x transition IS the visible glitch. min 1 and "
                 "max 1 = FG was off for the whole second. min 0 = DLSS-G presented nothing at all in a sample.");
        LogDlssg(std::format("    RESOLUTION LIMIT, honestly: the poll runs every {} ms, so ONE second carries about "
                             "{} samples. A dropout shorter than one poll interval can fall entirely between two "
                             "polls and leave min = max = 2 - an absent state change is therefore NOT proof that FG "
                             "kept running, only that no poll caught it stopping. A state change that IS reported "
                             "happened; a missing one is inconclusive.",
                             StateSampleIntervalMs, HeartbeatWindowMs / StateSampleIntervalMs));
        LogDlssg(std::format("[DLSSG] RequestVramEstimate = {}. {}", settings.requestVramEstimate ? "true" : "false",
            settings.requestVramEstimate
                ? "slDLSSGSetOptions carries eRequestVRAMEstimate so the overlay can show the estimate."
                : "No flags on slDLSSGSetOptions (neither working reference sets any). estimatedVRAMUsageInBytes "
                  "stays 0 BY DESIGN and is not a failure signal - Addendum 20: the estimate is a display value."));

        LogDlssg(std::format("[DLSSG] EnableReflex = {}. {}", settings.enableReflex ? "true" : "false",
            settings.enableReflex
                ? "Reflex options are applied once and slReflexSleep + the PCL markers run per frame, INDEPENDENT of "
                  "the frame-generation switch (changed in Addendum 21: the old coupling meant the overlay's FG-off "
                  "toggle silently took Reflex down with it). There is exactly ONE slReflexSleep per frame; whether it "
                  "runs after the Present (no FPS limit) or at the start of the frame (FPS limit on) is logged whenever "
                  "it changes, together with the deliberate gaps on the first frame."
                : "No slReflexSetOptions / slReflexSleep / slPCLSetMarker call is made at all. DLSS-G may then report "
                  "eFailReflexNotDetectedAtRuntime."));
        LogDlssg(std::format("[DLSSG] ReflexBoost = {}, ReflexFpsLimit = {}. Boost = eLowLatencyWithBoost instead of "
                             "eLowLatency; both are runtime-tunable from the overlay. THE CAP ALWAYS MEANS THE FPS "
                             "THE USER SEES (presented): with 2x frame generation a cap of 240 is 120 rendered and "
                             "240 on screen. 0 = off. Without frame generation presented == rendered and the driver "
                             "limiter (ReflexOptions::frameLimitUs) enforces it exactly as before; a non-zero driver "
                             "limit also moves the frame's slReflexSleep to the START of the frame, because that is "
                             "the sleep that does the waiting and waiting behind the Present desynchronises the "
                             "present markers.",
            settings.reflexBoost ? "true" : "false", settings.reflexFpsLimit));
        LogDlssg(std::format("[DLSSG] OwnFgLimiter = {}. {}", settings.ownFgLimiter ? "true" : "false",
            settings.ownFgLimiter
                ? "While frame generation multiplies the presents, sl.reflex gets frameLimitUs = 0 and the cap is "
                  "held by our own pacer: it waits out (user interval x presents per rendered frame) at the START of "
                  "every client present, with a high-resolution waitable timer and a short spin tail, on an absolute "
                  "deadline series that never pays back a missed frame as a burst. Reason (Addendum 23, one "
                  "instrumented session): sl.reflex's limiter blocks 13-16.6 ms per frame under frame generation "
                  "NO MATTER what cap it is given - a 240 fps cap that should allow 480 presents/s paced to ~83 - "
                  "while frameLimitUs = 0 is measurably healthy. Watch pace[N] in the [FG-time] line: it should sit "
                  "at the interval minus the frame's production time, and sleep[N] should no longer show 13-16 ms."
                : "The pre-Addendum-23 behaviour as an A/B door: the divided interval goes to sl.reflex and the "
                  "frame's slReflexSleep moves to the frame start. The cap then reads as RENDERED again and, per the "
                  "measurement, sl.reflex will hold neither rate."));
        if (!settings.submitFromPresent && settings.ownFgLimiter)
            LogDlssg("[DLSSG] OwnFgLimiter is true but SubmitFromPresent is false: the pacer has no present-path site "
                     "to wait in and stands down for this run. The cap goes to sl.reflex divided as before - i.e. "
                     "this A/B run carries the Addendum 23 defect by construction.");
        LogDlssg(std::format("[DLSSG] FramesToGenerate = {} ({}x requested). The applied value is clamped to the "
                             "numFramesToGenerateMax the driver reports (unknown until the first slDLSSGGetState; "
                             "1, i.e. 2x, until then). FullscreenMenuDetection = {}, ShowOnlyInterpolatedFrame = {}, "
                             "RetainResourcesWhenOff = {}.",
            settings.framesToGenerate, settings.framesToGenerate + 1,
            settings.fullscreenMenuDetection ? "true" : "false",
            settings.showOnlyInterpolatedFrame ? "true" : "false",
            settings.retainResourcesWhenOff ? "true" : "false"));

        LogDlssg(std::format("[DLSSG] TagHudLess = {}. Streamline registers FOUR required tags for kFeatureDLSS_G "
                             "(Depth, MotionVectors, HUDLessColor, UIColorAndAlpha); only the first two were ever "
                             "supplied, which is the reason DLSS-G accepted eOn but never presented a generated frame. {}",
            settings.tagHudLess ? "true" : "false",
            settings.tagHudLess
                ? "The NGX \"Output\" resource - the finished upscaled image before the UI is composed onto it - is "
                  "now tagged as kBufferTypeHUDLessColor. UIColorAndAlpha and Backbuffer go out with resource = "
                  "nullptr, the explicit \"not provided\"."
                : "The HUDLessColor tag is OFF - this is the pre-fix behaviour, kept for the A/B test."));
        LogDlssg(std::format("[DLSSG] HudLessAfterEvaluate = {}. {}", settings.hudLessAfterEvaluate ? "true" : "false",
            settings.hudLessAfterEvaluate
                ? "The HUDLessColor tag is set AFTER the original NVSDK_NGX_D3D12_EvaluateFeature, in a second "
                  "slSetTagForFrame with the SAME frame token. Reason: before that call the Output resource still "
                  "holds the previous frame's image and the upscaler is about to overwrite it, which is exactly what "
                  "the eValidUntilPresent life-cycle promises will NOT happen. Depth and MotionVectors stay in the "
                  "first call - they are inputs and have to be tagged before the pass that reads them."
                : "The HUDLessColor tag is bundled into the pre-evaluate call, the way the NativeDLSSG proxy did it. "
                  "One call, but the tagged content is one frame stale at tag time."));

        LogDlssg(std::format("[DLSSG] StatePollSeconds = {}. slDLSSGGetState is CALLED every {} ms, from the game's own "
                             "render thread inside the NGX EvaluateFeature detour, and the samples are summed up into a "
                             "line every {} ms. Every line is written for the first {} s, after that only when the "
                             "status bits or the presented-frame count change.",
            settings.statePollSeconds, StateSampleIntervalMs, ReportIntervalMs, settings.statePollSeconds));
        LogDlssg("  The query deliberately does NOT run on a timer thread of its own: sl_dlss_g.h requires it on the "
                 "present thread, and numFramesActuallyPresented counts \"since the last slDLSSGGetState call\", so a "
                 "second reader anywhere would consume the very frames the first one is trying to count. The thread ids "
                 "involved are logged once on the first query.");
        LogDlssg("  Alongside every state line a \"real rendered frames/s\" line is written. That number is counted by us "
                 "in the NGX detour and owes nothing to Streamline: it is how many frames the game REALLY renders per "
                 "second. Hold your FPS overlay next to it - roughly double means frame generation is working, equal "
                 "means it is not.");
        LogDlssg(std::format("A one-off \"FG VERDICT:\" line is written {} s after DLSS-G was switched on.",
            VerdictDelayMs / 1000));
    }

    bool Armed()
    {
        return armed.load(std::memory_order_acquire);
    }

    void OnStreamlineDeviceSet() noexcept
    {
        try {
            EarlyReflexOff();
        }
        catch (...) {
            LogDlssg("the EARLY slReflexSetOptions(eOff) raised a C++ exception - skipped. The per-frame Reflex "
                     "path is unaffected.");
        }

        try {
            EnableEarly();
        }
        catch (...) {
            // Deliberately not DisableSl(): the early call is an ordering experiment, not a
            // part of the per-frame chain, and it must not be able to take that chain down.
            LogDlssg("the EARLY slDLSSGSetOptions raised a C++ exception - skipped. The per-frame pipeline and the "
                     "later, fully specified call are unaffected.");
        }
    }

    void OnStreamlineLogLine(std::string_view message) noexcept
    {
        if (!armed.load(std::memory_order_relaxed)) return;
        if (message.empty()) return;

        try {
            ObserveSlLine(message);
        }
        catch (...) {
        }
    }

    void OnEvaluateFeature(void* commandList, const void* ngxParameters) noexcept
    {
        if (!armed.load(std::memory_order_relaxed)) return;
        if (!ngxParameters) return;

        try {
            Process(commandList, static_cast<const NVSDK_NGX_Parameter*>(ngxParameters));
        }
        catch (...) {
            DisableSl("the per-frame work raised a C++ exception");
        }
    }

    void OnEvaluateFeatureDone() noexcept
    {
        if (!armed.load(std::memory_order_relaxed)) return;

        try {
            ProcessAfterEvaluate();
        }
        catch (...) {
            DisableSl("the post-evaluate HUDLessColor tag raised a C++ exception");
        }
    }

    void OnPresent() noexcept
    {
        if (!armed.load(std::memory_order_relaxed)) return;
        if (!submitFromPresent.load(std::memory_order_relaxed)) return;

        try {
            SubmitFromPresent();
        }
        catch (...) {
            DisableSl("the present-path submission raised a C++ exception");
        }
    }

    void OnPresentCompleted() noexcept
    {
        if (!armed.load(std::memory_order_relaxed)) return;

        // Only ever non-null when SubmitFromPresent sent ePresentStart for this present.
        sl::FrameToken* token = pendingPresentToken.exchange(nullptr, std::memory_order_acq_rel);
        if (!token) return;
        if (slDisabled.load(std::memory_order_relaxed)) return;

        try {
            if (Sl.PclSetMarker) Sl.PclSetMarker(sl::PCLMarker::ePresentEnd, *token);
            // The sleep only belongs here while the Reflex frame limiter is OFF - then it
            // returns immediately and is where OptiScaler's working backend calls it. With a
            // limit set it would really block on the present thread and push the PCL markers
            // a frame behind sl.dlss_g's presents, so ReflexBeginFrame already took this
            // frame's sleep at the frame start and left the flag clear. Either way it is
            // exactly one slReflexSleep per frame.
            if (presentSleepOwed.exchange(false, std::memory_order_acq_rel)) {
                // [FG-time] sleep. This is the placement the "post" phase is dominated by
                // whenever it is wide, so the sleep has to be separable from the markers.
                TimingScope sleepTiming(TsSleep);
                if (Sl.ReflexSleep) Sl.ReflexSleep(*token);
            }
        }
        catch (...) {
            DisableSl("the post-present marker/sleep raised a C++ exception");
        }
    }

    bool PresentTimingActive() noexcept
    {
        return presentTimingEnabled.load(std::memory_order_relaxed);
    }

    void NotePresentTiming(int64_t enter, int64_t beforeForward, int64_t afterForward, int64_t done) noexcept
    {
        // One relaxed load and out when the switch is off. Deliberately NOT gated on armed(),
        // SubmitFromPresent or the frame-generation state: the whole point of the line is to be
        // comparable across A/B runs, including runs in which nothing is submitted at all.
        if (!presentTimingEnabled.load(std::memory_order_relaxed)) return;

        try {
            NoteTimingFrame(enter, beforeForward, afterForward, done);
        }
        catch (...) {
            // Only the once-per-second flush can throw at all (std::format allocates). It is a
            // diagnostic, so it switches ITSELF off instead of touching the feeding pipeline.
            presentTimingEnabled.store(false, std::memory_order_relaxed);
            try {
                LogDlssg("[FG-time] switched OFF: the per-second aggregation raised a C++ exception. Nothing else is "
                         "affected - no Streamline call is made from this path.");
            }
            catch (...) {
            }
        }
    }

    Status GetStatus()
    {
        Status status{};
        status.armed             = armed.load(std::memory_order_relaxed);
        status.frameGenerationOn = frameGenerationRequested.load(std::memory_order_relaxed);
        status.slDisabled        = slDisabled.load(std::memory_order_relaxed);
        status.optionsAccepted   = dlssgOnAccepted.load(std::memory_order_relaxed);

        // A copy, not a move: the two-second reporter owns the counters in there and resets
        // them when it takes its own snapshot. Reading them here must leave that untouched.
        StateSnapshot snap{};
        {
            std::scoped_lock lock(stateMutex);
            snap = sharedState;
        }

        status.everQueried         = snap.everQueried;
        status.framesPresented     = snap.presentedLast;
        status.framesPresentedPeak = snap.presentedPeak;
        status.vramBytes           = snap.vramBytes;
        status.statusText          = snap.everQueried
            ? DescribeDlssgStatus(static_cast<sl::DLSSGStatus>(snap.statusBits))
            : std::string("slDLSSGGetState has not answered yet");

        status.reflexOn             = reflexRequested.load(std::memory_order_relaxed);
        status.reflexBoost          = reflexBoostRequested.load(std::memory_order_relaxed);
        const uint32_t limitUs      = reflexFrameLimitUs.load(std::memory_order_relaxed);
        status.reflexFpsLimit       = limitUs == 0 ? 0 : static_cast<int>(1000000u / limitUs);
        status.framesToGenerate     = framesToGenerateRequested.load(std::memory_order_relaxed);
        status.generateMax          = snap.everQueried ? snap.generateMax : 0;
        status.dynamicMfgSupported  = snap.dynamicMfg;
        status.menuDetection        = menuDetectionRequested.load(std::memory_order_relaxed);
        status.showOnlyInterpolated = showOnlyInterpolatedRequested.load(std::memory_order_relaxed);
        status.skipReset            = skipResetRequested.load(std::memory_order_relaxed);
        status.uiRecomposition      = uiRecompositionRequested.load(std::memory_order_relaxed);
        status.mvDilated            = mvDilatedMode.load(std::memory_order_relaxed);
        status.mvJittered           = mvJitteredRequested.load(std::memory_order_relaxed);

        return status;
    }

    void SetFrameGeneration(bool enabled) noexcept
    {
        if (!armed.load(std::memory_order_relaxed))
            return;

        const bool previous = frameGenerationRequested.exchange(enabled, std::memory_order_relaxed);
        if (previous == enabled)
            return;

        // Nothing is called into Streamline from here. The options path runs on the thread that
        // owns the call, notices that the mode no longer matches what it last applied, and
        // sends eOn or eOff there. On the present path that is the NEXT PRESENT, with or
        // without a new frame behind it (ApplyModeChangeWithoutFrame): a toggle used in a menu
        // used to wait for the next NGX evaluate, which was measured 16.4 s later.
        LogDlssg(std::format("the overlay switched frame generation {}. The next present applies it{}.",
            enabled ? "ON" : "OFF",
            submitFromPresent.load(std::memory_order_relaxed)
                ? " - a present without a new frame is enough, the cached extent is used"
                : " (SubmitFromPresent = false: the next NGX evaluate call applies it)"));
    }

    // The remaining overlay knobs. Same contract as SetFrameGeneration: only an atomic is
    // written here, and the per-frame path notices the change and makes the Streamline call
    // on the thread that owns it (ApplyReflexOptions / ApplyOptions).

    void SetReflex(bool enabled) noexcept
    {
        if (!armed.load(std::memory_order_relaxed)) return;
        const bool previous = reflexRequested.exchange(enabled, std::memory_order_relaxed);
        if (previous == enabled) return;
        LogDlssg(std::format("the overlay switched Reflex {}. The next frame {}.",
            enabled ? "ON" : "OFF",
            enabled ? "applies eLowLatency (or boost) and resumes slReflexSleep + the PCL markers"
                    : "sends slReflexSetOptions(eOff) and stops slReflexSleep + the PCL markers. NOTE: "
                      "DLSS-G requires Reflex; with frame generation on it will report "
                      "eFailReflexNotDetectedAtRuntime and stop interpolating"));
    }

    void SetReflexBoost(bool enabled) noexcept
    {
        if (!armed.load(std::memory_order_relaxed)) return;
        const bool previous = reflexBoostRequested.exchange(enabled, std::memory_order_relaxed);
        if (previous == enabled) return;
        LogDlssg(std::format("the overlay switched Reflex boost {}.", enabled ? "ON" : "OFF"));
    }

    void SetReflexFpsLimit(int fps) noexcept
    {
        if (!armed.load(std::memory_order_relaxed)) return;
        const uint32_t limitUs = fps > 0 ? 1000000u / static_cast<uint32_t>(std::clamp(fps, 1, 500)) : 0u;
        const uint32_t previous = reflexFrameLimitUs.exchange(limitUs, std::memory_order_relaxed);
        if (previous == limitUs) return;
        LogDlssg(limitUs == 0
            ? std::string("the overlay removed the FPS limit. Our own pacer disengages and slReflexSleep goes back to "
                          "the post-Present site (or stays there), where it returns immediately.")
            : std::format("the overlay set the FPS limit to {} fps ({} us) - this caps the PRESENTED rate, the one "
                          "the user sees; at the current {} present(s) per rendered frame that is {} fps rendered. "
                          "Who enforces it is "
                          "logged by the next frame: our own pacer while frame generation multiplies the presents "
                          "([DLSSG] OwnFgLimiter), otherwise ReflexOptions::frameLimitUs - and that one does its "
                          "waiting inside slReflexSleep, which then runs at the START of the frame instead of after "
                          "the Present (a blocking sleep behind the Present makes sl.dlss_g reject the present "
                          "markers as one frame stale).",
                          fps, limitUs, ReflexPresentsPerFrame(),
                          static_cast<uint32_t>(fps) / ReflexPresentsPerFrame()));
    }

    void SetFramesToGenerate(int frames) noexcept
    {
        if (!armed.load(std::memory_order_relaxed)) return;
        const uint32_t wanted = static_cast<uint32_t>(std::clamp(frames, 1, 5));
        const uint32_t previous = framesToGenerateRequested.exchange(wanted, std::memory_order_relaxed);
        if (previous == wanted) return;
        LogDlssg(std::format("the overlay set FramesToGenerate to {} ({}x). Applied clamped to the driver's "
                             "numFramesToGenerateMax ({}) on the next options call, which also re-divides the "
                             "Reflex frame limiter for the new number of presents per rendered frame.",
            wanted, wanted + 1, generateMaxSeen.load(std::memory_order_relaxed)));
    }

    void SetFullscreenMenuDetection(bool enabled) noexcept
    {
        if (!armed.load(std::memory_order_relaxed)) return;
        const bool previous = menuDetectionRequested.exchange(enabled, std::memory_order_relaxed);
        if (previous == enabled) return;
        LogDlssg(std::format("the overlay switched eEnableFullscreenMenuDetection {}.", enabled ? "ON" : "OFF"));
    }

    void SetShowOnlyInterpolatedFrame(bool enabled) noexcept
    {
        if (!armed.load(std::memory_order_relaxed)) return;
        const bool previous = showOnlyInterpolatedRequested.exchange(enabled, std::memory_order_relaxed);
        if (previous == enabled) return;
        LogDlssg(std::format("the overlay switched eShowOnlyInterpolatedFrame {} - every presented frame is {} a "
                             "generated one.", enabled ? "ON" : "OFF", enabled ? "now" : "no longer"));
    }

    void SetSkipReset(bool enabled) noexcept
    {
        if (!armed.load(std::memory_order_relaxed)) return;
        const bool previous = skipResetRequested.exchange(enabled, std::memory_order_relaxed);
        if (previous == enabled) return;
        LogDlssg(std::format("the overlay switched SkipReset {} - the game's NGX reset flag is {} forwarded to "
                             "the common constants.", enabled ? "ON" : "OFF", enabled ? "NO LONGER" : "again"));
    }

    void SetUiRecomposition(bool enabled) noexcept
    {
        if (!armed.load(std::memory_order_relaxed)) return;
        const bool previous = uiRecompositionRequested.exchange(enabled, std::memory_order_relaxed);
        if (previous == enabled) return;
        LogDlssg(std::format("the overlay switched enableUserInterfaceRecomposition {}. Applied with the next "
                             "options call; DLSS-G {} to reconstruct the UI region itself (our UIColorAndAlpha "
                             "tag is a null resource).", enabled ? "ON" : "OFF",
            enabled ? "is asked" : "is no longer asked"));
    }

    void SetMotionVectorsDilated(int mode) noexcept
    {
        if (!armed.load(std::memory_order_relaxed)) return;
        const int wanted = std::clamp(mode, -1, 1);
        const int previous = mvDilatedMode.exchange(wanted, std::memory_order_relaxed);
        if (previous == wanted) return;
        LogDlssg(std::format("the overlay set motionVectorsDilated to {} - applied with the next frame's constants.",
            wanted < 0 ? "AUTO (from the MV resolution)" : wanted == 1 ? "forced ON" : "forced OFF"));
    }

    void SetMotionVectorsJittered(bool enabled) noexcept
    {
        if (!armed.load(std::memory_order_relaxed)) return;
        const bool previous = mvJitteredRequested.exchange(enabled, std::memory_order_relaxed);
        if (previous == enabled) return;
        LogDlssg(std::format("the overlay switched motionVectorsJittered {} - the MVs are {} declared to carry "
                             "the TAA jitter.", enabled ? "ON" : "OFF", enabled ? "now" : "no longer"));
    }

    void WriteBackToConfig()
    {
        if (!armed.load(std::memory_order_acquire))
            return;

        Config::DlssgEnable = frameGenerationRequested.load(std::memory_order_relaxed);
        Config::DlssgEnableReflex = reflexRequested.load(std::memory_order_relaxed);
        Config::DlssgReflexBoost = reflexBoostRequested.load(std::memory_order_relaxed);

        // The atomic holds microseconds because that is what ReflexOptions wants; the INI
        // holds the FPS the user typed. Same inverse GetStatus() already shows in the overlay.
        const uint32_t limitUs = reflexFrameLimitUs.load(std::memory_order_relaxed);
        Config::DlssgReflexFpsLimit = limitUs == 0 ? 0 : static_cast<int>(1000000u / limitUs);

        Config::DlssgFramesToGenerate =
            static_cast<int>(framesToGenerateRequested.load(std::memory_order_relaxed));
        Config::DlssgFullscreenMenuDetection = menuDetectionRequested.load(std::memory_order_relaxed);
        Config::DlssgShowOnlyInterpolatedFrame = showOnlyInterpolatedRequested.load(std::memory_order_relaxed);
        Config::DlssgRetainResourcesWhenOff = retainResourcesRequested.load(std::memory_order_relaxed);
        Config::DlssgSkipReset = skipResetRequested.load(std::memory_order_relaxed);
        Config::DlssgUiRecomposition = uiRecompositionRequested.load(std::memory_order_relaxed);

        const int dilated = mvDilatedMode.load(std::memory_order_relaxed);
        Config::DlssgMotionVectorsDilated = std::string(dilated < 0 ? "auto" : dilated == 1 ? "on" : "off");
        Config::DlssgMotionVectorsJittered = mvJitteredRequested.load(std::memory_order_relaxed);
    }

    void ApplyConfigSnapshot()
    {
        if (!armed.load(std::memory_order_acquire))
            return;

        // Deliberately the Set* functions rather than raw stores: they clamp, they skip the
        // work when nothing changed, and they log the change the same way an overlay edit
        // would - so a reload that moves a value is visible in the log instead of silent.
        SetFrameGeneration(Config::DlssgEnable.Get());
        SetReflex(Config::DlssgEnableReflex.Get());
        SetReflexBoost(Config::DlssgReflexBoost.Get());
        SetReflexFpsLimit(Config::DlssgReflexFpsLimit.Get());
        SetFramesToGenerate(Config::DlssgFramesToGenerate.Get());
        SetFullscreenMenuDetection(Config::DlssgFullscreenMenuDetection.Get());
        SetShowOnlyInterpolatedFrame(Config::DlssgShowOnlyInterpolatedFrame.Get());
        SetSkipReset(Config::DlssgSkipReset.Get());
        SetUiRecomposition(Config::DlssgUiRecomposition.Get());
        SetMotionVectorsJittered(Config::DlssgMotionVectorsJittered.Get());

        // Same for MarkerOnlyAdvance: no setter, no overlay entry - a diagnostic switch that
        // is read on the next marker-only present. The "failed" latch is deliberately NOT
        // cleared here; a Streamline that rejected an explicit index once will reject it again.
        {
            const bool wanted   = markerOnlyAdvanceItem.Get();
            const bool previous = markerOnlyAdvance.exchange(wanted, std::memory_order_relaxed);
            if (previous != wanted) {
                markerOnlyAdvanceExplained.store(false, std::memory_order_relaxed);
                LogDlssg(std::format("[DLSSG] MarkerOnlyAdvance is now {} - the next marker-only present {}.",
                    wanted ? "true" : "false",
                    wanted ? "numbers itself and sends an eSimulationStart/End pair"
                           : "goes back to frameIndex = nullptr"));
            }
        }

        // Same for PresentTimingLog: a diagnostic switch with no setter and no overlay entry,
        // read once per present. A re-enable asks the present thread for a clean restart rather
        // than resetting its state from here - see timingRestartPending.
        {
            const bool wanted   = presentTimingItem.Get();
            const bool previous = presentTimingEnabled.exchange(wanted, std::memory_order_relaxed);
            if (previous != wanted) {
                if (wanted) timingRestartPending.store(true, std::memory_order_relaxed);
                LogDlssg(std::format("[DLSSG] PresentTimingLog is now {} - the [FG-time] line {}.",
                    wanted ? "true" : "false",
                    wanted ? "resumes with the next present, on a fresh window"
                           : "stops; nothing is collected any more"));
            }
        }

        // RetainResourcesWhenOff has no setter (it is only read when an eOff goes out), so
        // it is the one value that is stored directly.
        retainResourcesRequested.store(Config::DlssgRetainResourcesWhenOff.Get(), std::memory_order_relaxed);

        // OwnFgLimiter, same shape again: no setter, no overlay entry, read by the pacer on the
        // next present. Nothing has to push the LIMITER side after this - both halves follow by
        // themselves. The flip moves what EffectiveReflexLimitUs returns (pacer active -> 0,
        // inactive -> the user interval divided by the presents per rendered frame), and
        // ApplyReflexOptions compares against appliedReflexLimitUs, i.e. against exactly that
        // effective value, so the next frame's call re-sends instead of early-outing. The pacer's
        // half reads the atomic through OwnPacerIntervalUs and engages or disengages with its own
        // line. With ReflexFpsLimit = 0 both sides stay 0 and nothing moves, which is correct -
        // there is no cap for either of them to hold.
        {
            const bool wanted   = Config::DlssgOwnFgLimiter.Get();
            const bool previous = ownFgLimiter.exchange(wanted, std::memory_order_relaxed);
            if (previous != wanted) {
                LogDlssg(std::format("[DLSSG] OwnFgLimiter is now {} - {}.", wanted ? "true" : "false",
                    wanted ? "the pacer takes the cap over on the next present and sl.reflex is sent frameLimitUs 0"
                           : "the cap goes back to sl.reflex's own limiter (the divided interval) and the pacer "
                             "disengages on the next present"));
            }
        }

        // Same tolerant parse as Configure(); an unrecognised value falls back to auto
        // rather than guessing.
        std::string dilated = Config::DlssgMotionVectorsDilated.Get();
        std::transform(dilated.begin(), dilated.end(), dilated.begin(),
                       [](unsigned char c) { return static_cast<char>(::tolower(c)); });
        SetMotionVectorsDilated(
            (dilated == "on" || dilated == "true" || dilated == "1") ? 1
            : (dilated == "off" || dilated == "false" || dilated == "0") ? 0
            : -1);
    }
}
