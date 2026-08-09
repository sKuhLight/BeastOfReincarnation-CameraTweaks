#include "stdafx.h"
#include "globals.h"
#include "swapchain.h"
#include "dlssg.h"
#include "streamline.h"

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

        //
        // ------------------------------------------------------------ swapchain detours
        //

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

        HRESULT STDMETHODCALLTYPE Present_Detour(IDXGISwapChain* self, UINT syncInterval, UINT flags)
        {
            TouchBackBufferIndex(self);
            PresentCount.fetch_add(1, std::memory_order_relaxed);

            // Before the forward, never after: this is the last moment at which a tag or a
            // constant can still reach the frame that is about to be presented.
            DlssG::OnPresent();

            if (!LoggedFirstPresent.exchange(true, std::memory_order_relaxed)) {
                Log(std::format("first Present through the hooked swapchain (syncInterval {}, flags 0x{:X}). "
                                "GetCurrentBackBufferIndex is now called once per frame: {}.",
                                syncInterval, flags,
                                CallBackBufferIndex.load() && SwapChainIsVersion3.load() ? "yes" : "no"));
            }

            // ePresentEnd + slReflexSleep belong AFTER the original call ([DLSSG]
            // PresentMarkers, Addendum 20). No-op when OnPresent stashed no token.
            const HRESULT hr = SwapChain.present.original<PresentFn>()(self, syncInterval, flags);
            DlssG::OnPresentCompleted();
            return hr;
        }

        HRESULT STDMETHODCALLTYPE Present1_Detour(IDXGISwapChain1* self, UINT syncInterval, UINT flags,
                                                  const DXGI_PRESENT_PARAMETERS* parameters)
        {
            TouchBackBufferIndex(self);
            PresentCount.fetch_add(1, std::memory_order_relaxed);

            DlssG::OnPresent();

            if (!LoggedFirstPresent.exchange(true, std::memory_order_relaxed)) {
                Log(std::format("first Present1 through the hooked swapchain (syncInterval {}, flags 0x{:X}).",
                                syncInterval, flags));
            }

            const HRESULT hr = SwapChain.present1.original<Present1Fn>()(self, syncInterval, flags, parameters);
            DlssG::OnPresentCompleted();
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
            }

            EnsureStreamlineDevice(device);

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
            }

            EnsureStreamlineDevice(device);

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
        Configured.store(true, std::memory_order_release);

        Log(std::format("armed. ForceBackBufferCount = {}, CallBackBufferIndex = {}.",
                        settings.minBackBuffers == 0 ? std::string("off") : std::to_string(settings.minBackBuffers),
                        settings.callBackBufferIndex ? "true" : "false"));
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
        return status;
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
