// SPDX-License-Identifier: Apache-2.0
// Read-only UI Automation inspector (native COM client) for ahk-mcp.exe.
//
// Strictly read-only: reads element properties and pattern availability/live
// state; never invokes a control pattern, never sends input to a target app.
// The only window ever created is our own click-through highlight overlay.
//
// Path grammar (TrueCrime-compatible, durable across app restarts):
//   segments joined by '/', each: Type[#AutomationId|$ClassName|"Name"][:N]
//   ':' inside values is percent-encoded; N is a 1-based occurrence index.

#include "uia_inspector.h"
#include "../common/encoding.h"

#include <windows.h>
#include <objbase.h>
#include <UIAutomationClient.h>
#include <dwmapi.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace hub {
namespace {

json::Value Err(const std::string &msg)
{
    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(false));
    out.Set("error", json::Value::String(msg));
    return out;
}

std::string HrHex(HRESULT hr)
{
    char buf[16];
    snprintf(buf, sizeof(buf), "%08lx", (unsigned long)hr);
    return std::string(buf);
}

// ---- RAII helpers -----------------------------------------------------------

class ComInit {
public:
    ComInit() : hr_(CoInitializeEx(nullptr, COINIT_MULTITHREADED)) {}
    ~ComInit() { if (hr_ == S_OK) CoUninitialize(); }
    ComInit(const ComInit &) = delete;
    ComInit &operator=(const ComInit &) = delete;
    bool Ok() const { return SUCCEEDED(hr_) || hr_ == RPC_E_CHANGED_MODE; }
private:
    HRESULT hr_;
};

template <typename T> class ComPtr {
public:
    ComPtr() = default;
    ~ComPtr() { if (p_) p_->Release(); }
    ComPtr(const ComPtr &) = delete;
    ComPtr &operator=(const ComPtr &) = delete;
    ComPtr(ComPtr &&o) noexcept : p_(o.p_) { o.p_ = nullptr; }
    ComPtr &operator=(ComPtr &&o) noexcept
    {
        if (this != &o) { if (p_) p_->Release(); p_ = o.p_; o.p_ = nullptr; }
        return *this;
    }
    T **Out() { if (p_) { p_->Release(); p_ = nullptr; } return &p_; }
    T *Get() const { return p_; }
    T *operator->() const { return p_; }
    explicit operator bool() const { return p_ != nullptr; }
private:
    T *p_ = nullptr;
};

class Bstr {
public:
    Bstr() = default;
    ~Bstr() { if (s_) SysFreeString(s_); }
    Bstr(const Bstr &) = delete;
    Bstr &operator=(const Bstr &) = delete;
    BSTR *Out() { if (s_) { SysFreeString(s_); s_ = nullptr; } return &s_; }
    std::string Utf8() const
    {
        if (!s_) return std::string();
        return enc::WideToUtf8(std::wstring(s_, SysStringLen(s_)));
    }
private:
    BSTR s_ = nullptr;
};

// ---- control types ----------------------------------------------------------

struct TypeName { int id; const char *name; };
const TypeName kTypes[] = {
    {UIA_ButtonControlTypeId, "Button"},
    {UIA_CalendarControlTypeId, "Calendar"},
    {UIA_CheckBoxControlTypeId, "CheckBox"},
    {UIA_ComboBoxControlTypeId, "ComboBox"},
    {UIA_EditControlTypeId, "Edit"},
    {UIA_HyperlinkControlTypeId, "Hyperlink"},
    {UIA_ImageControlTypeId, "Image"},
    {UIA_ListItemControlTypeId, "ListItem"},
    {UIA_ListControlTypeId, "List"},
    {UIA_MenuControlTypeId, "Menu"},
    {UIA_MenuBarControlTypeId, "MenuBar"},
    {UIA_MenuItemControlTypeId, "MenuItem"},
    {UIA_ProgressBarControlTypeId, "ProgressBar"},
    {UIA_RadioButtonControlTypeId, "RadioButton"},
    {UIA_ScrollBarControlTypeId, "ScrollBar"},
    {UIA_SliderControlTypeId, "Slider"},
    {UIA_SpinnerControlTypeId, "Spinner"},
    {UIA_StatusBarControlTypeId, "StatusBar"},
    {UIA_TabControlTypeId, "Tab"},
    {UIA_TabItemControlTypeId, "TabItem"},
    {UIA_TextControlTypeId, "Text"},
    {UIA_ToolBarControlTypeId, "ToolBar"},
    {UIA_ToolTipControlTypeId, "ToolTip"},
    {UIA_TreeControlTypeId, "Tree"},
    {UIA_TreeItemControlTypeId, "TreeItem"},
    {UIA_CustomControlTypeId, "Custom"},
    {UIA_GroupControlTypeId, "Group"},
    {UIA_ThumbControlTypeId, "Thumb"},
    {UIA_DataGridControlTypeId, "DataGrid"},
    {UIA_DataItemControlTypeId, "DataItem"},
    {UIA_DocumentControlTypeId, "Document"},
    {UIA_SplitButtonControlTypeId, "SplitButton"},
    {UIA_WindowControlTypeId, "Window"},
    {UIA_PaneControlTypeId, "Pane"},
    {UIA_HeaderControlTypeId, "Header"},
    {UIA_HeaderItemControlTypeId, "HeaderItem"},
    {UIA_TableControlTypeId, "Table"},
    {UIA_TitleBarControlTypeId, "TitleBar"},
    {UIA_SeparatorControlTypeId, "Separator"},
    {UIA_SemanticZoomControlTypeId, "SemanticZoom"},
    {UIA_AppBarControlTypeId, "AppBar"},
};

std::string TypeNameOf(int id)
{
    for (const auto &t : kTypes)
        if (t.id == id) return t.name;
    return "Custom";
}

int TypeIdOf(const std::string &name)
{
    std::string low = enc::ToLowerAscii(name);
    for (const auto &t : kTypes)
        if (low == enc::ToLowerAscii(std::string(t.name))) return t.id;
    return 0;
}

// ---- path encoding / parsing ------------------------------------------------

std::string EncodeVal(const std::string &v)
{
    std::string out;
    for (char c : v)
    {
        switch (c)
        {
        case '%': out += "%25"; break;
        case '/': out += "%2F"; break;
        case ':': out += "%3A"; break;
        case '"': out += "%22"; break;
        case '#': out += "%23"; break;
        case '$': out += "%24"; break;
        default: out += c;
        }
    }
    return out;
}

