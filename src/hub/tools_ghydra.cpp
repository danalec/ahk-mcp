// GhydraMCP bridge tool handlers for ToolRegistry.

#include "tools_internal.h"
#include <cstdlib>

namespace hub {

using detail::ErrJson;

static uint64_t ParseBaseArg(const json::Value *v)
{
    if (!v) return 0;
    if (v->IsNumber()) return (uint64_t)v->AsInt64(0);
    if (v->IsString()) return (uint64_t)strtoull(v->AsString().c_str(), nullptr, 0);
    return 0;
}

json::Value ToolRegistry::ToolGhydraStatus(const json::Value &args)
{
    if (!ghydra_) return ErrJson("GhydraClient not initialized");
    bool rescan = args.find("rescan") ? args.find("rescan")->AsBool(false) : false;
    return ghydra_->Status(rescan);
}

json::Value ToolRegistry::ToolGhydraDecompile(const json::Value &args)
{
    if (!ghydra_) return ErrJson("GhydraClient not initialized");
    std::string target = args.find("target") ? args.find("target")->AsString() : std::string();
    if (target.empty()) return ErrJson("target must not be empty");
    uint64_t rbase = ParseBaseArg(args.find("runtime_base"));
    return ghydra_->Decompile(target, rbase);
}

json::Value ToolRegistry::ToolGhydraXrefs(const json::Value &args)
{
    if (!ghydra_) return ErrJson("GhydraClient not initialized");
    std::string target = args.find("target") ? args.find("target")->AsString() : std::string();
    if (target.empty()) return ErrJson("target must not be empty");
    uint64_t rbase = ParseBaseArg(args.find("runtime_base"));
    std::string dir = args.find("direction") ? args.find("direction")->AsString() : "to";
    return ghydra_->Xrefs(target, rbase, dir);
}

json::Value ToolRegistry::ToolGhydraSyncCrash(const json::Value &args)
{
    if (!ghydra_) return ErrJson("GhydraClient not initialized");
    json::Value rep;
    if (const json::Value *cr = args.find("crash_report"))
    {
        if (cr->IsObject()) rep = *cr;
    }
    if (rep.IsNull())
    {
        std::string sid = args.find("session_id") ? args.find("session_id")->AsString() : std::string();
        if (!sid.empty())
        {
            if (auto s = sessions_.GetSession(sid))
            {
                std::lock_guard<std::mutex> lock(s->mu);
                rep = s->crash_report;
            }
        }
    }
    if (!rep.IsObject())
        return ErrJson("provide crash_report object or crashed session_id");
    return ghydra_->SyncCrash(rep);
}

json::Value ToolRegistry::ToolGhydraDiscoverProfile(const json::Value &args)
{
    if (!ghydra_) return ErrJson("GhydraClient not initialized");
    std::string oracle = args.find("oracle") ? args.find("oracle")->AsString() : std::string();
    return ghydra_->DiscoverProfile(oracle);
}

} // namespace hub
