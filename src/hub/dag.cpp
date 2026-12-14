// SPDX-License-Identifier: Apache-2.0
// Declarative DAG Executor & Preset Pipeline runner for ahk-mcp.exe.

#include "dag.h"
#include "../common/encoding.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <queue>
#include <set>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace hub {

namespace {

using enc::TrimAscii;

bool IsValidNodeId(const std::string &id)
{
    if (id.empty() || id.size() > 64)
        return false;
    for (char c : id)
    {
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (!ok)
            return false;
    }
    return true;
}

json::Value ErrJson(const std::string &msg)
{
    json::Value o = json::Value::Object();
    o.Set("ok", json::Value::Bool(false));
    o.Set("error", json::Value::String(msg));
    return o;
}

std::string ValueToCoercedString(const json::Value &v)
{
    switch (v.type)
    {
    case json::Value::Type::Null:
        return std::string();
    case json::Value::Type::Bool:
        return v.boolean ? "true" : "false";
    case json::Value::Type::Number:
        if (v.is_int)
            return std::to_string((long long)v.int_val);
        return json::Dump(v);
    case json::Value::Type::String:
        return v.text;
    case json::Value::Type::Array:
    case json::Value::Type::Object:
        return json::Dump(v);
    }
    return std::string();
}

bool IsTruthy(const json::Value &v)
{
    switch (v.type)
    {
    case json::Value::Type::Null: return false;
    case json::Value::Type::Bool: return v.boolean;
    case json::Value::Type::Number: return v.is_int ? (v.int_val != 0) : (v.number != 0.0);
    case json::Value::Type::String: return !v.text.empty() && v.text != "false" && v.text != "0";
    case json::Value::Type::Array: return !v.items.empty();
    case json::Value::Type::Object: return !v.members.empty();
    }
    return false;
}

bool JsonEquals(const json::Value &a, const json::Value &b)
{
    if (a.type != b.type)
        return false;
    switch (a.type)
    {
    case json::Value::Type::Null: return true;
    case json::Value::Type::Bool: return a.boolean == b.boolean;
    case json::Value::Type::Number:
        if (a.is_int && b.is_int)
            return a.int_val == b.int_val;
        return a.AsDouble() == b.AsDouble();
    case json::Value::Type::String: return a.text == b.text;
    case json::Value::Type::Array:
    case json::Value::Type::Object:
        return json::Dump(a) == json::Dump(b);
    }
    return false;
}

struct RefExpr {
    bool is_step = false; // true = steps.<id>..., false = vars....
    std::string step_id;
    std::string sub_path; // path after steps.<id> (no leading dot unless bracket) or after vars.
};

bool ParseRefString(const std::string &raw, RefExpr &out, std::string &out_err)
{
    std::string t = TrimAscii(raw);
    if (t.size() < 4 || t.rfind("${", 0) != 0 || t.back() != '}')
    {
        out_err = "invalid reference '" + raw + "' (expected ${steps.<id>...} or ${vars.<name>})";
        return false;
    }
    std::string body = TrimAscii(t.substr(2, t.size() - 3));
    if (body.rfind("steps.", 0) == 0)
    {
        out.is_step = true;
        std::string rest = body.substr(6);
        if (rest.empty())
        {
            out_err = "empty step id in reference '" + raw + "'";
            return false;
        }
        size_t sep = rest.find_first_of(".[");
        if (sep == std::string::npos)
        {
            out.step_id = rest;
            out.sub_path.clear();
        }
        else
        {
            out.step_id = rest.substr(0, sep);
            out.sub_path = (rest[sep] == '.') ? rest.substr(sep + 1) : rest.substr(sep);
        }
        if (!IsValidNodeId(out.step_id))
        {
            out_err = "invalid step id '" + out.step_id + "' in reference '" + raw + "'";
            return false;
        }
        return true;
    }
    if (body.rfind("vars.", 0) == 0)
    {
        out.is_step = false;
        out.step_id.clear();
        out.sub_path = body.substr(5);
        if (out.sub_path.empty())
        {
            out_err = "empty variable name in reference '" + raw + "'";
            return false;
        }
        return true;
    }
    out_err = "unsupported reference namespace in '" + raw + "' (expected steps.* or vars.*)";
    return false;
}

// Scans a string for all ${...} references and validates them.
bool CollectRefsInString(const std::string &s, std::vector<RefExpr> &out_refs, std::string &out_err)
{
    size_t pos = 0;
    while (pos < s.size())
    {
        size_t open = s.find("${", pos);
        if (open == std::string::npos)
            break;
        size_t close = s.find('}', open + 2);
        if (close == std::string::npos)
        {
            out_err = "unclosed '${' in string: " + s;
            return false;
        }
        std::string tok = s.substr(open, close - open + 1);
        RefExpr re;
        if (!ParseRefString(tok, re, out_err))
            return false;
        out_refs.push_back(std::move(re));
        pos = close + 1;
    }
    return true;
}

bool CollectRefsInJson(const json::Value &v, std::vector<RefExpr> &out_refs, std::string &out_err)
{
    if (v.IsString())
        return CollectRefsInString(v.AsString(), out_refs, out_err);
    if (v.IsArray())
    {
        for (const auto &it : v.items)
            if (!CollectRefsInJson(it, out_refs, out_err))
                return false;
        return true;
    }
    if (v.IsObject())
    {
        for (const auto &m : v.members)
            if (!CollectRefsInJson(m.second, out_refs, out_err))
                return false;
        return true;
    }
    return true;
}

struct WhenAst {
    enum class Kind { Always, Exists, Not, Truthy, Eq, Ne };
    Kind kind = Kind::Always;
    RefExpr ref;
    json::Value literal;
};

bool ParseLiteral(const std::string &raw, json::Value &out_lit, std::string &out_err)
{
    std::string s = TrimAscii(raw);
    if (s.empty())
    {
        out_err = "empty literal in 'when' condition";
        return false;
    }
    if (s == "true") { out_lit = json::Value::Bool(true); return true; }
    if (s == "false") { out_lit = json::Value::Bool(false); return true; }
    if (s == "null") { out_lit = json::Value::Null(); return true; }
    if (s.size() >= 2 && s.front() == '\'' && s.back() == '\'')
    {
        out_lit = json::Value::String(s.substr(1, s.size() - 2));
        return true;
    }
    if (s.size() >= 2 && s.front() == '"' && s.back() == '"')
    {
        if (json::Parse(s, out_lit) && out_lit.IsString())
            return true;
        out_err = "invalid string literal in 'when': " + s;
        return false;
    }
    if (json::Parse(s, out_lit) && out_lit.IsNumber())
        return true;
    out_err = "unsupported literal in 'when': " + s + " (expected bool, null, number, or quoted string)";
    return false;
}

bool ParseWhenExpr(const std::string &raw, WhenAst &out, std::string &out_err)
{
    std::string s = TrimAscii(raw);
    if (s.empty())
    {
        out.kind = WhenAst::Kind::Always;
        return true;
    }
    if (s.rfind("exists(", 0) == 0 && s.back() == ')')
    {
        std::string inner = TrimAscii(s.substr(7, s.size() - 8));
        if (!ParseRefString(inner, out.ref, out_err))
            return false;
        out.kind = WhenAst::Kind::Exists;
        return true;
    }
    if (s[0] == '!')
    {
        std::string inner = TrimAscii(s.substr(1));
        if (!ParseRefString(inner, out.ref, out_err))
            return false;
        out.kind = WhenAst::Kind::Not;
        return true;
    }

    // Check == or != outside quotes (references start with ${ and end with })
    if (s.rfind("${", 0) == 0)
    {
        size_t close = s.find('}');
        if (close == std::string::npos)
        {
            out_err = "unclosed '${' in 'when': " + raw;
            return false;
        }
        std::string ref_tok = s.substr(0, close + 1);
        if (!ParseRefString(ref_tok, out.ref, out_err))
            return false;
        std::string rest = TrimAscii(s.substr(close + 1));
        if (rest.empty())
        {
            out.kind = WhenAst::Kind::Truthy;
            return true;
        }
        if (rest.rfind("==", 0) == 0)
        {
            out.kind = WhenAst::Kind::Eq;
            return ParseLiteral(rest.substr(2), out.literal, out_err);
        }
        if (rest.rfind("!=", 0) == 0)
        {
            out.kind = WhenAst::Kind::Ne;
            return ParseLiteral(rest.substr(2), out.literal, out_err);
        }
        out_err = "unsupported operator in 'when': '" + rest + "' (expected == or !=)";
        return false;
    }

    out_err = "invalid 'when' expression '" + raw +
              "': expected <ref>, !<ref>, exists(<ref>), <ref> == <lit>, or <ref> != <lit>";
    return false;
}

struct StepState {
    std::string id;
    std::string tool;
    json::Value raw_args;
    std::vector<size_t> deps;
    std::vector<size_t> dependents;
    WhenAst when_ast;
    std::string on_error = "fail"; // "fail" | "continue"
    DWORD timeout_ms = 0;

