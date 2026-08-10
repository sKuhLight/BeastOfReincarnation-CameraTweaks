#include "stdafx.h"
#include "overlay.h"
#include "globals.h"
#include "config.h"
#include "camera.h"
#include "dlssg.h"
#include "dlssupgrade.h"
#include "swapchain.h"

#include <d3d12.h>
#include <dxgi1_4.h>

#include <imgui.h>
#include <imgui_impl_dx12.h>
#include <imgui_impl_win32.h>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

// In-game settings overlay, toggled with F12. Rendering rides the game's own
// swapchain through inline hooks on the DXGI/D3D12 vtable functions (resolved
// once via a throwaway device, so the hooks catch the game's objects no matter
// which proxy - OptiScaler, ReShade, platform overlays - sits in front).
//
// Defensive posture, learned the hard way: frame-generation proxies own the
// real swapchain, resize or recreate it through paths that never reach our
// hooks, and present from their own threads. Therefore:
//  - nothing is initialized until the overlay is opened the first time, so a
//    closed overlay leaves presentation completely untouched;
//  - no back-buffer reference outlives a frame (GetBuffer/RTV/Release every
//    frame) - a cached reference would fail any resize we cannot see;
//  - all renderer state is guarded by a mutex, presents can be concurrent.
//
// Threading contract: everything here runs on a present thread (Present hook)
// or the window thread (HandleWindowMessage). It must never call into the
// engine - no SDK object lookups, no ProcessEvent. The UI only reads/writes
// Config::Item values and the plain-data accessors Camera exposes; engine-side
// effects (freeze, INI save/reload) travel through request flags that
// Camera::Tick drains on the game thread.
namespace Overlay
{
    namespace
    {
        constexpr int FramesInFlight = 3;
        constexpr int SrvHeapSize = 64;

        SafetyHookInline PresentHook{};
        SafetyHookInline Present1Hook{};
        SafetyHookInline ResizeBuffersHook{};
        SafetyHookInline ExecuteCommandListsHook{};

        std::atomic<ID3D12CommandQueue*> GameQueue{nullptr};
        // The last queue that submitted on THIS thread. Frame-generation
        // runtimes compose the final image on their own present queue and then
        // call Present from the same thread, so the presenting thread's last
        // queue is - by construction - the queue the flip is ordered against.
        // The globally captured first direct queue would be the game's
        // graphics queue, whose work has no ordering against the flip at all
        // (the overlay then races the FG composition and loses: invisible).
        thread_local ID3D12CommandQueue* TlsLastQueue = nullptr;
        std::atomic<bool> HooksInstalled{false};
        std::atomic<bool> OverlayOpen{false};
        std::atomic<bool> RendererReady{false};
        // Capture decisions for the window thread, published once per frame.
        std::atomic<bool> WantCaptureMouse{false};
        std::atomic<bool> WantCaptureKeyboard{false};

        // Renderer state, guarded by StateMutex (presents and resizes can come
        // from different threads in a frame-generation stack).
        std::mutex StateMutex;
        IDXGISwapChain* KnownSwapChain = nullptr;   // identity only, never dereferenced
        IDXGISwapChain3* SwapChain3 = nullptr;      // owned reference
        ID3D12Device* Device = nullptr;             // owned reference
        ID3D12CommandQueue* BoundQueue = nullptr;   // unowned; the queue the flip is ordered against
        ID3D12DescriptorHeap* RtvHeap = nullptr;
        ID3D12DescriptorHeap* SrvHeap = nullptr;
        ID3D12GraphicsCommandList* CommandList = nullptr;
        HANDLE FenceEvent = nullptr;
        HWND WindowHandle = nullptr;
        DXGI_FORMAT SwapChainFormat = DXGI_FORMAT_UNKNOWN;
        DXGI_FORMAT RtvFormat = DXGI_FORMAT_UNKNOWN;
        UINT RtvDescriptorSize = 0;
        UINT SrvDescriptorSize = 0;
        int ForeignPresentStreak = 0;

        struct FrameContext
        {
            ID3D12CommandAllocator* Allocator = nullptr;
            ID3D12Fence* Fence = nullptr;
            UINT64 FenceValue = 0;
        };
        FrameContext Frames[FramesInFlight]{};
        int FrameIndex = 0;

        // Presents that were handed through without an overlay draw because the
        // frame context we were about to reuse had not retired yet. Purely a
        // diagnostic; the skip itself is the feature, not a failure.
        std::atomic<std::uint64_t> SkippedPresents{0};
        // Consecutive skips (StateMutex). A busy context is normal; a context
        // that never frees again means the queue we submit on is dead, and only
        // THEN is a teardown warranted. 600 presents is ~5 s even at 120 fps.
        int BusyContextStreak = 0;
        constexpr int MaxBusyContextStreak = 600;

        bool ImGuiInitialized = false;
        bool PermanentFailure = false;
        bool QueueMismatchLogged = false;
        thread_local bool InPresentCall = false;

        // Queues whose fences timed out or whose device did not match: they
        // are never captured again, so the capture walks on to the queue that
        // actually drives presentation (frame-generation stacks run several
        // direct queues on the same device).
        constexpr int MaxBlockedQueues = 8;
        ID3D12CommandQueue* BlockedQueues[MaxBlockedQueues]{};
        std::atomic<int> BlockedQueueCount{0};

        bool IsQueueBlocked(ID3D12CommandQueue* queue)
        {
            const int count = BlockedQueueCount.load(std::memory_order_acquire);
            for (int i = 0; i < count; ++i) {
                if (BlockedQueues[i] == queue)
                    return true;
            }
            return false;
        }

        void BlockQueue(ID3D12CommandQueue* queue)
        {
            const int count = BlockedQueueCount.load(std::memory_order_relaxed);
            if (count < MaxBlockedQueues) {
                BlockedQueues[count] = queue;
                BlockedQueueCount.store(count + 1, std::memory_order_release);
            }
            GameQueue.store(nullptr, std::memory_order_release);
        }

        // Free-list for the SRV slots the ImGui backend allocates its font and
        // texture descriptors from.
        bool SrvSlotUsed[SrvHeapSize]{};

        // Input from the window thread, replayed into ImGui on the render
        // thread so the two never touch the ImGui context concurrently. Mouse
        // position and buttons are polled instead (robust against raw-input
        // configurations that suppress legacy mouse messages); the queue only
        // carries wheel, key, and character messages.
        struct QueuedMessage
        {
            HWND Window;
            UINT Message;
            WPARAM WParam;
            LPARAM LParam;
        };
        std::mutex MessageMutex;
        std::vector<QueuedMessage> QueuedMessages;

        template <typename T>
        void SafeRelease(T*& object)
        {
            if (object) {
                object->Release();
                object = nullptr;
            }
        }

        DXGI_FORMAT NonSrgbFormat(DXGI_FORMAT format)
        {
            switch (format) {
            case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
            case DXGI_FORMAT_R8G8B8A8_TYPELESS:
                return DXGI_FORMAT_R8G8B8A8_UNORM;
            case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
            case DXGI_FORMAT_B8G8R8A8_TYPELESS:
                return DXGI_FORMAT_B8G8R8A8_UNORM;
            case DXGI_FORMAT_R10G10B10A2_TYPELESS:
                return DXGI_FORMAT_R10G10B10A2_UNORM;
            default:
                return format;
            }
        }

        void SrvAlloc(ImGui_ImplDX12_InitInfo*, D3D12_CPU_DESCRIPTOR_HANDLE* outCpu, D3D12_GPU_DESCRIPTOR_HANDLE* outGpu)
        {
            const D3D12_CPU_DESCRIPTOR_HANDLE cpuStart = SrvHeap->GetCPUDescriptorHandleForHeapStart();
            const D3D12_GPU_DESCRIPTOR_HANDLE gpuStart = SrvHeap->GetGPUDescriptorHandleForHeapStart();
            for (int i = 0; i < SrvHeapSize; ++i) {
                if (SrvSlotUsed[i])
                    continue;
                SrvSlotUsed[i] = true;
                outCpu->ptr = cpuStart.ptr + static_cast<SIZE_T>(i) * SrvDescriptorSize;
                outGpu->ptr = gpuStart.ptr + static_cast<UINT64>(i) * SrvDescriptorSize;
                return;
            }
            // Out of slots: hand out slot 0 rather than crash; 64 slots is far
            // beyond what the backend requests for a text-only overlay.
            outCpu->ptr = cpuStart.ptr;
            outGpu->ptr = gpuStart.ptr;
        }

