#include "stdafx.h"
#include "globals.h"
#include "swapchain.h"
// Only for the two INI round-trip functions at the bottom; the Present path reads the
// atomic, never an INI item.
#include "config.h"
#include "dlssg.h"
#include "streamline.h"
#include "viewstate.h"

// Like gfxinit.cpp, the Direct3D headers stay inside this translation unit and nothing
// links against dxgi.lib: every call goes through a vtable of an object we were handed,
// so the ASI gains no new static import.
#include <dxgi1_6.h>
#include <d3d12.h>

namespace SwapChainFix
{
    namespace
    {
        //
        // ------------------------------------------------------------- vtable indices
        //
        // Plain COM vtable order. safetyhook::VmtHook::hook_method already skips the MSVC
        // RTTI header, so these are the indices as they are counted in the interface
        // declaration itself: IUnknown first, then each interface in inheritance order.
        //
        // IDXGIFactory chain - the same numbering gfxinit.cpp:267 already dumps, which is
        // where these two were read off and confirmed against the running process.
        constexpr size_t IndexCreateSwapChain        = 10;  // IDXGIFactory
        constexpr size_t IndexCreateSwapChainForHwnd = 15;  // IDXGIFactory2

        // IDXGISwapChain chain: IUnknown 0-2, IDXGIObject 3-6, IDXGIDeviceSubObject 7,
        // IDXGISwapChain 8-17, IDXGISwapChain1 18-28, IDXGISwapChain2 29-35,
        // IDXGISwapChain3 36-39.
        constexpr size_t IndexPresent                = 8;
        constexpr size_t IndexResizeBuffers          = 13;
        constexpr size_t IndexPresent1               = 22;
        constexpr size_t IndexResizeBuffers1         = 39;

