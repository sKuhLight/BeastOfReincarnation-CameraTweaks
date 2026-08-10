#include "stdafx.h"
#include "globals.h"
#include "logger.h"
#include "gfxinit.h"
#include "dxgiproxy.h"

#include <cwctype>

// No Direct3D header is included on purpose (same rule as gfxinit.h): every exported entry
// point can be described with HRESULT/REFIID/void**, which windows.h already provides, so this
// translation unit can never collide with the Dumper-7 SDK headers.

namespace DxgiProxy
{
    //
    // ---------------------------------------------------------------------- tail-jump thunks
    //
    // Sixteen of the twenty dxgi.dll exports have no public signature. A C++ wrapper that
    // "calls" them the way OptiScaler's exports/dxgi.h does happens to work on x64 as long as
    // every argument fits into a register, and silently corrupts the frame as soon as one does
    // not. Twelve bytes of machine code cost nothing and are correct unconditionally:
    //
    //     48 B8 <target>   mov rax, imm64
    //     FF E0            jmp rax
    //
    // A tail jump leaves register arguments, stack arguments, the shadow space and the return
    // value exactly as the caller laid them out, so the signature never matters.
    //
    // The bytes live in their own executable section rather than in .data. That is what keeps
    // the write window honest: the pages are flipped to writable for the few microseconds the
    // targets are written and they contain nothing but these thunks, whereas making a page of
    // ordinary .data executable would drag whatever else shares it along. Until they are
    // patched, every thunk is "mov eax, E_FAIL / ret", so a call arriving before
    // System32\dxgi.dll is loaded fails instead of jumping into nothing.
    //
    struct Thunk
    {
        unsigned char code[16];
    };

    static void PatchThunk(Thunk& thunk, void* target)
    {
        unsigned char* code = thunk.code;
        code[0] = 0x48;                         // mov rax, imm64
        code[1] = 0xB8;
        memcpy(code + 2, &target, sizeof(target));
        code[10] = 0xFF;                        // jmp rax
        code[11] = 0xE0;
    }

    using PFN_CreateDXGIFactory  = HRESULT (WINAPI*)(REFIID, void**);
    using PFN_CreateDXGIFactory2 = HRESULT (WINAPI*)(UINT, REFIID, void**);
    using PFN_GetDebugInterface1 = HRESULT (WINAPI*)(UINT, REFIID, void**);
    using PFN_DeclareRemoval     = HRESULT (WINAPI*)();

    static std::atomic<void*> sysCreateDXGIFactory { nullptr };
    static std::atomic<void*> sysCreateDXGIFactory1{ nullptr };
    static std::atomic<void*> sysCreateDXGIFactory2{ nullptr };
    static std::atomic<void*> sysGetDebugInterface1{ nullptr };
    static std::atomic<void*> sysDeclareRemoval    { nullptr };

    static std::atomic<bool>    active{ false };
    static std::atomic<HMODULE> systemDxgi{ nullptr };
    static std::atomic<HMODULE> reshadeModule{ nullptr };
    static std::atomic<bool>    attachRan{ false };

    // [DLSSG] Enable, read straight out of the INI at attach time. Config::DlssgEnable would
    // answer with its default until the Main thread has parsed the file, and this decides
    // whether a pass-through is a harmless note or the one warning that says frame generation
    // is dead for this session.
    static std::atomic<bool> dlssgEnabledInIni{ false };

    // Set at the very end of OnProcessAttach. Until then our own DllMain still holds the loader
    // lock and no export may block on anything.
    static std::atomic<bool> attachFinished{ false };
    static std::atomic<bool> armWaitLogged{ false };

    // The three factory entry points are the only ones where a call arriving before the
    // redirection is armed changes anything, so they get one log line each the first time it
    // happens. Frame generation is lost for the session if that fires.
    static std::atomic<bool> passThroughLogged[3]{};

    //
    // -------------------------------------------------------------------- deferred notes
    //
    // OnProcessAttach runs from DllMain, before Logger::Init has opened the file. What it finds
    // out is therefore buffered here and written by ReportStartup() from the Main thread.
    //
    static std::mutex               noteMutex;
    static std::vector<std::string> notes;