        void SrvFree(ImGui_ImplDX12_InitInfo*, D3D12_CPU_DESCRIPTOR_HANDLE cpu, D3D12_GPU_DESCRIPTOR_HANDLE)
        {
            const D3D12_CPU_DESCRIPTOR_HANDLE cpuStart = SrvHeap->GetCPUDescriptorHandleForHeapStart();
            const SIZE_T index = (cpu.ptr - cpuStart.ptr) / SrvDescriptorSize;
            if (index < SrvHeapSize)
                SrvSlotUsed[index] = false;
        }

        // True when this frame context's last submission has retired, i.e. its
        // allocator may be reset. Cheap, never blocks - this is the only fence
        // test the per-present path is allowed to use.
        bool IsFrameContextFree(const FrameContext& frame)
        {
            return !frame.Fence || frame.Fence->GetCompletedValue() >= frame.FenceValue;
        }

        // ONLY for the paths that do not run per present (ResizeBuffers and
        // teardown). Never INFINITE: a fence on a queue that turns out to be
        // stalled (or fence-waiting on the very present this code runs inside
        // of) would otherwise hang the presentation thread and freeze the game.
        bool WaitForFrame(FrameContext& frame)
        {
            if (IsFrameContextFree(frame))
                return true;
            frame.Fence->SetEventOnCompletion(frame.FenceValue, FenceEvent);
            return WaitForSingleObject(FenceEvent, 2000) == WAIT_OBJECT_0;
        }

        bool DrainGpu()
        {
            bool drained = true;
            for (auto& frame : Frames)
                drained &= WaitForFrame(frame);
            return drained;
        }

        // Caller holds StateMutex.
        void TeardownRenderer(const char* reason)
        {
            if (ImGuiInitialized) {
                DrainGpu();
                ImGui_ImplDX12_Shutdown();
                ImGui_ImplWin32_Shutdown();
                ImGui::DestroyContext();
                ImGuiInitialized = false;
            }
            for (auto& frame : Frames) {
                SafeRelease(frame.Allocator);
                SafeRelease(frame.Fence);
                frame.FenceValue = 0;
            }
            SafeRelease(CommandList);
            SafeRelease(RtvHeap);
            SafeRelease(SrvHeap);
            SafeRelease(SwapChain3);
            SafeRelease(Device);
            if (FenceEvent) {
                CloseHandle(FenceEvent);
                FenceEvent = nullptr;
            }
            for (auto& used : SrvSlotUsed)
                used = false;
            KnownSwapChain = nullptr;
            BoundQueue = nullptr;
            WindowHandle = nullptr;
            SwapChainFormat = DXGI_FORMAT_UNKNOWN;
            RtvFormat = DXGI_FORMAT_UNKNOWN;
            FrameIndex = 0;
            ForeignPresentStreak = 0;
            BusyContextStreak = 0;
            RendererReady.store(false, std::memory_order_release);
            WantCaptureMouse.store(false, std::memory_order_relaxed);
            WantCaptureKeyboard.store(false, std::memory_order_relaxed);
            if (reason)
                LOG_INFO("Overlay: Renderer torn down ({}).", reason);
        }

        bool InitializeImGui(const DXGI_SWAP_CHAIN_DESC1& desc)
        {
            ImGui::CreateContext();
            ImGuiIO& io = ImGui::GetIO();
            io.IniFilename = nullptr; // no imgui.ini next to the game exe
            ImGui::StyleColorsDark();

            // Readable at 4K without being huge at 1080p.
            const float scale = desc.Height > 1200 ? desc.Height / 1200.0f : 1.0f;
            ImGuiStyle& style = ImGui::GetStyle();
            style.ScaleAllSizes(scale);
            style.FontScaleMain = scale;
            style.Colors[ImGuiCol_WindowBg].w = 0.94f;

            if (!ImGui_ImplWin32_Init(WindowHandle))
                return false;

            ImGui_ImplDX12_InitInfo info{};
            info.Device = Device;
            info.CommandQueue = BoundQueue;
            info.NumFramesInFlight = FramesInFlight;
            info.RTVFormat = RtvFormat;
            info.SrvDescriptorHeap = SrvHeap;
            info.SrvDescriptorAllocFn = &SrvAlloc;
            info.SrvDescriptorFreeFn = &SrvFree;
            if (!ImGui_ImplDX12_Init(&info)) {
                ImGui_ImplWin32_Shutdown();
                return false;
            }

            ImGuiInitialized = true;
            return true;
        }

        // Caller holds StateMutex. Binds to the first swapchain that presents
        // while the overlay is open; nothing runs before the first F12.
        bool EnsureRenderer(IDXGISwapChain* swapchain, ID3D12CommandQueue* queue)
        {
            if (RendererReady.load(std::memory_order_relaxed))
                return true;
            if (PermanentFailure)
                return false;

            IDXGISwapChain3* swapchain3 = nullptr;
            if (FAILED(swapchain->QueryInterface(IID_PPV_ARGS(&swapchain3)))) {
                PermanentFailure = true;
                LOG_WARN("Overlay: The swapchain does not expose IDXGISwapChain3; the overlay stays disabled.");
                return false;
            }

            // The device comes from the QUEUE, not from the swapchain. Under
            // ReShade the swapchain resolves GetDevice through ReShade's proxy
            // queue and answers with the proxy device, while the queue captured
            // at the real vtable code is the real one - the old pointer compare
            // between the two then discarded every candidate forever ("waiting
            // for the game's queue", the ReShade F12 failure). The queue's
            // device is by construction the device the overlay's command list
            // must live on; whether the swapchain belongs to it is checked
            // through a back buffer below, which is a real ID3D12Resource no
            // proxy can disguise.
            ID3D12Device* device = nullptr;
            if (FAILED(queue->GetDevice(IID_PPV_ARGS(&device))) || !device) {
                swapchain3->Release();
                BlockQueue(queue);
                if (!QueueMismatchLogged) {
                    QueueMismatchLogged = true;
                    LOG_WARN("Overlay: The captured queue exposes no D3D12 device; waiting for another queue.");
                }
                return false;
            }

            ID3D12Resource* probeBuffer = nullptr;
            if (FAILED(swapchain3->GetBuffer(0, IID_PPV_ARGS(&probeBuffer))) || !probeBuffer) {
                // Mid-resize or a non-D3D12 chain; neither is permanent and
                // neither is the queue's fault - try again next present.
                device->Release();
                swapchain3->Release();
                return false;
            }
            ID3D12Device* bufferDevice = nullptr;
            probeBuffer->GetDevice(IID_PPV_ARGS(&bufferDevice));
            probeBuffer->Release();
            const bool sameDevice = bufferDevice == device;
            if (bufferDevice)
                bufferDevice->Release();
            if (!sameDevice) {
                device->Release();
                swapchain3->Release();
                BlockQueue(queue);
                if (!QueueMismatchLogged) {
                    QueueMismatchLogged = true;
                    LOG_WARN("Overlay: Discarded a command queue from another device; waiting for the game's queue.");
                }
                return false;
            }

            DXGI_SWAP_CHAIN_DESC1 desc{};
            if (FAILED(swapchain3->GetDesc1(&desc))) {
                device->Release();
                swapchain3->Release();
                return false;
            }

            HWND window = nullptr;
            if (FAILED(swapchain3->GetHwnd(&window)) || !window) {
                DXGI_SWAP_CHAIN_DESC legacyDesc{};
                if (SUCCEEDED(swapchain3->GetDesc(&legacyDesc)))
                    window = legacyDesc.OutputWindow;
            }
            if (!window) {
                device->Release();
                swapchain3->Release();
                PermanentFailure = true;
                LOG_WARN("Overlay: Could not resolve the swapchain's window; the overlay stays disabled.");
                return false;
            }

            SwapChain3 = swapchain3;
            Device = device;
            BoundQueue = queue;
            WindowHandle = window;
            SwapChainFormat = desc.Format;
            RtvFormat = NonSrgbFormat(desc.Format);
            RtvDescriptorSize = Device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
            SrvDescriptorSize = Device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

            if (desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT)
                LOG_WARN("Overlay: HDR (scRGB) swapchain detected; overlay colors will look washed out.");

            // One RTV slot per frame in flight: the view is re-created from the
            // live back buffer every frame, no buffer reference is cached.
            D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{};
            rtvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
            rtvHeapDesc.NumDescriptors = FramesInFlight;

            D3D12_DESCRIPTOR_HEAP_DESC srvHeapDesc{};
            srvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            srvHeapDesc.NumDescriptors = SrvHeapSize;
            srvHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;

            bool ok = SUCCEEDED(Device->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&RtvHeap)))
                && SUCCEEDED(Device->CreateDescriptorHeap(&srvHeapDesc, IID_PPV_ARGS(&SrvHeap)));

