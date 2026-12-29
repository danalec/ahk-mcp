// Interactive debugger, tracer, inspector, GUI render, and diff-trace handlers for ToolRegistry.

#include "tools_internal.h"
#include "dap_server.h"
#include "trace_export.h"
#include "web_ui.h"
#include <shellapi.h>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>

namespace hub {

using detail::ErrJson;
using detail::FrameToJson;
using detail::ParseWin32MaskArg;
using detail::PropertyToJson;
using detail::ReadFileUtf8ForInline;

json::Value ToolRegistry::ToolDebugLaunch(const json::Value &args)
{
    const json::Value *sv = args.find("source");
    const json::Value *fv = args.find("file");
    const json::Value *iv = args.find("interpreter");
    const json::Value *av = args.find("args");
    const json::Value *cwdv = args.find("cwd");
    const json::Value *envv = args.find("env");
    const json::Value *sev = args.find("stop_on_entry");
    const json::Value *hdv = args.find("headless");
    const json::Value *trv = args.find("trace");

    DebugLaunchRequest req;
    req.source = sv ? sv->AsString() : std::string();
    req.file = fv ? fv->AsString() : std::string();
    // AutoItX hosts the automation DLL in-process; it runs no script, so source/file
    // are not required for that interpreter family.
    std::string interp_lc = (iv && iv->IsString()) ? iv->AsString() : std::string();
    for (auto &ch : interp_lc) ch = (char)tolower((unsigned char)ch);
    bool is_autoitx = (interp_lc == "autoitx" || interp_lc == "autoitx-x86" ||
                       interp_lc == "autoitx3" || interp_lc == "autoitx3-x86" || interp_lc == "au3x");
    if (req.source.empty() && req.file.empty() && !is_autoitx)
        return ErrJson("either 'source' or 'file' is required");

    if (av && av->IsArray())
        for (const auto &item : av->items)
            if (item.IsString())
                req.args.push_back(item.AsString());
    if (cwdv && cwdv->IsString()) req.cwd = cwdv->AsString();
    if (envv && envv->IsObject()) req.env = *envv;
    if (sev && sev->IsBool()) req.stop_on_entry = sev->AsBool(true);
    if (hdv && hdv->IsBool()) req.headless = hdv->AsBool(true);
    if (const json::Value *sdv = args.find("suppress_dialogs"))
        if (sdv->IsBool()) req.suppress_dialogs = sdv->AsBool(true);
    if (const json::Value *rgv = args.find("render_gui"))
        if (rgv->IsBool()) req.render_gui = rgv->AsBool(false);
    if (const json::Value *bhv = args.find("block_hooks"))
        if (bhv->IsBool()) req.block_hooks = bhv->AsBool(false);
    if (trv && trv->IsBool()) req.trace_enabled = trv->AsBool(false);

    std::string interp = (iv && iv->IsString() && !iv->AsString().empty()) ? iv->AsString() : "auto";
    {
        std::string rust_dialect;
        if (RustAhkClient::ParseRustOracleName(interp, rust_dialect))
        {
            if (!rust_ahk_)
                return ErrJson("RustAhkClient not initialized");
            std::wstring exe = rust_ahk_->ExePath();
            if (exe.empty())
                return ErrJson("debug_launch requires local Rust ahk executable (--rust-ahk or auto-discovered), not TCP-only mode");
            std::shared_ptr<DebugSession> sess;
            std::string err;
            if (!sessions_.LaunchRustDebug(exe, interp, rust_dialect, req, sess, err))
                return ErrJson(err);
            json::Value out = sess->SnapshotSummary();
            out.Set("ok", json::Value::Bool(true));
            if (req.stop_on_entry && sess->dbgp)
            {
                std::vector<DbgpStackFrame> frames;
                std::string serr;
                if (sess->dbgp->GetStack(frames, serr) && !frames.empty())
                    out.Set("frame", FrameToJson(frames[0]));
            }
            return out;
        }
    }
    Oracle chosen;
    if (interp == "auto")
    {
        std::vector<Oracle> cands = router_.PrimaryAutoOrder();
        if (cands.empty())
            return ErrJson("no AutoHotkey oracles found");
        chosen = cands[0];
        std::string effective_src = req.source;
        if (!effective_src.empty() || (!req.file.empty() && ReadFileUtf8ForInline(req.file, effective_src)))
        {
            RequiresSpec rspec = OracleRouter::ParseRequires(effective_src);
            if (rspec.found)
            {
                for (const auto &o : cands)
                {
                    if ((rspec.is_v1 && o.IsV1()) ||
                        (rspec.is_v21_alpha && o.dialect == Dialect::V21) ||
                        (rspec.is_v2 && !o.IsV1()))
                    {
                        chosen = o;
                        break;
                    }
                }
            }
        }
    }
    else
    {
        std::string err;
        if (!router_.Resolve(interp, chosen, err))
            return ErrJson(err);
    }

    std::shared_ptr<DebugSession> sess;
    std::string err;
    bool launched = chosen.IsAutoItX() ? sessions_.LaunchAutoItX(chosen, req, sess, err)
                    : chosen.IsAutoIt() ? sessions_.LaunchAutoItDebug(chosen, req, sess, err)
                                        : sessions_.LaunchDebug(chosen, req, sess, err);
    if (!launched)
        return ErrJson(err);

    json::Value out = sess->SnapshotSummary();
    out.Set("ok", json::Value::Bool(true));

    if (req.stop_on_entry && sess->dbgp)
    {
        std::vector<DbgpStackFrame> frames;
        std::string serr;
        if (sess->dbgp->GetStack(frames, serr) && !frames.empty())
            out.Set("frame", FrameToJson(frames[0]));
    }
    return out;
}

json::Value ToolRegistry::ToolDebugTerminate(const json::Value &args)
{
    const json::Value *sidv = args.find("session_id");
    std::string sid = sidv ? sidv->AsString() : std::string();
    if (sid.empty())
        return ErrJson("session_id is required");
    json::Value summary;
    std::string err;
    if (!sessions_.TerminateSession(sid, summary, err))
        return ErrJson(err);
    summary.Set("ok", json::Value::Bool(true));
    return summary;
}

json::Value ToolRegistry::ToolDebugSessions(const json::Value &)
{
    json::Value arr = json::Value::Array();
    for (const auto &s : sessions_.ListSessions())
        arr.Push(s->SnapshotSummary());
    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("sessions", std::move(arr));
    return out;
}

json::Value ToolRegistry::ToolDebugContinue(const json::Value &args)
{
    const json::Value *sidv = args.find("session_id");
    std::string sid = sidv ? sidv->AsString() : std::string();
    auto s = sessions_.GetSession(sid);
    if (!s) return ErrJson("unknown debug session: " + sid);
    if (s->oracle.IsAutoIt())
    {
        json::Value cmd = json::Value::Object();
        cmd.Set("cmd", json::Value::String("continue"));
        json::Value reply;
        if (!s->PayloadRpc(cmd, reply, 5000))
            return ErrJson("AutoIt continue failed");
        json::Value out = s->SnapshotSummary();
        out.Set("ok", json::Value::Bool(true));
        out.Set("paused", json::Value::Bool(false));
        return out;
    }
    if (!s->dbgp || !s->dbgp->IsConnected())
    {
        std::string st;
        {
            std::lock_guard<std::mutex> lock(s->mu);
            st = s->state;
        }
        return ErrJson("debugger is not connected (session state: " + st + ")");
    }

    DWORD wait_ms = 5000;
    if (const json::Value *wv = args.find("wait_ms"))
        if (wv->IsNumber() && wv->AsInt64(5000) >= 0)
            wait_ms = (DWORD)wv->AsInt64(5000);

    bool paused = false;
    std::string status, reason, err;
    if (!s->dbgp->Continue("run", wait_ms, paused, status, reason, err))
        return ErrJson(err);

    json::Value out = s->SnapshotSummary();
    out.Set("ok", json::Value::Bool(true));
    out.Set("paused", json::Value::Bool(paused));
    if (!status.empty()) out.Set("dbgpStatus", json::Value::String(status));
    if (!reason.empty()) out.Set("reason", json::Value::String(reason));

    if (paused && (status == "break"))
    {
        std::vector<DbgpStackFrame> frames;
        std::string serr;
        if (s->dbgp->GetStack(frames, serr) && !frames.empty())
            out.Set("frame", FrameToJson(frames[0]));
    }
    {
        std::lock_guard<std::mutex> lock(s->mu);
        out.Set("output", json::Value::String(s->stdout_buf));
        out.Set("stderr", json::Value::String(s->stderr_buf));
    }
    return out;
}

json::Value ToolRegistry::ToolDebugPause(const json::Value &args)
{
    const json::Value *sidv = args.find("session_id");
    std::string sid = sidv ? sidv->AsString() : std::string();
    auto s = sessions_.GetSession(sid);
    if (!s) return ErrJson("unknown debug session: " + sid);
    if (s->oracle.IsAutoIt())
    {
        json::Value cmd = json::Value::Object();
        cmd.Set("cmd", json::Value::String("pause"));
        json::Value reply;
        if (!s->PayloadRpc(cmd, reply, 5000))
            return ErrJson("AutoIt pause failed");
        json::Value out = s->SnapshotSummary();
        out.Set("ok", json::Value::Bool(true));
        out.Set("paused", json::Value::Bool(false));
        for (int i = 0; i < 40; ++i)
        {
            json::Value q = json::Value::Object();
            q.Set("cmd", json::Value::String("is_paused"));
            json::Value qr;
            if (s->PayloadRpc(q, qr, 2000) && qr.find("paused") && qr.find("paused")->AsBool(false))
            {
                out.Set("paused", json::Value::Bool(true));
                if (qr.find("line")) out.Set("line", *qr.find("line"));
                break;
            }
            Sleep(50);
        }
        return out;
    }
    if (!s->dbgp || !s->dbgp->IsConnected())
        return ErrJson("debugger is not connected");

    if (!s->dbgp->Pause(5000))
        return ErrJson("break command timed out");

    json::Value out = s->SnapshotSummary();
    out.Set("ok", json::Value::Bool(true));
    std::vector<DbgpStackFrame> frames;
    std::string serr;
    if (s->dbgp->GetStack(frames, serr) && !frames.empty())
        out.Set("frame", FrameToJson(frames[0]));
    return out;
}

json::Value ToolRegistry::ToolDebugStep(const json::Value &args)
{
    const json::Value *sidv = args.find("session_id");
    std::string sid = sidv ? sidv->AsString() : std::string();
    auto s = sessions_.GetSession(sid);
    if (!s) return ErrJson("unknown debug session: " + sid);
    if (s->oracle.IsAutoIt())
    {
        json::Value cmd = json::Value::Object();
        cmd.Set("cmd", json::Value::String("step"));
        json::Value reply;
        if (!s->PayloadRpc(cmd, reply, 5000))
            return ErrJson("AutoIt step failed");
        json::Value out = s->SnapshotSummary();
        out.Set("ok", json::Value::Bool(true));
        out.Set("paused", json::Value::Bool(false));
        for (int i = 0; i < 40; ++i)
        {
            json::Value q = json::Value::Object();
            q.Set("cmd", json::Value::String("is_paused"));
            json::Value qr;
            if (s->PayloadRpc(q, qr, 2000) && qr.find("paused") && qr.find("paused")->AsBool(false))
            {
                out.Set("paused", json::Value::Bool(true));
                if (qr.find("line")) out.Set("line", *qr.find("line"));
                break;
            }
            Sleep(50);
        }
        return out;
    }
    if (!s->dbgp || !s->dbgp->IsConnected())
        return ErrJson("debugger is not connected");

    const json::Value *mv = args.find("mode");
    std::string mode = (mv && mv->IsString() && !mv->AsString().empty()) ? mv->AsString() : "over";
    std::string dbgp_cmd = "step_over";
    if (mode == "into" || mode == "step_into") dbgp_cmd = "step_into";
    else if (mode == "out" || mode == "step_out") dbgp_cmd = "step_out";
    else if (mode != "over" && mode != "step_over")
        return ErrJson("invalid step mode: " + mode);

    DWORD wait_ms = 10000;
    if (const json::Value *wv = args.find("wait_ms"))
        if (wv->IsNumber() && wv->AsInt64(10000) > 0)
            wait_ms = (DWORD)wv->AsInt64(10000);

    bool paused = false;
    std::string status, reason, err;
    if (!s->dbgp->Continue(dbgp_cmd, wait_ms, paused, status, reason, err))
        return ErrJson(err);

    json::Value out = s->SnapshotSummary();
    out.Set("ok", json::Value::Bool(true));
    out.Set("paused", json::Value::Bool(paused));
    if (paused && status == "break")
    {
        std::vector<DbgpStackFrame> frames;
        std::string serr;
        if (s->dbgp->GetStack(frames, serr) && !frames.empty())
            out.Set("frame", FrameToJson(frames[0]));
    }
    return out;
}

json::Value ToolRegistry::ToolBreakpointSet(const json::Value &args)
{
    const json::Value *sidv = args.find("session_id");
    std::string sid = sidv ? sidv->AsString() : std::string();
    auto s = sessions_.GetSession(sid);
    if (!s) return ErrJson("unknown debug session: " + sid);
    if (s->oracle.IsAutoIt())
    {
        const json::Value *lv = args.find("line");
        int line = lv ? (int)lv->AsInt64(0) : 0;
        if (line < 1)
            return ErrJson("line must be >= 1");
        json::Value cmd = json::Value::Object();
        cmd.Set("cmd", json::Value::String("bp_set"));
        cmd.Set("line", json::Value::Int(line));
        json::Value reply;
        if (!s->PayloadRpc(cmd, reply, 5000) || !reply.find("ok") || !reply.find("ok")->AsBool(false))
            return ErrJson("AutoIt breakpoint_set failed");
        json::Value out = json::Value::Object();
        out.Set("ok", json::Value::Bool(true));
        out.Set("id", reply.find("id") ? *reply.find("id") : json::Value::Int(0));
        out.Set("type", json::Value::String("line"));
        out.Set("line", json::Value::Int(line));
        out.Set("state", json::Value::String("enabled"));
        return out;
    }
    if (!s->dbgp || !s->dbgp->IsConnected())
        return ErrJson("debugger is not connected");

    const json::Value *tv = args.find("type");
    std::string type = (tv && tv->IsString() && !tv->AsString().empty()) ? tv->AsString() : "line";
    bool enabled = args.find("enabled") ? args.find("enabled")->AsBool(true) : true;
    bool temporary = args.find("temporary") ? args.find("temporary")->AsBool(false) : false;

    int bp_id = 0;
    std::string err;
    if (type == "exception")
    {
        if (!s->dbgp->SetExceptionBreakpoint(temporary, enabled, bp_id, err))
            return ErrJson(err);
    }
    else if (type == "line")
    {
        const json::Value *lv = args.find("line");
        int line = lv ? (int)lv->AsInt64(0) : 0;
        if (line < 1)
            return ErrJson("line must be >= 1");
        std::string file = args.find("file") ? args.find("file")->AsString() : std::string();
        if (file.empty())
            file = enc::WideToUtf8(s->script_path);
        if (!s->dbgp->SetLineBreakpoint(file, line, temporary, enabled, bp_id, err))
            return ErrJson(err);

        std::string cond = args.find("condition") ? args.find("condition")->AsString() : std::string();
        std::string hc = args.find("hit_condition") ? args.find("hit_condition")->AsString() : std::string();
        int64_t hv = args.find("hit_value") ? args.find("hit_value")->AsInt64(0) : 0;
        std::string logmsg = args.find("log_message") ? args.find("log_message")->AsString() : std::string();
        if (!cond.empty() || !hc.empty() || !logmsg.empty())
        {
            json::Value rule = json::Value::Object();
            rule.Set("cmd", json::Value::String("bp_rule_set"));
            rule.Set("id_bp", json::Value::Int(bp_id));
            rule.Set("file", json::Value::String(file));
            rule.Set("line", json::Value::Int(line));
            rule.Set("condition", json::Value::String(cond));
            rule.Set("hitCondition", json::Value::String(hc));
            rule.Set("hitValue", json::Value::Int(hv));
            rule.Set("logMessage", json::Value::String(logmsg));
            json::Value reply;
            s->PayloadRpc(rule, reply, 3000);
        }
    }
    else
    {
        return ErrJson("unsupported breakpoint type: " + type);
    }

    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("id", json::Value::Int(bp_id));
    out.Set("type", json::Value::String(type));
    out.Set("state", json::Value::String(enabled ? "enabled" : "disabled"));
    return out;
}

json::Value ToolRegistry::ToolBreakpointList(const json::Value &args)
{
    const json::Value *sidv = args.find("session_id");
    std::string sid = sidv ? sidv->AsString() : std::string();
    auto s = sessions_.GetSession(sid);
    if (!s) return ErrJson("unknown debug session: " + sid);
    if (s->oracle.IsAutoIt())
    {
        json::Value cmd = json::Value::Object();
        cmd.Set("cmd", json::Value::String("bp_list"));
        json::Value reply;
        if (!s->PayloadRpc(cmd, reply, 5000))
            return ErrJson("AutoIt breakpoint_list failed");
        reply.Set("ok", json::Value::Bool(true));
        return reply;
    }
    if (!s->dbgp || !s->dbgp->IsConnected())
        return ErrJson("debugger is not connected");

    std::vector<DbgpBreakpoint> bps;
    std::string err;
    if (!s->dbgp->ListBreakpoints(bps, err))
        return ErrJson(err);

    json::Value arr = json::Value::Array();
    for (const auto &b : bps)
    {
        json::Value item = json::Value::Object();
        item.Set("id", json::Value::Int(b.id));
        item.Set("type", json::Value::String(b.type));
        item.Set("state", json::Value::String(b.state));
        if (!b.filename.empty()) item.Set("file", json::Value::String(b.filename));
        if (b.lineno > 0) item.Set("line", json::Value::Int(b.lineno));
        arr.Push(std::move(item));
    }
    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("breakpoints", std::move(arr));
    return out;
}

json::Value ToolRegistry::ToolBreakpointRemove(const json::Value &args)
{
    const json::Value *sidv = args.find("session_id");
    std::string sid = sidv ? sidv->AsString() : std::string();
    auto s = sessions_.GetSession(sid);
    if (!s) return ErrJson("unknown debug session: " + sid);
    if (s->oracle.IsAutoIt())
    {
        int id = args.find("id") ? (int)args.find("id")->AsInt64(0) : 0;
        json::Value cmd = json::Value::Object();
        cmd.Set("cmd", json::Value::String("bp_remove"));
        cmd.Set("id_bp", json::Value::Int(id));
        json::Value reply;
        if (!s->PayloadRpc(cmd, reply, 5000))
            return ErrJson("AutoIt breakpoint_remove failed");
        json::Value out = json::Value::Object();
        out.Set("ok", reply.find("ok") ? *reply.find("ok") : json::Value::Bool(true));
        return out;
    }
    if (!s->dbgp || !s->dbgp->IsConnected())
        return ErrJson("debugger is not connected");

    int id = args.find("id") ? (int)args.find("id")->AsInt64(0) : 0;
    std::string err;
    if (!s->dbgp->RemoveBreakpoint(id, err))
        return ErrJson(err);

    json::Value rcmd = json::Value::Object();
    rcmd.Set("cmd", json::Value::String("bp_rule_remove"));
    rcmd.Set("id_bp", json::Value::Int(id));
    json::Value rrep;
    s->PayloadRpc(rcmd, rrep, 2000);

    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("id", json::Value::Int(id));
    return out;
}

json::Value ToolRegistry::ToolBreakpointUpdate(const json::Value &args)
{
    const json::Value *sidv = args.find("session_id");
    std::string sid = sidv ? sidv->AsString() : std::string();
    auto s = sessions_.GetSession(sid);
    if (!s) return ErrJson("unknown debug session: " + sid);
    if (!s->dbgp || !s->dbgp->IsConnected())
        return ErrJson("debugger is not connected");

    int id = args.find("id") ? (int)args.find("id")->AsInt64(0) : 0;
    std::string state = args.find("state") ? args.find("state")->AsString() : std::string();
    int line = args.find("line") ? (int)args.find("line")->AsInt64(0) : 0;
    std::string err;
    if (!s->dbgp->UpdateBreakpoint(id, state, line, err))
        return ErrJson(err);

    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("id", json::Value::Int(id));
    return out;
}

json::Value ToolRegistry::ToolStackGet(const json::Value &args)
{
    const json::Value *sidv = args.find("session_id");
    std::string sid = sidv ? sidv->AsString() : std::string();
    auto s = sessions_.GetSession(sid);
    if (!s) return ErrJson("unknown debug session: " + sid);
    if (!s->dbgp || !s->dbgp->IsConnected())
        return ErrJson("debugger is not connected");

    std::vector<DbgpStackFrame> frames;
    std::string err;
    if (!s->dbgp->GetStack(frames, err))
        return ErrJson(err);

    json::Value arr = json::Value::Array();
    for (const auto &f : frames)
        arr.Push(FrameToJson(f));

    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("frames", std::move(arr));
    return out;
}

json::Value ToolRegistry::ToolVarsGet(const json::Value &args)
{
    const json::Value *sidv = args.find("session_id");
    std::string sid = sidv ? sidv->AsString() : std::string();
    auto s = sessions_.GetSession(sid);
    if (!s) return ErrJson("unknown debug session: " + sid);
    if (!s->dbgp || !s->dbgp->IsConnected())
        return ErrJson("debugger is not connected");

    std::string ctx = args.find("context") ? args.find("context")->AsString() : "local";
    int depth = args.find("depth") ? (int)args.find("depth")->AsInt64(0) : 0;
    std::string name = args.find("name") ? args.find("name")->AsString() : std::string();

    if (!name.empty())
    {
        int ctx_id = (ctx == "global") ? 1 : 0;
        DbgpProperty prop;
        std::string err;
        if (!s->dbgp->GetProperty(name, ctx_id, depth, prop, err))
            return ErrJson(err);
        json::Value out = json::Value::Object();
        out.Set("ok", json::Value::Bool(true));
        out.Set("variable", PropertyToJson(prop));
        return out;
    }

    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    if (ctx == "local" || ctx == "all")
    {
        std::vector<DbgpProperty> locals;
        std::string err;
        if (!s->dbgp->GetContext(0, depth, locals, err))
            return ErrJson(err);
        json::Value arr = json::Value::Array();
        for (const auto &p : locals) arr.Push(PropertyToJson(p));
        out.Set("locals", std::move(arr));
    }
    if (ctx == "global" || ctx == "all")
    {
        std::vector<DbgpProperty> globals;
        std::string err;
        if (!s->dbgp->GetContext(1, depth, globals, err))
            return ErrJson(err);
        json::Value arr = json::Value::Array();
        for (const auto &p : globals) arr.Push(PropertyToJson(p));
        out.Set("globals", std::move(arr));
    }
    return out;
}

json::Value ToolRegistry::ToolVarSet(const json::Value &args)
{
    const json::Value *sidv = args.find("session_id");
    std::string sid = sidv ? sidv->AsString() : std::string();
    auto s = sessions_.GetSession(sid);
    if (!s) return ErrJson("unknown debug session: " + sid);
    if (!s->dbgp || !s->dbgp->IsConnected())
        return ErrJson("debugger is not connected");

    std::string name = args.find("name") ? args.find("name")->AsString() : std::string();
    std::string value = args.find("value") ? args.find("value")->AsString() : std::string();
    std::string type = args.find("type") ? args.find("type")->AsString() : "string";
    if (type.empty()) type = "string";
    std::string ctx = args.find("context") ? args.find("context")->AsString() : "local";
    int ctx_id = (ctx == "global") ? 1 : 0;
    int depth = args.find("depth") ? (int)args.find("depth")->AsInt64(0) : 0;

    std::string err;
    if (!s->dbgp->SetProperty(name, ctx_id, depth, type, value, err))
        return ErrJson(err);

    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("name", json::Value::String(name));
    out.Set("value", json::Value::String(value));
    out.Set("type", json::Value::String(type));
    return out;
}

json::Value ToolRegistry::ToolTraceControl(const json::Value &args)
{
    std::string sid = args.find("session_id") ? args.find("session_id")->AsString() : std::string();
    auto s = sessions_.GetSession(sid);
    if (!s) return ErrJson("unknown debug session: " + sid);

    json::Value cmd = json::Value::Object();
    cmd.Set("cmd", json::Value::String("trace_control"));
    if (const json::Value *v = args.find("enabled")) cmd.Set("enabled", *v);
    if (const json::Value *v = args.find("clear")) cmd.Set("clear", *v);
    if (const json::Value *v = args.find("capacity")) cmd.Set("capacity", *v);
    if (const json::Value *v = args.find("trace_calls")) cmd.Set("traceCalls", *v);
    if (const json::Value *v = args.find("win32_categories")) cmd.Set("win32Categories", *v);
    json::Value reply;
    if (!s->PayloadRpc(cmd, reply, 5000))
        return ErrJson("payload did not answer trace_control");
    return reply;
}

json::Value ToolRegistry::ToolTraceRead(const json::Value &args)
{
    std::string sid = args.find("session_id") ? args.find("session_id")->AsString() : std::string();
    auto s = sessions_.GetSession(sid);
    if (!s) return ErrJson("unknown debug session: " + sid);

    json::Value cmd = json::Value::Object();
    cmd.Set("cmd", json::Value::String("trace_read"));
    if (const json::Value *v = args.find("since_seq")) cmd.Set("sinceSeq", *v);
    if (const json::Value *v = args.find("max_events")) cmd.Set("maxEvents", *v);
    if (const json::Value *v = args.find("file_filter")) cmd.Set("fileFilter", *v);
    if (const json::Value *v = args.find("kind_filter")) cmd.Set("kindFilter", *v);
    json::Value reply;
    if (s->PayloadRpc(cmd, reply, 5000))
        return reply;

    for (int wait_try = 0; wait_try < 25; ++wait_try)
    {
        {
            std::lock_guard<std::mutex> lock(s->mu);
            if (!s->final_trace.IsNull())
                return s->final_trace;
        }
        Sleep(10);
    }
    return ErrJson("payload did not answer trace_read");
}

json::Value ToolRegistry::ToolProfileGet(const json::Value &args)
{
    std::string sid = args.find("session_id") ? args.find("session_id")->AsString() : std::string();
    auto s = sessions_.GetSession(sid);
    if (!s) return ErrJson("unknown debug session: " + sid);

    json::Value cmd = json::Value::Object();
    cmd.Set("cmd", json::Value::String("profile_get"));
    json::Value reply;
    if (s->PayloadRpc(cmd, reply, 5000))
        return reply;

    for (int wait_try = 0; wait_try < 25; ++wait_try)
    {
        {
            std::lock_guard<std::mutex> lock(s->mu);
            if (!s->final_profile.IsNull())
                return s->final_profile;
        }
        Sleep(10);
    }
    return ErrJson("payload did not answer profile_get");
}

json::Value ToolRegistry::ToolDebugAttach(const json::Value &args)
{
    DebugAttachRequest req;
    req.pid = args.find("pid") ? (DWORD)args.find("pid")->AsInt64(0) : 0;
    if (args.find("pause_on_attach"))
        req.pause_on_attach = args.find("pause_on_attach")->AsBool(true);
    if (args.find("trace"))
        req.trace_enabled = args.find("trace")->AsBool(false);
    if (args.find("trace_capacity"))
        req.trace_capacity = (uint32_t)args.find("trace_capacity")->AsInt64(0);
    if (args.find("suppress_dialogs"))
        req.suppress_dialogs = args.find("suppress_dialogs")->AsBool(true);
    if (args.find("render_gui"))
        req.render_gui = args.find("render_gui")->AsBool(true);
    if (args.find("block_hooks"))
        req.block_hooks = args.find("block_hooks")->AsBool(false);

    std::shared_ptr<DebugSession> sess;
    std::string err;
    if (!sessions_.AttachDebug(req, sess, err))
        return ErrJson(err);

    json::Value out = sess->SnapshotSummary();
    out.Set("ok", json::Value::Bool(true));
    out.Set("attached", json::Value::Bool(true));
    out.Set("dbgpConnected", json::Value::Bool(sess->dbgp && sess->dbgp->IsConnected()));
    if (sess->dbgp && sess->dbgp->IsConnected())
    {
        std::vector<DbgpStackFrame> frames;
        std::string serr;
        if (sess->dbgp->GetStack(frames, serr) && !frames.empty())
            out.Set("frame", FrameToJson(frames[0]));
    }
    return out;
}

json::Value ToolRegistry::ToolDebugDetach(const json::Value &args)
{
    std::string sid = args.find("session_id") ? args.find("session_id")->AsString() : std::string();
    json::Value summary;
    std::string err;
    if (!sessions_.DetachSession(sid, summary, err))
        return ErrJson(err);
    summary.Set("ok", json::Value::Bool(true));
    return summary;
}

json::Value ToolRegistry::ToolSymbolsList(const json::Value &args)
{
    std::string sid = args.find("session_id") ? args.find("session_id")->AsString() : std::string();
    auto s = sessions_.GetSession(sid);
    if (!s) return ErrJson("unknown debug session: " + sid);

    json::Value cmd = json::Value::Object();
    cmd.Set("cmd", json::Value::String("symbols_list"));
    json::Value reply;
    if (!s->PayloadRpc(cmd, reply, 5000))
        return ErrJson("payload did not answer symbols_list");

    std::string filter = args.find("filter") ? enc::ToLowerAscii(args.find("filter")->AsString()) : std::string();
    if (!filter.empty())
    {
        auto filter_arr = [&](const char *key) {
            if (const json::Value *arr = reply.find(key))
            {
                if (arr->IsArray())
                {
                    json::Value kept = json::Value::Array();
                    for (const auto &item : arr->items)
                    {
                        const json::Value *nv = item.find("name");
                        if (nv && enc::ToLowerAscii(nv->AsString()).find(filter) != std::string::npos)
                            kept.Push(item);
                    }
                    reply.Set(key, std::move(kept));
                }
            }
        };
        filter_arr("functions");
        filter_arr("globals");
    }
    return reply;
}

json::Value ToolRegistry::ToolRuntimeInspect(const json::Value &args)
{
    std::string sid = args.find("session_id") ? args.find("session_id")->AsString() : std::string();
    auto s = sessions_.GetSession(sid);
    if (!s) return ErrJson("unknown debug session: " + sid);

    json::Value cmd = json::Value::Object();
    cmd.Set("cmd", json::Value::String("runtime_inspect"));
    std::string aspect = args.find("aspect") ? args.find("aspect")->AsString() : "all";
    cmd.Set("aspect", json::Value::String(aspect));
    json::Value reply;
    if (!s->PayloadRpc(cmd, reply, 5000))
        return ErrJson("payload did not answer runtime_inspect");
    return reply;
}

json::Value ToolRegistry::ToolGuiRender(const json::Value &args)
{
    std::string sid = args.find("session_id") ? args.find("session_id")->AsString() : std::string();
    auto s = sessions_.GetSession(sid);
    if (!s) return ErrJson("unknown debug session: " + sid);

    std::string action = args.find("action") ? enc::ToLowerAscii(args.find("action")->AsString()) : "list";
    if (action.empty())
        action = "list";
    if (action != "list" && action != "inspect" && action != "show" && action != "hide" && action != "configure")
        return ErrJson("invalid action '" + action + "': expected list | inspect | show | hide | configure");

    if (s->pipe_srv == INVALID_HANDLE_VALUE)
    {
        if (s->dbgp && s->dbgp->IsConnected())
        {
            std::string dbgp_cmd = "ahk_gui -a " + action;
            if (const json::Value *hv = args.find("hwnd"))
            {
                if (hv->IsNumber())
                    dbgp_cmd += " -h " + std::to_string((unsigned long long)hv->AsInt64(0));
                else if (hv->IsString() && !enc::TrimAscii(hv->AsString()).empty())
                    dbgp_cmd += " -h " + enc::TrimAscii(hv->AsString());
            }
            if (const json::Value *rv = args.find("render_gui"))
                if (rv->IsBool())
                    dbgp_cmd += std::string(" -r ") + (rv->AsBool(false) ? "1" : "0");
            if (const json::Value *sdv = args.find("suppress_dialogs"))
                if (sdv->IsBool())
                    dbgp_cmd += std::string(" -d ") + (sdv->AsBool(true) ? "1" : "0");

            XmlNode resp;
            if (s->dbgp->Command(dbgp_cmd, resp, 5000))
            {
                std::string raw_json = (resp.attr("encoding") == "base64")
                                           ? DbgpServer::Base64Decode(resp.text)
                                           : resp.text;
                json::Value parsed;
                if (json::Parse(raw_json, parsed) && parsed.IsObject() &&
                    parsed.find("ok") && parsed.find("ok")->AsBool(false))
                {
                    parsed.Set("sessionId", json::Value::String(s->id));
                    parsed.Set("interpreter", json::Value::String(s->oracle.name));
                    {
                        std::lock_guard<std::mutex> lock(s->mu);
                        parsed.Set("headless", json::Value::Bool(s->headless));
                        json::Value dlgs = json::Value::Array();
                        dlgs.items = s->dialogs;
                        parsed.Set("dialogs", std::move(dlgs));
                        if (action == "configure")
                        {
                            if (const json::Value *rv = parsed.find("renderGui"))
                                s->render_gui = rv->AsBool(s->render_gui);
                            if (const json::Value *sdv = parsed.find("suppressDialogs"))
                                s->suppress_dialogs = sdv->AsBool(s->suppress_dialogs);
                        }
                    }
                    return parsed;
                }
            }
        }

        json::Value out = json::Value::Object();
        out.Set("ok", json::Value::Bool(true));
        out.Set("sessionId", json::Value::String(s->id));
        out.Set("interpreter", json::Value::String(s->oracle.name));
        out.Set("action", json::Value::String(action));
        {
            std::lock_guard<std::mutex> lock(s->mu);
            out.Set("headless", json::Value::Bool(s->headless));
            out.Set("renderGui", json::Value::Bool(s->render_gui));
            out.Set("suppressDialogs", json::Value::Bool(s->suppress_dialogs));
            json::Value dlgs = json::Value::Array();
            dlgs.items = s->dialogs;
            out.Set("dialogs", std::move(dlgs));
        }
        out.Set("windows", json::Value::Array());
        out.Set("note", json::Value::String("Rust debug session is not paused on DBGp (session exited or running); returning session metadata."));
        return out;
    }

    json::Value cmd = json::Value::Object();
    cmd.Set("cmd", json::Value::String("gui_render"));
    cmd.Set("action", json::Value::String(action));
    if (const json::Value *hv = args.find("hwnd"))
        cmd.Set("hwnd", *hv);
    if (const json::Value *rv = args.find("render_gui"))
        if (rv->IsBool())
            cmd.Set("renderGui", *rv);
    if (const json::Value *sdv = args.find("suppress_dialogs"))
        if (sdv->IsBool())
            cmd.Set("suppressDialogs", *sdv);

    json::Value reply;
    if (!s->PayloadRpc(cmd, reply, 5000))
        return ErrJson("payload did not answer gui_render");

    if (action == "configure")
    {
        std::lock_guard<std::mutex> lock(s->mu);
        if (const json::Value *rv = reply.find("renderGui"))
            s->render_gui = rv->AsBool(s->render_gui);
        if (const json::Value *sdv = reply.find("suppressDialogs"))
            s->suppress_dialogs = sdv->AsBool(s->suppress_dialogs);
    }
    return reply;
}

namespace {
std::wstring AutoItSingleQuote(const std::wstring &s)
{
    std::wstring o = L"'";
    for (wchar_t c : s)
    {
        if (c == L'\'') o += L"''";
        else o += c;
    }
    o += L"'";
    return o;
}
} // namespace

// AutoItX (the automation DLL) embeds only a numeric term parser: expressions that
// need the AutoIt script interpreter (variables, @macros, AutoIt-only builtins) are
// evaluated by a one-shot AutoIt3 run of Execute(). Optional `vars` (name -> value)
// are seeded as script-scope Globals. Returns a Null Value when no AutoIt3 oracle
// is available (the caller then keeps the AutoItX reply as-is).
json::Value ToolRegistry::AutoItxFallbackEval(const std::string &expr, const json::Value *vars)
{
    Oracle oracle;
    std::string err;
    bool have = router_.Resolve("autoit", oracle, err) && oracle.available;
    if (!have)
        have = router_.Resolve("autoit-x86", oracle, err) && oracle.available;
    if (!have)
        return json::Value();

    std::wstring script = L"#NoTrayIcon\r\n";
    if (vars && vars->IsObject())
    {
        for (const auto &kv : vars->members)
        {
            std::string nm = kv.first;
            if (!nm.empty() && nm[0] == '$') nm = nm.substr(1);
            if (nm.empty()) continue;
            bool okname = (isalpha((unsigned char)nm[0]) || nm[0] == '_');
            for (char c : nm)
                if (!(isalnum((unsigned char)c) || c == '_')) okname = false;
            if (!okname) continue;
            const json::Value &v = kv.second;
            std::wstring lit;
            if (v.IsBool()) lit = v.AsBool() ? L"True" : L"False";
            else if (v.IsNumber())
            {
                if (v.is_int)
                    lit = enc::Utf8ToWide(std::to_string(v.AsInt64()));
                else
                {
                    char b[64];
                    snprintf(b, sizeof(b), "%.15g", v.AsDouble());
                    lit = enc::Utf8ToWide(b);
                }
            }
            else if (v.IsString())
                lit = AutoItSingleQuote(enc::Utf8ToWide(v.AsString()));
            else
                continue;
            script += L"Global $" + enc::Utf8ToWide(nm) + L" = " + lit + L"\r\n";
        }
    }
    script += L"Local $__ahkmcp_r = Execute(" + AutoItSingleQuote(enc::Utf8ToWide(expr)) + L")\r\n";
    script += L"If @error Then\r\n";
    script += L"    ConsoleWrite('__AHKMCP_EVAL_ERR__' & @error)\r\n";
    script += L"Else\r\n";
    script += L"    ConsoleWrite('__AHKMCP_EVAL_OK__' & $__ahkmcp_r)\r\n";
    script += L"EndIf\r\n";

    OneShotRequest req;
    req.source = enc::WideToUtf8(script);
    req.timeout_ms = 15000;
    OneShotResult r = sessions_.RunOneShot(oracle, req);
    if (!r.started)
        return json::Value();

    const std::string kOk = "__AHKMCP_EVAL_OK__";
    const std::string kErr = "__AHKMCP_EVAL_ERR__";
    json::Value out = json::Value::Object();
    out.Set("via", json::Value::String("autoit"));
    out.Set("interpreter", json::Value::String(oracle.name));
    if (r.output.rfind(kOk, 0) == 0)
    {
        out.Set("ok", json::Value::Bool(true));
        out.Set("result", json::Value::String(r.output.substr(kOk.size())));
        return out;
    }
    if (r.output.rfind(kErr, 0) == 0)
    {
        out.Set("ok", json::Value::Bool(false));
        out.Set("error", json::Value::String("AutoIt3 expression error (@error=" +
                                             r.output.substr(kErr.size()) + ")"));
        return out;
    }
    std::string emsg = r.error_message;
    if (emsg.empty() && !r.errors.empty()) emsg = r.errors.front();
    if (emsg.empty()) emsg = r.raw_stderr;
    if (emsg.empty()) emsg = "AutoIt3 evaluation failed";
    out.Set("ok", json::Value::Bool(false));
    out.Set("error", json::Value::String(emsg));
    return out;
}

json::Value ToolRegistry::ToolEval(const json::Value &args)
{
    std::string sid = args.find("session_id") ? args.find("session_id")->AsString() : std::string();
    auto s = sessions_.GetSession(sid);
    if (!s) return ErrJson("unknown debug session: " + sid);

    std::string expr = args.find("expr") ? args.find("expr")->AsString() : std::string();
    if (expr.empty())
        return ErrJson("expr must not be empty");

    bool paused_dbgp = false;
    {
        std::lock_guard<std::mutex> lock(s->mu);
        paused_dbgp = (s->state == "paused") && s->dbgp && s->dbgp->IsConnected();
    }

    auto looks_like_var_or_prop = [](const std::string &e) {
        if (e.empty()) return false;
        for (unsigned char c : e)
        {
            if (!(isalnum(c) || c == '_' || c == '.' || c == '[' || c == ']'))
                return false;
        }
        return true;
    };

    if (paused_dbgp && looks_like_var_or_prop(expr))
    {
        bool explicit_ctx = (args.find("context") != nullptr);
        std::string ctx = explicit_ctx ? args.find("context")->AsString() : "local";
        int depth = args.find("depth") ? (int)args.find("depth")->AsInt64(0) : 0;
        int ctx_id = (ctx == "global") ? 1 : 0;
        DbgpProperty prop;
        std::string perr;
        bool ok = s->dbgp->GetProperty(expr, ctx_id, depth, prop, perr);
        if (!ok && !explicit_ctx && ctx_id == 0)
            ok = s->dbgp->GetProperty(expr, 1, depth, prop, perr);
        if (ok)
        {
            json::Value out = json::Value::Object();
            out.Set("ok", json::Value::Bool(true));
            out.Set("expr", json::Value::String(expr));
            out.Set("type", json::Value::String(prop.type));
            if (prop.type == "Integer")
                out.Set("value", json::Value::Int((int64_t)strtoll(prop.value.c_str(), nullptr, 0)));
            else if (prop.type == "Float")
                out.Set("value", json::Value::Double(strtod(prop.value.c_str(), nullptr)));
            else
                out.Set("value", json::Value::String(prop.value));
            out.Set("property", PropertyToJson(prop));
            return out;
        }
    }

    json::Value cmd = json::Value::Object();
    cmd.Set("cmd", json::Value::String("eval"));
    cmd.Set("expr", json::Value::String(expr));
    cmd.Set("defer", json::Value::Bool(paused_dbgp));

    json::Value reply;
    if (!s->PayloadRpc(cmd, reply, 5000))
        return ErrJson("payload did not answer eval");

    if (s->oracle.IsAutoItX() && reply.find("ok") && !reply.find("ok")->AsBool(true) &&
        reply.find("fallback") && reply.find("fallback")->AsBool(false))
    {
        json::Value fb = AutoItxFallbackEval(expr, args.find("vars"));
        if (!fb.IsNull())
            return fb;
    }

    if (paused_dbgp && reply.find("deferred") && reply.find("deferred")->AsBool(false))
    {
        int64_t ticket = reply.find("ticket") ? reply.find("ticket")->AsInt64(0) : 0;
        XmlNode st_resp;
        s->dbgp->Command("status", st_resp, 4000);
        json::Value col = json::Value::Object();
        col.Set("cmd", json::Value::String("safepoint_collect"));
        col.Set("ticket", json::Value::Int(ticket));
        if (!s->PayloadRpc(col, reply, 5000))
            return ErrJson("payload did not answer safepoint_collect for eval");
    }
    return reply;
}

json::Value ToolRegistry::ToolAutoItX(const json::Value &args)
{
    std::string sid = args.find("session_id") ? args.find("session_id")->AsString() : std::string();
    auto s = sessions_.GetSession(sid);
    if (!s) return ErrJson("unknown debug session: " + sid);
    if (!s->oracle.IsAutoItX())
        return ErrJson("session is not an AutoItX automation session");

    std::string func = args.find("func") ? args.find("func")->AsString() : std::string();
    json::Value cmd = json::Value::Object();
    if (func.empty())
    {
        cmd.Set("cmd", json::Value::String("autoitx_list"));
    }
    else
    {
        cmd.Set("cmd", json::Value::String("autoitx_call"));
        cmd.Set("func", json::Value::String(func));
        json::Value arr = json::Value::Array();
        if (const json::Value *av = args.find("args"))
            if (av->IsArray())
                arr = *av;
        cmd.Set("args", std::move(arr));
    }

    json::Value reply;
    if (!s->PayloadRpc(cmd, reply, 15000))
        return ErrJson("AutoItX payload did not answer");
    return reply;
}

json::Value ToolRegistry::ToolCall(const json::Value &args)
{
    std::string sid = args.find("session_id") ? args.find("session_id")->AsString() : std::string();
    auto s = sessions_.GetSession(sid);
    if (!s) return ErrJson("unknown debug session: " + sid);

    std::string func = args.find("func") ? args.find("func")->AsString() : std::string();
    if (func.empty())
        return ErrJson("func must not be empty");

    bool paused_dbgp = false;
    {
        std::lock_guard<std::mutex> lock(s->mu);
        paused_dbgp = (s->state == "paused") && s->dbgp && s->dbgp->IsConnected();
    }

    json::Value cmd = json::Value::Object();
    cmd.Set("cmd", json::Value::String("call"));
    cmd.Set("func", json::Value::String(func));
    if (const json::Value *av = args.find("args"))
        cmd.Set("args", *av);
    cmd.Set("defer", json::Value::Bool(paused_dbgp));

    json::Value reply;
    if (!s->PayloadRpc(cmd, reply, 5000))
        return ErrJson("payload did not answer call");

    if (paused_dbgp && reply.find("deferred") && reply.find("deferred")->AsBool(false))
    {
        int64_t ticket = reply.find("ticket") ? reply.find("ticket")->AsInt64(0) : 0;
        XmlNode st_resp;
        s->dbgp->Command("status", st_resp, 4000);
        json::Value col = json::Value::Object();
        col.Set("cmd", json::Value::String("safepoint_collect"));
        col.Set("ticket", json::Value::Int(ticket));
        if (!s->PayloadRpc(col, reply, 5000))
            return ErrJson("payload did not answer safepoint_collect for call");
    }
    return reply;
}

json::Value ToolRegistry::ToolWatchpointSet(const json::Value &args)
{
    std::string sid = args.find("session_id") ? args.find("session_id")->AsString() : std::string();
    auto s = sessions_.GetSession(sid);
    if (!s) return ErrJson("unknown debug session: " + sid);

    json::Value cmd = json::Value::Object();
    cmd.Set("cmd", json::Value::String("watchpoint_set"));
    if (const json::Value *v = args.find("var")) cmd.Set("var", *v);
    if (const json::Value *v = args.find("address")) cmd.Set("address", *v);
    if (const json::Value *v = args.find("size")) cmd.Set("size", *v);
    if (const json::Value *v = args.find("mode")) cmd.Set("mode", *v);
    if (const json::Value *v = args.find("pause_on_hit")) cmd.Set("pauseOnHit", *v);

    json::Value reply;
    if (!s->PayloadRpc(cmd, reply, 5000))
        return ErrJson("payload did not answer watchpoint_set");
    return reply;
}

json::Value ToolRegistry::ToolWatchpointRemove(const json::Value &args)
{
    std::string sid = args.find("session_id") ? args.find("session_id")->AsString() : std::string();
    auto s = sessions_.GetSession(sid);
    if (!s) return ErrJson("unknown debug session: " + sid);

    json::Value cmd = json::Value::Object();
    cmd.Set("cmd", json::Value::String("watchpoint_remove"));
    if (const json::Value *v = args.find("slot")) cmd.Set("slot", *v);

    json::Value reply;
    if (!s->PayloadRpc(cmd, reply, 5000))
        return ErrJson("payload did not answer watchpoint_remove");
    return reply;
}

json::Value ToolRegistry::ToolDiffTrace(const json::Value &args)
{
    std::string ia = args.find("interp_a") ? args.find("interp_a")->AsString() : std::string();
    std::string ib = args.find("interp_b") ? args.find("interp_b")->AsString() : std::string();

    std::string rust_da, rust_db;
    bool a_is_rust = RustAhkClient::ParseRustOracleName(ia, rust_da);
    bool b_is_rust = RustAhkClient::ParseRustOracleName(ib, rust_db);

    Oracle oa, ob;
    std::string err;
    if (!a_is_rust && !router_.Resolve(ia, oa, err)) return ErrJson(err);
    if (!b_is_rust && !router_.Resolve(ib, ob, err)) return ErrJson(err);
    if ((a_is_rust || b_is_rust) && !rust_ahk_)
        return ErrJson("RustAhkClient not initialized");

    OneShotRequest req;
    req.is_check = false;
    req.trace = true;
    if (const json::Value *v = args.find("source")) req.source = v->AsString();
    if (const json::Value *v = args.find("file")) req.file = v->AsString();
    if (const json::Value *av = args.find("args"))
    {
        if (av->IsArray())
            for (const auto &it : av->items)
                if (it.IsString()) req.args.push_back(it.AsString());
    }
    if (const json::Value *v = args.find("timeout_ms"))
        req.timeout_ms = (DWORD)v->AsInt64(15000);
    else
        req.timeout_ms = 15000;
    if (const json::Value *v = args.find("trace_capacity"))
        req.trace_capacity = (uint32_t)v->AsInt64(0);
    req.win32_categories_mask = ParseWin32MaskArg(args.find("win32_categories"));

    std::string inline_src = req.source;
    if ((a_is_rust || b_is_rust) && inline_src.empty() && !req.file.empty() &&
        !ReadFileUtf8ForInline(req.file, inline_src))
    {
        return ErrJson("could not read file for Rust ahk diff: " + req.file);
    }

    auto run_rust_side = [&](const std::string &name, const std::string &dialect, json::Value &out_trace) {
        json::Value r = rust_ahk_->Run(inline_src, dialect, req.args, true, req.trace_capacity);
        json::Value s = json::Value::Object();
        s.Set("interpreter", json::Value::String(name));
        bool ok = r.find("ok") ? r.find("ok")->AsBool(false) : false;
        s.Set("started", json::Value::Bool(true));
        s.Set("ok", json::Value::Bool(ok));
        std::string out_text;
        if (const json::Value *cv = r.find("console"); cv && cv->IsString())
        {
            out_text = cv->AsString();
        }
        else if (const json::Value *ov = r.find("output"))
        {
            if (ov->IsString())
                out_text = ov->AsString();
            else if (ov->IsArray())
            {
                for (const auto &el : ov->items)
                    if (el.IsString()) out_text += el.AsString();
            }
        }
        s.Set("output", json::Value::String(out_text));
        s.Set("died", json::Value::Bool(false));
        s.Set("hung", json::Value::Bool(false));
        if (const json::Value *ev = r.find("error"))
        {
            if (ev->IsString() && !ev->AsString().empty())
                s.Set("error", *ev);
        }
        if (const json::Value *tr = r.find("trace"))
        {
            out_trace = *tr;
            if (const json::Value *evs = tr->find("events"))
                s.Set("eventCount", json::Value::Int((int64_t)evs->items.size()));
        }
        if (const json::Value *pr = r.find("profile"))
        {
            if (const json::Value *te = pr->find("totalLineExecutions"))
                s.Set("totalLineExecutions", *te);
        }
        if (const json::Value *st = r.find("steps"))
            s.Set("steps", *st);
        return s;
    };

    auto summarize_vanilla = [](const Oracle &o, const OneShotResult &r) {
        json::Value s = json::Value::Object();
        s.Set("interpreter", json::Value::String(o.name));
        s.Set("started", json::Value::Bool(r.started));
        s.Set("ok", json::Value::Bool(r.started && !r.died && !r.hung && r.errors.empty()));
        s.Set("output", json::Value::String(r.output));
        s.Set("exitCode", json::Value::Int((int64_t)(int)r.exit_code));
        s.Set("died", json::Value::Bool(r.died));
        s.Set("hung", json::Value::Bool(r.hung));
        if (!r.errors.empty()) s.Set("error", json::Value::String(r.errors[0]));
        if (const json::Value *evs = r.trace.find("events"))
            s.Set("eventCount", json::Value::Int((int64_t)evs->items.size()));
        if (const json::Value *te = r.profile.find("totalLineExecutions"))
            s.Set("totalLineExecutions", *te);
        return s;
    };

    auto extract_line_events = [](const json::Value &trace_obj) {
        std::vector<json::Value> lines;
        if (const json::Value *evs = trace_obj.find("events"))
        {
            if (evs->IsArray())
            {
                for (const auto &ev : evs->items)
                {
                    const json::Value *kv = ev.find("kind");
                    if (!kv || kv->AsString() == "line")
                        lines.push_back(ev);
                }
            }
        }
        return lines;
    };

    if (a_is_rust || b_is_rust)
    {
        json::Value tr_a = json::Value::Null();
        json::Value tr_b = json::Value::Null();
        json::Value sa, sb;
        if (a_is_rust)
        {
            sa = run_rust_side(ia, rust_da, tr_a);
        }
        else
        {
            OneShotResult ra = sessions_.RunOneShot(oa, req);
            tr_a = ra.trace;
            sa = summarize_vanilla(oa, ra);
        }
        if (b_is_rust)
        {
            sb = run_rust_side(ib, rust_db, tr_b);
        }
        else
        {
            OneShotResult rb = sessions_.RunOneShot(ob, req);
            tr_b = rb.trace;
            sb = summarize_vanilla(ob, rb);
        }

        std::vector<json::Value> la_evs = extract_line_events(tr_a);
        std::vector<json::Value> lb_evs = extract_line_events(tr_b);
        size_t na = la_evs.size(), nb = lb_evs.size();
        size_t nmin = na < nb ? na : nb;
        bool trace_div = false;
        size_t div_idx = 0;
        json::Value step_a = json::Value::Null();
        json::Value step_b = json::Value::Null();
        if (na > 0 && nb > 0)
        {
            for (size_t i = 0; i < nmin; ++i)
            {
                int64_t la = la_evs[i].find("line") ? la_evs[i].find("line")->AsInt64(0) : 0;
                int64_t lb = lb_evs[i].find("line") ? lb_evs[i].find("line")->AsInt64(0) : 0;
                if (la != lb)
                {
                    trace_div = true;
                    div_idx = i;
                    step_a = la_evs[i];
                    step_b = lb_evs[i];
                    break;
                }
            }
            if (!trace_div && na != nb)
            {
                trace_div = true;
                div_idx = nmin;
                if (nmin < na) step_a = la_evs[nmin];
                if (nmin < nb) step_b = lb_evs[nmin];
            }
        }

        bool eq_out = (sa.find("output")->AsString() == sb.find("output")->AsString());
        std::string ea = sa.find("error") ? sa.find("error")->AsString() : std::string();
        std::string eb = sb.find("error") ? sb.find("error")->AsString() : std::string();
        bool eq_exit = ((sa.find("ok")->AsBool(false) == sb.find("ok")->AsBool(false)) &&
                        (ea.empty() == eb.empty()));
        json::Value div = json::Value::Object();
        div.Set("diverged", json::Value::Bool(trace_div || !eq_out || !eq_exit));
        div.Set("traceDiverged", json::Value::Bool(trace_div));
        div.Set("index", json::Value::Int((int64_t)div_idx));
        if (trace_div)
            div.Set("firstDivergentEventIndex", json::Value::Int((int64_t)div_idx));
        if (!step_a.IsNull()) div.Set("stepA", step_a);
        if (!step_b.IsNull()) div.Set("stepB", step_b);

        json::Value out = json::Value::Object();
        out.Set("ok", json::Value::Bool(true));
        out.Set("equivalentOutput", json::Value::Bool(eq_out));
        out.Set("equivalentOutcome", json::Value::Bool(eq_exit));
        out.Set("divergence", std::move(div));
        out.Set("sideA", std::move(sa));
        out.Set("sideB", std::move(sb));
        return out;
    }

    OneShotResult ra = sessions_.RunOneShot(oa, req);
    OneShotResult rb = sessions_.RunOneShot(ob, req);

    const json::Value *evs_a = ra.trace.find("events");
    const json::Value *evs_b = rb.trace.find("events");
    size_t na = (evs_a && evs_a->IsArray()) ? evs_a->items.size() : 0;
    size_t nb = (evs_b && evs_b->IsArray()) ? evs_b->items.size() : 0;
    size_t nmin = na < nb ? na : nb;

    bool diverged = false;
    size_t div_idx = 0;
    json::Value step_a = json::Value::Null();
    json::Value step_b = json::Value::Null();
    for (size_t i = 0; i < nmin; ++i)
    {
        const json::Value &ea = evs_a->items[i];
        const json::Value &eb = evs_b->items[i];
        int64_t la = ea.find("line") ? ea.find("line")->AsInt64(0) : 0;
        int64_t lb = eb.find("line") ? eb.find("line")->AsInt64(0) : 0;
        int64_t fa = ea.find("fileIndex") ? ea.find("fileIndex")->AsInt64(0) : 0;
        int64_t fb = eb.find("fileIndex") ? eb.find("fileIndex")->AsInt64(0) : 0;
        if (la != lb || fa != fb)
        {
            diverged = true;
            div_idx = i;
            step_a = ea;
            step_b = eb;
            break;
        }
    }
    if (!diverged && na != nb)
    {
        diverged = true;
        div_idx = nmin;
        if (nmin < na) step_a = evs_a->items[nmin];
        if (nmin < nb) step_b = evs_b->items[nmin];
    }

    bool eq_out = (ra.output == rb.output);
    bool eq_exit = (ra.exit_code == rb.exit_code && ra.died == rb.died && ra.errors == rb.errors);

    json::Value div = json::Value::Object();
    div.Set("diverged", json::Value::Bool(diverged || !eq_out || !eq_exit));
    div.Set("traceDiverged", json::Value::Bool(diverged));
    div.Set("index", json::Value::Int((int64_t)div_idx));
    if (!step_a.IsNull()) div.Set("stepA", step_a);
    if (!step_b.IsNull()) div.Set("stepB", step_b);

    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("equivalentOutput", json::Value::Bool(eq_out));
    out.Set("equivalentOutcome", json::Value::Bool(eq_exit));
    out.Set("divergence", std::move(div));
    out.Set("sideA", summarize_vanilla(oa, ra));
    out.Set("sideB", summarize_vanilla(ob, rb));
    return out;
}

json::Value ToolRegistry::ToolMemoryRead(const json::Value &args)
{
    std::string sid = args.find("session_id") ? args.find("session_id")->AsString() : std::string();
    auto s = sessions_.GetSession(sid);
    if (!s) return ErrJson("unknown debug session: " + sid);

    json::Value cmd = json::Value::Object();
    cmd.Set("cmd", json::Value::String("memory_read"));
    if (const json::Value *v = args.find("address")) cmd.Set("address", *v);
    if (const json::Value *v = args.find("size")) cmd.Set("size", *v);
    if (const json::Value *v = args.find("format")) cmd.Set("format", *v);
    json::Value reply;
    if (!s->PayloadRpc(cmd, reply, 5000))
        return ErrJson("payload did not answer memory_read");
    return reply;
}

namespace {

struct ParsedHotkeyBinding {
    std::string file;
    int line = 0;
    std::string raw;
    std::string norm_combo;
    std::string base_key;
    std::string mods;
    std::string context = "global";
    std::string kind = "static"; // static | dynamic
    bool has_hook_prefix = false;
    bool use_hook = false;
    bool passthrough = false;
    bool wildcard = false;
    bool is_up = false;
    bool suspend_exempt = false;
};

std::string CanonicalizeModifiersAndKey(const std::string &raw_lhs,
                                        std::string &out_mods,
                                        std::string &out_base,
                                        bool &out_hook_prefix,
                                        bool &out_passthrough,
                                        bool &out_wildcard,
                                        bool &out_up)
{
    std::string s = enc::TrimAscii(raw_lhs);
    out_hook_prefix = false;
    out_passthrough = false;
    out_wildcard = false;
    out_up = false;

    std::string low = enc::ToLowerAscii(s);
    if (low.size() > 3 && low.rfind(" up") == low.size() - 3 &&
        (low.size() < 5 || low.rfind(" & up") != low.size() - 5))
    {
        out_up = true;
        s = enc::TrimAscii(s.substr(0, s.size() - 3));
        low = enc::ToLowerAscii(s);
    }

    bool m_ctrl = false, m_alt = false, m_shift = false, m_win = false;
    bool m_lctrl = false, m_rctrl = false, m_lalt = false, m_ralt = false;
    bool m_lshift = false, m_rshift = false, m_lwin = false, m_rwin = false;

    size_t i = 0;
    while (i + 1 < s.size())
    {
        char c = s[i];
        char next = s[i + 1];
        if (c == '$') { out_hook_prefix = true; ++i; continue; }
        if (c == '~') { out_passthrough = true; ++i; continue; }
        if (c == '*') { out_wildcard = true; ++i; continue; }
        if (c == '<' || c == '>')
        {
            bool is_left = (c == '<');
            if (next == '^') { if (is_left) m_lctrl = true; else m_rctrl = true; i += 2; continue; }
            if (next == '!') { if (is_left) m_lalt = true; else m_ralt = true; i += 2; continue; }
            if (next == '+') { if (is_left) m_lshift = true; else m_rshift = true; i += 2; continue; }
            if (next == '#') { if (is_left) m_lwin = true; else m_rwin = true; i += 2; continue; }
        }
        if (c == '^') { m_ctrl = true; ++i; continue; }
        if (c == '!') { m_alt = true; ++i; continue; }
        if (c == '+') { m_shift = true; ++i; continue; }
        if (c == '#') { m_win = true; ++i; continue; }
        break;
    }

    out_base = enc::ToLowerAscii(enc::TrimAscii(s.substr(i)));
    if (out_base == "return") out_base = "enter";
    else if (out_base == "esc") out_base = "escape";
    else if (out_base == "bs") out_base = "backspace";
    else if (out_base == "del") out_base = "delete";
    else if (out_base == "ins") out_base = "insert";

    out_mods.clear();
    if (m_ctrl) out_mods += "^";
    if (m_lctrl) out_mods += "<^";
    if (m_rctrl) out_mods += ">^";
    if (m_alt) out_mods += "!";
    if (m_lalt) out_mods += "<!";
    if (m_ralt) out_mods += ">!";
    if (m_shift) out_mods += "+";
    if (m_lshift) out_mods += "<+";
    if (m_rshift) out_mods += ">+";
    if (m_win) out_mods += "#";
    if (m_lwin) out_mods += "<#";
    if (m_rwin) out_mods += ">#";

    return out_mods + out_base + (out_up ? " up" : "");
}

std::string StripLineComment(const std::string &line, bool &in_block_comment)
{
    std::string out;
    bool in_quote = false;
    char quote_ch = 0;
    size_t first_non_ws = line.find_first_not_of(" \t");
    for (size_t i = 0; i < line.size(); ++i)
    {
        if (in_block_comment)
        {
            if (line[i] == '*' && i + 1 < line.size() && line[i + 1] == '/')
            {
                in_block_comment = false;
                ++i;
            }
            continue;
        }
        if (!in_quote && first_non_ws != std::string::npos && i == first_non_ws &&
            line[i] == '/' && i + 1 < line.size() && line[i + 1] == '*')
        {
            in_block_comment = true;
            ++i;
            continue;
        }
        if (in_quote && line[i] == '`' && i + 1 < line.size())
        {
            out.push_back(line[i]);
            out.push_back(line[i + 1]);
            ++i;
            continue;
        }
        if (!in_quote && (line[i] == '"' || line[i] == '\''))
        {
            in_quote = true;
            quote_ch = line[i];
            out.push_back(line[i]);
            continue;
        }
        if (in_quote && line[i] == quote_ch)
        {
            in_quote = false;
            out.push_back(line[i]);
            continue;
        }
        if (!in_quote && line[i] == ';' && (i == 0 || line[i - 1] == ' ' || line[i - 1] == '\t'))
            break;
        out.push_back(line[i]);
    }
    return enc::TrimAscii(out);
}

int CountOutsideStringBraces(const std::string &line, int &brace_depth)
{
    bool in_quote = false;
    char quote_ch = 0;
    for (size_t i = 0; i < line.size(); ++i)
    {
        if (in_quote && line[i] == '`' && i + 1 < line.size())
        {
            ++i;
            continue;
        }
        if (!in_quote && (line[i] == '"' || line[i] == '\''))
        {
            in_quote = true;
            quote_ch = line[i];
            continue;
        }
        if (in_quote && line[i] == quote_ch)
        {
            in_quote = false;
            continue;
        }
        if (!in_quote)
        {
            if (line[i] == '{') ++brace_depth;
            else if (line[i] == '}' && brace_depth > 0) --brace_depth;
        }
    }
    return brace_depth;
}

bool IsLikelyRemapRhs(const std::string &rhs)
{
    std::string r = enc::TrimAscii(rhs);
    if (r.empty() || r.find('(') != std::string::npos || r.find('=') != std::string::npos ||
        r.find('{') != std::string::npos || r.find('"') != std::string::npos || r.find('\'') != std::string::npos)
        return false;
    std::string low = enc::ToLowerAscii(r);
    if (low == "return" || low == "exit" || low == "exitapp" || low == "reload" || low == "suspend")
        return false;
    // Key remaps are single key/modifier tokens (no spaces) on the right of ::
    return r.find_first_of(" \t") == std::string::npos;
}

bool IsWildcardModifierShadow(const std::string &wild_mods, const std::string &other_mods)
{
    if (wild_mods.empty())
        return true;
    // Check if every modifier required by wildcard is also present in other_mods
    for (size_t i = 0; i < wild_mods.size(); ++i)
    {
        char m = wild_mods[i];
        if ((m == '<' || m == '>') && i + 1 < wild_mods.size())
        {
            std::string tok = wild_mods.substr(i, 2);
            if (other_mods.find(tok) == std::string::npos)
                return false;
            ++i;
            continue;
        }
        if (other_mods.find(m) == std::string::npos)
            return false;
    }
    return true;
}

void ParseScriptForHotkeys(const std::string &src, const std::string &label,
                          std::vector<ParsedHotkeyBinding> &out_bindings,
                          bool &out_explicit_keybd_hook)
{
    bool in_block = false;
    std::string cur_hotif = "global";
    std::string runtime_hotif = "global";
    bool cur_use_hook = false;
    bool cur_suspend_exempt = false;
    int brace_depth = 0;

    size_t pos = 0;
    int line_no = 0;
    while (pos <= src.size())
    {
        size_t nl = src.find('\n', pos);
        std::string raw_line = (nl == std::string::npos) ? src.substr(pos) : src.substr(pos, nl - pos);
        if (!raw_line.empty() && raw_line.back() == '\r')
            raw_line.pop_back();
        ++line_no;

        std::string line = StripLineComment(raw_line, in_block);
        if (!line.empty())
        {
            std::string low = enc::ToLowerAscii(line);

            if (low.rfind("#installkeybdhook", 0) == 0 || low.find("installkeybdhook(") != std::string::npos)
                out_explicit_keybd_hook = true;

            if (low.rfind("#hotif", 0) == 0 || low.rfind("#ifwinactive", 0) == 0 ||
                low.rfind("#ifwinnotactive", 0) == 0 || low.rfind("#ifwinexist", 0) == 0 ||
                low.rfind("#ifwinnotexist", 0) == 0 || low == "#if" || low.rfind("#if ", 0) == 0 ||
                low.rfind("#if\t", 0) == 0 || low.rfind("#if,", 0) == 0)
            {
                size_t sp = line.find_first_of(" \t,");
                std::string dir = (sp == std::string::npos) ? low : low.substr(0, sp);
                std::string cond = (sp == std::string::npos) ? std::string() : enc::TrimAscii(line.substr(sp + 1));
                if (cond.empty() && (dir == "#hotif" || dir == "#if" || dir == "#ifwinactive"))
                    cur_hotif = "global";
                else
                    cur_hotif = (dir == "#hotif" || dir == "#if") ? (cond.empty() ? "global" : cond)
                                                                  : (dir + (cond.empty() ? "" : (" " + cond)));
            }
            else if (low.rfind("#usehook", 0) == 0)
            {
                size_t sp = line.find_first_of(" \t,");
                std::string arg = (sp == std::string::npos) ? std::string() : enc::ToLowerAscii(enc::TrimAscii(line.substr(sp + 1)));
                if (arg.empty() || arg == "true" || arg == "on" || arg == "1")
                    cur_use_hook = true;
                else if (arg == "false" || arg == "off" || arg == "0")
                    cur_use_hook = false;
            }
            else if (low.rfind("#suspendexempt", 0) == 0)
            {
                size_t sp = line.find_first_of(" \t,");
                std::string arg = (sp == std::string::npos) ? std::string() : enc::ToLowerAscii(enc::TrimAscii(line.substr(sp + 1)));
                cur_suspend_exempt = (arg.empty() || arg == "true" || arg == "on" || arg == "1");
            }
            else if (low.rfind("hotif(", 0) == 0 || low.rfind("hotif,", 0) == 0)
            {
                size_t op_p = line.find_first_of("(,");
                std::string arg = (op_p != std::string::npos) ? enc::TrimAscii(line.substr(op_p + 1)) : std::string();
                if (!arg.empty() && arg.back() == ')') arg.pop_back();
                arg = enc::TrimAscii(arg);
                if (arg.empty() || arg == "\"\"" || arg == "''")
                    runtime_hotif = "global";
                else
                    runtime_hotif = arg;
            }
            else if (brace_depth == 0)
            {
                // Static hotkey label `<lhs>::[body]` or remap `<lhs>::<rhs>` (not hotstring `::...::` and not `:=`)
                size_t dcol = line.find("::");
                if (dcol != std::string::npos && dcol > 0 && line[0] != ':')
                {
                    std::string raw_before = line.substr(0, dcol);
                    std::string lhs = enc::TrimAscii(raw_before);
                    std::string rhs = line.substr(dcol + 2);
                    std::string low_lhs = enc::ToLowerAscii(lhs);
                    bool ws_before_col = !raw_before.empty() && (raw_before.back() == ' ' || raw_before.back() == '\t');
                    bool bad_lhs = ws_before_col || lhs.empty() || lhs.find('=') != std::string::npos ||
                                   lhs.find('(') != std::string::npos || lhs.find('"') != std::string::npos;
                    if (!bad_lhs && (lhs.find(' ') == std::string::npos ||
                                     lhs.find(" & ") != std::string::npos ||
                                     (low_lhs.size() > 3 && low_lhs.rfind(" up") == low_lhs.size() - 3)))
                    {
                        bool is_remap = IsLikelyRemapRhs(rhs);
                        ParsedHotkeyBinding b;
                        b.file = label;
                        b.line = line_no;
                        b.raw = lhs;
                        b.context = cur_hotif;
                        b.kind = is_remap ? "remap" : "static";
                        b.suspend_exempt = cur_suspend_exempt;
                        std::string canon_lhs = (is_remap && lhs[0] != '*') ? ("*" + lhs) : lhs;
                        b.norm_combo = CanonicalizeModifiersAndKey(canon_lhs, b.mods, b.base_key,
                                                                   b.has_hook_prefix, b.passthrough, b.wildcard, b.is_up);
                        b.use_hook = cur_use_hook || is_remap || b.has_hook_prefix || b.passthrough || b.wildcard ||
                                     (cur_hotif != "global") || (lhs.find(" & ") != std::string::npos);
                        out_bindings.push_back(b);
                        if (is_remap && !b.is_up)
                        {
                            ParsedHotkeyBinding bup = b;
                            bup.is_up = true;
                            bup.norm_combo += " up";
                            out_bindings.push_back(std::move(bup));
                        }
                    }
                }
            }

            // Dynamic Hotkey("combo", callback, options?) or v1 `Hotkey, combo, label`
            size_t hkp = low.find("hotkey(");
            if (hkp != std::string::npos)
            {
                bool word_ok = (hkp == 0 || (!isalnum((unsigned char)low[hkp - 1]) && low[hkp - 1] != '_'));
                if (word_ok)
                {
                    std::string after = enc::TrimAscii(line.substr(hkp + 7));
                    if (!after.empty() && (after[0] == '"' || after[0] == '\''))
                    {
                        char qch = after[0];
                        size_t q2 = after.find(qch, 1);
                        if (q2 != std::string::npos && q2 > 1)
                        {
                            std::string lhs = enc::TrimAscii(after.substr(1, q2 - 1));
                            std::string low_lhs = enc::ToLowerAscii(lhs);
                            std::string rest_args = after.substr(q2 + 1);
                            bool is_disable = (enc::ToLowerAscii(rest_args).find("\"off\"") != std::string::npos ||
                                               enc::ToLowerAscii(rest_args).find("'off'") != std::string::npos);
                            if (!lhs.empty() && !is_disable &&
                                low_lhs != "if" && low_lhs.rfind("ifwin", 0) != 0)
                            {
                                ParsedHotkeyBinding b;
                                b.file = label;
                                b.line = line_no;
                                b.raw = lhs;
                                b.context = (runtime_hotif != "global") ? runtime_hotif : cur_hotif;
                                b.kind = "dynamic";
                                b.suspend_exempt = cur_suspend_exempt;
                                b.norm_combo = CanonicalizeModifiersAndKey(lhs, b.mods, b.base_key,
                                                                           b.has_hook_prefix, b.passthrough, b.wildcard, b.is_up);
                                b.use_hook = cur_use_hook || b.has_hook_prefix || b.passthrough || b.wildcard ||
                                             (b.context != "global");
                                out_bindings.push_back(std::move(b));
                            }
                        }
                    }
                }
            }
            else if (low.rfind("hotkey,", 0) == 0 || low.rfind("hotkey ", 0) == 0)
            {
                size_t comma = line.find(',');
                if (comma != std::string::npos)
                {
                    std::string rest = line.substr(comma + 1);
                    size_t comma2 = rest.find(',');
                    std::string lhs = enc::TrimAscii(comma2 == std::string::npos ? rest : rest.substr(0, comma2));
                    std::string target_lbl = comma2 == std::string::npos ? std::string() : enc::ToLowerAscii(enc::TrimAscii(rest.substr(comma2 + 1)));
                    std::string low_lhs = enc::ToLowerAscii(lhs);
                    if (!lhs.empty() && low_lhs != "if" && low_lhs.rfind("ifwin", 0) != 0 &&
                        target_lbl != "off" && target_lbl != "toggle")
                    {
                        ParsedHotkeyBinding b;
                        b.file = label;
                        b.line = line_no;
                        b.raw = lhs;
                        b.context = (runtime_hotif != "global") ? runtime_hotif : cur_hotif;
                        b.kind = "dynamic";
                        b.suspend_exempt = cur_suspend_exempt;
                        b.norm_combo = CanonicalizeModifiersAndKey(lhs, b.mods, b.base_key,
                                                                   b.has_hook_prefix, b.passthrough, b.wildcard, b.is_up);
                        b.use_hook = cur_use_hook || b.has_hook_prefix || b.passthrough || b.wildcard ||
                                     (b.context != "global");
                        out_bindings.push_back(std::move(b));
                    }
                }
            }

            CountOutsideStringBraces(line, brace_depth);
        }

        if (nl == std::string::npos)
            break;
        pos = nl + 1;
    }
}

json::Value AnalyzeScriptHotkeyConflicts(const std::vector<std::pair<std::string, std::string>> &sources)
{
    std::vector<ParsedHotkeyBinding> bindings;
    bool explicit_hook = false;
    for (const auto &kv : sources)
        ParseScriptForHotkeys(kv.second, kv.first, bindings, explicit_hook);

    json::Value bind_arr = json::Value::Array();
    for (const auto &b : bindings)
    {
        json::Value o = json::Value::Object();
        o.Set("file", json::Value::String(b.file));
        o.Set("line", json::Value::Int(b.line));
        o.Set("raw", json::Value::String(b.raw));
        o.Set("normalized", json::Value::String(b.norm_combo));
        o.Set("baseKey", json::Value::String(b.base_key));
        o.Set("context", json::Value::String(b.context));
        o.Set("kind", json::Value::String(b.kind));
        o.Set("mechanism", json::Value::String(b.use_hook ? "wh_keyboard_ll" : "register_hotkey"));
        o.Set("passthrough", json::Value::Bool(b.passthrough));
        o.Set("wildcard", json::Value::Bool(b.wildcard));
        if (b.suspend_exempt)
            o.Set("suspendExempt", json::Value::Bool(true));
        bind_arr.Push(std::move(o));
    }

    json::Value conf_arr = json::Value::Array();
    for (size_t i = 0; i < bindings.size(); ++i)
    {
        for (size_t j = i + 1; j < bindings.size(); ++j)
        {
            const auto &a = bindings[i];
            const auto &b = bindings[j];
            std::string ctx_a = enc::ToLowerAscii(a.context);
            std::string ctx_b = enc::ToLowerAscii(b.context);
            bool same_ctx = (ctx_a == ctx_b);
            bool cross_file = (a.file != b.file);

            std::string ctype;
            std::string detail;
            if (same_ctx && a.norm_combo == b.norm_combo && (a.use_hook != b.use_hook))
            {
                ctype = "hook_vs_reg";
                detail = "Mixed RegisterHotKey vs WH_KEYBOARD_LL hook on '" + a.norm_combo +
                         "' (LIFO hook can preempt RegisterHotKey)";
            }
            else if (same_ctx && a.norm_combo == b.norm_combo && !a.passthrough && !b.passthrough)
            {
                ctype = cross_file ? "global_overlap" : "duplicate";
                detail = "Conflicting binding for '" + a.norm_combo + "' in context '" + a.context + "'";
            }
            else if (same_ctx && a.base_key == b.base_key && (a.wildcard != b.wildcard) && !a.is_up && !b.is_up &&
                     IsWildcardModifierShadow(a.wildcard ? a.mods : b.mods, a.wildcard ? b.mods : a.mods))
            {
                ctype = "wildcard_shadow";
                detail = "Wildcard '*' binding '" + (a.wildcard ? a.raw : b.raw) +
                         "' can shadow modified binding '" + (a.wildcard ? b.raw : a.raw) + "'";
            }
            else if (cross_file && a.norm_combo == b.norm_combo &&
                     (ctx_a == "global" || ctx_b == "global") && !a.passthrough && !b.passthrough)
            {
                ctype = "global_overlap";
                detail = "Cross-script collision on '" + a.norm_combo + "' between '" + a.file + "' and '" + b.file + "'";
            }

            if (!ctype.empty())
            {
                json::Value c = json::Value::Object();
                c.Set("type", json::Value::String(ctype));
                c.Set("combo", json::Value::String(a.norm_combo));
                c.Set("detail", json::Value::String(detail));
                json::Value first = json::Value::Object();
                first.Set("file", json::Value::String(a.file));
                first.Set("line", json::Value::Int(a.line));
                first.Set("raw", json::Value::String(a.raw));
                first.Set("context", json::Value::String(a.context));
                json::Value second = json::Value::Object();
                second.Set("file", json::Value::String(b.file));
                second.Set("line", json::Value::Int(b.line));
                second.Set("raw", json::Value::String(b.raw));
                second.Set("context", json::Value::String(b.context));
                c.Set("first", std::move(first));
                c.Set("second", std::move(second));
                conf_arr.Push(std::move(c));
            }
        }
    }

    static const char *const kOsReserved[] = {
        "#l", "^#l", "#d", "#e", "#r", "#u", "#x", "#tab", "^+esc", "^!del", "^!delete"
    };
    for (const auto &b : bindings)
    {
        for (const char *res_combo : kOsReserved)
        {
            if (b.norm_combo == res_combo)
            {
                json::Value c = json::Value::Object();
                c.Set("type", json::Value::String("os_hotkey_conflict"));
                c.Set("combo", json::Value::String(b.norm_combo));
                c.Set("detail", json::Value::String("Windows OS reserves '" + b.norm_combo +
                                                    "'; RegisterHotKey may fail or collide unless virtualized/hooked"));
                json::Value first = json::Value::Object();
                first.Set("file", json::Value::String(b.file));
                first.Set("line", json::Value::Int(b.line));
                first.Set("raw", json::Value::String(b.raw));
                first.Set("context", json::Value::String(b.context));
                c.Set("first", std::move(first));
                conf_arr.Push(std::move(c));
                break;
            }
        }
    }

    bool any_hook = explicit_hook;
    for (const auto &b : bindings)
        if (b.use_hook) any_hook = true;

    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("installsKeyboardHook", json::Value::Bool(any_hook));
    out.Set("bindingCount", json::Value::Int((int64_t)bindings.size()));
    out.Set("conflictCount", json::Value::Int((int64_t)conf_arr.items.size()));
    out.Set("bindings", std::move(bind_arr));
    out.Set("conflicts", std::move(conf_arr));
    return out;
}

} // namespace

json::Value ToolRegistry::ToolKeyHistory(const json::Value &args)
{
    std::string action = args.find("action") ? enc::ToLowerAscii(args.find("action")->AsString()) : "read";
    if (action.empty())
        action = "read";

    std::string sid = args.find("session_id") ? args.find("session_id")->AsString() : std::string();

    if (action == "conflicts" && sid.empty())
    {
        std::vector<std::pair<std::string, std::string>> sources;
        if (const json::Value *sv = args.find("source"))
        {
            if (sv->IsString() && !sv->AsString().empty())
                sources.emplace_back("<inline>", sv->AsString());
        }
        if (const json::Value *fv = args.find("file"))
        {
            if (fv->IsString() && !fv->AsString().empty())
            {
                std::string content;
                if (!ReadFileUtf8ForInline(fv->AsString(), content))
                    return ErrJson("could not read file for conflict analysis: " + fv->AsString());
                sources.emplace_back(fv->AsString(), std::move(content));
            }
        }
        if (const json::Value *arr = args.find("files"))
        {
            if (arr->IsArray())
            {
                for (const auto &item : arr->items)
                {
                    if (!item.IsString() || item.AsString().empty())
                        continue;
                    std::string content;
                    if (!ReadFileUtf8ForInline(item.AsString(), content))
                        return ErrJson("could not read file for conflict analysis: " + item.AsString());
                    sources.emplace_back(item.AsString(), std::move(content));
                }
            }
        }
        if (sources.empty())
            return ErrJson("conflicts action requires 'session_id', 'source', 'file', or 'files'");
        return AnalyzeScriptHotkeyConflicts(sources);
    }

    auto s = sessions_.GetSession(sid);
    if (!s)
        return ErrJson("unknown debug session: " + sid);

    bool paused_dbgp = false;
    {
        std::lock_guard<std::mutex> lock(s->mu);
        paused_dbgp = (s->state == "paused") && s->dbgp && s->dbgp->IsConnected();
    }

    bool needs_main_thread = (action == "toggle_hooks" || action == "reclaim_hooks" || action == "dispatch");

    json::Value cmd = json::Value::Object();
    cmd.Set("cmd", json::Value::String("key_history"));
    cmd.Set("action", json::Value::String(action));
    if (const json::Value *v = args.find("since_seq")) cmd.Set("sinceSeq", *v);
    if (const json::Value *v = args.find("max_events")) cmd.Set("maxEvents", *v);
    if (const json::Value *v = args.find("filter_key")) cmd.Set("filterKey", *v);
    if (const json::Value *v = args.find("filter_type")) cmd.Set("filterType", *v);
    if (const json::Value *v = args.find("enabled")) cmd.Set("enabled", *v);
    if (const json::Value *v = args.find("reclaim")) cmd.Set("reclaim", *v);
    if (const json::Value *v = args.find("key")) cmd.Set("key", *v);
    if (const json::Value *v = args.find("vk")) cmd.Set("vk", *v);
    if (const json::Value *v = args.find("modifiers")) cmd.Set("modifiers", *v);
    if (const json::Value *v = args.find("event")) cmd.Set("event", *v);
    if (const json::Value *v = args.find("source")) cmd.Set("source", *v);
    if (needs_main_thread)
        cmd.Set("defer", json::Value::Bool(paused_dbgp));

    json::Value reply;
    if (s->PayloadRpc(cmd, reply, 5000))
    {
        if (needs_main_thread && paused_dbgp && reply.find("deferred") && reply.find("deferred")->AsBool(false))
        {
            int64_t ticket = reply.find("ticket") ? reply.find("ticket")->AsInt64(0) : 0;
            XmlNode st_resp;
            s->dbgp->Command("status", st_resp, 4000);
            json::Value col = json::Value::Object();
            col.Set("cmd", json::Value::String("safepoint_collect"));
            col.Set("ticket", json::Value::Int(ticket));
            if (!s->PayloadRpc(col, reply, 5000))
                return ErrJson("payload did not answer safepoint_collect for key_history");
        }

        if (action == "toggle_hooks" || action == "reclaim_hooks")
        {
            std::lock_guard<std::mutex> lock(s->mu);
            if (const json::Value *bh = reply.find("blockHooks"))
                s->block_hooks = bh->AsBool(s->block_hooks);
        }
        return reply;
    }

    if (action == "read")
    {
        for (int wait_try = 0; wait_try < 25; ++wait_try)
        {
            {
                std::lock_guard<std::mutex> lock(s->mu);
                if (!s->final_key_history.IsNull())
                    return s->final_key_history;
            }
            Sleep(10);
        }
    }
    return ErrJson("payload did not answer key_history");
}

json::Value ToolRegistry::ToolModulesList(const json::Value &args)
{
    std::string sid = args.find("session_id") ? args.find("session_id")->AsString() : std::string();
    auto s = sessions_.GetSession(sid);
    if (!s) return ErrJson("unknown debug session: " + sid);

    json::Value cmd = json::Value::Object();
    cmd.Set("cmd", json::Value::String("modules_list"));
    json::Value reply;
    if (!s->PayloadRpc(cmd, reply, 5000))
        return ErrJson("payload did not answer modules_list");
    return reply;
}

json::Value ToolRegistry::ToolDebugProcesses(const json::Value &)
{
    auto procs = SessionManager::ListAhkProcesses();
    json::Value arr = json::Value::Array();
    for (const auto &p : procs)
    {
        json::Value o = json::Value::Object();
        o.Set("pid", json::Value::Int((int64_t)p.pid));
        o.Set("bits", json::Value::Int(p.bits));
        o.Set("name", json::Value::String(p.name));
        o.Set("path", json::Value::String(p.exe_path));
        if (!p.window_title.empty())
            o.Set("windowTitle", json::Value::String(p.window_title));
        arr.Push(std::move(o));
    }
    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("count", json::Value::Int((int64_t)arr.items.size()));
    out.Set("processes", std::move(arr));
    return out;
}

json::Value ToolRegistry::ToolTimelineRead(const json::Value &args)
{
    std::string sid = args.find("session_id") ? args.find("session_id")->AsString() : std::string();
    auto s = sessions_.GetSession(sid);
    if (!s) return ErrJson("unknown debug session: " + sid);

    bool capture = args.find("capture_snapshot") ? args.find("capture_snapshot")->AsBool(false) : false;
    if (capture)
    {
        json::Value snap = json::Value::Object();
        {
            std::lock_guard<std::mutex> lock(s->mu);
            snap.Set("state", json::Value::String(s->state));
            if (!s->stop_reason.empty()) snap.Set("reason", json::Value::String(s->stop_reason));
            snap.Set("dialogsCount", json::Value::Int((int64_t)s->dialogs.size()));
            snap.Set("file", json::Value::String(enc::WideToUtf8(s->script_path)));
        }
        bool paused_dbgp = false;
        {
            std::lock_guard<std::mutex> lock(s->mu);
            paused_dbgp = (s->state == "paused") && s->dbgp && s->dbgp->IsConnected();
        }
        if (paused_dbgp)
        {
            std::vector<DbgpStackFrame> frames;
            std::string ferr;
            if (s->dbgp->GetStack(frames, ferr) && !frames.empty())
            {
                snap.Set("file", json::Value::String(frames[0].filename));
                snap.Set("line", json::Value::Int(frames[0].lineno));
                snap.Set("where", json::Value::String(frames[0].where));
            }
            std::vector<DbgpProperty> props;
            std::string verr;
            if (s->dbgp->GetContext(0, 1, props, verr))
            {
                json::Value locs = json::Value::Array();
                for (size_t i = 0; i < props.size() && i < 64; ++i)
                    locs.Push(PropertyToJson(props[i]));
                snap.Set("locals", std::move(locs));
            }
        }
        s->RecordTimelineSnapshot(std::move(snap));
    }

    int64_t last_ms = args.find("last_ms") ? std::max<int64_t>(0, args.find("last_ms")->AsInt64(0)) : 0;
    size_t max_ev = 2000;
    if (const json::Value *mv = args.find("max_events"))
        max_ev = (size_t)std::clamp<int64_t>(mv->AsInt64(2000), 1, 20000);
    bool inc_src = args.find("include_sources") ? args.find("include_sources")->AsBool(true) : true;
    return BuildUnifiedTimeline(s, last_ms, max_ev, inc_src);
}

json::Value ToolRegistry::ToolTraceExport(const json::Value &args)
{
    std::string sid = args.find("session_id") ? args.find("session_id")->AsString() : std::string();
    auto s = sessions_.GetSession(sid);
    if (!s) return ErrJson("unknown debug session: " + sid);

    std::string fmt = args.find("format") ? enc::ToLowerAscii(args.find("format")->AsString()) : "html";
    if (fmt.empty()) fmt = "html";
    if (fmt != "html" && fmt != "speedscope")
        return ErrJson("unsupported export format (expected 'html' or 'speedscope'): " + fmt);

    std::string out_path = args.find("output_path") ? args.find("output_path")->AsString() : std::string();
    if (out_path.empty())
    {
        wchar_t tdir[MAX_PATH]{};
        if (!GetTempPathW(MAX_PATH, tdir))
            wcscpy_s(tdir, L".");
        std::wstring wp(tdir);
        if (!wp.empty() && wp.back() != L'\\') wp += L'\\';
        std::string fname = "ahk-mcp-trace-" + sid + "-" + std::to_string((unsigned long long)GetTickCount64()) +
                            (fmt == "speedscope" ? ".speedscope.json" : ".html");
        out_path = enc::WideToUtf8(wp) + fname;
    }

    int64_t last_ms = args.find("last_ms") ? std::max<int64_t>(0, args.find("last_ms")->AsInt64(0)) : 0;
    size_t max_ev = 4000;
    if (const json::Value *mv = args.find("max_events"))
        max_ev = (size_t)std::clamp<int64_t>(mv->AsInt64(4000), 1, 50000);

    json::Value bundle = BuildUnifiedTimeline(s, last_ms, max_ev, fmt == "html");
    std::string payload, err;
    bool ok = (fmt == "speedscope")
                  ? ExportTraceSpeedscope(bundle, out_path, payload, err)
                  : ExportTraceHtml(bundle, out_path, payload, err);
    if (!ok)
        return ErrJson(err.empty() ? "trace export failed" : err);

    size_t prof_entries = 0;
    if (const json::Value *prof = bundle.find("profile"))
        if (const json::Value *hs = prof->find("hotspots"))
            prof_entries = hs->items.size();

    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("format", json::Value::String(fmt));
    out.Set("path", json::Value::String(out_path));
    out.Set("bytes", json::Value::Int((int64_t)payload.size()));
    out.Set("eventCount", json::Value::Int(bundle.find("eventCount") ? bundle.find("eventCount")->AsInt64(0) : 0));
    out.Set("profileEntries", json::Value::Int((int64_t)prof_entries));
    return out;
}

json::Value ToolRegistry::ToolDebugUi(const json::Value &args)
{
    if (!web_ui_)
        return ErrJson("Web UI server is not initialized in this mode");

    std::string action = args.find("action") ? enc::ToLowerAscii(args.find("action")->AsString()) : "status";
    if (action.empty()) action = "status";

    if (action == "start")
    {
        if (!web_ui_->IsRunning())
        {
            uint16_t want_ui = 7331;
            bool explicit_ui = (args.find("ui_port") != nullptr);
            if (explicit_ui)
            {
                int64_t p = args.find("ui_port")->AsInt64(7331);
                want_ui = (p >= 0 && p <= 65535) ? (uint16_t)p : 7331;
            }
            std::string err;
            if (!web_ui_->Start("127.0.0.1", want_ui, err))
            {
                if (explicit_ui || !web_ui_->Start("127.0.0.1", 0, err))
                    return ErrJson(err);
            }
        }
        if (dap_server_ && args.find("dap_port"))
        {
            int64_t dp = args.find("dap_port")->AsInt64(-1);
            if (dp >= 0 && dp <= 65535 && !dap_server_->IsTcpRunning())
            {
                std::string derr;
                if (!dap_server_->StartTcpServer("127.0.0.1", (uint16_t)dp, derr) && dp != 0)
                    dap_server_->StartTcpServer("127.0.0.1", 0, derr);
            }
        }
        uint16_t dp_port = (dap_server_ && dap_server_->IsTcpRunning()) ? dap_server_->TcpPort() : 0;
        WebUiServer::WriteLiveHubDiscoveryFile(web_ui_->Url(), web_ui_->Port(), web_ui_->Token(), dp_port);
        if (args.find("open_browser") && args.find("open_browser")->AsBool(false) && !web_ui_->Url().empty())
        {
            std::wstring wurl = enc::Utf8ToWide(web_ui_->Url());
            ShellExecuteW(nullptr, L"open", wurl.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
    }
    else if (action == "stop")
    {
        web_ui_->Stop();
        if (dap_server_ && args.find("dap_port") && args.find("dap_port")->AsInt64(-1) == 0)
            dap_server_->StopTcpServer();
        uint16_t dp_port = (dap_server_ && dap_server_->IsTcpRunning()) ? dap_server_->TcpPort() : 0;
        if (dp_port != 0)
            WebUiServer::WriteLiveHubDiscoveryFile("", 0, "", dp_port);
        else
            WebUiServer::RemoveLiveHubDiscoveryFile();
    }
    else if (action != "status")
    {
        return ErrJson("unknown debug_ui action (expected status | start | stop): " + action);
    }

    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("uiRunning", json::Value::Bool(web_ui_->IsRunning()));
    out.Set("uiUrl", json::Value::String(web_ui_->Url()));
    out.Set("uiPort", json::Value::Int((int64_t)web_ui_->Port()));
    if (web_ui_->IsRunning())
        out.Set("uiToken", json::Value::String(web_ui_->Token()));
    bool dap_run = dap_server_ && dap_server_->IsTcpRunning();
    out.Set("dapRunning", json::Value::Bool(dap_run));
    out.Set("dapPort", json::Value::Int(dap_run ? (int64_t)dap_server_->TcpPort() : 0));
    out.Set("activeSessions", json::Value::Int((int64_t)sessions_.ListSessions().size()));
    return out;
}

} // namespace hub
