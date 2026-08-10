#include "stdafx.h"
#include "memory.h"
#include "globals.h"

namespace Memory
{
    struct VerifyPair 
    {
        uint16_t offset;
        uint8_t  value;
    };

    struct ParsedPattern 
    {
        size_t anchorIdx;
        size_t size;
        size_t vpCount;
        uint8_t bytes[128];
        VerifyPair verifyPairs[128];
    };

    // https://github.com/0x1F9F1/mem/blob/b0e2652ff01c9364f69324592ecc7d62b532486f/include/mem/simd_scanner.h#L143-L168
    static constexpr uint8_t frequencies[256] = 
    {
        0xFF,0xFB,0xF2,0xEE,0xEC,0xE7,0xDC,0xC8,0xED,0xB7,0xCC,0xC0,0xD3,0xCD,0x89,0xFA,
        0xF3,0xD6,0x8D,0x83,0xC1,0xAA,0x7A,0x72,0xC6,0x60,0x3E,0x2E,0x98,0x69,0x39,0x7C,
        0xEB,0x76,0x24,0x34,0xF9,0x50,0x04,0x07,0xE5,0xAC,0x53,0x65,0x9B,0x4D,0x6D,0x5C,
        0xDA,0x93,0x7F,0xCB,0x92,0x49,0x43,0x09,0xBA,0x8E,0x1E,0x91,0x8A,0x5B,0x11,0xA1,
        0xE8,0xF5,0x9E,0xAD,0xEF,0xE6,0x79,0x7B,0xFE,0xE0,0x1F,0x54,0xE4,0xBD,0x7D,0x6A,
        0xDF,0x67,0x7E,0xA4,0xB6,0xAF,0x88,0xA0,0xC3,0xA9,0x26,0x77,0xD1,0x71,0x61,0xC2,
        0x9A,0xCA,0x29,0x9F,0xD8,0xE2,0xD0,0x6E,0xB4,0xB8,0x25,0x3C,0xBF,0x73,0xB5,0xCF,
        0xD4,0x01,0xCE,0xBE,0xF1,0xDB,0x52,0x37,0x9D,0x63,0x02,0x6B,0x80,0x45,0x2B,0x95,
        0xE1,0xC4,0x36,0xF0,0xD5,0xE3,0x57,0x9C,0xB1,0xF7,0x82,0xFC,0x42,0xF6,0x18,0x33,
        0xD2,0x48,0x05,0x0F,0x41,0x1D,0x03,0x27,0x70,0x10,0x00,0x08,0x55,0x16,0x2F,0x0E,
        0x94,0x35,0x2C,0x40,0x6F,0x3B,0x1C,0x28,0x90,0x68,0x81,0x4B,0x56,0x30,0x2A,0x3D,
        0x97,0x17,0x06,0x13,0x32,0x0B,0x5A,0x75,0xA5,0x86,0x78,0x4F,0x2D,0x51,0x46,0x5F,
        0xE9,0xDE,0xA2,0xDD,0xC9,0x4C,0xAB,0xBB,0xC7,0xB9,0x74,0x8F,0xF8,0x6C,0x85,0x8B,
        0xC5,0x84,0x8C,0x66,0x21,0x23,0x64,0x59,0xA3,0x87,0x44,0x58,0x3A,0x0D,0x12,0x19,
        0xAE,0x5E,0x3F,0x38,0x31,0x22,0x0A,0x14,0xF4,0xD9,0x20,0xB0,0xB2,0x1A,0x0C,0x15,
        0xB3,0x47,0x5D,0xEA,0x4A,0x1B,0x99,0xBC,0xD7,0xA6,0x62,0x4E,0xA8,0x96,0xA7,0xFD
    };

    alignas(64) static constexpr int8_t hexLookup[128] = 
    {
        -1,-1,-1,-1, -1,-1,-1,-1, -1,-1,-1,-1, -1,-1,-1,-1,
        -1,-1,-1,-1, -1,-1,-1,-1, -1,-1,-1,-1, -1,-1,-1,-1,
        -1,-1,-1,-1, -1,-1,-1,-1, -1,-1,-1,-1, -1,-1,-1,-1,
         0, 1, 2, 3,  4, 5, 6, 7,  8, 9,-1,-1, -1,-1,-1,-1,
        -1,10,11,12, 13,14,15,-1, -1,-1,-1,-1, -1,-1,-1,-1,
        -1,-1,-1,-1, -1,-1,-1,-1, -1,-1,-1,-1, -1,-1,-1,-1,
        -1,10,11,12, 13,14,15,-1, -1,-1,-1,-1, -1,-1,-1,-1,
        -1,-1,-1,-1, -1,-1,-1,-1, -1,-1,-1,-1, -1,-1,-1,-1
    };

