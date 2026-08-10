#include "stdafx.h"
#include "globals.h"
#include "memory.h"
#include "gfxinit.h"
#include "streamline.h"
#include "dlssg.h"
#include "dlssupgrade.h"
#include "swapchain.h"

// The Direct3D headers are confined to this translation unit (see gfxinit.h). Nothing here
// links against d3d12.lib or dxgi.lib - every function is resolved at runtime, so the ASI
// gains no new static import and cannot fail to load because a DLL is missing.
#include <dxgi1_6.h>
#include <d3d12.h>

#include <chrono>
#include <map>
#include <thread>
#include <unordered_map>

namespace GfxInit
{
    namespace
    {
        //
        // ---------------------------------------------------------------- configuration
        //

        // How long the observation runs before the summary with the call counts is written.
        constexpr int SummarySeconds = 60;

        // Distinct (module, function) pairs that are logged individually. Everything beyond
        // that is only counted, so a runaway caller cannot flood the log.
        constexpr size_t MaxDistinctEntries = 256;

        // Module handle classification cache. A process rarely passes more than a handful of
        // distinct handles to GetProcAddress; this is sized far above that.
        constexpr size_t ModuleCacheCap = 128;

        enum ModuleKind : uint8_t
        {
            KindOther = 0,   // not interesting, hot path returns immediately
            KindDxgi,        // file name is exactly dxgi.dll
            KindD3D12,       // file name is exactly d3d12.dll
            KindNgx,         // _nvngx.dll / nvngx.dll / nvngx_dlss.dll - the NGX entry points
            KindRelated,     // contains dxgi/d3d12/nvngx/sl. but is not one of the above
        };

        // ID3D12DeviceFactory: IUnknown 0-2, then InitializeFromGlobalState,
        // ApplyToGlobalState, SetFlags, GetFlags, GetConfigurationInterface,
        // EnableExperimentalFeatures, CreateDevice - read off d3d12.h, not guessed.
        constexpr size_t DeviceFactoryCreateDeviceIndex = 9;

        // ID3D12SDKConfiguration1: IUnknown 0-2, SetSDKVersion (from the base interface),
        // CreateDeviceFactory, FreeUnusedSDKs. The game reaches the device factory through
        // here, not by asking D3D12GetInterface for it directly.
        constexpr size_t SdkConfigCreateDeviceFactoryIndex = 4;

        // The entry points mode 2 takes over. The first four have real wrappers, the last
        // two are handed to the interposer directly if it exports them.
        constexpr const char* RedirectedNames[] = {
            "CreateDXGIFactory",
            "CreateDXGIFactory1",
            "CreateDXGIFactory2",
            "D3D12CreateDevice",
            "D3D12GetDebugInterface",
            "D3D12EnableExperimentalFeatures",
            // The Agility SDK route. This build never calls D3D12CreateDevice - the loader
            // detour only ever records D3D12GetInterface - so without this one Streamline
            // learns about the device far too late (docs, Addendum 16).
            "D3D12GetInterface",
        };

        //
        // ---------------------------------------------------------------------- plumbing
        //

        LogSink logSink;

        void Log(std::string_view message)
        {
            if (logSink) logSink(message);
        }

        std::atomic<bool> observeInstalled{ false };
        std::atomic<bool> redirectArmed{ false };
        // [DLSSG] FactoryMode = upgrade. See UpgradeFactoryInPlace for why the two routes are
        // not equivalent even though both end with the game holding an SL proxy factory.
        std::atomic<bool> factoryUpgradeMode{ false };
        // The emergency brake. Set on ANY unexpected condition; once set the module degrades
        // into a pure pass-through for the rest of the process lifetime.
        std::atomic<bool> redirectDisabled{ false };
        std::atomic<bool> firstInterceptLogged{ false };

        void DisableRedirect(std::string_view reason)
        {
            if (redirectDisabled.exchange(true)) return;   // log the first reason only
            Log(std::format("!! REDIRECTION DISABLED PERMANENTLY: {}. Everything is passed through unchanged from now on.", reason));
        }

        std::string ToLower(std::string value)
        {
            std::transform(value.begin(), value.end(), value.begin(),
                [](unsigned char c) { return static_cast<char>(::tolower(c)); });
            return value;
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

        // Which loaded module owns an address? Used on every IAT slot we touch: if the slot
        // does not point into KERNEL32/KERNELBASE but into some third module, that module got
        // there first and our detour has to forward to ITS entry point, not to a fresh
        // GetProcAddress result.
        std::string DescribeAddressOwner(const void* address)
        {
            if (!address) return "<null>";

            HMODULE owner = nullptr;
            if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                    reinterpret_cast<LPCWSTR>(address), &owner) || !owner) {
                return std::format("<NO LOADED MODULE owns this address, GetLastError {}>", GetLastError());
            }

            wchar_t path[MAX_PATH * 2]{};
            const DWORD length = GetModuleFileNameW(owner, path, static_cast<DWORD>(std::size(path)));
            if (length == 0 || length >= std::size(path))
                return std::format("<module 0x{:016x}, file name unavailable>", reinterpret_cast<uintptr_t>(owner));

            const std::string full = WideToUtf8(path);
            const size_t slash = full.find_last_of('\\');
            const std::string file = (slash == std::string::npos) ? full : full.substr(slash + 1);

            return std::format("{}+0x{:x} [{}]", file,
                reinterpret_cast<uintptr_t>(address) - reinterpret_cast<uintptr_t>(owner), full);
        }

