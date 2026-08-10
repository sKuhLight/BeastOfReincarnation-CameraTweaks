#include "stdafx.h"
#include "globals.h"
#include "config.h"
#include "diagnostics.h"

#define PSAPI_VERSION 2
#include <psapi.h>

#include <chrono>
#include <cmath>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include "SDK/Basic.hpp"
#include "SDK/Engine_classes.hpp"

#include "viewstate.h"
#include "streamline.h"
#include "gfxinit.h"
#include "swapchain.h"
#include "dlssg.h"
#include "dlssupgrade.h"

// Read-only diagnostics for the DLSS-G runtime port (docs/windgk_dlssg_investigation.md
// §6/§10). Nothing here changes engine behaviour; the only write is the console-variable
// sentinel probe, which restores the original value immediately. The one exception to
// "no hooks" is the opt-in camera object validation (P1b), which installs a mid-hook
// that exclusively reads - it modifies neither the object nor a single register.
namespace Diagnostics
{
    namespace
    {
        constexpr const char* TagModules = "[BoR][Modules]";
        constexpr const char* TagUE      = "[BoR][UE]";
        constexpr const char* TagDX12    = "[BoR][DX12]";
        constexpr const char* TagPattern = "[BoR][Pattern]";
        constexpr const char* TagPE      = "[BoR][PE]";
        constexpr const char* TagCamera  = "[BoR][Camera]";
        constexpr const char* TagPdata   = "[BoR][Pdata]";
        constexpr const char* TagInline  = "[BoR][Inline]";
        constexpr const char* TagViewSite = "[BoR][ViewSite]";
        constexpr const char* TagViewState = "[BoR][ViewState]";
        constexpr const char* TagStreamline = "[BoR][Streamline]";
        // Streamline's own log callback gets its own tag: those lines arrive on SL's
        // threads, keep arriving after the probe has finished, and have to be greppable
        // separately from our narration.
        constexpr const char* TagSlLog      = "[BoR][SL-log]";
        constexpr const char* TagGfxInit    = "[BoR][GfxInit]";
        // The SL runtime state watch runs for a minute after the first factory and reports on
        // its own thread; its own tag keeps those lines greppable apart from the hook narration.
        constexpr const char* TagSlState    = "[BoR][SLState]";
        // P4. What the NGX EvaluateFeature detour reads out of the game's DLSS parameters,
        // and what Streamline makes of it. Two tags, because the first answers "does the
        // renderer give us usable data" and the second "does DLSS-G accept it".
        constexpr const char* TagNgx        = "[BoR][NGX]";
        constexpr const char* TagDlssg      = "[BoR][DLSSG]";
        // P5. The factory and swapchain vtable hooks. Their own tag because the question they
        // answer - how many back buffers does the swapchain actually end up with - is the one
        // Addendum 6 stopped on, and it has to be greppable on its own.
        constexpr const char* TagSwapChain  = "[BoR][SC]";
        constexpr const char* TagUpscaler   = "[BoR][Upscaler]";

        constexpr size_t MaxLoggedHits = 16;
        constexpr size_t HexDumpBytes = 0x1A0;
        constexpr ULONGLONG ModuleWatchIntervalMs = 5000;
        constexpr int EngineWaitAttempts = 600; // 60s at 100ms

        std::ofstream diagFile;
        std::mutex diagMutex;
        ULONGLONG startTick = 0;

        // The main log has a 1MB cap, so the dumps get their own file with no limit.
        void Emit(const char* tag, std::string_view msg)
        {
            std::lock_guard<std::mutex> lock(diagMutex);
            if (!diagFile.is_open()) return;

            diagFile << tag << std::format(" [+{:>7}ms] ", GetTickCount64() - startTick) << msg << '\n';
            diagFile.flush();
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

        std::wstring Utf8ToWide(std::string_view text)
        {
            if (text.empty()) return {};

            const int size = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
            if (size <= 0) return {};

            std::wstring out(static_cast<size_t>(size), L'\0');
            MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size);
            return out;
        }

