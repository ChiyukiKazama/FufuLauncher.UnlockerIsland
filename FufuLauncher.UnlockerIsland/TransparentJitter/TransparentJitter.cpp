/*
Copyright (c) FufuLauncher Dev Team. All rights reserved.
Licensed under the AGPL-3.0 License.
*/
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <mutex>

#include "TransparentJitter.h"
#include "../Config/Config.h"
#include "../Core/Compatibility.h"
#include "../MinHook/MinHook.h"
#include "../Visual/Visual.h"

namespace TransparentJitter
{
    namespace
    {
#if defined(_M_X64)
        using SetJitterFlagFn = void(__fastcall*)(void*, uint8_t);

        struct EntryRange
        {
            uint32_t beginRva = 0;
            uint32_t endRva = 0;
        };

        struct SetterMatch
        {
            uint32_t cameraRva = 0;
            uint32_t boolSetterRva = 0;
            uint32_t pairHits = 0;
        };

        struct CallSite
        {
            size_t off = 0;
            uint32_t targetRva = 0;
            bool isMatrix = false;
            bool isBool = false;
            int imm = -1;
        };

        std::mutex g_InitMutex;
        SetJitterFlagFn g_OrigSetter = nullptr;
        std::atomic<bool> g_Enabled{false};
        std::atomic<bool> g_MinHookReady{false};
        std::atomic<bool> g_InstallAttempted{false};

        uint32_t ReadU32LE(const uint8_t* p)
        {
            return static_cast<uint32_t>(p[0]) |
                (static_cast<uint32_t>(p[1]) << 8) |
                (static_cast<uint32_t>(p[2]) << 16) |
                (static_cast<uint32_t>(p[3]) << 24);
        }

        bool FindNextHaltonHitSeh(const uint8_t* secPtr, size_t secSize, size_t startOff,
                                  size_t* outHitOff)
        {
            if (!secPtr || !outHitOff || secSize < 6) return false;
            const size_t limit = secSize - 6 + 1;
            if (startOff >= limit) return false;
            static constexpr uint8_t kHaltonCmp[6] = {0x81, 0xFA, 0xFE, 0xFF, 0xFF, 0x7F};
            __try
            {
                size_t offset = startOff;
                while (offset < limit)
                {
                    const void* found = std::memchr(secPtr + offset, 0x81, limit - offset);
                    if (!found) return false;
                    const size_t i = static_cast<const uint8_t*>(found) - secPtr;
                    if (std::memcmp(secPtr + i, kHaltonCmp, sizeof(kHaltonCmp)) == 0)
                    {
                        *outHitOff = i;
                        return true;
                    }
                    offset = i + 1;
                }
                return false;
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                return false;
            }
        }

        bool FindIl2CppSectionSeh(uint64_t exeBase, const uint8_t** outPtr,
                                  size_t* outSize, uint32_t* outRva)
        {
            if (exeBase == 0 || !outPtr || !outSize || !outRva) return false;
            __try
            {
                const uint8_t* base = reinterpret_cast<const uint8_t*>(exeBase);
                const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
                if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || dos->e_lfanew > 0x100000)
                    return false;
                const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
                if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
                const unsigned short count = nt->FileHeader.NumberOfSections;
                if (count == 0 || count > 256) return false;
                const auto* secs = reinterpret_cast<const IMAGE_SECTION_HEADER*>(
                    reinterpret_cast<const uint8_t*>(&nt->OptionalHeader) +
                    nt->FileHeader.SizeOfOptionalHeader);
                for (unsigned short i = 0; i < count; ++i)
                {
                    const IMAGE_SECTION_HEADER& s = secs[i];
                    if (std::strncmp(reinterpret_cast<const char*>(s.Name), "il2cpp", 8) != 0)
                        continue;
                    const uint32_t va = s.VirtualAddress;
                    size_t size = static_cast<size_t>(s.Misc.VirtualSize);
                    if (size == 0 || va + size > nt->OptionalHeader.SizeOfImage)
                        size = static_cast<size_t>(s.SizeOfRawData);
                    if (size == 0) return false;
                    *outPtr = base + va;
                    *outSize = size;
                    *outRva = va;
                    return true;
                }
                return false;
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                return false;
            }
        }

