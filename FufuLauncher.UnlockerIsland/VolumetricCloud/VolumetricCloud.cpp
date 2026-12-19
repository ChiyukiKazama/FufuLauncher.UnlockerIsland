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
#include <cstdio>
#include <cstring>
#include <iostream>
#include <mutex>

#include "VolumetricCloud.h"
#include "../Config/Config.h"
#include "../MinHook/MinHook.h"
#include "../Visual/Visual.h"

namespace VolumetricCloud
{
    namespace
    {
#if defined(_M_X64)
        using UseVolumetricCloudFn = void(__fastcall*)(void*, uint8_t);

        std::mutex g_InitMutex;
        std::atomic<bool> g_Enabled{false};
        std::atomic<bool> g_MinHookReady{false};
        std::atomic<bool> g_InstallAttempted{false};
        std::atomic<bool> g_Faulted{false};
        std::atomic<int> g_FaultCount{0};
        std::atomic<unsigned> g_LogCount{0};
        UseVolumetricCloudFn g_OrigSwitcherUse = nullptr;
        UseVolumetricCloudFn g_OrigByHeightUse = nullptr;

        struct Targets
        {
            uint32_t switcherUseRva = 0;
            uint32_t byHeightUseRva = 0;
            uint32_t switcherHits = 0;
            uint32_t byHeightHits = 0;
        };

        struct SwitcherFields
        {
            bool readable;
            bool ps5Only;
            bool hasCr;
            bool hasSampler;
            bool hasMesh;
        };

