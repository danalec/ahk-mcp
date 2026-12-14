// 3-Tier clean-room symbol & layout discovery for unmodified AutoHotkey targets.

#include "discovery.h"
#include "../common/encoding.h"

#include <cstring>
#include <vector>

namespace discovery {

namespace {

bool ReadFileStr(const std::wstring &path, std::string &out)
{
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0 || sz.QuadPart > 4 * 1024 * 1024)
    {
        CloseHandle(h);
        return false;
    }
    out.resize((size_t)sz.QuadPart);
    DWORD rd = 0;
    bool ok = ReadFile(h, &out[0], (DWORD)out.size(), &rd, nullptr) != FALSE;
    CloseHandle(h);
    if (ok) out.resize((size_t)rd);
    return ok;
}

PreExecAbi ParseAbiString(const std::string &s)
{
    if (s == "rcx") return PreExecAbi::RcxOnly;
    if (s == "rdx" || s == "rdx_this") return PreExecAbi::RdxLine;
    if (s == "stdcall_1") return PreExecAbi::Stdcall1;
    if (s == "fastcall_rcx") return PreExecAbi::FastcallRcx;
    return PreExecAbi::Unknown;
}

bool LoadTier1Profile(const std::wstring &profiles_dir, const pe::Info &pe_info,
                      BYTE *base, TargetLayout &out)
{
    if (profiles_dir.empty() || !pe_info.valid)
        return false;
    std::wstring pat = profiles_dir;
    if (pat.back() != L'\\' && pat.back() != L'/')
        pat += L'\\';
    std::wstring dir = pat;
    pat += L"*.json";

    WIN32_FIND_DATAW fd{};
    HANDLE hFind = FindFirstFileW(pat.c_str(), &fd);
    if (hFind == INVALID_HANDLE_VALUE)
        return false;

    std::string fallback_raw;
    std::string matched_raw;
    do
    {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            continue;
        std::string raw;
        if (!ReadFileStr(dir + fd.cFileName, raw))
            continue;
        json::Value doc;
        if (!json::Parse(raw, doc) || !doc.IsObject())
            continue;
        std::string sha = doc.find("sha256") ? doc.find("sha256")->AsString() : std::string();
        if (!sha.empty() && _stricmp(sha.c_str(), pe_info.sha256.c_str()) == 0)
        {
            matched_raw = std::move(raw);
            break;
        }
        int bits = (int)(doc.find("bits") ? doc.find("bits")->AsInt64(0) : 0);
        uint32_t ts = (uint32_t)(doc.find("timestamp") ? doc.find("timestamp")->AsInt64(0) : 0);
        if (bits == pe_info.bits && ts != 0 && ts == pe_info.timestamp && fallback_raw.empty())
            fallback_raw = std::move(raw);
    } while (FindNextFileW(hFind, &fd));
    FindClose(hFind);

    const std::string &chosen = !matched_raw.empty() ? matched_raw : fallback_raw;
    if (chosen.empty())
        return false;

    json::Value doc;
    if (!json::Parse(chosen, doc))
        return false;

    out.profile_matched = true;
    if (const json::Value *nv = doc.find("name"))
        out.profile_name = nv->AsString();

    if (const json::Value *rvas = doc.find("rvas"))
    {
        auto rva_ptr = [&](const char *k) -> void * {
            const json::Value *v = rvas->find(k);
            if (!v || !v->IsNumber() || v->AsInt64(0) <= 0)
                return nullptr;
            return (void *)(base + (uintptr_t)v->AsInt64(0));
        };
        out.fn_pre_exec_line = rva_ptr("preExecLine");
        out.fn_enter_break_state = rva_ptr("enterBreakState");
        out.fn_leave_function = rva_ptr("leaveFunction");
        out.fn_pre_throw = rva_ptr("preThrow");
        out.fn_connect = rva_ptr("connect");
        out.addr_g_script = rva_ptr("g_script");
        out.addr_m_socket = rva_ptr("mSocket");
        out.addr_m_curr_line = rva_ptr("mCurrLine");
        out.addr_s_source_file = rva_ptr("sSourceFile");
        out.addr_s_source_file_count = rva_ptr("sSourceFileCount");
        if (const json::Value *p = rvas->find("g_script_is_ptr"))
            out.g_script_is_ptr = p->AsBool(false);
        if (const json::Value *p = rvas->find("isTlsDebugger"))
            out.is_tls_debugger = p->AsBool(false);
        if (const json::Value *a = rvas->find("preExecLineAbi"))
            out.pre_exec_abi = ParseAbiString(a->AsString());
        if (const json::Value *cmds = rvas->find("dbgpCommands"))
        {
            if (cmds->IsObject())
            {
                for (const auto &kv : cmds->members)
                {
                    if (kv.second.IsNumber() && kv.second.AsInt64(0) > 0)
                        out.dbgp_commands[kv.first] = (void *)(base + (uintptr_t)kv.second.AsInt64(0));
                }
            }
        }
    }

    if (const json::Value *offs = doc.find("offsets"))
    {
        if (const json::Value *v = offs->find("lineFileIndex")) out.off_line_file_index = (size_t)v->AsInt64(2);
        if (const json::Value *v = offs->find("lineLineNumber")) out.off_line_line_number = (size_t)v->AsInt64(4);
        if (const json::Value *v = offs->find("lineNextLine")) out.off_line_next_line = (size_t)v->AsInt64((int64_t)out.off_line_next_line);
        if (const json::Value *v = offs->find("lineBreakpoint")) out.off_line_breakpoint = (size_t)v->AsInt64((int64_t)out.off_line_breakpoint);
    }
    return true;
}

bool IsReadableRange(const void *ptr, size_t len)
{
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(ptr, &mbi, sizeof(mbi)))
        return false;
    if (mbi.State != MEM_COMMIT)
        return false;
    if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))
        return false;
    uintptr_t end = (uintptr_t)ptr + len;
    uintptr_t reg_end = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
    return end <= reg_end;
}

