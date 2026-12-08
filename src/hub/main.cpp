// ahk-mcp-hub.exe
//
// MCP JSON-RPC 2.0 stdio supervisor for unmodified AutoHotkey binaries.
// Owns stdio framing, multi-oracle routing, isolated desktops, Job Objects,
// DBGp loopback debugging, memory trace/profile aggregation, and optional GhydraMCP.

#include "../common/encoding.h"
#include "../common/json.h"
#include "ghydra_client.h"
#include "router.h"
#include "rust_ahk_client.h"
#include "session.h"
#include "tools.h"

#include <winsock2.h>
#include <windows.h>
#include <cstring>
#include <string>

namespace {

std::wstring SelfExe()
{
    wchar_t buf[MAX_PATH * 4];
    DWORD n = GetModuleFileNameW(nullptr, buf, (DWORD)_countof(buf));
    return std::wstring(buf, (size_t)n);
}

std::wstring DirOf(const std::wstring &p)
{
    size_t slash = p.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring() : p.substr(0, slash);
}

class BufferedStdinReader {
public:
    BufferedStdinReader() : buf_(65536, '\0') {}

    bool ReadLine(std::string &line)
    {
        line.clear();
        HANDLE h = GetStdHandle(STD_INPUT_HANDLE);
        if (!h || h == INVALID_HANDLE_VALUE)
            return false;

        for (;;)
        {
            if (pos_ < len_)
            {
                const char *start = buf_.data() + pos_;
                size_t avail = len_ - pos_;
                const void *nl = memchr(start, '\n', avail);
                if (nl)
                {
                    size_t take = (const char *)nl - start;
                    line.append(start, take);
                    if (!line.empty() && line.back() == '\r')
                        line.pop_back();
                    pos_ += take + 1;
                    return true;
                }
                line.append(start, avail);
                pos_ = len_;
            }

            DWORD got = 0;
            if (!ReadFile(h, buf_.data(), (DWORD)buf_.size(), &got, nullptr) || got == 0)
            {
                if (!line.empty() && line.back() == '\r')
                    line.pop_back();
                return !line.empty();
            }
            pos_ = 0;
            len_ = (size_t)got;
        }
    }

private:
    std::string buf_;
    size_t pos_ = 0;
    size_t len_ = 0;
};

void WriteLineStdout(const std::string &line)
{
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!h || h == INVALID_HANDLE_VALUE)
        return;
    std::string out = line + "\n";
    DWORD written = 0;
    WriteFile(h, out.data(), (DWORD)out.size(), &written, nullptr);
    FlushFileBuffers(h);
}

} // namespace

int wmain(int argc, wchar_t **argv)
{
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);

    std::wstring hub_dir = DirOf(SelfExe());
    std::wstring profiles_dir = hub_dir + L"\\..\\profiles";
    for (int i = 1; i + 1 < argc; ++i)
    {
        if (std::wstring(argv[i]) == L"--profiles-dir")
            profiles_dir = argv[++i];
    }

    hub::OracleRouter router;
    router.LoadProfiles(profiles_dir);
    router.DiscoverDefaults(hub_dir);
    hub::GhydraClient ghydra;
    hub::RustAhkClient rust_ahk;
    rust_ahk.AutoDiscover(hub_dir);

    std::string rust_tcp;
    std::string rust_token;
    for (int i = 1; i < argc; ++i)
    {
        std::wstring a = argv[i];
        if (a == L"--oracle" && i + 1 < argc)
        {
            std::wstring spec = argv[++i];
            size_t eq = spec.find(L'=');
            if (eq != std::wstring::npos && eq > 0)
            {
                std::string name = enc::WideToUtf8(spec.substr(0, eq));
                std::wstring path = spec.substr(eq + 1);
                router.AddOverride(name, path);
            }
        }
        else if (a == L"--profiles-dir" && i + 1 < argc)
        {
            ++i;
        }
        else if (a == L"--ghydra-url" && i + 1 < argc)
        {
            ghydra.SetConfiguredUrl(enc::WideToUtf8(argv[++i]));
        }
        else if (a == L"--rust-ahk" && i + 1 < argc)
        {
            rust_ahk.ConfigureStdio(argv[++i]);
        }
        else if (a == L"--rust-ahk-tcp" && i + 1 < argc)
        {
            rust_tcp = enc::WideToUtf8(argv[++i]);
        }
        else if (a == L"--rust-ahk-token" && i + 1 < argc)
        {
            rust_token = enc::WideToUtf8(argv[++i]);
        }
    }
    if (!rust_tcp.empty())
        rust_ahk.ConfigureTcp(rust_tcp, rust_token);

    hub::SessionManager sessions(hub_dir, profiles_dir);
    hub::ToolRegistry registry(router, sessions, &ghydra, &rust_ahk);

    BufferedStdinReader stdin_reader;
    for (;;)
    {
        std::string line;
        if (!stdin_reader.ReadLine(line))
            break;
        if (line.empty())
            continue;

        json::Value req;
        if (!json::Parse(line, req) || !req.IsObject())
        {
            WriteLineStdout("{\"jsonrpc\":\"2.0\",\"id\":null,\"error\":{\"code\":-32700,"
                            "\"message\":\"parse error\"}}");
            continue;
        }

        bool has_id = false;
        std::string raw_id;
        json::ExtractRawId(line, has_id, raw_id);
        if (!has_id)
            continue; // Notifications MUST NOT produce any reply or execute tools.

        const json::Value *mv = req.find("method");
        std::string method = (mv && mv->IsString()) ? mv->AsString() : std::string();

        std::string result_json;
        if (method == "initialize")
        {
            json::Value init = json::Value::Object();
            init.Set("protocolVersion", json::Value::String("2025-03-26"));
            json::Value caps = json::Value::Object();
            caps.Set("tools", json::Value::Object());
            init.Set("capabilities", std::move(caps));
            json::Value si = json::Value::Object();
            si.Set("name", json::Value::String("ahk-mcp-injector"));
            si.Set("version", json::Value::String("2.0.0"));
            init.Set("serverInfo", std::move(si));
            result_json = json::Dump(init);
        }
        else if (method == "ping")
        {
            result_json = "{}";
        }
        else if (method == "tools/list")
        {
            result_json = json::Dump(registry.ToolsList());
        }
        else if (method == "tools/call")
        {
            const json::Value *params = req.find("params");
            const json::Value *tname = params ? params->find("name") : nullptr;
            const json::Value *targs = params ? params->find("arguments") : nullptr;
            json::Value empty_obj = json::Value::Object();
            json::Value tool_res = registry.CallTool(
                tname ? tname->AsString() : std::string(),
                (targs && targs->IsObject()) ? *targs : empty_obj);

            json::Value content_item = json::Value::Object();
            content_item.Set("type", json::Value::String("text"));
            content_item.Set("text", json::Value::String(json::Dump(tool_res)));
            json::Value content = json::Value::Array();
            content.Push(std::move(content_item));
            json::Value wrapper = json::Value::Object();
            wrapper.Set("content", std::move(content));
            if (tool_res.find("isError") && tool_res.find("isError")->AsBool(false))
                wrapper.Set("isError", json::Value::Bool(true));
            result_json = json::Dump(wrapper);
        }
        else
        {
            WriteLineStdout("{\"jsonrpc\":\"2.0\",\"id\":" + raw_id +
                            ",\"error\":{\"code\":-32601,\"message\":\"method not found\"}}");
            continue;
        }

        WriteLineStdout("{\"jsonrpc\":\"2.0\",\"id\":" + raw_id + ",\"result\":" + result_json + "}");
    }

    return 0;
}