    // Runtime execution state (protected by sched_mu)
    size_t remaining_deps = 0;
    bool started = false;
    bool finished = false;
    std::string status = "pending"; // ok | error | skipped | timeout
    std::string skip_reason;
    std::string error_msg;
    json::Value result;
    int64_t duration_ms = 0;
};

bool ResolveRef(const RefExpr &re, const json::Value &vars,
                const std::unordered_map<std::string, size_t> &id_to_idx,
                const std::vector<StepState> &steps,
                bool allow_missing, json::Value &out_val, std::string &out_err)
{
    if (!re.is_step)
    {
        if (!vars.IsObject())
        {
            if (allow_missing)
            {
                out_val = json::Value::Null();
                return false;
            }
            out_err = "no 'vars' object provided for ${vars." + re.sub_path + "}";
            return false;
        }
        std::string rerr;
        if (!ResolveJsonPath(vars, re.sub_path, out_val, rerr))
        {
            if (allow_missing)
            {
                out_val = json::Value::Null();
                return false;
            }
            out_err = "failed resolving ${vars." + re.sub_path + "}: " + rerr;
            return false;
        }
        return true;
    }

    auto it = id_to_idx.find(re.step_id);
    if (it == id_to_idx.end())
    {
        out_err = "unknown step '" + re.step_id + "'";
        return false;
    }
    const StepState &st = steps[it->second];
    if (re.sub_path.empty())
    {
        out_val = st.result;
        return true;
    }
    std::string rerr;
    if (ResolveJsonPath(st.result, re.sub_path, out_val, rerr))
        return true;

    // Synthetic metadata fallback fields if not present in result object
    if (re.sub_path == "status")
    {
        out_val = json::Value::String(st.status);
        return true;
    }
    if (re.sub_path == "skipped")
    {
        out_val = json::Value::Bool(st.status == "skipped");
        return true;
    }
    if (re.sub_path == "ok" && !st.result.find("ok"))
    {
        out_val = json::Value::Bool(st.status == "ok");
        return true;
    }
    if (re.sub_path == "error" && !st.error_msg.empty())
    {
        out_val = json::Value::String(st.error_msg);
        return true;
    }

    if (allow_missing)
    {
        out_val = json::Value::Null();
        return false;
    }
    out_err = "failed resolving ${steps." + re.step_id +
              (re.sub_path[0] == '[' ? "" : ".") + re.sub_path + "}: " + rerr;
    return false;
}

bool EvaluateWhen(const WhenAst &w, const json::Value &vars,
                  const std::unordered_map<std::string, size_t> &id_to_idx,
                  const std::vector<StepState> &steps)
{
    if (w.kind == WhenAst::Kind::Always)
        return true;
    json::Value val;
    std::string dummy;
    bool found = ResolveRef(w.ref, vars, id_to_idx, steps, true, val, dummy);
    switch (w.kind)
    {
    case WhenAst::Kind::Always: return true;
    case WhenAst::Kind::Exists: return found && !val.IsNull();
    case WhenAst::Kind::Truthy: return found && IsTruthy(val);
    case WhenAst::Kind::Not: return !found || !IsTruthy(val);
    case WhenAst::Kind::Eq: return JsonEquals(val, w.literal);
    case WhenAst::Kind::Ne: return !JsonEquals(val, w.literal);
    }
    return false;
}

bool InterpolateJson(const json::Value &v, const json::Value &vars,
                     const std::unordered_map<std::string, size_t> &id_to_idx,
                     const std::vector<StepState> &steps,
                     json::Value &out_val, std::string &out_err)
{
    if (v.IsString())
    {
        const std::string &s = v.AsString();
        // Exact single-reference substitution preserves typed JSON value (Object/Array/Number/Bool/Null).
        if (s.size() >= 4 && s.rfind("${", 0) == 0 && s.back() == '}' &&
            s.find('}') == s.size() - 1 && s.find("${", 2) == std::string::npos)
        {
            RefExpr re;
            if (!ParseRefString(s, re, out_err))
                return false;
            return ResolveRef(re, vars, id_to_idx, steps, !re.is_step, out_val, out_err) || !re.is_step;
        }

        std::string res;
        size_t pos = 0;
        while (pos < s.size())
        {
            size_t open = s.find("${", pos);
            if (open == std::string::npos)
            {
                res.append(s, pos, s.size() - pos);
                break;
            }
            res.append(s, pos, open - pos);
            size_t close = s.find('}', open + 2);
            if (close == std::string::npos)
            {
                out_err = "unclosed '${' in string";
                return false;
            }
            std::string tok = s.substr(open, close - open + 1);
            RefExpr re;
            if (!ParseRefString(tok, re, out_err))
                return false;
            json::Value sub;
            bool resolved = ResolveRef(re, vars, id_to_idx, steps, !re.is_step, sub, out_err);
            if (!resolved && re.is_step)
                return false;
            res += ValueToCoercedString(sub);
            pos = close + 1;
        }
        out_val = json::Value::String(std::move(res));
        return true;
    }

    if (v.IsArray())
    {
        json::Value arr = json::Value::Array();
        for (const auto &it : v.items)
        {
            json::Value iv;
            if (!InterpolateJson(it, vars, id_to_idx, steps, iv, out_err))
                return false;
            arr.Push(std::move(iv));
        }
        out_val = std::move(arr);
        return true;
    }

    if (v.IsObject())
    {
        json::Value obj = json::Value::Object();
        for (const auto &m : v.members)
        {
            json::Value mv;
            if (!InterpolateJson(m.second, vars, id_to_idx, steps, mv, out_err))
                return false;
            obj.Set(m.first, std::move(mv));
        }
        out_val = std::move(obj);
        return true;
    }

    out_val = v;
    return true;
}

void InsertProjectedPath(json::Value &root, const std::string &path, json::Value val)
{
    std::string p = TrimAscii(path);
    if (p.empty())
    {
        root = std::move(val);
        return;
    }
    size_t dot = p.find('.');
    if (dot == std::string::npos)
    {
        root.Set(p, std::move(val));
        return;
    }
    std::string head = p.substr(0, dot);
    std::string tail = p.substr(dot + 1);
    json::Value *child = root.find_mut(head.c_str());
    if (!child || !child->IsObject())
    {
        root.Set(head, json::Value::Object());
        child = root.find_mut(head.c_str());
    }
    InsertProjectedPath(*child, tail, std::move(val));
}

json::Value ProjectFields(const json::Value &src, const std::vector<std::string> &fields)
{
    json::Value proj = json::Value::Object();
    for (const auto &f : fields)
    {
        json::Value v;
        std::string dummy;
        if (ResolveJsonPath(src, f, v, dummy))
            InsertProjectedPath(proj, f, std::move(v));
    }
    return proj;
}

} // namespace