const BYTE *FindBytes(const BYTE *hay, size_t hay_len, const void *needle, size_t needle_len)
{
    if (!hay || !needle || needle_len == 0 || hay_len < needle_len)
        return nullptr;
    const BYTE *n = (const BYTE *)needle;
    for (size_t i = 0; i <= hay_len - needle_len; ++i)
    {
        if (hay[i] == n[0] && memcmp(hay + i, n, needle_len) == 0)
            return hay + i;
    }
    return nullptr;
}

bool IsSimpleAsciiIdent(const char *s, size_t max_len = 40)
{
    if (!s || !*s)
        return false;
    for (size_t i = 0; i < max_len; ++i)
    {
        char c = s[i];
        if (c == '\0')
            return i > 0;
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '_';
        if (!ok)
            return false;
    }
    return false;
}

void RunTier2Scanner(BYTE *base, TargetLayout &out)
{
    auto *dos = (IMAGE_DOS_HEADER *)base;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE)
        return;
    auto *nt = (IMAGE_NT_HEADERS *)(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE)
        return;

    out.image_size = nt->OptionalHeader.SizeOfImage;
    IMAGE_SECTION_HEADER *secs = IMAGE_FIRST_SECTION(nt);
    const BYTE *text_begin = nullptr;
    size_t text_size = 0;
    const BYTE *rdata_begin = nullptr;
    size_t rdata_size = 0;
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i)
    {
        char nm[9]{};
        memcpy(nm, secs[i].Name, 8);
        if (secs[i].VirtualAddress >= out.image_size)
            continue;
        size_t clamped_sz = (std::min<size_t>)(secs[i].Misc.VirtualSize, out.image_size - secs[i].VirtualAddress);
        if (strcmp(nm, ".text") == 0)
        {
            text_begin = base + secs[i].VirtualAddress;
            text_size = clamped_sz;
        }
        else if (strcmp(nm, ".rdata") == 0)
        {
            rdata_begin = base + secs[i].VirtualAddress;
            rdata_size = clamped_sz;
        }
    }
    if (!text_begin || !rdata_begin)
        return;

    // 1. Locate DBGp command table via "breakpoint_set\0"
    if (out.dbgp_commands.empty())
    {
        static const char kBpStr[] = "breakpoint_set";
        const BYTE *bp_str = FindBytes(rdata_begin, rdata_size, kBpStr, sizeof(kBpStr));
        if (bp_str)
        {
            uintptr_t target_va = (uintptr_t)bp_str;
            const size_t stride = sizeof(void *) * 2;
            const BYTE *scan_cur = base;
            const BYTE *scan_end = base + out.image_size;
            while (scan_cur < scan_end)
            {
                const BYTE *tbl_hit = FindBytes(scan_cur, (size_t)(scan_end - scan_cur), &target_va, sizeof(target_va));
                if (!tbl_hit)
                    break;
                scan_cur = tbl_hit + 1;
                if (tbl_hit + stride > scan_end)
                    continue;
                uintptr_t hit_fn = *(const uintptr_t *)(tbl_hit + sizeof(void *));
                if (hit_fn < (uintptr_t)text_begin || hit_fn >= (uintptr_t)(text_begin + text_size))
                    continue;

                const BYTE *cur = tbl_hit;
                while (cur >= base + stride)
                {
                    uintptr_t prev_name_ptr = *(const uintptr_t *)(cur - stride);
                    if (prev_name_ptr < (uintptr_t)base || prev_name_ptr >= (uintptr_t)base + out.image_size)
                        break;
                    if (!IsReadableRange((const void *)prev_name_ptr, 40) ||
                        !IsSimpleAsciiIdent((const char *)prev_name_ptr))
                        break;
                    cur -= stride;
                }
                std::map<std::string, void *> cand;
                for (int k = 0; k < 40; ++k)
                {
                    if (cur + (k + 1) * stride > scan_end)
                        break;
                    uintptr_t n_ptr = *(const uintptr_t *)(cur + k * stride);
                    uintptr_t f_ptr = *(const uintptr_t *)(cur + k * stride + sizeof(void *));
                    if (n_ptr < (uintptr_t)base || n_ptr >= (uintptr_t)base + out.image_size)
                        break;
                    const char *cname = (const char *)n_ptr;
                    if (!IsReadableRange(cname, 40) || !IsSimpleAsciiIdent(cname))
                        break;
                    cand[cname] = (void *)f_ptr;
                }
                if (cand.find("run") != cand.end() && cand.size() >= 5)
                {
                    out.dbgp_commands = std::move(cand);
                    break;
                }
            }
        }
    }

