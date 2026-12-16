// Safe in-process expression evaluator and COM/IDispatch function caller.

#include "eval_bridge.h"
#include "inspector.h"
#include "tracer.h"
#include "../common/encoding.h"

#include <oaidl.h>
#include <oleauto.h>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <unordered_map>

namespace eval_bridge {

namespace {

// POD-only SEH wrappers around raw COM IDispatch calls so a bad vtable cannot crash the target.
HRESULT SafeDispatchGetId(IDispatch *disp, LPOLESTR name, DISPID *out_id)
{
    __try
    {
        return disp->GetIDsOfNames(IID_NULL, &name, 1, LOCALE_USER_DEFAULT, out_id);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return E_FAIL;
    }
}

HRESULT SafeDispatchInvokeEx(IDispatch *disp, DISPID dispid, WORD flags,
                             DISPPARAMS *dp, VARIANT *res, EXCEPINFO *ex, UINT *arg_err)
{
    __try
    {
        return disp->Invoke(dispid, IID_NULL, LOCALE_USER_DEFAULT,
                            flags, dp, res, ex, arg_err);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return E_FAIL;
    }
}

void SafeDispatchRelease(IDispatch *disp)
{
    if (!disp)
        return;
    __try
    {
        disp->Release();
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }
}

HRESULT SafeDispatchInvoke(IDispatch *disp, DISPPARAMS *dp, VARIANT *res, EXCEPINFO *ex, UINT *arg_err)
{
    return SafeDispatchInvokeEx(disp, DISPID_VALUE, DISPATCH_METHOD, dp, res, ex, arg_err);
}

json::Value VariantToJson(const VARIANT &v, std::string &out_type)
{
    switch (v.vt)
    {
    case VT_EMPTY:
    case VT_NULL:
        out_type = "Unset";
        return json::Value::Null();
    case VT_BOOL:
        out_type = "Integer";
        return json::Value::Int(v.boolVal == VARIANT_FALSE ? 0 : 1);
    case VT_I1:
        out_type = "Integer";
        return json::Value::Int((int64_t)v.cVal);
    case VT_UI1:
        out_type = "Integer";
        return json::Value::Int((int64_t)v.bVal);
    case VT_I2:
        out_type = "Integer";
        return json::Value::Int((int64_t)v.iVal);
    case VT_UI2:
        out_type = "Integer";
        return json::Value::Int((int64_t)v.uiVal);
    case VT_I4:
    case VT_INT:
        out_type = "Integer";
        return json::Value::Int((int64_t)v.lVal);
    case VT_UI4:
    case VT_UINT:
        out_type = "Integer";
        return json::Value::Int((int64_t)v.ulVal);
    case VT_I8:
        out_type = "Integer";
        return json::Value::Int((int64_t)v.llVal);
    case VT_UI8:
        out_type = "Integer";
        return json::Value::Int((int64_t)v.ullVal);
    case VT_R4:
        out_type = "Float";
        return json::Value::Double((double)v.fltVal);
    case VT_R8:
        out_type = "Float";
        return json::Value::Double(v.dblVal);
    case VT_BSTR:
        out_type = "String";
        return json::Value::String(v.bstrVal ? enc::WideToUtf8(v.bstrVal) : std::string());
    case VT_DISPATCH:
    case VT_UNKNOWN:
    {
        out_type = "Object";
        char buf[32];
        snprintf(buf, sizeof(buf), "<Object@0x%llX>", (unsigned long long)(uintptr_t)v.punkVal);
        return json::Value::String(buf);
    }
    default:
        out_type = "Unknown";
        return json::Value::String("<variant>");
    }
}

void JsonToVariant(const json::Value &jv, VARIANTARG &out)
{
    VariantInit(&out);
    if (jv.IsNull())
        return;
    if (jv.IsBool())
    {
        out.vt = VT_I8;
        out.llVal = jv.AsBool(false) ? 1 : 0;
        return;
    }
    if (jv.IsNumber())
    {
        if (jv.is_int)
        {
            out.vt = VT_I8;
            out.llVal = jv.int_val;
        }
        else
        {
            out.vt = VT_R8;
            out.dblVal = jv.number;
        }
        return;
    }
    if (jv.IsString())
    {
        std::wstring w = enc::Utf8ToWide(jv.AsString());
        out.vt = VT_BSTR;
        out.bstrVal = SysAllocStringLen(w.data(), (UINT)w.size());
        return;
    }
    std::wstring w = enc::Utf8ToWide(json::Dump(jv));
    out.vt = VT_BSTR;
    out.bstrVal = SysAllocStringLen(w.data(), (UINT)w.size());
}

json::Value InvokeCallableDirect(const discovery::TargetLayout &layout,
                                 const std::string &func_name,
                                 const std::vector<json::Value> &args)
{
    json::Value out = json::Value::Object();
    IDispatch *disp = inspector::FindCallableByName(layout, func_name);
    if (!disp)
    {
        out.Set("ok", json::Value::Bool(false));
        out.Set("error", json::Value::String("function not found in script: " + func_name));
        return out;
    }

    size_t n = args.size();
    std::vector<VARIANTARG> vargs(n);
    // IDispatch expects arguments in reverse order
    for (size_t i = 0; i < n; ++i)
        JsonToVariant(args[n - 1 - i], vargs[i]);

    DISPPARAMS dp{};
    dp.cArgs = (UINT)n;
    dp.rgvarg = n ? vargs.data() : nullptr;

    VARIANT res{};
    VariantInit(&res);
    EXCEPINFO ex{};
    UINT arg_err = 0;

    // Save Line::mCurrLine and shield PreExecLine from tripping debugger stops during inspected call
    void *saved_line = nullptr;
    if (layout.addr_m_curr_line && !layout.is_tls_debugger)
        tracer::SafeReadBytes(layout.addr_m_curr_line, &saved_line, sizeof(saved_line));

    tracer::SetSafepointBypass(true);
    HRESULT hr = SafeDispatchInvoke(disp, &dp, &res, &ex, &arg_err);
    tracer::SetSafepointBypass(false);

    if (layout.addr_m_curr_line && saved_line && !layout.is_tls_debugger)
        tracer::SafeWriteBytes(layout.addr_m_curr_line, &saved_line, sizeof(saved_line));

    for (auto &va : vargs)
        VariantClear(&va);

    if (FAILED(hr))
    {
        std::string msg = "Invoke failed";
        if (hr == DISP_E_EXCEPTION && ex.bstrDescription)
            msg = enc::WideToUtf8(ex.bstrDescription);
        else
        {
            char hex[32];
            snprintf(hex, sizeof(hex), "Invoke failed (0x%08lX)", (unsigned long)hr);
            msg = hex;
        }
        if (ex.bstrSource) SysFreeString(ex.bstrSource);
        if (ex.bstrDescription) SysFreeString(ex.bstrDescription);
        if (ex.bstrHelpFile) SysFreeString(ex.bstrHelpFile);
        VariantClear(&res);
        out.Set("ok", json::Value::Bool(false));
        out.Set("error", json::Value::String(msg));
        return out;
    }

    std::string rtype;
    json::Value jval = VariantToJson(res, rtype);
    VariantClear(&res);

    out.Set("ok", json::Value::Bool(true));
    out.Set("function", json::Value::String(func_name));
    out.Set("type", json::Value::String(rtype));
    out.Set("value", std::move(jval));
    return out;
}

// Evaluates a COM IDispatch member access (.prop / .Method(...)) or indexed access ([idx, ...]).
bool InvokeMemberRaw(const discovery::TargetLayout &layout, IDispatch *disp,
                     DISPID dispid, WORD flags,
                     const std::vector<json::Value> &args,
                     json::Value &out_val, IDispatch *&out_disp, bool &out_owned,
                     std::string &out_err, HRESULT *out_hr = nullptr)
{
    out_disp = nullptr;
    out_owned = false;
    if (!disp)
    {
        out_err = "null object reference";
        if (out_hr) *out_hr = E_POINTER;
        return false;
    }

    size_t n = args.size();
    std::vector<VARIANTARG> vargs(n);
    for (size_t i = 0; i < n; ++i)
        JsonToVariant(args[n - 1 - i], vargs[i]);

    DISPPARAMS dp{};
    dp.cArgs = (UINT)n;
    dp.rgvarg = n ? vargs.data() : nullptr;

    VARIANT res{};
    VariantInit(&res);
    EXCEPINFO ex{};
    UINT arg_err = 0;

    void *saved_line = nullptr;
    if (layout.addr_m_curr_line && !layout.is_tls_debugger)
        tracer::SafeReadBytes(layout.addr_m_curr_line, &saved_line, sizeof(saved_line));

    tracer::SetSafepointBypass(true);
    HRESULT hr = SafeDispatchInvokeEx(disp, dispid, flags, &dp, &res, &ex, &arg_err);
    tracer::SetSafepointBypass(false);

    if (layout.addr_m_curr_line && saved_line && !layout.is_tls_debugger)
        tracer::SafeWriteBytes(layout.addr_m_curr_line, &saved_line, sizeof(saved_line));

    for (auto &va : vargs)
        VariantClear(&va);

    if (out_hr)
        *out_hr = hr;

    if (FAILED(hr))
    {
        if (hr == DISP_E_EXCEPTION && ex.bstrDescription)
            out_err = enc::WideToUtf8(ex.bstrDescription);
        else
        {
            char hex[32];
            snprintf(hex, sizeof(hex), "member Invoke failed (0x%08lX)", (unsigned long)hr);
            out_err = hex;
        }
        if (ex.bstrSource) SysFreeString(ex.bstrSource);
        if (ex.bstrDescription) SysFreeString(ex.bstrDescription);
        if (ex.bstrHelpFile) SysFreeString(ex.bstrHelpFile);
        VariantClear(&res);
        return false;
    }

    if (res.vt == VT_DISPATCH && res.pdispVal)
    {
        IDispatch *ret_disp = res.pdispVal;
        res.pdispVal = nullptr;
        res.vt = VT_EMPTY;
        char buf[32];
        snprintf(buf, sizeof(buf), "<Object@0x%llX>", (unsigned long long)(uintptr_t)ret_disp);
        out_val = json::Value::String(buf);
        out_disp = ret_disp;
        out_owned = true;
        return true;
    }

    std::string dummy_type;
    out_val = VariantToJson(res, dummy_type);
    VariantClear(&res);
    return true;
}

struct EvalValue {
    json::Value val;
    IDispatch *disp = nullptr;
    bool owned = false;

