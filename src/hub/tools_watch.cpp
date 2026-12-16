// SPDX-License-Identifier: Apache-2.0
// Watch-mode validation: poll a file's mtime and re-run `check` on change.

#include "tools_internal.h"
#include <windows.h>
#include <chrono>

namespace hub {
namespace {

int64_t FileMtime(const std::string &path)
{
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(enc::Utf8ToWide(path).c_str(), GetFileExInfoStandard, &fad))
        return -1;
    ULARGE_INTEGER li;
    li.LowPart = fad.ftLastWriteTime.dwLowDateTime;
    li.HighPart = fad.ftLastWriteTime.dwHighDateTime;
    return (int64_t)li.QuadPart;
}

std::string ArgStrW(const json::Value &args, const char *key)
{
    const json::Value *v = args.find(key);
    return (v && v->IsString()) ? v->AsString() : std::string();
}

} // namespace

ToolRegistry::~ToolRegistry()
{
    std::vector<WatchEntry *> entries;
    {
        std::lock_guard<std::mutex> lk(watch_mu_);
        for (auto &kv : watches_)
        {
            kv.second->stop = true;
            entries.push_back(kv.second.get());
        }
    }
    for (auto *e : entries)
        if (e->th.joinable()) e->th.join();
    std::lock_guard<std::mutex> lk(watch_mu_);
    watches_.clear();
}

json::Value ToolRegistry::ToolWatchValidate(const json::Value &args)
{
    std::string action = ArgStrW(args, "action");
    if (action.empty()) action = "status";
    std::string file = ArgStrW(args, "file");

    if (action == "start")
    {
        if (file.empty()) return detail::ErrJson("file is required for start");
        if (!paths_.IsAllowed(file)) return detail::ErrJson("path not in allowed roots: " + file);
        std::lock_guard<std::mutex> lk(watch_mu_);
        if (watches_.count(file))
        {
            json::Value o = json::Value::Object();
            o.Set("ok", json::Value::Bool(true));
            o.Set("file", json::Value::String(file));
            o.Set("watching", json::Value::Bool(true));
            o.Set("note", json::Value::String("already watching"));
            return o;
        }
        auto e = std::make_unique<WatchEntry>();
        e->file = file;
        e->last_ms = FileMtime(file);
        WatchEntry *ep = e.get();
        e->th = std::thread([this, ep]() {
            // initial validation
            {
                json::Value ca = json::Value::Object();
                ca.Set("file", json::Value::String(ep->file));
                json::Value r = this->CallTool("check", ca);
                std::lock_guard<std::mutex> lk(watch_mu_);
                ep->last = std::move(r);
            }
            while (!ep->stop.load())
            {
                for (int i = 0; i < 5 && !ep->stop.load(); ++i) Sleep(100);
                if (ep->stop.load()) break;
                int64_t mt = FileMtime(ep->file);
                if (mt != ep->last_ms)
                {
                    json::Value ca = json::Value::Object();
                    ca.Set("file", json::Value::String(ep->file));
                    json::Value r = this->CallTool("check", ca);
                    std::lock_guard<std::mutex> lk(watch_mu_);
                    ep->last_ms = mt;
                    ep->last = std::move(r);
                }
            }
        });
        watches_[file] = std::move(e);
        json::Value o = json::Value::Object();
        o.Set("ok", json::Value::Bool(true));
        o.Set("action", json::Value::String("start"));
        o.Set("file", json::Value::String(file));
        o.Set("watching", json::Value::Bool(true));
        return o;
    }

    if (action == "stop")
    {
        WatchEntry *ep = nullptr;
        {
            std::lock_guard<std::mutex> lk(watch_mu_);
            auto it = watches_.find(file);
            if (it == watches_.end()) return detail::ErrJson("not watching: " + file);
            ep = it->second.get();
            ep->stop = true;
        }
        if (ep->th.joinable()) ep->th.join();
        std::lock_guard<std::mutex> lk(watch_mu_);
        watches_.erase(file);
        json::Value o = json::Value::Object();
        o.Set("ok", json::Value::Bool(true));
        o.Set("action", json::Value::String("stop"));
        o.Set("file", json::Value::String(file));
        o.Set("watching", json::Value::Bool(false));
        return o;
    }

    // status / list
    std::lock_guard<std::mutex> lk(watch_mu_);
    json::Value arr = json::Value::Array();
    for (const auto &kv : watches_)
    {
        if (!file.empty() && kv.first != file) continue;
        json::Value o = json::Value::Object();
        o.Set("file", json::Value::String(kv.first));
        o.Set("lastModifiedTick", json::Value::Int(kv.second->last_ms));
        if (!kv.second->last.IsNull()) o.Set("lastCheck", kv.second->last);
        arr.Push(std::move(o));
    }
    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("action", json::Value::String("status"));
    out.Set("watches", std::move(arr));
    return out;
}

} // namespace hub