    static void Note(std::string message)
    {
        try {
            std::lock_guard<std::mutex> lock(noteMutex);
            notes.push_back(std::move(message));
        }
        catch (...) {
        }
    }

    static HMODULE EnsureSystemDxgi();
    static HRESULT ForwardFactory(int version, UINT flags, REFIID riid, void** ppFactory, const void* returnAddress);
}

// The section has to be declared at file scope. Only read and execute: MSVC refuses to combine
// "write" with "execute" here (C4330) and would leave the attribute off anyway, so the write
// window is opened explicitly with VirtualProtect instead - see OpenThunkSection below.
#pragma section("bor_thnk", read, execute)

// mov eax, 0x80004005 (E_FAIL) / ret, plus a per-thunk filler byte at the end so that nothing
// can fold two of these onto one address (the link line runs with /OPT:ICF).
#define BOR_DXGI_THUNK(name, filler)                                                   \
    extern "C" __declspec(allocate("bor_thnk")) DxgiProxy::Thunk BoRThunk_##name =      \
        { { 0xB8, 0x05, 0x40, 0x00, 0x80, 0xC3, 0, 0, 0, 0, 0, 0, 0, 0, 0, filler } };  \
    __pragma(comment(linker, "/EXPORT:" #name "=BoRThunk_" #name))

// The union of what this Windows build's dxgi.dll exports (20 names, read off the export
// directory of C:\Windows\System32\dxgi.dll) and OptiScaler's list (OptiScaler/Source.def
// lines 20-25 plus OptiScaler/exports/dxgi.h), which additionally carries
// DXGID3D10ETWRundown from older builds. A name the running system does not have simply keeps
// its E_FAIL stub.
//
// The five documented entry points are deliberately NOT in this list - they have real, typed
// wrappers at the bottom of this file.
BOR_DXGI_THUNK(ApplyCompatResolutionQuirking,   0x01)
BOR_DXGI_THUNK(CompatString,                    0x02)
BOR_DXGI_THUNK(CompatValue,                     0x03)
BOR_DXGI_THUNK(DXGID3D10CreateDevice,           0x04)
BOR_DXGI_THUNK(DXGID3D10CreateLayeredDevice,    0x05)
BOR_DXGI_THUNK(DXGID3D10GetLayeredDeviceSize,   0x06)
BOR_DXGI_THUNK(DXGID3D10RegisterLayers,         0x07)
BOR_DXGI_THUNK(DXGID3D10ETWRundown,             0x08)
BOR_DXGI_THUNK(DXGIDisableVBlankVirtualization, 0x09)
BOR_DXGI_THUNK(DXGIDumpJournal,                 0x0A)
BOR_DXGI_THUNK(DXGIReportAdapterConfiguration,  0x0B)
BOR_DXGI_THUNK(PIXBeginCapture,                 0x0C)
BOR_DXGI_THUNK(PIXEndCapture,                   0x0D)
BOR_DXGI_THUNK(PIXGetCaptureState,              0x0E)
BOR_DXGI_THUNK(SetAppCompatStringPointer,       0x0F)
BOR_DXGI_THUNK(UpdateHMDEmulationStatus,        0x10)

namespace DxgiProxy
{
    namespace
    {
        struct ThunkEntry
        {
            const char* name;
            Thunk*      thunk;
        };

        const ThunkEntry thunkTable[] = {
            { "ApplyCompatResolutionQuirking",   &BoRThunk_ApplyCompatResolutionQuirking   },
            { "CompatString",                    &BoRThunk_CompatString                    },
            { "CompatValue",                     &BoRThunk_CompatValue                     },
            { "DXGID3D10CreateDevice",           &BoRThunk_DXGID3D10CreateDevice           },
            { "DXGID3D10CreateLayeredDevice",    &BoRThunk_DXGID3D10CreateLayeredDevice    },
            { "DXGID3D10GetLayeredDeviceSize",   &BoRThunk_DXGID3D10GetLayeredDeviceSize   },
            { "DXGID3D10RegisterLayers",         &BoRThunk_DXGID3D10RegisterLayers         },
            { "DXGID3D10ETWRundown",             &BoRThunk_DXGID3D10ETWRundown             },
            { "DXGIDisableVBlankVirtualization", &BoRThunk_DXGIDisableVBlankVirtualization },
            { "DXGIDumpJournal",                 &BoRThunk_DXGIDumpJournal                 },
            { "DXGIReportAdapterConfiguration",  &BoRThunk_DXGIReportAdapterConfiguration  },
            { "PIXBeginCapture",                 &BoRThunk_PIXBeginCapture                 },
            { "PIXEndCapture",                   &BoRThunk_PIXEndCapture                   },
            { "PIXGetCaptureState",              &BoRThunk_PIXGetCaptureState              },
            { "SetAppCompatStringPointer",       &BoRThunk_SetAppCompatStringPointer       },
            { "UpdateHMDEmulationStatus",        &BoRThunk_UpdateHMDEmulationStatus        },
        };

        // The address range the thunks occupy, derived from the table rather than assumed: the
        // linker is free to order them however it likes inside the section.
        void ThunkRange(unsigned char*& begin, size_t& size)
        {
            auto* low  = reinterpret_cast<unsigned char*>(thunkTable[0].thunk);
            auto* high = low + sizeof(Thunk);

            for (const ThunkEntry& entry : thunkTable) {
                auto* address = reinterpret_cast<unsigned char*>(entry.thunk);
                if (address < low) low = address;
                if (address + sizeof(Thunk) > high) high = address + sizeof(Thunk);
            }

            begin = low;
            size = static_cast<size_t>(high - low);
        }

        // Makes the thunk section writable for the duration of the patching and puts it back
        // afterwards. Returns false when the pages cannot be opened - the thunks then keep
        // their E_FAIL stubs, which is a degraded but stable state.
        bool OpenThunkSection(DWORD& previous)
        {
            unsigned char* begin = nullptr;
            size_t size = 0;
            ThunkRange(begin, size);

            return VirtualProtect(begin, size, PAGE_EXECUTE_READWRITE, &previous) != FALSE;
        }

        void CloseThunkSection(DWORD previous)
        {
            unsigned char* begin = nullptr;
            size_t size = 0;
            ThunkRange(begin, size);

            DWORD ignored = 0;
            VirtualProtect(begin, size, previous, &ignored);
        }

        //
        // ---------------------------------------------------------- the ReShade chainload
        //

        // Single keys, read with one Win32 call each instead of through Config: Config::Init
        // runs on the Main thread, which is started after the loader has already resolved the
        // game's dxgi imports, and the chainload has to be finished before that. Pulling the INI
        // parser in here would also mean running it from DllMain.
        bool ReadIniBool(const wchar_t* section, const wchar_t* key, bool fallback)
        {
            wchar_t value[16]{};
            try {
                const std::wstring iniPath = (FixPath / (FixName + ".ini")).wstring();
                GetPrivateProfileStringW(section, key, fallback ? L"true" : L"false", value,
                                         static_cast<DWORD>(std::size(value)), iniPath.c_str());
            }
            catch (...) {
                return fallback;
            }

            for (wchar_t& c : value)
                c = static_cast<wchar_t>(::towlower(c));

            if (wcscmp(value, L"true") == 0 || wcscmp(value, L"1") == 0)  return true;
            if (wcscmp(value, L"false") == 0 || wcscmp(value, L"0") == 0) return false;
            return fallback;
        }

        void ChainloadReShade()
        {
            if (!ReadIniBool(L"Compat", L"LoadReShade", true)) {
                Note("[Compat] LoadReShade = false - ReShade is not loaded by us. Note that a ReShade dxgi.dll in the "
                     "game folder has been REPLACED by this file, so this really means no ReShade at all.");
                return;
            }

            std::wstring path;
            try {
                path = (FixPath / L"ReShade64.dll").wstring();
            }
            catch (...) {
                return;
            }

            if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
                Note("no ReShade64.dll next to this DLL - continuing without ReShade. Rename ReShade's own dxgi.dll to "
                     "ReShade64.dll to put it back into the chain.");
                return;
            }

            // ReShade refuses to initialise when its own file name is not one it recognises,
            // which is exactly the case here: it is called ReShade64.dll and the module called
            // dxgi.dll is us. This environment variable suppresses that check and it is the one
            // trick OptiScaler's chainload depends on (OptiScaler/dllmain.cpp:1136 and
            // OptiScaler/hooks/Dxgi_Hooks.cpp:75). The string is present in the deployed
            // ReShade 6.8.0 binary, so it is still read by this version.
            SetEnvironmentVariableW(L"RESHADE_DISABLE_LOADING_CHECK", L"1");

            // Deliberately NOT set: RESHADE_DISABLE_GRAPHICS_HOOK. OptiScaler only sets that one
            // when SpecialK is in the process, i.e. when somebody else is meant to own the
            // graphics hooks. Here ReShade's graphics hooks are the entire point - they are how
            // it attaches to System32\dxgi.dll underneath us.
            const HMODULE module = LoadLibraryExW(path.c_str(), nullptr, 0);
            reshadeModule.store(module, std::memory_order_release);

            Note(module
                ? std::format("ReShade64.dll loaded at 0x{:016x} (RESHADE_DISABLE_LOADING_CHECK=1).",
                              reinterpret_cast<uintptr_t>(module))
                : std::format("ReShade64.dll is present but LoadLibraryExW failed, GetLastError {} - continuing "
                              "without ReShade.", GetLastError()));
        }

        void DescribeChain()
        {
            if (reshadeModule.load(std::memory_order_acquire)) {
                Note("chain: game -> BeastOfReincarnationFix (dxgi.dll, Streamline / DLSS-G) -> ReShade64.dll -> "
                     "System32\\dxgi.dll.");
                Note("  Concretely: ReShade is not the module named dxgi.dll any more, so it hooks the exports of "
                     "System32\\dxgi.dll - underneath us. Our forwarded factory call passes through ReShade, ReShade "
                     "hooks the factory it hands back, and the frame-generation swapchain Streamline builds on top of "
                     "that factory therefore wraps ReShade's swapchain proxy. Presented order: game -> frame "
                     "generation -> ReShade -> DXGI.");
                Note("  Honest caveat: that is the same NESTING the standalone ReShade dxgi.dll produces (there we "
                     "reach it through its own exports instead of through its hooks on the system DLL). What this mode "
                     "really changes is who decides the order, when ReShade is loaded, which hook mechanism it uses, "
                     "and that [Compat] LoadReShade = false takes it out of the chain without moving a file.");
            }
            else {
                Note("chain: game -> BeastOfReincarnationFix (dxgi.dll, Streamline / DLSS-G) -> System32\\dxgi.dll. "
                     "No ReShade in the chain - the line above says why.");
            }
        }
    }

    // Loads System32\dxgi.dll by absolute path and hands the handle to GfxInit. Idempotent and
    // thread safe: the exports can be entered from any thread, and the attach path is not
    // guaranteed to have run first.
    static HMODULE EnsureSystemDxgi()
    {
        if (HMODULE loaded = systemDxgi.load(std::memory_order_acquire))
            return loaded;

        static std::mutex loadMutex;
        std::lock_guard<std::mutex> lock(loadMutex);

        if (HMODULE loaded = systemDxgi.load(std::memory_order_relaxed))
            return loaded;

        wchar_t system[MAX_PATH]{};
        const UINT length = GetSystemDirectoryW(system, static_cast<UINT>(std::size(system)));
        if (length == 0 || length >= std::size(system)) {
            Note("GetSystemDirectoryW failed - the real dxgi.dll cannot be located.");
            return nullptr;
        }

        std::wstring path(system, length);
        path += L"\\dxgi.dll";

        const HMODULE module = LoadLibraryExW(path.c_str(), nullptr, 0);
        if (!module) {
            Note(std::format("LoadLibraryExW of the system dxgi.dll FAILED, GetLastError {}. Every forwarded entry "
                             "point will report failure.", GetLastError()));
            return nullptr;
        }

        // The one answer that would be fatal: the loader matched by base name and handed our own
        // module back. Forwarding there would jump straight into our own export.
        if (module == ThisModule) {
            Note("the loader answered the System32 path with OUR OWN module - refusing it, because forwarding there "
                 "would recurse into our own exports.");
            return nullptr;
        }

        systemDxgi.store(module, std::memory_order_release);

        // Before anything can forward: without this, FromSystem() in gfxinit.cpp resolves "the
        // real dxgi.dll" through GetModuleHandleW(L"dxgi.dll"), which in this mode is US.
        GfxInit::SetSystemDxgiModule(module);

        sysCreateDXGIFactory .store(reinterpret_cast<void*>(GetProcAddress(module, "CreateDXGIFactory")),  std::memory_order_relaxed);
        sysCreateDXGIFactory1.store(reinterpret_cast<void*>(GetProcAddress(module, "CreateDXGIFactory1")), std::memory_order_relaxed);
        sysCreateDXGIFactory2.store(reinterpret_cast<void*>(GetProcAddress(module, "CreateDXGIFactory2")), std::memory_order_relaxed);
        sysGetDebugInterface1.store(reinterpret_cast<void*>(GetProcAddress(module, "DXGIGetDebugInterface1")), std::memory_order_relaxed);
        sysDeclareRemoval    .store(reinterpret_cast<void*>(GetProcAddress(module, "DXGIDeclareAdapterRemovalSupport")), std::memory_order_relaxed);

        size_t patched = 0;
        size_t missing = 0;

        DWORD previousProtection = 0;
        if (!OpenThunkSection(previousProtection)) {
            Note(std::format("the tail-jump thunks could not be made writable, GetLastError {} - the sixteen "
                             "undocumented dxgi exports keep their E_FAIL stubs. The five documented ones are "
                             "unaffected.", GetLastError()));
        }
        else {
            for (const ThunkEntry& entry : thunkTable) {
                if (void* target = reinterpret_cast<void*>(GetProcAddress(module, entry.name))) {
                    PatchThunk(*entry.thunk, target);
                    ++patched;
                }
                else {
                    ++missing;
                }
            }

            CloseThunkSection(previousProtection);

            // Telling the instruction cache that we wrote code is a formality on x86-64, but it
            // is what the ABI asks for and it costs one call at startup.
            FlushInstructionCache(GetCurrentProcess(), nullptr, 0);
        }

        Note(std::format("System32\\dxgi.dll loaded at 0x{:016x}. {} of {} undocumented exports forwarded by tail "
                         "jump, {} not present on this Windows build (their stubs return E_FAIL).",
            reinterpret_cast<uintptr_t>(module), patched, std::size(thunkTable), missing));

        return module;
    }

    //
    // The startup barrier.
    //
    // In proxy mode the exports are live from the moment the loader resolves the game's dxgi
    // imports, while the redirection is armed a little later from the Main thread's diagnostics
    // worker. The measured margin is comfortable (arming lands in the same millisecond the mod
    // starts, the game's first DXGI activity about 1.4 s later), but "comfortable" is not
    // "guaranteed" - and getting it wrong costs the whole session's frame generation. So a
    // factory call that arrives too early waits for the arming instead of silently going through
    // unredirected.
    //
    // Three conditions keep this from ever being able to hang:
    //   - only while [DLSSG] Enable is true. With frame generation off there is nothing to wait
    //     for and the pass-through is the correct answer.
    //   - never for a call that comes out of Streamline (see GfxInit::FactoryCallIsFromStreamline):
    //     that could be the very thread which still has to do the arming.
    //   - never before the attach path has finished, i.e. never while the loader lock is held by
    //     our own DllMain. ReShade's initialisation runs in there.
    // Plus a hard cap: on timeout the call proceeds unredirected and says so.
    //
    constexpr int ArmWaitMs     = 3000;
    constexpr int ArmPollStepMs = 5;

    static void WaitForArmingIfWorthIt(const void* returnAddress)
    {
        if (!dlssgEnabledInIni.load(std::memory_order_relaxed)) return;
        if (!attachFinished.load(std::memory_order_acquire))    return;
        if (GfxInit::RedirectionState() != 0)                   return;   // armed or already off
        if (GfxInit::FactoryCallIsFromStreamline(returnAddress)) return;

        for (int waited = 0; waited < ArmWaitMs; waited += ArmPollStepMs) {
            Sleep(ArmPollStepMs);
            if (GfxInit::RedirectionState() == 0) continue;

            if (!armWaitLogged.exchange(true)) {
                LOG_INFO("Dxgi Proxy: a factory call arrived {} ms before the graphics redirection was armed and "
                         "waited for it. Frame generation is intact; this is the startup barrier doing its job.",
                         waited + ArmPollStepMs);
            }
            return;
        }

        if (!armWaitLogged.exchange(true)) {
            LOG_WARN("Dxgi Proxy: !! waited {} ms for the graphics redirection to be armed and it never happened. "
                     "This factory call goes through unredirected - frame generation will not attach. Look for the "
                     "\"P3a mode 2 (redirection)\" lines in the diag log; the arming itself must have failed.",
                     ArmWaitMs);
        }
    }

    // Shared body of the three exported factory entry points. `version` is 0, 1 or 2 and
    // `returnAddress` is the _ReturnAddress() captured in the export itself.
    static HRESULT ForwardFactory(int version, UINT flags, REFIID riid, void** ppFactory, const void* returnAddress)
    {
        EnsureSystemDxgi();

        WaitForArmingIfWorthIt(returnAddress);

        // First choice: the existing redirection. It is the very same wrapper the IAT and
        // GetProcAddress routes use, so proxy mode does not introduce a second, differently
        // behaving code path - Streamline, the factory upgrade, the swapchain hook and the whole
        // DLSS-G bring-up happen exactly as in ASI mode. It also owns the decision about calls
        // that come out of Streamline itself, which is why the return address is handed down.
        long result = 0;
        if (GfxInit::ProxyCreateFactory(version, flags, &riid, ppFactory, &result, returnAddress))
            return static_cast<HRESULT>(result);

        // Pass-through. With frame generation off this is simply the correct answer; with
        // [DLSSG] Enable = true it is the ONE line that says frame generation is dead for this
        // session, so it goes out as a warning and names the reason.
        const char* suffix = (version == 0) ? "" : ((version == 1) ? "1" : "2");
        if (version >= 0 && version < 3 && !passThroughLogged[version].exchange(true)) {
            if (dlssgEnabledInIni.load(std::memory_order_relaxed)) {
                LOG_WARN("Dxgi Proxy: !! FRAME GENERATION LOST - CreateDXGIFactory{} was forwarded straight to "
                         "System32\\dxgi.dll because the graphics redirection is {}. [DLSSG] Enable is true, so this "
                         "factory is NOT a Streamline proxy and DLSS-G cannot attach to any swapchain made from it. "
                         "The [BoR][GfxInit] lines in the diag log say why the redirection is in that state.",
                         suffix, GfxInit::RedirectionStateText());
            }
            else {
                LOG_INFO("Dxgi Proxy: CreateDXGIFactory{} forwarded straight to System32\\dxgi.dll - the graphics "
                         "redirection is {}. Expected while frame generation is off.",
                         suffix, GfxInit::RedirectionStateText());
            }
        }

        if (version == 2) {
            const auto target = reinterpret_cast<PFN_CreateDXGIFactory2>(
                sysCreateDXGIFactory2.load(std::memory_order_relaxed));
            return target ? target(flags, riid, ppFactory) : E_FAIL;
        }

        const auto target = reinterpret_cast<PFN_CreateDXGIFactory>(
            (version == 0 ? sysCreateDXGIFactory : sysCreateDXGIFactory1).load(std::memory_order_relaxed));
        return target ? target(riid, ppFactory) : E_FAIL;
    }

    bool Active()
    {
        return active.load(std::memory_order_acquire);
    }

    void* SystemModule()
    {
        return systemDxgi.load(std::memory_order_acquire);
    }

    void OnProcessAttach()
    {
        if (attachRan.exchange(true))
            return;

        try {
            // The mode is decided by this module's own file name and by nothing else, so the
            // very same binary is an ASI plugin or a dxgi.dll depending only on how it was
            // deployed.
            std::wstring fileName = Logger::GetModulePath(ThisModule).filename().wstring();
            for (wchar_t& c : fileName)
                c = static_cast<wchar_t>(::towlower(c));

            if (fileName != L"dxgi.dll") {
                // ASI mode. The exports are still in the image and harmless - nothing imports
                // from an .asi, nothing here has been armed, and DllMain behaves as before.
                return;
            }

            active.store(true, std::memory_order_release);
            dlssgEnabledInIni.store(ReadIniBool(L"DLSSG", L"Enable", false), std::memory_order_relaxed);

            Note(std::format("mode ACTIVE: this module is deployed as dxgi.dll, so every DXGI call in the process "
                             "arrives through our exports - the game's, ReShade's and Streamline's. [DLSSG] Enable "
                             "reads {} in the INI.", dlssgEnabledInIni.load(std::memory_order_relaxed)));

            // Order matters. The system DLL goes in first so our own forwarding pointers exist
            // whatever ReShade does; ReShade goes in second, and its hooks land on that same
            // system DLL - which is where we forward to, so we pick them up either way.
            EnsureSystemDxgi();
            ChainloadReShade();
            DescribeChain();
        }
        catch (...) {
            // A throwing attach path must never take the game's module load down with it.
            Note("the attach path raised an exception - the mode is degraded to whatever was set up until then.");
        }

        // Last, and outside the try: from here on the exports are allowed to block on the
        // startup barrier, because our DllMain is about to return and release the loader lock.
        attachFinished.store(true, std::memory_order_release);
    }

    void ReportStartup()
    {
        std::vector<std::string> pending;
        {
            std::lock_guard<std::mutex> lock(noteMutex);
            pending.swap(notes);
        }

        if (pending.empty()) {
            LOG_INFO("Dxgi Proxy: not active - running as an ASI plugin, nothing about the graphics chain was "
                     "changed. Deploy this binary as dxgi.dll in the game folder to switch the mode on.");
            return;
        }

        LOG_INFO("----------");
        for (const std::string& line : pending)
            LOG_INFO("Dxgi Proxy: {}", line);
        LOG_INFO("----------");
    }
}

//
// -------------------------------------------------------------------- the documented exports
//
// Named with a BoR prefix and exported under the real name through /EXPORT:alias=internal: the
// link line pulls in dxgi.lib, so a function literally called CreateDXGIFactory would collide
// with the import thunk of the same name.
//
// _ReturnAddress() is taken in the exported function itself, which is the only frame where it
// names the real caller. Everything downstream needs it to tell the game's factory calls apart
// from Streamline's own (sl.common.dll imports dxgi.dll!CreateDXGIFactory and in this mode that
// import is us).
#pragma intrinsic(_ReturnAddress)

extern "C" HRESULT WINAPI BoRCreateDXGIFactory(REFIID riid, void** ppFactory)
{
    const void* caller = _ReturnAddress();
    return DxgiProxy::ForwardFactory(0, 0, riid, ppFactory, caller);
}

extern "C" HRESULT WINAPI BoRCreateDXGIFactory1(REFIID riid, void** ppFactory)
{
    const void* caller = _ReturnAddress();
    return DxgiProxy::ForwardFactory(1, 0, riid, ppFactory, caller);
}

extern "C" HRESULT WINAPI BoRCreateDXGIFactory2(UINT Flags, REFIID riid, void** ppFactory)
{
    const void* caller = _ReturnAddress();
    return DxgiProxy::ForwardFactory(2, Flags, riid, ppFactory, caller);
}

extern "C" HRESULT WINAPI BoRDXGIGetDebugInterface1(UINT Flags, REFIID riid, void** pDebug)
{
    DxgiProxy::EnsureSystemDxgi();

    const auto target = reinterpret_cast<DxgiProxy::PFN_GetDebugInterface1>(
        DxgiProxy::sysGetDebugInterface1.load(std::memory_order_relaxed));
    return target ? target(Flags, riid, pDebug) : E_FAIL;
}

extern "C" HRESULT WINAPI BoRDXGIDeclareAdapterRemovalSupport()
{
    DxgiProxy::EnsureSystemDxgi();

    const auto target = reinterpret_cast<DxgiProxy::PFN_DeclareRemoval>(
        DxgiProxy::sysDeclareRemoval.load(std::memory_order_relaxed));
    return target ? target() : E_FAIL;
}

#pragma comment(linker, "/EXPORT:CreateDXGIFactory=BoRCreateDXGIFactory")
#pragma comment(linker, "/EXPORT:CreateDXGIFactory1=BoRCreateDXGIFactory1")
#pragma comment(linker, "/EXPORT:CreateDXGIFactory2=BoRCreateDXGIFactory2")
#pragma comment(linker, "/EXPORT:DXGIGetDebugInterface1=BoRDXGIGetDebugInterface1")
#pragma comment(linker, "/EXPORT:DXGIDeclareAdapterRemovalSupport=BoRDXGIDeclareAdapterRemovalSupport")