    EvalValue() = default;
    ~EvalValue() { reset_disp(); }
    EvalValue(const EvalValue &) = delete;
    EvalValue &operator=(const EvalValue &) = delete;
    EvalValue(EvalValue &&o) noexcept : val(std::move(o.val)), disp(o.disp), owned(o.owned) {
        o.disp = nullptr;
        o.owned = false;
    }
    EvalValue &operator=(EvalValue &&o) noexcept {
        if (this != &o)
        {
            reset_disp();
            val = std::move(o.val);
            disp = o.disp;
            owned = o.owned;
            o.disp = nullptr;
            o.owned = false;
        }
        return *this;
    }
    void reset_disp() {
        if (disp && owned)
            SafeDispatchRelease(disp);
        disp = nullptr;
        owned = false;
    }
    void set_scalar(json::Value v) {
        reset_disp();
        val = std::move(v);
    }
    void set_object(json::Value preview, IDispatch *d, bool own) {
        reset_disp();
        val = std::move(preview);
        disp = d;
        owned = own;
    }
};

// Lightweight recursive-descent expression parser backed by live variables, object paths & callable functions
class ExprParser {
public:
    ExprParser(const discovery::TargetLayout &layout, const std::string &src, bool allow_invoke)
        : layout_(layout), s_(src), pos_(0), allow_invoke_(allow_invoke) {}