        using CreateSwapChainFn = HRESULT (STDMETHODCALLTYPE*)(
            IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
        using CreateSwapChainForHwndFn = HRESULT (STDMETHODCALLTYPE*)(
            IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*,
            const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);
        using PresentFn = HRESULT (STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
        using Present1Fn = HRESULT (STDMETHODCALLTYPE*)(
            IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
        using ResizeBuffersFn = HRESULT (STDMETHODCALLTYPE*)(
            IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
        using ResizeBuffers1Fn = HRESULT (STDMETHODCALLTYPE*)(
            IDXGISwapChain3*, UINT, UINT, UINT, DXGI_FORMAT, UINT, const UINT*, IUnknown* const*);

        //
        // -------------------------------------------------------------------- plumbing
        //

        std::mutex Mutex;
        LogSink LogSinkFn;
        Settings Config;
        std::atomic<bool> Configured{ false };

        // Read from the render thread on every Present, written once during setup.
        std::atomic<bool> CallBackBufferIndex{ false };
        std::atomic<bool> SwapChainIsVersion3{ false };
        std::atomic<bool> LoggedFirstPresent{ false };

        // The vsync override ([DLSSG] ForceVsync / the overlay). -1 leaves the game's
        // values alone; the last values the GAME passed are recorded either way so the
        // overlay can show what is being overridden.
        std::atomic<int>      ForceVsyncMode{ -1 };
        std::atomic<unsigned> GameSyncInterval{ 0 };
        std::atomic<unsigned> GamePresentFlags{ 0 };
        std::atomic<bool>     VsyncOverrideLogged{ false };

        // [DLSSG] AllowTearing. TearingFlagAdded means DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING
        // went onto the creation flags, which is the precondition for the present flag.
        // The windowed state gates the present flag - DXGI rejects tearing in exclusive
        // fullscreen - and is re-checked periodically because SetFullscreenState is not
        // hooked and the game could toggle it during play.
        // One-shot latch for the [DLSSG] SlSetFeatureLoaded refusal line: a factory that keeps
        // creating swapchains must not fill the log with the same unavailability.
        std::atomic<bool>     FeatureLoadedUnavailableLogged{ false };

        std::atomic<bool>     TearingFlagAdded{ false };
        std::atomic<bool>     SwapChainWindowed{ true };
        std::atomic<unsigned> PresentsSinceFullscreenCheck{ 0 };

        // What the overlay reads once per frame. Atomics rather than a lock: the present
        // thread must not wait on the setup mutex for a status line.
        std::atomic<unsigned> RequestedByGame{ 0 };
        std::atomic<unsigned> ActualBuffers{ 0 };
        std::atomic<uint64_t> PresentCount{ 0 };
        std::atomic<bool>     FactoryHooked{ false };
        std::atomic<bool>     SwapChainHooked{ false };

        void Log(std::string_view message)
        {
            if (LogSinkFn)
                LogSinkFn(message);
        }

        struct FactoryHooks
        {
            safetyhook::VmtHook vmt;
            safetyhook::VmHook  createSwapChain;
            safetyhook::VmHook  createSwapChainForHwnd;
            void*               originalVtable = nullptr;
            bool                valid = false;
        };

        struct SwapChainHooks
        {
            safetyhook::VmtHook vmt;
            safetyhook::VmHook  present;
            safetyhook::VmHook  present1;
            safetyhook::VmHook  resizeBuffers;
            safetyhook::VmHook  resizeBuffers1;
            void*               originalVtable = nullptr;
            bool                valid = false;
        };

        FactoryHooks   Factory;
        SwapChainHooks SwapChain;

        void* VtableOf(void* object)
        {
            return object ? *reinterpret_cast<void**>(object) : nullptr;
        }

        //
        // --------------------------------------------------------- description handling
        //

        const char* SwapEffectName(DXGI_SWAP_EFFECT effect)
        {
            switch (effect) {
            case DXGI_SWAP_EFFECT_DISCARD:         return "DISCARD (blt model)";
            case DXGI_SWAP_EFFECT_SEQUENTIAL:      return "SEQUENTIAL (blt model)";
            case DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL: return "FLIP_SEQUENTIAL";
            case DXGI_SWAP_EFFECT_FLIP_DISCARD:    return "FLIP_DISCARD";
            default:                               return "unknown";
            }
        }

        // Raises the buffer count and reports what it did. Returns true when the value was
        // changed, so the caller can log the correction exactly once per creation.
        //
        // The swap effect is deliberately only reported, never rewritten. DLSS-G needs the
        // flip model, but a DX12 swapchain is always flip - and silently changing the
        // presentation model of a game that asked for something else is the kind of repair
        // that breaks more than it fixes. If a blt-model swapchain ever shows up here, the
        // log says so and the run can be judged on that.
        bool RaiseBufferCount(UINT& bufferCount, DXGI_SWAP_EFFECT swapEffect, const char* origin)
        {
            const unsigned wanted = Config.minBackBuffers;
            if (wanted == 0)
                return false;

            if (swapEffect == DXGI_SWAP_EFFECT_DISCARD || swapEffect == DXGI_SWAP_EFFECT_SEQUENTIAL) {
                Log(std::format("{}: the swapchain uses {} - DLSS-G requires the flip model. "
                                "The buffer count is still raised, but frame generation is unlikely to start.",
                                origin, SwapEffectName(swapEffect)));
            }

            if (bufferCount >= wanted)
                return false;

            const UINT before = bufferCount;
            bufferCount = wanted;
            Log(std::format("{}: BufferCount {} -> {}. This is the correction Addendum 6 named as the first "
                            "suspect; DLSS-G has nowhere to place a generated frame with fewer than three.",
                            origin, before, bufferCount));
            return true;
        }

        // [DLSSG] AllowTearing: puts DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING on the creation
        // flags when the OS supports it. Without the creation flag the present flag is
        // illegal, so this is the half that has to happen here; the present half sits in
        // ApplyForceVsync and only fires while ForceVsync = 0 and the chain is windowed.
        void MaybeAddTearingFlag(IUnknown* factory, UINT& flags, const char* origin)
        {
            if (!Config.allowTearing)
                return;

            if (flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) {
                Log(std::format("{}: the game already asks for ALLOW_TEARING itself.", origin));
                TearingFlagAdded.store(true, std::memory_order_relaxed);
                return;
            }

            BOOL supported = FALSE;
            IDXGIFactory5* factory5 = nullptr;
            if (factory && SUCCEEDED(factory->QueryInterface(IID_PPV_ARGS(&factory5))) && factory5) {
                if (FAILED(factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING,
                                                         &supported, sizeof(supported))))
                    supported = FALSE;
                factory5->Release();
            }

            if (!supported) {
                Log(std::format("{}: AllowTearing = true, but the OS/driver reports no tearing support - "
                                "the creation flags stay untouched.", origin));
                return;
            }

            flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
            TearingFlagAdded.store(true, std::memory_order_relaxed);
            Log(std::format("{}: DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING added to the creation flags. Presents "
                            "carry DXGI_PRESENT_ALLOW_TEARING while ForceVsync = 0 and the chain is windowed; "
                            "ResizeBuffers keeps the flag.", origin));
        }

        //
        // ------------------------------------------------------------ swapchain detours
        //

        // Applies [DLSSG] ForceVsync to one present. DXGI_PRESENT_TEST probes are left
        // alone - they are occlusion queries, not presents. Forcing ON also strips
        // DXGI_PRESENT_ALLOW_TEARING: DXGI rejects the flag with a non-zero sync
        // interval. Forcing OFF zeroes the interval and - only when [DLSSG] AllowTearing
        // put DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING on the creation flags and the swapchain
        // is windowed - adds the present flag, so the uncapped present really tears
        // instead of blocking on the refresh.
        void ApplyForceVsync(IDXGISwapChain* self, UINT& syncInterval, UINT& flags)
        {
            if (flags & DXGI_PRESENT_TEST)
                return;

            GameSyncInterval.store(syncInterval, std::memory_order_relaxed);
            GamePresentFlags.store(flags, std::memory_order_relaxed);

            const int mode = ForceVsyncMode.load(std::memory_order_relaxed);
            if (mode < 0)
                return;

            const UINT beforeInterval = syncInterval;
            const UINT beforeFlags    = flags;

            if (mode == 1) {
                if (syncInterval == 0) syncInterval = 1;
                flags &= ~static_cast<UINT>(DXGI_PRESENT_ALLOW_TEARING);
            }
            else {
                syncInterval = 0;

                if (TearingFlagAdded.load(std::memory_order_relaxed)) {
                    // SetFullscreenState is not hooked, so the windowed gate is re-read
                    // from the swapchain itself once every ~2 s of presents. A stale
                    // "windowed" for that window would make DXGI fail the present with
                    // DXGI_ERROR_INVALID_CALL - visible, but self-healing on the next
                    // check; a stale "fullscreen" merely skips tearing for the window.
                    if (PresentsSinceFullscreenCheck.fetch_add(1, std::memory_order_relaxed) % 120 == 0) {
                        BOOL fullscreen = FALSE;
                        if (SUCCEEDED(self->GetFullscreenState(&fullscreen, nullptr)))
                            SwapChainWindowed.store(!fullscreen, std::memory_order_relaxed);
                    }
                    if (SwapChainWindowed.load(std::memory_order_relaxed))
                        flags |= DXGI_PRESENT_ALLOW_TEARING;
                }
            }

            if ((beforeInterval != syncInterval || beforeFlags != flags)
                && !VsyncOverrideLogged.exchange(true, std::memory_order_relaxed)) {
                Log(std::format("ForceVsync = {}: Present(syncInterval {}, flags 0x{:X}) is being rewritten to "
                                "(syncInterval {}, flags 0x{:X}). Logged once; the override stays active until "
                                "changed in the overlay.", mode, beforeInterval, beforeFlags, syncInterval, flags));
            }
        }

        void TouchBackBufferIndex(IDXGISwapChain* self)
        {
            if (!CallBackBufferIndex.load(std::memory_order_relaxed))
                return;
            if (!SwapChainIsVersion3.load(std::memory_order_relaxed))
                return;

            // Safe without a QueryInterface: the interface chain is single inheritance and
            // this object answered to IID_IDXGISwapChain3 when it was hooked. Calling it is
            // the whole point - sl_dlss_g.h reports eFailGetCurrentBackBufferIndexNotCalled
            // when a D3D integration never does, and Unreal never does.
            reinterpret_cast<IDXGISwapChain3*>(self)->GetCurrentBackBufferIndex();
        }

        // The four [FG-time] stamps of one present (DlssG::NotePresentTiming). Raw QPC ticks:
        // the conversion needs the frequency, and that belongs on the side that aggregates.
        // Two instructions per call, no allocation, nothing to fail - and called only for a real
        // present with the switch on: an occlusion probe never reaches the composition either,
        // and [DLSSG] PresentTimingLog = false must not cost even these four reads.
        int64_t PresentTimestamp() noexcept
        {
            LARGE_INTEGER value{};
            QueryPerformanceCounter(&value);
            return value.QuadPart;
        }

        HRESULT STDMETHODCALLTYPE Present_Detour(IDXGISwapChain* self, UINT syncInterval, UINT flags)
        {
            const bool realPresent = (flags & DXGI_PRESENT_TEST) == 0;

            // [DLSSG] PresentTimingLog = false has to mean "this costs nothing", so the switch
            // is asked ONCE per present (one relaxed load) and the four stamps below are not
            // taken at all when it is off.
            const bool timing = realPresent && DlssG::PresentTimingActive();

            // t0. Ahead of everything, including GetCurrentBackBufferIndex - that call is one
            // of the costs "submit" is supposed to account for.
            const int64_t timeEnter = timing ? PresentTimestamp() : 0;

            TouchBackBufferIndex(self);
            PresentCount.fetch_add(1, std::memory_order_relaxed);

            // Before the forward, never after: this is the last moment at which a tag or a
            // constant can still reach the frame that is about to be presented. Occlusion
            // probes (DXGI_PRESENT_TEST) are not presents: since the marker-only gap filler
            // they would produce ePresentStart/End pairs for frames that never reach the
            // screen and skew sl.dlss_g's pacing, so they bypass the DLSS-G hand-over.
            if (realPresent)
                DlssG::OnPresent();
            ApplyForceVsync(self, syncInterval, flags);

            if (!LoggedFirstPresent.exchange(true, std::memory_order_relaxed)) {
                Log(std::format("first Present through the hooked swapchain (syncInterval {}, flags 0x{:X}). "
                                "GetCurrentBackBufferIndex is now called once per frame: {}.",
                                syncInterval, flags,
                                CallBackBufferIndex.load() && SwapChainIsVersion3.load() ? "yes" : "no"));
            }

            // ePresentEnd + slReflexSleep belong AFTER the original call ([DLSSG]
            // PresentMarkers, Addendum 20). No-op when OnPresent stashed no token.
            //
            // t1/t2 bracket exactly this one call, which is not a plain Present: the forward
            // goes into Streamline's proxy swapchain, i.e. into the whole DLSS-G composition
            // and sl.reflex's pacing.
            const int64_t timeBeforeForward = timing ? PresentTimestamp() : 0;
            const HRESULT hr = SwapChain.present.original<PresentFn>()(self, syncInterval, flags);
            const int64_t timeAfterForward  = timing ? PresentTimestamp() : 0;

            if (realPresent)
                DlssG::OnPresentCompleted();

            // The frame boundary for the camera snapshot pair. This is the hand-over the
            // viewstate module documents as "the Present hook will do that once it
            // exists": current becomes previous HERE, once per presented frame, so the
            // clipToPrevClip the constants are built from spans exactly one frame. The
            // interim heuristic (rotation on view change) stays as the fallback for runs
            // without this hook, but it counts view groups, not frames - and a wrong
            // previous camera is exactly the kind of error DLSS-G turns into ghosting.
            if (realPresent)
                ViewState::BeginFrame();

            // t3, and the last thing this detour does: the gap to the NEXT present's t0 is then
            // exactly the time the game had the thread for, minus what the aggregator itself
            // spends (it takes its own stamp on the way out).
            if (timing)
                DlssG::NotePresentTiming(timeEnter, timeBeforeForward, timeAfterForward,
                                         PresentTimestamp());
            return hr;
        }

        HRESULT STDMETHODCALLTYPE Present1_Detour(IDXGISwapChain1* self, UINT syncInterval, UINT flags,
                                                  const DXGI_PRESENT_PARAMETERS* parameters)
        {
            const bool realPresent = (flags & DXGI_PRESENT_TEST) == 0;

            // The same four [FG-time] stamps as Present_Detour, behind the same single gate -
            // see the comments there.
            const bool    timing    = realPresent && DlssG::PresentTimingActive();
            const int64_t timeEnter = timing ? PresentTimestamp() : 0;

            TouchBackBufferIndex(self);
            PresentCount.fetch_add(1, std::memory_order_relaxed);

            // Same PRESENT_TEST bypass as Present_Detour - see the comment there.
            if (realPresent)
                DlssG::OnPresent();
            ApplyForceVsync(self, syncInterval, flags);

            if (!LoggedFirstPresent.exchange(true, std::memory_order_relaxed)) {
                Log(std::format("first Present1 through the hooked swapchain (syncInterval {}, flags 0x{:X}).",
                                syncInterval, flags));
            }

            const int64_t timeBeforeForward = timing ? PresentTimestamp() : 0;
            const HRESULT hr = SwapChain.present1.original<Present1Fn>()(self, syncInterval, flags, parameters);
            const int64_t timeAfterForward  = timing ? PresentTimestamp() : 0;

            if (realPresent)
                DlssG::OnPresentCompleted();

            // Same frame boundary as in Present_Detour - see the comment there.
            if (realPresent)
                ViewState::BeginFrame();

            if (timing)
                DlssG::NotePresentTiming(timeEnter, timeBeforeForward, timeAfterForward,
                                         PresentTimestamp());
            return hr;
        }

        // A resize recreates the buffers from scratch. Without this the count the creation
        // detour raised would silently fall back to whatever the game passes here the first
        // time the player changes resolution or alt-tabs out of exclusive fullscreen.
        //
        // BufferCount 0 is DXGI's "keep the current count" and must be forwarded untouched.
        HRESULT STDMETHODCALLTYPE ResizeBuffers_Detour(IDXGISwapChain* self, UINT bufferCount,
                                                       UINT width, UINT height, DXGI_FORMAT format, UINT flags)
        {
            const unsigned wanted = Config.minBackBuffers;
            if (bufferCount != 0 && wanted != 0 && bufferCount < wanted) {
                Log(std::format("ResizeBuffers: BufferCount {} -> {}.", bufferCount, wanted));
                bufferCount = wanted;
            }

            // The game passes its own flag set here, which would silently drop the
            // tearing flag the creation detour added - and a present with the tearing
            // flag on a chain resized without it is DXGI_ERROR_INVALID_CALL.
            if (TearingFlagAdded.load(std::memory_order_relaxed))
                flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;

            return SwapChain.resizeBuffers.original<ResizeBuffersFn>()(
                self, bufferCount, width, height, format, flags);
        }

        HRESULT STDMETHODCALLTYPE ResizeBuffers1_Detour(IDXGISwapChain3* self, UINT bufferCount,
                                                        UINT width, UINT height, DXGI_FORMAT format, UINT flags,
                                                        const UINT* nodeMask, IUnknown* const* presentQueue)
        {
            const unsigned wanted = Config.minBackBuffers;
            if (bufferCount != 0 && wanted != 0 && bufferCount < wanted) {
                Log(std::format("ResizeBuffers1: BufferCount {} -> {}.", bufferCount, wanted));
                bufferCount = wanted;
            }

            // Same as ResizeBuffers_Detour: the tearing flag has to survive every resize.
            if (TearingFlagAdded.load(std::memory_order_relaxed))
                flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;

            return SwapChain.resizeBuffers1.original<ResizeBuffers1Fn>()(
                self, bufferCount, width, height, format, flags, nodeMask, presentQueue);
        }

        void HookSwapChain(IDXGISwapChain1* swapchain) noexcept
        {
            if (!swapchain)
                return;

            try {
                std::scoped_lock lock(Mutex);

                void* vtable = VtableOf(swapchain);

                if (SwapChain.valid) {
                    // Streamline hands out one proxy swapchain per creation. A second one
                    // with the same vtable only needs the clone applied; a different vtable
                    // is a different implementation and is left alone rather than guessed at.
                    if (vtable == SwapChain.originalVtable) {
                        SwapChain.vmt.apply(swapchain);
                        Log("another swapchain with the known vtable was created; the existing hooks were applied to it.");
                    }
                    else {
                        Log("a swapchain with an UNKNOWN vtable was created; it is left untouched.");
                    }
                    return;
                }

                // Whether the object really is an IDXGISwapChain3 decides two things: whether
                // GetCurrentBackBufferIndex may be called on it at all, and whether index 39
                // (ResizeBuffers1) exists. Hooking 39 on an object that stops at
                // IDXGISwapChain1 would write past the end of its vtable.
                IDXGISwapChain3* probe = nullptr;
                const bool isVersion3 =
                    SUCCEEDED(swapchain->QueryInterface(IID_PPV_ARGS(&probe))) && probe != nullptr;
                if (probe)
                    probe->Release();   // released immediately - holding a reference on the
                                        // swapchain would keep it alive across a resize.

                auto vmt = safetyhook::VmtHook::create(swapchain);
                if (!vmt) {
                    Log("the swapchain vtable could not be cloned; the swapchain stays unhooked.");
                    return;
                }
                SwapChain.vmt = std::move(*vmt);

                auto hook = [&](size_t index, void* detour, safetyhook::VmHook& out, const char* what) {
                    auto result = SwapChain.vmt.hook_method(index, detour);
                    if (!result) {
                        Log(std::format("swapchain method {} ({}) could not be hooked.", index, what));
                        return false;
                    }
                    out = std::move(*result);
                    return true;
                };

                hook(IndexPresent, reinterpret_cast<void*>(&Present_Detour), SwapChain.present, "Present");
                hook(IndexPresent1, reinterpret_cast<void*>(&Present1_Detour), SwapChain.present1, "Present1");
                hook(IndexResizeBuffers, reinterpret_cast<void*>(&ResizeBuffers_Detour),
                     SwapChain.resizeBuffers, "ResizeBuffers");
                if (isVersion3) {
                    hook(IndexResizeBuffers1, reinterpret_cast<void*>(&ResizeBuffers1_Detour),
                         SwapChain.resizeBuffers1, "ResizeBuffers1");
                }

                SwapChain.originalVtable = vtable;
                SwapChain.valid = true;
                SwapChainIsVersion3.store(isVersion3, std::memory_order_relaxed);
                SwapChainHooked.store(true, std::memory_order_relaxed);

                DXGI_SWAP_CHAIN_DESC1 desc{};
                const bool haveDesc = SUCCEEDED(swapchain->GetDesc1(&desc));
                if (haveDesc)
                    ActualBuffers.store(desc.BufferCount, std::memory_order_relaxed);

                Log(std::format("swapchain 0x{:016x} hooked. IDXGISwapChain3: {}. Actual buffers: {}. "
                                "Format {}, {}x{}, swap effect {}, flags 0x{:X}.",
                                reinterpret_cast<uintptr_t>(swapchain), isVersion3 ? "yes" : "NO",
                                haveDesc ? std::to_string(desc.BufferCount) : std::string("unknown"),
                                haveDesc ? static_cast<int>(desc.Format) : -1,
                                haveDesc ? desc.Width : 0, haveDesc ? desc.Height : 0,
                                haveDesc ? SwapEffectName(desc.SwapEffect) : "unknown",
                                haveDesc ? desc.Flags : 0));

                if (haveDesc && Config.minBackBuffers != 0 && desc.BufferCount < Config.minBackBuffers) {
                    Log(std::format("!! the created swapchain still reports {} buffers although {} were requested. "
                                    "The correction did not survive; DLSS-G will not start on this swapchain.",
                                    desc.BufferCount, Config.minBackBuffers));
                }
            }
            catch (...) {
                Log("hooking the swapchain raised an exception; it stays unhooked.");
            }
        }

        //
        // ------------------------------------------------- the device Streamline never got
        //
        // gfxinit hands the game's device to Streamline from its D3D12CreateDevice wrapper.
        // This build does not always go through that function: its d3d12.dll is a DELAY
        // import and the loader detour recorded the game asking only for D3D12GetInterface
        // and D3D12SerializeVersionedRootSignature - the Agility SDK route, which creates the
        // device through ID3D12DeviceFactory instead of the plain export. On such a run
        // nothing ever calls slSetD3DDevice, and Streamline says so once per frame:
        //
        //   "D3D or VK API hook is activated without device being created, did you forget to
        //    call slSetD3DDevice ...?"
        //
        // Its plugins then never initialise, and every later step - tags, constants, options -
        // is submitted into a runtime that has no device. That is silent: our own calls still
        // return eOk, and DLSS-G simply never starts.
        //
        // Swapchain creation is the one place where the device is reachable no matter how it
        // was made: a D3D12 swapchain is created FROM THE COMMAND QUEUE, and a queue knows its
        // device. This runs before the call is forwarded, so Streamline still has it in time
        // to build its proxy swapchain with frame generation attached.
        //
        void EnsureStreamlineDevice(IUnknown* deviceOrQueue)
        {
            if (!deviceOrQueue)          return;
            if (Streamline::Device())    return;   // gfxinit already handed one over

            ID3D12Device* device = nullptr;

            ID3D12CommandQueue* queue = nullptr;
            if (SUCCEEDED(deviceOrQueue->QueryInterface(IID_PPV_ARGS(&queue))) && queue) {
                queue->GetDevice(IID_PPV_ARGS(&device));
                queue->Release();
            }
            else {
                // D3D11 and older D3D12 paths pass the device itself.
                deviceOrQueue->QueryInterface(IID_PPV_ARGS(&device));
            }

            if (!device) {
                Log("the swapchain is not being created from a D3D12 command queue or device; "
                    "Streamline cannot be given a device here.");
                return;
            }

            int code = 0;
            const char* name = "";
            const bool called = Streamline::SetD3DDevice(device, code, name);
            device->Release();

            if (!called) {
                Log("slSetD3DDevice is unavailable (Streamline not initialised, or the export is missing).");
                return;
            }
            if (code != 0) {
                Log(std::format("slSetD3DDevice returned {} ({}) - Streamline did not accept the device taken "
                                "from the swapchain's command queue.", code, name));
                return;
            }

            Log(std::format("slSetD3DDevice returned {} ({}) - the device was handed over HERE, from swapchain "
                            "creation. gfxinit's D3D12CreateDevice wrapper never saw it: this build creates its "
                            "device through the Agility SDK (D3D12GetInterface), not the plain export.", code, name));

            // Same hand-over gfxinit does after its own slSetD3DDevice: this is the last
            // window in which switching DLSS-G on can still influence how Streamline builds
            // the swapchain that is about to be created one line below.
            DlssG::OnStreamlineDeviceSet();
        }

        // [DLSSG] SlSetFeatureLoaded, from both creation detours, immediately before the
        // creation is forwarded. This is the placement OptiScaler's DLSS-G backend uses
        // (DLSSG_Dx12.cpp:210), and the reason it can matter here is the same one the early
        // slDLSSGSetOptions was built for: Streamline decides what to build INTO the chain
        // while it creates it, and "is this feature loaded?" is part of that decision.
        //
        // Both conditions sl_core_api.h attaches to the call hold at this point: a device
        // exists (EnsureStreamlineDevice has just run) and no other DXGI/D3D call is in flight
        // - we are inside the game's own creation call, on its thread, before the forward.
        //
        // Fail-closed: an unresolved export or an uninitialised SDK produces ONE log line and
        // no call, and the creation continues untouched.
        void MaybeSetDlssgFeatureLoaded(const char* origin)
        {
            if (!Config.setDlssgFeatureLoaded)
                return;

            int code = 0;
            const char* name = "";
            if (!Streamline::SetDlssgFeatureLoaded(true, code, name)) {
                if (!FeatureLoadedUnavailableLogged.exchange(true, std::memory_order_relaxed)) {
                    Log(std::format("{}: slSetFeatureLoaded(kFeatureDLSS_G, true) was NOT called - Streamline is not "
                                    "initialised or sl.interposer.dll does not export it. The swapchain is created "
                                    "exactly as it would be with [DLSSG] SlSetFeatureLoaded = false. Logged once.",
                        origin));
                }
                return;
            }

            Log(std::format("{}: slSetFeatureLoaded(kFeatureDLSS_G, true) = {} ({}) - sent before the creation is "
                            "forwarded ([DLSSG] SlSetFeatureLoaded).", origin, code, name));
        }

        //
        // -------------------------------------------------------------- factory detours
        //

        HRESULT STDMETHODCALLTYPE CreateSwapChain_Detour(IDXGIFactory* self, IUnknown* device,
                                                         DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** swapchain)
        {
            DXGI_SWAP_CHAIN_DESC local{};
            DXGI_SWAP_CHAIN_DESC* forwarded = desc;

            if (desc) {
                local = *desc;
                forwarded = &local;

                Log(std::format("CreateSwapChain: the game asked for BufferCount {}, {}x{}, format {}, "
                                "swap effect {}, windowed {}, flags 0x{:X}.",
                                local.BufferCount, local.BufferDesc.Width, local.BufferDesc.Height,
                                static_cast<int>(local.BufferDesc.Format), SwapEffectName(local.SwapEffect),
                                local.Windowed ? "yes" : "no", local.Flags));

                RequestedByGame.store(local.BufferCount, std::memory_order_relaxed);
                RaiseBufferCount(local.BufferCount, local.SwapEffect, "CreateSwapChain");
                MaybeAddTearingFlag(self, local.Flags, "CreateSwapChain");
                SwapChainWindowed.store(local.Windowed != FALSE, std::memory_order_relaxed);
            }

            EnsureStreamlineDevice(device);
            MaybeSetDlssgFeatureLoaded("CreateSwapChain");

            const HRESULT hr = Factory.createSwapChain.original<CreateSwapChainFn>()(
                self, device, forwarded, swapchain);

            if (SUCCEEDED(hr) && swapchain && *swapchain) {
                // IDXGISwapChain1 derives from IDXGISwapChain; the hook only reads the vtable
                // and asks the object itself what it supports, so the cast is safe either way.
                HookSwapChain(reinterpret_cast<IDXGISwapChain1*>(*swapchain));
            }
            else if (FAILED(hr)) {
                Log(std::format("CreateSwapChain failed with HRESULT 0x{:08x}.", static_cast<uint32_t>(hr)));
            }

            return hr;
        }

        HRESULT STDMETHODCALLTYPE CreateSwapChainForHwnd_Detour(
            IDXGIFactory2* self, IUnknown* device, HWND hwnd, const DXGI_SWAP_CHAIN_DESC1* desc,
            const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreenDesc, IDXGIOutput* restrictToOutput,
            IDXGISwapChain1** swapchain)
        {
            DXGI_SWAP_CHAIN_DESC1 local{};
            const DXGI_SWAP_CHAIN_DESC1* forwarded = desc;

            if (desc) {
                local = *desc;
                forwarded = &local;

                Log(std::format("CreateSwapChainForHwnd: the game asked for BufferCount {}, {}x{}, format {}, "
                                "swap effect {}, flags 0x{:X}, fullscreen desc {}.",
                                local.BufferCount, local.Width, local.Height,
                                static_cast<int>(local.Format), SwapEffectName(local.SwapEffect),
                                local.Flags, fullscreenDesc ? "present" : "none"));

                RequestedByGame.store(local.BufferCount, std::memory_order_relaxed);
                RaiseBufferCount(local.BufferCount, local.SwapEffect, "CreateSwapChainForHwnd");
                MaybeAddTearingFlag(self, local.Flags, "CreateSwapChainForHwnd");
                SwapChainWindowed.store(!fullscreenDesc || fullscreenDesc->Windowed != FALSE,
                                        std::memory_order_relaxed);
            }

            EnsureStreamlineDevice(device);
            MaybeSetDlssgFeatureLoaded("CreateSwapChainForHwnd");

            const HRESULT hr = Factory.createSwapChainForHwnd.original<CreateSwapChainForHwndFn>()(
                self, device, hwnd, forwarded, fullscreenDesc, restrictToOutput, swapchain);

            if (SUCCEEDED(hr) && swapchain && *swapchain)
                HookSwapChain(*swapchain);
            else if (FAILED(hr))
                Log(std::format("CreateSwapChainForHwnd failed with HRESULT 0x{:08x}.", static_cast<uint32_t>(hr)));

            return hr;
        }
    }

    //
    // ------------------------------------------------------------------- public surface
    //

    void Configure(const LogSink& log, const Settings& settings)
    {
        std::scoped_lock lock(Mutex);

        LogSinkFn = log;
        Config = settings;
        CallBackBufferIndex.store(settings.callBackBufferIndex, std::memory_order_relaxed);
        ForceVsyncMode.store(std::clamp(settings.forceVsync, -1, 1), std::memory_order_relaxed);
        Configured.store(true, std::memory_order_release);

        Log(std::format("armed. ForceBackBufferCount = {}, CallBackBufferIndex = {}, ForceVsync = {}, "
                        "AllowTearing = {}.",
                        settings.minBackBuffers == 0 ? std::string("off") : std::to_string(settings.minBackBuffers),
                        settings.callBackBufferIndex ? "true" : "false",
                        settings.forceVsync < 0 ? std::string("game decides")
                                                : std::string(settings.forceVsync == 1 ? "on" : "off"),
                        settings.allowTearing ? "true" : "false"));

        if (settings.setDlssgFeatureLoaded)
            Log("[DLSSG] SlSetFeatureLoaded = true: slSetFeatureLoaded(kFeatureDLSS_G, true) goes out immediately "
                "before every swapchain creation is forwarded, the way OptiScaler's DLSS-G backend does it. An "
                "unresolved export degrades to one log line and no call.");
    }

    bool Armed()
    {
        return Configured.load(std::memory_order_acquire);
    }

    Status GetStatus()
    {
        Status status{};
        status.armed               = Configured.load(std::memory_order_acquire);
        status.factoryHooked       = FactoryHooked.load(std::memory_order_relaxed);
        status.swapChainHooked     = SwapChainHooked.load(std::memory_order_relaxed);
        status.isVersion3          = SwapChainIsVersion3.load(std::memory_order_relaxed);
        status.callBackBufferIndex = CallBackBufferIndex.load(std::memory_order_relaxed);
        status.deviceHandedToSl    = Streamline::Device() != nullptr;
        status.requestedByGame     = RequestedByGame.load(std::memory_order_relaxed);
        status.actualBuffers       = ActualBuffers.load(std::memory_order_relaxed);
        status.presentCount        = PresentCount.load(std::memory_order_relaxed);
        // Config is written once under the mutex before any of this can be read, and only
        // ever read here; taking the lock would put the present thread behind swapchain
        // creation for a status line.
        status.minBackBuffers      = Config.minBackBuffers;
        status.forceVsync          = ForceVsyncMode.load(std::memory_order_relaxed);
        status.gameSyncInterval    = GameSyncInterval.load(std::memory_order_relaxed);
        status.gamePresentFlags    = GamePresentFlags.load(std::memory_order_relaxed);
        status.tearingFlagAdded    = TearingFlagAdded.load(std::memory_order_relaxed);
        return status;
    }

    void SetForceVsync(int mode) noexcept
    {
        const int clamped = std::clamp(mode, -1, 1);
        const int previous = ForceVsyncMode.exchange(clamped, std::memory_order_relaxed);
        if (previous == clamped)
            return;

        // Re-arm the one-shot so the NEXT rewrite under the new mode logs itself once.
        VsyncOverrideLogged.store(false, std::memory_order_relaxed);
        Log(std::format("the overlay set ForceVsync = {} ({}). The next Present applies it.",
                        clamped,
                        clamped < 0 ? "game decides" : clamped == 1 ? "force vsync on" : "force vsync off"));
    }

    void WriteBackToConfig()
    {
        if (!Armed())
            return;

        Config::DlssgForceVsync = ForceVsyncMode.load(std::memory_order_relaxed);
    }

    void ApplyConfigSnapshot()
    {
        if (!Armed())
            return;

        // Through the setter, so the change is clamped and logged exactly like an overlay
        // edit and the one-shot present log re-arms itself.
        SetForceVsync(Config::DlssgForceVsync.Get());
    }

    void OnFactoryCreated(void* factory) noexcept
    {
        if (!factory || !Armed())
            return;

        try {
            std::scoped_lock lock(Mutex);

            void* vtable = VtableOf(factory);

            if (Factory.valid) {
                if (vtable == Factory.originalVtable) {
                    Factory.vmt.apply(factory);
                    Log("another factory with the known vtable was created; the existing hooks were applied to it.");
                }
                else {
                    Log("a factory with an UNKNOWN vtable was created; it is left untouched.");
                }
                return;
            }

            // Both entries exist on every factory Streamline returns: its proxy implements
            // the full IDXGIFactory7 chain, which gfxinit.cpp:267 already verified by name
            // when it dumped all 24 vtable entries.
            auto vmt = safetyhook::VmtHook::create(factory);
            if (!vmt) {
                Log("the factory vtable could not be cloned; swapchain creation stays out of reach "
                    "and DLSS-G keeps the two-buffer swapchain.");
                return;
            }
            Factory.vmt = std::move(*vmt);

            auto createSwapChain = Factory.vmt.hook_method(
                IndexCreateSwapChain, reinterpret_cast<void*>(&CreateSwapChain_Detour));
            auto createSwapChainForHwnd = Factory.vmt.hook_method(
                IndexCreateSwapChainForHwnd, reinterpret_cast<void*>(&CreateSwapChainForHwnd_Detour));

            if (!createSwapChain || !createSwapChainForHwnd) {
                Log("a factory method could not be hooked; the factory is released back untouched.");
                Factory.vmt.reset();
                return;
            }

            Factory.createSwapChain = std::move(*createSwapChain);
            Factory.createSwapChainForHwnd = std::move(*createSwapChainForHwnd);
            Factory.originalVtable = vtable;
            Factory.valid = true;
            FactoryHooked.store(true, std::memory_order_relaxed);

            Log(std::format("factory 0x{:016x} hooked (CreateSwapChain {}, CreateSwapChainForHwnd {}). "
                            "Swapchain creation now passes through us before Streamline sees it.",
                            reinterpret_cast<uintptr_t>(factory), IndexCreateSwapChain,
                            IndexCreateSwapChainForHwnd));
        }
        catch (...) {
            Log("hooking the factory raised an exception; it is handed to the game untouched.");
        }
    }
}