int HexDigit(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

std::string DecodeVal(const std::string &v)
{
    std::string out;
    for (size_t i = 0; i < v.size(); ++i)
    {
        if (v[i] == '%' && i + 2 < v.size())
        {
            int h1 = HexDigit(v[i + 1]), h2 = HexDigit(v[i + 2]);
            if (h1 >= 0 && h2 >= 0)
            {
                out += (char)(h1 * 16 + h2);
                i += 2;
                continue;
            }
        }
        out += v[i];
    }
    return out;
}

struct Segment {
    std::string type;
    char disc = 0;            // 0 | '#' (AutomationId) | '$' (ClassName) | '"' (Name)
    std::string value;        // decoded discriminator value
    int index = 1;            // 1-based occurrence
};

bool ParseSegment(const std::string &seg, Segment &out, std::string &err)
{
    size_t dpos = seg.find_first_of("\"#$");
    std::string head = (dpos == std::string::npos) ? seg : seg.substr(0, dpos);
    std::string rest = (dpos == std::string::npos) ? std::string() : seg.substr(dpos);
    // trailing :N index
    size_t cpos = rest.rfind(':');
    if (dpos == std::string::npos) cpos = head.rfind(':');
    std::string idx_part;
    if (cpos != std::string::npos)
    {
        if (dpos == std::string::npos)
        {
            idx_part = head.substr(cpos + 1);
            head = head.substr(0, cpos);
        }
        else
        {
            idx_part = rest.substr(cpos + 1);
            rest = rest.substr(0, cpos);
        }
        if (!idx_part.empty())
        {
            char *end = nullptr;
            long n = strtol(idx_part.c_str(), &end, 10);
            if (end == idx_part.c_str() || *end != '\0' || n < 1)
            {
                err = "bad occurrence index in segment: " + seg;
                return false;
            }
            out.index = (int)n;
        }
    }
    out.type = head;
    if (TypeIdOf(out.type) == 0)
    {
        err = "unknown control type in segment: " + seg;
        return false;
    }
    if (!rest.empty())
    {
        out.disc = rest[0];
        std::string val = rest.substr(1);
        if (out.disc == '"')
        {
            if (val.empty() || val.back() != '"')
            {
                err = "unterminated Name discriminator in segment: " + seg;
                return false;
            }
            val.pop_back();
        }
        out.value = DecodeVal(val);
    }
    return true;
}

bool UsableAutoId(const std::string &s)
{
    if (s.empty()) return false;
    bool all_digits = true;
    for (char c : s)
        if (c < '0' || c > '9') { all_digits = false; break; }
    if (all_digits) return false;
    if (s.rfind("view_", 0) == 0) return false;
    if (s.size() == 36 && s[8] == '-' && s[13] == '-' && s[18] == '-' && s[23] == '-')
        return false; // GUID
    return true;
}

// ---- element helpers --------------------------------------------------------

struct NodeInfo {
    int type = 0;
    std::string name, auto_id, class_name;
    bool enabled = true;
    bool offscreen = false;
};

NodeInfo ReadInfo(IUIAutomationElement *el)
{
    NodeInfo n;
    el->get_CurrentControlType(&n.type);
    Bstr b;
    if (SUCCEEDED(el->get_CurrentName(b.Out()))) n.name = b.Utf8();
    if (SUCCEEDED(el->get_CurrentAutomationId(b.Out()))) n.auto_id = b.Utf8();
    if (SUCCEEDED(el->get_CurrentClassName(b.Out()))) n.class_name = b.Utf8();
    BOOL v = TRUE;
    if (SUCCEEDED(el->get_CurrentIsEnabled(&v))) n.enabled = (v != FALSE);
    v = FALSE;
    if (SUCCEEDED(el->get_CurrentIsOffscreen(&v))) n.offscreen = (v != FALSE);
    return n;
}

HRESULT CollectChildren(IUIAutomationTreeWalker *walker, IUIAutomationElement *parent,
                        std::vector<ComPtr<IUIAutomationElement>> &out, size_t cap)
{
    ComPtr<IUIAutomationElement> cur;
    HRESULT hr = walker->GetFirstChildElement(parent, cur.Out());
    if (FAILED(hr)) return hr;
    while (cur && out.size() < cap)
    {
        ComPtr<IUIAutomationElement> next;
        walker->GetNextSiblingElement(cur.Get(), next.Out());
        out.push_back(std::move(cur));
        cur = std::move(next);
    }
    return S_OK;
}

std::string BuildSegment(const std::vector<NodeInfo> &siblings, size_t self_idx)
{
    const NodeInfo &self = siblings[self_idx];
    std::string type_name = TypeNameOf(self.type);
    size_t same_type = 0;
    for (const auto &s : siblings)
        if (s.type == self.type) ++same_type;
    if (same_type <= 1) return type_name;

    char disc = 0;
    std::string value;
    if (UsableAutoId(self.auto_id)) { disc = '#'; value = self.auto_id; }
    else if (!self.name.empty()) { disc = '"'; value = self.name; }
    else if (!self.class_name.empty()) { disc = '$'; value = self.class_name; }

    size_t matches = 0, occurrence = 0;
    for (size_t i = 0; i < siblings.size(); ++i)
    {
        const NodeInfo &s = siblings[i];
        if (s.type != self.type) continue;
        bool match = (disc == 0) ||
                     (disc == '#' && s.auto_id == value) ||
                     (disc == '"' && s.name == value) ||
                     (disc == '$' && s.class_name == value);
        if (match)
        {
            ++matches;
            if (i == self_idx) occurrence = matches;
        }
    }
    std::string seg = type_name;
    if (disc == '#') seg += "#" + EncodeVal(value);
    else if (disc == '$') seg += "$" + EncodeVal(value);
    else if (disc == '"') seg += "\"" + EncodeVal(value) + "\"";
    if (matches > 1) seg += ":" + std::to_string(occurrence);
    return seg;
}

HRESULT ResolvePath(IUIAutomationTreeWalker *walker,
                    IUIAutomationElement *root, const std::string &path,
                    ComPtr<IUIAutomationElement> &out, std::string &err)
{
    if (path.empty()) { err = "empty path"; return E_INVALIDARG; }
    // The first segment describes the window root itself; remaining segments
    // descend from it (paths are printed as @Window/... by uia_tree/uia_find).
    size_t first_slash = path.find('/');
    std::string first_seg = path.substr(0, first_slash);
    Segment rs;
    if (!ParseSegment(first_seg, rs, err)) return E_INVALIDARG;
    NodeInfo rn = ReadInfo(root);
    bool root_match = (rn.type == TypeIdOf(rs.type)) &&
        (rs.disc == 0 ||
         (rs.disc == '#' && rn.auto_id == rs.value) ||
         (rs.disc == '$' && rn.class_name == rs.value) ||
         (rs.disc == '"' && rn.name == rs.value));
    if (!root_match)
    {
        err = "path root segment does not match window: " + first_seg;
        return E_FAIL;
    }
    root->AddRef();
    IUIAutomationElement *held = root;
    if (first_slash == std::string::npos) { *out.Out() = held; return S_OK; }
    size_t start = first_slash + 1;
    while (start <= path.size())
    {
        size_t slash = path.find('/', start);
        std::string seg_str = path.substr(start, (slash == std::string::npos) ? std::string::npos : slash - start);
        if (seg_str.empty())
        {
            err = "empty path segment";
            held->Release();
            return E_INVALIDARG;
        }
        Segment seg;
        if (!ParseSegment(seg_str, seg, err)) { held->Release(); return E_INVALIDARG; }
        int want_type = TypeIdOf(seg.type);
        std::vector<ComPtr<IUIAutomationElement>> kids;
        HRESULT hr = CollectChildren(walker, held, kids, 4096);
        if (FAILED(hr)) { held->Release(); err = "walk failed: " + HrHex(hr); return hr; }
        int seen = 0;
        IUIAutomationElement *picked = nullptr;
        for (auto &k : kids)
        {
            NodeInfo n = ReadInfo(k.Get());
            if (n.type != want_type) continue;
            if (seg.disc == '#' && n.auto_id != seg.value) continue;
            if (seg.disc == '$' && n.class_name != seg.value) continue;
            if (seg.disc == '"' && n.name != seg.value) continue;
            ++seen;
            if (seen == seg.index) { picked = k.Get(); break; }
        }
        if (!picked)
        {
            err = "path segment not found: " + seg_str + " (matched " + std::to_string(seen) + ")";
            held->Release();
            return E_FAIL;
        }
        picked->AddRef();
        held->Release();
        held = picked;
        if (slash == std::string::npos) break;
        start = slash + 1;
    }
    *out.Out() = held; // transfer ownership
    return S_OK;
}

HRESULT RootFromArgs(IUIAutomation *uia, IUIAutomationTreeWalker *walker,
                     const json::Value &args, ComPtr<IUIAutomationElement> &out,
                     std::string &err)
{
    const json::Value *hv = args.find("hwnd");
    if (hv && hv->IsNumber())
    {
        HWND hw = (HWND)(intptr_t)hv->AsInt64(0);
        if (!IsWindow(hw)) { err = "hwnd is not a live window"; return E_INVALIDARG; }
        HRESULT hr = uia->ElementFromHandle(hw, out.Out());
        if (FAILED(hr) || !out) err = "ElementFromHandle failed: " + HrHex(hr);
        return hr;
    }
    const json::Value *tv = args.find("title");
    std::string title = (tv && tv->IsString()) ? tv->AsString() : std::string();
    if (title.empty()) { err = "provide hwnd or title"; return E_INVALIDARG; }
    std::string want = enc::ToLowerAscii(title);
    ComPtr<IUIAutomationElement> desktop;
    HRESULT hr = uia->GetRootElement(desktop.Out());
    if (FAILED(hr) || !desktop) { err = "GetRootElement failed: " + HrHex(hr); return hr; }
    std::vector<ComPtr<IUIAutomationElement>> kids;
    CollectChildren(walker, desktop.Get(), kids, 512);
    for (auto &k : kids)
    {
        Bstr b;
        k->get_CurrentName(b.Out());
        std::string nm = enc::ToLowerAscii(b.Utf8());
        if (!nm.empty() && nm.find(want) != std::string::npos)
        {
            *out.Out() = k.Get();
            k.Get()->AddRef();
            return S_OK;
        }
    }
    err = "no top-level window title contains: " + title;
    return E_FAIL;
}

// ---- bounded worker (keeps the stdio loop responsive) -----------------------

json::Value RunBounded(const std::function<json::Value()> &op, int64_t timeout_ms)
{
    struct State {
        std::mutex mu;
        std::condition_variable cv;
        bool done = false;
        json::Value result;
    };
    auto st = std::make_shared<State>();
    std::thread worker([st, op]() {
        ComInit com;
        json::Value r = com.Ok() ? op() : Err("COM initialization failed");
        {
            std::lock_guard<std::mutex> lk(st->mu);
            st->result = std::move(r);
            st->done = true;
        }
        st->cv.notify_one();
    });
    worker.detach();
    std::unique_lock<std::mutex> lk(st->mu);
    if (!st->cv.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                         [&st]() { return st->done; }))
        return Err("uia operation timed out after " + std::to_string(timeout_ms) +
                   "ms; target may be hung (operation abandoned, caps still apply)");
    return st->result;
}