#ifdef _WIN64
    // 2. Locate g_script from Debugger::stop
    if (!out.addr_g_script)
    {
        auto it = out.dbgp_commands.find("stop");
        if (it != out.dbgp_commands.end() && IsReadableRange(it->second, 64))
        {
            const BYTE *p = (const BYTE *)it->second;
            for (int j = 0; j < 56; ++j)
            {
                if (p[j] == 0x48 && (p[j + 1] == 0x8D || p[j + 1] == 0x8B) && p[j + 2] == 0x0D)
                {
                    int32_t disp = *(const int32_t *)(p + j + 3);
                    out.addr_g_script = (void *)(p + j + 7 + disp);
                    out.g_script_is_ptr = (p[j + 1] == 0x8B);
                    break;
                }
            }
        }
    }

    // 3. Locate mSocket and PreExecLine via `cmp qword ptr [rip+disp32], -1`
    if (!out.fn_pre_exec_line)
    {
        std::map<uintptr_t, std::vector<const BYTE *>> sock_sites;
        for (size_t off = 0; off + 8 <= text_size; ++off)
        {
            const BYTE *p = text_begin + off;
            if (p[0] == 0x48 && p[1] == 0x83 && p[2] == 0x3D && p[7] == 0xFF)
            {
                int32_t disp = *(const int32_t *)(p + 3);
                uintptr_t tgt = (uintptr_t)(p + 8 + disp);
                if (tgt >= (uintptr_t)(text_begin + text_size) && tgt < (uintptr_t)(base + out.image_size))
                    sock_sites[tgt].push_back(p);
            }
        }
        uintptr_t best_sock = 0;
        const std::vector<const BYTE *> *best_locs = nullptr;
        for (const auto &kv : sock_sites)
        {
            if (!best_locs || kv.second.size() > best_locs->size())
            {
                best_sock = kv.first;
                best_locs = &kv.second;
            }
        }
        if (best_locs && best_locs->size() >= 5)
        {
            out.addr_m_socket = (void *)best_sock;
            std::map<uintptr_t, int> call_counts;
            for (const BYTE *site : *best_locs)
            {
                for (int k = 8; k < 44 && (site + k + 5) <= (text_begin + text_size); ++k)
                {
                    if (site[k] == 0xE8)
                    {
                        int32_t rel = *(const int32_t *)(site + k + 1);
                        uintptr_t tgt = (uintptr_t)(site + k + 5 + rel);
                        if (tgt >= (uintptr_t)text_begin && tgt < (uintptr_t)(text_begin + text_size))
                            call_counts[tgt]++;
                    }
                }
            }
            uintptr_t best_fn = 0;
            int best_cnt = 0;
            for (const auto &kv : call_counts)
            {
                if (kv.second > best_cnt)
                {
                    best_cnt = kv.second;
                    best_fn = kv.first;
                }
            }
            if (best_fn)
                out.fn_pre_exec_line = (void *)best_fn;
        }
    }

    if (out.fn_pre_exec_line && out.pre_exec_abi == PreExecAbi::Unknown)
    {
        const BYTE *p = (const BYTE *)out.fn_pre_exec_line;
        if (IsReadableRange(p, 48))
        {
            for (int k = 0; k < 40; ++k)
            {
                if (p[k] == 0x48 && p[k + 1] == 0x89 && (p[k + 2] == 0x15 || p[k + 2] == 0x0D))
                {
                    out.pre_exec_abi = (p[k + 2] == 0x15) ? PreExecAbi::RdxLine : PreExecAbi::RcxOnly;
                    int32_t disp = *(const int32_t *)(p + k + 3);
                    out.addr_m_curr_line = (void *)(p + k + 7 + disp);
                    break;
                }
            }
        }
    }

    // 4. Locate Line::sSourceFile from stack_get
    if (!out.addr_s_source_file)
    {
        auto it = out.dbgp_commands.find("stack_get");
        if (it != out.dbgp_commands.end() && IsReadableRange(it->second, 512))
        {
            const BYTE *p = (const BYTE *)it->second;
            for (int j = 0; j < 480; ++j)
            {
                if (p[j] == 0x4C && p[j + 1] == 0x8B && p[j + 2] == 0x0D)
                {
                    int32_t disp = *(const int32_t *)(p + j + 3);
                    out.addr_s_source_file = (void *)(p + j + 7 + disp);
                    break;
                }
            }
        }
    }