    bool Parse(json::Value &out_val, std::string &out_err)
    {
        SkipWs();
        EvalValue ev;
        if (!ParseOr(ev, out_err))
            return false;
        SkipWs();
        if (pos_ != s_.size())
        {
            out_err = "unexpected token near: " + s_.substr(pos_);
            return false;
        }
        out_val = std::move(ev.val);
        return true;
    }

private:
    const discovery::TargetLayout &layout_;
    const std::string &s_;
    size_t pos_;
    bool allow_invoke_;

    void SkipWs()
    {
        while (pos_ < s_.size() && (s_[pos_] == ' ' || s_[pos_] == '\t' || s_[pos_] == '\r' || s_[pos_] == '\n'))
            ++pos_;
    }

    bool Match(const char *tok)
    {
        SkipWs();
        size_t len = strlen(tok);
        if (s_.compare(pos_, len, tok) == 0)
        {
            pos_ += len;
            return true;
        }
        return false;
    }

    static bool ToDouble(const json::Value &v, double &d)
    {
        if (v.IsNumber()) { d = v.is_int ? (double)v.int_val : v.number; return true; }
        if (v.IsBool()) { d = v.boolean ? 1.0 : 0.0; return true; }
        if (v.IsString() && !v.text.empty())
        {
            char *endp = nullptr;
            double parsed = strtod(v.text.c_str(), &endp);
            if (endp != v.text.c_str() && *endp == '\0')
            {
                d = parsed;
                return true;
            }
        }
        return false;
    }