int64_t TimeoutArg(const json::Value &args)
{
    const json::Value *v = args.find("timeout_ms");
    int64_t t = (v && v->IsNumber()) ? v->AsInt64(10000) : 10000;
    if (t < 500) t = 500;
    if (t > 60000) t = 60000;
    return t;
}

// ---- tree walk --------------------------------------------------------------

struct WalkState {
    IUIAutomationTreeWalker *walker = nullptr;
    std::vector<std::string> lines;
    std::vector<std::string> continuations;
    size_t bytes = 0;
    int nodes = 0;
    int max_nodes = 400;
    bool truncated = false;
};

void Walk(IUIAutomationElement *el, const std::string &path, int depth_left, WalkState &st)
{
    if (st.nodes >= st.max_nodes || st.bytes >= 38000)
    {
        st.truncated = true;
        if (st.continuations.size() < 64) st.continuations.push_back(path);
        return;
    }
    NodeInfo n = ReadInfo(el);
    std::string line = TypeNameOf(n.type);
    if (!n.name.empty()) line += " \"" + n.name + "\"";
    if (!n.auto_id.empty()) line += " #" + n.auto_id;
    if (n.name.empty() && n.auto_id.empty() && !n.class_name.empty())
        line += " $" + n.class_name;
    if (!n.enabled) line += " [disabled]";
    if (n.offscreen) line += " [offscreen]";
    line += " @" + path;
    st.lines.push_back(line);
    st.bytes += line.size() + 1;
    ++st.nodes;

    std::vector<ComPtr<IUIAutomationElement>> kids;
    CollectChildren(st.walker, el, kids, 512);
    if (kids.empty()) return;
    if (depth_left <= 0)
    {
        st.truncated = true;
        if (st.continuations.size() < 64) st.continuations.push_back(path);
        return;
    }
    std::vector<NodeInfo> infos;
    infos.reserve(kids.size());
    for (auto &k : kids) infos.push_back(ReadInfo(k.Get()));
    for (size_t i = 0; i < kids.size(); ++i)
    {
        std::string seg = BuildSegment(infos, i);
        Walk(kids[i].Get(), path + "/" + seg, depth_left - 1, st);
        if (st.nodes >= st.max_nodes || st.bytes >= 38000) break;
    }
}