#else
    // x86 Tier-2 discovery
    if (!out.addr_g_script)
    {
        auto it = out.dbgp_commands.find("stop");
        if (it != out.dbgp_commands.end() && IsReadableRange(it->second, 48))
        {
            const BYTE *p = (const BYTE *)it->second;
            for (int j = 0; j + 6 <= 48; ++j)
            {
                if (p[j] == 0xB9)
                {
                    uintptr_t addr = *(const uintptr_t *)(p + j + 1);
                    if (addr >= (uintptr_t)(text_begin + text_size) && addr < (uintptr_t)(base + out.image_size))
                    {
                        out.addr_g_script = (void *)addr;
                        out.g_script_is_ptr = false;
                        break;
                    }
                }
                if (p[j] == 0x8B && p[j + 1] == 0x0D)
                {
                    uintptr_t addr = *(const uintptr_t *)(p + j + 2);
                    if (addr >= (uintptr_t)(text_begin + text_size) && addr < (uintptr_t)(base + out.image_size))
                    {
                        out.addr_g_script = (void *)addr;
                        out.g_script_is_ptr = true;
                        break;
                    }
                }
            }
        }
    }
    if (!out.fn_pre_exec_line)
    {
        std::map<uintptr_t, std::vector<const BYTE *>> sock_sites;
        for (size_t off = 0; off + 7 <= text_size; ++off)
        {
            const BYTE *p = text_begin + off;
            if (p[0] == 0x83 && p[1] == 0x3D && p[6] == 0xFF)
            {
                uintptr_t tgt = *(const uintptr_t *)(p + 2);
                if (tgt >= (uintptr_t)(text_begin + text_size) && tgt < (uintptr_t)(base + out.image_size))
                    sock_sites[tgt].push_back(p);
            }
        }
        uintptr_t best_sock = 0;
        const std::vector<const BYTE *> *best_locs = nullptr;
        for (const auto &kv : sock_sites)
        {
            if (!best_locs || kv.second.size() > best_locs->size())
            {
                best_sock = kv.first;
                best_locs = &kv.second;
            }
        }
        if (best_locs && best_locs->size() >= 5)
        {
            out.addr_m_socket = (void *)best_sock;
            std::map<uintptr_t, int> call_counts;
            for (const BYTE *site : *best_locs)
            {
                for (int k = 7; k < 36 && (site + k + 5) <= (text_begin + text_size); ++k)
                {
                    if (site[k] == 0xE8)
                    {
                        int32_t rel = *(const int32_t *)(site + k + 1);
                        uintptr_t tgt = (uintptr_t)(site + k + 5 + rel);
                        if (tgt >= (uintptr_t)text_begin && tgt < (uintptr_t)(text_begin + text_size))
                            call_counts[tgt]++;
                    }
                }
            }
            uintptr_t best_fn = 0;
            int best_cnt = 0;
            for (const auto &kv : call_counts)
            {
                if (kv.second > best_cnt)
                {
                    best_cnt = kv.second;
                    best_fn = kv.first;
                }
            }
            if (best_fn)
                out.fn_pre_exec_line = (void *)best_fn;
        }
    }
    if (out.fn_pre_exec_line && out.pre_exec_abi == PreExecAbi::Unknown)
    {
        const BYTE *p = (const BYTE *)out.fn_pre_exec_line;
        if (IsReadableRange(p, 40))
        {
            bool has_stack_arg = FindBytes(p, 24, "\x8B\x4C\x24", 3) != nullptr;
            out.pre_exec_abi = has_stack_arg ? PreExecAbi::Stdcall1 : PreExecAbi::FastcallRcx;
            for (int k = 0; k < 28; ++k)
            {
                if (p[k] == 0x89 && p[k + 1] == 0x0D)
                {
                    out.addr_m_curr_line = (void *)(*(const uintptr_t *)(p + k + 2));
                    break;
                }
            }
        }
    }
    if (!out.addr_s_source_file)
    {
        auto it = out.dbgp_commands.find("stack_get");
        if (it != out.dbgp_commands.end() && IsReadableRange(it->second, 512))
        {
            const BYTE *p = (const BYTE *)it->second;
            for (int j = 0; j < 480; ++j)
            {
                if (p[j] == 0x8B && (p[j + 1] == 0x15 || p[j + 1] == 0x0D || p[j + 1] == 0x35))
                {
                    uintptr_t addr = *(const uintptr_t *)(p + j + 2);
                    if (addr >= (uintptr_t)(text_begin + text_size) && addr < (uintptr_t)(base + out.image_size))
                    {
                        out.addr_s_source_file = (void *)addr;
                        break;
                    }
                }
            }
        }
    }
    // 5. Detect built-in AHK_ATTACH_DEBUGGER live-attach message handler