    static bool ToInt64(const json::Value &v, int64_t &iv)
    {
        if (v.IsNumber() && v.is_int) { iv = v.int_val; return true; }
        if (v.IsBool()) { iv = v.boolean ? 1 : 0; return true; }
        if (v.IsString() && !v.text.empty())
        {
            char *endp = nullptr;
            long long p = strtoll(v.text.c_str(), &endp, 0);
            if (endp != v.text.c_str() && *endp == '\0')
            {
                iv = (int64_t)p;
                return true;
            }
        }
        return false;
    }

    static bool ToBool(const json::Value &v)
    {
        if (v.IsNull()) return false;
        if (v.IsBool()) return v.boolean;
        if (v.IsNumber()) return v.is_int ? (v.int_val != 0) : (v.number != 0.0);
        if (v.IsString()) return !v.text.empty() && v.text != "0";
        return true;
    }

    static std::string ToStr(const json::Value &v)
    {
        if (v.IsString()) return v.text;
        if (v.IsNumber())
        {
            if (v.is_int) return std::to_string(v.int_val);
            char b[64];
            snprintf(b, sizeof(b), "%.15g", v.number);
            return b;
        }
        if (v.IsBool()) return v.boolean ? "1" : "0";
        return std::string();
    }

    bool ParseOr(EvalValue &ev, std::string &err)
    {
        if (!ParseAnd(ev, err)) return false;
        while (Match("||"))
        {
            EvalValue rhs;
            if (!ParseAnd(rhs, err)) return false;
            ev.set_scalar(json::Value::Int((ToBool(ev.val) || ToBool(rhs.val)) ? 1 : 0));
        }
        return true;
    }

    bool ParseAnd(EvalValue &ev, std::string &err)
    {
        if (!ParseEq(ev, err)) return false;
        while (Match("&&"))
        {
            EvalValue rhs;
            if (!ParseEq(rhs, err)) return false;
            ev.set_scalar(json::Value::Int((ToBool(ev.val) && ToBool(rhs.val)) ? 1 : 0));
        }
        return true;
    }

    bool ParseEq(EvalValue &ev, std::string &err)
    {
        if (!ParseRel(ev, err)) return false;
        for (;;)
        {
            if (Match("=="))
            {
                EvalValue r;
                if (!ParseRel(r, err)) return false;
                double a = 0, b = 0;
                if (ToDouble(ev.val, a) && ToDouble(r.val, b))
                    ev.set_scalar(json::Value::Int(a == b ? 1 : 0));
                else
                    ev.set_scalar(json::Value::Int(ToStr(ev.val) == ToStr(r.val) ? 1 : 0));
            }
            else if (Match("!="))
            {
                EvalValue r;
                if (!ParseRel(r, err)) return false;
                double a = 0, b = 0;
                if (ToDouble(ev.val, a) && ToDouble(r.val, b))
                    ev.set_scalar(json::Value::Int(a != b ? 1 : 0));
                else
                    ev.set_scalar(json::Value::Int(ToStr(ev.val) != ToStr(r.val) ? 1 : 0));
            }
            else
                break;
        }
        return true;
    }

    bool ParseRel(EvalValue &ev, std::string &err)
    {
        if (!ParseConcat(ev, err)) return false;
        for (;;)
        {
            int op = 0;
            if (Match("<=")) op = 1;
            else if (Match(">=")) op = 2;
            else if (Match("<")) op = 3;
            else if (Match(">")) op = 4;
            else break;

            EvalValue r;
            if (!ParseConcat(r, err)) return false;
            double a = 0, b = 0;
            if (!ToDouble(ev.val, a) || !ToDouble(r.val, b))
            {
                err = "non-numeric comparison";
                return false;
            }
            bool res = false;
            if (op == 1) res = (a <= b);
            else if (op == 2) res = (a >= b);
            else if (op == 3) res = (a < b);
            else res = (a > b);
            ev.set_scalar(json::Value::Int(res ? 1 : 0));
        }
        return true;
    }