HRESULT MakeWalker(IUIAutomation *uia, bool interactive_only,
                   ComPtr<IUIAutomationTreeWalker> &out)
{
    ComPtr<IUIAutomationCondition> cond;
    HRESULT hr = interactive_only ? uia->get_ControlViewCondition(cond.Out())
                                  : uia->get_RawViewCondition(cond.Out());
    if (FAILED(hr) || !cond) return FAILED(hr) ? hr : E_FAIL;
    return uia->CreateTreeWalker(cond.Get(), out.Out());
}

// ---- element dump -----------------------------------------------------------

json::Value RectJson(const RECT &r)
{
    json::Value o = json::Value::Object();
    o.Set("x", json::Value::Int(r.left));
    o.Set("y", json::Value::Int(r.top));
    o.Set("w", json::Value::Int(r.right - r.left));
    o.Set("h", json::Value::Int(r.bottom - r.top));
    return o;
}

void AddStrProp(json::Value &o, IUIAutomationElement *el, const char *key,
                HRESULT (STDMETHODCALLTYPE IUIAutomationElement::*getter)(BSTR *))
{
    Bstr b;
    if (SUCCEEDED((el->*getter)(b.Out())) && !b.Utf8().empty())
        o.Set(key, json::Value::String(b.Utf8()));
}

json::Value PatternsDump(IUIAutomationElement *el)
{
    json::Value arr = json::Value::Array();
    auto add = [&arr](const char *name, json::Value state) {
        json::Value p = json::Value::Object();
        p.Set("pattern", json::Value::String(name));
        for (auto it = state.members.begin(); it != state.members.end(); ++it)
            p.Set(it->first, it->second);
        arr.Push(std::move(p));
    };

    ComPtr<IUIAutomationInvokePattern> invoke;
    if (SUCCEEDED(el->GetCurrentPatternAs(UIA_InvokePatternId, IID_IUIAutomationInvokePattern, (void **)invoke.Out())) && invoke)
        add("Invoke", json::Value::Object());

    ComPtr<IUIAutomationTogglePattern> toggle;
    if (SUCCEEDED(el->GetCurrentPatternAs(UIA_TogglePatternId, IID_IUIAutomationTogglePattern, (void **)toggle.Out())) && toggle)
    {
        ToggleState s = ToggleState_Off;
        toggle->get_CurrentToggleState(&s);
        json::Value st = json::Value::Object();
        st.Set("state", json::Value::String(s == ToggleState_On ? "on" : s == ToggleState_Indeterminate ? "indeterminate" : "off"));
        add("Toggle", std::move(st));
    }

    ComPtr<IUIAutomationExpandCollapsePattern> ec;
    if (SUCCEEDED(el->GetCurrentPatternAs(UIA_ExpandCollapsePatternId, IID_IUIAutomationExpandCollapsePattern, (void **)ec.Out())) && ec)
    {
        ExpandCollapseState s = ExpandCollapseState_Collapsed;
        ec->get_CurrentExpandCollapseState(&s);
        const char *names[] = {"collapsed", "expanded", "partiallyExpanded", "leafNode"};
        json::Value st = json::Value::Object();
        st.Set("state", json::Value::String(names[(int)s % 4]));
        add("ExpandCollapse", std::move(st));
    }

    ComPtr<IUIAutomationValuePattern> val;
    if (SUCCEEDED(el->GetCurrentPatternAs(UIA_ValuePatternId, IID_IUIAutomationValuePattern, (void **)val.Out())) && val)
    {
        Bstr b; val->get_CurrentValue(b.Out());
        BOOL ro = FALSE; val->get_CurrentIsReadOnly(&ro);
        json::Value st = json::Value::Object();
        st.Set("value", json::Value::String(b.Utf8()));
        st.Set("readOnly", json::Value::Bool(ro != FALSE));
        add("Value", std::move(st));
    }

    ComPtr<IUIAutomationRangeValuePattern> rv;
    if (SUCCEEDED(el->GetCurrentPatternAs(UIA_RangeValuePatternId, IID_IUIAutomationRangeValuePattern, (void **)rv.Out())) && rv)
    {
        double v = 0, mn = 0, mx = 0;
        rv->get_CurrentValue(&v); rv->get_CurrentMinimum(&mn); rv->get_CurrentMaximum(&mx);
        json::Value st = json::Value::Object();
        st.Set("value", json::Value::Double(v));
        st.Set("minimum", json::Value::Double(mn));
        st.Set("maximum", json::Value::Double(mx));
        add("RangeValue", std::move(st));
    }

    ComPtr<IUIAutomationSelectionItemPattern> si;
    if (SUCCEEDED(el->GetCurrentPatternAs(UIA_SelectionItemPatternId, IID_IUIAutomationSelectionItemPattern, (void **)si.Out())) && si)
    {
        BOOL sel = FALSE; si->get_CurrentIsSelected(&sel);
        json::Value st = json::Value::Object();
        st.Set("isSelected", json::Value::Bool(sel != FALSE));
        add("SelectionItem", std::move(st));
    }

    ComPtr<IUIAutomationSelectionPattern> sel;
    if (SUCCEEDED(el->GetCurrentPatternAs(UIA_SelectionPatternId, IID_IUIAutomationSelectionPattern, (void **)sel.Out())) && sel)
    {
        BOOL multi = FALSE, req = FALSE;
        sel->get_CurrentCanSelectMultiple(&multi);
        sel->get_CurrentIsSelectionRequired(&req);
        json::Value st = json::Value::Object();
        st.Set("canSelectMultiple", json::Value::Bool(multi != FALSE));
        st.Set("isSelectionRequired", json::Value::Bool(req != FALSE));
        add("Selection", std::move(st));
    }

    ComPtr<IUIAutomationScrollPattern> sc;
    if (SUCCEEDED(el->GetCurrentPatternAs(UIA_ScrollPatternId, IID_IUIAutomationScrollPattern, (void **)sc.Out())) && sc)
    {
        BOOL h = FALSE, v = FALSE; double hp = 0, vp = 0;
        sc->get_CurrentHorizontallyScrollable(&h);
        sc->get_CurrentVerticallyScrollable(&v);
        sc->get_CurrentHorizontalScrollPercent(&hp);
        sc->get_CurrentVerticalScrollPercent(&vp);
        json::Value st = json::Value::Object();
        st.Set("horizontallyScrollable", json::Value::Bool(h != FALSE));
        st.Set("verticallyScrollable", json::Value::Bool(v != FALSE));
        st.Set("horizontalPercent", json::Value::Double(hp));
        st.Set("verticalPercent", json::Value::Double(vp));
        add("Scroll", std::move(st));
    }

    ComPtr<IUIAutomationWindowPattern> win;
    if (SUCCEEDED(el->GetCurrentPatternAs(UIA_WindowPatternId, IID_IUIAutomationWindowPattern, (void **)win.Out())) && win)
    {
        WindowVisualState s = WindowVisualState_Normal;
        BOOL can_max = FALSE, can_min = FALSE;
        win->get_CurrentWindowVisualState(&s);
        win->get_CurrentCanMaximize(&can_max);
        win->get_CurrentCanMinimize(&can_min);
        const char *names[] = {"normal", "maximized", "minimized"};
        json::Value st = json::Value::Object();
        st.Set("visualState", json::Value::String(names[(int)s % 3]));
        st.Set("canMaximize", json::Value::Bool(can_max != FALSE));
        st.Set("canMinimize", json::Value::Bool(can_min != FALSE));
        add("Window", std::move(st));
    }

    ComPtr<IUIAutomationTransformPattern> tr;
    if (SUCCEEDED(el->GetCurrentPatternAs(UIA_TransformPatternId, IID_IUIAutomationTransformPattern, (void **)tr.Out())) && tr)
    {
        BOOL m = FALSE, r = FALSE, ro = FALSE;
        tr->get_CurrentCanMove(&m); tr->get_CurrentCanResize(&r); tr->get_CurrentCanRotate(&ro);
        json::Value st = json::Value::Object();
        st.Set("canMove", json::Value::Bool(m != FALSE));
        st.Set("canResize", json::Value::Bool(r != FALSE));
        st.Set("canRotate", json::Value::Bool(ro != FALSE));
        add("Transform", std::move(st));
    }

    ComPtr<IUIAutomationGridPattern> grid;
    if (SUCCEEDED(el->GetCurrentPatternAs(UIA_GridPatternId, IID_IUIAutomationGridPattern, (void **)grid.Out())) && grid)
    {
        int rows = 0, cols = 0;
        grid->get_CurrentRowCount(&rows); grid->get_CurrentColumnCount(&cols);
        json::Value st = json::Value::Object();
        st.Set("rowCount", json::Value::Int(rows));
        st.Set("columnCount", json::Value::Int(cols));
        add("Grid", std::move(st));
    }

    ComPtr<IUIAutomationGridItemPattern> gi;
    if (SUCCEEDED(el->GetCurrentPatternAs(UIA_GridItemPatternId, IID_IUIAutomationGridItemPattern, (void **)gi.Out())) && gi)
    {
        int row = 0, col = 0;
        gi->get_CurrentRow(&row); gi->get_CurrentColumn(&col);
        json::Value st = json::Value::Object();
        st.Set("row", json::Value::Int(row));
        st.Set("column", json::Value::Int(col));
        add("GridItem", std::move(st));
    }

    ComPtr<IUIAutomationDockPattern> dock;
    if (SUCCEEDED(el->GetCurrentPatternAs(UIA_DockPatternId, IID_IUIAutomationDockPattern, (void **)dock.Out())) && dock)
    {
        DockPosition p = DockPosition_None;
        dock->get_CurrentDockPosition(&p);
        const char *names[] = {"top", "left", "bottom", "right", "fill", "none"};
        json::Value st = json::Value::Object();
        st.Set("position", json::Value::String(names[(int)p % 6]));
        add("Dock", std::move(st));
    }

    ComPtr<IUIAutomationTextPattern> text;
    if (SUCCEEDED(el->GetCurrentPatternAs(UIA_TextPatternId, IID_IUIAutomationTextPattern, (void **)text.Out())) && text)
        add("Text", json::Value::Object());

    ComPtr<IUIAutomationLegacyIAccessiblePattern> legacy;
    if (SUCCEEDED(el->GetCurrentPatternAs(UIA_LegacyIAccessiblePatternId, IID_IUIAutomationLegacyIAccessiblePattern, (void **)legacy.Out())) && legacy)
        add("LegacyIAccessible", json::Value::Object());

    return arr;
}

