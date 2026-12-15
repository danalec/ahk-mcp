// SPDX-License-Identifier: Apache-2.0
// Clean-room LSP client for source navigation. See lsp_client.h for the
// clean-room / arm's-length licensing note.

#include "lsp_client.h"
#include "../common/encoding.h"
#include "../common/desktop.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <map>
#include <mutex>
#include <regex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace hub {
namespace {

json::Value Err(const std::string &msg)
{
    json::Value o = json::Value::Object();
    o.Set("ok", json::Value::Bool(false));
    o.Set("error", json::Value::String(msg));
    return o;
}

bool ReadText(const std::string &path, std::string &out)
{
    std::wstring wp = enc::Utf8ToWide(path);
    HANDLE h = CreateFileW(wp.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart < 0 || sz.QuadPart > 8 * 1024 * 1024)
    {
        CloseHandle(h);
        return false;
    }
    out.resize((size_t)sz.QuadPart);
    DWORD rd = 0;
    BOOL ok = ReadFile(h, &out[0], (DWORD)out.size(), &rd, nullptr);
    CloseHandle(h);
    if (ok) out.resize((size_t)rd);
    return ok != FALSE;
}

std::string PercentEncodeUri(const std::string &p)
{
    std::string out;
    for (unsigned char c : p)
    {
        if (c == ' ') out += "%20";
        else if (c == '#') out += "%23";
        else if (c == '?') out += "%3F";
        else if (c == '%') out += "%25";
        else out += (char)c;
    }
    return out;
}

std::string FileToUri(const std::string &path)
{
    std::wstring wp = enc::Utf8ToWide(path);
    wchar_t full[4096];
    DWORD n = GetFullPathNameW(wp.c_str(), 4096, full, nullptr);
    std::string abs = (n > 0 && n < 4096) ? enc::WideToUtf8(std::wstring(full, n)) : path;
    std::replace(abs.begin(), abs.end(), '\\', '/');
    return "file:///" + PercentEncodeUri(abs);
}

int HexVal(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

std::string UriToFile(const std::string &uri)
{
    std::string s = uri;
    const std::string pfx = "file:///";
    if (s.rfind(pfx, 0) == 0) s = s.substr(pfx.size());
    else if (s.rfind("file://", 0) == 0) s = s.substr(7);
    std::string out;
    for (size_t i = 0; i < s.size(); ++i)
    {
        if (s[i] == '%' && i + 2 < s.size())
        {
            int a = HexVal(s[i + 1]), b = HexVal(s[i + 2]);
            if (a >= 0 && b >= 0) { out += (char)(a * 16 + b); i += 2; continue; }
        }
        out += s[i];
    }
    std::replace(out.begin(), out.end(), '/', '\\');
    return out;
}

std::string ParentDir(const std::string &path)
{
    std::wstring wp = enc::Utf8ToWide(path);
    wchar_t full[4096];
    DWORD n = GetFullPathNameW(wp.c_str(), 4096, full, nullptr);
    std::wstring abs = (n > 0 && n < 4096) ? std::wstring(full, n) : wp;
    size_t slash = abs.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return enc::WideToUtf8(abs);
    return enc::WideToUtf8(abs.substr(0, slash));
}

std::string ExeDir()
{
    wchar_t buf[4096];
    DWORD n = GetModuleFileNameW(nullptr, buf, 4096);
    std::wstring p(buf, n);
    size_t slash = p.find_last_of(L"\\/");
    return enc::WideToUtf8(slash == std::wstring::npos ? p : p.substr(0, slash));
}

std::string EnvVar(const char *name)
{
    char buf[4096];
    DWORD n = GetEnvironmentVariableA(name, buf, 4096);
    return (n > 0 && n < 4096) ? std::string(buf, n) : std::string();
}

bool FileExists(const std::string &p)
{
    DWORD a = GetFileAttributesW(enc::Utf8ToWide(p).c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

// Discover a user-installed THQBY server.js (never bundled).
std::string DiscoverServer()
{
    std::string user = EnvVar("USERPROFILE");
    std::vector<std::string> roots;
    if (!user.empty())
    {
        roots.push_back(user + "\\.vscode\\extensions");
        roots.push_back(user + "\\.vscode-insiders\\extensions");
        roots.push_back(user + "\\scoop\\apps\\vscode\\current\\data\\extensions");
    }
    std::string best;
    for (const auto &root : roots)
    {
        std::wstring wr = enc::Utf8ToWide(root);
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileW((wr + L"\\thqby.vscode-autohotkey2-lsp-*").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do
        {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            {
                std::string cand = root + "\\" + enc::WideToUtf8(fd.cFileName) + "\\server\\dist\\server.js";
                if (FileExists(cand) && cand > best) best = cand;
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    // Runtime-fetched copy (gitignored oracles/lsp), sibling of bin/.
    std::string fetched = ExeDir() + "\\..\\oracles\\lsp\\thqby\\extension\\server\\dist\\server.js";
    if (FileExists(fetched)) return fetched;
    return best;
}

std::string DiscoverNode()
{
    std::string e = EnvVar("AHK_MCP_NODE_EXE");
    if (!e.empty() && FileExists(e)) return e;
    wchar_t buf[4096];
    DWORD n = SearchPathW(nullptr, L"node.exe", nullptr, 4096, buf, nullptr);
    if (n > 0 && n < 4096) return enc::WideToUtf8(std::wstring(buf, n));
    std::string pf = "C:\\Program Files\\nodejs\\node.exe";
    if (FileExists(pf)) return pf;
    return std::string();
}

const char *kSymbolKinds[] = {
    "", "File", "Module", "Namespace", "Package", "Class", "Method", "Property",
    "Field", "Constructor", "Enum", "Interface", "Function", "Variable", "Constant",
    "String", "Number", "Boolean", "Array", "Object", "Key", "Null", "EnumMember",
    "Struct", "Event", "Operator", "TypeParameter"};

std::string SymbolKindName(int k)
{
    if (k >= 1 && k <= 26) return kSymbolKinds[k];
    return "Unknown";
}

std::vector<std::string> SplitLines(const std::string &text)
{
    std::vector<std::string> lines;
    std::string cur;
    for (char c : text)
    {
        if (c == '\n') { lines.push_back(cur); cur.clear(); }
        else if (c != '\r') cur += c;
    }
    lines.push_back(cur);
    return lines;
}

} // namespace

// ---- Impl -------------------------------------------------------------------

struct LspClient::Impl {
    std::mutex mu;
    std::mutex write_mu;
    std::mutex nav_mu;
    std::condition_variable cv;
    std::map<int, json::Value> responses;
    int next_id = 0;
    bool alive = false;
    bool started = false;
    int pid = 0;
    std::string server_js, node_exe, root_dir, last_error;
    HANDLE proc = nullptr, thread = nullptr;
    HANDLE in_w = nullptr, out_r = nullptr, err_r = nullptr;
    std::thread reader;
    std::set<std::string> opened;

    ~Impl() { Kill(); }

    void Kill()
    {
        {
            std::lock_guard<std::mutex> lk(mu);
            alive = false;
        }
        cv.notify_all();
        if (proc)
        {
            TerminateProcess(proc, 0);
            CloseHandle(proc);
            proc = nullptr;
        }
        if (thread) { CloseHandle(thread); thread = nullptr; }
        if (reader.joinable()) reader.join();
        for (HANDLE h : {in_w, out_r, err_r})
            if (h) CloseHandle(h);
        in_w = out_r = err_r = nullptr;
        started = false;
        opened.clear();
    }

    bool WriteFrame(const std::string &body)
    {
        std::string pkt = "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
        std::lock_guard<std::mutex> lk(write_mu);
        if (!in_w) return false;
        size_t sent = 0;
        while (sent < pkt.size())
        {
            DWORD wr = 0;
            if (!WriteFile(in_w, pkt.data() + sent, (DWORD)(pkt.size() - sent), &wr, nullptr) || wr == 0)
                return false;
            sent += wr;
        }
        return true;
    }

    void ReaderLoop()
    {
        std::string buf;
        char chunk[4096];
        for (;;)
        {
            DWORD rd = 0;
            if (!ReadFile(out_r, chunk, sizeof(chunk), &rd, nullptr) || rd == 0) break;
            buf.append(chunk, rd);
            for (;;)
            {
                size_t hdr_end = buf.find("\r\n\r\n");
                if (hdr_end == std::string::npos) break;
                std::string header = buf.substr(0, hdr_end);
                size_t cl = header.find("Content-Length:");
                if (cl == std::string::npos) { buf.erase(0, hdr_end + 4); continue; }
                size_t len = (size_t)strtoul(header.c_str() + cl + 15, nullptr, 10);
                if (buf.size() < hdr_end + 4 + len) break;
                std::string body = buf.substr(hdr_end + 4, len);
                buf.erase(0, hdr_end + 4 + len);
                json::Value msg;
                if (!json::Parse(body, msg) || !msg.IsObject()) continue;
                const json::Value *idv = msg.find("id");
                const json::Value *mv = msg.find("method");
                if (idv && idv->IsNumber() && !mv)
                {
                    int id = (int)idv->AsInt64(0);
                    {
                        std::lock_guard<std::mutex> lk(mu);
                        responses[id] = msg;
                    }
                    cv.notify_all();
                }
                // Notifications (publishDiagnostics, window/logMessage) ignored.
            }
        }
        {
            std::lock_guard<std::mutex> lk(mu);
            alive = false;
        }
        cv.notify_all();
    }

    json::Value Request(const std::string &method, const json::Value &params, int timeout_ms)
    {
        int id;
        {
            std::lock_guard<std::mutex> lk(mu);
            if (!alive) return Err("language server not running");
            id = ++next_id;
        }
        json::Value req = json::Value::Object();
        req.Set("jsonrpc", json::Value::String("2.0"));
        req.Set("id", json::Value::Int(id));
        req.Set("method", json::Value::String(method));
        req.Set("params", params);
        if (!WriteFrame(json::Dump(req))) return Err("failed to write LSP request");
        std::unique_lock<std::mutex> lk(mu);
        bool got = cv.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                               [&]() { return responses.count(id) > 0 || !alive; });
        if (!got)
        {
            lk.unlock();
            Kill();
            return Err("LSP request timed out: " + method);
        }
        if (!alive) return Err("language server died during: " + method);
        json::Value resp = responses[id];
        responses.erase(id);
        return resp;
    }

    void Notify(const std::string &method, const json::Value &params)
    {
        json::Value req = json::Value::Object();
        req.Set("jsonrpc", json::Value::String("2.0"));
        req.Set("method", json::Value::String(method));
        req.Set("params", params);
        WriteFrame(json::Dump(req));
    }

    bool Start(bool sanitize_env)
    {
        if (started && alive) return true;
        Kill();
        if (server_js.empty() || node_exe.empty()) return false;

        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;
        HANDLE in_r = nullptr, out_w = nullptr, err_w = nullptr;
        if (!CreatePipe(&in_r, &in_w, &sa, 0) ||
            !CreatePipe(&out_r, &out_w, &sa, 0) ||
            !CreatePipe(&err_r, &err_w, &sa, 0))
        {
            last_error = "CreatePipe failed";
            return false;
        }
        SetHandleInformation(in_w, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(err_r, HANDLE_FLAG_INHERIT, 0);

        std::wstring cmd = L"\"" + enc::Utf8ToWide(node_exe) + L"\" \"" +
                           enc::Utf8ToWide(server_js) + L"\" --stdio";
        std::vector<wchar_t> cmdbuf(cmd.begin(), cmd.end());
        cmdbuf.push_back(L'\0');
        std::wstring env = isolation::BuildSanitizedEnvBlock(sanitize_env, {});
        std::wstring cwd = enc::Utf8ToWide(ParentDir(server_js));

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        si.hStdInput = in_r;
        si.hStdOutput = out_w;
        si.hStdError = err_w;
        PROCESS_INFORMATION pi{};
        BOOL ok = CreateProcessW(nullptr, cmdbuf.data(), nullptr, nullptr, TRUE,
                                 CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT,
                                 (LPVOID)env.data(), cwd.c_str(), &si, &pi);
        CloseHandle(in_r);
        CloseHandle(out_w);
        CloseHandle(err_w);
        if (!ok)
        {
            last_error = "failed to spawn language server (Win32 " + std::to_string(GetLastError()) + ")";
            CloseHandle(in_w); CloseHandle(out_r); CloseHandle(err_r);
            in_w = out_r = err_r = nullptr;
            return false;
        }
        proc = pi.hProcess;
        thread = pi.hThread;
        pid = (int)pi.dwProcessId;
        {
            std::lock_guard<std::mutex> lk(mu);
            alive = true;
            next_id = 0;
            responses.clear();
        }
        reader = std::thread([this]() { ReaderLoop(); });

        json::Value caps = json::Value::Object();
        json::Value td = json::Value::Object();
        json::Value ds = json::Value::Object();
        ds.Set("hierarchicalDocumentSymbolSupport", json::Value::Bool(true));
        td.Set("documentSymbol", std::move(ds));
        json::Value def = json::Value::Object();
        def.Set("linkSupport", json::Value::Bool(true));
        td.Set("definition", std::move(def));
        td.Set("references", json::Value::Object());
        json::Value hov = json::Value::Object();
        json::Value fmt = json::Value::Array();
        fmt.Push(json::Value::String("markdown"));
        fmt.Push(json::Value::String("plaintext"));
        hov.Set("contentFormat", std::move(fmt));
        td.Set("hover", std::move(hov));
        json::Value ren = json::Value::Object();
        ren.Set("prepareSupport", json::Value::Bool(true));
        td.Set("rename", std::move(ren));
        caps.Set("textDocument", std::move(td));
        json::Value ws = json::Value::Object();
        ws.Set("symbol", json::Value::Object());
        caps.Set("workspace", std::move(ws));

        json::Value init = json::Value::Object();
        init.Set("processId", json::Value::Int((int64_t)GetCurrentProcessId()));
        init.Set("rootUri", json::Value::String(FileToUri(root_dir)));
        init.Set("capabilities", std::move(caps));
        init.Set("initializationOptions", json::Value::Object());
        json::Value resp = Request("initialize", init, 20000);
        if (resp.find("error") || !resp.find("result"))
        {
            last_error = "initialize failed";
            Kill();
            return false;
        }
        Notify("initialized", json::Value::Object());
        started = true;
        return true;
    }

    void DidOpen(const std::string &file)
    {
        std::string uri = FileToUri(file);
        if (opened.count(uri)) return;
        std::string text;
        if (!ReadText(file, text)) return;
        json::Value td = json::Value::Object();
        td.Set("uri", json::Value::String(uri));
        td.Set("languageId", json::Value::String("ahk2"));
        td.Set("version", json::Value::Int(1));
        td.Set("text", json::Value::String(text));
        json::Value p = json::Value::Object();
        p.Set("textDocument", std::move(td));
        Notify("textDocument/didOpen", p);
        opened.insert(uri);
    }
};

LspClient::LspClient() : impl_(new Impl()) {}
LspClient::~LspClient() { delete impl_; }

json::Value LspClient::Status()
{
    json::Value o = json::Value::Object();
    o.Set("serverPath", json::Value::String(impl_->server_js));
    o.Set("nodePath", json::Value::String(impl_->node_exe));
    o.Set("running", json::Value::Bool(impl_->alive));
    o.Set("pid", json::Value::Int(impl_->pid));
    o.Set("engine", json::Value::String(impl_->server_js.empty() ? "text-search" : "thqby-lsp"));
    return o;
}

// ---- result formatting ------------------------------------------------------

namespace {

json::Value MakeLocation(const std::string &uri, int line0, int char0,
                         const std::map<std::string, std::vector<std::string>> &cache)
{
    json::Value o = json::Value::Object();
    std::string file = UriToFile(uri);
    o.Set("file", json::Value::String(file));
    o.Set("line", json::Value::Int(line0 + 1));
    o.Set("character", json::Value::Int(char0 + 1));
    auto it = cache.find(file);
    if (it != cache.end() && line0 >= 0 && (size_t)line0 < it->second.size())
        o.Set("text", json::Value::String(it->second[(size_t)line0]));
    return o;
}

void CollectLocations(const json::Value &res, std::vector<json::Value> &out,
                      const std::map<std::string, std::vector<std::string>> &cache)
{
    auto one = [&](const json::Value &loc) {
        const json::Value *uri = loc.find("uri");
        const json::Value *range = loc.find("range");
        if (!uri || !range) return;
        const json::Value *start = range->find("start");
        if (!start) return;
        int l = (int)start->find("line")->AsInt64(0);
        int c = (int)start->find("character")->AsInt64(0);
        out.push_back(MakeLocation(uri->AsString(), l, c, cache));
    };
    if (res.IsArray())
    {
        for (const auto &it : res.items)
        {
            if (it.find("targetUri"))
            {
                const json::Value *uri = it.find("targetUri");
                const json::Value *range = it.find("targetSelectionRange");
                if (!range) range = it.find("targetRange");
                if (uri && range && range->find("start"))
                {
                    const json::Value *s = range->find("start");
                    out.push_back(MakeLocation(uri->AsString(), (int)s->find("line")->AsInt64(0),
                                               (int)s->find("character")->AsInt64(0), cache));
                }
            }
            else one(it);
        }
    }
    else if (res.IsObject()) one(res);
}

void FlattenSymbols(const json::Value &arr, const std::string &file, const std::string &container,
                    std::vector<json::Value> &out)
{
    if (!arr.IsArray()) return;
    for (const auto &s : arr.items)
    {
        const json::Value *name = s.find("name");
        if (!name) continue;
        const json::Value *kind = s.find("kind");
        json::Value o = json::Value::Object();
        o.Set("name", json::Value::String(name->AsString()));
        o.Set("kind", json::Value::String(SymbolKindName(kind ? (int)kind->AsInt64(0) : 0)));
        o.Set("file", json::Value::String(file));
        const json::Value *range = s.find("range");
        const json::Value *sel = s.find("selectionRange");
        const json::Value *r = sel ? sel : range;
        if (r && r->find("start"))
        {
            o.Set("line", json::Value::Int(r->find("start")->find("line")->AsInt64(0) + 1));
            o.Set("character", json::Value::Int(r->find("start")->find("character")->AsInt64(0) + 1));
        }
        if (!container.empty()) o.Set("container", json::Value::String(container));
        out.push_back(o);
        const json::Value *children = s.find("children");
        if (children) FlattenSymbols(*children, file, name->AsString(), out);
    }
}

std::string HoverText(const json::Value &contents)
{
    if (contents.IsString()) return contents.AsString();
    if (contents.IsObject())
    {
        const json::Value *v = contents.find("value");
        if (v && v->IsString()) return v->AsString();
    }
    if (contents.IsArray())
    {
        std::string out;
        for (const auto &c : contents.items)
        {
            if (!out.empty()) out += "\n";
            out += HoverText(c);
        }
        return out;
    }
    return std::string();
}

} // namespace

// ---- approximate text-search fallback ---------------------------------------

namespace {

json::Value Approximate(const std::string &action, const std::string &file,
                        const std::string &symbol, int line, const std::string &new_name)
{
    std::string text;
    json::Value out = json::Value::Object();
    out.Set("approximate", json::Value::Bool(true));
    out.Set("engine", json::Value::String("text-search"));
    if (file.empty() || !ReadText(file, text))
    {
        out.Set("ok", json::Value::Bool(false));
        out.Set("error", json::Value::String("no language server available and file unreadable: " + file));
        return out;
    }
    std::vector<std::string> lines = SplitLines(text);
    std::regex func_re("^\\s*([A-Za-z_]\\w*)\\s*\\(");
    std::regex class_re("^\\s*class\\s+([A-Za-z_]\\w*)");
    std::regex hotkey_re("^\\s*([^:\\s][^:]*?)\\s*::");
    std::regex label_re("^\\s*([A-Za-z_]\\w*)\\s*:(?!:)");
    std::smatch m;

    auto ident_at = [&](int l) -> std::string {
        if (l < 1 || (size_t)l > lines.size()) return std::string();
        const std::string &s = lines[(size_t)l - 1];
        std::regex word("[A-Za-z_]\\w*");
        auto begin = std::sregex_iterator(s.begin(), s.end(), word);
        auto end = std::sregex_iterator();
        int col = 0;
        for (auto it = begin; it != end; ++it)
        {
            int start = (int)it->position();
            int endp = start + (int)it->str().size();
            if (line >= 0 && col <= line && line <= endp) return it->str();
            ++col;
        }
        return std::string();
    };

    if (action == "symbols")
    {
        json::Value arr = json::Value::Array();
        for (size_t i = 0; i < lines.size(); ++i)
        {
            const std::string &s = lines[i];
            std::string name, kind;
            if (std::regex_search(s, m, class_re)) { name = m[1]; kind = "Class"; }
            else if (std::regex_search(s, m, func_re)) { name = m[1]; kind = "Function"; }
            else if (std::regex_search(s, m, hotkey_re)) { name = m[1]; kind = "Hotkey"; }
            else if (std::regex_search(s, m, label_re)) { name = m[1]; kind = "Label"; }
            if (!name.empty())
            {
                json::Value o = json::Value::Object();
                o.Set("name", json::Value::String(name));
                o.Set("kind", json::Value::String(kind));
                o.Set("file", json::Value::String(file));
                o.Set("line", json::Value::Int((int64_t)i + 1));
                arr.Push(std::move(o));
            }
        }
        out.Set("ok", json::Value::Bool(true));
        out.Set("symbols", std::move(arr));
        return out;
    }

    std::string target = symbol.empty() ? ident_at(line) : symbol;
    if (target.empty())
    {
        out.Set("ok", json::Value::Bool(false));
        out.Set("error", json::Value::String("no symbol at position and no symbol given"));
        return out;
    }
    std::regex word_re("\\b" + target + "\\b");

    if (action == "definition")
    {
        json::Value arr = json::Value::Array();
        std::regex def_re("^\\s*(?:class\\s+)?" + target + "\\s*(?:\\(|:=|::|:(?!:))");
        for (size_t i = 0; i < lines.size(); ++i)
        {
            if (std::regex_search(lines[i], def_re))
            {
                json::Value o = json::Value::Object();
                o.Set("file", json::Value::String(file));
                o.Set("line", json::Value::Int((int64_t)i + 1));
                o.Set("character", json::Value::Int(1));
                o.Set("text", json::Value::String(lines[i]));
                arr.Push(std::move(o));
            }
        }
        out.Set("ok", json::Value::Bool(true));
        out.Set("locations", std::move(arr));
        return out;
    }
    if (action == "references" || action == "rename")
    {
        json::Value arr = json::Value::Array();
        for (size_t i = 0; i < lines.size(); ++i)
        {
            if (std::regex_search(lines[i], word_re))
            {
                json::Value o = json::Value::Object();
                o.Set("file", json::Value::String(file));
                o.Set("line", json::Value::Int((int64_t)i + 1));
                o.Set("text", json::Value::String(lines[i]));
                arr.Push(std::move(o));
            }
        }
        out.Set("ok", json::Value::Bool(true));
        if (action == "rename")
        {
            out.Set("applied", json::Value::Bool(false));
            out.Set("newName", json::Value::String(new_name));
            out.Set("note", json::Value::String("approximate word-boundary preview; not scope-aware"));
        }
        out.Set("locations", std::move(arr));
        return out;
    }
    if (action == "hover")
    {
        out.Set("ok", json::Value::Bool(true));
        out.Set("symbol", json::Value::String(target));
        out.Set("contents", json::Value::String("approximate: no language server; symbol '" + target + "'"));
        return out;
    }
    out.Set("ok", json::Value::Bool(false));
    out.Set("error", json::Value::String("unsupported action for fallback: " + action));
    return out;
}

} // namespace

// ---- Navigate ---------------------------------------------------------------

json::Value LspClient::Navigate(const json::Value &args, bool sanitize_env)
{
    std::lock_guard<std::mutex> nav_lk(impl_->nav_mu);
    const json::Value *av = args.find("action");
    std::string action = (av && av->IsString()) ? av->AsString() : "symbols";
    const json::Value *fv = args.find("file");
    std::string file = (fv && fv->IsString()) ? fv->AsString() : std::string();
    const json::Value *sv = args.find("symbol");
    std::string symbol = (sv && sv->IsString()) ? sv->AsString() : std::string();
    const json::Value *qv = args.find("query");
    std::string query = (qv && qv->IsString()) ? qv->AsString() : symbol;
    const json::Value *nv = args.find("new_name");
    std::string new_name = (nv && nv->IsString()) ? nv->AsString() : std::string();
    int line = 0, character = 0;
    const json::Value *lv = args.find("line");
    const json::Value *cv = args.find("character");
    if (lv && lv->IsNumber()) line = (int)lv->AsInt64(1);
    if (cv && cv->IsNumber()) character = (int)cv->AsInt64(1);
    int timeout_ms = 15000;
    const json::Value *tv = args.find("timeout_ms");
    if (tv && tv->IsNumber()) timeout_ms = (int)tv->AsInt64(15000);

    const json::Value *sp = args.find("server_path");
    impl_->server_js = (sp && sp->IsString() && !sp->AsString().empty()) ? sp->AsString() : DiscoverServer();
    const json::Value *np = args.find("node_path");
    impl_->node_exe = (np && np->IsString() && !np->AsString().empty()) ? np->AsString() : DiscoverNode();
    impl_->root_dir = file.empty() ? ExeDir() : ParentDir(file);

    const json::Value *ev = args.find("engine");
    std::string engine = (ev && ev->IsString()) ? ev->AsString() : "auto";
    if (engine == "text")
        return Approximate(action, file, symbol, line, new_name);
    bool use_lsp = !impl_->server_js.empty() && !impl_->node_exe.empty();
    if (engine == "lsp" && !use_lsp)
        return Err("no language server available (engine=lsp)");
    if (use_lsp && !impl_->Start(sanitize_env))
    {
        if (engine == "lsp") return Err("language server failed to start: " + impl_->last_error);
        use_lsp = false;
    }

    if (!use_lsp)
        return Approximate(action, file, symbol, line, new_name);

    if (action != "workspace_symbols" && !file.empty())
        impl_->DidOpen(file);

    std::map<std::string, std::vector<std::string>> cache;
    if (!file.empty())
    {
        std::string text;
        if (ReadText(file, text)) cache[file] = SplitLines(text);
    }
    auto load_cache = [&](const std::string &uri) {
        std::string f = UriToFile(uri);
        if (cache.count(f)) return;
        std::string t;
        if (ReadText(f, t)) cache[f] = SplitLines(t);
    };

    json::Value out = json::Value::Object();
    out.Set("engine", json::Value::String("thqby-lsp"));
    out.Set("approximate", json::Value::Bool(false));

    auto position = [&]() {
        json::Value pos = json::Value::Object();
        pos.Set("line", json::Value::Int(line > 0 ? line - 1 : 0));
        pos.Set("character", json::Value::Int(character > 0 ? character - 1 : 0));
        return pos;
    };
    auto textdoc = [&]() {
        json::Value td = json::Value::Object();
        td.Set("uri", json::Value::String(FileToUri(file)));
        return td;
    };

    if (action == "symbols")
    {
        json::Value p = json::Value::Object();
        p.Set("textDocument", textdoc());
        json::Value resp = impl_->Request("textDocument/documentSymbol", p, timeout_ms);
        if (resp.find("error")) return Err("documentSymbol: " + json::Dump(*resp.find("error")));
        const json::Value *res = resp.find("result");
        std::vector<json::Value> syms;
        if (res) FlattenSymbols(*res, file, "", syms);
        json::Value arr = json::Value::Array();
        for (auto &s : syms) arr.Push(std::move(s));
        out.Set("ok", json::Value::Bool(true));
        out.Set("symbols", std::move(arr));
        return out;
    }
    if (action == "definition" || action == "references" || action == "hover")
    {
        json::Value p = json::Value::Object();
        p.Set("textDocument", textdoc());
        p.Set("position", position());
        std::string method = action == "definition" ? "textDocument/definition"
                           : action == "references" ? "textDocument/references"
                                                    : "textDocument/hover";
        if (action == "references")
        {
            json::Value ctx = json::Value::Object();
            ctx.Set("includeDeclaration", json::Value::Bool(true));
            p.Set("context", std::move(ctx));
        }
        json::Value resp = impl_->Request(method, p, timeout_ms);
        if (resp.find("error")) return Err(action + ": " + json::Dump(*resp.find("error")));
        const json::Value *res = resp.find("result");
        out.Set("ok", json::Value::Bool(true));
        if (action == "hover")
        {
            std::string text;
            if (res && res->find("contents")) text = HoverText(*res->find("contents"));
            out.Set("contents", json::Value::String(text));
            return out;
        }
        std::vector<json::Value> locs;
        if (res) CollectLocations(*res, locs, cache);
        for (auto &l : locs) load_cache(l.find("file")->AsString());
        // re-add preview text now that caches are loaded
        json::Value arr = json::Value::Array();
        for (auto &l : locs)
        {
            const json::Value *lf = l.find("file");
            const json::Value *ll = l.find("line");
            if (lf && ll)
            {
                auto it = cache.find(lf->AsString());
                int li = (int)ll->AsInt64(1) - 1;
                if (it != cache.end() && li >= 0 && (size_t)li < it->second.size())
                    l.Set("text", json::Value::String(it->second[(size_t)li]));
            }
            arr.Push(std::move(l));
        }
        out.Set("locations", std::move(arr));
        return out;
    }
    if (action == "workspace_symbols")
    {
        json::Value p = json::Value::Object();
        p.Set("query", json::Value::String(query));
        json::Value resp = impl_->Request("workspace/symbol", p, timeout_ms);
        if (resp.find("error")) return Err("workspace/symbol: " + json::Dump(*resp.find("error")));
        const json::Value *res = resp.find("result");
        json::Value arr = json::Value::Array();
        if (res && res->IsArray())
        {
            for (const auto &s : res->items)
            {
                const json::Value *name = s.find("name");
                const json::Value *kind = s.find("kind");
                const json::Value *loc = s.find("location");
                if (!name || !loc) continue;
                const json::Value *uri = loc->find("uri");
                const json::Value *range = loc->find("range");
                if (!uri || !range || !range->find("start")) continue;
                load_cache(uri->AsString());
                json::Value o = json::Value::Object();
                o.Set("name", json::Value::String(name->AsString()));
                o.Set("kind", json::Value::String(SymbolKindName(kind ? (int)kind->AsInt64(0) : 0)));
                o.Set("file", json::Value::String(UriToFile(uri->AsString())));
                o.Set("line", json::Value::Int(range->find("start")->find("line")->AsInt64(0) + 1));
                arr.Push(std::move(o));
            }
        }
        out.Set("ok", json::Value::Bool(true));
        out.Set("symbols", std::move(arr));
        return out;
    }
    if (action == "rename")
    {
        if (new_name.empty()) return Err("new_name is required for rename");
        // Servers with prepareProvider expect prepareRename before rename.
        json::Value prep = json::Value::Object();
        prep.Set("textDocument", textdoc());
        prep.Set("position", position());
        impl_->Request("textDocument/prepareRename", prep, timeout_ms);
        json::Value p = json::Value::Object();
        p.Set("textDocument", textdoc());
        p.Set("position", position());
        p.Set("newName", json::Value::String(new_name));
        json::Value resp = impl_->Request("textDocument/rename", p, timeout_ms);
        if (resp.find("error")) return Err("rename: " + json::Dump(*resp.find("error")));
        const json::Value *res = resp.find("result");
        const json::Value *drv = args.find("debug_raw");
        if (drv && drv->AsBool(false))
            out.Set("rawResult", res ? *res : json::Value::Null());
        json::Value changes = json::Value::Array();
        auto edits_from = [&](const std::string &uri, const json::Value &edits) {
            json::Value fc = json::Value::Object();
            fc.Set("file", json::Value::String(UriToFile(uri)));
            json::Value ea = json::Value::Array();
            if (edits.IsArray())
            {
                for (const auto &e : edits.items)
                {
                    const json::Value *range = e.find("range");
                    const json::Value *nt = e.find("newText");
                    if (!range || !nt) continue;
                    const json::Value *s = range->find("start");
                    const json::Value *en = range->find("end");
                    json::Value eo = json::Value::Object();
                    eo.Set("line", json::Value::Int(s->find("line")->AsInt64(0) + 1));
                    eo.Set("character", json::Value::Int(s->find("character")->AsInt64(0) + 1));
                    eo.Set("endLine", json::Value::Int(en->find("line")->AsInt64(0) + 1));
                    eo.Set("endCharacter", json::Value::Int(en->find("character")->AsInt64(0) + 1));
                    eo.Set("newText", json::Value::String(nt->AsString()));
                    ea.Push(std::move(eo));
                }
            }
            fc.Set("edits", std::move(ea));
            changes.Push(std::move(fc));
        };
        if (res)
        {
            const json::Value *ch = res->find("changes");
            if (ch && ch->IsObject())
                for (auto it = ch->members.begin(); it != ch->members.end(); ++it)
                    edits_from(it->first, it->second);
            const json::Value *dc = res->find("documentChanges");
            if (dc && dc->IsArray())
                for (const auto &d : dc->items)
                {
                    const json::Value *tdoc = d.find("textDocument");
                    const json::Value *edits = d.find("edits");
                    if (tdoc && edits && tdoc->find("uri"))
                        edits_from(tdoc->find("uri")->AsString(), *edits);
                }
        }
        out.Set("ok", json::Value::Bool(true));
        out.Set("applied", json::Value::Bool(false));
        out.Set("newName", json::Value::String(new_name));
        out.Set("changes", std::move(changes));
        out.Set("note", json::Value::String("preview only; no files written"));
        return out;
    }
    return Err("unknown action: " + action);
}

} // namespace hub