    bool ParseConcat(EvalValue &ev, std::string &err)
    {
        if (!ParseAdd(ev, err)) return false;
        for (;;)
        {
            size_t before = pos_;
            SkipWs();
            bool had_ws = (pos_ > before);
            // AHK string concatenation operator requires whitespace before '.' so obj.prop is never misparsed
            if (had_ws && pos_ + 2 <= s_.size() && s_[pos_] == '.' &&
                (s_[pos_ + 1] == ' ' || s_[pos_ + 1] == '\t' || s_[pos_ + 1] == '"' ||
                 s_[pos_ + 1] == '\'' || s_[pos_ + 1] == '('))
            {
                ++pos_;
                EvalValue r;
                if (!ParseAdd(r, err)) return false;
                ev.set_scalar(json::Value::String(ToStr(ev.val) + ToStr(r.val)));
            }
            else
            {
                pos_ = before;
                break;
            }
        }
        return true;
    }

    bool ParseAdd(EvalValue &ev, std::string &err)
    {
        if (!ParseMul(ev, err)) return false;
        for (;;)
        {
            bool is_add = Match("+");
            bool is_sub = !is_add && Match("-");
            if (!is_add && !is_sub) break;
            EvalValue r;
            if (!ParseMul(r, err)) return false;
            int64_t ia = 0, ib = 0;
            if (!(ev.val.IsNumber() && !ev.val.is_int) && !(r.val.IsNumber() && !r.val.is_int) &&
                ToInt64(ev.val, ia) && ToInt64(r.val, ib))
            {
                ev.set_scalar(json::Value::Int(is_add ? (ia + ib) : (ia - ib)));
                continue;
            }
            double da = 0, db = 0;
            if (!ToDouble(ev.val, da) || !ToDouble(r.val, db))
            {
                err = "non-numeric arithmetic operand";
                return false;
            }
            ev.set_scalar(json::Value::Double(is_add ? (da + db) : (da - db)));
        }
        return true;
    }

    bool ParseMul(EvalValue &ev, std::string &err)
    {
        if (!ParseUnary(ev, err)) return false;
        for (;;)
        {
            char op = 0;
            if (Match("*")) op = '*';
            else if (Match("//")) op = '\\';
            else if (Match("/")) op = '/';
            else if (Match("%")) op = '%';
            else break;

            EvalValue r;
            if (!ParseUnary(r, err)) return false;
            int64_t ia = 0, ib = 0;
            if (op == '\\' || op == '%')
            {
                if (!ToInt64(ev.val, ia) || !ToInt64(r.val, ib) || ib == 0)
                {
                    err = "invalid integer division";
                    return false;
                }
                ev.set_scalar(json::Value::Int(op == '\\' ? (ia / ib) : (ia % ib)));
                continue;
            }
            if (op == '*' && !(ev.val.IsNumber() && !ev.val.is_int) && !(r.val.IsNumber() && !r.val.is_int) &&
                ToInt64(ev.val, ia) && ToInt64(r.val, ib))
            {
                ev.set_scalar(json::Value::Int(ia * ib));
                continue;
            }
            double da = 0, db = 0;
            if (!ToDouble(ev.val, da) || !ToDouble(r.val, db))
            {
                err = "non-numeric multiplicative operand";
                return false;
            }
            if (op == '/')
            {
                if (db == 0.0) { err = "division by zero"; return false; }
                ev.set_scalar(json::Value::Double(da / db));
            }
            else
                ev.set_scalar(json::Value::Double(da * db));
        }
        return true;
    }

    bool ParseUnary(EvalValue &ev, std::string &err)
    {
        if (Match("!"))
        {
            if (!ParseUnary(ev, err)) return false;
            ev.set_scalar(json::Value::Int(ToBool(ev.val) ? 0 : 1));
            return true;
        }
        if (Match("-"))
        {
            if (!ParseUnary(ev, err)) return false;
            if (ev.val.IsNumber() && ev.val.is_int)
                ev.set_scalar(json::Value::Int(-ev.val.int_val));
            else if (ev.val.IsNumber())
                ev.set_scalar(json::Value::Double(-ev.val.number));
            else
            {
                err = "unary minus on non-number";
                return false;
            }
            return true;
        }
        return ParsePostfix(ev, err);
    }

    bool ParseArgList(std::vector<json::Value> &args, char close_ch, const char *ctx_name, std::string &err)
    {
        std::string close_s(1, close_ch);
        if (Match(close_s.c_str()))
            return true;
        for (;;)
        {
            EvalValue av;
            if (!ParseOr(av, err)) return false;
            args.push_back(std::move(av.val));
            if (Match(close_s.c_str())) break;
            if (!Match(","))
            {
                err = std::string("expected ',' or '") + close_ch + "' in " + ctx_name;
                return false;
            }
        }
        return true;
    }