json::Value ElementDump(IUIAutomationElement *el, const std::string &path, UIA_HWND hwnd)
{
    NodeInfo n = ReadInfo(el);
    json::Value o = json::Value::Object();
    o.Set("ok", json::Value::Bool(true));
    o.Set("controlType", json::Value::String(TypeNameOf(n.type)));
    o.Set("controlTypeId", json::Value::Int(n.type));
    o.Set("name", json::Value::String(n.name));
    o.Set("automationId", json::Value::String(n.auto_id));
    o.Set("className", json::Value::String(n.class_name));
    o.Set("enabled", json::Value::Bool(n.enabled));
    o.Set("offscreen", json::Value::Bool(n.offscreen));
    if (!path.empty()) o.Set("path", json::Value::String(path));
    if (hwnd) o.Set("hwnd", json::Value::Int((int64_t)(intptr_t)hwnd));

    AddStrProp(o, el, "helpText", &IUIAutomationElement::get_CurrentHelpText);
    AddStrProp(o, el, "acceleratorKey", &IUIAutomationElement::get_CurrentAcceleratorKey);
    AddStrProp(o, el, "accessKey", &IUIAutomationElement::get_CurrentAccessKey);
    AddStrProp(o, el, "itemType", &IUIAutomationElement::get_CurrentItemType);
    AddStrProp(o, el, "itemStatus", &IUIAutomationElement::get_CurrentItemStatus);
    AddStrProp(o, el, "frameworkId", &IUIAutomationElement::get_CurrentFrameworkId);

    BOOL v = FALSE;
    if (SUCCEEDED(el->get_CurrentIsKeyboardFocusable(&v)))
        o.Set("isKeyboardFocusable", json::Value::Bool(v != FALSE));
    v = FALSE;
    if (SUCCEEDED(el->get_CurrentHasKeyboardFocus(&v)))
        o.Set("hasKeyboardFocus", json::Value::Bool(v != FALSE));
    v = FALSE;
    if (SUCCEEDED(el->get_CurrentIsContentElement(&v)))
        o.Set("isContentElement", json::Value::Bool(v != FALSE));
    v = TRUE;
    if (SUCCEEDED(el->get_CurrentIsControlElement(&v)))
        o.Set("isControlElement", json::Value::Bool(v != FALSE));
    int pid = 0;
    if (SUCCEEDED(el->get_CurrentProcessId(&pid)))
        o.Set("processId", json::Value::Int(pid));
    UIA_HWND native{};
    if (SUCCEEDED(el->get_CurrentNativeWindowHandle(&native)) && native)
        o.Set("nativeWindowHandle", json::Value::Int((int64_t)(intptr_t)native));
    RECT r{};
    if (SUCCEEDED(el->get_CurrentBoundingRectangle(&r)))
        o.Set("rect", RectJson(r));

    o.Set("patterns", PatternsDump(el));

    // Suggested AHK v2 UIA.ahk snippet. NOT live-validated (validation would
    // require executing AHK against the tree); the durable path above is the
    // authoritative selector.
    std::string snippet;
    if (hwnd)
    {
        snippet = "hwnd := WinExist(\"ahk_id " + std::to_string((int64_t)(intptr_t)hwnd) + "\")\n"
                  "el := UIA.ElementFromHandle(hwnd)";
        if (!path.empty())
            snippet += "\n; durable path: " + path;
        if (!n.name.empty())
            snippet += "\nel := el.FindElement({T: " + std::to_string(n.type) + ", N: \"" + n.name + "\"})";
    }
    if (!snippet.empty())
    {
        o.Set("snippet", json::Value::String(snippet));
        o.Set("snippetValidated", json::Value::Bool(false));
    }
    return o;
}

