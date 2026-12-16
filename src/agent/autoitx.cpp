// AutoItX automation bridge implementation. See autoitx.h.
#include "autoitx.h"
#include "../common/encoding.h"
#include "../common/pe_info.h"

#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <string>
#include <vector>

namespace autoitx {
namespace {

std::atomic<bool> g_init{false};
HMODULE g_mod = nullptr;
std::string g_module_name;

// --- Expression eval engine -------------------------------------------------
// AutoItX ships the AutoIt numeric term parser (recursive-descent lexer) but not
// a standalone full-expression evaluator; the binary-expression executor is
// embedded in the script-line compiler. We rebuild idle expression eval on the
// native term parser: it parses one numeric term, returns it as a double and
// advances the input pointer, so we collect terms + operators and apply operator
// precedence ourselves. Engine offsets are SHA-pinned per build.
std::atomic<bool> g_eval_ok{false};
typedef long long *(*FnMkCtx)(long long *, unsigned int *);
typedef unsigned long long (*FnTermExec)(void *, unsigned long long *, void *);
FnMkCtx g_mkctx = nullptr;
FnTermExec g_termexec = nullptr;

// SHA-256 of AutoItX3_x64.dll / AutoItX3.dll (3.3.18.0) and the term-parser RVAs.
constexpr const char *kAxSha_x64 =
    "5330debd46771f496f32d951dc933edda75498d7a929d3ca57494d8646e8db8e";
constexpr uintptr_t kAxRvaTermExec_x64 = 0x49b24; // sub_180049b24 term evaluator
constexpr uintptr_t kAxRvaMkCtx_x64 = 0x446b8;    // sub_1800446b8 eval-context builder

constexpr const char *kAxSha_x86 =
    "f6eaf5f179759a42b330af96b822de259437a8dfe7a241576d8f70b558ed8627";

// Exact WINAPI prototypes. x86 stdcall requires calling each export with its
// precise argument count (the callee pops the stack), so we dispatch by shape
// rather than through a generic pointer.
typedef void(WINAPI *FnVoidI)(int);
typedef int(WINAPI *FnIV)();
typedef int(WINAPI *FnIW)(const wchar_t *);
typedef int(WINAPI *FnIWI)(const wchar_t *, int);
typedef int(WINAPI *FnIWW)(const wchar_t *, const wchar_t *);
typedef int(WINAPI *FnIWWI)(const wchar_t *, const wchar_t *, int);
typedef HWND(WINAPI *FnHWW)(const wchar_t *, const wchar_t *);
typedef void(WINAPI *FnVWWOI)(const wchar_t *, const wchar_t *, wchar_t *, int);
typedef int(WINAPI *FnIWWOR)(const wchar_t *, const wchar_t *, RECT *);
typedef void(WINAPI *FnVOI)(wchar_t *, int);
typedef void(WINAPI *FnVW)(const wchar_t *);
typedef void(WINAPI *FnVOP)(POINT *);
typedef int(WINAPI *FnIII)(int, int);
typedef void(WINAPI *FnVWI)(const wchar_t *, int);

enum Shape {
    S_V_I,    // Sleep(ms)
    S_I_V,    // error(), IsAdmin()
    S_I_W,    // ProcessExists(name)
    S_I_WI,   // ProcessWait(name,timeout), AutoItSetOption(opt,val)
    S_I_WW,   // WinExists, WinActivate, WinClose
    S_I_WWI,  // WinWait(title,text,timeout), Run(prog,dir,show)
    S_H_WW,   // WinGetHandle(title,text)
    S_V_WWOI, // WinGetTitle, ControlGetFocus -> out string
    S_I_WWOR, // WinGetPos -> out RECT
    S_V_OI,   // ClipGet -> out string
    S_V_W,    // ClipPut(text)
    S_V_OP,   // MouseGetPos -> out POINT
    S_I_II,   // PixelGetColor(x,y)
    S_V_WI,   // Send(text,mode)
};

struct Entry {
    const char *name;
    Shape shape;
    int n_input; // user-supplied args (out buffers are managed internally)
    const char *sig;
};

// Curated subset: benign inspection/automation plus a few common actions. Each
// entry is invoked through its exact prototype above.
const Entry kTable[] = {
    {"Sleep", S_V_I, 1, "Sleep(ms:int)"},
    {"error", S_I_V, 0, "error() -> int"},
    {"IsAdmin", S_I_V, 0, "IsAdmin() -> int"},
    {"ProcessExists", S_I_W, 1, "ProcessExists(name:str) -> pid:int"},
    {"ProcessWait", S_I_WI, 2, "ProcessWait(name:str, timeout:int) -> int"},
    {"AutoItSetOption", S_I_WI, 2, "AutoItSetOption(option:str, value:int) -> int"},
    {"WinExists", S_I_WW, 2, "WinExists(title:str, text:str) -> int"},
    {"WinActivate", S_I_WW, 2, "WinActivate(title:str, text:str) -> int"},
    {"WinClose", S_I_WW, 2, "WinClose(title:str, text:str) -> int"},
    {"WinWait", S_I_WWI, 3, "WinWait(title:str, text:str, timeout:int) -> int"},
    {"Run", S_I_WWI, 3, "Run(program:str, dir:str, show:int) -> pid:int"},
    {"WinGetHandle", S_H_WW, 2, "WinGetHandle(title:str, text:str) -> hwnd:int"},
    {"WinGetTitle", S_V_WWOI, 2, "WinGetTitle(title:str, text:str) -> str"},
    {"ControlGetFocus", S_V_WWOI, 2, "ControlGetFocus(title:str, text:str) -> str"},
    {"WinGetPos", S_I_WWOR, 2, "WinGetPos(title:str, text:str) -> {x,y,width,height}"},
    {"ClipGet", S_V_OI, 0, "ClipGet() -> str"},
    {"ClipPut", S_V_W, 1, "ClipPut(text:str)"},
    {"MouseGetPos", S_V_OP, 0, "MouseGetPos() -> {x,y}"},
    {"PixelGetColor", S_I_II, 2, "PixelGetColor(x:int, y:int) -> int"},
    {"Send", S_V_WI, 2, "Send(text:str, mode:int)"},
};

const Entry *Find(const std::string &name)
{
    // Accept both bare names ("WinExists") and the AU3_ export spelling.
    std::string bare = name;
    if (bare.rfind("AU3_", 0) == 0)
        bare = bare.substr(4);
    for (const auto &e : kTable)
        if (_stricmp(e.name, bare.c_str()) == 0)
            return &e;
    return nullptr;
}

std::wstring ArgW(const std::vector<json::Value> &args, size_t i)
{
    if (i < args.size() && args[i].IsString())
        return enc::Utf8ToWide(args[i].AsString());
    return std::wstring();
}

int ArgI(const std::vector<json::Value> &args, size_t i, int def = 0)
{
    if (i < args.size())
    {
        if (args[i].IsNumber())
            return (int)args[i].AsInt64(def);
        if (args[i].IsString())
            return (int)_wtoi(enc::Utf8ToWide(args[i].AsString()).c_str());
    }
    return def;
}

constexpr int kOutCap = 4096;

} // namespace

bool Detect()
{
    if (GetModuleHandleW(L"AutoItX3_x64.dll"))
        return true;
    if (GetModuleHandleW(L"AutoItX3.dll"))
        return true;
    return false;
}

bool Initialize(const ipc::AgentConfig &cfg, discovery::Capabilities &caps)
{
    (void)cfg;
    g_mod = GetModuleHandleW(L"AutoItX3_x64.dll");
    if (g_mod)
        g_module_name = "AutoItX3_x64.dll";
    else
    {
        g_mod = GetModuleHandleW(L"AutoItX3.dll");
        if (g_mod)
            g_module_name = "AutoItX3.dll";
    }
    if (!g_mod)
        return false;

    // The host must have called AU3_Init before agent startup; verify the engine is up
    // by resolving a benign export and checking AU3_error is callable.
    if (!GetProcAddress(g_mod, "AU3_Init") || !GetProcAddress(g_mod, "AU3_error"))
        return false;

    g_init.store(true);

    // Pin the numeric term-parser engine by SHA so eval only arms on a known build.
    g_eval_ok.store(false);
    g_mkctx = nullptr;
    g_termexec = nullptr;
    wchar_t modpath[MAX_PATH * 2];
    DWORD n = GetModuleFileNameW(g_mod, modpath, (DWORD)_countof(modpath));
    if (n)
    {
        std::string sha = pe::Sha256OfFile(std::wstring(modpath, n));
        for (auto &ch : sha) ch = (char)tolower((unsigned char)ch);
        BYTE *b = (BYTE *)g_mod;
#ifndef _WIN64
        (void)b; // x86 eval uses the CRT literal parser, not a pinned engine offset
        if (sha == kAxSha_x86)
            g_eval_ok.store(true);
#else
        if (sha == kAxSha_x64)
        {
            g_termexec = (FnTermExec)(b + kAxRvaTermExec_x64);
            g_mkctx = (FnMkCtx)(b + kAxRvaMkCtx_x64);
            g_eval_ok.store(true);
        }
#endif
    }

    caps.eval = g_eval_ok.load();
    caps.mem_symbols = true;
    return true;
}

void Shutdown()
{
    g_init.store(false);
    g_mod = nullptr;
}

void InitEngine()
{
    if (!g_mod)
        return;
    auto fn = (void(WINAPI *)())GetProcAddress(g_mod, "AU3_Init");
    if (fn)
        fn();
}

bool IsInitialized() { return g_init.load(); }

namespace {
// POD-only SEH worker: parse one numeric term with the native AutoIt term parser.
// Returns 1 on success (advances cur, writes the double), 0 when nothing more can
// be parsed, -1 on a guarded access violation.
#ifndef _WIN64
// x86: the native lexer returns only a clamped int32, which would silently corrupt
// large integers / hex / leading-dot literals. Parse the numeric literal with the
// CRT (double) instead so every value is exact; the recursive-descent layer above
// still supplies parentheses, unary signs and precedence.
int ParseTermRaw(const wchar_t *&cur, double &out)
{
    wchar_t *end = nullptr;
    double d = wcstod(cur, &end);
    if (!end || end == cur)
        return 0;
    cur = end;
    out = d;
    return 1;
}
#else
// x64: context+8 is passed to the term evaluator and the numeric result is the
// double at result[0].
int ParseTermRaw(const wchar_t *&cur, double &out)
{
    __try
    {
        unsigned char ctx[64] = {};
        g_mkctx((long long *)ctx, nullptr);
        const wchar_t *adv = nullptr;
        unsigned long long v1[8] = {};
        v1[0] = (unsigned long long)cur;
        v1[1] = (unsigned long long)&adv;
        unsigned char result[784] = {};
        g_termexec(ctx + 8, v1, result);
        double d;
        memcpy(&d, result, 8);
        out = d;
        if (!adv || adv <= cur)
            return 0;
        cur = adv;
        return 1;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return -1;
    }
}
#endif

std::string FormatNumber(double v)
{
    char buf[64];
    if (v == (double)(long long)v && v < 9.2e18 && v > -9.2e18)
        snprintf(buf, sizeof(buf), "%lld", (long long)v);
    else
        snprintf(buf, sizeof(buf), "%.15g", v);
    return buf;
}

// Full-expression evaluation. AutoItX ships the numeric term parser but not the
// script interpreter's expression executor / builtin table / variable store, so a
// variant (string|number) recursive-descent evaluator is built on top of the native
// term parser. It adds string literals, '&' concatenation, arithmetic precedence,
// parentheses and a curated set of common AutoIt builtins. Script variables are not
// available in the automation DLL and are reported as unsupported.
struct Val {
    bool is_str;
    std::wstring s;
    double d;
};
Val ValNum(double v) { return Val{false, std::wstring(), v}; }
Val ValStr(std::wstring v) { return Val{true, std::move(v), 0.0}; }
double ValAsNum(const Val &v) { return v.is_str ? wcstod(v.s.c_str(), nullptr) : v.d; }
std::wstring ValAsStr(const Val &v)
{
    if (v.is_str) return v.s;
    return enc::Utf8ToWide(FormatNumber(v.d));
}

struct EvalState { const wchar_t *cur; bool failed; bool divzero; std::string err; bool fallback = false; };

void SkipWs(EvalState &s)
{
    while (*s.cur == L' ' || *s.cur == L'\t') s.cur++;
}

Val ParseExpr(EvalState &s);
Val CallBuiltin(EvalState &s, const std::wstring &name);

// AutoIt StringFormat: C-style % formatting (flags/width/precision; d i u o x X
// f e g c s %). Sets `err` on a bad conversion or a missing argument.
std::wstring AutoItStringFormat(const std::wstring &fmt, const std::vector<Val> &a,
                                size_t &ai, bool &err)
{
    std::wstring out;
    for (size_t i = 0; i < fmt.size(); ++i)
    {
        wchar_t c = fmt[i];
        if (c != L'%') { out += c; continue; }
        if (i + 1 < fmt.size() && fmt[i + 1] == L'%') { out += L'%'; ++i; continue; }
        size_t j = i + 1;
        std::wstring spec = L"%";
        while (j < fmt.size() && wcschr(L"-+0 #", fmt[j]) != nullptr) { spec += fmt[j]; ++j; }
        while (j < fmt.size() && iswdigit(fmt[j])) { spec += fmt[j]; ++j; }
        if (j < fmt.size() && fmt[j] == L'.')
        {
            spec += L'.';
            ++j;
            while (j < fmt.size() && iswdigit(fmt[j])) { spec += fmt[j]; ++j; }
        }
        if (j >= fmt.size()) { err = true; return out; }
        wchar_t conv = fmt[j];
        i = j;
        if (ai >= a.size()) { err = true; return out; }
        wchar_t buf[512] = {};
        int n = -1;
        switch (conv)
        {
        case L'd': case L'i':
            spec += L"lld";
            n = swprintf(buf, 512, spec.c_str(), (long long)ValAsNum(a[ai++]));
            break;
        case L'u': case L'o': case L'x': case L'X':
            spec += L"ll";
            spec += conv;
            n = swprintf(buf, 512, spec.c_str(),
                         (unsigned long long)(long long)ValAsNum(a[ai++]));
            break;
        case L'f': case L'F': case L'e': case L'E': case L'g': case L'G':
            spec += conv;
            n = swprintf(buf, 512, spec.c_str(), ValAsNum(a[ai++]));
            break;
        case L'c':
            spec += L"c";
            n = swprintf(buf, 512, spec.c_str(), (wint_t)(int)ValAsNum(a[ai++]));
            break;
        case L's':
        {
            spec += L"s";
            std::wstring sv = ValAsStr(a[ai++]);
            n = swprintf(buf, 512, spec.c_str(), sv.c_str());
            break;
        }
        default:
            err = true;
            return out;
        }
        if (n < 0) { err = true; return out; }
        out.append(buf, (size_t)(n < 512 ? n : 511));
    }
    return out;
}

Val ParseFactor(EvalState &s)
{
    SkipWs(s);
    if (*s.cur == L'(')
    {
        s.cur++;
        Val v = ParseExpr(s);
        SkipWs(s);
        if (*s.cur == L')') s.cur++;
        else s.failed = true;
        return v;
    }
    if (*s.cur == L'+') { s.cur++; return ParseFactor(s); }
    if (*s.cur == L'-') { s.cur++; return ValNum(-ValAsNum(ParseFactor(s))); }
    if (*s.cur == L'$')
    {
        s.failed = true;
        s.fallback = true;
        s.err = "script variables are not available in the AutoItX automation DLL";
        return ValNum(0);
    }
    if (*s.cur == L'@')
    {
        s.cur++;
        std::wstring name;
        while (iswalnum(*s.cur) || *s.cur == L'_') { name += *s.cur; s.cur++; }
        if (_wcsicmp(name.c_str(), L"CRLF") == 0) return ValStr(L"\r\n");
        if (_wcsicmp(name.c_str(), L"CR") == 0) return ValStr(L"\r");
        if (_wcsicmp(name.c_str(), L"LF") == 0) return ValStr(L"\n");
        if (_wcsicmp(name.c_str(), L"TAB") == 0) return ValStr(L"\t");
        s.failed = true;
        s.fallback = true;
        s.err = "unsupported AutoItX macro: @" + enc::WideToUtf8(name);
        return ValNum(0);
    }
    if (*s.cur == L'"' || *s.cur == L'\'')
    {
        wchar_t q = *s.cur++;
        std::wstring str;
        while (*s.cur && *s.cur != q)
        {
            if (*s.cur == q && s.cur[1] == q) { str += q; s.cur += 2; }
            else { str += *s.cur; s.cur++; }
        }
        if (*s.cur == q) s.cur++;
        else s.failed = true;
        return ValStr(std::move(str));
    }
    if (iswalpha(*s.cur) || *s.cur == L'_')
    {
        std::wstring name;
        while (iswalnum(*s.cur) || *s.cur == L'_') { name += *s.cur; s.cur++; }
        SkipWs(s);
        if (*s.cur == L'(') return CallBuiltin(s, name);
        s.failed = true;
        s.fallback = true;
        s.err = "script variables are not available in the AutoItX automation DLL: " +
                enc::WideToUtf8(name);
        return ValNum(0);
    }
    double d = 0;
    int rc = ParseTermRaw(s.cur, d);
    if (rc <= 0) { s.failed = true; s.fallback = true; return ValNum(0); }
    return ValNum(d);
}

Val ParseTerm(EvalState &s)
{
    Val v = ParseFactor(s);
    while (!s.failed)
    {
        SkipWs(s);
        wchar_t op = *s.cur;
        if (op != L'*' && op != L'/') break;
        s.cur++;
        double r = ValAsNum(ParseFactor(s));
        if (op == L'/')
        {
            if (r == 0.0) { s.divzero = true; return ValNum(0); }
            v = ValNum(ValAsNum(v) / r);
        }
        else
            v = ValNum(ValAsNum(v) * r);
    }
    return v;
}

Val ParseArith(EvalState &s)
{
    Val v = ParseTerm(s);
    while (!s.failed)
    {
        SkipWs(s);
        wchar_t op = *s.cur;
        if (op != L'+' && op != L'-') break;
        s.cur++;
        double r = ValAsNum(ParseTerm(s));
        v = ValNum((op == L'+') ? ValAsNum(v) + r : ValAsNum(v) - r);
    }
    return v;
}

// '&' concatenation binds looser than arithmetic.
Val ParseExpr(EvalState &s)
{
    Val v = ParseArith(s);
    while (!s.failed)
    {
        SkipWs(s);
        if (*s.cur != L'&') break;
        s.cur++;
        Val r = ParseArith(s);
        v = ValStr(ValAsStr(v) + ValAsStr(r));
    }
    return v;
}

// Curated common AutoIt builtins (string / math / bit). Names are case-insensitive.
Val CallBuiltin(EvalState &s, const std::wstring &name)
{
    s.cur++; // '('
    std::vector<Val> a;
    SkipWs(s);
    if (*s.cur != L')')
    {
        while (!s.failed)
        {
            a.push_back(ParseExpr(s));
            SkipWs(s);
            if (*s.cur == L',') { s.cur++; SkipWs(s); continue; }
            break;
        }
    }
    if (*s.cur == L')') s.cur++;
    else { s.failed = true; return ValNum(0); }
    auto need = [&](size_t n) {
        if (a.size() < n) { s.failed = true; s.fallback = true;
            s.err = enc::WideToUtf8(name) + " expects " +
            std::to_string(n) + " argument(s)"; }
        return a.size() >= n;
    };
    auto S = [&](size_t i) { return ValAsStr(a[i]); };
    auto N = [&](size_t i) { return ValAsNum(a[i]); };
    const wchar_t *f = name.c_str();
    auto is = [&](const wchar_t *n) { return _wcsicmp(f, n) == 0; };

    if (is(L"StringUpper")) { if (!need(1)) return ValNum(0); std::wstring t = S(0);
        for (auto &c : t) c = towupper(c); return ValStr(t); }
    if (is(L"StringLower")) { if (!need(1)) return ValNum(0); std::wstring t = S(0);
        for (auto &c : t) c = towlower(c); return ValStr(t); }
    if (is(L"StringLen")) { if (!need(1)) return ValNum(0); return ValNum((double)S(0).size()); }
    if (is(L"StringLeft")) { if (!need(2)) return ValNum(0); std::wstring t = S(0);
        int n = (int)N(1); if (n < 0) n = 0; return ValStr(t.substr(0, (size_t)n)); }
    if (is(L"StringRight")) { if (!need(2)) return ValNum(0); std::wstring t = S(0);
        int n = (int)N(1); if (n < 0) n = 0;
        return ValStr(n >= (int)t.size() ? t : t.substr(t.size() - (size_t)n)); }
    if (is(L"StringMid")) { if (!need(2)) return ValNum(0); std::wstring t = S(0);
        int st = (int)N(1); if (st < 1) st = 1;
        size_t start = (size_t)(st - 1); if (start > t.size()) start = t.size();
        size_t cnt = a.size() >= 3 ? (size_t)((int)N(2) < 0 ? 0 : (int)N(2)) : t.size() - start;
        return ValStr(t.substr(start, cnt)); }
    if (is(L"StringReverse")) { if (!need(1)) return ValNum(0); std::wstring t = S(0);
        std::reverse(t.begin(), t.end()); return ValStr(t); }
    if (is(L"StringReplace")) { if (!need(3)) return ValNum(0); std::wstring t = S(0),
        find = S(1), rep = S(2); if (find.empty()) return ValStr(t);
        std::wstring out; size_t pos = 0, hit;
        while ((hit = t.find(find, pos)) != std::wstring::npos)
        { out += t.substr(pos, hit - pos); out += rep; pos = hit + find.size(); }
        out += t.substr(pos); return ValStr(out); }
    if (is(L"StringInStr")) { if (!need(2)) return ValNum(0); std::wstring t = S(0), sub = S(1);
        int cs = a.size() >= 3 ? (int)N(2) : 0;
        int occ = a.size() >= 4 ? (int)N(3) : 1;
        int start = a.size() >= 5 ? (int)N(4) : 1;
        if (sub.empty()) return ValNum(0);
        if (occ < 1) occ = 1;
        if (start < 1) start = 1;
        if ((size_t)(start - 1) > t.size()) return ValNum(0);
        std::wstring hay = t, needle = sub;
        if (cs != 1)
        {
            for (auto &c : hay) c = towlower(c);
            for (auto &c : needle) c = towlower(c);
        }
        size_t pos = (size_t)(start - 1);
        for (int k = 0; k < occ; ++k)
        {
            size_t hit = hay.find(needle, pos);
            if (hit == std::wstring::npos) return ValNum(0);
            if (k == occ - 1) return ValNum((double)(hit + 1));
            pos = hit + 1;
        }
        return ValNum(0); }
    if (is(L"StringTrimLeft")) { if (!need(2)) return ValNum(0); std::wstring t = S(0);
        int n = (int)N(1); if (n < 0) n = 0; return ValStr(n >= (int)t.size() ? L"" : t.substr((size_t)n)); }
    if (is(L"StringTrimRight")) { if (!need(2)) return ValNum(0); std::wstring t = S(0);
        int n = (int)N(1); if (n < 0) n = 0;
        return ValStr(n >= (int)t.size() ? L"" : t.substr(0, t.size() - (size_t)n)); }
    if (is(L"StringStripWS")) { if (!need(1)) return ValNum(0); std::wstring t = S(0);
        int flag = a.size() >= 2 ? (int)N(1) : 0;
        // AutoIt flags: 1 = strip leading WS, 2 = strip trailing WS,
        // 4 = collapse runs of WS to one space, 8 = remove all WS.
        if (flag & 1) { size_t i = 0; while (i < t.size() && (t[i] == L' ' || t[i] == L'\t')) i++; t.erase(0, i); }
        if (flag & 2) { size_t e = t.size(); while (e > 0 && (t[e - 1] == L' ' || t[e - 1] == L'\t')) e--; t.erase(e); }
        if (flag & 4) { std::wstring o; for (wchar_t c : t) {
            if (c == L' ' || c == L'\t' || c == L'\r' || c == L'\n') { if (o.empty() || o.back() != L' ') o += L' '; }
            else o += c; } t = o; }
        if (flag & 8) { std::wstring o; for (wchar_t c : t)
            if (!(c == L' ' || c == L'\t' || c == L'\r' || c == L'\n')) o += c; t = o; }
        return ValStr(t); }
    if (is(L"StringIsAlpha")) { if (!need(1)) return ValNum(0); std::wstring t = S(0);
        if (t.empty()) return ValNum(0); for (wchar_t c : t) if (!iswalpha(c)) return ValNum(0);
        return ValNum(1); }
    if (is(L"StringIsDigit")) { if (!need(1)) return ValNum(0); std::wstring t = S(0);
        if (t.empty()) return ValNum(0); for (wchar_t c : t) if (!iswdigit(c)) return ValNum(0);
        return ValNum(1); }
    if (is(L"StringIsAlNum")) { if (!need(1)) return ValNum(0); std::wstring t = S(0);
        if (t.empty()) return ValNum(0); for (wchar_t c : t) if (!iswalnum(c)) return ValNum(0);
        return ValNum(1); }
    if (is(L"StringIsSpace")) { if (!need(1)) return ValNum(0); std::wstring t = S(0);
        if (t.empty()) return ValNum(0); for (wchar_t c : t) if (!iswspace(c)) return ValNum(0);
        return ValNum(1); }
    if (is(L"StringIsLower")) { if (!need(1)) return ValNum(0); std::wstring t = S(0);
        if (t.empty()) return ValNum(0); for (wchar_t c : t) if (!iswlower(c)) return ValNum(0);
        return ValNum(1); }
    if (is(L"StringIsUpper")) { if (!need(1)) return ValNum(0); std::wstring t = S(0);
        if (t.empty()) return ValNum(0); for (wchar_t c : t) if (!iswupper(c)) return ValNum(0);
        return ValNum(1); }
    if (is(L"StringIsInt")) { if (!need(1)) return ValNum(0); std::wstring t = S(0);
        if (t.empty()) return ValNum(0); size_t i = (t[0] == L'+' || t[0] == L'-') ? 1 : 0;
        if (i >= t.size()) return ValNum(0); for (; i < t.size(); i++) if (!iswdigit(t[i])) return ValNum(0);
        return ValNum(1); }
    if (is(L"StringCompare")) { if (!need(2)) return ValNum(0);
        int r = _wcsicmp(S(0).c_str(), S(1).c_str()); return ValNum(r < 0 ? -1 : (r > 0 ? 1 : 0)); }
    if (is(L"Chr")) { if (!need(1)) return ValNum(0); return ValStr(std::wstring(1, (wchar_t)(int)N(0))); }
    if (is(L"Asc")) { if (!need(1)) return ValNum(0); std::wstring t = S(0);
        return ValNum(t.empty() ? 0 : (double)(unsigned short)t[0]); }
    if (is(L"Abs")) { if (!need(1)) return ValNum(0); return ValNum(fabs(N(0))); }
    if (is(L"Int")) { if (!need(1)) return ValNum(0); return ValNum((double)(long long)N(0)); }
    if (is(L"Number")) { if (!need(1)) return ValNum(0); return ValNum(N(0)); }
    if (is(L"Sqrt")) { if (!need(1)) return ValNum(0); if (N(0) < 0) { s.failed = true;
        s.err = "Sqrt of negative"; return ValNum(0); } return ValNum(sqrt(N(0))); }
    if (is(L"Mod")) { if (!need(2)) return ValNum(0); long long b = (long long)N(1);
        if (b == 0) { s.divzero = true; return ValNum(0); }
        return ValNum((double)((long long)N(0) % b)); }
    if (is(L"Round")) { if (!need(1)) return ValNum(0);
        int dp = a.size() >= 2 ? (int)N(1) : 0; double m = pow(10.0, dp);
        return ValNum(floor(N(0) * m + 0.5) / m); }
    if (is(L"Floor")) { if (!need(1)) return ValNum(0); return ValNum(floor(N(0))); }
    if (is(L"Ceiling")) { if (!need(1)) return ValNum(0); return ValNum(ceil(N(0))); }
    if (is(L"Sin")) { if (!need(1)) return ValNum(0); return ValNum(sin(N(0))); }
    if (is(L"Cos")) { if (!need(1)) return ValNum(0); return ValNum(cos(N(0))); }
    if (is(L"Tan")) { if (!need(1)) return ValNum(0); return ValNum(tan(N(0))); }
    if (is(L"ASin")) { if (!need(1)) return ValNum(0); return ValNum(asin(N(0))); }
    if (is(L"ACos")) { if (!need(1)) return ValNum(0); return ValNum(acos(N(0))); }
    if (is(L"ATan")) { if (!need(1)) return ValNum(0); return ValNum(atan(N(0))); }
    if (is(L"Exp")) { if (!need(1)) return ValNum(0); return ValNum(exp(N(0))); }
    if (is(L"Log")) { if (!need(1)) return ValNum(0); if (N(0) <= 0) { s.failed = true;
        s.err = "Log of non-positive"; return ValNum(0); } return ValNum(log(N(0))); }
    if (is(L"BitAND")) { if (!need(2)) return ValNum(0);
        return ValNum((double)((long long)N(0) & (long long)N(1))); }
    if (is(L"BitOR")) { if (!need(2)) return ValNum(0);
        return ValNum((double)((long long)N(0) | (long long)N(1))); }
    if (is(L"BitXOR")) { if (!need(2)) return ValNum(0);
        return ValNum((double)((long long)N(0) ^ (long long)N(1))); }
    if (is(L"BitNOT")) { if (!need(1)) return ValNum(0);
        return ValNum((double)(~(long long)N(0))); }
    if (is(L"BitShift")) { if (!need(2)) return ValNum(0); long long v = (long long)N(0);
        int sh = (int)N(1); return ValNum((double)(sh >= 0 ? (v >> sh) : (v << (-sh)))); }
    if (is(L"String")) { if (!need(1)) return ValNum(0); return ValStr(ValAsStr(a[0])); }
    if (is(L"StringFormat")) { if (!need(1)) return ValNum(0);
        size_t ai = 1; bool ferr = false;
        std::wstring r = AutoItStringFormat(S(0), a, ai, ferr);
        if (ferr) { s.failed = true; s.err = "StringFormat: invalid format or missing argument"; return ValNum(0); }
        return ValStr(r); }
    if (is(L"StringStripCR")) { if (!need(1)) return ValNum(0); std::wstring t = S(0), o;
        for (wchar_t c : t) if (c != L'\r') o += c; return ValStr(o); }
    if (is(L"StringAddCR")) { if (!need(1)) return ValNum(0); std::wstring t = S(0), o;
        for (wchar_t c : t) { if (c == L'\n') o += L'\r'; o += c; } return ValStr(o); }
    if (is(L"StringIsFloat")) { if (!need(1)) return ValNum(0); std::wstring t = S(0);
        if (t.empty()) return ValNum(0);
        wchar_t *end = nullptr; wcstod(t.c_str(), &end);
        return ValNum((end && end != t.c_str() && *end == L'\0') ? 1 : 0); }
    if (is(L"StringIsXDigit")) { if (!need(1)) return ValNum(0); std::wstring t = S(0);
        if (t.empty()) return ValNum(0);
        for (wchar_t c : t) if (!iswxdigit(c)) return ValNum(0);
        return ValNum(1); }
    if (is(L"StringIsASCII")) { if (!need(1)) return ValNum(0); std::wstring t = S(0);
        if (t.empty()) return ValNum(0);
        for (wchar_t c : t) if ((unsigned)c > 127) return ValNum(0);
        return ValNum(1); }
    if (is(L"Hex")) { if (!need(1)) return ValNum(0);
        long long v = (long long)N(0);
        int w = a.size() >= 2 ? (int)N(1) : 8;
        if (w < 1) w = 1;
        if (w > 32) w = 32;
        unsigned long long uv = (v < 0) ? (unsigned long long)(unsigned int)(int)v : (unsigned long long)v;
        if (w < 16) uv &= (1ULL << (4 * w)) - 1;
        wchar_t buf[64];
        swprintf(buf, 64, L"%0*llX", w, uv);
        return ValStr(buf); }
    if (is(L"Dec")) { if (!need(1)) return ValNum(0); std::wstring t = S(0);
        if (t.empty()) return ValNum(0);
        for (wchar_t c : t) if (!iswxdigit(c)) return ValNum(0);
        return ValNum((double)wcstoull(t.c_str(), nullptr, 16)); }
    if (is(L"IsString")) { if (!need(1)) return ValNum(0); return ValNum(a[0].is_str ? 1 : 0); }
    if (is(L"IsNumber")) { if (!need(1)) return ValNum(0); return ValNum(a[0].is_str ? 0 : 1); }
    if (is(L"IsInt")) { if (!need(1)) return ValNum(0);
        return ValNum((!a[0].is_str && a[0].d == (double)(long long)a[0].d) ? 1 : 0); }
    if (is(L"IsFloat")) { if (!need(1)) return ValNum(0);
        return ValNum((!a[0].is_str && a[0].d != (double)(long long)a[0].d) ? 1 : 0); }
    if (is(L"Eval")) { s.failed = true; s.fallback = true;
        s.err = "Eval/variables are not available in the AutoItX automation DLL"; return ValNum(0); }

    s.failed = true;
    s.fallback = true;
    s.err = "unsupported AutoItX builtin: " + enc::WideToUtf8(name);
    return ValNum(0);
}
} // namespace

json::Value Eval(const std::string &expr)
{
    json::Value out = json::Value::Object();
    if (!g_eval_ok.load())
    {
        out.Set("ok", json::Value::Bool(false));
        out.Set("error", json::Value::String("AutoItX expression eval is not available for this build"));
        return out;
    }
    std::wstring w = enc::Utf8ToWide(expr);
    EvalState s{w.c_str(), false, false, std::string()};
    Val res = ParseExpr(s);
    SkipWs(s);
    if (s.divzero)
    {
        out.Set("ok", json::Value::Bool(false));
        out.Set("error", json::Value::String("division by zero"));
        return out;
    }
    if (s.failed || *s.cur != L'\0')
    {
        out.Set("ok", json::Value::Bool(false));
        out.Set("error", json::Value::String(s.err.empty() ?
            "AutoItX could not parse the expression" : s.err));
        // Unsupported constructs (variables, @macros, unknown builtins, parse
        // leftovers) can still be handled by the hub's AutoIt3 one-shot fallback.
        bool fb = s.fallback || (!s.failed && *s.cur != L'\0');
        out.Set("fallback", json::Value::Bool(fb));
        return out;
    }
    out.Set("ok", json::Value::Bool(true));
    out.Set("result", json::Value::String(enc::WideToUtf8(ValAsStr(res))));
    return out;
}

json::Value RuntimeInspect()
{
    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("runtime", json::Value::String("AutoItX"));
    out.Set("module", json::Value::String(g_module_name));
    out.Set("evalReady", json::Value::Bool(g_eval_ok.load()));
    out.Set("automation", json::Value::Bool(g_init.load()));
    out.Set("evalEngine", json::Value::String(g_eval_ok.load() ? "native-term-parser" : "unavailable"));
    return out;
}

json::Value List()
{
    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("module", json::Value::String(g_module_name));
    out.Set("initialized", json::Value::Bool(g_init.load()));
    json::Value arr = json::Value::Array();
    for (const auto &e : kTable)
    {
        json::Value item = json::Value::Object();
        item.Set("name", json::Value::String(e.name));
        item.Set("signature", json::Value::String(e.sig));
        item.Set("args", json::Value::Int(e.n_input));
        arr.items.push_back(std::move(item));
    }
    out.Set("functions", std::move(arr));
    return out;
}

json::Value Call(const std::string &func, const std::vector<json::Value> &args)
{
    json::Value out = json::Value::Object();
    if (!g_init.load() || !g_mod)
    {
        out.Set("ok", json::Value::Bool(false));
        out.Set("error", json::Value::String("AutoItX bridge not initialized"));
        return out;
    }
    const Entry *e = Find(func);
    if (!e)
    {
        out.Set("ok", json::Value::Bool(false));
        out.Set("error", json::Value::String("unknown AutoItX function: " + func));
        return out;
    }
    if ((int)args.size() < e->n_input)
    {
        out.Set("ok", json::Value::Bool(false));
        out.Set("error", json::Value::String("expected " + std::to_string(e->n_input) +
                                             " args for " + e->name));
        return out;
    }

    std::string export_name = std::string("AU3_") + e->name;
    FARPROC fp = GetProcAddress(g_mod, export_name.c_str());
    if (!fp)
    {
        out.Set("ok", json::Value::Bool(false));
        out.Set("error", json::Value::String("export not found: " + export_name));
        return out;
    }

    std::wstring w0 = ArgW(args, 0), w1 = ArgW(args, 1), w2 = ArgW(args, 2);
    int i0 = ArgI(args, 0), i1 = ArgI(args, 1), i2 = ArgI(args, 2);
    wchar_t obuf[kOutCap] = {};
    RECT rect{};
    POINT pt{};
    int rc = 0;
    bool has_rc = false;

    switch (e->shape)
    {
    case S_V_I:
        ((FnVoidI)fp)(i0);
        break;
    case S_I_V:
        rc = ((FnIV)fp)();
        has_rc = true;
        break;
    case S_I_W:
        rc = ((FnIW)fp)(w0.c_str());
        has_rc = true;
        break;
    case S_I_WI:
        rc = ((FnIWI)fp)(w0.c_str(), i1);
        has_rc = true;
        break;
    case S_I_WW:
        rc = ((FnIWW)fp)(w0.c_str(), w1.c_str());
        has_rc = true;
        break;
    case S_I_WWI:
        rc = ((FnIWWI)fp)(w0.c_str(), w1.c_str(), i2);
        has_rc = true;
        break;
    case S_H_WW:
        rc = (int)(uintptr_t)((FnHWW)fp)(w0.c_str(), w1.c_str());
        has_rc = true;
        break;
    case S_V_WWOI:
        ((FnVWWOI)fp)(w0.c_str(), w1.c_str(), obuf, kOutCap);
        break;
    case S_I_WWOR:
        rc = ((FnIWWOR)fp)(w0.c_str(), w1.c_str(), &rect);
        has_rc = true;
        break;
    case S_V_OI:
        ((FnVOI)fp)(obuf, kOutCap);
        break;
    case S_V_W:
        ((FnVW)fp)(w0.c_str());
        break;
    case S_V_OP:
        ((FnVOP)fp)(&pt);
        break;
    case S_I_II:
        rc = ((FnIII)fp)(i0, i1);
        has_rc = true;
        break;
    case S_V_WI:
        ((FnVWI)fp)(w0.c_str(), i1);
        break;
    }

    out.Set("ok", json::Value::Bool(true));
    out.Set("function", json::Value::String(e->name));
    switch (e->shape)
    {
    case S_V_WWOI:
    case S_V_OI:
        out.Set("result", json::Value::String(enc::WideToUtf8(obuf)));
        break;
    case S_I_WWOR: {
        json::Value r = json::Value::Object();
        r.Set("return", json::Value::Int(rc));
        r.Set("x", json::Value::Int(rect.left));
        r.Set("y", json::Value::Int(rect.top));
        r.Set("width", json::Value::Int(rect.right - rect.left));
        r.Set("height", json::Value::Int(rect.bottom - rect.top));
        out.Set("result", std::move(r));
        break;
    }
    case S_V_OP: {
        json::Value r = json::Value::Object();
        r.Set("x", json::Value::Int(pt.x));
        r.Set("y", json::Value::Int(pt.y));
        out.Set("result", std::move(r));
        break;
    }
    case S_V_I:
    case S_V_W:
    case S_V_WI:
        out.Set("result", json::Value::Bool(true));
        break;
    default:
        if (has_rc)
            out.Set("result", json::Value::Int(rc));
        else
            out.Set("result", json::Value::Bool(true));
        break;
    }
    return out;
}

} // namespace autoitx
