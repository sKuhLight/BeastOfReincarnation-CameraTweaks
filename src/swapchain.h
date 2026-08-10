#pragma once

#include <cstdint>
#include <functional>
#include <string_view>

// P5 of the DLSS-G runtime port (docs/windgk_dlssg_investigation.md, Addendum 6).
//
// Addendum 6 stopped the port at one concrete, named wall: everything Streamline asks
// for is accepted - device, tags, constants, options - and DLSS-G still generates
// nothing. The first suspect on that list is the swapchain:
//
//     "Created swap-chain ... buffers 2 (requested 3)"
//
// DLSS-G needs three back buffers; it presents a generated frame between two rendered
// ones and has nowhere to put it with only two. The correction was described there but
// not built, because it needs something we did not have: a way to see the swapchain
// description BEFORE Streamline does.
//
// We could not, because of the shape of the redirection. gfxinit hands the game the
// factory sl.interposer.dll returned, and the game calls CreateSwapChainForHwnd on THAT
// object - inside Streamline, past anything of ours. Addendum 6 called the missing piece
// "eine eigene COM-Hülle um die Factory".
//
// This module is that piece, minus the hull. Instead of a full IDXGIFactory7 wrapper -
// forty-odd forwarding methods, each one a chance to get a signature wrong - it clones
// the vtable of the factory instance Streamline returned and replaces two entries:
// CreateSwapChain (10) and CreateSwapChainForHwnd (15). Everything else keeps pointing
// at Streamline's own code. safetyhook::VmtHook does the cloning; it swaps the vtable
// pointer of that one object, so no other factory in the process is affected.
//
// The two detours do exactly two things:
//
//   1. Raise BufferCount to at least three, on a COPY of the description. The game's
//      own struct is never written to. What the game asked for is logged first, so the
//      Streamline log line above can finally be read in the right direction - it is
//      Streamline's, not ours, and it was never clear whether "2" was what the game
//      requested or what it got.
//
//   2. Clone the vtable of the swapchain that comes back and replace Present (8),
//      Present1 (22), ResizeBuffers (13) and ResizeBuffers1 (39).
//
// The swapchain hook covers the second suspect from Addendum 6:
// eFailGetCurrentBackBufferIndexNotCalled. sl_dlss_g.h requires D3D integrations to call
// IDXGISwapChain3::GetCurrentBackBufferIndex; Unreal does not, and we could not do it in
// its place because the proxy swapchain was out of reach. Now it is not: the Present
// detour calls it once per frame before forwarding. The ResizeBuffers detours keep the
// buffer count from falling back to two when the game changes resolution.
//
// Nothing here is required for the mod to work. Failing to hook is logged and ignored;
// the game keeps the untouched Streamline objects and behaves exactly as before.
namespace SwapChainFix
{
    using LogSink = std::function<void(std::string_view)>;

    struct Settings
    {
        // [DLSSG] ForceBackBufferCount. The minimum BufferCount forced onto every
        // swapchain created from the redirected factory. 0 turns the correction off and
        // leaves the description untouched, which is the A/B counterpart: with it at 0
        // the module still logs what the game asked for and still calls
        // GetCurrentBackBufferIndex, so the two suspects can be tested separately.
        unsigned minBackBuffers = 3;

        // [DLSSG] CallBackBufferIndex. Whether the Present detour calls
        // IDXGISwapChain3::GetCurrentBackBufferIndex on the game's behalf.
        bool callBackBufferIndex = true;

        // [DLSSG] ForceVsync. What the Present detour does to the sync interval:
        //   -1 - nothing, the game's own values pass through (default).
        //    1 - force vsync ON: syncInterval 0 becomes 1 and the
        //        DXGI_PRESENT_ALLOW_TEARING flag is stripped. This is the tearing fix
        //        for frame generation: with FG the presented rate easily exceeds the
        //        refresh rate, and an unsynced present then tears.
        //    0 - force vsync OFF: syncInterval becomes 0. The tearing flag is only
        //        added when allowTearing below put the matching creation flag on the
        //        swapchain; otherwise the game adds it itself when its vsync is off.
        int forceVsync = -1;

        // [DLSSG] AllowTearing. Adds DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING to the swapchain
        // description (when the OS reports support) and keeps it across ResizeBuffers.
        // Presents then carry DXGI_PRESENT_ALLOW_TEARING while ForceVsync = 0 and the
        // swapchain is windowed. This is what lets frame generation run uncapped on a
        // fixed-refresh display instead of being paced down to the refresh rate.
        bool allowTearing = false;

        // [DLSSG] SlSetFeatureLoaded. Calls slSetFeatureLoaded(kFeatureDLSS_G, true)
        // immediately before a swapchain creation is forwarded, which is where OptiScaler's
        // DLSS-G backend calls it (DLSSG_Dx12.cpp:210). Off by default: it is an extra
        // Streamline call in the creation path of every swapchain, and sl_core_api.h warns
        // that no other DXGI/D3D call may run in parallel with it.
        bool setDlssgFeatureLoaded = false;
    };

    // "[BoR][SC]". Must be called before OnFactoryCreated to have any effect.
    void Configure(const LogSink& log, const Settings& settings);

    // True once Configure() has run. gfxinit checks this so an unconfigured build never
    // touches a factory.
    bool Armed();

    // Called from CreateFactoryCommon with the factory Streamline just returned, on the
    // game's own thread, before that pointer reaches the game. Never throws; a failure
    // to hook leaves the object exactly as it was.
    void OnFactoryCreated(void* factory) noexcept;

    // What the overlay shows. The answer to the question the port stopped on is
    // `actualBuffers`: what the swapchain reports after the correction, next to
    // `requestedByGame`, which is what the game asked for before we touched it.
    struct Status
    {
        bool     armed = false;
        bool     factoryHooked = false;
        bool     swapChainHooked = false;
        bool     isVersion3 = false;        // whether GetCurrentBackBufferIndex may be called
        bool     callBackBufferIndex = false;
        // Whether Streamline has a device at all. Without it none of its plugins initialise
        // and every later call is submitted into a runtime that cannot act on it - silently,
        // because our own calls still return eOk.
        bool     deviceHandedToSl = false;
        unsigned minBackBuffers = 0;        // the configured minimum, 0 = correction off
        unsigned requestedByGame = 0;       // BufferCount in the game's own description
        unsigned actualBuffers = 0;         // what the created swapchain reports
        uint64_t presentCount = 0;
        int      forceVsync = -1;           // the current override mode (see Settings)
        unsigned gameSyncInterval = 0;      // what the game passed on the last present
        unsigned gamePresentFlags = 0;      // dito (0x200 = DXGI_PRESENT_ALLOW_TEARING)
        bool     tearingFlagAdded = false;  // ALLOW_TEARING went onto the creation flags
    };
    Status GetStatus();

    // The overlay's vsync override. Only writes an atomic; the next Present applies it.
    // Values as in Settings::forceVsync; anything else is clamped to -1.
    void SetForceVsync(int mode) noexcept;

    // The INI round trip for that one runtime knob. WriteBackToConfig pushes the live mode
    // into [DLSSG] ForceVsync before the file is written, ApplyConfigSnapshot pulls it back
    // after an F5 reload. Both do nothing while the module is unarmed - the atomic then
    // still carries its construction default and would overwrite the user's INI value.
    // Game thread only: they touch the Config items, which are not atomic.
    void WriteBackToConfig();
    void ApplyConfigSnapshot();
}