// ---- highlight overlay (own window only; click-through, auto-expiring) ------

LRESULT CALLBACK OverlayProc(HWND hw, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_TIMER) { DestroyWindow(hw); return 0; }
    if (msg == WM_DESTROY) { PostQuitMessage(0); return 0; }
    if (msg == WM_PAINT)
    {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hw, &ps);
        RECT rc;
        GetClientRect(hw, &rc);
        HBRUSH key = CreateSolidBrush(RGB(255, 0, 255));
        FillRect(dc, &rc, key);
        DeleteObject(key);
        HPEN pen = CreatePen(PS_SOLID, 3, RGB(240, 135, 36));
        HGDIOBJ old_pen = SelectObject(dc, pen);
        HGDIOBJ old_brush = SelectObject(dc, GetStockObject(NULL_BRUSH));
        Rectangle(dc, rc.left + 1, rc.top + 1, rc.right - 1, rc.bottom - 1);
        SelectObject(dc, old_brush);
        SelectObject(dc, old_pen);
        DeleteObject(pen);
        EndPaint(hw, &ps);
        return 0;
    }
    return DefWindowProcW(hw, msg, wp, lp);
}

void OverlayThread(RECT r, DWORD ms)
{
    HINSTANCE inst = GetModuleHandleW(nullptr);
    WNDCLASSW wc{};
    wc.lpfnWndProc = OverlayProc;
    wc.hInstance = inst;
    wc.lpszClassName = L"AhkMcpUiaHighlight";
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    RegisterClassW(&wc); // may already exist from a concurrent highlight
    int x = r.left - 4, y = r.top - 4;
    int w = (r.right - r.left) + 8, h = (r.bottom - r.top) + 8;
    if (w < 8) w = 8;
    if (h < 8) h = 8;
    HWND hw = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST |
                              WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
                              L"AhkMcpUiaHighlight", L"", WS_POPUP,
                              x, y, w, h, nullptr, nullptr, inst, nullptr);
    if (!hw) return;
    SetLayeredWindowAttributes(hw, RGB(255, 0, 255), 0, LWA_COLORKEY);
    ShowWindow(hw, SW_SHOWNOACTIVATE);
    SetTimer(hw, 1, ms, nullptr);
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0)
    {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

// ---- top-level window enumeration -------------------------------------------

struct WinEntry {
    HWND hwnd;
    std::string title;
    std::string process;
    DWORD pid;
    RECT rect;
    bool visible;
    bool minimized;
    bool cloaked;
};

BOOL CALLBACK EnumProc(HWND hw, LPARAM lp)
{
    auto *vec = reinterpret_cast<std::vector<WinEntry> *>(lp);
    if (vec->size() >= 256) return FALSE;
    wchar_t title[512];
    int len = GetWindowTextW(hw, title, 512);
    WinEntry e{};
    e.hwnd = hw;
    e.title = enc::WideToUtf8(std::wstring(title, (size_t)(len > 0 ? len : 0)));
    e.visible = IsWindowVisible(hw) != FALSE;
    e.minimized = IsIconic(hw) != FALSE;
    DWORD cloaked = 0;
    e.cloaked = SUCCEEDED(DwmGetWindowAttribute(hw, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0;
    GetWindowRect(hw, &e.rect);
    e.pid = 0;
    GetWindowThreadProcessId(hw, &e.pid);
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, e.pid);
    if (proc)
    {
        wchar_t img[1024];
        DWORD sz = 1024;
        if (QueryFullProcessImageNameW(proc, 0, img, &sz))
        {
            std::wstring full(img, sz);
            size_t slash = full.find_last_of(L"\\/");
            e.process = enc::WideToUtf8(slash == std::wstring::npos ? full : full.substr(slash + 1));
        }
        CloseHandle(proc);
    }
    vec->push_back(std::move(e));
    return TRUE;
}

} // namespace

// ---- public tool entry points ------------------------------------------------

json::Value UiaInspector::Windows(const json::Value &args)
{
    json::Value a = args;
    return RunBounded([a]() -> json::Value {
        std::vector<WinEntry> wins;
        EnumWindows(EnumProc, reinterpret_cast<LPARAM>(&wins));
        const json::Value *fv = a.find("title_filter");
        std::string filter = (fv && fv->IsString()) ? enc::ToLowerAscii(fv->AsString()) : std::string();
        const json::Value *iv = a.find("include_invisible");
        bool include_invisible = iv && iv->AsBool(false);
        json::Value arr = json::Value::Array();
        for (const auto &w : wins)
        {
            if (!include_invisible && !w.visible && !w.minimized) continue;
            if (!include_invisible && w.cloaked) continue;
            if (!filter.empty() && enc::ToLowerAscii(w.title).find(filter) == std::string::npos)
                continue;
            json::Value o = json::Value::Object();
            o.Set("hwnd", json::Value::Int((int64_t)(intptr_t)w.hwnd));
            o.Set("title", json::Value::String(w.title));
            o.Set("process", json::Value::String(w.process));
            o.Set("pid", json::Value::Int(w.pid));
            o.Set("rect", RectJson(w.rect));
            o.Set("isVisible", json::Value::Bool(w.visible));
            o.Set("state", json::Value::String(w.minimized ? "minimized" : w.cloaked ? "cloaked" : w.visible ? "visible" : "hidden"));
            arr.Push(std::move(o));
        }
        json::Value out = json::Value::Object();
        out.Set("ok", json::Value::Bool(true));
        out.Set("windows", std::move(arr));
        return out;
    }, TimeoutArg(a));
}

json::Value UiaInspector::Tree(const json::Value &args)
{
    json::Value a = args;
    return RunBounded([a]() -> json::Value {
        ComInit com;
        if (!com.Ok()) return Err("COM initialization failed");
        ComPtr<IUIAutomation> uia;
        HRESULT hr = CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
                                      IID_IUIAutomation, (void **)uia.Out());
        if (FAILED(hr) || !uia) return Err("UIA unavailable: " + HrHex(hr));
        const json::Value *iov = a.find("interactive_only");
        bool interactive = !iov || iov->AsBool(true);
        ComPtr<IUIAutomationTreeWalker> walker;
        hr = MakeWalker(uia.Get(), interactive, walker);
        if (FAILED(hr) || !walker) return Err("CreateTreeWalker failed: " + HrHex(hr));
        ComPtr<IUIAutomationElement> root;
        std::string err;
        hr = RootFromArgs(uia.Get(), walker.Get(), a, root, err);
        if (FAILED(hr) || !root) return Err(err);

        int depth = 4;
        const json::Value *dv = a.find("depth");
        if (dv && dv->IsNumber()) depth = (int)dv->AsInt64(4);
        if (depth < 1) depth = 1;
        if (depth > 16) depth = 16;
        int max_nodes = 400;
        const json::Value *mv = a.find("max_nodes");
        if (mv && mv->IsNumber()) max_nodes = (int)mv->AsInt64(400);
        if (max_nodes < 1) max_nodes = 1;
        if (max_nodes > 2000) max_nodes = 2000;

        std::string start_path;
        ComPtr<IUIAutomationElement> start;
        const json::Value *pv = a.find("from_path");
        if (pv && pv->IsString() && !pv->AsString().empty())
        {
            start_path = pv->AsString();
            hr = ResolvePath(walker.Get(), root.Get(), start_path, start, err);
            if (FAILED(hr) || !start) return Err(err);
        }
        else
        {
            root.Get()->AddRef();
            *start.Out() = root.Get();
            start_path = TypeNameOf(ReadInfo(root.Get()).type);
        }

        WalkState st;
        st.walker = walker.Get();
        st.max_nodes = max_nodes;
        Walk(start.Get(), start_path, depth, st);

        UIA_HWND hw{};
        root->get_CurrentNativeWindowHandle(&hw);
        json::Value out = json::Value::Object();
        out.Set("ok", json::Value::Bool(true));
        out.Set("hwnd", json::Value::Int((int64_t)(intptr_t)hw));
        json::Value lines = json::Value::Array();
        for (const auto &l : st.lines) lines.Push(json::Value::String(l));
        out.Set("lines", std::move(lines));
        json::Value meta = json::Value::Object();
        meta.Set("nodeCount", json::Value::Int(st.nodes));
        meta.Set("truncated", json::Value::Bool(st.truncated));
        json::Value cont = json::Value::Array();
        for (const auto &c : st.continuations) cont.Push(json::Value::String(c));
        meta.Set("continuations", std::move(cont));
        out.Set("meta", std::move(meta));
        if (st.nodes == 0)
            out.Set("hint", json::Value::String("empty tree: window may be minimized/cloaked/suspended, elevated (ACCESS_DENIED), or publishes no automation tree"));
        return out;
    }, TimeoutArg(a));
}