        std::string ToLower(std::string value)
        {
            std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) { return static_cast<char>(::tolower(c)); });
            return value;
        }

        //
        // PE helpers
        //

        struct SectionInfo
        {
            std::string name;
            const uint8_t* data = nullptr;
            size_t size = 0;
            DWORD rva = 0;
            DWORD characteristics = 0;
        };

        const IMAGE_NT_HEADERS* GetNtHeaders(const void* module)
        {
            if (!module) return nullptr;

            const auto* base = static_cast<const uint8_t*>(module);
            const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
            if (dos->e_magic != IMAGE_DOS_SIGNATURE) return nullptr;

            const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
            if (nt->Signature != IMAGE_NT_SIGNATURE) return nullptr;

            return nt;
        }

        std::vector<SectionInfo> GetSections(const void* module)
        {
            std::vector<SectionInfo> sections;

            const auto* nt = GetNtHeaders(module);
            if (!nt) return sections;

            const auto* base = static_cast<const uint8_t*>(module);
            const auto* section = IMAGE_FIRST_SECTION(nt);
            for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++section) {
                char name[IMAGE_SIZEOF_SHORT_NAME + 1] = {};
                memcpy(name, section->Name, IMAGE_SIZEOF_SHORT_NAME);

                sections.push_back({
                    name,
                    base + section->VirtualAddress,
                    section->Misc.VirtualSize,
                    section->VirtualAddress,
                    section->Characteristics
                });
            }
            return sections;
        }

        DWORD GetImageSize(const void* module)
        {
            const auto* nt = GetNtHeaders(module);
            return nt ? nt->OptionalHeader.SizeOfImage : 0;
        }

        //
        // [BoR][PE]
        //

        void DumpPESections()
        {
            const auto* nt = GetNtHeaders(ExeModule);
            if (!nt) {
                Emit(TagPE, "Main module has no readable PE header.");
                return;
            }

            Emit(TagPE, std::format("Module: {}", ExeName));
            Emit(TagPE, std::format("MappedBase: 0x{:016x}  ImageBase: 0x{:016x}  SizeOfImage: 0x{:x} ({} bytes)",
                reinterpret_cast<uintptr_t>(ExeModule),
                static_cast<uintptr_t>(nt->OptionalHeader.ImageBase),
                nt->OptionalHeader.SizeOfImage,
                nt->OptionalHeader.SizeOfImage));
            Emit(TagPE, std::format("TimeDateStamp: 0x{:08x} ({})  Machine: 0x{:04x}  Sections: {}",
                nt->FileHeader.TimeDateStamp,
                nt->FileHeader.TimeDateStamp,
                nt->FileHeader.Machine,
                nt->FileHeader.NumberOfSections));

            for (const SectionInfo& section : GetSections(ExeModule)) {
                Emit(TagPE, std::format("{:<8} RVA 0x{:08x}  VirtualSize 0x{:08x}  Characteristics 0x{:08x} [{}{}{}]",
                    section.name,
                    section.rva,
                    static_cast<uint32_t>(section.size),
                    section.characteristics,
                    (section.characteristics & IMAGE_SCN_MEM_EXECUTE) ? "EXEC " : "",
                    (section.characteristics & IMAGE_SCN_MEM_READ) ? "READ " : "",
                    (section.characteristics & IMAGE_SCN_MEM_WRITE) ? "WRITE" : ""));
            }
        }

        //
        // [BoR][Modules]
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

        // version.dll is resolved dynamically so the link command needs no version.lib.
        VersionApi& Version()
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

        struct ModuleVersion
        {
            std::string fileVersion = "-";
            std::string productName = "-";
        };

        ModuleVersion GetModuleVersion(const wchar_t* path)
        {
            ModuleVersion info{};

            const VersionApi& api = Version();
            if (!api.Valid() || !path || !*path) return info;

            DWORD handle = 0;
            const DWORD size = api.GetSize(path, &handle);
            if (size == 0) return info;

            std::vector<std::byte> block(size);
            if (!api.GetInfo(path, handle, size, block.data())) return info;

            void* value = nullptr;
            UINT length = 0;

            if (api.Query(block.data(), L"\\", &value, &length) && value && length >= sizeof(VS_FIXEDFILEINFO)) {
                const auto* fixed = static_cast<const VS_FIXEDFILEINFO*>(value);
                if (fixed->dwSignature == 0xFEEF04BD) {
                    info.fileVersion = std::format("{}.{}.{}.{}",
                        HIWORD(fixed->dwFileVersionMS), LOWORD(fixed->dwFileVersionMS),
                        HIWORD(fixed->dwFileVersionLS), LOWORD(fixed->dwFileVersionLS));
                }
            }

            struct Translation { WORD language; WORD codePage; };
            if (api.Query(block.data(), L"\\VarFileInfo\\Translation", &value, &length) && value && length >= sizeof(Translation)) {
                const auto* translation = static_cast<const Translation*>(value);
                const std::wstring key = std::format(L"\\StringFileInfo\\{:04x}{:04x}\\ProductName", translation->language, translation->codePage);

                void* product = nullptr;
                UINT productLength = 0;
                if (api.Query(block.data(), key.c_str(), &product, &productLength) && product && productLength > 0)
                    info.productName = WideToUtf8(static_cast<const wchar_t*>(product));
            }

            return info;
        }

        std::vector<HMODULE> EnumerateModules()
        {
            std::vector<HMODULE> modules(512);

            for (int attempt = 0; attempt < 4; ++attempt) {
                DWORD needed = 0;
                const DWORD provided = static_cast<DWORD>(modules.size() * sizeof(HMODULE));

                if (!K32EnumProcessModulesEx(GetCurrentProcess(), modules.data(), provided, &needed, LIST_MODULES_ALL))
                    return {};

                if (needed <= provided) {
                    modules.resize(needed / sizeof(HMODULE));
                    return modules;
                }
                modules.resize(needed / sizeof(HMODULE) + 64);
            }
            return {};
        }

        std::wstring GetModulePathW(HMODULE module)
        {
            wchar_t path[MAX_PATH * 2] = {};
            const DWORD length = K32GetModuleFileNameExW(GetCurrentProcess(), module, path, static_cast<DWORD>(std::size(path)));
            return length > 0 ? std::wstring(path, length) : std::wstring{};
        }

        // Runtimes worth knowing about for the DLSS-G port and its neighbours.
        const char* MatchInterestingKeyword(const std::string& lowerFileName)
        {
            static constexpr const char* keywords[] = {
                "dlss", "ngx", "nvngx", "sl.", "streamline", "fidelityfx", "ffx",
                "fsr", "xess", "nvapi", "reflex", "d3d12", "dxgi", "dstorage"
            };

            for (const char* keyword : keywords)
                if (lowerFileName.find(keyword) != std::string::npos)
                    return keyword;

            return nullptr;
        }

        std::string DescribeModule(HMODULE module)
        {
            const std::wstring path = GetModulePathW(module);
            const std::string narrowPath = WideToUtf8(path.c_str());
            const ModuleVersion version = GetModuleVersion(path.c_str());

            return std::format("0x{:016x}  size 0x{:08x}  {}  [FileVersion {} | ProductName {}]",
                reinterpret_cast<uintptr_t>(module),
                GetImageSize(module),
                narrowPath.empty() ? "<unknown path>" : narrowPath,
                version.fileVersion,
                version.productName);
        }

        std::string ModuleFileName(HMODULE module)
        {
            const std::wstring path = GetModulePathW(module);
            const size_t slash = path.find_last_of(L"\\/");
            const std::wstring name = slash == std::wstring::npos ? path : path.substr(slash + 1);
            return WideToUtf8(name.c_str());
        }

        std::unordered_set<uintptr_t> DumpModules()
        {
            std::unordered_set<uintptr_t> known;

            const std::vector<HMODULE> modules = EnumerateModules();
            if (modules.empty()) {
                Emit(TagModules, std::format("EnumProcessModulesEx failed (error {}).", GetLastError()));
                return known;
            }

            Emit(TagModules, std::format("{} modules loaded (version.dll is loaded by this diagnostic itself).", modules.size()));

            std::vector<std::string> highlights;
            for (HMODULE module : modules) {
                known.insert(reinterpret_cast<uintptr_t>(module));
                Emit(TagModules, DescribeModule(module));

                const std::string fileName = ModuleFileName(module);
                if (const char* keyword = MatchInterestingKeyword(ToLower(fileName)))
                    highlights.push_back(std::format("!! {:<28} matched \"{}\"  base 0x{:016x}", fileName, keyword, reinterpret_cast<uintptr_t>(module)));
            }

            Emit(TagModules, std::format("---- {} module(s) of interest ----", highlights.size()));
            for (const std::string& line : highlights)
                Emit(TagModules, line);

            return known;
        }

        void WatchModules(std::unordered_set<uintptr_t> known, int seconds)
        {
            Emit(TagModules, std::format("Watching for newly loaded modules for {}s.", seconds));

            const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(seconds) * 1000;
            while (GetTickCount64() < deadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(ModuleWatchIntervalMs));

                for (HMODULE module : EnumerateModules()) {
                    if (!known.insert(reinterpret_cast<uintptr_t>(module)).second) continue;

                    const std::string fileName = ModuleFileName(module);
                    const char* keyword = MatchInterestingKeyword(ToLower(fileName));
                    Emit(TagModules, std::format("+ loaded: {}{}", DescribeModule(module), keyword ? std::format("  !! matched \"{}\"", keyword) : std::string{}));
                }
            }

            Emit(TagModules, "Module watch finished.");
        }

        //
        // [BoR][DX12]
        //

        void DumpGraphicsModules()
        {
            static constexpr const wchar_t* names[] = {
                L"d3d12.dll", L"dxgi.dll", L"D3D12Core.dll",
                L"nvngx_dlss.dll", L"_nvngx.dll", L"sl.interposer.dll"
            };

            for (const wchar_t* name : names) {
                HMODULE module = GetModuleHandleW(name);
                Emit(TagDX12, std::format("{:<20} {}", WideToUtf8(name),
                    module ? std::format("loaded at 0x{:016x}", reinterpret_cast<uintptr_t>(module)) : std::string("not loaded")));
            }
        }

        //
        // [BoR][Pattern]
        //

        // Memory::FindPattern stops at the first hit; the signature survey needs every
        // match plus its count, so this keeps a deliberately simple exact scanner.
        struct PatternByte
        {
            uint8_t value = 0;
            bool wildcard = false;
        };

        std::vector<PatternByte> ParsePattern(std::string_view pattern)
        {
            std::vector<PatternByte> parsed;

            for (size_t i = 0; i < pattern.size();) {
                const char c = pattern[i];
                if (c == ' ') { ++i; continue; }

                if (c == '?') {
                    parsed.push_back({ 0, true });
                    i += (i + 1 < pattern.size() && pattern[i + 1] == '?') ? 2 : 1;
                    continue;
                }

                if (i + 1 >= pattern.size()) break;

                const auto digit = [](char ch) -> int {
                    if (ch >= '0' && ch <= '9') return ch - '0';
                    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
                    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
                    return -1;
                };

                const int high = digit(pattern[i]);
                const int low = digit(pattern[i + 1]);
                if (high < 0 || low < 0) { ++i; continue; }

                parsed.push_back({ static_cast<uint8_t>((high << 4) | low), false });
                i += 2;
            }

            return parsed;
        }

        // Anchoring on a rare literal byte keeps the memchr prefilter useful; x64
        // prologues are full of 0x48/0x89/0x24, which would match almost everywhere.
        size_t PickAnchor(const std::vector<PatternByte>& pattern)
        {
            static constexpr uint8_t common[] = { 0x00, 0x0F, 0x24, 0x40, 0x44, 0x48, 0x4C, 0x8B, 0x8D, 0x89, 0xFF };

            size_t fallback = SIZE_MAX;
            for (size_t i = 0; i < pattern.size(); ++i) {
                if (pattern[i].wildcard) continue;
                if (fallback == SIZE_MAX) fallback = i;

                if (std::find(std::begin(common), std::end(common), pattern[i].value) == std::end(common))
                    return i;
            }
            return fallback;
        }

        struct ScanResult
        {
            size_t count = 0;
            std::vector<const uint8_t*> hits;
        };

        ScanResult ScanExecutableSections(const std::vector<PatternByte>& pattern)
        {
            ScanResult result{};

            const size_t anchor = PickAnchor(pattern);
            if (pattern.empty() || anchor == SIZE_MAX) return result;

            const uint8_t anchorByte = pattern[anchor].value;

            for (const SectionInfo& section : GetSections(ExeModule)) {
                if (!(section.characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
                if (section.size < pattern.size()) continue;

                const uint8_t* const begin = section.data;
                const uint8_t* const last = begin + section.size - pattern.size();

                for (const uint8_t* candidate = begin; candidate <= last;) {
                    const size_t remaining = static_cast<size_t>(last - candidate) + 1;
                    const auto* found = static_cast<const uint8_t*>(memchr(candidate + anchor, anchorByte, remaining));
                    if (!found) break;

                    const uint8_t* match = found - anchor;
                    bool matched = true;
                    for (size_t i = 0; i < pattern.size(); ++i) {
                        if (pattern[i].wildcard) continue;
                        if (match[i] != pattern[i].value) { matched = false; break; }
                    }

                    if (matched) {
                        ++result.count;
                        if (result.hits.size() < MaxLoggedHits)
                            result.hits.push_back(match);
                    }

                    candidate = match + 1;
                }
            }

            return result;
        }

        void HexDump(const char* tag, const uint8_t* start, size_t length)
        {
            const auto* base = reinterpret_cast<const uint8_t*>(ExeModule);
            const size_t imageSize = GetImageSize(ExeModule);
            const size_t available = imageSize > static_cast<size_t>(start - base) ? imageSize - static_cast<size_t>(start - base) : 0;
            length = (std::min)(length, available);

            for (size_t offset = 0; offset < length; offset += 16) {
                std::string bytes;
                for (size_t i = 0; i < 16 && offset + i < length; ++i)
                    bytes += std::format("{:02X} ", start[offset + i]);

                Emit(tag, std::format("  0x{:08x}  {}", static_cast<uint32_t>(start + offset - base), bytes));
            }
        }

        void ReportScan(const char* label, std::string_view pattern, bool dumpBody, bool decodeDisplacement, size_t displacementOffset)
        {
            const std::vector<PatternByte> parsed = ParsePattern(pattern);
            const ScanResult result = ScanExecutableSections(parsed);
            const auto* base = reinterpret_cast<const uint8_t*>(ExeModule);

            Emit(TagPattern, std::format("{}: {} byte(s), {} match(es).", label, parsed.size(), result.count));
            Emit(TagPattern, std::format("{}: pattern = {}", label, pattern));

            for (const uint8_t* hit : result.hits) {
                const auto rva = static_cast<uint32_t>(hit - base);
                Emit(TagPattern, std::format("{}: hit at {}+0x{:x}", label, ExeName, rva));

                if (decodeDisplacement && displacementOffset + 4 <= parsed.size()) {
                    int32_t displacement = 0;
                    memcpy(&displacement, hit + displacementOffset, sizeof(displacement));
                    Emit(TagPattern, std::format("{}: struct offset candidate: 0x{:X} ({})", label, static_cast<uint32_t>(displacement), displacement));
                }

                if (dumpBody)
                    HexDump(TagPattern, hit, HexDumpBytes);
            }

            if (result.count > result.hits.size())
                Emit(TagPattern, std::format("{}: {} further match(es) not logged.", label, result.count - result.hits.size()));
        }

        // Anchor scans search for instructions whose struct-field displacements should
        // survive a recompile even when the prologue does not. Context is dumped
        // backwards as well so the real WinGDK prologue can be read off the log.
        void ReportAnchorScan(const char* label, std::string_view pattern)
        {
            constexpr size_t ContextBefore = 0x80;
            constexpr size_t ContextLength = 0x140;

            const std::vector<PatternByte> parsed = ParsePattern(pattern);
            const ScanResult result = ScanExecutableSections(parsed);
            const auto* base = reinterpret_cast<const uint8_t*>(ExeModule);

            Emit(TagPattern, std::format("{}: {} byte(s), {} match(es).", label, parsed.size(), result.count));
            Emit(TagPattern, std::format("{}: pattern = {}", label, pattern));

            for (const uint8_t* hit : result.hits) {
                Emit(TagPattern, std::format("{}: hit at {}+0x{:x} (context from -0x{:x})", label, ExeName, static_cast<uint32_t>(hit - base), ContextBefore));

                const uint8_t* start = (hit - base) > ContextBefore ? hit - ContextBefore : base;
                HexDump(TagPattern, start, ContextLength);
            }

            if (result.count > result.hits.size())
                Emit(TagPattern, std::format("{}: {} further match(es) not logged.", label, result.count - result.hits.size()));
        }

        void ScanCameraSignature()
        {
            Emit(TagPattern, "Camera signature survey (executable sections of the main module only).");

            // Exact Steam signature from the NativeDLSSG proxy (32 bytes).
            ReportScan("exact",
                "48 89 5C 24 08 48 89 7C 24 18 55 48 8D 6C 24 A9 48 81 EC 90 00 00 00 80 BA F9 1A 00 00 00 48 8B",
                true, false, 0);

            // Same prologue with the build-dependent struct offset masked out.
            ReportScan("wildcard",
                "48 89 5C 24 08 48 89 7C 24 18 55 48 8D 6C 24 A9 48 81 EC 90 00 00 00 80 BA ?? ?? ?? ?? 00 48 8B",
                true, true, 25);

            // Prologue only; several matches are expected. Each body is dumped so the
            // WinGDK camera function can be identified against the Steam reference body.
            ReportScan("prologue",
                "48 89 5C 24 08 48 89 7C 24 18 55 48 8D 6C 24 A9 48 81 EC 90 00 00 00",
                true, false, 0);

            // Struct-field anchors from the Steam camera function, registers wildcarded.
            // cmp byte ptr [reg+0x1AF9], 0 - the flag check right after the prologue.
            ReportAnchorScan("anchor-1AF9", "80 ?? F9 1A 00 00 00");
            // mov r64, [r64+0x25D0] - pointer chase in the first body block.
            ReportAnchorScan("anchor-25D0", "48 8B ?? D0 25 00 00");
            // movsd cluster reading the 0x3C0..0x3E8 double fields near the body start.
            ReportAnchorScan("anchor-movsd",
                "F2 0F 10 ?? E8 03 00 00 F2 0F 10 ?? C0 03 00 00 F2 0F 5C ?? E0 03 00 00 F2 0F 5C ?? C8 03 00 00");
        }

        //
        // [BoR][Camera]
        //
        // P1c: prove that the object the flag getter hands us really is the view
        // object documented in docs/windgk_dlssg_investigation.md (Addendum 2/3).
        // Strictly read-only: the mid-hook copies a few fields and formats them,
        // it never writes to the object and never changes a register.
        //
        // The anchor is the tiny getter at exe+0x266c8f0 (26 bytes, CC padding in
        // front, so a real function start):
        //
        //   cmp    byte ptr [rdx+0x1AF9], 0
        //   lea    rcx, [rdx+0xBC90]
        //   lea    rax, [rdx+0x370]
        //   cmovne rax, rcx
        //   ret
        //
        // That is the same flag-driven substructure pick the Steam function hooked
        // by the Nexus mod performs, so rdx is the view object. Working hypothesis
        // (to be judged from the log, NOT assumed): the picked substructure is a
        // UE5 FViewMatrices, i.e. four FMatrix44d in the order Projection,
        // InvProjection, View, InvView - which would explain why the proxy callback
        // reads exactly +0x3F0 and +0x4F0, and would put the camera world position
        // in row 3 of the InvView candidate.

        // Field offsets of the suspected FViewInfo/FSceneView, taken from the
        // disassembly of the NativeDLSSG proxy callback and from the getter above.
        constexpr uintptr_t CamOffGateFlag  = 0x1AF9;
        constexpr uintptr_t CamOffViewRect  = 0x25D0;
        constexpr uintptr_t CamOffPosition  = 0xB08;
        constexpr uintptr_t CamOffScale     = 0xBC8;
        constexpr uintptr_t CamOffTailA     = 0xBC60;
        constexpr uintptr_t CamOffTailB     = 0xBC68;
        constexpr uintptr_t CamOffSubA      = 0x370;   // cmovne "flag == 0" branch
        constexpr uintptr_t CamOffSubB      = 0xBC90;  // cmovne "flag != 0" branch
        // Must cover the last matrix candidate at +0xBE10 plus its 128 bytes.
        constexpr uintptr_t CamObjectSize   = 0xBE90;

        constexpr size_t CamMatrixCount = 8;

        struct CameraMatrixBlock
        {
            uintptr_t   offset;
            uintptr_t   substructure;
            const char* name;
        };

        // Four FMatrix44d (4x4 double = 128 bytes) per substructure, in the UE5
        // FViewMatrices order the hypothesis predicts.
        constexpr CameraMatrixBlock CamMatrixBlocks[CamMatrixCount] = {
            { CamOffSubA + 0x000, CamOffSubA, "candidate ProjectionMatrix"    },
            { CamOffSubA + 0x080, CamOffSubA, "candidate InvProjectionMatrix" },
            { CamOffSubA + 0x100, CamOffSubA, "candidate ViewMatrix"          },
            { CamOffSubA + 0x180, CamOffSubA, "candidate InvViewMatrix"       },
            { CamOffSubB + 0x000, CamOffSubB, "candidate ProjectionMatrix"    },
            { CamOffSubB + 0x080, CamOffSubB, "candidate InvProjectionMatrix" },
            { CamOffSubB + 0x100, CamOffSubB, "candidate ViewMatrix"          },
            { CamOffSubB + 0x180, CamOffSubB, "candidate InvViewMatrix"       },
        };

        constexpr const char* CameraSignature =
            "80 BA F9 1A 00 00 00 48 8D 8A 90 BC 00 00 48 8D 82 70 03 00 00 48 0F 45 C1 C3";

        // The movsd cluster from P1b. It still exists in this build, but the
        // validation run proved it belongs to a different object type
        // (Addendum 3), so it is only counted, never hooked.
        constexpr const char* DiscardedCameraAnchor =
            "F2 0F 10 ?? E8 03 00 00 F2 0F 10 ?? C0 03 00 00 F2 0F 5C ?? E0 03 00 00 F2 0F 5C ?? C8 03 00 00";

        SafetyHookMid cameraHook{};
        std::atomic<int> cameraDumpsStarted{ 0 };
        std::atomic<bool> cameraHookIdle{ false };
        const uint8_t* cameraHookAddress = nullptr;

        // The getter can run several times per frame and from more than one thread,
        // so remember which objects were dumped already and skip repeats. Its own
        // lock, because Emit() holds diagMutex.
        constexpr size_t CamSeenMax = 8;
        std::mutex cameraSeenMutex;
        const uint8_t* cameraSeen[CamSeenMax]{};
        size_t cameraSeenCount = 0;

        enum class CameraSeenState { Known, New, TableFull };

        CameraSeenState NoteCameraObject(const uint8_t* base)
        {
            std::lock_guard<std::mutex> lock(cameraSeenMutex);
            for (size_t i = 0; i < cameraSeenCount; ++i)
                if (cameraSeen[i] == base) return CameraSeenState::Known;

            if (cameraSeenCount >= CamSeenMax) return CameraSeenState::TableFull;

            cameraSeen[cameraSeenCount++] = base;
            return CameraSeenState::New;
        }

        // Plain old data only: the SEH copy below must not live in a function that
        // needs C++ unwinding, so nothing with a destructor may appear in it.
        struct CameraSnapshot
        {
            uint8_t  gateFlag;
            int32_t  rect[4];
            uint64_t rectAsPointer;
            double   matrices[CamMatrixCount][16];
            double   position[3];
            float    scale;
            double   tailA;
            double   tailB;
        };

        // Same guard the proxy uses: walk the regions covering the object and
        // require every one of them to be committed and readable.
        bool RangeIsReadable(const uint8_t* base, size_t size)
        {
            if (!base) return false;

            const auto start = reinterpret_cast<uintptr_t>(base);
            if (start < 0x10000 || start > UINTPTR_MAX - size) return false;

            const uint8_t* const end = base + size;
            for (const uint8_t* cursor = base; cursor < end;) {
                MEMORY_BASIC_INFORMATION mbi{};
                if (VirtualQuery(cursor, &mbi, sizeof(mbi)) != sizeof(mbi)) return false;
                if (mbi.State != MEM_COMMIT) return false;
                if (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) return false;

                const auto* next = static_cast<const uint8_t*>(mbi.BaseAddress) + mbi.RegionSize;
                if (next <= cursor) return false;
                cursor = next;
            }
            return true;
        }

        // VirtualQuery can go stale between the check and the read, so the copy is
        // additionally wrapped in SEH. This function touches POD exclusively.
        bool CopyCameraSnapshot(const uint8_t* base, CameraSnapshot& out)
        {
            __try {
                out.gateFlag = *(base + CamOffGateFlag);
                memcpy(out.rect, base + CamOffViewRect, sizeof(out.rect));
                memcpy(&out.rectAsPointer, base + CamOffViewRect, sizeof(out.rectAsPointer));
                for (size_t i = 0; i < CamMatrixCount; ++i)
                    memcpy(out.matrices[i], base + CamMatrixBlocks[i].offset, sizeof(out.matrices[i]));
                memcpy(out.position, base + CamOffPosition, sizeof(out.position));
                memcpy(&out.scale, base + CamOffScale, sizeof(out.scale));
                memcpy(&out.tailA, base + CamOffTailA, sizeof(out.tailA));
                memcpy(&out.tailB, base + CamOffTailB, sizeof(out.tailB));
                return true;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        bool AllFinite(const double* values, size_t count)
        {
            for (size_t i = 0; i < count; ++i)
                if (!std::isfinite(values[i])) return false;
            return true;
        }

        // "identity" / "all-zero" / "populated" - the quick shape verdict that says
        // whether a 128 byte block carries data at all.
        const char* ClassifyMatrix(const double* m)
        {
            if (!AllFinite(m, 16)) return "NOT finite";

            bool identity = true;
            bool zero = true;
            for (int row = 0; row < 4 && (identity || zero); ++row) {
                for (int col = 0; col < 4; ++col) {
                    const double value = m[row * 4 + col];
                    if (value != 0.0) zero = false;
                    if (std::abs(value - (row == col ? 1.0 : 0.0)) > 1e-9) identity = false;
                }
            }

            if (zero) return "all-zero";
            if (identity) return "identity";
            return "populated";
        }

        void EmitMatrixRows(const char* tag, uintptr_t offset, const double* m)
        {
            for (int row = 0; row < 4; ++row)
                Emit(tag, std::format("    +0x{:X} row{} {: 18.6f} {: 18.6f} {: 18.6f} {: 18.6f}",
                    offset, row, m[row * 4 + 0], m[row * 4 + 1], m[row * 4 + 2], m[row * 4 + 3]));
        }

        // Projection reading exactly as the proxy performs it:
        // fovY = 2*atan(1/M[1][1]), aspect = M[1][1]/M[0][0].
        struct ProjectionReading
        {
            double fovY = 0.0;
            double aspect = 0.0;
            double m33 = 0.0;
            bool   plausible = false;
        };

        ProjectionReading ReadProjection(const double* m)
        {
            ProjectionReading out{};
            if (!AllFinite(m, 16)) return out;

            const double m00 = m[0];
            const double m11 = m[5];
            out.m33 = m[15];

            if (m11 > 1e-9) out.fovY = 2.0 * std::atan(1.0 / m11) * (180.0 / 3.14159265358979323846);
            if (std::abs(m00) > 1e-12) out.aspect = m11 / m00;

            const bool identity = std::string_view(ClassifyMatrix(m)) == "identity";
            out.plausible = !identity
                && out.fovY >= 30.0 && out.fovY <= 120.0
                && out.aspect >= 0.5 && out.aspect <= 4.0;
            return out;
        }

        // Orthonormality of the upper-left 3x3, i.e. "is this a rigid transform".
        void EmitRotationCheck(const char* tag, const double* m)
        {
            if (!AllFinite(m, 16)) {
                Emit(tag, "    rotation check: skipped, the block is not finite");
                return;
            }

            double columnLength[3] = {};
            double dots[3] = {};
            bool orthonormal = true;

            for (int col = 0; col < 3; ++col) {
                double sum = 0.0;
                for (int row = 0; row < 3; ++row) sum += m[row * 4 + col] * m[row * 4 + col];
                columnLength[col] = std::sqrt(sum);
                if (std::abs(columnLength[col] - 1.0) > 0.01) orthonormal = false;
            }

            static constexpr int pairs[3][2] = { {0, 1}, {0, 2}, {1, 2} };
            for (int p = 0; p < 3; ++p) {
                double sum = 0.0;
                for (int row = 0; row < 3; ++row) sum += m[row * 4 + pairs[p][0]] * m[row * 4 + pairs[p][1]];
                dots[p] = sum;
                if (std::abs(sum) > 1e-3) orthonormal = false;
            }

            Emit(tag, std::format("    rotation check: |c0| {:.6f} |c1| {:.6f} |c2| {:.6f}  dots {:.2e} {:.2e} {:.2e}  orthonormal: {}",
                columnLength[0], columnLength[1], columnLength[2], dots[0], dots[1], dots[2], orthonormal ? "yes" : "no"));
        }

        // "origin" names where the pointer came from - the signature anchor for the
        // P1c hook, or the configured RVA plus register for a [BoR][ViewSite] hook.
        // The tag is a parameter for the same reason: the ViewSite dumps have to be
        // greppable on their own.
        bool DumpCameraObject(const char* tag, int index, int total, std::string_view origin, const uint8_t* base)
        {
            const auto* module = reinterpret_cast<const uint8_t*>(ExeModule);
            Emit(tag, std::format("---- hit {}/{}: from {}, object at 0x{:016x} ----",
                index + 1, total, origin, reinterpret_cast<uintptr_t>(base)));

            if (!RangeIsReadable(base, CamObjectSize)) {
                Emit(tag, std::format("  aborted: [0x{:016x}, +0x{:X}) is not fully committed/readable.",
                    reinterpret_cast<uintptr_t>(base), CamObjectSize));
                return false;
            }

            CameraSnapshot snap{};
            if (!CopyCameraSnapshot(base, snap)) {
                Emit(tag, "  aborted: access violation while reading the object.");
                return false;
            }

            // +0x1AF9 gate flag. The getter uses it to pick the substructure:
            // flag != 0 -> +0xBC90, flag == 0 -> +0x370.
            const uintptr_t activeSub = snap.gateFlag != 0 ? CamOffSubB : CamOffSubA;
            Emit(tag, std::format("  +0x1AF9 gateFlag   = {} -> the getter returns substructure +0x{:X}",
                snap.gateFlag, activeSub));

            // +0x25D0 read both ways, because the game function loads it as a
            // pointer while the proxy callback reads it as an FIntRect.
            const int64_t width = static_cast<int64_t>(snap.rect[2]) - snap.rect[0];
            const int64_t height = static_cast<int64_t>(snap.rect[3]) - snap.rect[1];
            const bool rectPlausible = width >= 1 && width <= 0x4000 && height >= 1 && height <= 0x4000;

            const uint64_t asPointer = snap.rectAsPointer;
            const bool inUserRange = asPointer >= 0x00007F0000000000ull && asPointer <= 0x00007FFFFFFFFFFFull;
            const auto moduleBase = reinterpret_cast<uintptr_t>(module);
            const bool nearModule = asPointer >= moduleBase && asPointer < moduleBase + GetImageSize(ExeModule);
            const bool pointsAtMemory = asPointer >= 0x10000 && RangeIsReadable(reinterpret_cast<const uint8_t*>(asPointer), 8);
            const bool pointerPlausible = inUserRange || nearModule || pointsAtMemory;

            Emit(tag, std::format("  +0x25D0 as FIntRect = left {} top {} right {} bottom {}  -> {}x{}  [{}]",
                snap.rect[0], snap.rect[1], snap.rect[2], snap.rect[3], width, height,
                rectPlausible ? "rect plausible" : "rect implausible"));
            Emit(tag, std::format("  +0x25D0 as uint64   = 0x{:016x}  [{}{}{}{}]",
                asPointer,
                pointerPlausible ? "pointer plausible" : "pointer implausible",
                inUserRange ? ", user-range" : "",
                nearModule ? ", inside main module" : "",
                pointsAtMemory ? ", committed memory" : ""));
            Emit(tag, std::format("  +0x25D0 verdict     = {}",
                rectPlausible && !pointerPlausible ? "FIntRect (the proxy callback reading is right)"
                : (!rectPlausible && pointerPlausible ? "pointer (the game-function reading is right)"
                : (rectPlausible && pointerPlausible ? "AMBIGUOUS - both readings look valid"
                : "NEITHER reading is plausible"))));

            // Both substructures are dumped as four FMatrix44d each. Only the one
            // the flag selects is the one the getter hands out, but the other is
            // logged too so the hypothesis can be judged rather than assumed.
            uintptr_t foundOffset = 0;
            const char* foundName = nullptr;
            uintptr_t foundSub = 0;

            for (size_t i = 0; i < CamMatrixCount; ++i) {
                const CameraMatrixBlock& block = CamMatrixBlocks[i];
                const double* m = snap.matrices[i];
                const bool active = block.substructure == activeSub;

                Emit(tag, std::format("  +0x{:X} {} [substructure +0x{:X}, {}]: {}",
                    block.offset, block.name, block.substructure,
                    active ? "ACTIVE per flag" : "inactive per flag",
                    ClassifyMatrix(m)));

                EmitMatrixRows(tag, block.offset, m);

                const size_t slot = i % 4;
                if (slot == 0 || slot == 1) {
                    const ProjectionReading reading = ReadProjection(m);
                    Emit(tag, std::format("    proj derived: fovY {:.3f} deg  aspect {:.4f}  M[3][3] {:.6f}  [{}]",
                        reading.fovY, reading.aspect, reading.m33,
                        reading.plausible ? "plausible" : "implausible"));

                    // Only the ProjectionMatrix slot decides the verdict; the
                    // inverse is logged for completeness.
                    // If both substructures look plausible, the one the flag
                    // selects wins the verdict.
                    const bool better = !foundName
                        || (foundSub != activeSub && block.substructure == activeSub);
                    if (slot == 0 && reading.plausible && better) {
                        foundOffset = block.offset;
                        foundName = block.name;
                        foundSub = block.substructure;
                    }
                }
                else {
                    EmitRotationCheck(tag, m);
                    Emit(tag, std::format("    row3 (position candidate) = {: .4f} {: .4f} {: .4f}  (w {: .4f})",
                        m[12], m[13], m[14], m[15]));
                }
            }

            // Tail fields
            const bool positionFinite = AllFinite(snap.position, 3);
            Emit(tag, std::format("  +0xB08  position   = {: .4f} {: .4f} {: .4f}  [{}]",
                snap.position[0], snap.position[1], snap.position[2], positionFinite ? "finite" : "NOT finite"));

            const bool scalePlausible = std::isfinite(snap.scale) && snap.scale >= 1.0f && snap.scale <= 1e6f;
            Emit(tag, std::format("  +0xBC8  scale      = {:g}  [{}]", snap.scale, scalePlausible ? "in 1.0..1e6" : "outside 1.0..1e6"));
            Emit(tag, std::format("  +0xBC60 double     = {:g}  [{}]", snap.tailA, std::isfinite(snap.tailA) ? "finite" : "NOT finite"));
            Emit(tag, std::format("  +0xBC68 double     = {:g}  [{}]", snap.tailB, std::isfinite(snap.tailB) ? "finite" : "NOT finite"));

            if (foundName)
                Emit(tag, std::format("  layout verdict: FOUND populated view matrices at +0x{:X} ({}, substructure +0x{:X}{})",
                    foundOffset, foundName, foundSub,
                    foundSub == activeSub ? "" : " - NOTE: not the substructure the flag selects"));
            else
                Emit(tag, "  layout verdict: MISMATCH (no projection candidate is plausible, details above)");

            return true;
        }

        void CameraHookCallback(SafetyHookContext& ctx)
        {
            // Flag-skip instead of unhooking from inside the callback: destroying a
            // SafetyHookMid while this very thread still has to return through its
            // trampoline would free the code under our feet. Two relaxed atomics
            // cost nothing per frame.
            if (cameraHookIdle.load(std::memory_order_relaxed)) return;

            const auto* base = reinterpret_cast<const uint8_t*>(ctx.rdx);
            if (!base) return;

            // A getter this small runs many times per frame and from more than one
            // thread. Dumping the same object five times would tell us nothing, so
            // only the first sighting of each distinct pointer is dumped.
            const CameraSeenState state = NoteCameraObject(base);
            if (state == CameraSeenState::Known) return;
            if (state == CameraSeenState::TableFull) {
                cameraHookIdle.store(true, std::memory_order_relaxed);
                Emit(TagCamera, std::format("seen-object table full after {} distinct object(s), the hook is idle from now on.", CamSeenMax));
                return;
            }

            const int index = cameraDumpsStarted.fetch_add(1, std::memory_order_relaxed);
            const int wanted = Config::DiagCameraDumpFrames.Get();
            if (index >= wanted) {
                cameraHookIdle.store(true, std::memory_order_relaxed);
                return;
            }

            const auto* module = reinterpret_cast<const uint8_t*>(ExeModule);
            DumpCameraObject(TagCamera, index, wanted,
                std::format("anchor {}+0x{:x} (register rdx)", ExeName, static_cast<uint32_t>(cameraHookAddress - module)),
                base);

            if (index + 1 >= wanted) {
                cameraHookIdle.store(true, std::memory_order_relaxed);
                Emit(TagCamera, std::format("{} dump(s) written, the hook is idle from now on.", wanted));
            }
        }

        // The P1b anchor is kept as a pure counter so the log documents that it is
        // still present in this build and was discarded on purpose (Addendum 3).
        void ReportDiscardedCameraAnchor()
        {
            const ScanResult result = ScanExecutableSections(ParsePattern(DiscardedCameraAnchor));
            const auto* module = reinterpret_cast<const uint8_t*>(ExeModule);

            Emit(TagCamera, std::format("informational: the discarded P1b movsd anchor still matches {} time(s) - NOT hooked.", result.count));
            for (const uint8_t* hit : result.hits)
                Emit(TagCamera, std::format("informational:   movsd anchor at {}+0x{:x}", ExeName, static_cast<uint32_t>(hit - module)));
        }

        void InstallCameraValidationHook()
        {
            Emit(TagCamera, "Camera object validation (read-only mid-hook on the flag getter).");
            Emit(TagCamera, std::format("signature = {}", CameraSignature));

            ReportDiscardedCameraAnchor();

            const ScanResult result = ScanExecutableSections(ParsePattern(CameraSignature));
            if (result.count != 1 || result.hits.empty()) {
                Emit(TagCamera, std::format("aborted: {} matches, expected exactly 1", result.count));
                return;
            }

            const uint8_t* hit = result.hits.front();
            const auto* module = reinterpret_cast<const uint8_t*>(ExeModule);
            const auto rva = static_cast<uint32_t>(hit - module);

            // No ModRM decoding needed here: the signature has no wildcards, and
            // "80 BA" is cmp byte ptr [rdx+disp32] - the base register is nailed
            // down by the matched bytes themselves.
            Emit(TagCamera, std::format("anchor at {}+0x{:x} (0x{:016x}), base register rdx (fixed by the signature)",
                ExeName, rva, reinterpret_cast<uintptr_t>(hit)));

            cameraHookAddress = hit;
            cameraHook = safetyhook::create_mid(const_cast<uint8_t*>(hit), CameraHookCallback);
            if (!cameraHook) {
                Emit(TagCamera, "aborted: safetyhook could not install the mid-hook.");
                cameraHookAddress = nullptr;
                return;
            }

            Emit(TagCamera, std::format("mid-hook installed at {}+0x{:x}; dumping the first {} DISTINCT object(s) the getter is called with.",
                ExeName, rva, Config::DiagCameraDumpFrames.Get()));
        }

        //
        // [BoR][Pdata]
        //
        // P1d, part A: map any code address of the main module to the function that
        // contains it. x64 images carry a RUNTIME_FUNCTION table in the exception
        // directory (data directory 3, section .pdata) with one entry per function
        // region: BeginAddress / EndAddress / UnwindInfoAddress, each a DWORD RVA.
        //
        // Two details matter here. First, the table has ~100k entries in this build,
        // so lookups have to be a binary search over a sorted copy, not a linear walk
        // per hit. Second, MSVC splits functions into a primary region plus separated
        // cold/funclet regions; those regions carry chained unwind info
        // (UNW_FLAG_CHAININFO = 0x4 in the UNWIND_INFO flags nibble) whose payload is
        // another RUNTIME_FUNCTION pointing at the parent. Following that chain is
        // what makes "which function is this?" answer with the real function start
        // instead of a code fragment.
        //
        // Everything below is a read of the already mapped image. No hooks, no writes.

        struct RuntimeFunctionEntry
        {
            uint32_t begin = 0;
            uint32_t end = 0;
            uint32_t unwind = 0;
        };

        struct FunctionRange
        {
            uint32_t start = 0;
            uint32_t size = 0;
            bool     valid = false;
            bool     chained = false;
            int      chainSteps = 0;
        };

        struct PdataTable
        {
            std::vector<RuntimeFunctionEntry> entries;
            uint32_t rawCount = 0;
            uint32_t directoryRva = 0;
            uint32_t directorySize = 0;
            bool     alreadySorted = true;
            bool     built = false;
        };

        PdataTable pdata;

        bool RvaInImage(uint32_t rva, size_t length)
        {
            const size_t imageSize = GetImageSize(ExeModule);
            if (imageSize == 0 || rva == 0) return false;
            return static_cast<size_t>(rva) + length <= imageSize;
        }

        bool BuildPdataTable()
        {
            if (pdata.built) return !pdata.entries.empty();
            pdata.built = true;

            const auto* nt = GetNtHeaders(ExeModule);
            if (!nt) {
                Emit(TagPdata, "aborted: the main module has no readable PE header.");
                return false;
            }

            const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
            pdata.directoryRva = dir.VirtualAddress;
            pdata.directorySize = dir.Size;

            if (dir.VirtualAddress == 0 || dir.Size < sizeof(RuntimeFunctionEntry) ||
                !RvaInImage(dir.VirtualAddress, dir.Size)) {
                Emit(TagPdata, std::format("aborted: exception directory unusable (rva 0x{:x}, size 0x{:x}, image 0x{:x}).",
                    dir.VirtualAddress, dir.Size, GetImageSize(ExeModule)));
                return false;
            }

            const size_t count = dir.Size / sizeof(RuntimeFunctionEntry);
            const auto* raw = reinterpret_cast<const RuntimeFunctionEntry*>(
                reinterpret_cast<const uint8_t*>(ExeModule) + dir.VirtualAddress);

            pdata.rawCount = static_cast<uint32_t>(count);
            pdata.entries.reserve(count);

            uint32_t previous = 0;
            uint32_t rejected = 0;
            for (size_t i = 0; i < count; ++i) {
                const RuntimeFunctionEntry entry = raw[i];
                if (entry.begin == 0 && entry.end == 0 && entry.unwind == 0) { ++rejected; continue; }
                if (entry.end <= entry.begin || !RvaInImage(entry.begin, 1)) { ++rejected; continue; }

                if (entry.begin < previous) pdata.alreadySorted = false;
                previous = entry.begin;
                pdata.entries.push_back(entry);
            }

            // The loader requires the table to be sorted, but the local copy is sorted
            // unconditionally so a surprising layout cannot silently break the search.
            if (!pdata.alreadySorted) {
                std::sort(pdata.entries.begin(), pdata.entries.end(),
                    [](const RuntimeFunctionEntry& a, const RuntimeFunctionEntry& b) { return a.begin < b.begin; });
            }

            Emit(TagPdata, std::format("exception directory at {}+0x{:x}, size 0x{:x} -> {} raw entries, {} usable, {} rejected.",
                ExeName, pdata.directoryRva, pdata.directorySize, pdata.rawCount,
                pdata.entries.size(), rejected));
            Emit(TagPdata, std::format("BeginAddress ascending as loaded: {} (a local sorted copy is used for the binary search either way).",
                pdata.alreadySorted ? "yes" : "NO - re-sorted"));

            if (!pdata.entries.empty()) {
                const RuntimeFunctionEntry& first = pdata.entries.front();
                const RuntimeFunctionEntry& last = pdata.entries.back();
                Emit(TagPdata, std::format("covered range: 0x{:x}..0x{:x} (first entry 0x{:x}-0x{:x}, last entry 0x{:x}-0x{:x}).",
                    first.begin, last.end, first.begin, first.end, last.begin, last.end));
            }

            return !pdata.entries.empty();
        }

        // Binary search plus chained-unwind resolution. Returns the primary function
        // region, i.e. the one a debugger would name.
        FunctionRange ResolveFunction(uint32_t rva)
        {
            FunctionRange result{};
            if (pdata.entries.empty()) return result;

            // First entry with begin > rva, then step back: the last entry with begin <= rva.
            auto it = std::upper_bound(pdata.entries.begin(), pdata.entries.end(), rva,
                [](uint32_t value, const RuntimeFunctionEntry& entry) { return value < entry.begin; });
            if (it == pdata.entries.begin()) return result;
            --it;

            RuntimeFunctionEntry entry = *it;
            if (rva < entry.begin || rva >= entry.end) return result;

            for (int step = 0; step < 8; ++step) {
                if (!RvaInImage(entry.unwind, 4)) break;

                const uint8_t* info = reinterpret_cast<const uint8_t*>(ExeModule) + entry.unwind;
                const uint8_t flags = static_cast<uint8_t>(info[0] >> 3);
                if (!(flags & 0x4)) break; // UNW_FLAG_CHAININFO

                const uint32_t codes = info[2];
                const uint32_t chainOffset = 4u + 2u * ((codes + 1u) & ~1u);
                if (!RvaInImage(entry.unwind + chainOffset, sizeof(RuntimeFunctionEntry))) break;

                RuntimeFunctionEntry parent{};
                memcpy(&parent, info + chainOffset, sizeof(parent));
                if (parent.end <= parent.begin || !RvaInImage(parent.begin, 1)) break;
                if (parent.begin == entry.begin) break; // self reference, endless-loop guard

                entry = parent;
                result.chained = true;
                result.chainSteps = step + 1;
            }

            result.start = entry.begin;
            result.size = entry.end - entry.begin;
            result.valid = true;
            return result;
        }

        //
        // [BoR][Inline]
        //
        // P1d, part B: the standalone flag getter at exe+0x266c8f0 was never called in
        // a full play session, so the flag-select pattern must exist inlined in the
        // real view functions. This scan looks for those inlined copies directly and
        // attributes every hit to its enclosing function via part A.
        //
        // The interesting output is not a single hit but the aggregate: a function that
        // contains the gate-flag test AND the matrix accesses is by construction a
        // function that works on the view object, which is exactly the mid-hook target
        // we need. See docs/windgk_dlssg_investigation.md Addendum 2/3 for the offsets.
        //
        // Read-only. Nothing here installs a hook or writes to the process.

        constexpr size_t InlinePatternCount = 8;
        constexpr size_t InlineTopFunctions = 15;
        constexpr size_t InlineDetailFunctions = 5;
        constexpr size_t InlineDetailsPerFunction = 48;
        constexpr size_t InlinePrologBytes = 24;

        const char* const Reg64Names[16] = {
            "rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
            "r8",  "r9",  "r10", "r11", "r12", "r13", "r14", "r15"
        };

        struct InlinePattern
        {
            const char* id;
            const char* text;       // as documented
            const char* search;     // as scanned (byte 0 relaxed where a REX prefix varies)
            const char* meaning;
            size_t      anchor;     // index of the memchr anchor byte inside the pattern
            size_t      modrm;      // index of the ModR/M byte inside a match
            int         requiredReg;// required ModR/M reg field, -1 = any
            bool        rexFirst;   // match[0] is the REX prefix of this instruction
            bool        sseOpcode;  // match[0] is the 0F escape byte, so 66/F2/F3 may precede it
        };

        // The anchor is chosen by hand per pattern: PickAnchor would settle on 0x80 or
        // 0x10, which occur far too often in 123 MB of .text to prefilter usefully.
        const InlinePattern InlinePatterns[InlinePatternCount] = {
            { "P1", "80 ?? F9 1A 00 00 00", "80 ?? F9 1A 00 00 00", "cmp byte [reg+0x1AF9], 0   gate flag",        2, 1,  7, false, false },
            { "P2", "48 8D ?? 90 BC 00 00", "?? 8D ?? 90 BC 00 00", "lea r64, [reg+0xBC90]      substructure B",   4, 2, -1, true,  false },
            { "P3", "48 8D ?? 70 03 00 00", "?? 8D ?? 70 03 00 00", "lea r64, [reg+0x370]       substructure A",   3, 2, -1, true,  false },
            { "P4", "48 8D ?? F0 03 00 00", "?? 8D ?? F0 03 00 00", "lea r64, [reg+0x3F0]       proj matrix addr", 3, 2, -1, true,  false },
            { "P5", "48 8D ?? F0 04 00 00", "?? 8D ?? F0 04 00 00", "lea r64, [reg+0x4F0]       view matrix addr", 3, 2, -1, true,  false },
            // P6..P8 anchor on the 0F escape byte, so the real instruction may be a movsd /
            // movss / movupd whose 66/F2/F3 prefix sits in front of the match. DecodeHit
            // corrects the address for that; see DecodePrefix and Addendum 4.
            { "P6", "0F 10 ?? F0 03 00 00", "0F 10 ?? F0 03 00 00", "mov*, xmm, [reg+0x3F0]     proj matrix load", 3, 2, -1, false, true  },
            { "P7", "0F 10 ?? F0 04 00 00", "0F 10 ?? F0 04 00 00", "mov*, xmm, [reg+0x4F0]     view matrix load", 3, 2, -1, false, true  },
            { "P8", "0F 10 ?? 08 0B 00 00", "0F 10 ?? 08 0B 00 00", "mov*, xmm, [reg+0xB08]     camera position",  4, 2, -1, false, true  },
        };

        struct FunctionAggregate
        {
            uint32_t start = 0;
            uint32_t size = 0;
            uint32_t counts[InlinePatternCount] = {};
            uint32_t total = 0;
            uint32_t distinct = 0;
            bool     chained = false;
            std::vector<std::string> details;
        };

        // Unlike ScanExecutableSections this keeps every hit; the aggregation needs all
        // of them, and the hand-picked anchors keep the candidate count low.
        std::vector<const uint8_t*> ScanAllOccurrences(const std::vector<PatternByte>& pattern, size_t anchor)
        {
            std::vector<const uint8_t*> hits;
            if (pattern.empty() || anchor >= pattern.size() || pattern[anchor].wildcard) return hits;

            const uint8_t anchorByte = pattern[anchor].value;

            for (const SectionInfo& section : GetSections(ExeModule)) {
                if (!(section.characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
                if (section.size < pattern.size()) continue;

                const uint8_t* const begin = section.data;
                const uint8_t* const lastStart = begin + section.size - pattern.size();
                const uint8_t* const lastAnchor = lastStart + anchor;

                for (const uint8_t* cursor = begin + anchor; cursor <= lastAnchor;) {
                    const size_t remaining = static_cast<size_t>(lastAnchor - cursor) + 1;
                    const auto* found = static_cast<const uint8_t*>(memchr(cursor, anchorByte, remaining));
                    if (!found) break;

                    const uint8_t* match = found - anchor;
                    bool matched = true;
                    for (size_t i = 0; i < pattern.size(); ++i) {
                        if (pattern[i].wildcard) continue;
                        if (match[i] != pattern[i].value) { matched = false; break; }
                    }

                    if (matched) hits.push_back(match);
                    cursor = found + 1;
                }
            }

            return hits;
        }

        // x86-64 puts the mandatory SSE prefix (66/F2/F3) FIRST and the REX byte AFTER it,
        // directly in front of the 0F escape byte:
        //
        //     [66|F2|F3] [REX] 0F <opcode> <modrm> <disp32>
        //
        // A pattern that starts at the 0F therefore also matches INSIDE movsd/movss/movupd,
        // and the address it yields is one or two bytes too late. That is exactly the defect
        // Addendum 4 records: the P1d hook at exe+0x26980b0 sat inside "F2 0F 10 A7 ...", so
        // safetyhook relocated a movups where the game had a movsd - a real, if small,
        // behaviour change and a breach of the read-only promise.
        //
        // This walks back over those prefix bytes so a hook address always points at a real
        // instruction start. Where the byte before the match could equally well be the tail
        // of the preceding instruction the result is reported as uncertain rather than
        // silently trusted; a lone REX is only accepted when it actually carries R/B, since
        // a W-only or empty REX in front of movups is not something a compiler emits.
        struct InstructionPrefix
        {
            size_t  length = 0;   // bytes in front of the match that belong to the instruction
            uint8_t sse = 0;      // 66 / F2 / F3, 0 when there is none
            uint8_t rex = 0;      // 40..4F, 0 when there is none
            bool    rexB = false; // REX.B, i.e. the base register is r8..r15
            bool    certain = false; // an SSE prefix was found, which pins the start down
        };

        InstructionPrefix DecodePrefix(const uint8_t* match, bool allowSsePrefix)
        {
            InstructionPrefix out{};

            const auto* imageBegin = reinterpret_cast<const uint8_t*>(ExeModule);
            const uint8_t* cursor = match;

            if (cursor > imageBegin) {
                const uint8_t candidate = cursor[-1];
                const bool looksLikeRex = candidate >= 0x40 && candidate <= 0x4F
                    && (candidate & 0x08) == 0        // REX.W is meaningless for these opcodes
                    && (candidate & 0x05) != 0;       // but R or B has to do something
                if (looksLikeRex) {
                    out.rex = candidate;
                    out.rexB = (candidate & 0x01) != 0;
                    --cursor;
                }
            }

            if (allowSsePrefix && cursor > imageBegin) {
                const uint8_t candidate = cursor[-1];
                if (candidate == 0xF2 || candidate == 0xF3 || candidate == 0x66) {
                    out.sse = candidate;
                    out.certain = true;
                    --cursor;
                }
            }

            out.length = static_cast<size_t>(match - cursor);
            return out;
        }

        std::string DescribePrefix(const InstructionPrefix& prefix)
        {
            if (prefix.length == 0) return "none";

            std::string text;
            if (prefix.sse) text += std::format("{:02X}", prefix.sse);
            if (prefix.rex) text += std::format("{}{:02X}", text.empty() ? "" : "+", prefix.rex);
            text += prefix.certain ? " (SSE prefix, unambiguous)" : " (assumed REX, could be the tail of the previous instruction)";
            return text;
        }

        struct DecodedHit
        {
            bool           wellFormed = false;
            const char*    reg = "?";
            bool           regCertain = true;
            const uint8_t* start = nullptr;      // real instruction start, prefixes included
            InstructionPrefix prefix{};
        };

        // Checks that the match really encodes "<op> [base+disp32]", names the base register
        // and reports where the instruction actually starts. For the patterns that do not
        // carry their own REX prefix the bytes in front of the match are inspected; that is
        // partly a guess (see DecodePrefix), so both the register and the start address are
        // flagged when the guess could change the answer.
        DecodedHit DecodeHit(const uint8_t* match, const InlinePattern& pattern)
        {
            DecodedHit result{};
            result.start = match;

            const uint8_t modrm = match[pattern.modrm];
            if ((modrm & 0xC0) != 0x80) return result;  // needs mod = 10b, i.e. [base+disp32]
            if ((modrm & 0x07) == 0x04) return result;  // rm = 100b would insert a SIB byte
            if (pattern.requiredReg >= 0 && ((modrm >> 3) & 0x07) != pattern.requiredReg) return result;

            bool rexB = false;
            bool certain = true;

            if (pattern.rexFirst) {
                const uint8_t rex = match[0];
                if ((rex & 0xF8) != 0x48) return result; // REX with W set: 0x48..0x4F
                rexB = (rex & 0x01) != 0;
            }
            else {
                // sseOpcode patterns start at the 0F escape byte, so a 66/F2/F3 in front of
                // them means the pattern matched inside a longer instruction.
                result.prefix = DecodePrefix(match, pattern.sseOpcode);
                result.start = match - result.prefix.length;
                rexB = result.prefix.rexB;
                certain = result.prefix.length == 0 || result.prefix.certain || !result.prefix.rexB;
            }

            result.wellFormed = true;
            result.reg = Reg64Names[(modrm & 0x07) | (rexB ? 8 : 0)];
            result.regCertain = certain;
            return result;
        }

        std::string FormatProlog(uint32_t rva, uint32_t size)
        {
            const size_t length = (std::min)(InlinePrologBytes, static_cast<size_t>(size));
            if (length == 0 || !RvaInImage(rva, length)) return "<unreadable>";

            const auto* code = reinterpret_cast<const uint8_t*>(ExeModule) + rva;
            std::string text;
            for (size_t i = 0; i < length; ++i)
                text += std::format("{:02X} ", code[i]);

            if (!text.empty()) text.pop_back();
            return text;
        }

        void ScanViewFunctions()
        {
            Emit(TagPdata, "Function resolver over the exception directory (read-only, no hooks).");
            if (!BuildPdataTable()) {
                Emit(TagInline, "aborted: no usable RUNTIME_FUNCTION table, hits could not be attributed to functions.");
                return;
            }

            Emit(TagInline, "Scan for INLINED copies of the view-object flag/matrix accesses (read-only, no hooks).");
            Emit(TagInline, "Background: the standalone getter at exe+0x266c8f0 is never called, so the pattern must live inlined.");

            const auto* base = reinterpret_cast<const uint8_t*>(ExeModule);
            std::unordered_map<uint32_t, FunctionAggregate> functions;
            size_t grandTotal = 0;

            for (size_t index = 0; index < InlinePatternCount; ++index) {
                const InlinePattern& pattern = InlinePatterns[index];

                const auto started = std::chrono::steady_clock::now();
                const std::vector<PatternByte> parsed = ParsePattern(pattern.search);
                const std::vector<const uint8_t*> hits = ScanAllOccurrences(parsed, pattern.anchor);

                size_t wellFormed = 0;
                size_t attributed = 0;
                size_t uncertainReg = 0;
                size_t corrected = 0;

                for (const uint8_t* hit : hits) {
                    const DecodedHit decoded = DecodeHit(hit, pattern);
                    if (!decoded.wellFormed) continue;
                    ++wellFormed;
                    if (!decoded.regCertain) ++uncertainReg;
                    if (decoded.prefix.length != 0) ++corrected;

                    // The hook address is the corrected one; the RVA used for attribution
                    // stays the match, both land in the same function either way.
                    const auto rva = static_cast<uint32_t>(decoded.start - base);
                    const FunctionRange range = ResolveFunction(rva);
                    if (!range.valid) continue;
                    ++attributed;

                    FunctionAggregate& aggregate = functions[range.start];
                    if (aggregate.total == 0) {
                        aggregate.start = range.start;
                        aggregate.size = range.size;
                    }
                    if (aggregate.counts[index] == 0) ++aggregate.distinct;
                    ++aggregate.counts[index];
                    ++aggregate.total;
                    aggregate.chained = aggregate.chained || range.chained;

                    if (aggregate.details.size() < InlineDetailsPerFunction) {
                        std::string note;
                        if (decoded.prefix.length != 0) {
                            note = std::format("  [instruction starts {} byte(s) earlier (prefix {}), hook address corrected to {}+0x{:x}]",
                                decoded.prefix.length, DescribePrefix(decoded.prefix), ExeName, rva);
                        }
                        aggregate.details.push_back(std::format("{} at {}+0x{:x}  base {}{}{}",
                            pattern.id, ExeName, rva, decoded.reg, decoded.regCertain ? "" : "?", note));
                    }
                }

                grandTotal += wellFormed;

                const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - started).count();

                Emit(TagInline, std::format("{} {:<22} {:<38} raw {:>6} | well-formed {:>6} | attributed {:>6} | reg uncertain {:>4} | prefix-corrected {:>4} | {} ms",
                    pattern.id, pattern.text, pattern.meaning,
                    hits.size(), wellFormed, attributed, uncertainReg, corrected, elapsed));
            }

            Emit(TagInline, std::format("total: {} well-formed hit(s) spread over {} distinct function(s).",
                grandTotal, functions.size()));

            std::vector<const FunctionAggregate*> ranked;
            ranked.reserve(functions.size());
            for (const auto& item : functions)
                ranked.push_back(&item.second);

            // Ranked by how many DIFFERENT patterns a function contains: a function that
            // tests the gate flag and touches the matrices is a view function, whereas a
            // function with 40 hits of a single pattern is usually just a memcpy-ish loop.
            std::sort(ranked.begin(), ranked.end(), [](const FunctionAggregate* a, const FunctionAggregate* b) {
                if (a->distinct != b->distinct) return a->distinct > b->distinct;
                if (a->total != b->total) return a->total > b->total;
                return a->start < b->start;
            });

            Emit(TagInline, "ranking by number of DIFFERENT patterns, then by hit count:");
            Emit(TagInline, "rank | function RVA | size | hits | patterns | first 24 prolog bytes");

            const size_t listed = (std::min)(InlineTopFunctions, ranked.size());
            for (size_t i = 0; i < listed; ++i) {
                const FunctionAggregate& aggregate = *ranked[i];

                std::string patterns;
                for (size_t p = 0; p < InlinePatternCount; ++p) {
                    if (aggregate.counts[p] == 0) continue;
                    if (!patterns.empty()) patterns += ',';
                    patterns += std::format("{}x{}", InlinePatterns[p].id, aggregate.counts[p]);
                }

                Emit(TagInline, std::format("{:>2} | {}+0x{:<9x} | 0x{:<6x} | {:>4} | {:<34} | {}{}",
                    i + 1, ExeName, aggregate.start, aggregate.size, aggregate.total, patterns,
                    FormatProlog(aggregate.start, aggregate.size),
                    aggregate.chained ? "  [resolved through chained unwind info]" : ""));
            }

            if (ranked.size() > listed)
                Emit(TagInline, std::format("{} further function(s) not listed.", ranked.size() - listed));

            const size_t detailed = (std::min)(InlineDetailFunctions, ranked.size());
            for (size_t i = 0; i < detailed; ++i) {
                const FunctionAggregate& aggregate = *ranked[i];
                Emit(TagInline, std::format("---- detail {}: function {}+0x{:x} (size 0x{:x}, {} pattern(s), {} hit(s)) ----",
                    i + 1, ExeName, aggregate.start, aggregate.size, aggregate.distinct, aggregate.total));

                for (const std::string& detail : aggregate.details)
                    Emit(TagInline, std::format("    {}", detail));

                if (aggregate.total > aggregate.details.size())
                    Emit(TagInline, std::format("    {} further hit(s) in this function not listed.",
                        aggregate.total - aggregate.details.size()));
            }

            Emit(TagInline, "reading the ranking: P1 together with P4/P5/P6/P7 (and ideally P8) on the SAME base register");
            Emit(TagInline, "is the view function we are looking for - flag gate plus matrix/position access on one object.");
            Emit(TagInline, "P3/P2 alone only prove that some substructure offset is used, that is not sufficient on its own.");
        }

        //
        // [BoR][ViewSite]
        //
        // P1e: the inline scan (part B) produced candidate addresses, not a signature.
        // Validating them means hooking them, and a signature per candidate would mean
        // a rebuild per candidate - so these hooks are placed by RVA straight from the
        // INI instead. That is deliberately build-specific: every site is checked
        // against the image size and against the executable sections first, and the
        // bytes actually found there are logged so a wrong address is obvious in the
        // log rather than a crash in the game.
        //
        // Everything the callback does is read-only: it takes the configured register
        // out of the safetyhook context, runs the same RangeIsReadable + SEH copy the
        // P1c hook uses, and formats the result. No register and no object byte is
        // ever written.
        //
        // Once a site has produced its first usable dump, the code around the hook is
        // written out as a hex dump as well. That is the raw material for a stable
        // signature later on - the bytes are snapshotted BEFORE the hook is installed,
        // because safetyhook overwrites the first bytes at the hook address.

        constexpr size_t   MaxViewSites          = 4;
        constexpr size_t   ViewSeenMax           = 20;   // upper bound of DiagCameraDumpFrames
        constexpr size_t   ViewSiteProbeBytes    = 16;
        constexpr uint32_t ViewSiteContextBefore = 0x60;
        constexpr uint32_t ViewSiteContextAfter  = 0x40;
        constexpr size_t   ViewSiteContextBytes  = ViewSiteContextBefore + ViewSiteContextAfter;

        struct ViewSite
        {
            uint32_t          rva = 0;
            int               regIndex = -1;
            const uint8_t*    address = nullptr;
            SafetyHookMid     hook{};
            // Sites start idle and are only armed once the hook really exists, so a
            // rejected site can never reach the callback.
            std::atomic<bool> idle{ true };

            std::mutex        seenMutex;
            const uint8_t*    seen[ViewSeenMax]{};
            size_t            seenCount = 0;
            bool              contextLogged = false;

            uint8_t           context[ViewSiteContextBytes]{};
            bool              contextValid = false;
        };

        ViewSite viewSites[MaxViewSites];
        size_t viewSiteCount = 0;
        std::atomic<bool> viewSitesFinished{ false };

        std::string_view TrimView(std::string_view text)
        {
            const size_t first = text.find_first_not_of(" \t\r\n");
            if (first == std::string_view::npos) return {};
            return text.substr(first, text.find_last_not_of(" \t\r\n") - first + 1);
        }

        int RegisterIndexFromName(std::string_view name)
        {
            for (int i = 0; i < 16; ++i)
                if (name == Reg64Names[i]) return i;
            return -1;
        }

        // "0x26980b0" and "26980b0" are both accepted; anything else is rejected.
        bool ParseHexRva(std::string_view text, uint32_t& out)
        {
            if (text.size() > 2 && (text[0] == '0') && (text[1] == 'x' || text[1] == 'X'))
                text.remove_prefix(2);
            if (text.empty() || text.size() > 8) return false;

            uint32_t value = 0;
            for (const char c : text) {
                int digit;
                if (c >= '0' && c <= '9') digit = c - '0';
                else if (c >= 'a' && c <= 'f') digit = c - 'a' + 10;
                else if (c >= 'A' && c <= 'F') digit = c - 'A' + 10;
                else return false;
                value = (value << 4) | static_cast<uint32_t>(digit);
            }

            out = value;
            return true;
        }

        uintptr_t ReadContextRegister(const SafetyHookContext& ctx, int index)
        {
            switch (index) {
            case 0:  return ctx.rax;
            case 1:  return ctx.rcx;
            case 2:  return ctx.rdx;
            case 3:  return ctx.rbx;
            case 4:  return ctx.rsp;
            case 5:  return ctx.rbp;
            case 6:  return ctx.rsi;
            case 7:  return ctx.rdi;
            case 8:  return ctx.r8;
            case 9:  return ctx.r9;
            case 10: return ctx.r10;
            case 11: return ctx.r11;
            case 12: return ctx.r12;
            case 13: return ctx.r13;
            case 14: return ctx.r14;
            case 15: return ctx.r15;
            default: return 0;
            }
        }

        int ViewSiteWantedDumps()
        {
            const int wanted = Config::DiagCameraDumpFrames.Get();
            return wanted < 1 ? 1 : (wanted > static_cast<int>(ViewSeenMax) ? static_cast<int>(ViewSeenMax) : wanted);
        }

        std::string DescribeViewSite(const ViewSite& site)
        {
            return std::format("{}+0x{:x} (register {})", ExeName, site.rva,
                site.regIndex >= 0 ? Reg64Names[site.regIndex] : "?");
        }

        void EmitViewSiteContext(const ViewSite& site)
        {
            Emit(TagViewSite, std::format("code context of site {}: -0x{:X} .. +0x{:X} around the hook address, as it was BEFORE the hook was installed.",
                DescribeViewSite(site), ViewSiteContextBefore, ViewSiteContextAfter));

            if (!site.contextValid) {
                Emit(TagViewSite, "  context not available: the window around the hook address is not fully inside the image.");
                return;
            }

            for (size_t offset = 0; offset < ViewSiteContextBytes; offset += 16) {
                std::string bytes;
                for (size_t i = 0; i < 16 && offset + i < ViewSiteContextBytes; ++i)
                    bytes += std::format("{:02X} ", site.context[offset + i]);

                const uint32_t rva = site.rva - ViewSiteContextBefore + static_cast<uint32_t>(offset);
                Emit(TagViewSite, std::format("  0x{:08x}  {}{}", rva, bytes,
                    offset == ViewSiteContextBefore ? " <== hook address" : ""));
            }
        }

        void NoteViewSiteIdle()
        {
            for (size_t i = 0; i < viewSiteCount; ++i)
                if (!viewSites[i].idle.load(std::memory_order_relaxed)) return;

            bool expected = false;
            if (viewSitesFinished.compare_exchange_strong(expected, true, std::memory_order_relaxed))
                Emit(TagViewSite, "all configured sites are idle now; no further view-site logging will happen.");
        }

        void ViewSiteHit(size_t index, SafetyHookContext& ctx)
        {
            ViewSite& site = viewSites[index];

            // Hot path: these sites can fire several times per frame per view, so an
            // exhausted site must cost exactly one relaxed load and nothing else.
            if (site.idle.load(std::memory_order_relaxed)) return;

            const auto* base = reinterpret_cast<const uint8_t*>(ReadContextRegister(ctx, site.regIndex));
            if (!base) return;

            const int wanted = ViewSiteWantedDumps();

            size_t slot = 0;
            {
                std::lock_guard<std::mutex> lock(site.seenMutex);
                for (size_t i = 0; i < site.seenCount; ++i)
                    if (site.seen[i] == base) return;

                if (site.seenCount >= static_cast<size_t>(wanted)) {
                    site.idle.store(true, std::memory_order_relaxed);
                    return;
                }

                slot = site.seenCount;
                site.seen[site.seenCount++] = base;
            }

            const bool dumped = DumpCameraObject(TagViewSite, static_cast<int>(slot), wanted,
                std::format("site {}", DescribeViewSite(site)), base);

            // The code context is the payload for the next step (a version tolerant
            // signature), so it is only worth writing once the site has proven that it
            // hands out a readable object at all.
            bool logContext = false;
            if (dumped) {
                std::lock_guard<std::mutex> lock(site.seenMutex);
                if (!site.contextLogged) {
                    site.contextLogged = true;
                    logContext = true;
                }
            }
            if (logContext)
                EmitViewSiteContext(site);

            if (slot + 1 >= static_cast<size_t>(wanted)) {
                // Flag-skip, never an unhook from inside the callback: destroying the
                // mid-hook while this thread still returns through its trampoline
                // would free the code under our feet.
                site.idle.store(true, std::memory_order_relaxed);
                Emit(TagViewSite, std::format("site {}: {} distinct object(s) dumped, the site is idle from now on.",
                    DescribeViewSite(site), wanted));
                NoteViewSiteIdle();
            }
        }

        template <size_t I>
        void ViewSiteCallback(SafetyHookContext& ctx) { ViewSiteHit(I, ctx); }

        using ViewSiteFn = void (*)(SafetyHookContext&);

        constexpr ViewSiteFn ViewSiteCallbacks[MaxViewSites] = {
            &ViewSiteCallback<0>, &ViewSiteCallback<1>, &ViewSiteCallback<2>, &ViewSiteCallback<3>
        };

        const SectionInfo* FindSection(const std::vector<SectionInfo>& sections, uint32_t rva)
        {
            for (const SectionInfo& section : sections)
                if (rva >= section.rva && rva < section.rva + section.size) return &section;
            return nullptr;
        }

        // The default sites point at "movups xmm, [reg+disp32]" and "lea r64,
        // [reg+disp32]". Anything else is only a warning: the whole point of this
        // diagnostic is that addresses come from the INI, so a deliberate experiment
        // must not be blocked - but it has to be visible in the log.
        bool LooksLikeIndexedAccess(const uint8_t* code)
        {
            size_t i = 0;
            if (code[0] == 0x66 || code[0] == 0xF2 || code[0] == 0xF3) ++i;    // movupd / movsd / movss
            if (code[i] >= 0x40 && code[i] <= 0x4F) {
                if (code[i + 1] == 0x8D) return true;                          // REX.W lea
                ++i;
            }
            if (code[i] == 0x0F && (code[i + 1] == 0x10 || code[i + 1] == 0x11)) return true; // mov*s load/store
            return false;
        }

        bool PrepareViewSite(ViewSite& site, size_t slot)
        {
            const auto* module = reinterpret_cast<const uint8_t*>(ExeModule);
            const uint32_t imageSize = GetImageSize(ExeModule);

            Emit(TagViewSite, std::format("site {}: rva 0x{:x}, register {}", slot + 1, site.rva,
                site.regIndex >= 0 ? Reg64Names[site.regIndex] : "?"));

            if (site.rva == 0 || !RvaInImage(site.rva, ViewSiteProbeBytes)) {
                Emit(TagViewSite, std::format("  rejected: 0x{:x}+0x{:X} is outside the image (SizeOfImage 0x{:x}).",
                    site.rva, ViewSiteProbeBytes, imageSize));
                return false;
            }

            const std::vector<SectionInfo> sections = GetSections(ExeModule);
            const SectionInfo* section = FindSection(sections, site.rva);
            if (!section) {
                Emit(TagViewSite, std::format("  rejected: 0x{:x} lies in no section of the image.", site.rva));
                return false;
            }
            if (!(section->characteristics & IMAGE_SCN_MEM_EXECUTE)) {
                Emit(TagViewSite, std::format("  rejected: 0x{:x} lies in section {} which is not executable (characteristics 0x{:08x}).",
                    site.rva, section->name, section->characteristics));
                return false;
            }

            site.address = module + site.rva;

            // Prefix check before anything else: an RVA copied out of an earlier scan can
            // point one or two bytes past the real instruction start, and hooking there
            // makes safetyhook relocate a different instruction than the game executes
            // (Addendum 4). The correction is applied to the RVA itself so every later log
            // line - context dump included - talks about the real instruction.
            {
                const bool sseOpcode = site.address[0] == 0x0F;
                const InstructionPrefix prefix = DecodePrefix(site.address, sseOpcode);
                if (prefix.length != 0) {
                    const uint32_t correctedRva = site.rva - static_cast<uint32_t>(prefix.length);
                    Emit(TagViewSite, std::format("  !! instruction starts {} byte(s) earlier (prefix {}), hook address corrected to {}+0x{:x} (was 0x{:x}).",
                        prefix.length, DescribePrefix(prefix), ExeName, correctedRva, site.rva));
                    site.rva = correctedRva;
                    site.address = module + site.rva;
                }
                else {
                    Emit(TagViewSite, "  prefix check: no 66/F2/F3 or REX byte in front of the address, it is already an instruction start.");
                }
            }

            std::string bytes;
            for (size_t i = 0; i < ViewSiteProbeBytes; ++i)
                bytes += std::format("{:02X} ", site.address[i]);
            Emit(TagViewSite, std::format("  section {}, first {} byte(s): {}", section->name, ViewSiteProbeBytes, bytes));

            if (LooksLikeIndexedAccess(site.address))
                Emit(TagViewSite, "  instruction check: ok, this looks like an indexed load/lea as expected.");
            else
                Emit(TagViewSite, "  WARNING: this does not look like a movups/lea with a base register - hooking anyway, the address came from the INI.");

            // Snapshot before hooking: safetyhook patches the bytes at the hook
            // address, so reading them later would show the jump, not the game code.
            if (site.rva >= ViewSiteContextBefore && RvaInImage(site.rva - ViewSiteContextBefore, ViewSiteContextBytes)) {
                memcpy(site.context, module + site.rva - ViewSiteContextBefore, ViewSiteContextBytes);
                site.contextValid = true;
            }

            site.hook = safetyhook::create_mid(const_cast<uint8_t*>(site.address), ViewSiteCallbacks[slot]);
            if (!site.hook) {
                Emit(TagViewSite, "  rejected: safetyhook could not install the mid-hook.");
                site.address = nullptr;
                site.contextValid = false;
                return false;
            }

            site.idle.store(false, std::memory_order_relaxed);
            Emit(TagViewSite, std::format("  mid-hook installed; dumping the first {} DISTINCT object(s) seen in {}.",
                ViewSiteWantedDumps(), Reg64Names[site.regIndex]));
            return true;
        }

        void InstallViewSiteHooks()
        {
            Emit(TagViewSite, "View-site validation (read-only mid-hooks on addresses configured in the INI).");

            const std::string configured = Config::DiagViewSites.Get();
            Emit(TagViewSite, std::format("ViewSites = {}", configured));

            size_t entry = 0;
            for (size_t start = 0; start <= configured.size();) {
                const size_t comma = configured.find(',', start);
                const std::string_view field = TrimView(std::string_view(configured).substr(
                    start, comma == std::string::npos ? std::string::npos : comma - start));
                start = comma == std::string::npos ? configured.size() + 1 : comma + 1;

                if (field.empty()) continue;
                ++entry;

                if (viewSiteCount >= MaxViewSites) {
                    Emit(TagViewSite, std::format("WARNING: entry {} (\"{}\") ignored, at most {} site(s) are supported.",
                        entry, field, MaxViewSites));
                    continue;
                }

                const size_t colon = field.find(':');
                if (colon == std::string_view::npos) {
                    Emit(TagViewSite, std::format("WARNING: entry {} (\"{}\") skipped, expected <hex-rva>:<register>.", entry, field));
                    continue;
                }

                const std::string_view rvaText = TrimView(field.substr(0, colon));
                const std::string_view regText = TrimView(field.substr(colon + 1));

                uint32_t rva = 0;
                if (!ParseHexRva(rvaText, rva)) {
                    Emit(TagViewSite, std::format("WARNING: entry {} (\"{}\") skipped, \"{}\" is not a 32 bit hex offset.", entry, field, rvaText));
                    continue;
                }

                const int regIndex = RegisterIndexFromName(ToLower(std::string(regText)));
                if (regIndex < 0) {
                    Emit(TagViewSite, std::format("WARNING: entry {} (\"{}\") skipped, \"{}\" is not one of rax,rcx,rdx,rbx,rsp,rbp,rsi,rdi,r8..r15.",
                        entry, field, regText));
                    continue;
                }

                ViewSite& site = viewSites[viewSiteCount];
                site.rva = rva;
                site.regIndex = regIndex;

                if (PrepareViewSite(site, viewSiteCount)) {
                    ++viewSiteCount;
                }
                else {
                    // Fail-closed: the slot stays unarmed and is reused by the next
                    // entry. ViewSite holds a mutex, so it is reset field by field.
                    site.rva = 0;
                    site.regIndex = -1;
                    site.address = nullptr;
                    site.contextValid = false;
                }
            }

            if (viewSiteCount == 0) {
                Emit(TagViewSite, "no usable site configured, nothing is hooked.");
                return;
            }

            Emit(TagViewSite, std::format("{} site(s) armed. Reading the result: a site whose dump reports populated matrices with a", viewSiteCount));
            Emit(TagViewSite, "plausible fovY/aspect is holding the real view object in the configured register.");
        }

        //
        // [BoR][ViewState]
        //
        // P2: the first piece of the actual port. Two things change compared with the
        // ViewSite validation above.
        //
        // 1. The site is resolved by SIGNATURE instead of a hard RVA, so a game patch that
        //    moves the code does not silently point the hook at something else. Both
        //    signatures are gated on exactly one match; anything else aborts (fail-closed).
        // 2. The callback no longer logs. It hands the object pointer to ViewState::Publish
        //    and returns - that runs several times per frame on the render thread, so it
        //    must not allocate, format or lock anything expensive.
        //
        // The two signatures come from the code around the two verified sites of Addendum 4:
        //
        //   site B (primary)   exe+0x2698223
        //     0F 10 87 08 0B 00 00      movups xmm0, [rdi+0xB08]     camera world position
        //     0F 29 65 90               movaps [rbp-0x70], xmm4      stack spill
        //     0F 11 86 B0 04 00 00      movups [rsi+0x4B0], xmm0
        //     F2 0F 10 8F 18 0B 00 00   movsd  xmm1, [rdi+0xB18]
        //     F2 0F 11 8E C0 04 00 00   movsd  [rsi+0x4C0], xmm1
        //
        //   site A (fallback)  exe+0x26980af  - note the F2, the byte the P1d scan missed
        //     F2 0F 10 A7 F0 04 00 00      movsd xmm4, [rdi+0x4F0]   first ViewMatrix element
        //     F2 44 0F 10 87 10 05 00 00   movsd xmm8, [rdi+0x510]
        //     F2 0F 10 87 F8 04 00 00      movsd xmm0, [rdi+0x4F8]
        //
        // What is wildcarded and why: every ModR/M byte is a wildcard, because it encodes
        // register allocation, and register allocation is the first thing a recompile
        // changes. The stack spill "0F 29 65 90" additionally has its disp8 wildcarded - the
        // stack frame layout is build specific, only the fact that a movaps spill sits
        // between the two loads is stable. What stays fixed are the opcodes and the four
        // structure displacements 0xB08 / 0x4B0 / 0xB18 / 0x4C0 (site B) resp. 0x4F0 / 0x510
        // / 0x4F8 (site A): those are field offsets of the view object, and Addendum 1
        // already showed that this build shares its class layout with the Steam build even
        // though it shares none of its code generation. The base register is not baked into
        // the pattern either - it is decoded from the ModR/M byte at runtime, so the same
        // signature still works if the compiler picks a register other than rdi.

        struct CameraSiteSignature
        {
            const char* id;
            const char* pattern;
            size_t      anchor;              // index of the memchr anchor byte
            size_t      modrm;               // ModR/M byte that names the base register
            bool        patternIncludesPrefix; // pattern already starts at the SSE prefix
            uint32_t    knownGoodRva;        // verified in this build, for cross-checking only
            const char* meaning;
        };

        constexpr size_t CameraSiteCount = 2;

        const CameraSiteSignature CameraSiteSignatures[CameraSiteCount] = {
            { "site-B",
              "0F 10 ?? 08 0B 00 00 0F 29 ?? ?? 0F 11 ?? B0 04 00 00 F2 0F 10 ?? 18 0B 00 00 F2 0F 11 ?? C0 04 00 00",
              4, 2, false, 0x2698223, "movups xmm, [view+0xB08] - camera world position" },
            { "site-A",
              "F2 0F 10 ?? F0 04 00 00 F2 44 0F 10 ?? 10 05 00 00 F2 0F 10 ?? F8 04 00 00",
              4, 3, true, 0x26980af, "movsd xmm, [view+0x4F0] - first element of the ViewMatrix" },
        };

        struct ResolvedCameraSite
        {
            bool           ok = false;
            const uint8_t* address = nullptr;
            uint32_t       rva = 0;
            int            regIndex = -1;
            const char*    id = "";
        };

        ResolvedCameraSite ResolveCameraSite(const CameraSiteSignature& sig)
        {
            ResolvedCameraSite out{};
            const auto* module = reinterpret_cast<const uint8_t*>(ExeModule);

            const std::vector<PatternByte> parsed = ParsePattern(sig.pattern);
            const std::vector<const uint8_t*> hits = ScanAllOccurrences(parsed, sig.anchor);

            Emit(TagViewState, std::format("{}: {} bytes, {} match(es) - {}",
                sig.id, parsed.size(), hits.size(), sig.meaning));
            Emit(TagViewState, std::format("{}: pattern = {}", sig.id, sig.pattern));

            if (hits.size() != 1) {
                Emit(TagViewState, std::format("{}: REJECTED, exactly 1 match is required (fail-closed).", sig.id));
                for (size_t i = 0; i < hits.size() && i < MaxLoggedHits; ++i)
                    Emit(TagViewState, std::format("{}:   match at {}+0x{:x}", sig.id, ExeName,
                        static_cast<uint32_t>(hits[i] - module)));
                return out;
            }

            const uint8_t* match = hits.front();
            const uint8_t modrm = match[sig.modrm];
            if ((modrm & 0xC0) != 0x80) {
                Emit(TagViewState, std::format("{}: REJECTED, ModR/M 0x{:02X} is not [base+disp32].", sig.id, modrm));
                return out;
            }
            if ((modrm & 0x07) == 0x04) {
                Emit(TagViewState, std::format("{}: REJECTED, ModR/M 0x{:02X} would need a SIB byte.", sig.id, modrm));
                return out;
            }

            const uint8_t* start = match;
            bool rexB = false;

            if (sig.patternIncludesPrefix) {
                Emit(TagViewState, std::format("{}: the pattern starts at its own SSE prefix, no correction needed.", sig.id));
            }
            else {
                const InstructionPrefix prefix = DecodePrefix(match, true);
                if (prefix.length != 0) {
                    start = match - prefix.length;
                    rexB = prefix.rexB;
                    Emit(TagViewState, std::format("{}: instruction starts {} byte(s) earlier (prefix {}), hook address corrected to {}+0x{:x} (match was 0x{:x}).",
                        sig.id, prefix.length, DescribePrefix(prefix), ExeName,
                        static_cast<uint32_t>(start - module), static_cast<uint32_t>(match - module)));
                }
                else {
                    Emit(TagViewState, std::format("{}: no 66/F2/F3 or REX byte in front of the match, the address is already an instruction start.", sig.id));
                }
            }

            out.ok = true;
            out.address = start;
            out.rva = static_cast<uint32_t>(start - module);
            out.regIndex = (modrm & 0x07) | (rexB ? 8 : 0);
            out.id = sig.id;

            Emit(TagViewState, std::format("{}: resolved to {}+0x{:x}, base register {} (decoded from ModR/M 0x{:02X}).",
                sig.id, ExeName, out.rva, Reg64Names[out.regIndex], modrm));
            Emit(TagViewState, out.rva == sig.knownGoodRva
                ? std::format("{}: matches the known-good RVA 0x{:x} of the build this signature was written for.", sig.id, sig.knownGoodRva)
                : std::format("{}: WARNING - does NOT match the known-good RVA 0x{:x}. Either the game was patched or the signature drifted; the dumps below decide.",
                    sig.id, sig.knownGoodRva));
            return out;
        }

        SafetyHookMid viewStateHook{};
        int viewStateRegIndex = -1;

        // Hot path. One register read and one call, nothing else - no logging, no
        // allocation, no formatting. Everything expensive lives in the 2 second reporter.
        void ViewStateCallback(SafetyHookContext& ctx)
        {
            ViewState::Publish(reinterpret_cast<const void*>(ReadContextRegister(ctx, viewStateRegIndex)));
        }

        constexpr int  ViewStateMaxLines = 30;
        constexpr int  ViewStateMaxSilentNotices = 5;
        constexpr int  ViewStateMaxTicks = 600;    // 20 minutes at 2s, so the thread cannot linger
        constexpr DWORD ViewStateIntervalMs = 2000;

        DWORD __stdcall ViewStateReport(void*)
        {
            int lines = 0;
            int notices = 0;
            bool havePrevious = false;
            double previousPos[3]{};

            for (int tick = 0; tick < ViewStateMaxTicks && lines < ViewStateMaxLines; ++tick) {
                Sleep(ViewStateIntervalMs);

                ViewState::Snapshot snap{};
                if (!ViewState::GetCurrent(snap)) {
                    if (notices < ViewStateMaxSilentNotices) {
                        ++notices;
                        const ViewState::PublishCounters counters = ViewState::TakePublishCounters();
                        Emit(TagViewState, std::format("no snapshot yet ({} s in), publishes since last line: {} (stored {}). Expected until the renderer is up; note the game starts on FSR1, DLSS has to be selected in the menu.",
                            (tick + 1) * 2, counters.calls, counters.stored));
                    }
                    continue;
                }

                const double dx = snap.cameraPos[0] - previousPos[0];
                const double dy = snap.cameraPos[1] - previousPos[1];
                const double dz = snap.cameraPos[2] - previousPos[2];
                const double moved = havePrevious ? std::sqrt(dx * dx + dy * dy + dz * dz) : 0.0;

                ViewState::Snapshot prev{};
                const bool hasPrev = ViewState::GetPrevious(prev);

                // Read last, so the counters cover everything up to this line. They are the
                // difference between "the hook stopped firing" and "the hook fires and the
                // frame selection discards the data" - a stalled camera position alone
                // cannot tell those two apart.
                const ViewState::PublishCounters counters = ViewState::TakePublishCounters();

                Emit(TagViewState, std::format(
                    "frame {} | px {} ({}x{}) rect {},{},{},{} | fovY {:.3f} aspect {:.4f} near {:.3f} | cam {: .3f} {: .3f} {: .3f} | moved since last line: {} | publishes since last line: {} (stored {}) | prev-frame snapshot: {}",
                    snap.frameIndex, snap.pixelCount,
                    snap.rect[2] - snap.rect[0], snap.rect[3] - snap.rect[1],
                    snap.rect[0], snap.rect[1], snap.rect[2], snap.rect[3],
                    snap.fovY, snap.aspect, snap.nearPlane,
                    snap.cameraPos[0], snap.cameraPos[1], snap.cameraPos[2],
                    havePrevious ? std::format("{}  (d = {:.3f})", moved > 1e-6 ? "yes" : "NO", moved) : std::string("first line"),
                    counters.calls, counters.stored,
                    hasPrev ? std::format("frame {}", prev.frameIndex) : "none yet"));

                previousPos[0] = snap.cameraPos[0];
                previousPos[1] = snap.cameraPos[1];
                previousPos[2] = snap.cameraPos[2];
                havePrevious = true;
                ++lines;
            }

            Emit(TagViewState, std::format("reporter finished after {} snapshot line(s); the collector keeps running silently.", lines));
            return 0;
        }

        void InstallViewStateCollector()
        {
            Emit(TagViewState, "Snapshot collector (P2): signature-resolved camera site, publishing read-only view snapshots.");

            uint32_t hookRva  = 0;
            int      hookReg  = -1;
            std::string hookOrigin;

            // [DLSSG] CameraSiteOverride - the escape hatch for a build whose camera
            // routine both signatures miss (a Steam build, a fresh patch): the RVA and
            // the register are read out of a diagnostic run's log on that build and go
            // into the INI, no rebuild needed. Same "<hex-rva>:<register>" format as
            // [Diagnostics] ViewSites. Invalid values fall back to the scan, loudly.
            const std::string overrideText = Config::DlssgCameraSiteOverride.Get();
            if (!overrideText.empty()) {
                const size_t colon = overrideText.find(':');
                uint32_t overrideRva = 0;
                int overrideReg = -1;
                if (colon != std::string::npos) {
                    if (!ParseHexRva(TrimView(std::string_view(overrideText).substr(0, colon)), overrideRva))
                        overrideRva = 0;
                    overrideReg = RegisterIndexFromName(
                        ToLower(std::string(TrimView(std::string_view(overrideText).substr(colon + 1)))));
                }

                if (overrideRva != 0 && overrideReg >= 0 && RvaInImage(overrideRva, 16)) {
                    hookRva    = overrideRva;
                    hookReg    = overrideReg;
                    hookOrigin = "the INI override (CameraSiteOverride)";
                    Emit(TagViewState, std::format("CameraSiteOverride = {} - the signature scan is skipped.", overrideText));
                }
                else {
                    Emit(TagViewState, std::format("CameraSiteOverride = \"{}\" is invalid (expected <hex-rva>:<register> "
                                                   "inside the image) - falling back to the signature scan.", overrideText));
                }
            }

            if (hookOrigin.empty()) {
                Emit(TagViewState, "Both signatures are evaluated so the log documents both; site B is used when it resolves, otherwise site A.");

                ResolvedCameraSite resolved[CameraSiteCount];
                for (size_t i = 0; i < CameraSiteCount; ++i)
                    resolved[i] = ResolveCameraSite(CameraSiteSignatures[i]);

                const ResolvedCameraSite* chosen = nullptr;
                for (size_t i = 0; i < CameraSiteCount && !chosen; ++i)
                    if (resolved[i].ok) chosen = &resolved[i];

                if (!chosen) {
                    Emit(TagViewState, "aborted: neither signature resolved to exactly one usable site. Nothing is hooked (fail-closed).");
                    Emit(TagViewState, "  Escape hatch: [DLSSG] CameraSiteOverride = <hex-rva>:<register> hooks a known site directly.");
                    return;
                }

                hookRva    = chosen->rva;
                hookReg    = chosen->regIndex;
                hookOrigin = chosen->id;
            }

            viewStateRegIndex = hookReg;
            viewStateHook = safetyhook::create_mid(
                const_cast<uint8_t*>(reinterpret_cast<const uint8_t*>(ExeModule) + hookRva), ViewStateCallback);
            if (!viewStateHook) {
                Emit(TagViewState, std::format("aborted: safetyhook could not install the mid-hook at {}+0x{:x}.", ExeName, hookRva));
                viewStateRegIndex = -1;
                return;
            }

            Emit(TagViewState, std::format("using {} at {}+0x{:x}, reading the view object from {}. Mid-hook installed, read-only.",
                hookOrigin, ExeName, hookRva, Reg64Names[hookReg]));
            Emit(TagViewState, "Snapshots are validated before they are stored (finite matrices, orthonormal view 3x3, fovY 10..170, aspect 0.2..5.0, rect 1..0x4000);");
            Emit(TagViewState, "the largest view of a frame wins, exactly like the NativeDLSSG proxy, so shadow and reflection views drop out on their own.");
            Emit(TagViewState, std::format("A line follows every {} s, at most {}. Live proof: cam must change while the camera moves, and stay put while it does not.",
                ViewStateIntervalMs / 1000, ViewStateMaxLines));
            Emit(TagViewState, "Each line also reports how often Publish() ran and how often a snapshot was stored since the previous line:");
            Emit(TagViewState, "publishes > 0 with stored = 0 means the hook fires but the frame selection rejects everything; publishes = 0 means the hook itself went quiet.");

            if (HANDLE thread = CreateThread(nullptr, 0, ViewStateReport, nullptr, 0, nullptr))
                CloseHandle(thread);
            else
                Emit(TagViewState, "WARNING: could not start the reporter thread; the collector runs, but nothing will be logged.");
        }

        //
        // [BoR][UE]
        //

        bool ContainsBytes(const uint8_t* needle, size_t length)
        {
            if (length == 0) return false;

            for (const SectionInfo& section : GetSections(ExeModule)) {
                if (section.size < length) continue;

                const uint8_t* cursor = section.data;
                size_t remaining = section.size - length + 1;

                while (remaining > 0) {
                    const auto* found = static_cast<const uint8_t*>(memchr(cursor, needle[0], remaining));
                    if (!found) break;

                    if (memcmp(found, needle, length) == 0) return true;

                    remaining -= static_cast<size_t>(found - cursor) + 1;
                    cursor = found + 1;
                }
            }
            return false;
        }

        std::string ScanForName(std::string_view name)
        {
            const bool ascii = ContainsBytes(reinterpret_cast<const uint8_t*>(name.data()), name.size());

            const std::wstring wide = Utf8ToWide(name);
            const bool utf16 = ContainsBytes(reinterpret_cast<const uint8_t*>(wide.data()), wide.size() * sizeof(wchar_t));

            if (ascii && utf16) return "wide+ascii";
            if (utf16) return "wide";
            if (ascii) return "ascii";
            return "none";
        }

        constexpr const char* NegativeControl = "r.BoR.DefinitivNichtVorhanden";

        constexpr const char* CVarNames[] = {
            "r.FidelityFX.FI.Enabled",
            "r.FidelityFX.FI.OverrideSwapChainDX12",
            "r.FidelityFX.FI.AllowAsyncWorkloads",
            "r.FidelityFX.FI.UpdateGlobalFrameTime",
            "r.FidelityFX.FSR3.UseNativeDX12",
            "r.FidelityFX.FSR3.QualityMode",
            "r.FidelityFX.FSR3.Sharpness",
            "r.NGX.Enable",
            "r.NGX.DLSS.Enable",
            "r.NGX.DLSS.Quality",
            "r.NGX.Reflex.Mode",
            "r.Streamline.Reflex.Mode",
            "r.Reflex.Mode",
            "r.XeSS.Enabled",
            "r.XeSS.Quality",
            "r.TSR.ShadingRejection.Flickering", // control: should exist in UE5
            "r.ScreenPercentage",                // positive control
            NegativeControl                      // negative control
        };

        void RunConsoleCommand(SDK::UObject* world, const std::wstring& command)
        {
            SDK::UKismetSystemLibrary::ExecuteConsoleCommand(world, SDK::FString(command.c_str()), nullptr);
        }

        void ProbeCVars()
        {
            SDK::UEngine* engine = nullptr;
            SDK::UWorld* world = nullptr;

            for (int i = 0; i < EngineWaitAttempts; ++i) {
                engine = SDK::UEngine::GetEngine();
                if (engine && engine->GameViewport && engine->GameViewport->World) {
                    world = engine->GameViewport->World;
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }

            if (!world) {
                Emit(TagUE, "Aborted: no UEngine/GameViewport/World after 60 seconds.");
                return;
            }

            Emit(TagUE, "CVar survey: name | string | probe | original value");

            for (const char* name : CVarNames) {
                const std::string stringSignal = ScanForName(name);

                const std::wstring wideName = Utf8ToWide(name);
                const SDK::FString variable(wideName.c_str());

                const float originalFloat = SDK::UKismetSystemLibrary::GetConsoleVariableFloatValue(variable);
                const int32_t originalInt = SDK::UKismetSystemLibrary::GetConsoleVariableIntValue(variable);
                const int32_t sentinel = (originalInt != 7) ? 7 : 8;

                RunConsoleCommand(world, std::format(L"{} {}", wideName, sentinel));
                std::this_thread::sleep_for(std::chrono::milliseconds(50));

                const int32_t probedInt = SDK::UKismetSystemLibrary::GetConsoleVariableIntValue(variable);
                const float probedFloat = SDK::UKismetSystemLibrary::GetConsoleVariableFloatValue(variable);
                const bool writable = (probedInt == sentinel);

                // Restore unconditionally when anything moved, so a partial failure
                // (clamped, read-only, different type) still leaves the game untouched.
                bool restored = true;
                if (probedInt != originalInt || probedFloat != originalFloat) {
                    const bool integral = (static_cast<float>(originalInt) == originalFloat);
                    RunConsoleCommand(world, integral
                        ? std::format(L"{} {}", wideName, originalInt)
                        : std::format(L"{} {:g}", wideName, originalFloat));
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));

                    restored = (SDK::UKismetSystemLibrary::GetConsoleVariableFloatValue(variable) == originalFloat);
                }

                Emit(TagUE, std::format("{:<38} | string: {:<10} | probe: {:<48} | v0: int {} float {:g}{}",
                    name,
                    stringSignal,
                    writable ? "registered+writable" : "no-change (unregistered/read-only/clamped)",
                    originalInt,
                    originalFloat,
                    restored ? "" : "  !! RESTORE FAILED"));

                if (writable && std::string_view(name) == NegativeControl)
                    Emit(TagUE, "!! WARNING: the negative control reports writable - the probe mechanism is broken, ignore every writable result.");
            }

            Emit(TagUE, "CVar survey finished.");
        }

        const GfxInit::LogSink GfxInitSink  = [](std::string_view message) { Emit(TagGfxInit, message); };
        const GfxInit::LogSink SlStateSink  = [](std::string_view message) { Emit(TagSlState, message); };

        // The only sink that writes to both files. The [Upscaler] package is on by default
        // and therefore runs for players who never enable diagnostics; its lines have to be
        // in the normal mod log, where those players actually look. They stay in the diag
        // log too, because there they carry a timestamp relative to process start, which is
        // what makes "was the redirect in place before NGX asked?" answerable.
        const DlssUpgrade::LogSink UpscalerSink = [](std::string_view message) {
            Emit(TagUpscaler, message);
            LOG_INFO("Upscaler: {}", message);
        };

        // Which of the four [Upscaler] features need the machinery this thread installs.
        // Sharpness is deliberately absent: it is a console variable applied from the game
        // thread in camera.cpp and needs neither the loader detours nor NGX.
        bool UpscalerUpgradeWanted()
        {
            return Config::UpgradeDLSS
                || DlssUpgrade::ParseQuality(Config::UpscalerQuality.Get()) >= 0
                || DlssUpgrade::ParsePreset(Config::UpscalerPreset.Get()) != 0;
        }

        DWORD __stdcall Run(void*)
        {
            Emit(TagPE, std::format("{} v{} diagnostics, exe {} at 0x{:016x}, timestamp {}",
                FixName, FixVersion, ExeName, reinterpret_cast<uintptr_t>(ExeModule), Logger::GetModuleTimestamp(ExeModule)));

            // First thing in the thread, before any scan that could take seconds: the loader
            // detours have to be in place before the game touches D3D. Everything below is
            // allowed to be slow, this is not.
            //
            // The Streamline sinks are handed over first: the redirection can trigger
            // Streamline's initialisation from a game thread at any moment after it is armed,
            // and that initialisation must not be silent.
            Streamline::SetLogSinks(
                [](std::string_view message) { Emit(TagStreamline, message); },
                [](std::string_view message) { Emit(TagSlLog, message); });

            // Must land before the first EnsureInitialised - slInit runs once per process
            // and reads these while it builds sl::Preferences (Addendum 20).
            {
                Streamline::InitTuning slTuning{};
                slTuning.stripOtaFlags     = Config::DlssgSlNoOta;
                slTuning.manualHookingFlag = Config::DlssgSlManualHooking;
                slTuning.loadDlssFeature   = Config::DlssgSlLoadDlssFeature;
                slTuning.logLevel          = Config::DlssgSlLogLevel.Get();
                slTuning.applicationId     = Config::DlssgSlApplicationId.Get();
                Streamline::SetInitTuning(slTuning);
            }

            GfxInit::SetStateLogSink(SlStateSink);

            // [DLSSG] Enable = true is a user decision that must not depend on the four
            // diagnostics switches: frame generation pulls in every piece of
            // infrastructure it needs by itself. The individual [Diagnostics] switches
            // stay meaningful as dev overrides for bringing up single pieces in
            // isolation (e.g. the data pipeline without FG).
            const bool fgWanted          = Config::DlssgEnable;
            // The [Upscaler] package rides on the loader detours (DLL override) and on the
            // GetProcAddress detour (the NGX parameter factories), i.e. on mode 1 alone. It
            // deliberately does NOT pull in the redirection: nothing it does needs Streamline.
            const bool upscalerWanted    = UpscalerUpgradeWanted();
            const bool observeGraphics   = Config::DiagObserveGraphicsInit  || fgWanted || upscalerWanted;
            const bool redirectGraphics  = Config::DiagRedirectGraphicsInit || fgWanted;
            const bool streamlineProbe   = Config::DiagStreamlineProbe      || fgWanted;
            const bool collectViewState  = Config::DiagCollectViewState     || fgWanted;

            // P4, armed before the loader detours go in so the NGX entry points are already
            // covered the first time the game asks for them (~+11.6 s). Both pieces are a
            // precondition: without the GetProcAddress detour there is nothing to hook, and
            // without the redirection there is no Streamline device and no proxy swapchain,
            // so tags and constants would go nowhere.
            if (observeGraphics && redirectGraphics) {
                DlssG::Settings dlssgSettings{};
                dlssgSettings.enableFrameGeneration = Config::DlssgEnable;
                dlssgSettings.earlyEnable           = Config::DlssgEarlyEnable;
                dlssgSettings.frameTokenMode        = Config::DlssgFrameTokenMode.Get();
                dlssgSettings.enableReflex          = Config::DlssgEnableReflex;
                dlssgSettings.statePollSeconds      = Config::DlssgStatePollSeconds;
                dlssgSettings.tagHudLess            = Config::DlssgTagHudLess;
                dlssgSettings.hudLessAfterEvaluate  = Config::DlssgHudLessAfterEvaluate;
                dlssgSettings.submitFromPresent     = Config::DlssgSubmitFromPresent;
                dlssgSettings.optionsEveryFrame     = Config::DlssgOptionsEveryFrame;
                dlssgSettings.presentMarkers        = Config::DlssgPresentMarkers;
                dlssgSettings.requestVramEstimate   = Config::DlssgRequestVramEstimate;
                dlssgSettings.framesToGenerate      = Config::DlssgFramesToGenerate;
                dlssgSettings.reflexBoost           = Config::DlssgReflexBoost;
                dlssgSettings.reflexFpsLimit        = Config::DlssgReflexFpsLimit;
                dlssgSettings.fullscreenMenuDetection   = Config::DlssgFullscreenMenuDetection;
                dlssgSettings.showOnlyInterpolatedFrame = Config::DlssgShowOnlyInterpolatedFrame;
                dlssgSettings.retainResourcesWhenOff    = Config::DlssgRetainResourcesWhenOff;
                dlssgSettings.skipReset             = Config::DlssgSkipReset;
                dlssgSettings.uiRecomposition       = Config::DlssgUiRecomposition;
                dlssgSettings.motionVectorsDilated  = Config::DlssgMotionVectorsDilated.Get();
                dlssgSettings.motionVectorsJittered = Config::DlssgMotionVectorsJittered;
                dlssgSettings.nullTags              = Config::DlssgNullTags;
                dlssgSettings.renderSubmitMarkers   = Config::DlssgRenderSubmitMarkers;
                dlssgSettings.ownFgLimiter          = Config::DlssgOwnFgLimiter;

                DlssG::Configure(
                    [](std::string_view message) { Emit(TagNgx, message); },
                    [](std::string_view message) { Emit(TagDlssg, message); },
                    dlssgSettings);

                // P5, armed in the same breath and under the same two preconditions. The
                // factory hook is worthless without the redirection - there would be no
                // Streamline factory to hook - and the redirection reaches the first factory
                // within milliseconds of being armed, so this cannot wait for anything slow.
                SwapChainFix::Settings swapChainSettings{};
                swapChainSettings.minBackBuffers      = static_cast<unsigned>(Config::DlssgForceBackBufferCount);
                swapChainSettings.callBackBufferIndex = Config::DlssgCallBackBufferIndex;
                swapChainSettings.forceVsync          = Config::DlssgForceVsync;
                swapChainSettings.allowTearing        = Config::DlssgAllowTearing;
                swapChainSettings.setDlssgFeatureLoaded = Config::DlssgSlSetFeatureLoaded;

                SwapChainFix::Configure(
                    [](std::string_view message) { Emit(TagSwapChain, message); },
                    swapChainSettings);
            }
            // Armed before the loader detours go in, for the same reason DlssG is: the
            // redirection decision is made inside those detours, and _nvngx.dll can be
            // loaded at any moment after they exist.
            if (upscalerWanted) {
                DlssUpgrade::Settings upscaler{};
                upscaler.upgradeDll = Config::UpgradeDLSS;
                upscaler.quality    = DlssUpgrade::ParseQuality(Config::UpscalerQuality.Get());
                upscaler.preset     = DlssUpgrade::ParsePreset(Config::UpscalerPreset.Get());
                upscaler.ultraPerformancePercentage = Config::UpscalerUltraPerformance;

                // An unreadable name would otherwise silently mean "off", which is the one
                // outcome a user who typed something is not expecting.
                const std::string qualityRaw = ToLower(Config::UpscalerQuality.Get());
                const std::string presetRaw  = ToLower(Config::UpscalerPreset.Get());
                const bool qualityMeansOff = qualityRaw.empty() || qualityRaw == "off"
                                          || qualityRaw == "game" || qualityRaw == "default";
                const bool presetMeansOff  = presetRaw.empty() || presetRaw == "default" || presetRaw == "off";

                if (upscaler.quality < 0 && !qualityMeansOff) {
                    UpscalerSink(std::format("[Upscaler] QualityMode = \"{}\" is not a known value; the game's own "
                        "choice is used. Valid: Off, DLAA, Quality, Balanced, Performance, UltraPerformance.",
                        Config::UpscalerQuality.Get()));
                }
                if (upscaler.preset == 0 && !presetMeansOff) {
                    UpscalerSink(std::format("[Upscaler] RenderPreset = \"{}\" is not a known value; the game's own "
                        "preset is used. Valid: Default, A, B, C, D, E, F, J, K.",
                        Config::UpscalerPreset.Get()));
                }

                DlssUpgrade::Configure(UpscalerSink, upscaler);
            }

            if (observeGraphics)
                GfxInit::Observe(GfxInitSink);

            // Armed IMMEDIATELY, before the (slow) Streamline probe. The game creates its
            // device roughly 1.5 s into the process while slInit alone costs about 2 s, so
            // arming after the init would always arm too late. The initialisation is lazy
            // instead: the first redirected call performs it synchronously.
            if (redirectGraphics) {
                // Before arming: the mode decides which entry point the very first factory
                // call is forwarded to, and that call can arrive within milliseconds.
                std::string factoryMode = Config::DlssgFactoryMode.Get();
                std::transform(factoryMode.begin(), factoryMode.end(), factoryMode.begin(), ::tolower);

                const bool upgrade = factoryMode != "interpose";
                if (factoryMode != "interpose" && factoryMode != "upgrade") {
                    Emit(TagGfxInit, std::format("[DLSSG] FactoryMode = \"{}\" is not a known value; falling back to "
                                                 "\"upgrade\".", Config::DlssgFactoryMode.Get()));
                }

                Emit(TagGfxInit, upgrade
                    ? "[DLSSG] FactoryMode = upgrade: the game gets the REAL dxgi.dll factory and it is upgraded in "
                      "place with slUpgradeInterface. This is the route the reference run takes - the one on which "
                      "Streamline expands the swapchain for frame generation."
                    : "[DLSSG] FactoryMode = interpose: the game gets sl.interposer.dll's factory directly. The old "
                      "route; Streamline did not expand the swapchain on it.");

                GfxInit::SetFactoryUpgradeMode(upgrade);
                GfxInit::ArmRedirection(GfxInitSink);
            }

            if (Config::DiagDumpPESections)
                DumpPESections();

            DumpGraphicsModules();

            std::unordered_set<uintptr_t> known;
            if (Config::DiagDumpModules)
                known = DumpModules();

            if (Config::DiagScanCameraSignature)
                ScanCameraSignature();

            // Pure static analysis of the mapped image: no engine state is needed, so
            // the result is in the log as soon as the game reaches the main menu.
            if (Config::DiagScanViewFunctions)
                ScanViewFunctions();

            // Installed early on purpose: the renderer is not up yet, so the hook
            // simply waits for its first call instead of racing the scan.
            if (Config::DiagValidateCameraObject)
                InstallCameraValidationHook();

            // Same idea, but on the candidate addresses from the INI. Installed after
            // the static scans so their output is above it in the log.
            if (Config::DiagValidateViewSites)
                InstallViewSiteHooks();

            // Runs before the view state collector so the Streamline block stays together
            // in the log instead of being interleaved with the two-second snapshot lines.
            if (streamlineProbe)
                Streamline::Probe(
                    [](std::string_view message) { Emit(TagStreamline, message); },
                    [](std::string_view message) { Emit(TagSlLog, message); });

            // First real port component: resolves the camera site by signature and keeps a
            // validated view snapshot up to date. Still read-only, but unlike the
            // diagnostics above it is meant to stay.
            if (collectViewState)
                InstallViewStateCollector();

            if (Config::DiagProbeCVars)
                ProbeCVars();

            if (Config::DiagDumpModules && Config::DiagModuleWatchSeconds > 0)
                WatchModules(std::move(known), Config::DiagModuleWatchSeconds);

            Emit(TagPE, (cameraHook || viewSiteCount > 0 || viewStateHook)
                ? "Diagnostics thread finished; the read-only validation hook(s) stay installed and log on the game's own threads."
                : "Diagnostics finished.");
            return 0;
        }
    }

    void Init()
    {
        // Frame generation must not depend on the diagnostics master switch: its whole
        // runtime (redirection, NGX detour, Streamline, view state) is set up by the
        // thread below, and a user who sets [DLSSG] Enable = true has asked for exactly
        // that. The diag log stays on for those runs - it is where the Streamline and
        // DLSS-G lines go, and an FG problem without it is undebuggable.
        //
        // The [Upscaler] package is the third reason to start the thread, and the only one
        // that is on by DEFAULT. It therefore must NOT drag the diag log in with it: the
        // file is opened only for the two switches that ask for it, Emit() is a no-op while
        // it is closed, and the upscaler's own sink writes to the normal mod log as well.
        const bool wantDiagFile = Config::DiagEnabled || Config::DlssgEnable;
        if (!wantDiagFile && !UpscalerUpgradeWanted()) return;

        startTick = GetTickCount64();

        if (wantDiagFile) {
            const std::filesystem::path diagPath = FixPath / (FixName + ".diag.log");

            diagFile.open(diagPath, std::ios::trunc);
            if (!diagFile.is_open()) {
                LOG_ERROR("Diagnostics: Could not open {}.", diagPath.string());
                return;
            }

            LOG_INFO("{} -> {}",
                Config::DiagEnabled ? "Diagnostics enabled" : "Frame generation runtime (diagnostics off)",
                diagPath.string());
        }

        HANDLE thread = CreateThread(nullptr, 0, Run, nullptr, 0, nullptr);
        if (thread)
            CloseHandle(thread);
        else
            LOG_ERROR("Diagnostics: Could not start the diagnostics thread.");
    }
}
