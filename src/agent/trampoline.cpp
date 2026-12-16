// Clean-room x64 & x86 instruction-length decoder and atomic inline hook engine.

#include "trampoline.h"

#include <tlhelp32.h>
#include <cstring>
#include <vector>

namespace hook {

namespace {

// Returns operand-size in bytes for immediate/displacement based on prefixes.
int ImmSize(bool op66, bool rex_w)
{
    if (rex_w) return 8;
    return op66 ? 2 : 4;
}

// ModRM + SIB decoder; returns bytes consumed starting at ModRM.
int DecodeModRM(const BYTE *p, bool is64, bool addr67, int *out_rip_disp_off, int base_off)
{
    BYTE modrm = p[0];
    BYTE mod = (modrm >> 6) & 3;
    BYTE rm = modrm & 7;
    int len = 1;

    if (!is64 && addr67)
    {
        // 16-bit addressing (rare in 32-bit Windows, included for completeness)
        if (mod == 0 && rm == 6) return 3;
        if (mod == 1) return 2;
        if (mod == 2) return 3;
        return 1;
    }

    if (mod == 3)
        return 1;

    bool has_sib = (rm == 4);
    BYTE sib_base = 0;
    if (has_sib)
    {
        sib_base = p[1] & 7;
        len += 1;
    }

    if (mod == 0)
    {
        if (rm == 5)
        {
            if (is64 && out_rip_disp_off)
                *out_rip_disp_off = base_off + len;
            len += 4;
        }
        else if (has_sib && sib_base == 5)
        {
            len += 4;
        }
    }
    else if (mod == 1)
    {
        len += 1;
    }
    else if (mod == 2)
    {
        len += 4;
    }
    return len;
}

bool HasModRM_OneByte(BYTE op)
{
    if (op <= 0x3F)
        return (op & 7) <= 3; // 00..03, 08..0B, ..., 38..3B
    if (op >= 0x62 && op <= 0x63) return true;
    if (op == 0x69 || op == 0x6B) return true;
    if (op >= 0x80 && op <= 0x8F) return true;
    if (op >= 0xC0 && op <= 0xC1) return true;
    if (op >= 0xC4 && op <= 0xC7) return true;
    if (op >= 0xD0 && op <= 0xD3) return true;
    if (op >= 0xD8 && op <= 0xDF) return true;
    if (op >= 0xF6 && op <= 0xF7) return true;
    if (op >= 0xFE && op <= 0xFF) return true;
    return false;
}

bool HasModRM_TwoByte(BYTE op2)
{
    if (op2 >= 0x00 && op2 <= 0x03) return true;
    if (op2 == 0x0D || (op2 >= 0x19 && op2 <= 0x1F)) return true;
    if (op2 >= 0x10 && op2 <= 0x18) return true;
    if (op2 >= 0x20 && op2 <= 0x23) return true;
    if (op2 >= 0x28 && op2 <= 0x2F) return true;
    if (op2 >= 0x40 && op2 <= 0x7F) return true;
    if (op2 >= 0x90 && op2 <= 0x9F) return true;
    if (op2 == 0xA3 || op2 == 0xA4 || op2 == 0xA5 || op2 == 0xAB ||
        op2 == 0xAC || op2 == 0xAD || op2 == 0xAE || op2 == 0xAF) return true;
    if (op2 >= 0xB0 && op2 <= 0xBF) return true;
    if (op2 >= 0xC0 && op2 <= 0xC7) return true;
    if (op2 >= 0xD0 && op2 <= 0xFF) return true;
    return false;
}

void *AllocNear(void *target, size_t size)
{
#ifdef _WIN64
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    uintptr_t t = (uintptr_t)target;
    uintptr_t gran = si.dwAllocationGranularity ? si.dwAllocationGranularity : 0x10000;
    uintptr_t lo = (t > 0x3FFF0000ULL) ? (t - 0x3FFF0000ULL) : gran;
    uintptr_t hi = t + 0x3FFF0000ULL;

    MEMORY_BASIC_INFORMATION mbi{};
    for (uintptr_t addr = (t & ~(gran - 1)); addr >= lo; )
    {
        if (VirtualQuery((LPCVOID)addr, &mbi, sizeof(mbi)) && mbi.State == MEM_FREE && mbi.RegionSize >= size)
        {
            void *p = VirtualAlloc((LPVOID)addr, size, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
            if (p) return p;
        }
        if (addr < gran) break;
        addr -= gran;
    }
    for (uintptr_t addr = (t & ~(gran - 1)) + gran; addr <= hi; addr += gran)
    {
        if (VirtualQuery((LPCVOID)addr, &mbi, sizeof(mbi)) && mbi.State == MEM_FREE && mbi.RegionSize >= size)
        {
            void *p = VirtualAlloc((LPVOID)addr, size, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
            if (p) return p;
        }
    }
#else
    (void)target;
#endif
    return VirtualAlloc(nullptr, size, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
}

struct SuspendedList {
    static constexpr size_t kCap = 256;
    HANDLE handles[kCap]{};
    size_t count = 0;
    bool collision = false;
};

// Suspends all other threads using a stack-only handle list (zero heap allocs under SuspendThread).
SuspendedList SuspendOtherThreads(void *patch_start, size_t patch_len, void *extra_start = nullptr, size_t extra_len = 0)
{
    SuspendedList res;
    DWORD pid = GetCurrentProcessId();
    DWORD tid = GetCurrentThreadId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE)
        return res;

    auto ip_in_ranges = [&](uintptr_t ip) {
        uintptr_t ps = (uintptr_t)patch_start;
        if (patch_start && ip >= ps && ip < ps + patch_len)
            return true;
        uintptr_t es = (uintptr_t)extra_start;
        if (extra_start && ip >= es && ip < es + extra_len)
            return true;
        return false;
    };

    THREADENTRY32 te{};
    te.dwSize = sizeof(te);
    if (Thread32First(snap, &te))
    {
        do
        {
            if (te.th32OwnerProcessID != pid || te.th32ThreadID == tid)
                continue;
            if (res.count >= SuspendedList::kCap)
                break;
            HANDLE th = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT,
                                   FALSE, te.th32ThreadID);
            if (!th)
                continue;
            if (SuspendThread(th) != (DWORD)-1)
            {
                bool still_inside = false;
                for (int tries = 0; tries < 10; ++tries)
                {
                    still_inside = false;
                    CONTEXT ctx{};
                    ctx.ContextFlags = CONTEXT_CONTROL;
                    if (GetThreadContext(th, &ctx))
                    {
#ifdef _WIN64
                        uintptr_t ip = (uintptr_t)ctx.Rip;
#else
                        uintptr_t ip = (uintptr_t)ctx.Eip;
#endif
                        if (ip_in_ranges(ip))
                        {
                            still_inside = true;
                            ResumeThread(th);
                            Sleep(1);
                            if (SuspendThread(th) == (DWORD)-1)
                            {
                                CloseHandle(th);
                                th = nullptr;
                                still_inside = false;
                                break;
                            }
                            continue;
                        }
                    }
                    break;
                }
                if (still_inside)
                    res.collision = true;
                if (th)
                    res.handles[res.count++] = th;
            }
            else
            {
                CloseHandle(th);
            }
        } while (Thread32Next(snap, &te));
    }
    CloseHandle(snap);
    return res;
}

void ResumeAndClose(SuspendedList &list)
{
    for (size_t i = 0; i < list.count; ++i)
    {
        ResumeThread(list.handles[i]);
        CloseHandle(list.handles[i]);
    }
    list.count = 0;
}

} // namespace

int DecodeInsn(const BYTE *code, bool is64,
               int *out_rip_disp_off,
               int *out_rel_branch_off,
               int *out_rel_size)
{
    if (out_rip_disp_off) *out_rip_disp_off = -1;
    if (out_rel_branch_off) *out_rel_branch_off = -1;
    if (out_rel_size) *out_rel_size = 0;

    int i = 0;
    bool op66 = false;
    bool addr67 = false;
    bool rex_w = false;

    // Legacy prefixes
    for (int k = 0; k < 12; ++k)
    {
        BYTE b = code[i];
        if (b == 0x66) { op66 = true; ++i; }
        else if (b == 0x67) { addr67 = true; ++i; }
        else if (b == 0xF0 || b == 0xF2 || b == 0xF3 ||
                 b == 0x26 || b == 0x2E || b == 0x36 || b == 0x3E ||
                 b == 0x64 || b == 0x65)
        {
            ++i;
        }
        else
            break;
    }

    // REX prefix in 64-bit mode
    if (is64 && code[i] >= 0x40 && code[i] <= 0x4F)
    {
        rex_w = (code[i] & 0x08) != 0;
        ++i;
    }

    BYTE op = code[i++];
    if (is64 && (op == 0xC4 || op == 0xC5 || op == 0x62))
        return 0; // Unhandled VEX/EVEX prefix in 64-bit mode; fail DecodeInsn safely rather than misdecoding
    if (op == 0x0F)
    {
        BYTE op2 = code[i++];
        if (op2 == 0x38 || op2 == 0x3A)
        {
            BYTE op3 = code[i++];
            (void)op3;
            i += DecodeModRM(code + i, is64, addr67, out_rip_disp_off, i);
            if (op2 == 0x3A)
                i += 1;
            return i;
        }
        if (op2 >= 0x80 && op2 <= 0x8F)
        {
            if (out_rel_branch_off) *out_rel_branch_off = i;
            if (out_rel_size) *out_rel_size = 4;
            return i + 4;
        }
        if (HasModRM_TwoByte(op2))
        {
            i += DecodeModRM(code + i, is64, addr67, out_rip_disp_off, i);
            if (op2 == 0xA4 || op2 == 0xAC || op2 == 0xBA || op2 == 0xC2 ||
                op2 == 0xC4 || op2 == 0xC5 || op2 == 0xC6 ||
                op2 == 0x70 || op2 == 0x71 || op2 == 0x72 || op2 == 0x73)
                i += 1;
        }
        return i;
    }

    // Relative branches
    if (op == 0xE8 || op == 0xE9)
    {
        if (out_rel_branch_off) *out_rel_branch_off = i;
        if (out_rel_size) *out_rel_size = 4;
        return i + 4;
    }
    if (op == 0xEB || (op >= 0x70 && op <= 0x7F) || (op >= 0xE0 && op <= 0xE3))
    {
        if (out_rel_branch_off) *out_rel_branch_off = i;
        if (out_rel_size) *out_rel_size = 1;
        return i + 1;
    }

    if (HasModRM_OneByte(op))
    {
        BYTE modrm = code[i];
        BYTE reg = (modrm >> 3) & 7;
        i += DecodeModRM(code + i, is64, addr67, out_rip_disp_off, i);

        if (op == 0x80 || op == 0x82 || op == 0x83 || op == 0xC0 || op == 0xC1 ||
            op == 0xC6 || op == 0x6B)
            i += 1;
        else if (op == 0x81 || op == 0xC7 || op == 0x69)
            i += ((op66 && !rex_w) ? 2 : 4);
        else if (op == 0xF6 && reg <= 1)
            i += 1;
        else if (op == 0xF7 && reg <= 1)
            i += ((op66 && !rex_w) ? 2 : 4);
        return i;
    }

    // Immediate-only opcodes
    if (op >= 0xB0 && op <= 0xB7) return i + 1;
    if (op >= 0xB8 && op <= 0xBF) return i + ImmSize(op66, rex_w);
    if (op == 0x6A || op == 0xA8 || op == 0xCD || op == 0xE4 || op == 0xE5 || op == 0xE6 || op == 0xE7)
        return i + 1;
    if ((op <= 0x3D && (op & 7) == 4) || (op <= 0x3D && (op & 7) == 5))
        return i + ((op & 7) == 4 ? 1 : ((op66 && !rex_w) ? 2 : 4));
    if (op == 0x68 || op == 0xA9)
        return i + ((op66 && !rex_w) ? 2 : 4);
    if (op == 0xC2 || op == 0xCA)
        return i + 2;
    if (op == 0xC8)
        return i + 3;
    if (op >= 0xA0 && op <= 0xA3)
        return i + (is64 ? (addr67 ? 4 : 8) : (addr67 ? 2 : 4));
    if (op == 0xEA || op == 0x9A)
        return i + (op66 ? 4 : 6);

    return i;
}

bool Install(void *target, void *detour, void **orig_out, InlineHook &out_hook)
{
    if (!target || !detour)
        return false;

#ifdef _WIN64
    const bool is64 = true;
#else
    const bool is64 = false;
#endif

    const BYTE *src = (const BYTE *)target;
    void *tramp = AllocNear(target, 256);
    if (!tramp)
        return false;

    BYTE *dst = (BYTE *)tramp;
    intptr_t delta_detour = (intptr_t)detour - ((intptr_t)target + 5);
    bool use_short_jmp = (delta_detour >= INT32_MIN && delta_detour <= INT32_MAX);
    void *jmp_target = detour;
#ifdef _WIN64
    if (!use_short_jmp)
    {
        BYTE *relay = dst + 192;
        relay[0] = 0xFF;
        relay[1] = 0x25;
        int32_t z = 0;
        memcpy(relay + 2, &z, 4);
        uint64_t d64 = (uint64_t)(uintptr_t)detour;
        memcpy(relay + 6, &d64, 8);
        FlushInstructionCache(GetCurrentProcess(), relay, 14);
        intptr_t relay_delta = (intptr_t)relay - ((intptr_t)target + 5);
        if (relay_delta >= INT32_MIN && relay_delta <= INT32_MAX)
        {
            jmp_target = relay;
            use_short_jmp = true;
        }
    }
#else
    use_short_jmp = true;
#endif
    size_t min_patch = use_short_jmp ? 5 : 14;

    size_t copied = 0;
    size_t tramp_pos = 0;
    while (copied < min_patch)
    {
        int rip_off = -1, br_off = -1, br_sz = 0;
        int len = DecodeInsn(src + copied, is64, &rip_off, &br_off, &br_sz);
        if (len <= 0 || copied + (size_t)len > 28)
        {
            VirtualFree(tramp, 0, MEM_RELEASE);
            return false;
        }

        if (br_off >= 0 && br_sz == 1)
        {
            // Expand rel8 JMP/Jcc into rel32 in trampoline
            BYTE op = src[copied + br_off - 1];
            int8_t disp8 = *(const int8_t *)(src + copied + br_off);
            const BYTE *orig_target = src + copied + len + disp8;
            if (op == 0xEB)
            {
                dst[tramp_pos] = 0xE9;
                intptr_t rel = orig_target - (dst + tramp_pos + 5);
                if (rel < INT32_MIN || rel > INT32_MAX) { VirtualFree(tramp, 0, MEM_RELEASE); return false; }
                int32_t r32 = (int32_t)rel;
                memcpy(dst + tramp_pos + 1, &r32, 4);
                tramp_pos += 5;
            }
            else if (op >= 0x70 && op <= 0x7F)
            {
                dst[tramp_pos] = 0x0F;
                dst[tramp_pos + 1] = (BYTE)(0x80 + (op - 0x70));
                intptr_t rel = orig_target - (dst + tramp_pos + 6);
                if (rel < INT32_MIN || rel > INT32_MAX) { VirtualFree(tramp, 0, MEM_RELEASE); return false; }
                int32_t r32 = (int32_t)rel;
                memcpy(dst + tramp_pos + 2, &r32, 4);
                tramp_pos += 6;
            }
            else
            {
                VirtualFree(tramp, 0, MEM_RELEASE);
                return false;
            }
        }
        else
        {
            memcpy(dst + tramp_pos, src + copied, (size_t)len);
            if (rip_off >= 0)
            {
                int32_t orig_disp = *(const int32_t *)(src + copied + rip_off);
                const BYTE *orig_target = src + copied + len + orig_disp;
                intptr_t new_disp = orig_target - (dst + tramp_pos + len);
                if (new_disp < INT32_MIN || new_disp > INT32_MAX)
                {
                    VirtualFree(tramp, 0, MEM_RELEASE);
                    return false;
                }
                int32_t d32 = (int32_t)new_disp;
                memcpy(dst + tramp_pos + rip_off, &d32, 4);
            }
            else if (br_off >= 0 && br_sz == 4)
            {
                int32_t orig_disp = *(const int32_t *)(src + copied + br_off);
                const BYTE *orig_target = src + copied + len + orig_disp;
                intptr_t new_disp = orig_target - (dst + tramp_pos + len);
                if (new_disp < INT32_MIN || new_disp > INT32_MAX)
                {
                    VirtualFree(tramp, 0, MEM_RELEASE);
                    return false;
                }
                int32_t d32 = (int32_t)new_disp;
                memcpy(dst + tramp_pos + br_off, &d32, 4);
            }
            tramp_pos += (size_t)len;
        }
        copied += (size_t)len;
    }

    // Append jump back to target + copied
    const BYTE *resume_addr = src + copied;
#ifdef _WIN64
    intptr_t back_rel = resume_addr - (dst + tramp_pos + 5);
    if (back_rel >= INT32_MIN && back_rel <= INT32_MAX)
    {
        dst[tramp_pos] = 0xE9;
        int32_t r32 = (int32_t)back_rel;
        memcpy(dst + tramp_pos + 1, &r32, 4);
    }
    else
    {
        dst[tramp_pos] = 0xFF;
        dst[tramp_pos + 1] = 0x25;
        int32_t z = 0;
        memcpy(dst + tramp_pos + 2, &z, 4);
        uint64_t addr64 = (uint64_t)(uintptr_t)resume_addr;
        memcpy(dst + tramp_pos + 6, &addr64, 8);
    }
#else
    dst[tramp_pos] = 0xE9;
    int32_t r32 = (int32_t)(resume_addr - (dst + tramp_pos + 5));
    memcpy(dst + tramp_pos + 1, &r32, 4);
#endif
    DWORD tramp_old_prot = 0;
    VirtualProtect(tramp, 256, PAGE_EXECUTE_READ, &tramp_old_prot);
    FlushInstructionCache(GetCurrentProcess(), tramp, 256);

    out_hook = InlineHook{};
    out_hook.target = target;
    out_hook.detour = detour;
    out_hook.trampoline = tramp;
    out_hook.patch_len = copied;
    memcpy(out_hook.orig_bytes, target, copied);

    SuspendedList paused = SuspendOtherThreads(target, copied);
    if (paused.collision)
    {
        ResumeAndClose(paused);
        VirtualFree(tramp, 0, MEM_RELEASE);
        return false;
    }
    DWORD old_prot = 0;
    if (!VirtualProtect(target, copied, PAGE_EXECUTE_READWRITE, &old_prot))
    {
        ResumeAndClose(paused);
        VirtualFree(tramp, 0, MEM_RELEASE);
        return false;
    }

    if (use_short_jmp)
    {
        BYTE patch[32];
        memset(patch, 0x90, copied);
        patch[0] = 0xE9;
        int32_t rel = (int32_t)((intptr_t)jmp_target - ((intptr_t)target + 5));
        memcpy(patch + 1, &rel, 4);
        memcpy(target, patch, copied);
    }
#ifdef _WIN64
    else
    {
        BYTE patch[32];
        memset(patch, 0x90, copied);
        patch[0] = 0xFF;
        patch[1] = 0x25;
        int32_t z = 0;
        memcpy(patch + 2, &z, 4);
        uint64_t d64 = (uint64_t)(uintptr_t)detour;
        memcpy(patch + 6, &d64, 8);
        memcpy(target, patch, copied);
    }
#endif
    VirtualProtect(target, copied, old_prot, &old_prot);
    FlushInstructionCache(GetCurrentProcess(), target, copied);
    ResumeAndClose(paused);

    out_hook.active = true;
    if (orig_out)
        *orig_out = tramp;
    return true;
}

bool Remove(InlineHook &h)
{
    if (!h.active || !h.target || h.patch_len == 0)
        return false;

    SuspendedList paused = SuspendOtherThreads(h.target, h.patch_len, h.trampoline, 256);
    DWORD old_prot = 0;
    bool ok = false;
    if (VirtualProtect(h.target, h.patch_len, PAGE_EXECUTE_READWRITE, &old_prot))
    {
        memcpy(h.target, h.orig_bytes, h.patch_len);
        VirtualProtect(h.target, h.patch_len, old_prot, &old_prot);
        FlushInstructionCache(GetCurrentProcess(), h.target, h.patch_len);
        ok = true;
    }
    bool free_tramp = ok && !paused.collision && h.trampoline;
    ResumeAndClose(paused);
    if (free_tramp)
    {
        VirtualFree(h.trampoline, 0, MEM_RELEASE);
        h.trampoline = nullptr;
    }
    h.active = false;
    return ok;
}

} // namespace hook