json::Value UiaInspector::Find(const json::Value &args)
{
    json::Value a = args;
    return RunBounded([a]() -> json::Value {
        ComInit com;
        if (!com.Ok()) return Err("COM initialization failed");
        ComPtr<IUIAutomation> uia;
        HRESULT hr = CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
                                      IID_IUIAutomation, (void **)uia.Out());
        if (FAILED(hr) || !uia) return Err("UIA unavailable: " + HrHex(hr));
        ComPtr<IUIAutomationTreeWalker> walker;
        hr = MakeWalker(uia.Get(), true, walker);
        if (FAILED(hr) || !walker) return Err("CreateTreeWalker failed: " + HrHex(hr));
        ComPtr<IUIAutomationElement> root;
        std::string err;
        hr = RootFromArgs(uia.Get(), walker.Get(), a, root, err);
        if (FAILED(hr) || !root) return Err(err);

        const json::Value *qv = a.find("query");
        std::string query = (qv && qv->IsString()) ? qv->AsString() : std::string();
        if (query.empty()) return Err("query is required");
        std::string want = enc::ToLowerAscii(query);
        int type_filter = 0;
        const json::Value *tv = a.find("control_type");
        if (tv && tv->IsString()) type_filter = TypeIdOf(tv->AsString());
        int limit = 10;
        const json::Value *lv = a.find("limit");
        if (lv && lv->IsNumber()) limit = (int)lv->AsInt64(10);
        if (limit < 1) limit = 1;
        if (limit > 50) limit = 50;
        int depth = 8;
        const json::Value *dv = a.find("depth");
        if (dv && dv->IsNumber()) depth = (int)dv->AsInt64(8);
        if (depth < 1) depth = 1;
        if (depth > 16) depth = 16;

        struct Match { NodeInfo info; std::string path; int score; };
        std::vector<Match> matches;
        int budget = 3000;

        struct Finder {
            IUIAutomationTreeWalker *walker;
            std::string want;
            int type_filter;
            int depth;
            int *budget;
            std::vector<Match> *matches;
            void Run(IUIAutomationElement *el, const std::string &path, int left)
            {
                if (*budget <= 0 || left <= 0) return;
                --*budget;
                NodeInfo n = ReadInfo(el);
                if (type_filter == 0 || n.type == type_filter)
                {
                    std::string nm = enc::ToLowerAscii(n.name);
                    std::string aid = enc::ToLowerAscii(n.auto_id);
                    int score = 0;
                    if (nm == want) score = 100;
                    else if (!nm.empty() && nm.find(want) != std::string::npos) score = 60;
                    else if (!aid.empty() && aid.find(want) != std::string::npos) score = 40;
                    if (score > 0) matches->push_back(Match{n, path, score});
                }
                std::vector<ComPtr<IUIAutomationElement>> kids;
                CollectChildren(walker, el, kids, 512);
                std::vector<NodeInfo> infos;
                infos.reserve(kids.size());
                for (auto &k : kids) infos.push_back(ReadInfo(k.Get()));
                for (size_t i = 0; i < kids.size(); ++i)
                    Run(kids[i].Get(), path + "/" + BuildSegment(infos, i), left - 1);
            }
        };
        Finder f{walker.Get(), want, type_filter, depth, &budget, &matches};
        std::string root_path = TypeNameOf(ReadInfo(root.Get()).type);
        f.Run(root.Get(), root_path, depth);

        std::sort(matches.begin(), matches.end(),
                  [](const Match &x, const Match &y) { return x.score > y.score; });
        json::Value arr = json::Value::Array();
        for (size_t i = 0; i < matches.size() && (int)i < limit; ++i)
        {
            json::Value o = json::Value::Object();
            o.Set("controlType", json::Value::String(TypeNameOf(matches[i].info.type)));
            o.Set("name", json::Value::String(matches[i].info.name));
            o.Set("automationId", json::Value::String(matches[i].info.auto_id));
            o.Set("path", json::Value::String(matches[i].path));
            o.Set("enabled", json::Value::Bool(matches[i].info.enabled));
            o.Set("score", json::Value::Int(matches[i].score));
            arr.Push(std::move(o));
        }
        json::Value out = json::Value::Object();
        out.Set("ok", json::Value::Bool(true));
        out.Set("matches", std::move(arr));
        out.Set("scanned", json::Value::Int(3000 - budget));
        return out;
    }, TimeoutArg(a));
}