    bool ParsePostfix(EvalValue &ev, std::string &err)
    {
        if (!ParsePrimary(ev, err))
            return false;
        for (;;)
        {
            if (pos_ + 1 < s_.size() && s_[pos_] == '.' &&
                (isalpha((unsigned char)s_[pos_ + 1]) || s_[pos_ + 1] == '_'))
            {
                if (!allow_invoke_)
                {
                    err = "member evaluation requires main-thread safepoint";
                    return false;
                }
                ++pos_;
                size_t start = pos_;
                while (pos_ < s_.size() && (isalnum((unsigned char)s_[pos_]) || s_[pos_] == '_'))
                    ++pos_;
                std::string member = s_.substr(start, pos_ - start);

                std::vector<json::Value> args;
                bool is_method = false;
                if (pos_ < s_.size() && s_[pos_] == '(')
                {
                    ++pos_;
                    is_method = true;
                    if (!ParseArgList(args, ')', member.c_str(), err))
                        return false;
                }

                if (!ev.disp)
                {
                    err = "cannot access member '" + member + "' on non-object";
                    return false;
                }
                std::wstring wmem = enc::Utf8ToWide(member);
                DISPID did = DISPID_UNKNOWN;
                HRESULT ghr = SafeDispatchGetId(ev.disp, const_cast<LPOLESTR>(wmem.c_str()), &did);
                if (FAILED(ghr))
                {
                    err = "unknown object member: " + member;
                    return false;
                }

                json::Value next_val;
                IDispatch *next_disp = nullptr;
                bool next_owned = false;
                WORD flags = is_method ? (WORD)(DISPATCH_METHOD | DISPATCH_PROPERTYGET) : (WORD)DISPATCH_PROPERTYGET;
                if (!InvokeMemberRaw(layout_, ev.disp, did, flags, args, next_val, next_disp, next_owned, err))
                    return false;
                if (next_disp)
                    ev.set_object(std::move(next_val), next_disp, next_owned);
                else
                    ev.set_scalar(std::move(next_val));
                continue;
            }
            if (pos_ < s_.size() && s_[pos_] == '[')
            {
                if (!allow_invoke_)
                {
                    err = "index evaluation requires main-thread safepoint";
                    return false;
                }
                ++pos_;
                std::vector<json::Value> args;
                if (!ParseArgList(args, ']', "indexer", err))
                    return false;
                if (args.empty())
                {
                    err = "empty index expression '[]'";
                    return false;
                }
                if (!ev.disp)
                {
                    err = "cannot index non-object";
                    return false;
                }
                json::Value next_val;
                IDispatch *next_disp = nullptr;
                bool next_owned = false;
                HRESULT ihr = S_OK;
                if (!InvokeMemberRaw(layout_, ev.disp, DISPID_VALUE, DISPATCH_PROPERTYGET, args,
                                     next_val, next_disp, next_owned, err, &ihr))
                {
                    if (ihr == DISP_E_MEMBERNOTFOUND || ihr == DISP_E_UNKNOWNNAME)
                    {
                        DISPID item_id = DISPID_UNKNOWN;
                        wchar_t witem[] = L"__Item";
                        if (SUCCEEDED(SafeDispatchGetId(ev.disp, witem, &item_id)))
                        {
                            err.clear();
                            if (!InvokeMemberRaw(layout_, ev.disp, item_id, DISPATCH_PROPERTYGET, args,
                                                 next_val, next_disp, next_owned, err))
                                return false;
                        }
                        else
                        {
                            return false;
                        }
                    }
                    else
                    {
                        return false;
                    }
                }
                if (next_disp)
                    ev.set_object(std::move(next_val), next_disp, next_owned);
                else
                    ev.set_scalar(std::move(next_val));
                continue;
            }
            break;
        }
        return true;
    }