        // Resolve root function bounds via .pdata, following UNW_FLAG_CHAININFO (max 8 hops).
        bool ResolveRootEntrySeh(uint64_t exeBase, uint32_t rva, EntryRange& out)
        {
            bool ok = false;
            __try
            {
                DWORD64 imageBase = 0;
                auto* fn = RtlLookupFunctionEntry(static_cast<DWORD64>(exeBase) + rva, &imageBase, nullptr);
                if (!fn || imageBase != exeBase) return false;
                out.beginRva = static_cast<uint32_t>(fn->BeginAddress);
                out.endRva = static_cast<uint32_t>(fn->EndAddress);
                uint32_t unwindRva = fn->UnwindInfoAddress & ~1u;
                const uint8_t* base = reinterpret_cast<const uint8_t*>(exeBase);
                for (int hop = 0; hop < 8; ++hop)
                {
                    const uint8_t flags = static_cast<uint8_t>(base[unwindRva] >> 3);
                    if ((flags & 0x4u) == 0) break;
                    const uint8_t countOfCodes = base[unwindRva + 2];
                    const uint32_t aligned = (static_cast<uint32_t>(countOfCodes) + 1u) & ~1u;
                    const uint8_t* chain = base + unwindRva + 4 + aligned * 2;
                    out.beginRva = ReadU32LE(chain);
                    out.endRva = ReadU32LE(chain + 4);
                    unwindRva = ReadU32LE(chain + 8) & ~1u;
                }
                ok = out.endRva > out.beginRva;
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                ok = false;
            }
            return ok;
        }

        int ParseCallsiteImm(const uint8_t* code, size_t callOffset)
        {
            if (callOffset >= 2 && (code[callOffset - 2] == 0x31 || code[callOffset - 2] == 0x33) &&
                code[callOffset - 1] == 0xD2)
                return 0;
            if (callOffset >= 2 && code[callOffset - 2] == 0xB2)
                return static_cast<int>(code[callOffset - 1]);
            if (callOffset >= 5 && code[callOffset - 5] == 0xBA)
            {
                const int32_t imm = static_cast<int32_t>(ReadU32LE(code + callOffset - 4));
                return static_cast<int>(imm);
            }
            return -1;
        }

        size_t ScanFunctionCallsSeh(uint64_t exeBase, const uint8_t* fnBytes, size_t fnLen,
                                    uint32_t fnBeginRva, uint64_t imageSize,
                                    CallSite* sites, size_t maxSites)
        {
            static constexpr uint8_t kMatrixHead[16] = {
                0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83,
                0xEC, 0x20, 0x48, 0x8B, 0xFA, 0x48, 0x8B, 0xD9,
            };
            static constexpr uint8_t kBoolHead[19] = {
                0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20,
                0x0F, 0xB6, 0xFA, 0x48, 0x8B, 0xD9, 0x48, 0x85, 0xC9,
            };
            if (!fnBytes || !sites || maxSites == 0 || fnLen < 5) return 0;
            size_t siteCount = 0;
            __try
            {
                size_t j = 0;
                while (j + 5 <= fnLen && siteCount < maxSites)
                {
                    const void* found = std::memchr(fnBytes + j, 0xE8, fnLen - 4 - j);
                    if (!found) break;
                    j = static_cast<const uint8_t*>(found) - fnBytes;
                    const int32_t rel = static_cast<int32_t>(ReadU32LE(fnBytes + j + 1));
                    const int64_t targetRva = static_cast<int64_t>(fnBeginRva) + static_cast<int64_t>(j) + 5 + rel;
                    if (targetRva <= 0 ||
                        static_cast<uint64_t>(targetRva) + sizeof(kBoolHead) > imageSize)
                    {
                        ++j;
                        continue;
                    }
                    const uint8_t* targetPtr = reinterpret_cast<const uint8_t*>(
                        static_cast<uintptr_t>(exeBase) + static_cast<uintptr_t>(targetRva));
                    const bool isBool = std::memcmp(targetPtr, kBoolHead, sizeof(kBoolHead)) == 0;
                    const bool isMatrix = !isBool && std::memcmp(targetPtr, kMatrixHead, sizeof(kMatrixHead)) == 0;
                    if (isBool || isMatrix)
                    {
                        CallSite& s = sites[siteCount++];
                        s.off = j;
                        s.targetRva = static_cast<uint32_t>(targetRva);
                        s.isMatrix = isMatrix;
                        s.isBool = isBool;
                        s.imm = ParseCallsiteImm(fnBytes, j);
                    }
                    ++j;
                }
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                return 0;
            }
            return siteCount;
        }