json::Value UiaInspector::Element(const json::Value &args)
{
    json::Value a = args;
    return RunBounded([a]() -> json::Value {
        ComInit com;
        if (!com.Ok()) return Err("COM initialization failed");
        ComPtr<IUIAutomation> uia;
        HRESULT hr = CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
                                      IID_IUIAutomation, (void **)uia.Out());
        if (FAILED(hr) || !uia) return Err("UIA unavailable: " + HrHex(hr));
        ComPtr<IUIAutomationTreeWalker> walker;
        hr = MakeWalker(uia.Get(), true, walker);
        if (FAILED(hr) || !walker) return Err("CreateTreeWalker failed: " + HrHex(hr));
        ComPtr<IUIAutomationElement> root;
        std::string err;
        hr = RootFromArgs(uia.Get(), walker.Get(), a, root, err);
        if (FAILED(hr) || !root) return Err(err);
        UIA_HWND hw{};
        root->get_CurrentNativeWindowHandle(&hw);
        const json::Value *pv = a.find("path");
        if (pv && pv->IsString() && !pv->AsString().empty())
        {
            ComPtr<IUIAutomationElement> el;
            hr = ResolvePath(walker.Get(), root.Get(), pv->AsString(), el, err);
            if (FAILED(hr) || !el) return Err(err);
            return ElementDump(el.Get(), pv->AsString(), hw);
        }
        return ElementDump(root.Get(), std::string(), hw);
    }, TimeoutArg(a));
}

json::Value UiaInspector::UnderCursor(const json::Value &args)
{
    json::Value a = args;
    return RunBounded([a]() -> json::Value {
        ComInit com;
        if (!com.Ok()) return Err("COM initialization failed");
        ComPtr<IUIAutomation> uia;
        HRESULT hr = CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
                                      IID_IUIAutomation, (void **)uia.Out());
        if (FAILED(hr) || !uia) return Err("UIA unavailable: " + HrHex(hr));
        POINT pt{};
        const json::Value *xv = a.find("x");
        const json::Value *yv = a.find("y");
        if (xv && xv->IsNumber() && yv && yv->IsNumber())
        {
            pt.x = (LONG)xv->AsInt64(0);
            pt.y = (LONG)yv->AsInt64(0);
        }
        else if (!GetCursorPos(&pt))
        {
            return Err("GetCursorPos failed");
        }
        ComPtr<IUIAutomationElement> el;
        hr = uia->ElementFromPoint(pt, el.Out());
        if (FAILED(hr) || !el) return Err("ElementFromPoint failed: " + HrHex(hr));
        UIA_HWND hw{};
        el->get_CurrentNativeWindowHandle(&hw);
        json::Value out = ElementDump(el.Get(), std::string(), hw);
        json::Value point = json::Value::Object();
        point.Set("x", json::Value::Int(pt.x));
        point.Set("y", json::Value::Int(pt.y));
        out.Set("cursor", std::move(point));
        return out;
    }, TimeoutArg(a));
}

json::Value UiaInspector::Highlight(const json::Value &args)
{
    json::Value a = args;
    // Resolve the target rect on the bounded worker, then detach the overlay.
    return RunBounded([a]() -> json::Value {
        RECT r{};
        bool have_rect = false;
        const json::Value *rv = a.find("rect");
        if (rv && rv->IsObject())
        {
            const json::Value *x = rv->find("x");
            const json::Value *y = rv->find("y");
            const json::Value *w = rv->find("w");
            const json::Value *h = rv->find("h");
            if (x && y && w && h)
            {
                r.left = (LONG)x->AsInt64(0);
                r.top = (LONG)y->AsInt64(0);
                r.right = r.left + (LONG)w->AsInt64(0);
                r.bottom = r.top + (LONG)h->AsInt64(0);
                have_rect = true;
            }
        }
        if (!have_rect)
        {
            ComInit com;
            if (!com.Ok()) return Err("COM initialization failed");
            ComPtr<IUIAutomation> uia;
            HRESULT hr = CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
                                          IID_IUIAutomation, (void **)uia.Out());
            if (FAILED(hr) || !uia) return Err("UIA unavailable: " + HrHex(hr));
            ComPtr<IUIAutomationTreeWalker> walker;
            hr = MakeWalker(uia.Get(), true, walker);
            if (FAILED(hr) || !walker) return Err("CreateTreeWalker failed: " + HrHex(hr));
            ComPtr<IUIAutomationElement> root;
            std::string err;
            hr = RootFromArgs(uia.Get(), walker.Get(), a, root, err);
            if (FAILED(hr) || !root) return Err(err);
            ComPtr<IUIAutomationElement> target;
            const json::Value *pv = a.find("path");
            if (pv && pv->IsString() && !pv->AsString().empty())
            {
                hr = ResolvePath(walker.Get(), root.Get(), pv->AsString(), target, err);
                if (FAILED(hr) || !target) return Err(err);
            }
            else
            {
                root.Get()->AddRef();
                *target.Out() = root.Get();
            }
            if (FAILED(target->get_CurrentBoundingRectangle(&r)))
                return Err("element has no bounding rectangle (offscreen?)");
        }
        int64_t dur = 2000;
        const json::Value *dv = a.find("duration_ms");
        if (dv && dv->IsNumber()) dur = dv->AsInt64(2000);
        if (dur < 200) dur = 200;
        if (dur > 10000) dur = 10000;
        std::thread(OverlayThread, r, (DWORD)dur).detach();
        json::Value out = json::Value::Object();
        out.Set("ok", json::Value::Bool(true));
        out.Set("rect", RectJson(r));
        out.Set("durationMs", json::Value::Int(dur));
        out.Set("note", json::Value::String("click-through overlay; cannot take focus or swallow input"));
        return out;
    }, TimeoutArg(a));
}

} // namespace hub