    ParsedPattern ParsePattern(const char* sig) 
    {
        ParsedPattern res{ .anchorIdx = SIZE_MAX };
        size_t minFreq = SIZE_MAX;

        while (*sig) {
            if (*sig == ' ') { 
                sig++; 
                continue;
            }

            if (res.size >= std::size(res.bytes)) {
                res.anchorIdx = SIZE_MAX;
                return res;
            }
            
            if (*sig == '?') {
                res.bytes[res.size++] = 0xFF;
                sig += (sig[1] == '?') ? 2 : 1;
            } 
            else {
                uint8_t c1 = static_cast<uint8_t>(sig[0]);
                uint8_t c2 = static_cast<uint8_t>(sig[1]);

                int8_t high = (c1 < 128) ? hexLookup[c1] : -1;
                int8_t low  = (c2 < 128) ? hexLookup[c2] : -1;

                if (high != -1 && low != -1) {
                    uint8_t val = static_cast<uint8_t>((high << 4) | low);
                    uint16_t idx = static_cast<uint16_t>(res.size);
                    
                    res.bytes[res.size++] = val;
                    res.verifyPairs[res.vpCount++] = { idx, val };

                    if (frequencies[val] < minFreq) {
                        minFreq = frequencies[val];
                        res.anchorIdx = idx;
                    }
                    sig += 2;
                } 
                else {
                    sig++;
                }
            }
        }

        if (res.vpCount > 1) {
            std::sort(&res.verifyPairs[0], &res.verifyPairs[res.vpCount], 
                [](const VerifyPair& a, const VerifyPair& b) {
                    return frequencies[a.value] < frequencies[b.value];
                }
            );
        }

        return res;
    }

    __forceinline static bool VerifyMatch(const uint8_t* base, const VerifyPair* vp, size_t vpCount) 
    {
        if (vpCount > 1 && base[vp[1].offset] != vp[1].value) return false;
        if (vpCount > 2 && base[vp[2].offset] != vp[2].value) return false;
        if (vpCount > 3 && base[vp[3].offset] != vp[3].value) return false;

        for (size_t j = 4; j < vpCount; ++j) {
            if (base[vp[j].offset] != vp[j].value) return false;
        }

        return true;
    }

    std::vector<std::span<const uint8_t>> GetModuleSections(const void* module, bool scanAll) 
    {
        auto* base = static_cast<const uint8_t*>(module);
        auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
        
        std::vector<std::span<const uint8_t>> sections;
        auto* sec = IMAGE_FIRST_SECTION(nt);
        for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
            if (!scanAll && !(sec->Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
            sections.emplace_back(base + sec->VirtualAddress, sec->Misc.VirtualSize);
        }
        return sections;
    }

    template <size_t Size> struct SIMDTraits;

    // AVX2
    template <> struct SIMDTraits<32> 
    {
        using Reg = __m256i;
        static Reg Set1(char v) { return _mm256_set1_epi8(v); }
        static Reg Load(const void* p) { return _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p)); }
        static uint32_t Mask(Reg a, Reg b) { return static_cast<uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(a, b))); }
        static inline uint32_t GetNextBit(uint32_t m) { return _tzcnt_u32(m); }
    };

    // SSE2
    template <> struct SIMDTraits<16> 
    {
        using Reg = __m128i;
        static Reg Set1(char v) { return _mm_set1_epi8(v); }
        static Reg Load(const void* p) { return _mm_loadu_si128(reinterpret_cast<const __m128i*>(p)); }
        static uint32_t Mask(Reg a, Reg b) { return static_cast<uint32_t>(_mm_movemask_epi8(_mm_cmpeq_epi8(a, b))); }
        static inline uint32_t GetNextBit(uint32_t m) { unsigned long i; _BitScanForward(&i, m); return i; }
    };

    template <size_t ChunkSize>
    std::uint8_t* ExecuteSIMDScan(const void* module, const ParsedPattern& p, bool scanAll) 
    {
        using T = SIMDTraits<ChunkSize>;
        const auto needle = T::Set1(static_cast<char>(p.bytes[p.anchorIdx]));

        for (const auto& section : GetModuleSections(module, scanAll)) {
            if (section.size() < p.size) continue;
            
            const uint8_t* data = section.data();
            const size_t end = section.size() - p.size;
            
            for (size_t offset = 0; offset < end; ++offset) {
                if (offset + ChunkSize <= end) {
                    uint32_t mask = T::Mask(T::Load(data + offset + p.anchorIdx), needle);
                    while (mask) {
                        size_t pos = offset + T::GetNextBit(mask);
                        if (VerifyMatch(data + pos, p.verifyPairs, p.vpCount)) 
                            return const_cast<uint8_t*>(data + pos);
                        mask &= (mask - 1);
                    }
                    offset += (ChunkSize - 1);
                } 
                else if (data[offset + p.anchorIdx] == p.bytes[p.anchorIdx]) {
                    if (VerifyMatch(data + offset, p.verifyPairs, p.vpCount)) 
                        return const_cast<uint8_t*>(data + offset);
                }
            }
        }
        return nullptr;
    }

    static bool HasAVX2() 
    {
        int info[4];
        __cpuid(info, 0); 
        if (info[0] < 7) return false;
        __cpuid(info, 1); 
        if ((info[2] & (1 << 27)) == 0) return false;
        if ((_xgetbv(0) & 0x6) != 0x6) return false;
        __cpuidex(info, 7, 0); 
        return (info[1] & (1 << 5)) != 0; 
    }

    std::uint8_t* PatternScan(void* module, const char* signature, bool scanAll) {
        ParsedPattern p = ParsePattern(signature);
        if (p.anchorIdx == SIZE_MAX) return nullptr;

        static const bool hasAVX2 = HasAVX2();
        return hasAVX2 ? ExecuteSIMDScan<32>(module, p, scanAll) : ExecuteSIMDScan<16>(module, p, scanAll);
    }

    std::uint8_t* FindPattern(const char* label, HMODULE module, const char* moduleName, const char* pattern, bool scanAll)
    {
        if (!module) return nullptr;

        std::uint8_t* addr = Memory::PatternScan(module, pattern, scanAll);
        if (!addr) {
            LOG_ERROR("{}: Pattern scan failed. Pattern: {}", label, pattern);
            return nullptr;
        }

        LOG_INFO("{}: Address is {:s}+{:x}", label, moduleName, addr - reinterpret_cast<std::uint8_t*>(module));
        return addr;
    }

    std::uint8_t* GetRelativeAddr(std::uint8_t* address)
    {
        if (!address) return nullptr;

        std::int32_t offset = *reinterpret_cast<std::int32_t*>(address);
        return address + sizeof(offset) + offset;
    }
}