    bool ParsePrimary(EvalValue &ev, std::string &err)
    {
        SkipWs();
        if (pos_ >= s_.size())
        {
            err = "unexpected end of expression";
            return false;
        }
        char c = s_[pos_];
        if (c == '(')
        {
            ++pos_;
            if (!ParseOr(ev, err)) return false;
            if (!Match(")"))
            {
                err = "missing ')'";
                return false;
            }
            return true;
        }
        if (c == '"' || c == '\'')
        {
            char quote = c;
            ++pos_;
            std::string str;
            while (pos_ < s_.size() && s_[pos_] != quote)
            {
                if (s_[pos_] == '`' && pos_ + 1 < s_.size())
                {
                    ++pos_;
                    if (s_[pos_] == 'n') str.push_back('\n');
                    else if (s_[pos_] == 'r') str.push_back('\r');
                    else if (s_[pos_] == 't') str.push_back('\t');
                    else str.push_back(s_[pos_]);
                }
                else
                    str.push_back(s_[pos_]);
                ++pos_;
            }
            if (pos_ >= s_.size() || s_[pos_] != quote)
            {
                err = "unterminated string literal";
                return false;
            }
            ++pos_;
            ev.set_scalar(json::Value::String(str));
            return true;
        }
        if (isdigit((unsigned char)c))
        {
            const char *start = s_.c_str() + pos_;
            bool is_hex = (pos_ + 2 < s_.size() && s_[pos_] == '0' && (s_[pos_ + 1] == 'x' || s_[pos_ + 1] == 'X'));
            char *endp = nullptr;
            if (is_hex)
            {
                long long iv = strtoll(start, &endp, 16);
                pos_ = (size_t)(endp - s_.c_str());
                ev.set_scalar(json::Value::Int((int64_t)iv));
                return true;
            }
            bool has_dot = false;
            size_t scan = pos_;
            while (scan < s_.size() && (isdigit((unsigned char)s_[scan]) || s_[scan] == '.'))
            {
                if (s_[scan] == '.') has_dot = true;
                ++scan;
            }
            if (has_dot)
            {
                double dv = strtod(start, &endp);
                pos_ = (size_t)(endp - s_.c_str());
                ev.set_scalar(json::Value::Double(dv));
            }
            else
            {
                long long iv = strtoll(start, &endp, 10);
                pos_ = (size_t)(endp - s_.c_str());
                ev.set_scalar(json::Value::Int((int64_t)iv));
            }
            return true;
        }
        if (isalpha((unsigned char)c) || c == '_')
        {
            size_t start = pos_;
            while (pos_ < s_.size() && (isalnum((unsigned char)s_[pos_]) || s_[pos_] == '_'))
                ++pos_;
            std::string ident = s_.substr(start, pos_ - start);

            if (Match("("))
            {
                if (!allow_invoke_)
                {
                    err = "function call requires main-thread safepoint";
                    return false;
                }
                std::vector<json::Value> args;
                if (!ParseArgList(args, ')', ident.c_str(), err))
                    return false;
                json::Value cres = InvokeCallableDirect(layout_, ident, args);
                if (!cres.find("ok") || !cres.find("ok")->AsBool(false))
                {
                    err = cres.find("error") ? cres.find("error")->AsString() : "call failed";
                    return false;
                }
                ev.set_scalar(cres.find("value") ? *cres.find("value") : json::Value::Null());
                return true;
            }

            std::string low = enc::ToLowerAscii(ident);
            if (low == "true") { ev.set_scalar(json::Value::Int(1)); return true; }
            if (low == "false") { ev.set_scalar(json::Value::Int(0)); return true; }
            if (low == "a_tickcount") { ev.set_scalar(json::Value::Int((int64_t)GetTickCount64())); return true; }
            if (low == "a_linenumber")
            {
                uint32_t fi = 0, ln = 0; uint16_t dp = 0;
                tracer::GetCurrentLocation(fi, ln, dp);
                ev.set_scalar(json::Value::Int((int64_t)ln));
                return true;
            }
            if (low == "a_scriptfullpath" || low == "a_scriptname")
            {
                std::string fp = tracer::GetSourceFilePath(0);
                if (low == "a_scriptname")
                {
                    size_t sl = fp.find_last_of("\\/");
                    if (sl != std::string::npos) fp = fp.substr(sl + 1);
                }
                ev.set_scalar(json::Value::String(fp));
                return true;
            }
            json::Value val;
            IDispatch *obj = nullptr;
            if (inspector::ReadVariableOrObject(layout_, ident, val, obj))
            {
                if (obj)
                    ev.set_object(std::move(val), obj, false);
                else
                    ev.set_scalar(std::move(val));
                return true;
            }

            err = "undefined variable: " + ident;
            return false;
        }
        err = std::string("unexpected character: ") + c;
        return false;
    }
};

struct DeferredBox {
    discovery::TargetLayout layout;
    bool is_call = false;
    bool allow_invoke = true;
    std::string expr;
    std::string func_name;
    std::vector<json::Value> args;
    json::Value result;
};

std::mutex g_box_mu;
std::unordered_map<int64_t, std::shared_ptr<DeferredBox>> g_boxes;

void BoxRunner(void *ctx)
{
    auto *box = (DeferredBox *)ctx;
    if (!box)
        return;
    if (box->is_call)
    {
        box->result = InvokeCallableDirect(box->layout, box->func_name, box->args);
    }
    else
    {
        json::Value val;
        std::string err;
        ExprParser parser(box->layout, box->expr, box->allow_invoke);
        json::Value res = json::Value::Object();
        if (parser.Parse(val, err))
        {
            res.Set("ok", json::Value::Bool(true));
            res.Set("expr", json::Value::String(box->expr));
            const char *tname = "String";
            if (val.IsNull()) tname = "Unset";
            else if ((val.IsNumber() && val.is_int) || val.IsBool()) tname = "Integer";
            else if (val.IsNumber()) tname = "Float";
            res.Set("type", json::Value::String(tname));
            res.Set("value", std::move(val));
        }
        else
        {
            res.Set("ok", json::Value::Bool(false));
            res.Set("error", json::Value::String(err));
        }
        box->result = std::move(res);
    }
}

} // namespace

json::Value EvalOnMainThread(const discovery::TargetLayout &layout, const std::string &expr,
                             bool defer_if_paused, int64_t *out_ticket)
{
    auto box = std::make_shared<DeferredBox>();
    box->layout = layout;
    box->is_call = false;
    box->allow_invoke = true;
    box->expr = expr;

    if (defer_if_paused)
    {
        int64_t tid = inspector::AllocateSafepointTicket();
        {
            std::lock_guard<std::mutex> lock(g_box_mu);
            g_boxes[tid] = box;
        }
        inspector::EnqueueAllocatedSafepoint(tid, BoxRunner, box.get());
        if (out_ticket) *out_ticket = tid;
        json::Value pending = json::Value::Object();
        pending.Set("ok", json::Value::Bool(true));
        pending.Set("deferred", json::Value::Bool(true));
        pending.Set("ticket", json::Value::Int(tid));
        return pending;
    }

    if (!inspector::RunOnMainThread(BoxRunner, box.get(), 2000))
    {
        // Off-thread fallback permits pure variable/scalar inspection only, never IDispatch::Invoke.
        box->allow_invoke = false;
        BoxRunner(box.get());
    }
    return box->result;
}

json::Value CallOnMainThread(const discovery::TargetLayout &layout, const std::string &func_name,
                             const std::vector<json::Value> &args,
                             bool defer_if_paused, int64_t *out_ticket)
{
    auto box = std::make_shared<DeferredBox>();
    box->layout = layout;
    box->is_call = true;
    box->func_name = func_name;
    box->args = args;

    if (defer_if_paused)
    {
        int64_t tid = inspector::AllocateSafepointTicket();
        {
            std::lock_guard<std::mutex> lock(g_box_mu);
            g_boxes[tid] = box;
        }
        inspector::EnqueueAllocatedSafepoint(tid, BoxRunner, box.get());
        if (out_ticket) *out_ticket = tid;
        json::Value pending = json::Value::Object();
        pending.Set("ok", json::Value::Bool(true));
        pending.Set("deferred", json::Value::Bool(true));
        pending.Set("ticket", json::Value::Int(tid));
        return pending;
    }

    if (!inspector::RunOnMainThread(BoxRunner, box.get(), 2000))
    {
        json::Value out = json::Value::Object();
        out.Set("ok", json::Value::Bool(false));
        out.Set("error", json::Value::String("main thread safepoint timed out"));
        return out;
    }
    return box->result;
}

bool CollectDeferred(int64_t ticket, json::Value &out_result)
{
    json::Value unused;
    if (!inspector::TryCollectDeferredSafepoint(ticket, unused))
        return false;
    std::shared_ptr<DeferredBox> box;
    {
        std::lock_guard<std::mutex> lock(g_box_mu);
        auto it = g_boxes.find(ticket);
        if (it == g_boxes.end())
            return false;
        box = std::move(it->second);
        g_boxes.erase(it);
    }
    out_result = std::move(box->result);
    return true;
}

} // namespace eval_bridge