void DagExecutor::SetPresets(const json::Value &pipelines_obj)
{
    std::lock_guard<std::mutex> lock(presets_mu_);
    presets_.clear();
    if (!pipelines_obj.IsObject())
        return;
    for (const auto &m : pipelines_obj.members)
    {
        if (m.second.IsObject())
            presets_[m.first] = m.second;
    }
}

json::Value DagExecutor::ListPresets() const
{
    std::lock_guard<std::mutex> lock(presets_mu_);
    json::Value arr = json::Value::Array();
    for (const auto &kv : presets_)
    {
        json::Value item = json::Value::Object();
        item.Set("name", json::Value::String(kv.first));
        if (const json::Value *d = kv.second.find("description"))
            if (d->IsString())
                item.Set("description", *d);
        if (const json::Value *nv = kv.second.find("nodes"))
            if (nv->IsArray())
                item.Set("nodeCount", json::Value::Int((int64_t)nv->items.size()));
        arr.Push(std::move(item));
    }
    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("count", json::Value::Int((int64_t)presets_.size()));
    out.Set("presets", std::move(arr));
    return out;
}

json::Value DagExecutor::Execute(const json::Value &args, const ToolInvoker &invoker, ArtifactStore *artifacts) const
{
    static thread_local int t_dag_depth = 0;
    if (t_dag_depth >= 1)
        return ErrJson("nested pipeline_run execution is forbidden");
    struct DepthGuard {
        int &d;
        explicit DepthGuard(int &v) : d(v) { ++d; }
        ~DepthGuard() { --d; }
    } depth_guard(t_dag_depth);

    std::string action = args.find("action") ? enc::ToLowerAscii(args.find("action")->AsString()) : std::string();
    bool list_presets = (args.find("list_presets") && args.find("list_presets")->AsBool(false)) || action == "list";
    if (list_presets)
        return ListPresets();

    json::Value effective = json::Value::Object();
    std::string preset_name = args.find("preset") ? args.find("preset")->AsString() : std::string();
    if (!preset_name.empty())
    {
        std::lock_guard<std::mutex> lock(presets_mu_);
        auto it = presets_.find(preset_name);
        if (it == presets_.end())
            return ErrJson("unknown pipeline preset '" + preset_name + "'");
        effective = it->second;
    }
    // Explicit arguments override preset properties
    if (args.IsObject())
    {
        for (const auto &m : args.members)
        {
            if (m.first != "preset")
                effective.Set(m.first, m.second);
        }
    }

    const json::Value *nodes_val = effective.find("nodes");
    if (!nodes_val || !nodes_val->IsArray() || nodes_val->items.empty())
        return ErrJson("'nodes' must be a non-empty array (or specify a valid 'preset')");
    if (nodes_val->items.size() > kMaxNodes)
        return ErrJson("pipeline exceeds max_nodes limit (" + std::to_string(kMaxNodes) + ")");

    int max_conc = kDefaultConcurrency;
    if (const json::Value *cv = effective.find("max_concurrency"))
        max_conc = (int)cv->AsInt64(kDefaultConcurrency);
    else if (const json::Value *cv2 = effective.find("maxConcurrency"))
        max_conc = (int)cv2->AsInt64(kDefaultConcurrency);
    max_conc = std::clamp(max_conc, 1, kMaxConcurrency);

    DWORD pipeline_timeout_ms = 0;
    if (const json::Value *tv = effective.find("timeout_ms"))
        pipeline_timeout_ms = (DWORD)std::max<int64_t>(0, tv->AsInt64(0));
    else if (const json::Value *tv2 = effective.find("timeoutMs"))
        pipeline_timeout_ms = (DWORD)std::max<int64_t>(0, tv2->AsInt64(0));

    bool save_artifacts = false;
    if (const json::Value *sv = effective.find("save_artifacts"))
        save_artifacts = sv->AsBool(false);
    else if (const json::Value *sv2 = effective.find("saveArtifacts"))
        save_artifacts = sv2->AsBool(false);

    json::Value vars = json::Value::Object();
    if (const json::Value *vv = effective.find("vars"))
    {
        if (!vv->IsObject())
            return ErrJson("'vars' must be an object");
        vars = *vv;
    }

    std::vector<StepState> steps(nodes_val->items.size());
    std::unordered_map<std::string, size_t> id_to_idx;

    // Pass 1: parse node headers and check duplicate IDs / tool validity
    for (size_t i = 0; i < nodes_val->items.size(); ++i)
    {
        const json::Value &nv = nodes_val->items[i];
        if (!nv.IsObject())
            return ErrJson("node at index " + std::to_string(i) + " must be an object");

        std::string id = nv.find("id") ? nv.find("id")->AsString() : std::string();
        if (!IsValidNodeId(id))
            return ErrJson("invalid or empty node id '" + id + "' (use [A-Za-z0-9_-])");
        if (id_to_idx.count(id))
            return ErrJson("duplicate node id '" + id + "'");
        id_to_idx[id] = i;

        std::string tool = nv.find("tool") ? nv.find("tool")->AsString() : std::string();
        if (tool.empty())
            return ErrJson("node '" + id + "' missing 'tool'");
        if (tool == "pipeline_run")
            return ErrJson("recursive 'pipeline_run' is forbidden in node '" + id + "'");

        json::Value raw_args = json::Value::Object();
        if (const json::Value *av = nv.find("args"))
        {
            if (!av->IsObject())
                return ErrJson("node '" + id + "' 'args' must be an object");
            raw_args = *av;
        }
        if (tool == "tool_call")
        {
            if (const json::Value *tn = raw_args.find("name"))
                if (tn->IsString() && tn->AsString() == "pipeline_run")
                    return ErrJson("recursive 'pipeline_run' via tool_call is forbidden in node '" + id + "'");
        }

        std::string on_err = "fail";
        if (const json::Value *ov = nv.find("on_error"))
            on_err = enc::ToLowerAscii(ov->AsString());
        else if (const json::Value *ov2 = nv.find("onError"))
            on_err = enc::ToLowerAscii(ov2->AsString());
        if (on_err.empty())
            on_err = "fail";
        if (on_err != "fail" && on_err != "continue")
            return ErrJson("node '" + id + "' invalid on_error '" + on_err + "' (expected fail | continue)");

        DWORD n_to = 0;
        if (const json::Value *tv = nv.find("timeout_ms"))
            n_to = (DWORD)std::max<int64_t>(0, tv->AsInt64(0));
        else if (const json::Value *tv2 = nv.find("timeoutMs"))
            n_to = (DWORD)std::max<int64_t>(0, tv2->AsInt64(0));

        WhenAst w_ast;
        if (const json::Value *wv = nv.find("when"))
        {
            if (!wv->IsString())
                return ErrJson("node '" + id + "' 'when' must be a string expression");
            std::string werr;
            if (!ParseWhenExpr(wv->AsString(), w_ast, werr))
                return ErrJson("node '" + id + "': " + werr);
        }

        steps[i].id = std::move(id);
        steps[i].tool = std::move(tool);
        steps[i].raw_args = std::move(raw_args);
        steps[i].on_error = std::move(on_err);
        steps[i].timeout_ms = n_to;
        steps[i].when_ast = std::move(w_ast);
    }

    // Pass 2: collect explicit + implicit dependencies & validate return_nodes / select
    for (size_t i = 0; i < steps.size(); ++i)
    {
        const json::Value &nv = nodes_val->items[i];
        std::unordered_set<size_t> dep_set;

        const json::Value *deps_v = nv.find("depends_on");
        if (!deps_v)
            deps_v = nv.find("dependsOn");
        if (deps_v)
        {
            if (!deps_v->IsArray())
                return ErrJson("node '" + steps[i].id + "' 'depends_on' must be an array");
            for (const auto &d : deps_v->items)
            {
                if (!d.IsString())
                    return ErrJson("node '" + steps[i].id + "' depends_on entries must be strings");
                auto it = id_to_idx.find(d.AsString());
                if (it == id_to_idx.end())
                    return ErrJson("node '" + steps[i].id + "' depends on unknown step '" + d.AsString() + "'");
                if (it->second == i)
                    return ErrJson("cycle detected: node '" + steps[i].id + "' depends on itself");
                dep_set.insert(it->second);
            }
        }

        std::vector<RefExpr> refs;
        std::string rerr;
        if (!CollectRefsInJson(steps[i].raw_args, refs, rerr))
            return ErrJson("node '" + steps[i].id + "': " + rerr);
        if (steps[i].when_ast.kind != WhenAst::Kind::Always)
            refs.push_back(steps[i].when_ast.ref);

        for (const auto &r : refs)
        {
            if (!r.is_step)
                continue;
            auto it = id_to_idx.find(r.step_id);
            if (it == id_to_idx.end())
                return ErrJson("node '" + steps[i].id + "' references unknown step '${steps." + r.step_id + "}'");
            if (it->second == i)
                return ErrJson("cycle detected: node '" + steps[i].id + "' references itself");
            dep_set.insert(it->second);
        }

        for (size_t d_idx : dep_set)
        {
            steps[i].deps.push_back(d_idx);
            steps[d_idx].dependents.push_back(i);
        }
        steps[i].remaining_deps = steps[i].deps.size();
    }

    // Kahn's topological sort cycle check
    {
        std::vector<size_t> indeg(steps.size());
        std::queue<size_t> q;
        for (size_t i = 0; i < steps.size(); ++i)
        {
            indeg[i] = steps[i].deps.size();
            if (indeg[i] == 0)
                q.push(i);
        }
        size_t visited = 0;
        while (!q.empty())
        {
            size_t u = q.front();
            q.pop();
            ++visited;
            for (size_t v : steps[u].dependents)
            {
                if (--indeg[v] == 0)
                    q.push(v);
            }
        }
        if (visited != steps.size())
            return ErrJson("cycle detected in pipeline DAG");
    }

    // Parse & validate return_nodes & select before running anything
    std::vector<std::string> return_ids;
    const json::Value *rn_val = effective.find("return_nodes");
    if (!rn_val)
        rn_val = effective.find("returnNodes");
    if (rn_val)
    {
        if (!rn_val->IsArray())
            return ErrJson("'return_nodes' must be an array of node IDs");
        std::unordered_set<std::string> seen;
        for (const auto &item : rn_val->items)
        {
            if (!item.IsString() || !id_to_idx.count(item.AsString()))
                return ErrJson("unknown node id in 'return_nodes': '" + item.AsString() + "'");
            if (seen.insert(item.AsString()).second)
                return_ids.push_back(item.AsString());
        }
    }
    else
    {
        for (const auto &s : steps)
        {
            if (s.dependents.empty())
                return_ids.push_back(s.id);
        }
    }

    std::unordered_map<std::string, std::vector<std::string>> select_map;
    if (const json::Value *sel_val = effective.find("select"))
    {
        if (!sel_val->IsObject())
            return ErrJson("'select' must be an object mapping node id -> field path array");
        for (const auto &m : sel_val->members)
        {
            if (!id_to_idx.count(m.first))
                return ErrJson("unknown node id in 'select': '" + m.first + "'");
            if (!m.second.IsArray())
                return ErrJson("'select." + m.first + "' must be an array of field paths");
            std::vector<std::string> fields;
            for (const auto &f : m.second.items)
                if (f.IsString() && !f.AsString().empty())
                    fields.push_back(f.AsString());
            select_map[m.first] = std::move(fields);
        }
    }

    // Parallel execution scheduler with per-session_id mutual exclusion
    const auto t_start = std::chrono::steady_clock::now();
    const bool has_pipeline_deadline = (pipeline_timeout_ms > 0);
    const auto pipeline_deadline = t_start + std::chrono::milliseconds(pipeline_timeout_ms);

    std::mutex sched_mu;
    std::condition_variable sched_cv;
    size_t finished_count = 0;
    bool aborted = false;
    std::string abort_error;
    std::set<std::string> active_sessions;

    auto finish_node_locked = [&](size_t idx) {
        steps[idx].finished = true;
        ++finished_count;
        for (size_t dep_i : steps[idx].dependents)
        {
            if (steps[dep_i].remaining_deps > 0)
                --steps[dep_i].remaining_deps;
        }
        sched_cv.notify_all();
    };

    const size_t n_workers = std::min<size_t>((size_t)max_conc, steps.size());
    std::vector<std::thread> workers;
    workers.reserve(n_workers);

    for (size_t w = 0; w < n_workers; ++w)
    {
        workers.emplace_back([&]() {
            for (;;)
            {
                size_t picked = (size_t)-1;
                std::string picked_tool;
                json::Value picked_args;
                DWORD picked_timeout = 0;
                std::string picked_sid;

                {
                    std::unique_lock<std::mutex> lock(sched_mu);
                    for (;;)
                    {
                        if (finished_count >= steps.size())
                            return;

                        bool made_local_progress = false;
                        bool any_unstarted_ready = false;

                        for (size_t i = 0; i < steps.size(); ++i)
                        {
                            if (steps[i].started || steps[i].finished || steps[i].remaining_deps > 0)
                                continue;
                            any_unstarted_ready = true;

                            bool timed_out_global = has_pipeline_deadline &&
                                                    (std::chrono::steady_clock::now() >= pipeline_deadline);
                            if (aborted || timed_out_global)
                            {
                                if (timed_out_global && !aborted)
                                {
                                    aborted = true;
                                    abort_error = "pipeline timeout_ms exceeded";
                                }
                                steps[i].started = true;
                                steps[i].status = "skipped";
                                steps[i].skip_reason = timed_out_global ? "pipeline_timeout" : "aborted";
                                steps[i].result = json::Value::Object();
                                steps[i].result.Set("ok", json::Value::Bool(false));
                                steps[i].result.Set("skipped", json::Value::Bool(true));
                                steps[i].result.Set("status", json::Value::String("skipped"));
                                steps[i].result.Set("skipReason", json::Value::String(steps[i].skip_reason));
                                finish_node_locked(i);
                                made_local_progress = true;
                                continue;
                            }

                            if (!EvaluateWhen(steps[i].when_ast, vars, id_to_idx, steps))
                            {
                                steps[i].started = true;
                                steps[i].status = "skipped";
                                steps[i].skip_reason = "condition_false";
                                steps[i].result = json::Value::Object();
                                steps[i].result.Set("ok", json::Value::Bool(false));
                                steps[i].result.Set("skipped", json::Value::Bool(true));
                                steps[i].result.Set("status", json::Value::String("skipped"));
                                steps[i].result.Set("skipReason", json::Value::String("condition_false"));
                                finish_node_locked(i);
                                made_local_progress = true;
                                continue;
                            }

                            json::Value interp_args;
                            std::string ierr;
                            if (!InterpolateJson(steps[i].raw_args, vars, id_to_idx, steps, interp_args, ierr))
                            {
                                steps[i].started = true;
                                steps[i].status = "error";
                                steps[i].error_msg = ierr;
                                steps[i].result = ErrJson(ierr);
                                if (steps[i].on_error == "fail" && !aborted)
                                {
                                    aborted = true;
                                    abort_error = "node '" + steps[i].id + "': " + ierr;
                                }
                                finish_node_locked(i);
                                made_local_progress = true;
                                continue;
                            }

                            if (steps[i].tool == "tool_call")
                            {
                                if (const json::Value *tn = interp_args.find("name"))
                                {
                                    if (tn->IsString() && tn->AsString() == "pipeline_run")
                                    {
                                        std::string rerr = "recursive 'pipeline_run' via tool_call is forbidden in node '" + steps[i].id + "'";
                                        steps[i].started = true;
                                        steps[i].status = "error";
                                        steps[i].error_msg = rerr;
                                        steps[i].result = ErrJson(rerr);
                                        if (steps[i].on_error == "fail" && !aborted)
                                        {
                                            aborted = true;
                                            abort_error = rerr;
                                        }
                                        finish_node_locked(i);
                                        made_local_progress = true;
                                        continue;
                                    }
                                }
                            }

                            std::string sid;
                            if (const json::Value *sv = interp_args.find("session_id"))
                            {
                                if (sv->IsString())
                                    sid = sv->AsString();
                            }
                            else if (steps[i].tool == "tool_call")
                            {
                                if (const json::Value *sub = interp_args.find("arguments"))
                                    if (sub->IsObject())
                                        if (const json::Value *ssv = sub->find("session_id"))
                                            if (ssv->IsString())
                                                sid = ssv->AsString();
                            }

                            if (!sid.empty() && active_sessions.count(sid))
                                continue; // serialize nodes sharing the same DBGp session_id

                            picked = i;
                            picked_tool = steps[i].tool;
                            picked_args = std::move(interp_args);
                            picked_sid = std::move(sid);
                            picked_timeout = steps[i].timeout_ms;
                            if (has_pipeline_deadline)
                            {
                                auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
                                               pipeline_deadline - std::chrono::steady_clock::now())
                                               .count();
                                DWORD rem_ms = (rem <= 1) ? 1 : (DWORD)rem;
                                picked_timeout = picked_timeout ? std::min(picked_timeout, rem_ms) : rem_ms;
                            }
                            steps[i].started = true;
                            if (!picked_sid.empty())
                                active_sessions.insert(picked_sid);
                            break;
                        }

                        if (picked != (size_t)-1)
                            break;
                        if (finished_count >= steps.size())
                            return;
                        if (made_local_progress && any_unstarted_ready)
                            continue;
                        sched_cv.wait(lock);
                    }
                }

                // Execute node outside scheduler lock
                auto n_t0 = std::chrono::steady_clock::now();
                json::Value res = invoker(picked_tool, picked_args, picked_timeout);
                int64_t n_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::steady_clock::now() - n_t0)
                                   .count();

                bool is_err = false;
                bool is_timeout = false;
                std::string err_msg;
                if (const json::Value *ie = res.find("isError"))
                    if (ie->AsBool(false))
                        is_err = true;
                if (const json::Value *okv = res.find("ok"))
                    if (!okv->AsBool(true))
                        is_err = true;
                if (const json::Value *ev = res.find("error"))
                {
                    if (ev->IsString() && !ev->AsString().empty())
                    {
                        err_msg = ev->AsString();
                        std::string low = enc::ToLowerAscii(err_msg);
                        if (low.find("timed out") != std::string::npos || low.find("timeout") != std::string::npos)
                            is_timeout = true;
                    }
                }
                if (picked_timeout > 0 && n_ms >= (int64_t)picked_timeout && is_err)
                    is_timeout = true;

                {
                    std::lock_guard<std::mutex> lock(sched_mu);
                    if (!picked_sid.empty())
                        active_sessions.erase(picked_sid);
                    steps[picked].result = std::move(res);
                    steps[picked].duration_ms = n_ms;
                    if (is_err)
                    {
                        steps[picked].status = is_timeout ? "timeout" : "error";
                        steps[picked].error_msg = err_msg.empty() ? "tool returned error" : err_msg;
                        if (steps[picked].on_error == "fail" && !aborted)
                        {
                            aborted = true;
                            abort_error = "node '" + steps[picked].id + "' failed: " + steps[picked].error_msg;
                        }
                    }
                    else
                    {
                        steps[picked].status = "ok";
                    }
                    finish_node_locked(picked);
                }
            }
        });
    }

    for (auto &t : workers)
        if (t.joinable())
            t.join();

    int64_t total_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - t_start)
                           .count();

    json::Value statuses = json::Value::Object();
    json::Value durations = json::Value::Object();
    for (const auto &s : steps)
    {
        statuses.Set(s.id, json::Value::String(s.status));
        durations.Set(s.id, json::Value::Int(s.duration_ms));
    }

    json::Value out_steps = json::Value::Object();
    json::Value rn_arr = json::Value::Array();
    for (const auto &rid : return_ids)
    {
        rn_arr.Push(json::Value::String(rid));
        const StepState &s = steps[id_to_idx[rid]];
        auto sit = select_map.find(rid);
        if (sit != select_map.end() && s.status != "skipped")
            out_steps.Set(rid, ProjectFields(s.result, sit->second));
        else
            out_steps.Set(rid, s.result);
    }

    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(!aborted));
    if (!preset_name.empty())
        out.Set("preset", json::Value::String(preset_name));
    if (aborted && !abort_error.empty())
        out.Set("error", json::Value::String(abort_error));
    out.Set("totalDurationMs", json::Value::Int(total_ms));
    out.Set("returnedNodes", std::move(rn_arr));
    out.Set("statuses", std::move(statuses));
    out.Set("durationsMs", std::move(durations));
    out.Set("steps", std::move(out_steps));

    if (save_artifacts && artifacts)
    {
        json::Value art_ids = json::Value::Object();
        for (const auto &s : steps)
        {
            if (s.status == "skipped")
                continue;
            std::string aid = artifacts->Put("pipeline:" + s.id + ":" + s.tool, s.result);
            art_ids.Set(s.id, json::Value::String(std::move(aid)));
        }
        out.Set("artifactIds", std::move(art_ids));
    }

    return out;
}

} // namespace hub