namespace Hook
{
    // Locates an IAT slot by NAME and overwrites it.
    //
    // The predecessor of this function looked the slot up by comparing the value it already
    // held against GetProcAddress(kernel32, name). That comparison is unreliable: the loader
    // binds a slot to whatever the export chain finally resolves to (a kernel32 forwarder
    // ends up pointing into kernelbase.dll), and any module that hooked the slot before us
    // has replaced the value outright. Either way the address never matches and no slot is
    // ever found - which is exactly what the last test run showed. Going through the name
    // table instead is what the import survey in gfxinit.cpp always did, and it works.
    //
    // targetModule == nullptr searches every descriptor, which covers the case where the
    // function is imported from an api-ms-win-core-libraryloader-*.dll API set rather than
    // from KERNEL32.dll.
    //
    // *originalOut receives the value the slot held BEFORE the patch. That pointer - not
    // GetProcAddress() - is what a detour has to forward to.
    // *matchedModuleOut receives the descriptor name that was hit; it points into the PE
    // image of callerModule and therefore stays valid for the lifetime of the process.
    bool HookIATByName(HMODULE callerModule, const char* targetModule, const char* functionName,
                       void* detourFunction, void** originalOut, const char** matchedModuleOut)
    {
        if (!callerModule || !functionName || !detourFunction) return false;

        auto* base = reinterpret_cast<std::uint8_t*>(callerModule);
        const auto* dosHeader = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        if (dosHeader->e_magic != IMAGE_DOS_SIGNATURE) return false;

        const auto* ntHeaders = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dosHeader->e_lfanew);
        if (ntHeaders->Signature != IMAGE_NT_SIGNATURE) return false;

        const IMAGE_DATA_DIRECTORY& dir = ntHeaders->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
        if (dir.VirtualAddress == 0 || dir.Size == 0) return false;

        const auto* imports = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress);

        // Terminator: a descriptor is the end marker only when it is entirely zeroed. The old
        // loop used `imports[i].Characteristics` (= OriginalFirstThunk), which is legitimately
        // 0 for a bound descriptor and made the walk stop early.
        for (size_t i = 0; imports[i].Name != 0 || imports[i].FirstThunk != 0; ++i) {
            if (imports[i].Name == 0 || imports[i].FirstThunk == 0) continue;

            const char* moduleName = reinterpret_cast<const char*>(base + imports[i].Name);
            if (targetModule && lstrcmpiA(moduleName, targetModule) != 0) continue;

            // The name table. Bound images have no OriginalFirstThunk; FirstThunk then still
            // holds the names until the loader snaps them, so it is the only source left.
            const DWORD nameTableRva = imports[i].OriginalFirstThunk ? imports[i].OriginalFirstThunk
                                                                     : imports[i].FirstThunk;

            const auto* nameThunk = reinterpret_cast<const IMAGE_THUNK_DATA64*>(base + nameTableRva);
            auto* addressThunk = reinterpret_cast<void**>(base + imports[i].FirstThunk);

            for (size_t t = 0; nameThunk[t].u1.AddressOfData != 0; ++t) {
                if (IMAGE_SNAP_BY_ORDINAL64(nameThunk[t].u1.Ordinal)) continue;   // no name to compare

                const auto* byName = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + nameThunk[t].u1.AddressOfData);
                if (strcmp(reinterpret_cast<const char*>(byName->Name), functionName) != 0) continue;

                void** slot = &addressThunk[t];

                DWORD oldState = 0;
                if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &oldState))
                    return false;

                if (originalOut)      *originalOut = *slot;
                if (matchedModuleOut) *matchedModuleOut = moduleName;

                *slot = detourFunction;

                VirtualProtect(slot, sizeof(void*), oldState, &oldState);
                return true;
            }
        }

        return false;
    }
}