        // Sequence: halton cmp constant (6B) inside ConfigureJitteredProjectionMatrix ->
        // direct E8 call -> Matrix4x4 setter(16B) followed within <=24B by const-false bool setter(19B).
        SetterMatch FindSetterPair(uint64_t exeBase, const uint8_t* secPtr, size_t secSize, uint32_t secRva)
        {
            SetterMatch result{};
            const uint64_t imageSize = Compatibility::GetImageSize();
            if (imageSize == 0) return result;

            EntryRange seen[64]{};
            size_t seenCount = 0;

            size_t hitOff = 0;
            size_t searchFrom = 0;
            while (FindNextHaltonHitSeh(secPtr, secSize, searchFrom, &hitOff))
            {
                searchFrom = hitOff + 1;
                const uint32_t hitRva = secRva + static_cast<uint32_t>(hitOff);
                EntryRange er{};
                if (!ResolveRootEntrySeh(exeBase, hitRva, er)) continue;
                if (er.endRva <= er.beginRva || er.beginRva < secRva || er.endRva > secRva + secSize) continue;
                bool dup = false;
                for (size_t d = 0; d < seenCount; ++d)
                {
                    if (seen[d].beginRva == er.beginRva)
                    {
                        dup = true;
                        break;
                    }
                }
                if (dup) continue;
                if (seenCount < sizeof(seen) / sizeof(seen[0]))
                    seen[seenCount++] = er;

                const uint8_t* fnBytes = secPtr + (er.beginRva - secRva);
                const size_t fnLen = static_cast<size_t>(er.endRva - er.beginRva);
                constexpr size_t kMaxCalls = 64;
                CallSite sites[kMaxCalls]{};
                const size_t siteCount = ScanFunctionCallsSeh(exeBase, fnBytes, fnLen, er.beginRva,
                                                              imageSize, sites, kMaxCalls);

                for (size_t a = 0; a < siteCount; ++a)
                {
                    if (!sites[a].isMatrix) continue;
                    for (size_t b = a + 1; b < siteCount; ++b)
                    {
                        if (sites[b].off - sites[a].off > 24u) break;
                        if (sites[b].isBool && sites[b].imm == 0)
                        {
                            ++result.pairHits;
                            result.cameraRva = er.beginRva;
                            result.boolSetterRva = sites[b].targetRva;
                        }
                    }
                }
            }
            return result;
        }

        void __fastcall HookSetTransparentJitter(void* camera, uint8_t value)
        {
            const uint8_t effective = g_Enabled.load(std::memory_order_relaxed) ? 1u : value;
            if (g_OrigSetter) g_OrigSetter(camera, effective);
        }

        void TryInstallLocked(bool enableNow)
        {
            if (g_InstallAttempted.exchange(true, std::memory_order_acq_rel))
                return;

            HMODULE mainMod = GetModuleHandleW(nullptr);
            const uint64_t exeBase = reinterpret_cast<uint64_t>(mainMod);
            const uint8_t* secPtr = nullptr;
            size_t secSize = 0;
            uint32_t secRva = 0;
            if (!FindIl2CppSectionSeh(exeBase, &secPtr, &secSize, &secRva))
            {
                std::cout << "[WARN] TransparentJitter il2cpp section not found.\n";
                return;
            }

            const SetterMatch match = FindSetterPair(exeBase, secPtr, secSize, secRva);
            if (match.pairHits != 1 || match.boolSetterRva == 0)
            {
                std::cout << "[WARN] TransparentJitter setter not unique (pair_hits="
                    << match.pairHits << ").\n";
                return;
            }

            const uintptr_t entryAddr = static_cast<uintptr_t>(exeBase) + match.boolSetterRva;
            DWORD64 imageBase = 0;
            auto* fn = RtlLookupFunctionEntry(entryAddr, &imageBase, nullptr);
            if (!fn || imageBase != exeBase || fn->BeginAddress != match.boolSetterRva)
            {
                std::cout << "[WARN] TransparentJitter bool setter entry mismatch.\n";
                return;
            }

            void* addr = reinterpret_cast<void*>(entryAddr);
            if (MH_CreateHook(addr, reinterpret_cast<void*>(&HookSetTransparentJitter),
                reinterpret_cast<void**>(&g_OrigSetter)) != MH_OK)
            {
                g_OrigSetter = nullptr;
                std::cout << "[WARN] TransparentJitter hook creation failed.\n";
                return;
            }
            LogOffset("TransparentJitter.Setter", addr, addr);
            if (enableNow && MH_EnableHook(addr) != MH_OK)
            {
                MH_RemoveHook(addr);
                g_OrigSetter = nullptr;
                std::cout << "[WARN] TransparentJitter hook enable failed.\n";
                return;
            }

            std::cout << "[SCAN] TransparentJitter hook ready (setter_rva=0x" << std::hex
                << match.boolSetterRva << ", camera_rva=0x" << match.cameraRva
                << std::dec << ").\n";
        }
#endif
    }

    void Init()
    {
#if defined(_M_X64)
        const bool enabled = Config::Get().enable_transparent_jitter;
        g_Enabled.store(enabled, std::memory_order_relaxed);
        g_MinHookReady.store(true, std::memory_order_release);
        if (enabled)
        {
            std::lock_guard<std::mutex> lock(g_InitMutex);
            TryInstallLocked(false);
        }
#endif
    }

    void SetEnabled(bool enabled)
    {
        g_Enabled.store(enabled, std::memory_order_relaxed);
#if defined(_M_X64)
        if (enabled && g_MinHookReady.load(std::memory_order_acquire) &&
            !g_InstallAttempted.load(std::memory_order_acquire))
        {
            std::lock_guard<std::mutex> lock(g_InitMutex);
            TryInstallLocked(true);
        }
#endif
    }
}