        // Does an address live inside this very module? In dxgi.dll proxy mode the executable's
        // dxgi IAT slots point at OUR exports before we patch them, so the saved "original IAT
        // target" - normally the most trustworthy fallback there is - would be a jump straight
        // back into the export the call came from.
        bool AddressIsOurs(const void* address)
        {
            if (!address) return false;

            HMODULE owner = nullptr;
            if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                    reinterpret_cast<LPCWSTR>(address), &owner))
                return false;

            return owner == ThisModule;
        }

        // The bare file name of the module an address belongs to, lower case, or "" when no
        // loaded module owns it. Used to answer "did this object really come out of
        // sl.interposer.dll?" rather than just describing the address.
        std::string AddressOwnerFile(const void* address)
        {
            if (!address) return {};

            HMODULE owner = nullptr;
            if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                    reinterpret_cast<LPCWSTR>(address), &owner) || !owner)
                return {};

            wchar_t path[MAX_PATH * 2]{};
            const DWORD length = GetModuleFileNameW(owner, path, static_cast<DWORD>(std::size(path)));
            if (length == 0 || length >= std::size(path)) return {};

            const std::string full = WideToUtf8(path);
            const size_t slash = full.find_last_of('\\');
            return ToLower((slash == std::string::npos) ? full : full.substr(slash + 1));
        }

        //
        // ------------------------------------------------------- ordinal -> export name
        //
        // The game resolves D3D12CreateDevice by ORDINAL (#101 on this Windows build), so
        // without this the name-based logic below would never see it. The ordinal is NOT
        // hard-coded anywhere: it is looked up in the export directory of the very module
        // the caller passed, which is the only source that stays correct across Windows
        // versions and across a redirected d3d12.dll.

        // Plain C inside a __try on purpose: the frame must not contain anything that needs
        // unwinding. Returns false when the ordinal has no name, is out of range, or the
        // image cannot be read.
        bool CopyExportNameForOrdinal(HMODULE module, uint16_t ordinal, char* out, size_t capacity) noexcept
        {
            __try {
                const auto* base = reinterpret_cast<const uint8_t*>(module);
                const auto* dos  = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
                if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;

                const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
                if (nt->Signature != IMAGE_NT_SIGNATURE) return false;

                const IMAGE_DATA_DIRECTORY* dir = &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
                if (dir->VirtualAddress == 0 || dir->Size == 0) return false;

                const auto* exports = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(base + dir->VirtualAddress);
                if (ordinal < exports->Base) return false;

                // AddressOfNameOrdinals holds indices into AddressOfFunctions, and that index
                // is (ordinal - Base). So the name table is searched for that index.
                const uint32_t index = static_cast<uint32_t>(ordinal) - exports->Base;
                if (index >= exports->NumberOfFunctions) return false;

                const auto* nameRvas     = reinterpret_cast<const uint32_t*>(base + exports->AddressOfNames);
                const auto* nameOrdinals = reinterpret_cast<const uint16_t*>(base + exports->AddressOfNameOrdinals);

                for (uint32_t i = 0; i < exports->NumberOfNames; ++i) {
                    if (nameOrdinals[i] != index) continue;

                    const char* name = reinterpret_cast<const char*>(base + nameRvas[i]);
                    size_t written = 0;
                    while (written + 1 < capacity && name[written] != '\0') {
                        out[written] = name[written];
                        ++written;
                    }
                    out[written] = '\0';
                    return written > 0;
                }

                return false;   // exported by ordinal only, no name
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        std::mutex ordinalCacheMutex;
        // (module, ordinal) -> name. An empty value is a cached "this one has no name", so a
        // nameless ordinal is parsed once and never again.
        std::map<std::pair<uintptr_t, uint16_t>, std::string> ordinalCache;

        std::string OrdinalName(HMODULE module, uint16_t ordinal)
        {
            const auto key = std::make_pair(reinterpret_cast<uintptr_t>(module), ordinal);

            {
                std::lock_guard<std::mutex> lock(ordinalCacheMutex);
                const auto it = ordinalCache.find(key);
                if (it != ordinalCache.end()) return it->second;
            }

            std::string resolved;
            // Handles from LOAD_LIBRARY_AS_DATAFILE have their low bits set and are not a
            // plain mapped image; do not walk those.
            if ((reinterpret_cast<uintptr_t>(module) & 3) == 0) {
                char name[256]{};
                if (CopyExportNameForOrdinal(module, ordinal, name, sizeof(name)))
                    resolved = name;
            }

            std::lock_guard<std::mutex> lock(ordinalCacheMutex);
            ordinalCache.emplace(key, resolved);
            return resolved;
        }

        // Reads the vtable pointer of a COM object without trusting it.
        bool ReadVTable(const void* object, void*& vtable) noexcept
        {
            __try {
                vtable = *reinterpret_cast<void* const*>(object);
                return vtable != nullptr;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        // Copies the first `count` v-table ENTRIES. The v-table pointer alone is not an
        // answer: without eUseDXGIFactoryProxy, Streamline does not replace the object, it
        // overwrites individual entries of the original dxgi v-table (sl_core_types.h says
        // so in the description of that very flag). The pointer then still points into
        // dxgi.dll while the methods behind it are Streamline's.
        //
        // Plain C in the __try frame on purpose - nothing here needs unwinding. `copied` is
        // written through a pointer, so it survives the fault and tells the caller how far
        // the walk got before the v-table became unreadable.
        void CopyVTableEntries(const void* vtable, void** out, size_t count, size_t* copied) noexcept
        {
            __try {
                const void* const* entries = reinterpret_cast<const void* const*>(vtable);
                for (*copied = 0; *copied < count; ++*copied)
                    out[*copied] = const_cast<void*>(entries[*copied]);
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
            }
        }

        // IUnknown + IDXGIObject + IDXGIFactory + IDXGIFactory1 + IDXGIFactory2, in v-table
        // order. Index 10 (CreateSwapChain) and index 15 (CreateSwapChainForHwnd) are the two
        // that decide whether a proxy swapchain can ever come out of this factory.
        const char* FactoryMethodName(size_t index)
        {
            static const char* const names[] = {
                "QueryInterface", "AddRef", "Release",                                   //  0- 2 IUnknown
                "SetPrivateData", "SetPrivateDataInterface", "GetPrivateData", "GetParent", //  3- 6 IDXGIObject
                "EnumAdapters", "MakeWindowAssociation", "GetWindowAssociation",         //  7- 9 IDXGIFactory
                "CreateSwapChain", "CreateSoftwareAdapter",                              // 10-11 IDXGIFactory
                "EnumAdapters1", "IsCurrent",                                            // 12-13 IDXGIFactory1
                "IsWindowedStereoEnabled", "CreateSwapChainForHwnd",                     // 14-15 IDXGIFactory2
                "CreateSwapChainForCoreWindow", "GetSharedResourceAdapterLuid",          // 16-17
                "RegisterStereoStatusWindow", "RegisterStereoStatusEvent", "UnregisterStereoStatus", // 18-20
                "RegisterOcclusionStatusWindow", "RegisterOcclusionStatusEvent", "UnregisterOcclusionStatus", // 21-23
            };
            return index < std::size(names) ? names[index] : "<beyond IDXGIFactory2>";
        }

        std::string GuidToString(const GUID& guid)
        {
            return std::format("{{{:08X}-{:04X}-{:04X}-{:02X}{:02X}-{:02X}{:02X}{:02X}{:02X}{:02X}{:02X}}}",
                guid.Data1, guid.Data2, guid.Data3,
                guid.Data4[0], guid.Data4[1], guid.Data4[2], guid.Data4[3],
                guid.Data4[4], guid.Data4[5], guid.Data4[6], guid.Data4[7]);
        }

        // Names an riid where we can, so the log says "ID3D12Device" instead of a raw GUID.
        const char* KnownInterfaceName(const GUID& guid)
        {
            if (guid == __uuidof(ID3D12Device))   return "ID3D12Device";
            if (guid == __uuidof(ID3D12Device1))  return "ID3D12Device1";
            if (guid == __uuidof(ID3D12Device2))  return "ID3D12Device2";
            if (guid == __uuidof(ID3D12Device3))  return "ID3D12Device3";
            if (guid == __uuidof(ID3D12Device4))  return "ID3D12Device4";
            if (guid == __uuidof(ID3D12Device5))  return "ID3D12Device5";
            if (guid == __uuidof(IDXGIFactory))   return "IDXGIFactory";
            if (guid == __uuidof(IDXGIFactory1))  return "IDXGIFactory1";
            if (guid == __uuidof(IDXGIFactory2))  return "IDXGIFactory2";
            if (guid == __uuidof(IDXGIFactory4))  return "IDXGIFactory4";
            if (guid == __uuidof(IDXGIFactory6))  return "IDXGIFactory6";
            if (guid == __uuidof(IDXGIFactory7))  return "IDXGIFactory7";
            return nullptr;
        }

        std::string DescribeIid(const GUID& guid)
        {
            const char* name = KnownInterfaceName(guid);
            return name ? std::format("{} {}", name, GuidToString(guid)) : GuidToString(guid);
        }

        //
        // ------------------------------------------------------------ dedup / statistics
        //

        std::mutex     seenMutex;
        std::unordered_map<std::string, uint64_t> seenCounts;
        uint64_t       overflowHits = 0;
        uint64_t       overflowDistinct = 0;

        // Returns true the first time this key is seen (i.e. "this deserves a log line").
        bool RecordAndAskToLog(const std::string& key)
        {
            std::lock_guard<std::mutex> lock(seenMutex);

            const auto it = seenCounts.find(key);
            if (it != seenCounts.end()) {
                ++it->second;
                return false;
            }

            if (seenCounts.size() >= MaxDistinctEntries) {
                ++overflowHits;
                ++overflowDistinct;
                return false;
            }

            seenCounts.emplace(key, 1);
            return true;
        }

        void NoteFirstIntercept(std::string_view what)
        {
            if (firstInterceptLogged.exchange(true)) return;
            Log(std::format("FIRST intercepted graphics-related call: {}. The timestamp on this line versus the "
                            "\"hooks installed\" line above shows whether we were in place in time.", what));
        }

        //
        // -------------------------------------------------------- module classification
        //

        struct ModuleCacheEntry
        {
            std::atomic<uintptr_t> handle{ 0 };
            uint8_t                kind = KindOther;
            char                   name[64]{};
        };

        ModuleCacheEntry    moduleCache[ModuleCacheCap];
        std::atomic<size_t> moduleCacheCount{ 0 };
        std::mutex          moduleCacheMutex;

        // Captured while watching: the genuine system modules, needed for the fallback path
        // when the interposer cannot serve a function.
        std::atomic<uintptr_t> realDxgi{ 0 };
        std::atomic<uintptr_t> realD3D12{ 0 };

        // Set by DxgiProxy in dxgi.dll proxy mode: the handle it loaded from System32 by
        // absolute path. In that mode "the module called dxgi.dll" is our own binary, so
        // neither realDxgi (which is captured from GetProcAddress traffic) nor
        // GetModuleHandleW may be trusted to answer "where is the real DXGI".
        std::atomic<uintptr_t> systemDxgiOverride{ 0 };

        // The original kernel32 entry points. Resolved before any hook is installed and
        // always called directly, so a detour can never recurse into itself.
        using PFN_GetProcAddress  = FARPROC (WINAPI*)(HMODULE, LPCSTR);
        using PFN_LoadLibraryW    = HMODULE (WINAPI*)(LPCWSTR);
        using PFN_LoadLibraryA    = HMODULE (WINAPI*)(LPCSTR);
        using PFN_LoadLibraryExW  = HMODULE (WINAPI*)(LPCWSTR, HANDLE, DWORD);
        using PFN_LoadLibraryExA  = HMODULE (WINAPI*)(LPCSTR, HANDLE, DWORD);

        PFN_GetProcAddress  OrigGetProcAddress  = nullptr;
        PFN_LoadLibraryW    OrigLoadLibraryW    = nullptr;
        PFN_LoadLibraryA    OrigLoadLibraryA    = nullptr;
        PFN_LoadLibraryExW  OrigLoadLibraryExW  = nullptr;
        PFN_LoadLibraryExA  OrigLoadLibraryExA  = nullptr;

        bool NameLooksInteresting(const std::string& lowerName)
        {
            return lowerName.find("dxgi")  != std::string::npos
                || lowerName.find("d3d12") != std::string::npos
                || lowerName.find("nvngx") != std::string::npos
                || lowerName.find("sl.")   != std::string::npos;
        }

        // The NGX entry points can come out of any of these. The game resolves them from
        // _nvngx.dll (the driver side loader); nvngx.dll and nvngx_dlss.dll are included
        // because a different driver or a side-loaded runtime may serve them instead.
        bool IsNgxName(const std::string& lowerFileName)
        {
            return lowerFileName == "_nvngx.dll"
                || lowerFileName == "nvngx.dll"
                || lowerFileName == "nvngx_dlss.dll";
        }

        uint8_t ClassifyName(const std::string& lowerFileName)
        {
            if (lowerFileName == "dxgi.dll")  return KindDxgi;
            if (lowerFileName == "d3d12.dll") return KindD3D12;
            if (IsNgxName(lowerFileName))     return KindNgx;
            return NameLooksInteresting(lowerFileName) ? KindRelated : KindOther;
        }

        // Slow path: file name lookup plus cache insert. Runs at most once per module handle.
        uint8_t ClassifyAndCache(HMODULE module, char (&outName)[64])
        {
            std::lock_guard<std::mutex> lock(moduleCacheMutex);

            // Re-check: another thread may have inserted this handle while we waited.
            const size_t count = moduleCacheCount.load(std::memory_order_relaxed);
            for (size_t i = 0; i < count; ++i) {
                if (moduleCache[i].handle.load(std::memory_order_relaxed) == reinterpret_cast<uintptr_t>(module)) {
                    memcpy(outName, moduleCache[i].name, sizeof(outName));
                    return moduleCache[i].kind;
                }
            }

            wchar_t path[MAX_PATH * 2]{};
            const DWORD length = GetModuleFileNameW(module, path, static_cast<DWORD>(std::size(path)));

            std::string fileName;
            if (length != 0 && length < std::size(path)) {
                const wchar_t* slash = wcsrchr(path, L'\\');
                fileName = ToLower(WideToUtf8(slash ? slash + 1 : path));
            }

            const uint8_t kind = fileName.empty() ? KindOther : ClassifyName(fileName);

            // Everything except one case: in dxgi.dll proxy mode OUR module carries that name,
            // and letting it become "the real dxgi.dll" would turn every fallback forward into
            // a jump back into our own export.
            if (kind == KindDxgi && module != ThisModule)
                realDxgi.store(reinterpret_cast<uintptr_t>(module), std::memory_order_relaxed);
            if (kind == KindD3D12) realD3D12.store(reinterpret_cast<uintptr_t>(module), std::memory_order_relaxed);

            if (count < ModuleCacheCap) {
                ModuleCacheEntry& entry = moduleCache[count];
                entry.kind = kind;
                const size_t copy = (std::min)(fileName.size(), sizeof(entry.name) - 1);
                memcpy(entry.name, fileName.c_str(), copy);
                entry.name[copy] = '\0';
                entry.handle.store(reinterpret_cast<uintptr_t>(module), std::memory_order_relaxed);
                // Publishing the count last makes the entry visible only when it is complete.
                moduleCacheCount.store(count + 1, std::memory_order_release);
                memcpy(outName, entry.name, sizeof(outName));
            }
            else {
                const size_t copy = (std::min)(fileName.size(), sizeof(outName) - 1);
                memcpy(outName, fileName.c_str(), copy);
                outName[copy] = '\0';
            }

            return kind;
        }

        // Hot path. A linear scan over a handful of pointers, no lock, no allocation.
        uint8_t ClassifyModule(HMODULE module, char (&outName)[64])
        {
            const uintptr_t handle = reinterpret_cast<uintptr_t>(module);
            const size_t count = moduleCacheCount.load(std::memory_order_acquire);

            for (size_t i = 0; i < count; ++i) {
                if (moduleCache[i].handle.load(std::memory_order_relaxed) == handle) {
                    memcpy(outName, moduleCache[i].name, sizeof(outName));
                    return moduleCache[i].kind;
                }
            }

            return ClassifyAndCache(module, outName);
        }

        //
        // ------------------------------------------------------------ wrapper resolution
        //

        // Resolves a name from sl.interposer.dll. Returns nullptr when the interposer is not
        // loaded or does not export it - the caller then degrades to the real system DLL.
        void* FromInterposer(const char* name)
        {
            const auto interposer = static_cast<HMODULE>(Streamline::InterposerModule());
            if (!interposer) return nullptr;
            return reinterpret_cast<void*>(OrigGetProcAddress
                ? OrigGetProcAddress(interposer, name)
                : GetProcAddress(interposer, name));
        }

        // Resolves a name from the genuine dxgi.dll / d3d12.dll. The handle is the one the
        // game itself passed to GetProcAddress (captured during classification); if we never
        // saw it, GetModuleHandleW is the fallback of the fallback.
        void* FromSystem(uint8_t kind, const char* name)
        {
            // The handle DxgiProxy loaded from System32 by absolute path wins over everything
            // else. It is the only answer that is still correct once we ARE the dxgi.dll.
            auto module = (kind == KindDxgi)
                ? reinterpret_cast<HMODULE>(systemDxgiOverride.load(std::memory_order_acquire))
                : nullptr;

            if (!module)
                module = reinterpret_cast<HMODULE>(kind == KindDxgi
                    ? realDxgi.load(std::memory_order_relaxed)
                    : realD3D12.load(std::memory_order_relaxed));

            if (!module)
                module = GetModuleHandleW(kind == KindDxgi ? L"dxgi.dll" : L"d3d12.dll");

            if (!module) return nullptr;

            // Never ourselves: in proxy mode that would be a jump back into the very export the
            // caller came from. Better no interposition for this function than a stack overflow.
            if (module == ThisModule) return nullptr;

            return reinterpret_cast<void*>(OrigGetProcAddress
                ? OrigGetProcAddress(module, name)
                : GetProcAddress(module, name));
        }

        // One cached target per wrapped function, resolved on first use.
        struct WrapperTarget
        {
            std::atomic<void*> address{ nullptr };
            std::atomic<bool>  resolved{ false };
            // The value the executable's IAT slot held before we patched it, for functions
            // that are statically imported. It is the exact pointer the game would have
            // called, so it beats any GetProcAddress() result as a fallback.
            std::atomic<void*> iatOriginal{ nullptr };
        };

        WrapperTarget targetD3D12CreateDevice;
        WrapperTarget targetCreateDXGIFactory;
        WrapperTarget targetCreateDXGIFactory1;
        WrapperTarget targetCreateDXGIFactory2;
        WrapperTarget targetD3D12GetInterface;

        WrapperTarget* WrapperSlotFor(const char* name)
        {
            if (strcmp(name, "D3D12CreateDevice") == 0)  return &targetD3D12CreateDevice;
            if (strcmp(name, "CreateDXGIFactory") == 0)  return &targetCreateDXGIFactory;
            if (strcmp(name, "CreateDXGIFactory1") == 0) return &targetCreateDXGIFactory1;
            if (strcmp(name, "CreateDXGIFactory2") == 0) return &targetCreateDXGIFactory2;
            if (strcmp(name, "D3D12GetInterface") == 0)  return &targetD3D12GetInterface;
            return nullptr;
        }

        void* ResolveWrapperTarget(WrapperTarget& slot, const char* name, uint8_t kind)
        {
            if (slot.resolved.load(std::memory_order_acquire))
                return slot.address.load(std::memory_order_relaxed);

            void* address = nullptr;

            if (!redirectDisabled.load(std::memory_order_relaxed)) {
                address = FromInterposer(name);
                if (address) {
                    Log(std::format("wrapper {}: forwarding to sl.interposer.dll!{} at 0x{:016x}.",
                        name, name, reinterpret_cast<uintptr_t>(address)));
                }
                else {
                    DisableRedirect(std::format("sl.interposer.dll does not export {} (or is not loaded)", name));
                }
            }

            // Degraded path. The saved IAT slot value first: that is literally the target the
            // game's own call would have reached, forwarder resolution and foreign hooks and
            // all. Only if we never patched a slot for this name do we ask the system DLL.
            if (!address) {
                address = slot.iatOriginal.load(std::memory_order_acquire);
                if (address) {
                    Log(std::format("wrapper {}: DEGRADED - forwarding to the original IAT target 0x{:016x} ({}). No interposition for this function.",
                        name, reinterpret_cast<uintptr_t>(address), DescribeAddressOwner(address)));
                }
            }

            if (!address) {
                address = FromSystem(kind, name);
                Log(address
                    ? std::format("wrapper {}: DEGRADED - calling the real {} at 0x{:016x} instead. No interposition for this function.",
                        name, kind == KindDxgi ? "dxgi.dll" : "d3d12.dll", reinterpret_cast<uintptr_t>(address))
                    : std::format("wrapper {}: FATAL - neither the interposer nor the system DLL could provide it. "
                                  "The call will return E_FAIL rather than crash.", name));
            }

            slot.address.store(address, std::memory_order_relaxed);
            slot.resolved.store(true, std::memory_order_release);
            return address;
        }

        //
        // --------------------------------------------------------------------- wrappers
        //

        std::atomic<bool> deviceHandedToSl{ false };
        std::atomic<void*> capturedDevice{ nullptr };

        //
        // ------------------------------------------------- lazy, synchronous Streamline init
        //
        // The redirection is armed at process start, because the game creates its device
        // about 1.5 s in while slInit needs roughly 2 s - arming after the init would always
        // be too late. So the init is paid HERE instead: by the first game thread that
        // actually reaches a redirected entry point, synchronously, before the call is
        // forwarded. That is a one-off startup hitch and it is measured and logged.
        //
        std::atomic<bool> streamlineReady{ false };
        std::atomic<bool> ensureNarrated{ false };

        bool EnsureStreamlineReady(const char* who)
        {
            if (redirectDisabled.load(std::memory_order_relaxed)) return false;
            if (streamlineReady.load(std::memory_order_acquire))  return true;

            const bool narrate = !ensureNarrated.exchange(true);
            if (narrate)
                Log(std::format("{}: Streamline is not initialised yet - initialising it now, synchronously, on the "
                                "calling thread. The game is blocked until that finishes.", who));

            const auto start = std::chrono::steady_clock::now();

            bool ok = false;
            bool busy = false;
            try {
                ok = Streamline::EnsureInitialised(&busy);
            }
            catch (...) {
                ok = false;
                busy = false;
            }

            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - start).count();

            Log(std::format("{}: Streamline::EnsureInitialised() = {} after {} ms  <== that is the startup hitch this "
                            "wrapper costs, measured.", who, ok ? "OK" : (busy ? "BUSY" : "FAILED"), elapsed));

            if (!ok) {
                // BUSY says nothing about whether Streamline works: the SDK is mid-init, either
                // on this very thread (slInit calling back into our dxgi export) or on another
                // one. Tripping the emergency brake for that is what killed frame generation for
                // the whole first dxgi-proxy session. Serve THIS call without Streamline and
                // stay armed.
                if (busy) {
                    Log(std::format("{}: Streamline is busy initialising - this ONE call is served without it and the "
                                    "redirection STAYS ARMED. Nothing is broken; the next call gets the initialised "
                                    "SDK.", who));
                    return false;
                }

                DisableRedirect(std::format("Streamline could not be initialised when {} needed it", who));
                return false;
            }

            streamlineReady.store(true, std::memory_order_release);
            return true;
        }

        // How many v-table entries are inspected. 24 covers IUnknown + IDXGIObject +
        // IDXGIFactory + IDXGIFactory1 + IDXGIFactory2, i.e. everything up to and including
        // CreateSwapChainForHwnd (index 15).
        constexpr size_t VTableProbeEntries = 24;

        bool IsStreamlineModule(const std::string& lowerFile)
        {
            return lowerFile.find("sl.interposer") != std::string::npos
                || lowerFile.find("sl.common")     != std::string::npos
                || lowerFile.find("sl.dlss")       != std::string::npos
                || lowerFile.find("sl.reflex")     != std::string::npos
                || lowerFile.find("sl.pcl")        != std::string::npos;
        }

        // Where does a COM object's implementation really live? Two independent answers,
        // because Streamline can interpose in two different ways:
        //
        //   1. proxy object   - the object itself is Streamline's, so the v-table POINTER
        //                       lies inside sl.interposer.dll. This is what
        //                       PreferenceFlags::eUseDXGIFactoryProxy asks for.
        //   2. patched table  - the object is the original one and Streamline overwrote
        //                       single ENTRIES of its v-table. The pointer then still points
        //                       into dxgi.dll and only the individual entries betray it.
        //
        // Looking at the pointer alone therefore reports case 2 as "not interposed", which is
        // a measurement error, not a result. Both are checked here.
        void LogObjectProvenance(const char* what, void* object)
        {
            if (!object) return;

            void* vtable = nullptr;
            if (!ReadVTable(object, vtable)) {
                Log(std::format("  provenance of the returned {} at 0x{:016x}: its vtable pointer could not be read.",
                    what, reinterpret_cast<uintptr_t>(object)));
                return;
            }

            const std::string tableOwner = AddressOwnerFile(vtable);
            const bool proxyObject = IsStreamlineModule(tableOwner);

            Log(std::format("  provenance of the returned {} at 0x{:016x}: vtable 0x{:016x} in {}",
                what, reinterpret_cast<uintptr_t>(object), reinterpret_cast<uintptr_t>(vtable),
                DescribeAddressOwner(vtable)));

            // The entries themselves.
            void*  entries[VTableProbeEntries]{};
            size_t copied = 0;
            CopyVTableEntries(vtable, entries, VTableProbeEntries, &copied);

            if (copied == 0) {
                Log("  vtable entries: NONE could be read (the table is not readable memory) - only the pointer above counts.");
            }

            // Module distribution, in first-seen order so the dominant module comes first.
            std::vector<std::pair<std::string, size_t>> distribution;
            std::vector<size_t> foreign;      // indices that do not belong to the pointer's module
            bool patchedByStreamline = false;

            for (size_t i = 0; i < copied; ++i) {
                std::string owner = AddressOwnerFile(entries[i]);
                if (owner.empty()) owner = "<no loaded module>";

                const auto it = std::find_if(distribution.begin(), distribution.end(),
                    [&owner](const auto& pair) { return pair.first == owner; });
                if (it != distribution.end()) ++it->second;
                else distribution.emplace_back(owner, 1);

                if (owner != tableOwner) foreign.push_back(i);
                if (IsStreamlineModule(owner)) patchedByStreamline = true;
            }

            if (!distribution.empty()) {
                std::string summary;
                for (const auto& [owner, count] : distribution) {
                    if (!summary.empty()) summary += ", ";
                    summary += std::format("{} x {}", count, owner);
                }
                Log(std::format("  vtable entries: {} of {} read -> {}", copied, VTableProbeEntries, summary));
            }

            const bool factory = (strcmp(what, "factory") == 0);

            if (foreign.empty() && copied > 0) {
                Log(std::format("  every readable entry belongs to {} - nothing patched this table.", tableOwner));
            }

            for (const size_t index : foreign) {
                Log(std::format("    entry[{:>2}] {:<28} 0x{:016x}  {}", index,
                    factory ? FactoryMethodName(index) : "",
                    reinterpret_cast<uintptr_t>(entries[index]),
                    DescribeAddressOwner(entries[index])));
            }

            if (factory && copied > 15) {
                // The two that decide everything, always logged, patched or not.
                for (const size_t index : { size_t{ 10 }, size_t{ 15 } }) {
                    std::string owner = AddressOwnerFile(entries[index]);
                    if (owner.empty()) owner = "<no loaded module>";
                    Log(std::format("    KEY entry[{:>2}] {:<28} 0x{:016x}  in {}{}", index,
                        FactoryMethodName(index), reinterpret_cast<uintptr_t>(entries[index]), owner,
                        IsStreamlineModule(owner)
                            ? "   <== Streamline owns this method, so a swapchain created through it is a PROXY swapchain"
                            : "   <== NOT Streamline, a swapchain created through it is the plain DXGI one"));
                }
            }

            // Three-stage verdict.
            if (proxyObject) {
                Log(std::format("  => INTERPOSED (proxy object): the object itself came out of {} - it is a Streamline "
                                "proxy, not the system object.", tableOwner));
            }
            else if (patchedByStreamline) {
                Log(std::format("  => INTERPOSED (vtable patched): the object belongs to {}, but Streamline overwrote "
                                "{} of its vtable entries in place. That is the documented behaviour WITHOUT "
                                "PreferenceFlags::eUseDXGIFactoryProxy and it is just as effective.",
                    tableOwner.empty() ? "no loaded module" : tableOwner, foreign.size()));
            }
            else {
                Log(std::format("  => NOT interposed: neither the vtable pointer nor any of the {} readable entries "
                                "belongs to Streamline. The object is {} through and through - no proxy swapchain "
                                "will come out of it.",
                    copied, tableOwner.empty() ? "unowned memory" : tableOwner));
            }
        }

        //
        // ------------------------------------------------ SL runtime state watch
        //
        // The proxy swapchain itself cannot be observed directly without wrapping the factory
        // ourselves. What CAN be observed is the footprint SL leaves once frame generation is
        // actually wired up: the DLSS-G plugin and the NGX runtime appear in the module list,
        // and slIsFeatureLoaded starts answering about a feature manager that has a device.
        //

        constexpr int StateWatchPolls      = 30;
        constexpr int StateWatchIntervalMs = 2000;

        const wchar_t* const WatchedModules[] = {
            L"sl.interposer.dll", L"sl.common.dll", L"sl.dlss_g.dll", L"sl.dlss.dll",
            L"sl.reflex.dll",     L"sl.pcl.dll",    L"nvngx_dlss.dll", L"nvngx_dlssg.dll",
        };

        LogSink stateSink;

        void LogState(std::string_view message)
        {
            if (stateSink) stateSink(message);
            else           Log(message);
        }

        std::atomic<bool> stateWatchStarted{ false };

        DWORD __stdcall StateWatchThread(void*)
        {
            bool present[std::size(WatchedModules)]{};
            bool featureStateLogged = false;

            LogState(std::format("watching the module list for the SL plugins every {} ms, {} times. "
                                 "sl.dlss_g.dll / nvngx_dlssg.dll appearing is the footprint of frame generation "
                                 "actually being wired up.", StateWatchIntervalMs, StateWatchPolls));

            for (int poll = 1; poll <= StateWatchPolls; ++poll) {
                std::this_thread::sleep_for(std::chrono::milliseconds(StateWatchIntervalMs));

                for (size_t i = 0; i < std::size(WatchedModules); ++i) {
                    const HMODULE module = GetModuleHandleW(WatchedModules[i]);
                    const bool now = (module != nullptr);
                    if (now == present[i]) continue;

                    present[i] = now;
                    LogState(std::format("t+{:>3} s  {} {} 0x{:016x}",
                        poll * StateWatchIntervalMs / 1000, WideToUtf8(WatchedModules[i]),
                        now ? "LOADED at" : "unloaded, was", reinterpret_cast<uintptr_t>(module)));
                }

                // Once, and only once there is a device: before that slIsFeatureLoaded is
                // answered by a feature manager that has never seen one, which proves nothing.
                if (!featureStateLogged && Streamline::Device() != nullptr) {
                    featureStateLogged = true;
                    LogState(std::format("t+{:>3} s  a device is set - asking SL for the DLSS-G runtime state:",
                        poll * StateWatchIntervalMs / 1000));
                    try {
                        Streamline::ReportDlssgRuntimeState([](std::string_view message) {
                            LogState(std::format("    {}", message));
                        });
                    }
                    catch (...) {
                        LogState("    the DLSS-G runtime state query raised an exception - skipped.");
                    }
                }
            }

            std::string loaded;
            for (size_t i = 0; i < std::size(WatchedModules); ++i) {
                if (!present[i]) continue;
                if (!loaded.empty()) loaded += ", ";
                loaded += WideToUtf8(WatchedModules[i]);
            }

            LogState(std::format("watch finished after {} s. SL modules resident: {}",
                StateWatchPolls * StateWatchIntervalMs / 1000, loaded.empty() ? "NONE" : loaded));
            LogState("HOW TO READ THIS: sl.dlss_g.dll + nvngx_dlssg.dll resident is necessary but not sufficient - the");
            LogState("  proof that a PROXY SWAPCHAIN exists is the \"KEY entry[15] CreateSwapChainForHwnd\" line in the");
            LogState("  factory provenance block above. If that method belongs to sl.interposer.dll, every swapchain the");
            LogState("  game creates through this factory is a Streamline one.");

            return 0;
        }

        void StartStateWatch()
        {
            if (stateWatchStarted.exchange(true)) return;

            if (HANDLE thread = CreateThread(nullptr, 0, StateWatchThread, nullptr, 0, nullptr))
                CloseHandle(thread);
            else
                LogState("the SL state watch thread could not be started.");
        }

        HRESULT WINAPI D3D12CreateDevice_Hook(IUnknown* pAdapter, D3D_FEATURE_LEVEL minimumFeatureLevel,
                                              REFIID riid, void** ppDevice)
        {
            // Before anything else: make sure there is something to forward TO. A failure in
            // here trips the emergency brake, and ResolveWrapperTarget below then picks the
            // genuine system function instead of the interposer.
            EnsureStreamlineReady("D3D12CreateDevice");

            const auto target = reinterpret_cast<HRESULT (WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**)>(
                ResolveWrapperTarget(targetD3D12CreateDevice, "D3D12CreateDevice", KindD3D12));

            if (!target) {
                DisableRedirect("D3D12CreateDevice could not be resolved at call time");
                return E_FAIL;
            }

            // Bracketing the forwarded call. If the game dies inside it, the log ends after
            // the first of these two lines and names the exact call that did it.
            const bool firstForward = RecordAndAskToLog("forward!D3D12CreateDevice");
            if (firstForward)
                Log(std::format("about to forward D3D12CreateDevice to 0x{:016x} ({}).",
                    reinterpret_cast<uintptr_t>(target), DescribeAddressOwner(reinterpret_cast<void*>(target))));

            HRESULT hr = E_FAIL;
            try {
                hr = target(pAdapter, minimumFeatureLevel, riid, ppDevice);
            }
            catch (...) {
                DisableRedirect("D3D12CreateDevice raised a C++ exception");
                return E_FAIL;
            }

            if (firstForward)
                Log(std::format("returned from D3D12CreateDevice with HRESULT 0x{:08x}.", static_cast<uint32_t>(hr)));

            const bool once = RecordAndAskToLog("wrapper!D3D12CreateDevice");
            if (once) {
                Log(std::format("D3D12CreateDevice(adapter 0x{:016x}, featureLevel 0x{:04X}, riid {}, ppDevice {}) -> HRESULT 0x{:08x}",
                    reinterpret_cast<uintptr_t>(pAdapter), static_cast<unsigned>(minimumFeatureLevel),
                    DescribeIid(riid), ppDevice ? "set" : "nullptr (capability query only)",
                    static_cast<uint32_t>(hr)));
            }

            // ppDevice == nullptr is the documented capability check: it creates nothing, so
            // there is nothing to hand to Streamline.
            if (SUCCEEDED(hr) && ppDevice && *ppDevice && !deviceHandedToSl.exchange(true)) {
                capturedDevice.store(*ppDevice, std::memory_order_relaxed);
                LogObjectProvenance("device", *ppDevice);

                Log(std::format("device created at 0x{:016x} - calling slSetD3DDevice with it.",
                    reinterpret_cast<uintptr_t>(*ppDevice)));

                int         code = -1;
                const char* name = "<not called>";
                const bool called = Streamline::SetD3DDevice(*ppDevice, code, name);

                if (!called) {
                    Log("slSetD3DDevice was NOT called: Streamline is not initialised or the export is missing.");
                    DisableRedirect("slSetD3DDevice unavailable");
                }
                else if (code != 0) {
                    Log(std::format("slSetD3DDevice returned {} ({}) - Streamline did not accept the device.", code, name));
                    DisableRedirect("slSetD3DDevice failed");
                }
                else {
                    Log(std::format("slSetD3DDevice returned {} ({}) - Streamline owns the device now.", code, name));

                    // THE ONE WINDOW. A device exists (so the DLSS-G feature functions
                    // resolve) and the game has not created its swapchain yet (so switching
                    // DLSS-G on can still influence how Streamline builds it). Everything the
                    // call does, and everything it deliberately leaves out, is documented at
                    // DlssG::EnableEarly; it is a no-op unless [DLSSG] Enable and EarlyEnable
                    // are both true and it can never fail this wrapper.
                    Log("handing the moment on to DlssG::OnStreamlineDeviceSet - see the [BoR][DLSSG] lines: this is "
                        "the last point before the swapchain exists at which DLSS-G can be switched on.");
                    DlssG::OnStreamlineDeviceSet();

                    // The most trustworthy availability answer we can get: SDK initialised,
                    // device set, and the adapter taken from the device itself rather than
                    // from a separate enumeration.
                    ID3D12Device* device = nullptr;
                    if (SUCCEEDED(static_cast<IUnknown*>(*ppDevice)->QueryInterface(__uuidof(ID3D12Device),
                                                                                   reinterpret_cast<void**>(&device)))
                        && device) {
                        const LUID luid = device->GetAdapterLuid();
                        device->Release();

                        int         dlssgCode = -1;
                        const char* dlssgName = "<not called>";
                        const char* meaning   = "";

                        if (Streamline::CheckDlssgSupport(&luid, sizeof(luid), dlssgCode, dlssgName, meaning)) {
                            Log(std::format("slIsFeatureSupported(kFeatureDLSS_G) on the device's own adapter "
                                            "(LUID {:08X}:{:08X}) = {} ({}) -> {}",
                                static_cast<uint32_t>(luid.HighPart), luid.LowPart, dlssgCode, dlssgName, meaning));
                            Log(dlssgCode == 0
                                ? "  => DLSS-G is AVAILABLE with an initialised SDK and a device set. This is the "
                                  "definitive availability proof for this machine."
                                : "  => DLSS-G is NOT available even with the device set - the reason above is the real one.");
                        }
                        else {
                            Log("slIsFeatureSupported(kFeatureDLSS_G) could not be re-run: SL is not initialised or the export is missing.");
                        }
                    }
                    else {
                        Log("the created object does not answer QueryInterface(ID3D12Device); the DLSS-G re-check on the "
                            "device's own adapter is skipped.");
                    }
                }
            }
            else if (FAILED(hr) && once) {
                Log("D3D12CreateDevice failed; the original HRESULT is passed through untouched.");
            }

            return hr;
        }

        //
        // FactoryMode = upgrade. The route the reference run takes (docs, Addendum 14).
        //
        // Both routes end with the game holding a Streamline proxy factory, and for a long
        // time they looked equivalent. They are not. On the interposer route - the game asks
        // for a factory and gets SL's proxy straight back - Streamline built its swapchain
        // with TWO buffers where three were requested, and DLSS-G never attached. On the
        // upgrade route it expands the very same request to SIX buffers, adds the
        // frame-latency-waitable flag, clones its fake buffers and allocates its working set.
        // Streamline announces the difference itself: "Upgrading IDXGIFactory to use SL
        // proxy" appears only on the upgrade route.
        //
        // So here the game is given the REAL dxgi.dll factory and it is upgraded in place
        // afterwards, exactly like the reference does at swapchain creation.
        //
        bool UpgradeFactoryInPlace(const char* name, void** ppFactory)
        {
            if (!ppFactory || !*ppFactory)
                return false;

            void* before = *ppFactory;

            int code = 0;
            const char* resultName = "";
            if (!Streamline::UpgradeInterface(ppFactory, code, resultName)) {
                Log(std::format("{}: slUpgradeInterface is unavailable (Streamline not initialised, or the export "
                                "is missing). The game keeps the real factory and Streamline sees no swapchain.", name));
                return false;
            }

            if (code != 0) {
                Log(std::format("{}: slUpgradeInterface returned {} ({}) - the factory was NOT upgraded.",
                    name, code, resultName));
                return false;
            }

            Log(std::format("{}: slUpgradeInterface returned {} ({}). Factory 0x{:016x} -> 0x{:016x}{}. Watch for "
                            "Streamline's own \"Upgrading IDXGIFactory to use SL proxy\" line right above this one.",
                name, code, resultName, reinterpret_cast<uintptr_t>(before),
                reinterpret_cast<uintptr_t>(*ppFactory),
                before == *ppFactory ? " (same pointer - it was already a proxy)" : ""));
            return true;
        }

        // The real dxgi.dll entry point, never the interposer. Uses the same cache slot, so a
        // session stays on one route: the mode is read once, on the first factory call.
        void* ResolveSystemTarget(WrapperTarget& slot, const char* name, uint8_t kind = KindDxgi)
        {
            if (slot.resolved.load(std::memory_order_acquire))
                return slot.address.load(std::memory_order_relaxed);

            void* address = FromSystem(kind, name);
            if (!address)
                address = slot.iatOriginal.load(std::memory_order_acquire);

            const char* module = (kind == KindDxgi) ? "dxgi.dll" : "d3d12.dll";
            Log(address
                ? std::format("wrapper {}: forwarding to the REAL {}!{} at 0x{:016x} (deliberately not the interposer).",
                              name, module, name, reinterpret_cast<uintptr_t>(address))
                : std::format("wrapper {}: FATAL - the real {} could not provide it. The call returns E_FAIL.",
                              name, module));

            slot.address.store(address, std::memory_order_relaxed);
            slot.resolved.store(true, std::memory_order_release);
            return address;
        }

        // Did this factory call come out of Streamline itself? Two independent answers, because
        // there are two ways it can happen and only the first one is on the init thread.
        bool CallerIsStreamline(const void* returnAddress)
        {
            if (!returnAddress) return false;
            return IsStreamlineModule(AddressOwnerFile(returnAddress));
        }

        HRESULT CreateFactoryCommon(const char* name, WrapperTarget& slot, UINT flags, bool hasFlags,
                                    REFIID riid, void** ppFactory, const void* returnAddress)
        {
            //
            // Streamline calling back into us. sl.common.dll STATICALLY IMPORTS
            // dxgi.dll!CreateDXGIFactory, so in dxgi.dll proxy mode that import binds to our own
            // export and slInit's own adapter enumeration arrives HERE - on the init thread,
            // while slInit is still running. Interposing Streamline's own bring-up call is
            // meaningless (it would hand SL a proxy of itself) and asking EnsureStreamlineReady
            // about it re-enters slInit, which is exactly what tripped the emergency brake and
            // killed frame generation for the whole first proxy-mode session.
            //
            // Such a call gets the plain system factory: nothing is upgraded, no swapchain hook
            // is installed on it, and the redirection state is not touched.
            //
            if (Streamline::InitialisingOnThisThread() || CallerIsStreamline(returnAddress)) {
                void* direct = FromSystem(KindDxgi, name);

                if (RecordAndAskToLog(std::format("slbypass!{}", name))) {
                    Log(std::format("{}: BYPASS - the caller is Streamline itself ({}). Forwarding to the real "
                                    "dxgi.dll at 0x{:016x} unchanged: no upgrade, no swapchain hook, redirection "
                                    "left armed. sl.common.dll imports dxgi.dll!CreateDXGIFactory, so in proxy mode "
                                    "this is expected, not a problem.",
                        name, DescribeAddressOwner(returnAddress), reinterpret_cast<uintptr_t>(direct)));
                }

                if (!direct) return E_FAIL;

                return hasFlags
                    ? reinterpret_cast<HRESULT (WINAPI*)(UINT, REFIID, void**)>(direct)(flags, riid, ppFactory)
                    : reinterpret_cast<HRESULT (WINAPI*)(REFIID, void**)>(direct)(riid, ppFactory);
            }

            EnsureStreamlineReady(name);

            // In upgrade mode the call must NOT go through the interposer: the whole point is
            // that the game's factory is a genuine DXGI object first. FromSystem resolves the
            // real dxgi.dll export; the saved IAT value is the second choice because a third
            // party could have patched that slot.
            const bool upgradeMode = factoryUpgradeMode.load(std::memory_order_relaxed);

            void* raw = upgradeMode
                ? ResolveSystemTarget(slot, name)
                : ResolveWrapperTarget(slot, name, KindDxgi);
            if (!raw) {
                DisableRedirect(std::format("{} could not be resolved at call time", name));
                return E_FAIL;
            }

            const bool firstForward = RecordAndAskToLog(std::format("forward!{}", name));
            if (firstForward)
                Log(std::format("about to forward {} to 0x{:016x} ({}).", name,
                    reinterpret_cast<uintptr_t>(raw), DescribeAddressOwner(raw)));

            HRESULT hr = E_FAIL;
            try {
                hr = hasFlags
                    ? reinterpret_cast<HRESULT (WINAPI*)(UINT, REFIID, void**)>(raw)(flags, riid, ppFactory)
                    : reinterpret_cast<HRESULT (WINAPI*)(REFIID, void**)>(raw)(riid, ppFactory);
            }
            catch (...) {
                DisableRedirect(std::format("{} raised a C++ exception", name));
                return E_FAIL;
            }

            if (firstForward)
                Log(std::format("returned from {} with HRESULT 0x{:08x}.", name, static_cast<uint32_t>(hr)));

            if (RecordAndAskToLog(std::format("wrapper!{}", name))) {
                Log(std::format("{}({}riid {}) -> HRESULT 0x{:08x}, factory 0x{:016x}",
                    name, hasFlags ? std::format("flags 0x{:08X}, ", flags) : std::string(),
                    DescribeIid(riid), static_cast<uint32_t>(hr),
                    (ppFactory && SUCCEEDED(hr)) ? reinterpret_cast<uintptr_t>(*ppFactory) : 0));

                if (SUCCEEDED(hr) && ppFactory && *ppFactory)
                    LogObjectProvenance("factory", *ppFactory);
            }

            // A factory exists, so swapchains are about to be created from it. From here on
            // the module list is worth watching.
            if (SUCCEEDED(hr) && ppFactory && *ppFactory) {
                // Upgrade FIRST, hook second: the vtable clone below has to sit on the object
                // the game will actually call, and slUpgradeInterface may replace the pointer.
                if (upgradeMode)
                    UpgradeFactoryInPlace(name, ppFactory);

                // The last moment at which this pointer is still ours. Everything past the
                // return statement happens inside Streamline, which is exactly why Addendum 6
                // could not see the swapchain description. SwapChainFix clones the vtable of
                // this one object so the two creation methods come back to us first; a failure
                // in there is logged and changes nothing about what the game receives.
                SwapChainFix::OnFactoryCreated(*ppFactory);

                StartStateWatch();
            }

            return hr;
        }

        //
        // ------------------------------------------------------- the Agility SDK device path
        //
        // Why this exists at all: the loader detour's own 60 second summary lists exactly two
        // functions this build ever resolves out of d3d12.dll - D3D12GetInterface and
        // D3D12SerializeVersionedRootSignature. D3D12CreateDevice appears NOWHERE. The game
        // creates its device through ID3D12DeviceFactory, the Agility SDK route, matching the
        // D3D12 subfolder next to the executable.
        //
        // The consequence is a matter of TIMING, not of a missing call. Handing the device to
        // Streamline from swapchain creation (swapchain.cpp) works, but by then the game's
        // command queue already exists - it is the argument of that very call. sl.dlss_g
        // installs a slHookCreateCommandQueue hook; if Streamline does not know the device
        // when the queue is made, that hook never fires and DLSS-G has no present queue to
        // attach to. The reference run gets the device at device-creation time, ~230 ms before
        // its swapchain, and its chain comes out expanded. Ours learns it at swapchain time
        // and Streamline allocates the frame-generation working set only to free it again.
        //
        // So the factory is wrapped here and the device is announced the moment it exists.
        //
        safetyhook::VmtHook deviceFactoryVmt{};
        safetyhook::VmHook  deviceFactoryCreateDevice{};
        std::atomic<bool>   deviceFactoryHooked{ false };

        using CreateDeviceFn = HRESULT (STDMETHODCALLTYPE*)(
            ID3D12DeviceFactory*, IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);

        void AnnounceDeviceToStreamline(void* device, const char* origin)
        {
            if (!device || Streamline::Device()) return;

            int code = 0;
            const char* resultName = "";
            if (!Streamline::SetD3DDevice(device, code, resultName)) {
                Log(std::format("{}: slSetD3DDevice is unavailable - Streamline is not initialised yet.", origin));
                return;
            }
            if (code != 0) {
                Log(std::format("{}: slSetD3DDevice returned {} ({}) - the device was NOT accepted.",
                    origin, code, resultName));
                return;
            }

            Log(std::format("{}: slSetD3DDevice returned {} ({}). Streamline now knows the device BEFORE the game "
                            "creates its command queues, which is the ordering the reference run has and the "
                            "swapchain-time hand-over could never reach.", origin, code, resultName));

            DlssG::OnStreamlineDeviceSet();
        }

        HRESULT STDMETHODCALLTYPE DeviceFactoryCreateDevice_Detour(
            ID3D12DeviceFactory* self, IUnknown* adapter, D3D_FEATURE_LEVEL featureLevel,
            REFIID riid, void** ppvDevice)
        {
            EnsureStreamlineReady("ID3D12DeviceFactory::CreateDevice");

            const HRESULT hr = deviceFactoryCreateDevice.original<CreateDeviceFn>()(
                self, adapter, featureLevel, riid, ppvDevice);

            if (SUCCEEDED(hr) && ppvDevice && *ppvDevice) {
                if (RecordAndAskToLog("wrapper!ID3D12DeviceFactory::CreateDevice")) {
                    Log(std::format("ID3D12DeviceFactory::CreateDevice(featureLevel 0x{:04X}, riid {}) -> device "
                                    "0x{:016x}. This is the Agility SDK route; D3D12CreateDevice is never called on "
                                    "this build.", static_cast<uint32_t>(featureLevel), DescribeIid(riid),
                        reinterpret_cast<uintptr_t>(*ppvDevice)));
                }
                AnnounceDeviceToStreamline(*ppvDevice, "ID3D12DeviceFactory::CreateDevice");
            }

            return hr;
        }

        // Shared by both routes into the device factory: the game may ask D3D12GetInterface
        // for one directly, or - as this build does - go through ID3D12SDKConfiguration1.
        void HookDeviceFactory(void* factory)
        {
            if (!factory || deviceFactoryHooked.exchange(true))
                return;

            try {
                auto vmt = safetyhook::VmtHook::create(factory);
                if (!vmt) {
                    Log("the ID3D12DeviceFactory vtable could not be cloned; the device will only reach Streamline "
                        "at swapchain creation.");
                    deviceFactoryHooked.store(false);
                    return;
                }
                deviceFactoryVmt = std::move(*vmt);

                auto hook = deviceFactoryVmt.hook_method(
                    DeviceFactoryCreateDeviceIndex, reinterpret_cast<void*>(&DeviceFactoryCreateDevice_Detour));
                if (!hook) {
                    Log("ID3D12DeviceFactory::CreateDevice could not be hooked.");
                    deviceFactoryVmt.reset();
                    deviceFactoryHooked.store(false);
                    return;
                }
                deviceFactoryCreateDevice = std::move(*hook);

                Log(std::format("ID3D12DeviceFactory 0x{:016x} hooked (CreateDevice, vtable index {}). The device will "
                                "be announced to Streamline the moment it is created.",
                    reinterpret_cast<uintptr_t>(factory), DeviceFactoryCreateDeviceIndex));
            }
            catch (...) {
                Log("hooking ID3D12DeviceFactory raised an exception; it is handed back untouched.");
                deviceFactoryHooked.store(false);
            }
        }

        using CreateDeviceFactoryFn = HRESULT (STDMETHODCALLTYPE*)(
            ID3D12SDKConfiguration1*, UINT, LPCSTR, REFIID, void**);

        safetyhook::VmtHook sdkConfigVmt{};
        safetyhook::VmHook  sdkConfigCreateDeviceFactory{};
        std::atomic<bool>   sdkConfigHooked{ false };

        HRESULT STDMETHODCALLTYPE SdkConfigCreateDeviceFactory_Detour(
            ID3D12SDKConfiguration1* self, UINT sdkVersion, LPCSTR sdkPath, REFIID riid, void** ppvFactory)
        {
            const HRESULT hr = sdkConfigCreateDeviceFactory.original<CreateDeviceFactoryFn>()(
                self, sdkVersion, sdkPath, riid, ppvFactory);

            if (SUCCEEDED(hr) && ppvFactory && *ppvFactory) {
                Log(std::format("ID3D12SDKConfiguration1::CreateDeviceFactory(SDKVersion {}, path \"{}\", riid {}) -> "
                                "0x{:016x}. THIS is how this build reaches its device factory.",
                    sdkVersion, sdkPath ? sdkPath : "(null)", DescribeIid(riid),
                    reinterpret_cast<uintptr_t>(*ppvFactory)));
                HookDeviceFactory(*ppvFactory);
            }

            return hr;
        }

        HRESULT WINAPI D3D12GetInterface_Hook(REFCLSID rclsid, REFIID riid, void** ppvDebug)
        {
            // The REAL d3d12.dll, never the interposer: it does not export this function, and
            // asking ResolveWrapperTarget for it would trip DisableRedirect and switch the
            // whole redirection off for the session.
            void* raw = ResolveSystemTarget(targetD3D12GetInterface, "D3D12GetInterface", KindD3D12);
            if (!raw)
                return E_FAIL;

            HRESULT hr = E_FAIL;
            try {
                hr = reinterpret_cast<HRESULT (WINAPI*)(REFCLSID, REFIID, void**)>(raw)(rclsid, riid, ppvDebug);
            }
            catch (...) {
                Log("D3D12GetInterface raised a C++ exception; the call is reported as failed.");
                return E_FAIL;
            }

            if (FAILED(hr) || !ppvDebug || !*ppvDebug)
                return hr;

            // Logged for every CLSID, once each: the last run proved that guessing which one
            // the game asks for is how an hour gets spent. The line names what came through.
            if (RecordAndAskToLog(std::format("D3D12GetInterface!{}", DescribeIid(riid)))) {
                Log(std::format("D3D12GetInterface(riid {}) -> 0x{:016x}.",
                    DescribeIid(riid), reinterpret_cast<uintptr_t>(*ppvDebug)));
            }

            // The direct route: some builds ask for the device factory here.
            if (riid == __uuidof(ID3D12DeviceFactory)) {
                HookDeviceFactory(*ppvDebug);
                return hr;
            }

            // The route this build takes: it asks for the SDK configuration and creates the
            // device factory from it. ID3D12SDKConfiguration (without the 1) has no
            // CreateDeviceFactory, so the QueryInterface below is what decides whether index 4
            // exists at all - hooking it blindly would write past the end of that vtable.
            if (riid == __uuidof(ID3D12SDKConfiguration) || riid == __uuidof(ID3D12SDKConfiguration1)) {
                if (sdkConfigHooked.exchange(true))
                    return hr;

                ID3D12SDKConfiguration1* config1 = nullptr;
                auto* unknown = static_cast<IUnknown*>(*ppvDebug);
                if (FAILED(unknown->QueryInterface(IID_PPV_ARGS(&config1))) || !config1) {
                    Log("D3D12GetInterface returned an ID3D12SDKConfiguration without the "
                        "ID3D12SDKConfiguration1 interface - it has no CreateDeviceFactory and is left alone.");
                    sdkConfigHooked.store(false);
                    return hr;
                }
                config1->Release();     // identity only; no reference is kept

                try {
                    auto vmt = safetyhook::VmtHook::create(*ppvDebug);
                    if (!vmt) {
                        Log("the ID3D12SDKConfiguration1 vtable could not be cloned.");
                        sdkConfigHooked.store(false);
                        return hr;
                    }
                    sdkConfigVmt = std::move(*vmt);

                    auto hook = sdkConfigVmt.hook_method(
                        SdkConfigCreateDeviceFactoryIndex,
                        reinterpret_cast<void*>(&SdkConfigCreateDeviceFactory_Detour));
                    if (!hook) {
                        Log("ID3D12SDKConfiguration1::CreateDeviceFactory could not be hooked.");
                        sdkConfigVmt.reset();
                        sdkConfigHooked.store(false);
                        return hr;
                    }
                    sdkConfigCreateDeviceFactory = std::move(*hook);

                    Log(std::format("ID3D12SDKConfiguration1 0x{:016x} hooked (CreateDeviceFactory, vtable index {}). "
                                    "The device factory it hands out will be wrapped in turn.",
                        reinterpret_cast<uintptr_t>(*ppvDebug), SdkConfigCreateDeviceFactoryIndex));
                }
                catch (...) {
                    Log("hooking ID3D12SDKConfiguration1 raised an exception; it is handed back untouched.");
                    sdkConfigHooked.store(false);
                }
            }

            return hr;
        }

        // _ReturnAddress() has to be taken HERE, in the frame the caller actually returns to -
        // one level deeper it would only ever name this module. It is the only way to tell a
        // factory call made by the game apart from one made by Streamline.
        HRESULT WINAPI CreateDXGIFactory_Hook(REFIID riid, void** ppFactory)
        {
            const void* caller = _ReturnAddress();
            return CreateFactoryCommon("CreateDXGIFactory", targetCreateDXGIFactory, 0, false, riid, ppFactory, caller);
        }

        HRESULT WINAPI CreateDXGIFactory1_Hook(REFIID riid, void** ppFactory)
        {
            const void* caller = _ReturnAddress();
            return CreateFactoryCommon("CreateDXGIFactory1", targetCreateDXGIFactory1, 0, false, riid, ppFactory, caller);
        }

        HRESULT WINAPI CreateDXGIFactory2_Hook(UINT flags, REFIID riid, void** ppFactory)
        {
            const void* caller = _ReturnAddress();
            return CreateFactoryCommon("CreateDXGIFactory2", targetCreateDXGIFactory2, flags, true, riid, ppFactory, caller);
        }

        //
        // ------------------------------------------------------ NGX EvaluateFeature detour
        //
        // P4. The game resolves NVSDK_NGX_D3D12_EvaluateFeature out of _nvngx.dll through
        // GetProcAddress at about +11.6 s, so the detour that is already in place for the
        // DXGI/D3D12 entry points serves this one too - no second hooking mechanism.
        //
        // The wrapper is deliberately as thin as it can be: it hands the command list and
        // the parameter object to DlssG (which reads and never writes) and then forwards
        // to the original with the untouched arguments and returns its untouched result.
        // Whatever DlssG does or fails to do, the upscaler behaves exactly as before.
        //
        // NVSDK_CONV is __cdecl, which on x64 is the one and only calling convention, so the
        // signature below is ABI identical to the header declaration without needing the NGX
        // headers here. NVSDK_NGX_Result is an int-sized enum; 0xBAD00000 is
        // NVSDK_NGX_Result_Fail and is only ever returned if the original went missing,
        // which cannot happen because it is stored before the wrapper is ever handed out.
        //
        using PFN_NgxEvaluateFeature = unsigned int (__cdecl*)(void*, const void*, const void*, void*);

        // The three entry points the [Upscaler] package needs on top of EvaluateFeature.
        // Same reasoning as above: NVSDK_CONV is __cdecl and every argument is a pointer or
        // an int-sized enum, so these signatures are ABI identical to the header ones
        // without dragging the NGX headers into this translation unit.
        using PFN_NgxGetParameters   = unsigned int (__cdecl*)(void**);
        using PFN_NgxCreateFeature   = unsigned int (__cdecl*)(void*, unsigned int, void*, void**);

        std::atomic<void*> ngxEvaluateOriginal { nullptr };
        std::atomic<void*> ngxEvaluateOriginalC{ nullptr };
        std::atomic<void*> ngxAllocateParametersOriginal  { nullptr };
        std::atomic<void*> ngxCapabilityParametersOriginal{ nullptr };
        std::atomic<void*> ngxGetParametersOriginal       { nullptr };
        std::atomic<void*> ngxCreateFeatureOriginal       { nullptr };

        constexpr unsigned int NgxResultFail = 0xBAD00000u;
        constexpr unsigned int NgxResultSuccess = 1u;

        // The three parameter factories differ only in which original they forward to and in
        // the name the log gets; the wrapper body is identical, so it lives here once.
        unsigned int NgxParametersCommon(std::atomic<void*>& slot, const char* name, void** outParameters)
        {
            const auto original = reinterpret_cast<PFN_NgxGetParameters>(slot.load(std::memory_order_acquire));
            if (!original) return NgxResultFail;

            const unsigned int result = original(outParameters);

            // Only a successful call has produced an object to work on, and only the object
            // itself is touched - the result is forwarded exactly as it came back.
            if (result == NgxResultSuccess && outParameters && *outParameters)
                DlssUpgrade::OnParametersCreated(*outParameters, name);

            return result;
        }

        unsigned int __cdecl NgxAllocateParameters_Hook(void** outParameters)
        {
            return NgxParametersCommon(ngxAllocateParametersOriginal,
                                       "NVSDK_NGX_D3D12_AllocateParameters", outParameters);
        }

        unsigned int __cdecl NgxGetCapabilityParameters_Hook(void** outParameters)
        {
            return NgxParametersCommon(ngxCapabilityParametersOriginal,
                                       "NVSDK_NGX_D3D12_GetCapabilityParameters", outParameters);
        }

        unsigned int __cdecl NgxGetParameters_Hook(void** outParameters)
        {
            return NgxParametersCommon(ngxGetParametersOriginal,
                                       "NVSDK_NGX_D3D12_GetParameters", outParameters);
        }

        // The only place the render presets are ever read, and the last moment at which the
        // quality mode can still be corrected to match the resolution the engine rendered at.
        unsigned int __cdecl NgxCreateFeature_Hook(void* commandList, unsigned int featureId,
                                                   void* parameters, void** outHandle)
        {
            DlssUpgrade::OnCreateFeature(parameters);

            const auto original = reinterpret_cast<PFN_NgxCreateFeature>(
                ngxCreateFeatureOriginal.load(std::memory_order_acquire));
            if (!original) return NgxResultFail;

            return original(commandList, featureId, parameters, outHandle);
        }

        unsigned int __cdecl NgxEvaluateFeature_Hook(void* commandList, const void* featureHandle,
                                                     const void* parameters, void* callback)
        {
            DlssG::OnEvaluateFeature(commandList, parameters);
            DlssUpgrade::OnEvaluateFeature(const_cast<void*>(parameters));

            const auto original = reinterpret_cast<PFN_NgxEvaluateFeature>(
                ngxEvaluateOriginal.load(std::memory_order_acquire));
            if (!original) return NgxResultFail;

            const unsigned int result = original(commandList, featureHandle, parameters, callback);

            // The HUDLessColor tag belongs here and nowhere else: only now has the upscaling
            // pass been recorded into the command list, so only now does the NGX "Output"
            // resource stand for this frame's image. The call is a no-op unless
            // [DLSSG] TagHudLess and HudLessAfterEvaluate are both on.
            DlssG::OnEvaluateFeatureDone();

            return result;
        }

        unsigned int __cdecl NgxEvaluateFeature_C_Hook(void* commandList, const void* featureHandle,
                                                       const void* parameters, void* callback)
        {
            DlssG::OnEvaluateFeature(commandList, parameters);
            DlssUpgrade::OnEvaluateFeature(const_cast<void*>(parameters));

            const auto original = reinterpret_cast<PFN_NgxEvaluateFeature>(
                ngxEvaluateOriginalC.load(std::memory_order_acquire));
            if (!original) return NgxResultFail;

            const unsigned int result = original(commandList, featureHandle, parameters, callback);
            DlssG::OnEvaluateFeatureDone();
            return result;
        }

        // Returns our wrapper for the NGX entry points we take over and remembers the
        // original the caller would have received. Everything else is passed through.
        //
        // Two independent consumers, each with its own arming: DlssG needs EvaluateFeature
        // for the frame-generation payload, DlssUpgrade needs the parameter factories and
        // CreateFeature for the quality and preset overrides. A name is only taken over when
        // the consumer that wants it is actually armed, so a build with one of the two
        // switched off hands out exactly the original addresses for the other's entry points.
        void* NgxRedirectionFor(const char* name, FARPROC original)
        {
            if (!original) return nullptr;

            const bool wantEvaluate = DlssG::Armed() || DlssUpgrade::Armed();
            const bool wantUpgrade  = DlssUpgrade::Armed();

            std::atomic<void*>* slot = nullptr;
            void*               hook = nullptr;

            if (wantEvaluate && strcmp(name, "NVSDK_NGX_D3D12_EvaluateFeature") == 0) {
                slot = &ngxEvaluateOriginal;
                hook = reinterpret_cast<void*>(&NgxEvaluateFeature_Hook);
            }
            else if (wantEvaluate && strcmp(name, "NVSDK_NGX_D3D12_EvaluateFeature_C") == 0) {
                slot = &ngxEvaluateOriginalC;
                hook = reinterpret_cast<void*>(&NgxEvaluateFeature_C_Hook);
            }
            else if (wantUpgrade && strcmp(name, "NVSDK_NGX_D3D12_AllocateParameters") == 0) {
                slot = &ngxAllocateParametersOriginal;
                hook = reinterpret_cast<void*>(&NgxAllocateParameters_Hook);
            }
            else if (wantUpgrade && strcmp(name, "NVSDK_NGX_D3D12_GetCapabilityParameters") == 0) {
                slot = &ngxCapabilityParametersOriginal;
                hook = reinterpret_cast<void*>(&NgxGetCapabilityParameters_Hook);
            }
            else if (wantUpgrade && strcmp(name, "NVSDK_NGX_D3D12_GetParameters") == 0) {
                slot = &ngxGetParametersOriginal;
                hook = reinterpret_cast<void*>(&NgxGetParameters_Hook);
            }
            else if (wantUpgrade && strcmp(name, "NVSDK_NGX_D3D12_CreateFeature") == 0) {
                slot = &ngxCreateFeatureOriginal;
                hook = reinterpret_cast<void*>(&NgxCreateFeature_Hook);
            }
            else {
                return nullptr;
            }

            // The original is published BEFORE the wrapper address leaves this function, so
            // a call arriving immediately after always finds something to forward to.
            void* expected = nullptr;
            slot->compare_exchange_strong(expected, reinterpret_cast<void*>(original),
                                          std::memory_order_release, std::memory_order_acquire);
            return hook;
        }

        // Maps a requested name onto our replacement. Returns nullptr when the name is not
        // one we take over. `kind` is the classification of the module being queried.
        //
        // `sourceOut`, when given, receives a human readable origin of the replacement. The
        // observation mode uses it to describe what mode 2 WOULD do without doing it: the
        // function has no side effects beyond an ordinary GetProcAddress on the interposer.
        //
        // `ensure` is set only on the live path: the two directly forwarded functions have no
        // wrapper of ours, so the interposer has to be loaded at THIS moment or there is
        // nothing to hand over. The observation summary passes false and stays side-effect free.
        void* RedirectionFor(uint8_t kind, const char* name, std::string* sourceOut = nullptr, bool ensure = false)
        {
            const auto wrapper = [&](void* address, const char* label) {
                if (sourceOut) *sourceOut = label;
                return address;
            };

            if (kind == KindD3D12) {
                if (strcmp(name, "D3D12CreateDevice") == 0)
                    return wrapper(reinterpret_cast<void*>(&D3D12CreateDevice_Hook),
                                   "our D3D12CreateDevice_Hook (forwards to sl.interposer.dll!D3D12CreateDevice)");

                // The Agility SDK route. Unlike everything else here this does NOT go through
                // the interposer - sl.interposer.dll does not export it, and the point is to
                // reach the game's own device factory and wrap it.
                if (strcmp(name, "D3D12GetInterface") == 0)
                    return wrapper(reinterpret_cast<void*>(&D3D12GetInterface_Hook),
                                   "our D3D12GetInterface_Hook (forwards to the real d3d12.dll and wraps "
                                   "ID3D12DeviceFactory so the device reaches Streamline when it is created)");

                if (strcmp(name, "D3D12GetDebugInterface") == 0 || strcmp(name, "D3D12EnableExperimentalFeatures") == 0) {
                    if (ensure) EnsureStreamlineReady(name);
                    void* address = FromInterposer(name);   // no wrapper needed, hand it over directly
                    if (sourceOut) {
                        *sourceOut = address ? std::format("sl.interposer.dll!{} directly", name)
                                             : std::format("sl.interposer.dll!{} MISSING - nothing would be replaced", name);
                    }
                    return address;
                }

                return nullptr;
            }

            if (kind == KindDxgi) {
                if (strcmp(name, "CreateDXGIFactory") == 0)
                    return wrapper(reinterpret_cast<void*>(&CreateDXGIFactory_Hook),
                                   "our CreateDXGIFactory_Hook (forwards to sl.interposer.dll!CreateDXGIFactory)");
                if (strcmp(name, "CreateDXGIFactory1") == 0)
                    return wrapper(reinterpret_cast<void*>(&CreateDXGIFactory1_Hook),
                                   "our CreateDXGIFactory1_Hook (forwards to sl.interposer.dll!CreateDXGIFactory1)");
                if (strcmp(name, "CreateDXGIFactory2") == 0)
                    return wrapper(reinterpret_cast<void*>(&CreateDXGIFactory2_Hook),
                                   "our CreateDXGIFactory2_Hook (forwards to sl.interposer.dll!CreateDXGIFactory2)");
            }

            return nullptr;
        }

        //
        // ------------------------------------------------- "what mode 2 would have done"
        //

        // Every call that the redirection mode would have replaced, recorded while it is off.
        // Resolving the replacement address is deferred to the summary: sl.interposer.dll is
        // usually not loaded yet when the first calls come in, so asking it later gives the
        // honest answer.
        struct PlannedRedirect
        {
            std::string origin;     // "GetProcAddress" or "static import"
            std::string module;
            std::string function;
            uintptr_t   original = 0;
            uint8_t     kind = KindOther;
            uint64_t    hits = 0;
        };

        // Name-only test, deliberately free of any interposer lookup, so the observation mode
        // can answer "would mode 2 touch this?" without loading or calling into anything.
        bool WouldRedirect(uint8_t kind, const char* name)
        {
            if (!name || (kind != KindDxgi && kind != KindD3D12)) return false;

            const bool d3d12Name = (strncmp(name, "D3D12", 5) == 0);
            if (d3d12Name != (kind == KindD3D12)) return false;

            for (const char* candidate : RedirectedNames)
                if (strcmp(candidate, name) == 0) return true;

            return false;
        }

        std::mutex                   plannedMutex;
        std::vector<PlannedRedirect> plannedRedirects;

        void NotePlannedRedirect(const char* origin, const std::string& module, const std::string& function,
                                 const void* original, uint8_t kind)
        {
            std::lock_guard<std::mutex> lock(plannedMutex);

            for (PlannedRedirect& entry : plannedRedirects) {
                if (entry.origin == origin && entry.module == module && entry.function == function) {
                    ++entry.hits;
                    return;
                }
            }

            if (plannedRedirects.size() >= MaxDistinctEntries) return;

            plannedRedirects.push_back(PlannedRedirect{
                origin, module, function, reinterpret_cast<uintptr_t>(original), kind, 1 });
        }

        //
        // ------------------------------------------------------------- the loader detours
        //

        FARPROC WINAPI GetProcAddress_Detour(HMODULE module, LPCSTR procName)
        {
            const FARPROC original = OrigGetProcAddress ? OrigGetProcAddress(module, procName)
                                                        : GetProcAddress(module, procName);

            // Cheapest possible rejection first: no module handle means nothing to classify.
            if (!module) return original;

            char moduleName[64]{};
            const uint8_t kind = ClassifyModule(module, moduleName);
            if (kind == KindOther) return original;

            // Ordinal imports arrive as MAKEINTRESOURCE, i.e. a small integer in the pointer.
            // This build asks for D3D12CreateDevice exactly that way, so an ordinal has to be
            // turned back into its name or the whole name-based logic below would miss it.
            const bool isOrdinal = (reinterpret_cast<uintptr_t>(procName) >> 16) == 0;
            const auto ordinal   = static_cast<uint16_t>(reinterpret_cast<uintptr_t>(procName) & 0xFFFF);

            // Owns the storage for a name that came from an ordinal; `effectiveName` points
            // either into it or straight at the caller's string.
            const std::string ordinalName = isOrdinal ? OrdinalName(module, ordinal) : std::string();
            const char* effectiveName = isOrdinal
                ? (ordinalName.empty() ? nullptr : ordinalName.c_str())
                : procName;

            const std::string function = isOrdinal
                ? (ordinalName.empty() ? std::format("#{} = <exported without a name>", ordinal)
                                       : std::format("#{} = {}", ordinal, ordinalName))
                : std::string(procName ? procName : "<null>");

            if (!firstInterceptLogged.load(std::memory_order_relaxed))
                NoteFirstIntercept(std::format("GetProcAddress({}, {})", moduleName, function));

            void* replacement = nullptr;
            if (effectiveName && kind == KindNgx) {
                // Deliberately independent of redirectArmed/redirectDisabled: the NGX detour
                // has its own arming (DlssG::Armed) and its own emergency brake, and a DXGI
                // problem must not silently take the frame data collection down with it.
                replacement = NgxRedirectionFor(effectiveName, original);
            }
            else if (effectiveName) {
                const bool live = redirectArmed.load(std::memory_order_relaxed)
                               && !redirectDisabled.load(std::memory_order_relaxed);

                if (live)
                    replacement = RedirectionFor(kind, effectiveName, nullptr, true);
                else if (WouldRedirect(kind, effectiveName))
                    NotePlannedRedirect("GetProcAddress", moduleName, function, original, kind);
            }

            if (RecordAndAskToLog(std::format("GetProcAddress!{}!{}", moduleName, function))) {
                if (replacement) {
                    Log(std::format("REDIRECT GetProcAddress({}, {}): original 0x{:016x} -> replacement 0x{:016x}",
                        moduleName, function, reinterpret_cast<uintptr_t>(original),
                        reinterpret_cast<uintptr_t>(replacement)));
                }
                else {
                    Log(std::format("GetProcAddress({}, {}) -> 0x{:016x}{}",
                        moduleName, function, reinterpret_cast<uintptr_t>(original),
                        original ? "" : "   (NOT FOUND)"));
                }
            }

            return replacement ? reinterpret_cast<FARPROC>(replacement) : original;
        }

        void LogLibraryLoad(const char* api, const std::string& request, HMODULE result)
        {
            const std::string lower = ToLower(request);
            if (!NameLooksInteresting(lower)) return;

            if (!firstInterceptLogged.load(std::memory_order_relaxed))
                NoteFirstIntercept(std::format("{}({})", api, request));

            if (!RecordAndAskToLog(std::format("{}!{}", api, lower))) return;

            Log(std::format("{}(\"{}\") -> 0x{:016x}{}", api, request,
                reinterpret_cast<uintptr_t>(result), result ? "" : "   (FAILED)"));
        }

        // Defined next to InstallLoaderHooks; declared here because the detours below are
        // what notices that the NGX core has arrived.
        void ExtendLoaderHooksTo(HMODULE module, const char* label);

        // Where the DLL override actually lands. The game itself never loads
        // nvngx_dlss.dll - it loads the driver's _nvngx.dll and lets NGX pull the snippet in
        // from its search paths - so the moment the NGX core becomes resident its import
        // table gets the same four detours the executable already has. Without that step the
        // snippet load happens entirely inside a module we do not observe.
        void NoteLoadedModule(const std::wstring& request, HMODULE result)
        {
            if (!result) return;

            DlssUpgrade::OnLibraryLoaded(request.c_str(), result);

            // Once the detours live in a third party module they are entered from C code
            // that has no idea what a C++ exception is, so nothing may escape from here.
            try {
                const std::string lower = ToLower(WideToUtf8(request.c_str()));
                const size_t slash = lower.find_last_of("\\/");
                const std::string file = (slash == std::string::npos) ? lower : lower.substr(slash + 1);

                if (file == "_nvngx.dll" || file == "nvngx.dll")
                    ExtendLoaderHooksTo(result, file.c_str());
            }
            catch (...) {
            }
        }

        // The redirection has to happen BEFORE the call is forwarded, which is the one place
        // in this module where a detour does more than observe. It is name driven and only
        // ever answers nvngx_dlss.dll; anything else keeps the caller's own path.
        HMODULE WINAPI LoadLibraryW_Detour(LPCWSTR fileName)
        {
            const wchar_t* effective = DlssUpgrade::RedirectLibraryLoad(fileName);
            const HMODULE result = OrigLoadLibraryW(effective ? effective : fileName);
            LogLibraryLoad("LoadLibraryW", WideToUtf8(fileName), result);
            NoteLoadedModule(effective ? effective : (fileName ? fileName : L""), result);
            return result;
        }

        // The ANSI pair is observation only. NGX and Unreal both load by wide path, so
        // redirecting here would be untested code on a path that never runs - but if it ever
        // does run, the log says so instead of silently doing nothing.
        std::atomic<bool> ansiDlssLoadLogged{ false };

        void NoteAnsiLoad(const char* api, const char* fileName)
        {
            if (!fileName || ansiDlssLoadLogged.load(std::memory_order_relaxed)) return;

            const std::string lower = ToLower(fileName);
            if (lower.find("nvngx_dlss.dll") == std::string::npos) return;
            if (ansiDlssLoadLogged.exchange(true)) return;

            Log(std::format("NOTE: nvngx_dlss.dll was requested through {}(\"{}\"). The DLL override only answers the "
                            "wide-character loader entry points, so this load was NOT redirected.", api, fileName));
        }

        HMODULE WINAPI LoadLibraryA_Detour(LPCSTR fileName)
        {
            const HMODULE result = OrigLoadLibraryA(fileName);
            LogLibraryLoad("LoadLibraryA", fileName ? fileName : "<null>", result);
            NoteAnsiLoad("LoadLibraryA", fileName);
            return result;
        }

        HMODULE WINAPI LoadLibraryExW_Detour(LPCWSTR fileName, HANDLE file, DWORD flags)
        {
            const wchar_t* effective = DlssUpgrade::RedirectLibraryLoad(fileName);
            const HMODULE result = OrigLoadLibraryExW(effective ? effective : fileName, file, flags);
            LogLibraryLoad("LoadLibraryExW", WideToUtf8(fileName), result);
            NoteLoadedModule(effective ? effective : (fileName ? fileName : L""), result);
            return result;
        }

        HMODULE WINAPI LoadLibraryExA_Detour(LPCSTR fileName, HANDLE file, DWORD flags)
        {
            const HMODULE result = OrigLoadLibraryExA(fileName, file, flags);
            LogLibraryLoad("LoadLibraryExA", fileName ? fileName : "<null>", result);
            NoteAnsiLoad("LoadLibraryExA", fileName);
            return result;
        }

        //
        // ------------------------------------------------------------ import table survey
        //

        struct ImportRecord
        {
            std::string descriptor;   // the DLL name as written in the import descriptor
            std::string function;
            void**      slot = nullptr;
            bool        ordinal = false;
        };

        std::vector<ImportRecord> graphicsImports;   // static imports from dxgi/d3d12
        // Where the loader functions really come from. On modern Windows an executable may
        // import them from an API set DLL instead of KERNEL32.dll, and Hook::HookIATByName
        // matches the descriptor name, so we pass the name that is actually in the table
        // (with a search across all descriptors as a fallback).
        std::unordered_map<std::string, std::string> loaderImportModule;   // function -> descriptor
        size_t getProcAddressImportCount = 0;

        bool IsLoaderFunction(std::string_view name)
        {
            return name == "GetProcAddress" || name == "LoadLibraryW" || name == "LoadLibraryA"
                || name == "LoadLibraryExW" || name == "LoadLibraryExA";
        }

        void SurveyDelayImports(uint8_t* base, const IMAGE_NT_HEADERS64* nt);

        void SurveyImports()
        {
            auto* base = reinterpret_cast<uint8_t*>(ExeModule);
            const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
            if (!base || dos->e_magic != IMAGE_DOS_SIGNATURE) {
                Log("import survey: the main module has no valid DOS header - skipped.");
                return;
            }

            const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
            if (nt->Signature != IMAGE_NT_SIGNATURE) {
                Log("import survey: the main module has no valid NT header - skipped.");
                return;
            }

            const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
            if (dir.VirtualAddress == 0 || dir.Size == 0) {
                Log("import survey: the executable has NO import directory at all.");
                return;
            }

            const auto* imports = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress);

            size_t descriptors = 0;
            size_t boundDescriptors = 0;
            std::vector<std::string> graphicsDescriptors;

            for (size_t i = 0; imports[i].Name != 0; ++i) {
                ++descriptors;

                const char* rawName = reinterpret_cast<const char*>(base + imports[i].Name);
                const std::string descriptorName(rawName);
                const std::string lowerDescriptor = ToLower(descriptorName);
                const bool graphics = (lowerDescriptor.find("dxgi") != std::string::npos)
                                   || (lowerDescriptor.find("d3d12") != std::string::npos);

                if (graphics) graphicsDescriptors.push_back(descriptorName);

                // OriginalFirstThunk (= Characteristics) is the name table. If it is zero the
                // image is bound and the names have to be read from FirstThunk instead;
                // Hook::HookIATByName does the same fallback.
                const DWORD nameTableRva = imports[i].OriginalFirstThunk ? imports[i].OriginalFirstThunk
                                                                        : imports[i].FirstThunk;
                if (imports[i].OriginalFirstThunk == 0) ++boundDescriptors;

                const auto* nameThunk = reinterpret_cast<const IMAGE_THUNK_DATA64*>(base + nameTableRva);
                auto* addressThunk = reinterpret_cast<void**>(base + imports[i].FirstThunk);

                for (size_t t = 0; nameThunk[t].u1.AddressOfData != 0; ++t) {
                    ImportRecord record;
                    record.descriptor = descriptorName;
                    record.slot = &addressThunk[t];

                    if (IMAGE_SNAP_BY_ORDINAL64(nameThunk[t].u1.Ordinal)) {
                        record.ordinal = true;
                        record.function = std::format("#{}", static_cast<unsigned>(IMAGE_ORDINAL64(nameThunk[t].u1.Ordinal)));
                    }
                    else {
                        const auto* byName = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + nameThunk[t].u1.AddressOfData);
                        record.function = reinterpret_cast<const char*>(byName->Name);
                    }

                    if (graphics) {
                        Log(std::format("static import: {}!{} at IAT 0x{:016x} (currently 0x{:016x})",
                            record.descriptor, record.function,
                            reinterpret_cast<uintptr_t>(record.slot),
                            reinterpret_cast<uintptr_t>(*record.slot)));
                        Log(std::format("     the slot points into {}", DescribeAddressOwner(*record.slot)));
                        graphicsImports.push_back(record);

                        // Observation only: note what mode 2 would put here instead. Nothing
                        // is written to the slot - that happens in ArmRedirection().
                        const uint8_t kind = ClassifyName(lowerDescriptor);
                        if (!record.ordinal && WouldRedirect(kind, record.function.c_str()))
                            NotePlannedRedirect("static import", record.descriptor, record.function, *record.slot, kind);
                    }

                    if (!record.ordinal) {
                        if (record.function == "GetProcAddress") ++getProcAddressImportCount;
                        if (IsLoaderFunction(record.function)) {
                            loaderImportModule.emplace(record.function, record.descriptor);
                            Log(std::format("loader import: {}!{:<15} at IAT 0x{:016x} (currently 0x{:016x})",
                                record.descriptor, record.function,
                                reinterpret_cast<uintptr_t>(record.slot),
                                reinterpret_cast<uintptr_t>(*record.slot)));
                            Log(std::format("     the slot points into {}", DescribeAddressOwner(*record.slot)));
                        }
                    }
                }
            }

            Log(std::format("import survey: {} descriptors, {} of them bound (no separate name table; the names are then read from FirstThunk).",
                descriptors, boundDescriptors));

            if (graphicsDescriptors.empty()) {
                Log("import survey: the executable has NO static import from any dxgi*/d3d12* DLL.");
                Log("  => an IAT hook on CreateDXGIFactory*/D3D12CreateDevice alone would NEVER fire. The graphics");
                Log("     entry points have to be reached through the GetProcAddress detour instead.");
            }
            else {
                std::string list;
                for (const std::string& name : graphicsDescriptors) {
                    if (!list.empty()) list += ", ";
                    list += name;
                }
                Log(std::format("import survey: STATIC graphics imports found from: {} ({} functions).", list, graphicsImports.size()));
                Log("  => the IAT route is viable for exactly those functions; everything else still needs GetProcAddress.");
            }

            Log(std::format("import survey: GetProcAddress is imported {} time(s). The NativeDLSSG installer gates on exactly 1.",
                getProcAddressImportCount));

            for (const char* name : { "GetProcAddress", "LoadLibraryW", "LoadLibraryExW", "LoadLibraryA", "LoadLibraryExA" }) {
                if (loaderImportModule.find(name) == loaderImportModule.end())
                    Log(std::format("loader import: {:<15} NOT statically imported - the detour for it cannot be installed.", name));
            }

            SurveyDelayImports(base, nt);
        }

        // A delay-loaded DXGI/D3D12 would show up in neither the normal import walk nor the
        // module list at startup, so it has to be checked separately - otherwise "no static
        // import" would be an ambiguous answer. Note that the delay-load helper itself calls
        // LoadLibrary/GetProcAddress through the executable's IAT, so our detours would see
        // it anyway; this block only names it up front.
        void SurveyDelayImports(uint8_t* base, const IMAGE_NT_HEADERS64* nt)
        {
            const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT];
            if (dir.VirtualAddress == 0 || dir.Size == 0) {
                Log("delay imports: none (the executable has no delay import directory).");
                return;
            }

            const auto* delayed = reinterpret_cast<const IMAGE_DELAYLOAD_DESCRIPTOR*>(base + dir.VirtualAddress);

            size_t count = 0;
            size_t graphics = 0;
            for (size_t i = 0; delayed[i].DllNameRVA != 0; ++i) {
                ++count;
                const std::string name(reinterpret_cast<const char*>(base + delayed[i].DllNameRVA));
                const std::string lower = ToLower(name);
                if (lower.find("dxgi") == std::string::npos && lower.find("d3d12") == std::string::npos)
                    continue;

                ++graphics;
                Log(std::format("delay import: {} - resolved on first use through the delay-load helper "
                                "(which goes through LoadLibrary/GetProcAddress and is therefore visible to our detours).", name));
            }

            Log(std::format("delay imports: {} descriptors, {} of them graphics related.", count, graphics));
        }

        //
        // ------------------------------------------------------------------ installation
        //

        struct LoaderHook
        {
            const char* name;
            void*       detour;
            void**      originalSlot;
        };

        void InstallLoaderHooks()
        {
            const HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
            if (!kernel32) {
                Log("aborted: kernel32.dll is not loaded - that cannot happen, nothing is hooked.");
                return;
            }

            OrigGetProcAddress = reinterpret_cast<PFN_GetProcAddress>(GetProcAddress(kernel32, "GetProcAddress"));
            OrigLoadLibraryW   = reinterpret_cast<PFN_LoadLibraryW>(GetProcAddress(kernel32, "LoadLibraryW"));
            OrigLoadLibraryA   = reinterpret_cast<PFN_LoadLibraryA>(GetProcAddress(kernel32, "LoadLibraryA"));
            OrigLoadLibraryExW = reinterpret_cast<PFN_LoadLibraryExW>(GetProcAddress(kernel32, "LoadLibraryExW"));
            OrigLoadLibraryExA = reinterpret_cast<PFN_LoadLibraryExA>(GetProcAddress(kernel32, "LoadLibraryExA"));

            const LoaderHook hooks[] = {
                { "GetProcAddress", reinterpret_cast<void*>(&GetProcAddress_Detour), reinterpret_cast<void**>(&OrigGetProcAddress) },
                { "LoadLibraryW",   reinterpret_cast<void*>(&LoadLibraryW_Detour),   reinterpret_cast<void**>(&OrigLoadLibraryW) },
                { "LoadLibraryExW", reinterpret_cast<void*>(&LoadLibraryExW_Detour), reinterpret_cast<void**>(&OrigLoadLibraryExW) },
                { "LoadLibraryA",   reinterpret_cast<void*>(&LoadLibraryA_Detour),   reinterpret_cast<void**>(&OrigLoadLibraryA) },
                { "LoadLibraryExA", reinterpret_cast<void*>(&LoadLibraryExA_Detour), reinterpret_cast<void**>(&OrigLoadLibraryExA) },
            };

            size_t installed = 0;
            for (const LoaderHook& hook : hooks) {
                // What kernel32 exports right now. Only a fallback for the forwarding pointer:
                // the value the IAT slot really holds wins, because that is what the caller
                // would have jumped to.
                void* const exported = *hook.originalSlot;
                if (!exported)
                    Log(std::format("hook {:<15} note - kernel32 does not export it; only the IAT slot value can be used.", hook.name));

                // Preferred descriptor from the survey (KERNEL32.dll here, but it can just as
                // well be an api-ms-win-core-libraryloader-*.dll API set). nullptr means
                // "search every descriptor", which is the fallback below.
                const auto  it = loaderImportModule.find(hook.name);
                const char* preferred = (it != loaderImportModule.end()) ? it->second.c_str() : nullptr;

                void*       previous = nullptr;
                const char* matched  = nullptr;

                bool ok = preferred
                    ? Hook::HookIATByName(ExeModule, preferred, hook.name, hook.detour, &previous, &matched)
                    : false;

                if (!ok) {
                    // Second attempt across all descriptors. Catches both "the survey found no
                    // entry at all" and "the entry is not where the survey said it was".
                    ok = Hook::HookIATByName(ExeModule, nullptr, hook.name, hook.detour, &previous, &matched);
                    if (ok && preferred)
                        Log(std::format("hook {:<15} note - not found under {}, matched descriptor {} instead.",
                            hook.name, preferred, matched ? matched : "?"));
                }

                if (!ok) {
                    Log(std::format("hook {:<15} FAILED (reason: no import-by-name entry for it in ANY import descriptor of {}{}).",
                        hook.name, ExeName,
                        preferred ? std::format(", survey had said {}", preferred) : std::string(", survey found none either")));
                    continue;
                }

                ++installed;

                Log(std::format("hook {:<15} installed via IAT of {} (slot held 0x{:016x} -> detour 0x{:016x})",
                    hook.name, matched ? matched : "?",
                    reinterpret_cast<uintptr_t>(previous), reinterpret_cast<uintptr_t>(hook.detour)));
                Log(std::format("     the slot pointed into {}", DescribeAddressOwner(previous)));

                if (previous && exported && previous != exported) {
                    Log(std::format("     NOTE: that is NOT kernel32!{} (0x{:016x}, {}). Either the loader bound a "
                                    "forwarder or another module hooked the slot before us - forwarding to the slot value keeps that chain intact.",
                        hook.name, reinterpret_cast<uintptr_t>(exported), DescribeAddressOwner(exported)));
                }

                // THE forwarding pointer. Not GetProcAddress(): see above.
                if (previous) *hook.originalSlot = previous;
            }

            Log(std::format("{} of {} loader detours installed. They pass every call through unchanged and only log.",
                installed, std::size(hooks)));

            // The NGX core may already be resident when we get here (another mod, an OTA
            // updater, a previous graphics init). Loads it did before this point are gone,
            // but everything from now on is covered.
            for (const wchar_t* name : { L"_nvngx.dll", L"nvngx.dll" }) {
                if (const HMODULE module = GetModuleHandleW(name))
                    ExtendLoaderHooksTo(module, WideToUtf8(name).c_str());
            }
        }

        // The four LoadLibrary detours, installed into a SECOND module's import table.
        //
        // Only the loader functions, never GetProcAddress: the point of this is the DLL
        // override, and the NGX entry points the game itself resolves are already covered by
        // the executable's own detour. Forwarding stays on the Orig* pointers captured from
        // the executable - both chains end in the same kernel32 entry point, and using one
        // set of forwarding pointers keeps the two tables from disagreeing about it.
        std::mutex extendedMutex;
        std::vector<HMODULE> extendedModules;

        void ExtendLoaderHooksTo(HMODULE module, const char* label)
        {
            if (!module) return;

            {
                std::lock_guard<std::mutex> lock(extendedMutex);
                for (HMODULE known : extendedModules)
                    if (known == module) return;
                extendedModules.push_back(module);
            }

            const LoaderHook hooks[] = {
                { "LoadLibraryW",   reinterpret_cast<void*>(&LoadLibraryW_Detour),   nullptr },
                { "LoadLibraryExW", reinterpret_cast<void*>(&LoadLibraryExW_Detour), nullptr },
                { "LoadLibraryA",   reinterpret_cast<void*>(&LoadLibraryA_Detour),   nullptr },
                { "LoadLibraryExA", reinterpret_cast<void*>(&LoadLibraryExA_Detour), nullptr },
            };

            size_t installed = 0;
            for (const LoaderHook& hook : hooks) {
                void*       previous = nullptr;
                const char* matched  = nullptr;

                if (!Hook::HookIATByName(module, nullptr, hook.name, hook.detour, &previous, &matched))
                    continue;

                ++installed;
                Log(std::format("hook {:<15} extended into the IAT of {} (slot held 0x{:016x}, descriptor {})",
                    hook.name, label, reinterpret_cast<uintptr_t>(previous), matched ? matched : "?"));
            }

            if (installed == 0) {
                Log(std::format("{} imports none of the four LoadLibrary entry points by name - the DLL override "
                                "cannot see the loads it makes. nvngx_dlss.dll stays whatever NGX finds itself.", label));
            }
            else {
                Log(std::format("{} of 4 loader detours extended into {}. A nvngx_dlss.dll load from there is now "
                                "visible and can be answered with the upgraded copy.", installed, label));
            }
        }

        DWORD __stdcall SummaryThread(void*)
        {
            std::this_thread::sleep_for(std::chrono::seconds(SummarySeconds));

            std::vector<std::pair<std::string, uint64_t>> snapshot;
            uint64_t overflow = 0;
            uint64_t overflowDistinctCopy = 0;
            {
                std::lock_guard<std::mutex> lock(seenMutex);
                snapshot.assign(seenCounts.begin(), seenCounts.end());
                overflow = overflowHits;
                overflowDistinctCopy = overflowDistinct;
            }

            std::sort(snapshot.begin(), snapshot.end(),
                [](const auto& a, const auto& b) { return a.second > b.second; });

            Log(std::format("---- summary after {} s: {} distinct (module, function) combinations ----", SummarySeconds, snapshot.size()));
            for (const auto& [key, count] : snapshot)
                Log(std::format("  {:>8} x  {}", count, key));

            if (overflow > 0)
                Log(std::format("  plus {} calls on {} further combinations that exceeded the {}-entry cap.",
                    overflow, overflowDistinctCopy, MaxDistinctEntries));

            if (snapshot.empty()) {
                Log("  NOTHING was intercepted. Either the detours are not in the IAT, or the game reaches DXGI/D3D12");
                Log("  on a path that goes through neither GetProcAddress nor LoadLibrary* of the main executable");
                Log("  (static import, delay import, or a call made from a DLL rather than from the exe).");
            }

            Log(std::format("redirection state: armed = {}, disabled = {}, Streamline ready = {}, device handed to SL = {}.",
                redirectArmed.load() ? "yes" : "no",
                redirectDisabled.load() ? "YES" : "no",
                streamlineReady.load() ? "yes" : "no",
                // Streamline is asked, not our own bookkeeping: since the Agility SDK route
                // was found (Addendum 12) the device can also be handed over from swapchain
                // creation in swapchain.cpp, and this line read "no" while it had happened.
                Streamline::Device() ? "yes" : (deviceHandedToSl.load() ? "yes (ours)" : "no")));

            //
            // What mode 2 would have changed. Printed whenever the redirection is NOT live, so
            // the effect of RedirectGraphicsInit = true can be read off before switching it on.
            //
            if (!redirectArmed.load()) {
                std::vector<PlannedRedirect> plan;
                {
                    std::lock_guard<std::mutex> lock(plannedMutex);
                    plan = plannedRedirects;
                }

                Log(std::format("---- would redirect: {} call site(s) that RedirectGraphicsInit = true would replace ----", plan.size()));

                if (plan.empty()) {
                    Log("  none. Either nothing graphics related happened yet, or the game reaches DXGI/D3D12 on a");
                    Log("  path we do not see. Arming the redirection would change NOTHING - do not bother.");
                }

                const bool interposerLoaded = Streamline::InterposerModule() != nullptr;
                if (!interposerLoaded && !plan.empty()) {
                    Log("  NOTE: sl.interposer.dll is not loaded right now, so the replacement addresses below are the");
                    Log("  ones inside this ASI; where they would forward to can only be resolved once it is loaded.");
                }

                for (const PlannedRedirect& entry : plan) {
                    std::string source;
                    void* replacement = RedirectionFor(entry.kind, entry.function.c_str(), &source);

                    Log(std::format("  {:<14} {}!{}", entry.origin, entry.module, entry.function));
                    Log(std::format("        original    0x{:016x}  {}", entry.original, DescribeAddressOwner(reinterpret_cast<void*>(entry.original))));
                    Log(replacement
                        ? std::format("        replacement 0x{:016x}  {}  ({} time(s) so far)",
                            reinterpret_cast<uintptr_t>(replacement), source, entry.hits)
                        : std::format("        replacement NONE - {}  ({} time(s) so far)", source, entry.hits));
                }
            }

            return 0;
        }
    }

    void SetStateLogSink(const LogSink& log)
    {
        if (log && !stateSink) stateSink = log;
    }

    void Observe(const LogSink& log)
    {
        if (observeInstalled.exchange(true)) return;

        logSink = log;

        Log("P3a mode 1 (observation): finding out how this build reaches DXGI and D3D12. Nothing is changed;");
        Log("every hooked function forwards to the original and only writes log lines.");
        Log(std::format("main module: {} at 0x{:016x}", ExeName, reinterpret_cast<uintptr_t>(ExeModule)));

        try {
            SurveyImports();
            InstallLoaderHooks();
        }
        catch (...) {
            Log("!! the import survey or the hook installation raised an exception - observation is incomplete.");
        }

        Log("hooks installed. Compare this timestamp with the FIRST intercepted call below: if the first call is later,");
        Log("we were in place in time. Earlier graphics activity would mean the game beat us to it.");

        if (HANDLE thread = CreateThread(nullptr, 0, SummaryThread, nullptr, 0, nullptr))
            CloseHandle(thread);
        else
            Log("WARNING: the summary thread could not be started; the call counts will not be reported.");
    }

    void SetFactoryUpgradeMode(bool enabled)
    {
        factoryUpgradeMode.store(enabled, std::memory_order_release);
    }

    void SetSystemDxgiModule(void* module)
    {
        if (!module || module == ThisModule) return;

        systemDxgiOverride.store(reinterpret_cast<uintptr_t>(module), std::memory_order_release);

        // Not just the override: realDxgi is the fallback the wrappers reach for when nothing
        // else answered, and in proxy mode nothing else ever will.
        realDxgi.store(reinterpret_cast<uintptr_t>(module), std::memory_order_relaxed);
    }

    int RedirectionState()
    {
        if (redirectDisabled.load(std::memory_order_relaxed)) return 2;
        return redirectArmed.load(std::memory_order_acquire) ? 1 : 0;
    }

    const char* RedirectionStateText()
    {
        switch (RedirectionState()) {
        case 1:  return "armed";
        case 2:  return "switched off permanently by an earlier failure";
        default: return "not armed yet";
        }
    }

    bool FactoryCallIsFromStreamline(const void* returnAddress)
    {
        return Streamline::InitialisingOnThisThread() || CallerIsStreamline(returnAddress);
    }

    bool ProxyCreateFactory(int version, unsigned int flags, const void* riid, void** ppFactory, long* result,
                            const void* returnAddress)
    {
        if (!result || !riid) return false;

        // Not armed means "no Streamline in the chain", and the honest answer is to let the
        // caller forward to the system DLL rather than to build half a redirection here. Note
        // that this is a plain load and not a lock: the export can be entered from any game
        // thread at any moment, including while ArmRedirection is still running.
        if (!redirectArmed.load(std::memory_order_acquire) || redirectDisabled.load(std::memory_order_relaxed))
            return false;

        const IID& iid = *static_cast<const IID*>(riid);

        switch (version) {
        case 0:
            *result = CreateFactoryCommon("CreateDXGIFactory", targetCreateDXGIFactory, 0, false, iid, ppFactory,
                                          returnAddress);
            return true;
        case 1:
            *result = CreateFactoryCommon("CreateDXGIFactory1", targetCreateDXGIFactory1, 0, false, iid, ppFactory,
                                          returnAddress);
            return true;
        case 2:
            *result = CreateFactoryCommon("CreateDXGIFactory2", targetCreateDXGIFactory2, flags, true, iid, ppFactory,
                                          returnAddress);
            return true;
        default:
            return false;
        }
    }

    void ArmRedirection(const LogSink& log)
    {
        // Never reassigned once Observe() set it: the detours are live by then and call
        // Log() from the game's own threads, so overwriting the std::function would be a
        // data race for no benefit.
        if (!logSink) logSink = log;

        Log("P3a mode 2 (redirection): requested.");

        if (!observeInstalled.load()) {
            Log("NOT armed: mode 1 (ObserveGraphicsInit) is off, so there are no hooks to redirect through.");
            return;
        }

        // Deliberately NOT a precondition any more: "slInit has already succeeded". The game
        // creates its device around +1.5 s while slInit costs about 2 s, so waiting for the
        // init before arming would always arm too late. The init is lazy instead - the first
        // wrapper call performs it synchronously (EnsureStreamlineReady). All that has to be
        // true here is that there is an interposer to forward to at all.
        const bool interposerLoaded = Streamline::InterposerModule() != nullptr;
        if (!interposerLoaded && !Streamline::InterposerFilePresent()) {
            Log("NOT armed: sl.interposer.dll is neither loaded nor present in the NativeDLSSG_Streamline folder next");
            Log("to the ASI. There would be nothing to forward to.");
            return;
        }

        // Verify up front which of the six entry points the interposer can actually serve -
        // but only if it is already in the process. If it is not, this check is deferred to
        // the first wrapper call rather than triggering a two-second load right here.
        size_t available = 0;
        if (interposerLoaded) {
            for (const char* name : RedirectedNames) {
                void* address = FromInterposer(name);
                if (address) ++available;
                Log(std::format("  sl.interposer.dll!{:<32} {}", name,
                    address ? std::format("0x{:016x}", reinterpret_cast<uintptr_t>(address)) : "MISSING (this one will fall back to the real DLL)"));
            }

            if (available == 0) {
                Log("NOT armed: the interposer exports none of the six entry points. That is not a Streamline interposer.");
                DisableRedirect("no interposer exports at all");
                return;
            }
        }
        else {
            Log("  sl.interposer.dll is not loaded yet; the export check and the load happen on the first redirected");
            Log("  call (see the \"Streamline::EnsureInitialised\" line below, which also states what it cost).");
        }

        // Static imports, if the survey found any, are redirected right here - they are
        // resolved once by the loader and never pass through GetProcAddress again.
        size_t iatRedirects = 0;
        for (const ImportRecord& record : graphicsImports) {
            if (record.ordinal) continue;

            const std::string lowerDescriptor = ToLower(record.descriptor);
            const uint8_t kind = ClassifyName(lowerDescriptor);

            std::string source;
            void* replacement = RedirectionFor(kind, record.function.c_str(), &source);
            if (!replacement) continue;

            void*       original = nullptr;
            const char* matched  = nullptr;

            // Published before the slot is patched, so a call that arrives between the two
            // already finds the fallback target instead of an empty one. Not published when the
            // slot points at us: that is dxgi.dll proxy mode, where the loader resolved the
            // game's dxgi imports to our own exports, and forwarding there would recurse.
            if (WrapperTarget* wrapperSlot = WrapperSlotFor(record.function.c_str())) {
                if (AddressIsOurs(*record.slot)) {
                    Log(std::format("  static import {}!{}: the slot points into this module (dxgi.dll proxy mode) - "
                                    "not saving it as a fallback target, the system DLL is used instead.",
                        record.descriptor, record.function));
                }
                else {
                    wrapperSlot->iatOriginal.store(*record.slot, std::memory_order_release);
                }
            }

            bool ok = Hook::HookIATByName(ExeModule, record.descriptor.c_str(), record.function.c_str(),
                                          replacement, &original, &matched);
            if (!ok)
                ok = Hook::HookIATByName(ExeModule, nullptr, record.function.c_str(), replacement, &original, &matched);

            if (!ok) {
                Log(std::format("  static import {}!{}: FAILED (reason: no import-by-name entry found in any descriptor).",
                    record.descriptor, record.function));
                continue;
            }

            ++iatRedirects;
            Log(std::format("  static import {}!{}: installed via descriptor {} - 0x{:016x} -> 0x{:016x} ({})",
                record.descriptor, record.function, matched ? matched : "?",
                reinterpret_cast<uintptr_t>(original), reinterpret_cast<uintptr_t>(replacement), source));
            Log(std::format("        the slot had pointed into {}", DescribeAddressOwner(original)));
        }

        redirectArmed.store(true, std::memory_order_release);

        Log(std::format("ARMED. {}, {} static import(s) redirected.",
            interposerLoaded
                ? std::format("{} of {} entry points available from the interposer", available, std::size(RedirectedNames))
                : std::string("the interposer will be loaded on the first redirected call"),
            iatRedirects));
        Log("From now on GetProcAddress(dxgi.dll|d3d12.dll, <one of the six>) returns our replacement instead of the");
        Log("original - by name AND by ordinal, the ordinal is resolved through the export table of the module the");
        Log("game asked. Any unexpected failure switches this off permanently and falls back to pass-through.");
    }
}