        uint32_t ReadU32LE(const uint8_t* p)
        {
            return static_cast<uint32_t>(p[0]) |
                (static_cast<uint32_t>(p[1]) << 8) |
                (static_cast<uint32_t>(p[2]) << 16) |
                (static_cast<uint32_t>(p[3]) << 24);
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

        bool VerifyFunctionEntry(uint64_t exeBase, uint32_t targetRva)
        {
            const uintptr_t addr = static_cast<uintptr_t>(exeBase) + targetRva;
            DWORD64 imageBase = 0;
            auto* function = RtlLookupFunctionEntry(addr, &imageBase, nullptr);
            return function != nullptr && imageBase == exeBase && function->BeginAddress == targetRva;
        }

        Targets FindTargets(uint64_t exeBase, const uint8_t* secBytes, size_t secSize, uint32_t secRva)
        {
            Targets out{};
            if (!secBytes || secSize < 12) return out;

            // 7.3.0 Cloud_Switcher::UseVolumetricCloud prologue (15 B, zero RIP-relative)
            static const uint8_t kSwitcherPrologue[15] = {
                0x56, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x89, 0xCE,
                0x88, 0x51, 0x58, 0x48, 0x8B, 0x49, 0x50,
            };
            // 7.3.0 Cloud_Switcher_ByHeight::UseVolumetricCloud prologue (12 B, zero RIP-relative)
            static const uint8_t kByHeightPrologue[12] = {
                0x56, 0x48, 0x83, 0xEC, 0x20, 0x88, 0x51, 0x70, 0x48, 0x8B, 0x41, 0x68,
            };

            uint32_t switcherRva = 0;
            bool switcherMulti = false;
            uint32_t byHeightRva = 0;
            bool byHeightMulti = false;

            const size_t kMaxScan = secSize - 12 + 1;
            size_t offset = 0;
            __try
            {
                while (offset < kMaxScan)
                {
                    // cmp byte ptr [rcx+18h], 0 ; sete dl ; jmp rel32
                    const void* found = std::memchr(secBytes + offset, 0x80, kMaxScan - offset);
                    if (!found) break;
                    const size_t i = static_cast<const uint8_t*>(found) - secBytes;
                    offset = i + 1;
                    if (secBytes[i + 1] != 0x79 ||
                        secBytes[i + 2] != 0x18 || secBytes[i + 3] != 0x00 ||
                        secBytes[i + 4] != 0x0F || secBytes[i + 5] != 0x94 ||
                        secBytes[i + 6] != 0xC2 || secBytes[i + 7] != 0xE9)
                    {
                        continue;
                    }
                    const int32_t rel = static_cast<int32_t>(ReadU32LE(secBytes + i + 8));
                    const int64_t dstOff = static_cast<int64_t>(i) + 12 + static_cast<int64_t>(rel);
                    if (dstOff < 0 || static_cast<uint64_t>(dstOff) + 12 > secSize)
                        continue;

                    const size_t target = static_cast<size_t>(dstOff);
                    if (static_cast<uint64_t>(target) + sizeof(kSwitcherPrologue) <= secSize &&
                        std::memcmp(secBytes + target, kSwitcherPrologue, sizeof(kSwitcherPrologue)) == 0)
                    {
                        ++out.switcherHits;
                        const uint32_t rva = secRva + static_cast<uint32_t>(target);
                        if (switcherRva == 0)
                            switcherRva = rva;
                        else if (switcherRva != rva)
                            switcherMulti = true;
                    }
                    else if (static_cast<uint64_t>(target) + sizeof(kByHeightPrologue) <= secSize &&
                        std::memcmp(secBytes + target, kByHeightPrologue, sizeof(kByHeightPrologue)) == 0)
                    {
                        ++out.byHeightHits;
                        const uint32_t rva = secRva + static_cast<uint32_t>(target);
                        if (byHeightRva == 0)
                            byHeightRva = rva;
                        else if (byHeightRva != rva)
                            byHeightMulti = true;
                    }
                }
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                return Targets{};
            }

            if (!switcherMulti && switcherRva != 0 &&
                VerifyFunctionEntry(exeBase, switcherRva))
                out.switcherUseRva = switcherRva;
            if (!byHeightMulti && byHeightRva != 0 &&
                VerifyFunctionEntry(exeBase, byHeightRva))
                out.byHeightUseRva = byHeightRva;
            return out;
        }

        SwitcherFields InspectSwitcherSeh(const void* self, bool byHeight)
        {
            SwitcherFields f{};
            if (!self) return f;
            __try
            {
                const uint8_t* base = reinterpret_cast<const uint8_t*>(self);
                f.ps5Only = base[0x18] != 0;
                const void* samplerA = *reinterpret_cast<const void* const*>(base + 0x20);
                const void* samplerB = byHeight
                    ? *reinterpret_cast<const void* const*>(base + 0x30)
                    : nullptr;
                const void* mesh = byHeight
                    ? *reinterpret_cast<const void* const*>(base + 0x60)
                    : *reinterpret_cast<const void* const*>(base + 0x48);
                const void* cr = byHeight
                    ? *reinterpret_cast<const void* const*>(base + 0x68)
                    : *reinterpret_cast<const void* const*>(base + 0x50);
                f.readable = true;
                f.hasSampler =
                    (samplerA != nullptr &&
                     *reinterpret_cast<const void* const*>(
                         reinterpret_cast<const uint8_t*>(samplerA) + 0x10) != nullptr) ||
                    (samplerB != nullptr &&
                     *reinterpret_cast<const void* const*>(
                         reinterpret_cast<const uint8_t*>(samplerB) + 0x10) != nullptr);
                f.hasMesh =
                    (mesh != nullptr &&
                     *reinterpret_cast<const void* const*>(
                         reinterpret_cast<const uint8_t*>(mesh) + 0x10) != nullptr);
                f.hasCr =
                    (cr != nullptr &&
                     *reinterpret_cast<const void* const*>(
                         reinterpret_cast<const uint8_t*>(cr) + 0x10) != nullptr);
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                f.readable = false;
            }
            return f;
        }

        void HandleCall(const char* kind, bool byHeight, void* self, uint8_t use,
                        UseVolumetricCloudFn orig)
        {
            if (!g_Enabled.load(std::memory_order_relaxed) ||
                g_Faulted.load(std::memory_order_relaxed))
            {
                if (orig) orig(self, use);
                return;
            }

            const SwitcherFields f = InspectSwitcherSeh(self, byHeight);
            if (!f.readable)
            {
                if (g_FaultCount.fetch_add(1, std::memory_order_relaxed) + 1 >= 3)
                {
                    g_Faulted.store(true, std::memory_order_relaxed);
                    std::cout << "[WARN] VolumetricCloud disabled after repeated field read faults.\n";
                }
                if (orig) orig(self, use);
                return;
            }

            uint8_t effective = use;
            if (use == 0 && f.ps5Only && f.hasCr && f.hasSampler)
                effective = 1;

            if (Config::Get().debug_console &&
                g_LogCount.fetch_add(1, std::memory_order_relaxed) < 64)
            {
                char line[224]{};
                std::snprintf(line, sizeof(line),
                    "[VolumetricCloud] call kind=%s ps5_only=%d orig_use=%u effective_use=%u "
                    "has_cr=%d has_sampler=%d has_mesh=%d\n",
                    kind, f.ps5Only ? 1 : 0, static_cast<unsigned>(use),
                    static_cast<unsigned>(effective),
                    f.hasCr ? 1 : 0, f.hasSampler ? 1 : 0, f.hasMesh ? 1 : 0);
                std::cout << line;
            }

            if (orig) orig(self, effective);
        }

        void __fastcall HookSwitcherUse(void* self, uint8_t use)
        {
            HandleCall("Cloud_Switcher", false, self, use, g_OrigSwitcherUse);
        }

        void __fastcall HookByHeightUse(void* self, uint8_t use)
        {
            HandleCall("Cloud_Switcher_ByHeight", true, self, use, g_OrigByHeightUse);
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
                std::cout << "[WARN] VolumetricCloud il2cpp section not found.\n";
                return;
            }

            const Targets targets = FindTargets(exeBase, secPtr, secSize, secRva);
            if (targets.switcherUseRva == 0 && targets.byHeightUseRva == 0)
            {
                std::cout << "[WARN] VolumetricCloud pattern not found (switcher="
                    << targets.switcherHits << ", by_height=" << targets.byHeightHits << ").\n";
                return;
            }

            bool ok = true;
            if (targets.switcherUseRva != 0)
            {
                void* addr = reinterpret_cast<void*>(exeBase + targets.switcherUseRva);
                if (MH_CreateHook(addr, reinterpret_cast<void*>(&HookSwitcherUse),
                    reinterpret_cast<void**>(&g_OrigSwitcherUse)) != MH_OK)
                {
                    g_OrigSwitcherUse = nullptr;
                    ok = false;
                }
                else
                {
                    LogOffset("VolumetricCloud.SwitcherUse", addr, addr);
                    if (enableNow && MH_EnableHook(addr) != MH_OK)
                        ok = false;
                }
            }
            if (ok && targets.byHeightUseRva != 0)
            {
                void* addr = reinterpret_cast<void*>(exeBase + targets.byHeightUseRva);
                if (MH_CreateHook(addr, reinterpret_cast<void*>(&HookByHeightUse),
                    reinterpret_cast<void**>(&g_OrigByHeightUse)) != MH_OK)
                {
                    g_OrigByHeightUse = nullptr;
                    ok = false;
                }
                else
                {
                    LogOffset("VolumetricCloud.ByHeightUse", addr, addr);
                    if (enableNow && MH_EnableHook(addr) != MH_OK)
                        ok = false;
                }
            }

            if (!ok)
            {
                if (targets.switcherUseRva != 0)
                {
                    MH_RemoveHook(reinterpret_cast<void*>(exeBase + targets.switcherUseRva));
                }
                if (targets.byHeightUseRva != 0)
                {
                    MH_RemoveHook(reinterpret_cast<void*>(exeBase + targets.byHeightUseRva));
                }
                g_OrigSwitcherUse = nullptr;
                g_OrigByHeightUse = nullptr;
                std::cout << "[WARN] VolumetricCloud hook installation failed.\n";
                return;
            }

            std::cout << "[SCAN] VolumetricCloud hooks ready (switcher_rva=0x" << std::hex
                << targets.switcherUseRva << ", by_height_rva=0x" << targets.byHeightUseRva
                << std::dec << ").\n";
        }
#endif
    }

    void Init()
    {
#if defined(_M_X64)
        const bool enabled = Config::Get().enable_volumetric_cloud;
        g_Enabled.store(enabled, std::memory_order_relaxed);
        g_MinHookReady.store(true, std::memory_order_release);
        if (enabled)
        {
            std::lock_guard<std::mutex> lock(g_InitMutex);
            TryInstallLocked(false); // enabled by Hooks::Init's MH_EnableHook(MH_ALL_HOOKS)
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