#endif
    if (!out.has_attach_msg)
    {
        static const wchar_t kAttachW[] = L"AHK_ATTACH_DEBUGGER";
        if (FindBytes(rdata_begin, rdata_size, kAttachW, sizeof(kAttachW)) ||
            FindBytes(base, out.image_size, kAttachW, sizeof(kAttachW)))
        {
            out.has_attach_msg = true;
        }
    }
}

} // namespace

bool Initialize(const std::wstring &profiles_dir, const pe::Info &pe_info,
                TargetLayout &out_layout, Capabilities &out_caps)
{
    out_layout = TargetLayout{};
    out_layout.module_base = (BYTE *)GetModuleHandleW(nullptr);
    out_layout.bits = sizeof(void *) * 8;
    out_layout.image_size = pe_info.size_of_image;

    LoadTier1Profile(profiles_dir, pe_info, out_layout.module_base, out_layout);
    RunTier2Scanner(out_layout.module_base, out_layout);

    out_caps.mem_trace = (out_layout.fn_pre_exec_line != nullptr &&
                          out_layout.pre_exec_abi != PreExecAbi::Unknown);
    out_caps.mem_symbols = (out_layout.addr_s_source_file != nullptr ||
                            out_layout.addr_g_script != nullptr);
    out_caps.live_attach = (out_layout.fn_connect != nullptr || out_layout.has_attach_msg);
    out_caps.eval = out_caps.mem_symbols;
    return out_caps.mem_trace || out_caps.mem_symbols;
}

json::Value CapabilitiesToJson(const Capabilities &c)
{
    json::Value caps = json::Value::Object();
    caps.Set("dbgp", json::Value::Bool(c.dbgp));
    caps.Set("iatDialogs", json::Value::Bool(c.iat_dialogs));
    caps.Set("vehCrash", json::Value::Bool(c.veh_crash));
    caps.Set("memTrace", json::Value::Bool(c.mem_trace));
    caps.Set("memSymbols", json::Value::Bool(c.mem_symbols));
    caps.Set("hwWatchpoints", json::Value::Bool(c.hw_watchpoints));
    caps.Set("liveAttach", json::Value::Bool(c.live_attach));
    caps.Set("validateHook", json::Value::Bool(c.validate_hook));
    caps.Set("eval", json::Value::Bool(c.eval));
    return caps;
}

} // namespace discovery
