#pragma once

#include <windows.h>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>

#include "mmd_d3d9_plugin.h"

namespace mmd_loader {

struct BypassStats {
    size_t wrappersOptimized = 0;
    size_t slotsBypassed = 0;
    size_t hopsEliminated = 0;
};

// Eliminates redundant IDirect3DDevice9 wrapper hops across chained plugins by emitting
// zero-stack-frame x64 tail-call trampolines into per-wrapper cloned vtables.
class VtableBypassOptimizer {
  public:
    static VtableBypassOptimizer &instance() {
        static VtableBypassOptimizer *inst = new VtableBypassOptimizer();
        return *inst;
    }

    static bool isProtectedSlot(uint32_t slot) {
        // Never bypass IUnknown (0..2), Reset (16), Present (17), BeginScene (41), EndScene (42).
        return slot <= 2u || slot == 16u || slot == 17u || slot == 41u || slot == 42u;
    }

    static bool isSlotHooked(uint64_t lo, uint64_t hi, uint32_t slot) {
        if (slot < 64u)
            return ((lo >> slot) & 1ULL) != 0;
        if (slot < MMD_D3D9_DEVICE_VTABLE_SIZE)
            return ((hi >> (slot - 64u)) & 1ULL) != 0;
        return true;
    }

    // Optimize a chain of IDirect3DDevice9 wrappers using callbacks resolved from `chainModules`
    // (or directly supplied `probes` for unit tests).
    BypassStats optimizeDeviceChain(void *headDevice,
                                    const std::vector<PFN_MmdD3D9Plugin_GetPassthroughInfo> &probes) {
        BypassStats stats;
        if (!headDevice || probes.empty())
            return stats;

        struct Node {
            void *device = nullptr;
            void **origVtbl = nullptr;
            size_t innerOffset = 0;
            uint64_t maskLo = ~0ULL;
            uint64_t maskHi = ~0ULL;
            bool hasPassthrough = false;
        };

        std::vector<Node> nodes;
        void *cur = headDevice;
        for (size_t depth = 0; depth < 32 && cur; ++depth) {
            Node n;
            n.device = cur;
            n.origVtbl = *reinterpret_cast<void ***>(cur);
            if (!n.origVtbl)
                break;

            MmdD3D9PassthroughInfo info{};
            bool matched = false;
            for (auto probe : probes) {
                if (!probe)
                    continue;
                info = MmdD3D9PassthroughInfo{};
                info.structSize = sizeof(info);
                if (probe(cur, &info) && info.innerDevice && info.innerDevice != cur &&
                    info.innerFieldOffset <= 0x10000u) {
                    // Verify innerDevice is actually stored at cur + innerFieldOffset.
                    void *fieldVal = nullptr;
                    std::memcpy(&fieldVal, static_cast<uint8_t *>(cur) + info.innerFieldOffset, sizeof(void *));
                    if (fieldVal == info.innerDevice) {
                        n.innerOffset = info.innerFieldOffset;
                        n.maskLo = info.hookedMaskLo;
                        n.maskHi = info.hookedMaskHi;
                        n.hasPassthrough = true;
                        matched = true;
                        break;
                    }
                }
            }
            nodes.push_back(n);
            if (!matched)
                break;
            cur = info.innerDevice;
        }

        // Need at least one passthrough wrapper + a target node behind it.
        if (nodes.size() < 2)
            return stats;

        // Worst-case code size: up to (nodes.size()-1) * 119 trampolines * 64 bytes each.
        const size_t maxTrampolines = (nodes.size() - 1) * MMD_D3D9_DEVICE_VTABLE_SIZE;
        const size_t codeCap = ((maxTrampolines * 64u) + 4095u) & ~size_t(4095u);
        uint8_t *codeBuf = static_cast<uint8_t *>(
            VirtualAlloc(nullptr, codeCap, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        if (!codeBuf)
            return stats;

        size_t codeOff = 0;
        std::vector<std::unique_ptr<void *[]>> clonedVtables;
        std::vector<std::pair<void *, void **>> pendingPatches;

        for (size_t i = 0; i + 1 < nodes.size(); ++i) {
            const Node &src = nodes[i];
            if (!src.hasPassthrough)
                continue;

            // Allocate 120 entries: [0] preserves RTTI CompleteObjectLocator (origVtbl[-1]),
            // [1..119] hold the 119 IDirect3DDevice9 method pointers.
            auto vtblBuf = std::make_unique<void *[]>(MMD_D3D9_DEVICE_VTABLE_SIZE + 1);
            vtblBuf[0] = src.origVtbl[-1];
            std::memcpy(&vtblBuf[1], src.origVtbl, MMD_D3D9_DEVICE_VTABLE_SIZE * sizeof(void *));

            size_t bypassedForNode = 0;
            for (uint32_t slot = 0; slot < MMD_D3D9_DEVICE_VTABLE_SIZE; ++slot) {
                if (isProtectedSlot(slot) || isSlotHooked(src.maskLo, src.maskHi, slot))
                    continue;

                // Chase consecutive unhooked wrappers to the first node that hooks `slot` (or tail backend).
                size_t targetIdx = i + 1;
                while (targetIdx + 1 < nodes.size() && nodes[targetIdx].hasPassthrough &&
                       !isSlotHooked(nodes[targetIdx].maskLo, nodes[targetIdx].maskHi, slot)) {
                    ++targetIdx;
                }

                void *targetFn = nodes[targetIdx].origVtbl[slot];
                if (!targetFn)
                    continue;

                // Emit x64 tail-call trampoline:
                //   For k in [i .. targetIdx - 1]: mov rcx, [rcx + nodes[k].innerOffset]
                //   mov rax, targetFn
                //   jmp rax
                // Align each trampoline to 16 bytes for clean instruction fetch.
                codeOff = (codeOff + 15u) & ~size_t(15u);
                const size_t needed = (targetIdx - i) * 7u + 12u;
                if (codeOff + needed > codeCap)
                    break;

                void *trampEntry = codeBuf + codeOff;
                for (size_t k = i; k < targetIdx; ++k) {
                    const size_t off = nodes[k].innerOffset;
                    if (off == 0) {
                        codeBuf[codeOff++] = 0x48;
                        codeBuf[codeOff++] = 0x8B;
                        codeBuf[codeOff++] = 0x09; // mov rcx, [rcx]
                    } else if (off < 128u) {
                        codeBuf[codeOff++] = 0x48;
                        codeBuf[codeOff++] = 0x8B;
                        codeBuf[codeOff++] = 0x49;
                        codeBuf[codeOff++] = static_cast<uint8_t>(off); // mov rcx, [rcx + disp8]
                    } else {
                        codeBuf[codeOff++] = 0x48;
                        codeBuf[codeOff++] = 0x8B;
                        codeBuf[codeOff++] = 0x89;
                        uint32_t d32 = static_cast<uint32_t>(off);
                        std::memcpy(codeBuf + codeOff, &d32, 4); // mov rcx, [rcx + disp32]
                        codeOff += 4;
                    }
                }
                codeBuf[codeOff++] = 0x48;
                codeBuf[codeOff++] = 0xB8; // mov rax, imm64
                uint64_t fnAddr = reinterpret_cast<uint64_t>(targetFn);
                std::memcpy(codeBuf + codeOff, &fnAddr, 8);
                codeOff += 8;
                codeBuf[codeOff++] = 0xFF;
                codeBuf[codeOff++] = 0xE0; // jmp rax

                vtblBuf[1 + slot] = trampEntry;
                ++bypassedForNode;
                stats.hopsEliminated += (targetIdx - i);
            }

            if (bypassedForNode > 0) {
                void **newVtbl = &vtblBuf[1];
                pendingPatches.push_back({src.device, newVtbl});
                clonedVtables.push_back(std::move(vtblBuf));
                stats.wrappersOptimized++;
                stats.slotsBypassed += bypassedForNode;
            }
        }

        if (pendingPatches.empty()) {
            VirtualFree(codeBuf, 0, MEM_RELEASE);
            return stats;
        }

        DWORD oldProt = 0;
        if (!VirtualProtect(codeBuf, codeCap, PAGE_EXECUTE_READ, &oldProt)) {
            VirtualFree(codeBuf, 0, MEM_RELEASE);
            return BypassStats{};
        }
        FlushInstructionCache(GetCurrentProcess(), codeBuf, codeOff);

        // Commit vtable pointers only after trampolines are executable and flushed.
        for (const auto &patch : pendingPatches) {
            *reinterpret_cast<void ***>(patch.first) = patch.second;
        }

        std::lock_guard<std::mutex> lk(mtx_);
        codePages_.push_back(codeBuf);
        for (auto &v : clonedVtables)
            vtables_.push_back(std::move(v));
        return stats;
    }

    BypassStats optimizeFromModules(void *headDevice, const std::vector<HMODULE> &modules) {
        std::vector<PFN_MmdD3D9Plugin_GetPassthroughInfo> probes;
        probes.reserve(modules.size());
        for (HMODULE mod : modules) {
            if (!mod)
                continue;
            auto fn = reinterpret_cast<PFN_MmdD3D9Plugin_GetPassthroughInfo>(
                reinterpret_cast<void *>(GetProcAddress(mod, "MmdD3D9Plugin_GetPassthroughInfo")));
            if (fn)
                probes.push_back(fn);
        }
        return optimizeDeviceChain(headDevice, probes);
    }

  private:
    std::mutex mtx_;
    std::vector<void *> codePages_;
    std::vector<std::unique_ptr<void *[]>> vtables_;
};

} // namespace mmd_loader