            for (auto& frame : Frames) {
                ok = ok
                    && SUCCEEDED(Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&frame.Allocator)))
                    && SUCCEEDED(Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&frame.Fence)));
            }
            ok = ok
                && SUCCEEDED(Device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, Frames[0].Allocator, nullptr, IID_PPV_ARGS(&CommandList)))
                && SUCCEEDED(CommandList->Close());

            FenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            ok = ok && FenceEvent && InitializeImGui(desc);

            if (!ok) {
                LOG_ERROR("Overlay: Failed to build the D3D12 renderer; the overlay stays disabled.");
                TeardownRenderer(nullptr);
                PermanentFailure = true;
                return false;
            }

            KnownSwapChain = swapchain;
            RendererReady.store(true, std::memory_order_release);
            // WARN so the line hits the disk immediately (diagnosis in a stack
            // that can hang within the logger's one-second flush window).
            LOG_WARN(
                "Overlay: Renderer ready ({}x{}, format {}, {} back buffers, queue 0x{:X}).",
                desc.Width, desc.Height, static_cast<int>(desc.Format), desc.BufferCount,
                reinterpret_cast<std::uintptr_t>(queue)
            );
            return true;
        }

        void ReplayQueuedMessages()
        {
            std::vector<QueuedMessage> messages;
            {
                std::lock_guard lock(MessageMutex);
                messages.swap(QueuedMessages);
            }
            for (const auto& m : messages)
                ImGui_ImplWin32_WndProcHandler(m.Window, m.Message, m.WParam, m.LParam);
        }

        void PollMouseButtons(ImGuiIO& io)
        {
            // Buttons are polled because a raw-input mouse configuration may
            // suppress the legacy button messages entirely.
            static bool lastDown[3]{};
            constexpr int keys[3]{VK_LBUTTON, VK_RBUTTON, VK_MBUTTON};
            for (int i = 0; i < 3; ++i) {
                const bool down = (GetAsyncKeyState(keys[i]) & 0x8000) != 0;
                if (down != lastDown[i]) {
                    lastDown[i] = down;
                    io.AddMouseButtonEvent(i, down);
                }
            }

            POINT cursor{};
            if (GetCursorPos(&cursor) && ScreenToClient(WindowHandle, &cursor))
                io.AddMousePosEvent(static_cast<float>(cursor.x), static_cast<float>(cursor.y));
        }

        // ---- UI ------------------------------------------------------------

        constexpr ImVec4 ActiveGreen{0.35f, 0.9f, 0.35f, 1.0f};
        constexpr ImVec4 HintGray{0.6f, 0.6f, 0.6f, 1.0f};

        bool FeatureCheckbox(const char* label, Config::Item<bool>& item)
        {
            bool value = item.Get();
            if (ImGui::Checkbox(label, &value))
                item.Set(value);
            return item.Get();
        }

        void SliderFloatItem(const char* label, Config::Item<float>& item, float min, float max, const char* format = "%.2f")
        {
            float value = item.Get();
            if (ImGui::SliderFloat(label, &value, min, max, format))
                item.Set(value);
        }

        void Hint(const char* text)
        {
            ImGui::SameLine();
            ImGui::TextColored(HintGray, "%s", text);
        }

        void ProfileValueSliders(Camera::OverlayProfile profile)
        {
            Camera::OverlayProfileValues values = Camera::GetProfileValues(profile);
            bool changed = false;
            changed |= ImGui::SliderFloat("FOV Offset", &values.FOVOffset, -60.0f, 60.0f, "%.1f");
            changed |= ImGui::SliderFloat("Distance Offset", &values.DistanceOffset, -500.0f, 2000.0f, "%.0f");
            changed |= ImGui::SliderFloat("Horizontal Offset", &values.HorizontalOffset, -1.0f, 1.0f, "%.3f");
            changed |= ImGui::SliderFloat("Vertical Offset", &values.VerticalOffset, -1.0f, 1.0f, "%.3f");
            if (changed)
                Camera::SetProfileValues(profile, values);
        }

        // A main option: checkbox first, the profile's own settings indented
        // underneath and only visible while the box is ticked. The label turns
        // green with an "(Active)" suffix while the profile drives the camera.
        void CameraProfileSection(
            const char* name,
            Camera::OverlayProfile profile,
            Config::Item<bool>& enabled,
            Config::Item<float>* transitionTime,
            Config::Item<bool>* effectToggle,
            const char* effectLabel)
        {
            ImGui::PushID(name);
            const bool active = Camera::GetActiveProfile() == static_cast<int>(profile);
            const std::string label = std::format("{} Camera{}###profile", name, active ? "  (Active)" : "");

            if (active)
                ImGui::PushStyleColor(ImGuiCol_Text, ActiveGreen);
            bool value = enabled.Get();
            if (ImGui::Checkbox(label.c_str(), &value))
                enabled.Set(value);
            if (active)
                ImGui::PopStyleColor();

            if (enabled.Get()) {
                ImGui::Indent();
                bool useGameplay = Camera::GetUseGameplayValues(profile);
                if (ImGui::Checkbox("Use gameplay values", &useGameplay))
                    Camera::SetUseGameplayValues(profile, useGameplay);
                if (!useGameplay)
                    ProfileValueSliders(profile);
                if (transitionTime)
                    SliderFloatItem("Transition Time (s)", *transitionTime, 0.0f, 5.0f);
                if (effectToggle)
                    FeatureCheckbox(effectLabel, *effectToggle);
                ImGui::Unindent();
            }
            ImGui::PopID();
        }

        void BuildUI()
        {
            const ImGuiViewport* viewport = ImGui::GetMainViewport();
            ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + 40.0f, viewport->WorkPos.y + 40.0f), ImGuiCond_FirstUseEver);
            ImGui::SetNextWindowSize(ImVec2(560.0f, viewport->WorkSize.y * 0.85f), ImGuiCond_FirstUseEver);

            bool open = true;
            if (!ImGui::Begin("Beast of Reincarnation Fix", &open, ImGuiWindowFlags_NoCollapse)) {
                ImGui::End();
                if (!open)
                    SetOpen(false);
                return;
            }

            FeatureCheckbox("Freeze game while overlay is open (F12)", Config::OverlayFreeze);
            if (Camera::IsTimeFreezeActive())
                ImGui::TextColored(ActiveGreen, "Game time is frozen. Camera controls stay active.");
            else
                ImGui::TextColored(HintGray, "Game time is running.");

            ImGui::SeparatorText("Display & HUD");

            FeatureCheckbox("Fix Aspect Ratio", Config::FixAspect);
            FeatureCheckbox("Fix HUD", Config::FixHUD);

            if (FeatureCheckbox("Enemy Gauge Fix", Config::FixEnemyGauge)) {
                ImGui::Indent();
                ImGui::TextColored(HintGray, "Only applies above 2560x1440.");
                SliderFloatItem("Fill Scale X", Config::GaugeFillScaleX, 0.05f, 2.0f);
                SliderFloatItem("Fill Scale Y", Config::GaugeFillScaleY, 0.05f, 2.0f);
                SliderFloatItem("Boss Fill Scale X", Config::BossFillScaleX, 0.05f, 2.0f);
                SliderFloatItem("Boss Fill Scale Y", Config::BossFillScaleY, 0.05f, 2.0f);
                SliderFloatItem("Stagger Fill Scale X", Config::StaggerFillScaleX, 0.05f, 2.0f);
                SliderFloatItem("Stagger Fill Scale Y", Config::StaggerFillScaleY, 0.05f, 2.0f);
                ImGui::Unindent();
            }

            {
                // The subtitle feature has no Enabled flag; scale 1.0 is "off".
                static float lastActiveScale = 1.5f;
                const float scale = Config::SubtitleScale.Get();
                if (scale != 1.0f)
                    lastActiveScale = scale;
                bool scalingOn = scale != 1.0f;
                if (ImGui::Checkbox("Subtitle Scaling", &scalingOn))
                    Config::SubtitleScale.Set(scalingOn ? lastActiveScale : 1.0f);
                if (scalingOn) {
                    ImGui::Indent();
                    SliderFloatItem("Scale", Config::SubtitleScale, 0.5f, 3.0f);
                    ImGui::TextColored(HintGray, "Applies from the next subtitle line on.");
                    ImGui::Unindent();
                }
            }

            ImGui::SeparatorText("Behaviour");

            FeatureCheckbox("Keep Running When Unfocused", Config::KeepRunningWhenUnfocused);
            FeatureCheckbox("Developer Console", Config::EnableConsole);
            Hint("(requires restart)");

            ImGui::SeparatorText("Upscaler (DLSS Super Resolution)");

            // Everything in here acts on the game's OWN DLSS, not on frame generation. The
            // two checkboxes are read once during start-up and therefore say so; the two
            // combos and the slider are live, with the one caveat that DLSS only reads a
            // quality mode and a preset while it BUILDS its feature - which is why the preset
            // applies within a fifth of a second once the engine bridge exists.
            //
            // The quality mode needs a second lever: this build never re-queries the NGX
            // optimal settings and renders at a fixed percentage of its own, so the quality
            // hint alone changes nothing visible. The game thread therefore drives
            // r.ScreenPercentage from the selected mode, and the status lines below report
            // whether that write took AND what the engine really renders - the two questions
            // the user actually has.
            {
                const DlssUpgrade::Status up = DlssUpgrade::GetStatus();

                FeatureCheckbox("Fix DLSS Startup", Config::FixDLSSStartup);
                // The midhook behind this checkbox has no pattern to attach to since game
                // update 1.0.7; [Upscaler] RestoreDLSS is what actually undoes the FSR 1
                // reset there, and the hint says so rather than promising a dead fix.
                Hint("(next game start; 1.0.7 needs RestoreDLSS - see the log)");
                FeatureCheckbox("Upgrade DLSS DLL", Config::UpgradeDLSS);
                Hint("(next game start)");

                if (!up.armed) {
                    ImGui::TextColored(HintGray,
                        "Not armed. Enable [Upscaler] UpgradeDLSS, QualityMode or RenderPreset in the INI and restart.");
                }
                else {
                    if (!up.upgradeRequested) {
                        ImGui::TextColored(HintGray, "DLL override off - the game's own nvngx_dlss.dll is used.");
                    }
                    else if (!up.replacementPresent) {
                        ImGui::TextColored(ImVec4(0.95f, 0.55f, 0.45f, 1.0f),
                            "NativeDLSSG_Streamline\\nvngx_dlss.dll is missing - the game's own copy is used.");
                    }
                    else {
                        ImGui::TextColored(up.redirected ? ActiveGreen : HintGray,
                            "DLL override: %s (our copy is %s)",
                            up.redirected ? "answered at least one load" : "armed, no load intercepted yet",
                            up.replacementVersion.c_str());
                    }

                    // The number that settles the argument: whatever the game asked for,
                    // this is the DLSS runtime that is actually mapped into the process.
                    if (up.loadedVersion.empty())
                        ImGui::TextColored(HintGray, "DLSS runtime: not loaded yet (select DLSS in the graphics menu).");
                    else
                        ImGui::TextColored(ActiveGreen, "DLSS runtime in use: %s", up.loadedVersion.c_str());

                    if (!up.loadedPath.empty())
                        ImGui::TextWrapped("%s", up.loadedPath.c_str());
                }

                ImGui::Indent();

                // Quality. The wrapper around NGX's optimal-settings callback is what makes
                // this a real override: the engine renders at the resolution we answer with.
                {
                    static const char* const qualityLabels[] = {
                        "Off (game decides)", "DLAA", "Quality", "Balanced", "Performance", "Ultra Performance" };
                    static const char* const qualityValues[] = {
                        "Off", "DLAA", "Quality", "Balanced", "Performance", "UltraPerformance" };

                    int index = 0;
                    for (int i = 1; i < static_cast<int>(std::size(qualityValues)); ++i)
                        if (DlssUpgrade::ParseQuality(qualityValues[i]) == up.quality) index = i;

                    ImGui::SetNextItemWidth(200.0f);
                    if (ImGui::Combo("Quality", &index, qualityLabels, static_cast<int>(std::size(qualityLabels))))
                        DlssUpgrade::SetQuality(DlssUpgrade::ParseQuality(qualityValues[index]));
                    // Three states, because there are genuinely three. Before the first change
                    // nothing has been written yet, so nothing is proven; afterwards the
                    // readback of r.ScreenPercentage decides between a real resolution change
                    // and an NGX hint with nothing behind it. Promising "live" up front would
                    // be the same overclaim the previous "next resolution change" was, only in
                    // the other direction.
                    Hint(!up.screenPercentageProbed  ? "drives r.ScreenPercentage on change"
                         : up.screenPercentageWritable ? "applies live (r.ScreenPercentage)"
                                                       : "NGX hint only - see below");

                    // The one entry in the combo that does not mean what its name says. Shown
                    // whenever it is selected, not only in the log: a mode that silently runs
                    // at half the ratio it promises has to say so where it is picked, and the
                    // number is the one that is really in effect (the INI key below sets it).
                    if (up.quality == DlssUpgrade::ParseQuality("UltraPerformance")) {
                        const float ultra = DlssUpgrade::QualityScreenPercentage(up.quality);
                        const float real  = DlssUpgrade::UltraPerformanceRealPercentage();

                        ImGui::PushStyleColor(ImGuiCol_Text,
                            ultra > real ? HintGray : ImVec4(0.95f, 0.55f, 0.45f, 1.0f));
                        if (ultra > real)
                            ImGui::TextWrapped(
                                "Ultra Performance runs at %g%% here, not at the mode's own %g%%: this game was "
                                "measured to drop its DLSS pass below ~50%% - no NGX evaluates, no new DLSS feature "
                                "and no frame generation for as long as the mode is selected. [Upscaler] "
                                "UltraPerformanceScreenPercentage sets the value, so the real threshold can be "
                                "walked down from here.",
                                ultra, real);
                        else
                            ImGui::TextWrapped(
                                "Ultra Performance is running at the mode's real %g%% because [Upscaler] "
                                "UltraPerformanceScreenPercentage says so. On this game that switches DLSS off "
                                "entirely, and frame generation with it; 50 brings both back.",
                                ultra);
                        ImGui::PopStyleColor();
                    }

                    if (up.quality >= 0 && !up.callbackHooked) {
                        ImGui::TextColored(HintGray,
                            "Waiting for the game to ask NGX for its optimal settings - nothing is overridden yet.");
                    }
                    if (up.lastRenderWidth > 0) {
                        ImGui::TextColored(HintGray, "Last answer: render %ux%u for display %ux%u (%llu queries).",
                            up.lastRenderWidth, up.lastRenderHeight, up.lastDisplayWidth, up.lastDisplayHeight,
                            static_cast<unsigned long long>(up.callbackCalls));
                    }

                    // The line above is what the wrapper OFFERED. This one is what the engine
                    // built its last DLSS feature with, which on this build is a different
                    // thing: it stops asking after start-up. This is the number that says
                    // whether a quality change did anything.
                    if (up.createDisplayWidth > 0) {
                        ImGui::TextColored(HintGray, "Rendering %ux%u of %ux%u (%.1f%%).",
                            up.createRenderWidth, up.createRenderHeight,
                            up.createDisplayWidth, up.createDisplayHeight,
                            100.0f * static_cast<float>(up.createRenderWidth)
                                   / static_cast<float>(up.createDisplayWidth));
                    }

                    if (up.screenPercentageProbed && up.screenPercentageWritable) {
                        ImGui::TextColored(ActiveGreen,
                            up.screenPercentageDriven
                                ? "r.ScreenPercentage %g (asked for %g) - the quality mode drives the real render "
                                  "resolution."
                                : "r.ScreenPercentage %g - the game's own value, restored.",
                            up.screenPercentageValue, up.screenPercentageWanted);
                    }
                    else if (up.screenPercentageProbed) {
                        ImGui::TextColored(ImVec4(0.95f, 0.55f, 0.45f, 1.0f),
                            "r.ScreenPercentage refused the write (reads %g) - the quality mode stays an NGX hint and "
                            "this build renders at a fixed percentage, so it will not change the image.",
                            up.screenPercentageValue);
                    }
                }

                // Preset. Read exactly once per feature creation, which is why nothing written
                // here can show up before DLSS builds its next feature - see the rebuild
                // machinery in camera.cpp for how that build is asked for.
                //
                // The list follows the 310.x header, not tradition: A-D are gone from it
                // ("removed, use preset J or K") and the runtime silently substitutes its own
                // default for them, so offering them would be offering four entries that do
                // nothing. G, H, I, N and O are "do not use, reverts to default behavior" and
                // are left out for the same reason. E and F are the last CNN presets, marked
                // deprecated but still real; J..M are the transformer family, three of which
                // are simply the defaults of particular quality modes.
                {
                    static const char* const presetLabels[] = {
                        "Default", "E (legacy CNN)", "F (legacy CNN)", "J (transformer, less ghosting)",
                        "K (transformer, default)", "L (ultra perf default)", "M (perf default)" };
                    static const char* const presetValues[] = {
                        "Default", "E", "F", "J", "K", "L", "M" };

                    int index = 0;
                    for (int i = 1; i < static_cast<int>(std::size(presetValues)); ++i)
                        if (DlssUpgrade::ParsePreset(presetValues[i]) == up.preset) index = i;

                    // An INI that still names A-D keeps working, so the combo can be showing
                    // "Default" while the runtime holds something else. Say so rather than
                    // let the combo quietly misrepresent the setting.
                    const bool retired = up.preset >= 1 && up.preset <= 4;

                    ImGui::SetNextItemWidth(200.0f);
                    if (ImGui::Combo("Render Preset", &index, presetLabels, static_cast<int>(std::size(presetLabels))))
                        DlssUpgrade::SetPreset(DlssUpgrade::ParsePreset(presetValues[index]));
                    // A preset IS live once the bridge exists: the nudge makes the plugin
                    // rebuild the feature, and our CreateFeature hook writes the preset hints
                    // onto the very parameter object of that rebuild. ~0.2 s is the nudge plus
                    // the 120 ms the plugin is given before the value is put back.
                    Hint(up.rebuildAvailable ? "applies live (~0.2 s)" : "only read when DLSS rebuilds");

                    if (retired) {
                        ImGui::TextColored(ImVec4(0.95f, 0.55f, 0.45f, 1.0f),
                            "The INI selects preset %s, which the 310.x runtime removed - it falls back to its own "
                            "default. Pick one above to replace it.", DlssUpgrade::PresetName(up.preset));
                    }

                    ImGui::TextColored(HintGray,
                        "K is the transformer model of the 310.x runtime and the reason to upgrade the DLL; "
                        "%llu DLSS feature(s) built so far.",
                        static_cast<unsigned long long>(up.featuresCreated));
                }

                // What the game thread found, and whether it can act on a change. This is the
                // difference between "applies immediately" and "applies eventually", so it is
                // worth a line of its own rather than a tooltip.
                if (!up.engineProbed) {
                    ImGui::TextColored(HintGray, "Engine bridge: waiting for a world to survey the DLSS plugin's console variables.");
                }
                else if (up.rebuildAvailable) {
                    ImGui::TextColored(ActiveGreen,
                        "Engine bridge: %s drives the rebuild (%llu requested, %llu performed).",
                        up.rebuildVariable.c_str(),
                        static_cast<unsigned long long>(up.rebuildsRequested),
                        static_cast<unsigned long long>(up.rebuildsPerformed));
                    ImGui::TextWrapped(
                        "Moving that variable and putting it back makes the DLSS plugin re-create its feature; our "
                        "hooks inject the preset AND the quality hint into that creation, so a PRESET change lands "
                        "live. A QUALITY change is a different render resolution, and this build does not take that "
                        "from NGX - it was measured rendering at a fixed 50%% in every mode - so r.ScreenPercentage is "
                        "written first and the rebuild then follows at the new resolution.");
                }
                else {
                    // The percentage driver is independent of this bridge: it is a plain engine
                    // console variable, so a build without a usable r.NGX.* variable still
                    // gets the quality mode's resolution - it only loses the forced rebuild.
                    ImGui::TextColored(HintGray,
                        "Engine bridge: no usable r.NGX.* console variable on this build - a PRESET change waits for the "
                        "next resolution or DLSS-mode change. A quality change still goes through r.ScreenPercentage, "
                        "which does not need this bridge. Found: %s",
                        up.engineVariables.empty() ? "none" : up.engineVariables.c_str());
                }

                // Sharpness. Not an NGX setting at all - see the INI comment.
                SliderFloatItem("Sharpness", Config::UpscalerSharpness, 0.0f, 2.0f);
                ImGui::TextColored(HintGray,
                    "Engine tonemapper sharpening (r.Tonemapper.Sharpen). DLSS has had no sharpener of its own "
                    "since 2.5.1. 0 restores the game's value.");

                ImGui::Unindent();
            }

            ImGui::SeparatorText("DLSS Frame Generation");

            // Deliberately mostly read-out, not settings. Everything that brings the DLSS-G
            // pipeline up - the diagnostics master switch, the graphics redirection, the
            // Streamline probe - is consumed once during startup, long before this window can
            // exist. Offering checkboxes for those would offer controls that do nothing.
            // What the overlay CAN do is the one switch the per-frame path re-reads, and
            // showing the four numbers that say whether frame generation actually runs.
            {
                const DlssG::Status fg = DlssG::GetStatus();
                const SwapChainFix::Status sc = SwapChainFix::GetStatus();

                // First, because without it nothing below can work and every call still
                // reports success: Streamline initialises none of its plugins until it has
                // been given a device.
                if (sc.armed && !sc.deviceHandedToSl) {
                    ImGui::TextColored(ImVec4(0.95f, 0.55f, 0.45f, 1.0f),
                        "Streamline has NO device - frame generation cannot start.");
                }

                if (!fg.armed) {
                    ImGui::TextColored(HintGray,
                        "Not armed. Set [DLSSG] Enable = true in the INI and restart the game.");
                }
                else if (fg.slDisabled) {
                    ImGui::TextColored(ImVec4(0.95f, 0.55f, 0.45f, 1.0f),
                        "Streamline was switched off for this session after an error. See the diag log.");
                }
                else {
                    bool enabled = fg.frameGenerationOn;
                    if (ImGui::Checkbox("Frame Generation", &enabled))
                        DlssG::SetFrameGeneration(enabled);
                    Hint("applies on the next frame");

                    ImGui::TextColored(HintGray, "Requires NVIDIA DLSS selected in the game's graphics settings.");

                    // The number the whole port turns on: anything above 1 means a generated
                    // frame was actually presented.
                    if (!fg.everQueried) {
                        ImGui::TextColored(HintGray, "Frames presented: waiting for the first DLSS-G state query.");
                    }
                    else {
                        const bool generating = fg.framesPresentedPeak > 1;
                        ImGui::TextColored(generating ? ActiveGreen : HintGray,
                            "Frames presented: %u (peak %u)%s", fg.framesPresented, fg.framesPresentedPeak,
                            generating ? "  - generating" : "  - nothing generated yet");
                        ImGui::TextColored(HintGray, "VRAM estimate: %llu MB",
                            static_cast<unsigned long long>(fg.vramBytes / (1024ull * 1024ull)));
                        ImGui::TextWrapped("Status: %s", fg.statusText.c_str());
                    }

                    if (!fg.optionsAccepted && enabled)
                        ImGui::TextColored(HintGray, "slDLSSGSetOptions(eOn) has not been accepted yet.");

                    ImGui::Indent();

                    // Multiplier. The driver's numFramesToGenerateMax caps what an options
                    // call may ask for; until the first state query answers it is unknown
                    // and everything beyond 2x stays disabled rather than guessed at.
                    {
                        const int maxFrames = fg.generateMax > 0 ? static_cast<int>(fg.generateMax) : 1;
                        const int current   = static_cast<int>(fg.framesToGenerate);
                        const std::string preview = std::format("{}x", current + 1);
                        ImGui::SetNextItemWidth(120.0f);
                        if (ImGui::BeginCombo("Multiplier", preview.c_str())) {
                            for (int frames = 1; frames <= 5; ++frames) {
                                const bool allowed = frames <= maxFrames;
                                if (!allowed)
                                    ImGui::BeginDisabled();
                                if (ImGui::Selectable(std::format("{}x", frames + 1).c_str(), frames == current))
                                    DlssG::SetFramesToGenerate(frames);
                                if (!allowed)
                                    ImGui::EndDisabled();
                            }
                            ImGui::EndCombo();
                        }
                        if (fg.generateMax > 0)
                            Hint(std::format("driver allows up to {}x", fg.generateMax + 1).c_str());
                        else
                            Hint("driver max not reported yet - 2x only");
                    }

                    // Reflex. DLSS-G requires it; the checkbox exists for the A/B test and
                    // announces the consequence in the log when switched off.
                    {
                        bool reflex = fg.reflexOn;
                        if (ImGui::Checkbox("Reflex", &reflex))
                            DlssG::SetReflex(reflex);
                        Hint("required by DLSS-G");

                        if (reflex) {
                            ImGui::Indent();
                            bool boost = fg.reflexBoost;
                            if (ImGui::Checkbox("Boost", &boost))
                                DlssG::SetReflexBoost(boost);
                            Hint("holds GPU clocks up when CPU-bound");

                            int limit = fg.reflexFpsLimit;
                            ImGui::SetNextItemWidth(180.0f);
                            if (ImGui::SliderInt("FPS Limit", &limit, 0, 240, limit == 0 ? "off" : "%d fps"))
                                DlssG::SetReflexFpsLimit(limit);
                            ImGui::TextColored(HintGray,
                                "Caps the PRESENTED rate - what you see. With 2x generation half of it is rendered.");
                            ImGui::Unindent();
                        }
                    }

                    {
                        bool menuDetection = fg.menuDetection;
                        if (ImGui::Checkbox("Pause In Fullscreen Menus", &menuDetection))
                            DlssG::SetFullscreenMenuDetection(menuDetection);
                        Hint("DLSS-G detects menus and stops interpolating");

                        bool uiRecomposition = fg.uiRecomposition;
                        if (ImGui::Checkbox("UI Recomposition", &uiRecomposition))
                            DlssG::SetUiRecomposition(uiRecomposition);
                        Hint("(experimental) rebuild the HUD region instead of interpolating it");
                    }

                    // Developer A/B switches. Deliberately invisible in a normal user
                    // install: forcing any of them makes the image WORSE on this game
                    // (the MV declarations are already correct, the reset flag is
                    // wanted, the debug view is a magnifier). [Diagnostics] Enabled
                    // is the dev-mode signal that reveals them.
                    if (Config::DiagEnabled) {
                        ImGui::SeparatorText("Frame Generation A/B (Diagnostics)");

                        bool skipReset = fg.skipReset;
                        if (ImGui::Checkbox("Ignore Reset Flag", &skipReset))
                            DlssG::SetSkipReset(skipReset);
                        Hint("(A/B) keep interpolating across camera cuts");

                        bool showOnly = fg.showOnlyInterpolated;
                        if (ImGui::Checkbox("Show Only Generated Frames", &showOnly))
                            DlssG::SetShowOnlyInterpolatedFrame(showOnly);
                        Hint("(debug) makes interpolation artefacts stand still");

                        const char* dilatedModes[] = { "Auto", "On", "Off" };
                        int index = fg.mvDilated < 0 ? 0 : fg.mvDilated == 1 ? 1 : 2;
                        ImGui::SetNextItemWidth(120.0f);
                        if (ImGui::Combo("MV Dilated", &index, dilatedModes, 3))
                            DlssG::SetMotionVectorsDilated(index == 0 ? -1 : index == 1 ? 1 : 0);
                        Hint("(A/B) auto = derived from the MV resolution");

                        bool jittered = fg.mvJittered;
                        if (ImGui::Checkbox("MV Jittered", &jittered))
                            DlssG::SetMotionVectorsJittered(jittered);
                        Hint("(A/B) declare TAA jitter in the motion vectors");
                    }

                    ImGui::Unindent();
                }

                if (sc.armed && ImGui::CollapsingHeader("Swapchain")) {
                    if (!sc.factoryHooked) {
                        ImGui::TextColored(HintGray, "The DXGI factory was never hooked - no swapchain was seen.");
                    }
                    else {
                        // DLSS-G needs three back buffers. This line is the one the port
                        // stopped on, which is why it shows both numbers side by side.
                        const bool enough = sc.actualBuffers >= 3;
                        ImGui::TextColored(sc.actualBuffers == 0 ? HintGray : (enough ? ActiveGreen : ImVec4(0.95f, 0.55f, 0.45f, 1.0f)),
                            "Back buffers: game asked for %u, swapchain reports %u (minimum forced: %s)",
                            sc.requestedByGame, sc.actualBuffers,
                            sc.minBackBuffers == 0 ? "off" : std::to_string(sc.minBackBuffers).c_str());

                        if (!sc.swapChainHooked) {
                            ImGui::TextColored(HintGray, "No swapchain has been created through the hooked factory yet.");
                        }
                        else {
                            ImGui::TextColored(HintGray, "GetCurrentBackBufferIndex per frame: %s",
                                !sc.isVersion3      ? "no - the swapchain is not an IDXGISwapChain3"
                                : sc.callBackBufferIndex ? "yes" : "off in the INI");
                            ImGui::TextColored(HintGray, "Presents through the hook: %llu",
                                static_cast<unsigned long long>(sc.presentCount));

                            // The vsync override lives in the Present detour; with FG on,
                            // vsync paces the presented rate down to the refresh rate and
                            // eats the gain, so this is where it is worth changing.
                            const char* vsyncModes[] = { "Game decides", "Force on", "Force off" };
                            int index = sc.forceVsync < 0 ? 0 : sc.forceVsync == 1 ? 1 : 2;
                            ImGui::SetNextItemWidth(160.0f);
                            if (ImGui::Combo("VSync", &index, vsyncModes, 3))
                                SwapChainFix::SetForceVsync(index == 0 ? -1 : index == 1 ? 1 : 0);
                            Hint("applies on the next present");

                            ImGui::TextColored(HintGray, "Game passes syncInterval %u, flags 0x%X.%s",
                                sc.gameSyncInterval, sc.gamePresentFlags,
                                sc.tearingFlagAdded ? "  Tearing flag on the swapchain." : "");
                            if (sc.forceVsync == 0 && !sc.tearingFlagAdded)
                                ImGui::TextColored(HintGray,
                                    "For real tearing set [DLSSG] AllowTearing = true (needs a game restart).");
                        }
                    }
                }
            }

            ImGui::SeparatorText("Camera");

            FeatureCheckbox("Disable Camera Lag", Config::DisableCameraLag);
            FeatureCheckbox("Disable Mouse Smoothing", Config::DisableMouseSmoothing);

            {
                const bool active = Camera::GetActiveProfile() == static_cast<int>(Camera::OverlayProfile::Gameplay);
                const std::string label = std::format("Camera Adjustments{}###gameplay", active ? "  (Active)" : "");
                if (active)
                    ImGui::PushStyleColor(ImGuiCol_Text, ActiveGreen);
                bool value = Config::AdjustCamera.Get();
                if (ImGui::Checkbox(label.c_str(), &value))
                    Config::AdjustCamera.Set(value);
                if (active)
                    ImGui::PopStyleColor();

                if (Config::AdjustCamera.Get()) {
                    ImGui::Indent();
                    ImGui::PushID("gameplay");
                    ProfileValueSliders(Camera::OverlayProfile::Gameplay);
                    ImGui::PopID();
                    if (FeatureCheckbox("Camera Hotkeys (F6-F10, Numpad, Arrows)", Config::CameraHotkeys)) {
                        ImGui::Indent();
                        SliderFloatItem("FOV Step", Config::CameraFOVStep, 0.1f, 10.0f, "%.1f");
                        SliderFloatItem("Distance Step", Config::CameraDistanceStep, 1.0f, 100.0f, "%.0f");
                        SliderFloatItem("Position Step", Config::CameraPositionStep, 0.001f, 1.0f, "%.3f");
                        ImGui::Unindent();
                    }
                    ImGui::Unindent();
                }
            }

            CameraProfileSection("Combat", Camera::OverlayProfile::Combat,
                Config::AdjustCombatCamera, &Config::CombatTransitionTime, nullptr, nullptr);
            CameraProfileSection("Vehicle", Camera::OverlayProfile::Vehicle,
                Config::AdjustVehicleCamera, nullptr, nullptr, nullptr);
            CameraProfileSection("Obstructed", Camera::OverlayProfile::Obstructed,
                Config::AdjustObstructedCamera, &Config::ObstructedTransitionTime, nullptr, nullptr);
            CameraProfileSection("Ku Attack", Camera::OverlayProfile::KuAttack,
                Config::AdjustKuAttackCamera, nullptr, &Config::DisableKuAttackRadialBlur, "Disable Radial Blur");
            CameraProfileSection("Finisher", Camera::OverlayProfile::Finisher,
                Config::AdjustFinisherCamera, nullptr, &Config::DisableFinisherConcentrationBlur, "Disable Concentration Blur");

            ImGui::SeparatorText("Config");

            if (ImGui::Button("Save all settings to INI"))
                Camera::RequestConfigSave();
            ImGui::SameLine();
            if (ImGui::Button("Reload INI"))
                Camera::RequestConfigReload();
            ImGui::TextColored(HintGray,
                "Same as F11 / F5; runs on the game thread. Save writes every setting on this window - "
                "camera, upscaler and frame generation - so they survive a restart.");

            // The price of never blocking the present thread: when the GPU has
            // not retired the overlay's previous submission the frame is handed
            // through without a draw. A slowly climbing number is healthy (the
            // UI simply refreshes below the presented rate); a number that
            // climbs as fast as the frame rate means the overlay is starved.
            if (Config::DiagEnabled) {
                ImGui::TextColored(HintGray, "Overlay frames skipped (GPU still busy): %llu",
                    static_cast<unsigned long long>(SkippedPresents.load(std::memory_order_relaxed)));
            }

            if (ImGui::CollapsingHeader("Hotkey Reference")) {
                ImGui::TextUnformatted(
                    "F5   Reload INI\n"
                    "F6/F7   FOV -/+\n"
                    "F8/F9   Camera distance -/+\n"
                    "F10  Reset profile to INI values\n"
                    "F11  Save all settings to INI\n"
                    "F12  Toggle this overlay\n"
                    "Numpad 4/6, 2/8   Position offsets\n"
                    "Hold Ctrl: Ku profile, Alt: Finisher,\n"
                    "Ctrl+Alt (AltGr): Combat, Shift: Vehicle,\n"
                    "Ctrl+Shift: Obstructed (Arrows for position)"
                );
            }

            ImGui::End();
            if (!open)
                SetOpen(false);
        }

        // Caller holds StateMutex. Acquires the live back buffer for exactly
        // this frame; no reference survives, so resizes and swapchain
        // recreations that bypass our hooks cannot be broken by us. Submits on
        // BoundQueue - the queue the renderer was initialized against.
        void RenderFrame()
        {
            ID3D12CommandQueue* queue = BoundQueue;
            DXGI_SWAP_CHAIN_DESC1 desc{};
            if (FAILED(SwapChain3->GetDesc1(&desc)))
                return;
            if (desc.Format != SwapChainFormat) {
                // The pipeline state bakes the RTV format; rebuild lazily.
                TeardownRenderer("swapchain format changed");
                return;
            }

            const UINT backBufferIndex = SwapChain3->GetCurrentBackBufferIndex();
            ID3D12Resource* backBuffer = nullptr;
            if (FAILED(SwapChain3->GetBuffer(backBufferIndex, IID_PPV_ARGS(&backBuffer))))
                return;

            FrameContext& frame = Frames[FrameIndex];
            // The caller already established that this context is free and
            // holds StateMutex throughout, so this cannot normally trip; it
            // stays as a guard because resetting an allocator whose commands
            // are still executing is undefined behaviour, and skipping is
            // always the cheaper answer than waiting on the present thread.
            if (!IsFrameContextFree(frame)) {
                backBuffer->Release();
                return;
            }
            frame.Allocator->Reset();
            CommandList->Reset(frame.Allocator, nullptr);

            D3D12_RENDER_TARGET_VIEW_DESC rtvDesc{};
            rtvDesc.Format = RtvFormat;
            rtvDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
            const D3D12_CPU_DESCRIPTOR_HANDLE rtv{
                RtvHeap->GetCPUDescriptorHandleForHeapStart().ptr
                + static_cast<SIZE_T>(FrameIndex) * RtvDescriptorSize
            };
            Device->CreateRenderTargetView(backBuffer, &rtvDesc, rtv);

            D3D12_RESOURCE_BARRIER barrier{};
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Transition.pResource = backBuffer;
            barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
            barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
            CommandList->ResourceBarrier(1, &barrier);

            CommandList->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
            CommandList->SetDescriptorHeaps(1, &SrvHeap);
            ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), CommandList);

            std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
            CommandList->ResourceBarrier(1, &barrier);
            CommandList->Close();

            ID3D12CommandList* lists[]{CommandList};
            // Through the trampoline so the submission does not re-enter the
            // queue-capture hook.
            ExecuteCommandListsHook.stdcall<void>(queue, 1u, lists);
            queue->Signal(frame.Fence, ++frame.FenceValue);
            FrameIndex = (FrameIndex + 1) % FramesInFlight;

            // The swapchain owns its buffers; this reference must not outlive
            // the frame.
            backBuffer->Release();
        }

        void RenderOverlay(IDXGISwapChain* swapchain)
        {
            // Closed overlay: presentation stays completely untouched.
            if (!OverlayOpen.load(std::memory_order_relaxed))
                return;

            static std::atomic<bool> presentSeenLogged{false};
            if (!presentSeenLogged.exchange(true))
                LOG_WARN("Overlay: Present hook is live (first present with the overlay open).");

            // Prefer the queue that last submitted on THIS thread: the flip is
            // ordered against it (frame generation composes on its present
            // queue and presents from the same thread). The globally captured
            // first direct queue is only the fallback for present paths that
            // never submit on the presenting thread.
            ID3D12CommandQueue* queue = TlsLastQueue;
            if (queue
                && (IsQueueBlocked(queue) || queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT))
                queue = nullptr;
            if (!queue)
                queue = GameQueue.load(std::memory_order_acquire);
            if (!queue || IsQueueBlocked(queue))
                return;

            std::lock_guard lock(StateMutex);
            if (!EnsureRenderer(swapchain, queue))
                return;

            // In a frame-generation stack more than one real swapchain can
            // present. Stay bound to ours; if it stops presenting entirely the
            // game recreated it - rebind to whoever presents instead.
            if (swapchain != KnownSwapChain) {
                if (++ForeignPresentStreak > 180)
                    TeardownRenderer("bound swapchain stopped presenting");
                return;
            }
            ForeignPresentStreak = 0;

            // Skip, never wait. This runs on the present thread, inside a stack
            // that contains DLSS frame generation: DLSS-G paces its interpolated
            // present against the Reflex frame markers and rejects a present
            // that arrives out of step ("sl.reflex must be enabled and active
            // <n> != <n+1>"), at which point it stops interpolating and the
            // image flickers. Blocking here for a frame context that is still in
            // flight produced exactly that jitter, so a busy context now means
            // the overlay sits this present out and the frame is handed through
            // untouched. The check happens BEFORE ImGui_ImplDX12_NewFrame so no
            // ImGui frame is started that would then have to be discarded, and
            // the backend's own frame-resource index stays in lockstep with
            // FrameIndex (both advance only when a frame is really drawn).
            //
            // Queued key/wheel messages are left in their queue and replayed on
            // the next drawn frame; mouse position and buttons are polled, so a
            // skipped frame loses no input.
            if (!IsFrameContextFree(Frames[FrameIndex])) {
                SkippedPresents.fetch_add(1, std::memory_order_relaxed);
                if (++BusyContextStreak > MaxBusyContextStreak) {
                    // Not jitter any more: this queue has not retired our work
                    // in ~600 presents, so it is the wrong queue (idle, or
                    // fence-waiting on the very present we run inside of).
                    // Drop it and rebuild against whichever queue presents next.
                    LOG_WARN(
                        "Overlay: Command queue 0x{:X} did not retire the overlay's work in {} presents; "
                        "discarding it and rebuilding.",
                        reinterpret_cast<std::uintptr_t>(BoundQueue), MaxBusyContextStreak
                    );
                    BlockQueue(BoundQueue);
                    TeardownRenderer("command queue never retires our work");
                }
                return;
            }
            BusyContextStreak = 0;

            ImGuiIO& io = ImGui::GetIO();
            io.MouseDrawCursor = true; // the game hides/warps the OS cursor

            ReplayQueuedMessages();
            PollMouseButtons(io);

            ImGui_ImplDX12_NewFrame();
            ImGui_ImplWin32_NewFrame();
            ImGui::NewFrame();

            // Escape closes; polled because raw-input configurations can starve
            // the WNDPROC of key messages.
            static bool escapeWasDown = false;
            const bool escapeDown = (GetAsyncKeyState(VK_ESCAPE) & 0x8000) != 0;
            if (escapeDown && !escapeWasDown && !io.WantTextInput)
                SetOpen(false);
            escapeWasDown = escapeDown;

            BuildUI();

            ImGui::Render();
            WantCaptureMouse.store(io.WantCaptureMouse, std::memory_order_relaxed);
            WantCaptureKeyboard.store(io.WantCaptureKeyboard, std::memory_order_relaxed);
            RenderFrame();
        }

        // ---- Hooks -----------------------------------------------------------

        HRESULT STDMETHODCALLTYPE HookedPresent(IDXGISwapChain* swapchain, UINT syncInterval, UINT flags)
        {
            // DXGI_PRESENT_TEST is an occlusion probe, not a real present; and
            // dxgi implements Present over Present1 internally, so the nested
            // call must not render a second time.
            if (!InPresentCall && !(flags & DXGI_PRESENT_TEST))
                RenderOverlay(swapchain);

            const bool wasInPresent = std::exchange(InPresentCall, true);
            const HRESULT result = PresentHook.stdcall<HRESULT>(swapchain, syncInterval, flags);
            InPresentCall = wasInPresent;
            return result;
        }

        HRESULT STDMETHODCALLTYPE HookedPresent1(
            IDXGISwapChain1* swapchain,
            UINT syncInterval,
            UINT flags,
            const DXGI_PRESENT_PARAMETERS* parameters)
        {
            if (!InPresentCall && !(flags & DXGI_PRESENT_TEST))
                RenderOverlay(swapchain);

            const bool wasInPresent = std::exchange(InPresentCall, true);
            const HRESULT result = Present1Hook.stdcall<HRESULT>(swapchain, syncInterval, flags, parameters);
            InPresentCall = wasInPresent;
            return result;
        }

        HRESULT STDMETHODCALLTYPE HookedResizeBuffers(
            IDXGISwapChain* swapchain,
            UINT bufferCount,
            UINT width,
            UINT height,
            DXGI_FORMAT newFormat,
            UINT flags)
        {
            // No buffer references are cached, so the resize itself cannot be
            // blocked by us; only in-flight GPU work must be done.
            {
                std::lock_guard lock(StateMutex);
                if (RendererReady.load(std::memory_order_relaxed) && swapchain == KnownSwapChain)
                    DrainGpu();
            }
            return ResizeBuffersHook.stdcall<HRESULT>(swapchain, bufferCount, width, height, newFormat, flags);
        }

        void STDMETHODCALLTYPE HookedExecuteCommandLists(
            ID3D12CommandQueue* queue,
            UINT count,
            ID3D12CommandList* const* lists)
        {
            // No AddRef anywhere here: presentation queues outlive this mod.
            TlsLastQueue = queue;

            if (!GameQueue.load(std::memory_order_acquire) && !IsQueueBlocked(queue)) {
                // Fallback capture only; the thread-local queue above is what
                // the Present hook prefers.
                if (queue->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT)
                    GameQueue.store(queue, std::memory_order_release);
            }
            ExecuteCommandListsHook.stdcall<void>(queue, count, lists);
        }
    }

    void Install()
    {
        if (HooksInstalled.load(std::memory_order_relaxed))
            return;

        if (!Config::OverlayEnabled) {
            LOG_INFO("Overlay: Disabled in the INI.");
            return;
        }

        // Resolve the DXGI/D3D12 entry points from a throwaway device,
        // explicitly through System32: the game folder ships a dxgi.dll proxy
        // (OptiScaler), and a dummy swapchain created through a proxy both
        // lands the hooks on wrapper code and lets the proxy latch onto a
        // swapchain that is destroyed a moment later. The system DLL gives the
        // real DXGI vtables, which every proxy eventually presents through.
        // (D3D12 devices all share the process-wide Agility/D3D12Core runtime,
        // so the queue vtable is the game's either way.)
        wchar_t systemDirectory[MAX_PATH]{};
        if (!GetSystemDirectoryW(systemDirectory, MAX_PATH)) {
            LOG_ERROR("Overlay: Could not resolve the system directory; the overlay stays disabled.");
            return;
        }
        const std::wstring d3d12Path = std::wstring(systemDirectory) + L"\\d3d12.dll";
        const std::wstring dxgiPath = std::wstring(systemDirectory) + L"\\dxgi.dll";
        const HMODULE d3d12Module = LoadLibraryW(d3d12Path.c_str());
        const HMODULE dxgiModule = LoadLibraryW(dxgiPath.c_str());
        const auto createDevice = d3d12Module
            ? reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(GetProcAddress(d3d12Module, "D3D12CreateDevice"))
            : nullptr;
        using CreateFactoryFn = HRESULT(WINAPI*)(REFIID, void**);
        const auto createFactory = dxgiModule
            ? reinterpret_cast<CreateFactoryFn>(GetProcAddress(dxgiModule, "CreateDXGIFactory1"))
            : nullptr;
        if (!createDevice || !createFactory) {
            LOG_ERROR("Overlay: Could not resolve the D3D12/DXGI entry points; the overlay stays disabled.");
            return;
        }

        const HWND dummyWindow = CreateWindowExW(
            0, L"STATIC", L"BoRFixOverlaySetup", WS_OVERLAPPED,
            0, 0, 2, 2, nullptr, nullptr, nullptr, nullptr
        );
        if (!dummyWindow) {
            LOG_ERROR("Overlay: Could not create the setup window; the overlay stays disabled.");
            return;
        }

        ID3D12Device* device = nullptr;
        ID3D12CommandQueue* queue = nullptr;
        IDXGIFactory4* factory = nullptr;
        IDXGISwapChain1* swapchain = nullptr;

        const auto cleanup = [&]() {
            SafeRelease(swapchain);
            SafeRelease(factory);
            SafeRelease(queue);
            SafeRelease(device);
            DestroyWindow(dummyWindow);
        };

        if (FAILED(createDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))) {
            LOG_ERROR("Overlay: D3D12CreateDevice failed; the overlay stays disabled.");
            cleanup();
            return;
        }

        D3D12_COMMAND_QUEUE_DESC queueDesc{};
        queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (FAILED(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue)))
            || FAILED(createFactory(IID_PPV_ARGS(&factory)))) {
            LOG_ERROR("Overlay: Could not create the setup queue/factory; the overlay stays disabled.");
            cleanup();
            return;
        }

        DXGI_SWAP_CHAIN_DESC1 swapchainDesc{};
        swapchainDesc.Width = 2;
        swapchainDesc.Height = 2;
        swapchainDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        swapchainDesc.SampleDesc.Count = 1;
        swapchainDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        swapchainDesc.BufferCount = 2;
        swapchainDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        if (FAILED(factory->CreateSwapChainForHwnd(queue, dummyWindow, &swapchainDesc, nullptr, nullptr, &swapchain))) {
            LOG_ERROR("Overlay: Could not create the setup swapchain; the overlay stays disabled.");
            cleanup();
            return;
        }

        void** swapchainVtable = *reinterpret_cast<void***>(swapchain);
        void** queueVtable = *reinterpret_cast<void***>(queue);
        void* presentAddress = swapchainVtable[8];          // IDXGISwapChain::Present
        void* resizeBuffersAddress = swapchainVtable[13];   // IDXGISwapChain::ResizeBuffers
        void* present1Address = swapchainVtable[22];        // IDXGISwapChain1::Present1
        void* executeCommandListsAddress = queueVtable[10]; // ID3D12CommandQueue::ExecuteCommandLists
        cleanup();

        ExecuteCommandListsHook = safetyhook::create_inline(executeCommandListsAddress, reinterpret_cast<void*>(&HookedExecuteCommandLists));
        PresentHook = safetyhook::create_inline(presentAddress, reinterpret_cast<void*>(&HookedPresent));
        Present1Hook = safetyhook::create_inline(present1Address, reinterpret_cast<void*>(&HookedPresent1));
        ResizeBuffersHook = safetyhook::create_inline(resizeBuffersAddress, reinterpret_cast<void*>(&HookedResizeBuffers));

        if (!PresentHook || !Present1Hook || !ResizeBuffersHook || !ExecuteCommandListsHook) {
            LOG_ERROR(
                "Overlay: Hook installation incomplete (Present: {}, Present1: {}, ResizeBuffers: {}, ExecuteCommandLists: {}).",
                static_cast<bool>(PresentHook),
                static_cast<bool>(Present1Hook),
                static_cast<bool>(ResizeBuffersHook),
                static_cast<bool>(ExecuteCommandListsHook)
            );
            return;
        }

        HooksInstalled.store(true, std::memory_order_release);
        LOG_INFO("Overlay: Installed the DXGI/D3D12 presentation hooks.");
    }

    bool IsOpen()
    {
        return OverlayOpen.load(std::memory_order_relaxed);
    }

    void SetOpen(bool open)
    {
        // The hooks are only installed on the first open, so game startup
        // never sees a single patched byte in the presentation path. Install
        // runs on the game thread (F12 handler) and takes a few milliseconds.
        if (open && !HooksInstalled.load(std::memory_order_relaxed)) {
            static std::atomic<bool> installAttempted{false};
            if (!installAttempted.exchange(true))
                Install();
            // Without hooks the overlay must not swallow input or engage the
            // freeze through an "open" state nothing can ever show.
            if (!HooksInstalled.load(std::memory_order_relaxed))
                return;
        }
        OverlayOpen.store(open, std::memory_order_relaxed);
        if (!open) {
            WantCaptureMouse.store(false, std::memory_order_relaxed);
            WantCaptureKeyboard.store(false, std::memory_order_relaxed);
            std::lock_guard lock(MessageMutex);
            QueuedMessages.clear();
        }
    }

    bool Toggle()
    {
        const bool open = !IsOpen();
        SetOpen(open);
        return IsOpen();
    }

    bool HandleWindowMessage(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
    {
        if (!OverlayOpen.load(std::memory_order_relaxed) || !RendererReady.load(std::memory_order_relaxed))
            return false;

        const bool mouseMessage = (message >= WM_MOUSEFIRST && message <= WM_MOUSELAST)
            || message == WM_MOUSEHOVER
            || message == WM_SETCURSOR;
        const bool keyboardMessage = message >= WM_KEYFIRST && message <= WM_KEYLAST;

        // Wheel, keys, and characters travel through the queue; mouse position
        // and buttons are polled on the render thread instead.
        if (keyboardMessage || message == WM_MOUSEWHEEL || message == WM_MOUSEHWHEEL) {
            std::lock_guard lock(MessageMutex);
            if (QueuedMessages.size() < 512)
                QueuedMessages.push_back({window, message, wParam, lParam});
        }

        // Swallow only what the UI actually captures, so the camera stays
        // controllable while the overlay is open (the point of the freeze).
        if (WantCaptureMouse.load(std::memory_order_relaxed) && (mouseMessage || message == WM_INPUT))
            return true;
        if (WantCaptureKeyboard.load(std::memory_order_relaxed) && keyboardMessage)
            return true;
        return false;
    }
}
