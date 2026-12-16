// Embedded loopback DBGp server and clean-room XML/Base64/URI parser.

#include "dbgp_server.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

#pragma comment(lib, "ws2_32.lib")

namespace hub {

namespace {

std::string UnescapeXml(const std::string &s)
{
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i)
    {
        if (s[i] == '&')
        {
            if (s.compare(i, 4, "&lt;") == 0) { out += '<'; i += 3; }
            else if (s.compare(i, 4, "&gt;") == 0) { out += '>'; i += 3; }
            else if (s.compare(i, 5, "&amp;") == 0) { out += '&'; i += 4; }
            else if (s.compare(i, 6, "&quot;") == 0) { out += '"'; i += 5; }
            else if (s.compare(i, 6, "&apos;") == 0) { out += '\''; i += 5; }
            else if (s.compare(i, 2, "&#") == 0)
            {
                size_t semi = s.find(';', i + 2);
                if (semi != std::string::npos && semi - i < 12)
                {
                    unsigned cp = 0;
                    if (s[i + 2] == 'x' || s[i + 2] == 'X')
                        cp = (unsigned)strtoul(s.substr(i + 3, semi - (i + 3)).c_str(), nullptr, 16);
                    else
                        cp = (unsigned)strtoul(s.substr(i + 2, semi - (i + 2)).c_str(), nullptr, 10);
                    if (cp < 0x80)
                        out += (char)cp;
                    else if (cp < 0x800)
                    {
                        out += (char)(0xC0 | (cp >> 6));
                        out += (char)(0x80 | (cp & 0x3F));
                    }
                    else if (cp < 0x10000)
                    {
                        out += (char)(0xE0 | (cp >> 12));
                        out += (char)(0x80 | ((cp >> 6) & 0x3F));
                        out += (char)(0x80 | (cp & 0x3F));
                    }
                    else if (cp <= 0x10FFFF)
                    {
                        out += (char)(0xF0 | (cp >> 18));
                        out += (char)(0x80 | ((cp >> 12) & 0x3F));
                        out += (char)(0x80 | ((cp >> 6) & 0x3F));
                        out += (char)(0x80 | (cp & 0x3F));
                    }
                    i = semi;
                }
                else
                {
                    out += s[i];
                }
            }
            else
            {
                out += s[i];
            }
        }
        else
        {
            out += s[i];
        }
    }
    return out;
}

struct XmlReader {
    const char *p;
    const char *end;

    bool eof() const { return p >= end; }
    void skip_ws()
    {
        while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n'))
            ++p;
    }
    bool starts_with(const char *lit) const
    {
        size_t n = strlen(lit);
        return (size_t)(end - p) >= n && memcmp(p, lit, n) == 0;
    }
};

bool IsNameChar(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '-' || c == ':';
}

bool ParseXmlElement(XmlReader &r, XmlNode &out, int depth)
{
    if (depth > 64)
        return false;
    r.skip_ws();
    if (r.eof() || *r.p != '<')
        return false;
    ++r.p;
    const char *t0 = r.p;
    while (!r.eof() && IsNameChar(*r.p))
        ++r.p;
    if (r.p == t0)
        return false;
    out.tag.assign(t0, (size_t)(r.p - t0));

    for (;;)
    {
        r.skip_ws();
        if (r.eof())
            return false;
        if (r.starts_with("/>"))
        {
            r.p += 2;
            return true;
        }
        if (*r.p == '>')
        {
            ++r.p;
            break;
        }
        const char *k0 = r.p;
        while (!r.eof() && IsNameChar(*r.p))
            ++r.p;
        if (r.p == k0)
            return false;
        std::string key(k0, (size_t)(r.p - k0));
        r.skip_ws();
        if (r.eof() || *r.p != '=')
            return false;
        ++r.p;
        r.skip_ws();
        if (r.eof() || (*r.p != '"' && *r.p != '\''))
            return false;
        char q = *r.p++;
        const char *v0 = r.p;
        while (!r.eof() && *r.p != q)
            ++r.p;
        if (r.eof())
            return false;
        std::string val = UnescapeXml(std::string(v0, (size_t)(r.p - v0)));
        ++r.p;
        out.attrs.emplace_back(std::move(key), std::move(val));
    }

    for (;;)
    {
        if (r.eof())
            return false;
        if (r.starts_with("</"))
        {
            r.p += 2;
            while (!r.eof() && *r.p != '>')
                ++r.p;
            if (!r.eof())
                ++r.p;
            return true;
        }
        if (r.starts_with("<![CDATA["))
        {
            r.p += 9;
            const char *c0 = r.p;
            while (!r.eof() && !r.starts_with("]]>"))
                ++r.p;
            out.text.append(c0, (size_t)(r.p - c0));
            if (r.starts_with("]]>"))
                r.p += 3;
            continue;
        }
        if (*r.p == '<')
        {
            if (r.starts_with("<!--"))
            {
                r.p += 4;
                while (!r.eof() && !r.starts_with("-->"))
                    ++r.p;
                if (r.starts_with("-->"))
                    r.p += 3;
                continue;
            }
            XmlNode child;
            if (!ParseXmlElement(r, child, depth + 1))
                return false;
            out.children.push_back(std::move(child));
            continue;
        }
        const char *tx0 = r.p;
        while (!r.eof() && *r.p != '<')
            ++r.p;
        out.text += UnescapeXml(std::string(tx0, (size_t)(r.p - tx0)));
    }
}

DbgpProperty ParsePropertyNode(const XmlNode &n)
{
    DbgpProperty p;
    p.name = n.attr("name");
    p.fullname = n.attr("fullname");
    p.type = n.attr("type");
    p.facet = n.attr("facet");
    p.classname = n.attr("classname");
    p.address = n.attr("address");
    p.has_children = n.attr("children") == "1";
    p.num_children = atoi(n.attr("numchildren", "0").c_str());

    std::string enc = n.attr("encoding");
    if (enc == "base64")
        p.value = DbgpServer::Base64Decode(n.text);
    else
        p.value = n.text;

    for (const auto &c : n.children)
    {
        if (c.tag == "property")
            p.children.push_back(ParsePropertyNode(c));
    }
    return p;
}

std::string ExtractErrorText(const XmlNode &resp)
{
    if (const XmlNode *err = resp.first_child("error"))
    {
        std::string code = err->attr("code");
        std::string msg;
        if (const XmlNode *m = err->first_child("message"))
            msg = m->text;
        return msg.empty() ? ("DBGp error " + code) : (msg + " (DBGp " + code + ")");
    }
    return std::string();
}

bool HasControlChars(const std::string &s)
{
    for (unsigned char c : s)
        if (c == '\r' || c == '\n' || c == '\0')
            return true;
    return false;
}

bool QuoteDbgpArg(const std::string &arg, std::string &out)
{
    if (HasControlChars(arg))
        return false;
    bool need_quote = arg.empty();
    for (unsigned char c : arg)
    {
        if (c == ' ' || c == '\t' || c == '"' || c == '\\')
        {
            need_quote = true;
            break;
        }
    }
    if (!need_quote)
    {
        out = arg;
        return true;
    }
    out = "\"";
    for (char c : arg)
    {
        if (c == '\\' || c == '"')
            out.push_back('\\');
        out.push_back(c);
    }
    out.push_back('"');
    return true;
}

bool IsHexDigitChar(char c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

} // namespace

bool ParseXml(const std::string &xml, XmlNode &out)
{
    XmlReader r{xml.data(), xml.data() + xml.size()};
    for (;;)
    {
        r.skip_ws();
        if (r.eof())
            return false;
        if (r.starts_with("<?"))
        {
            while (!r.eof() && !r.starts_with("?>"))
                ++r.p;
            if (r.starts_with("?>"))
                r.p += 2;
            continue;
        }
        break;
    }
    return ParseXmlElement(r, out, 0);
}

std::string DbgpServer::Base64Encode(const std::string &in)
{
    static const char kTbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((in.size() + 2) / 3) * 4);
    for (size_t i = 0; i < in.size(); i += 3)
    {
        uint32_t b0 = (unsigned char)in[i];
        uint32_t b1 = (i + 1 < in.size()) ? (unsigned char)in[i + 1] : 0;
        uint32_t b2 = (i + 2 < in.size()) ? (unsigned char)in[i + 2] : 0;
        uint32_t triple = (b0 << 16) | (b1 << 8) | b2;
        out.push_back(kTbl[(triple >> 18) & 0x3F]);
        out.push_back(kTbl[(triple >> 12) & 0x3F]);
        out.push_back((i + 1 < in.size()) ? kTbl[(triple >> 6) & 0x3F] : '=');
        out.push_back((i + 2 < in.size()) ? kTbl[triple & 0x3F] : '=');
    }
    return out;
}

std::string DbgpServer::Base64Decode(const std::string &in)
{
    int T[256];
    for (int i = 0; i < 256; ++i) T[i] = -1;
    for (int i = 0; i < 26; ++i) T['A' + i] = i;
    for (int i = 0; i < 26; ++i) T['a' + i] = i + 26;
    for (int i = 0; i < 10; ++i) T['0' + i] = i + 52;
    T[(unsigned char)'+'] = 62;
    T[(unsigned char)'/'] = 63;

    std::string out;
    int val = 0, valb = -8;
    for (unsigned char c : in)
    {
        if (c == '=' || c == ' ' || c == '\t' || c == '\r' || c == '\n')
            continue;
        if (T[c] == -1)
            break;
        val = (val << 6) + T[c];
        valb += 6;
        if (valb >= 0)
        {
            out.push_back((char)((val >> valb) & 0xFF));
            valb -= 8;
        }
    }
    return out;
}

std::string DbgpServer::EncodeFileUri(const std::string &win_path)
{
    static const char kHex[] = "0123456789ABCDEF";
    std::string out = "file:///";
    for (unsigned char c : win_path)
    {
        if (c == '\\')
        {
            out += '/';
        }
        else if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                 (c >= '0' && c <= '9') || c == '-' || c == '_' ||
                 c == '.' || c == '~' || c == ':' || c == '/')
        {
            out += (char)c;
        }
        else
        {
            out += '%';
            out += kHex[(c >> 4) & 0xF];
            out += kHex[c & 0xF];
        }
    }
    return out;
}

std::string DbgpServer::DecodeFileUri(const std::string &uri)
{
    std::string s = uri;
    bool is_unc = false;
    if (s.rfind("file:///", 0) == 0)
        s = s.substr(8);
    else if (s.rfind("file://localhost/", 0) == 0)
        s = s.substr(17);
    else if (s.rfind("file://", 0) == 0)
    {
        s = s.substr(7);
        // Only treat non-drive host syntax (e.g. file://server/share) as UNC
        if (!(s.size() >= 2 && s[1] == ':'))
            is_unc = true;
    }
    std::string out = is_unc ? std::string("\\\\") : std::string();
    out.reserve(s.size() + 2);
    for (size_t i = 0; i < s.size(); ++i)
    {
        if (s[i] == '%' && i + 2 < s.size() && IsHexDigitChar(s[i + 1]) && IsHexDigitChar(s[i + 2]))
        {
            unsigned v = (unsigned)strtoul(s.substr(i + 1, 2).c_str(), nullptr, 16);
            out.push_back((char)v);
            i += 2;
        }
        else if (s[i] == '/')
        {
            out.push_back('\\');
        }
        else
        {
            out.push_back(s[i]);
        }
    }
    return out;
}

DbgpServer::DbgpServer() = default;

DbgpServer::~DbgpServer()
{
    Close();
}

bool DbgpServer::Listen(uint16_t &out_port)
{
    Close();
    SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ls == INVALID_SOCKET)
        return false;

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;

    if (bind(ls, (sockaddr *)&addr, sizeof(addr)) == SOCKET_ERROR ||
        listen(ls, 1) == SOCKET_ERROR)
    {
        closesocket(ls);
        return false;
    }

    int len = sizeof(addr);
    if (getsockname(ls, (sockaddr *)&addr, &len) == SOCKET_ERROR)
    {
        closesocket(ls);
        return false;
    }
    uint16_t p = ntohs(addr.sin_port);
    {
        std::lock_guard<std::mutex> lock(mu_);
        stopping_ = false;
        init_received_ = false;
        listen_sock_ = ls;
        port_ = p;
    }
    out_port = p;
    return true;
}

bool DbgpServer::Accept(DWORD timeout_ms, std::function<bool()> abort_check)
{
    SOCKET ls = INVALID_SOCKET;
    {
        std::lock_guard<std::mutex> lock(mu_);
        ls = listen_sock_;
    }
    if (ls == INVALID_SOCKET)
        return false;

    ULONGLONG start = GetTickCount64();
    int ready = 0;
    for (;;)
    {
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (stopping_ || listen_sock_ == INVALID_SOCKET)
                return false;
            ls = listen_sock_;
        }
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(ls, &rfds);
        timeval tv{};
        tv.tv_sec = 0;
        tv.tv_usec = 50000; // 50ms
        ready = select(0, &rfds, nullptr, nullptr, &tv);
        if (ready > 0 || ready == SOCKET_ERROR)
            break;
        if (abort_check && abort_check())
            return false;
        if (GetTickCount64() - start >= timeout_ms)
            return false;
    }
    if (ready <= 0)
        return false;

    SOCKET cli = accept(ls, nullptr, nullptr);
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (listen_sock_ != INVALID_SOCKET)
        {
            closesocket(listen_sock_);
            listen_sock_ = INVALID_SOCKET;
        }
    }
    if (cli == INVALID_SOCKET)
        return false;

    BOOL nodelay = TRUE;
    setsockopt(cli, IPPROTO_TCP, TCP_NODELAY, (const char *)&nodelay, sizeof(nodelay));

    {
        std::lock_guard<std::mutex> lock(mu_);
        client_sock_ = cli;
        stopping_ = false;
        init_received_ = false;
    }

    reader_ = std::thread(&DbgpServer::ReaderLoop, this);

    std::unique_lock<std::mutex> lock(mu_);
    cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                 [&] { return init_received_ || stopping_ || client_sock_ == INVALID_SOCKET; });
    return init_received_;
}

void DbgpServer::Close()
{
    {
        std::lock_guard<std::mutex> lock(mu_);
        stopping_ = true;
        if (listen_sock_ != INVALID_SOCKET)
        {
            closesocket(listen_sock_);
            listen_sock_ = INVALID_SOCKET;
        }
        if (client_sock_ != INVALID_SOCKET)
        {
            shutdown(client_sock_, SD_BOTH);
            closesocket(client_sock_);
            client_sock_ = INVALID_SOCKET;
        }
    }
    cv_.notify_all();
    if (reader_.joinable())
        reader_.join();
}

void DbgpServer::SetCallbacks(StreamCallback stream_cb, StateCallback state_cb)
{
    std::lock_guard<std::mutex> lock(mu_);
    stream_cb_ = std::move(stream_cb);
    state_cb_ = std::move(state_cb);
}

bool DbgpServer::IsConnected() const
{
    std::lock_guard<std::mutex> lock(mu_);
    return client_sock_ != INVALID_SOCKET && !stopping_;
}

std::string DbgpServer::Status() const
{
    std::lock_guard<std::mutex> lock(mu_);
    return status_;
}

std::string DbgpServer::LastReason() const
{
    std::lock_guard<std::mutex> lock(mu_);
    return last_reason_;
}

std::string DbgpServer::InitFileUri() const
{
    std::lock_guard<std::mutex> lock(mu_);
    return init_fileuri_;
}

void DbgpServer::ReaderLoop()
{
    std::string buf;
    char tmp[8192];
    for (;;)
    {
        SOCKET s = INVALID_SOCKET;
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (stopping_ || client_sock_ == INVALID_SOCKET)
                break;
            s = client_sock_;
        }

        int n = recv(s, tmp, sizeof(tmp), 0);
        if (n <= 0)
            break;
        buf.append(tmp, (size_t)n);

        for (;;)
        {
            static const size_t kMaxDbgpPacket = 32ULL * 1024 * 1024;
            size_t nul1 = buf.find('\0');
            if (nul1 == std::string::npos)
            {
                if (buf.size() > 16)
                {
                    buf.clear();
                    return;
                }
                break;
            }
            if (nul1 == 0 || nul1 > 10)
                return;
            for (size_t k = 0; k < nul1; ++k)
                if (buf[k] < '0' || buf[k] > '9')
                    return;
            char *endp = nullptr;
            unsigned long len_ul = strtoul(buf.substr(0, nul1).c_str(), &endp, 10);
            if (!endp || *endp != '\0' || len_ul > kMaxDbgpPacket)
                return;
            size_t len = (size_t)len_ul;
            size_t total = nul1 + 1 + len + 1;
            if (buf.size() < total)
                break;
            std::string xml = buf.substr(nul1 + 1, len);
            buf.erase(0, total);
            HandlePacket(xml);
        }
    }

    StateCallback cb;
    {
        std::lock_guard<std::mutex> lock(mu_);
        stopping_ = true;
        if (status_ != "stopped")
            status_ = "stopped";
        cb = state_cb_;
    }
    cv_.notify_all();
    if (cb)
        cb("stopped", "disconnected");
}

void DbgpServer::HandlePacket(const std::string &xml)
{
    XmlNode root;
    if (!ParseXml(xml, root))
        return;

    if (root.tag == "init")
    {
        std::lock_guard<std::mutex> lock(mu_);
        init_received_ = true;
        init_fileuri_ = root.attr("fileuri");
        status_ = "break";
        cv_.notify_all();
        return;
    }

    if (root.tag == "stream")
    {
        StreamCallback cb;
        {
            std::lock_guard<std::mutex> lock(mu_);
            cb = stream_cb_;
        }
        if (cb)
            cb(root.attr("type", "stdout"), Base64Decode(root.text));
        return;
    }

    if (root.tag == "response")
    {
        int tx = atoi(root.attr("transaction_id", "0").c_str());
        std::string st = root.attr("status");
        std::string rsn = root.attr("reason");
        StateCallback scb;
        bool state_changed = false;

        {
            std::lock_guard<std::mutex> lock(mu_);
            if (!st.empty())
            {
                if (st != status_ || rsn != last_reason_)
                    state_changed = true;
                status_ = st;
                last_reason_ = rsn;
                scb = state_cb_;
            }
            if (tx > 0)
            {
                auto dit = discard_txs_.find(tx);
                if (dit != discard_txs_.end())
                    discard_txs_.erase(dit);
                else
                    responses_[tx] = std::move(root);
            }
        }
        cv_.notify_all();
        if (state_changed && scb)
            scb(st, rsn);
    }
}

int DbgpServer::NextTx()
{
    std::lock_guard<std::mutex> lock(mu_);
    return next_tx_++;
}

bool DbgpServer::SendRaw(const std::string &cmd_with_tx)
{
    std::lock_guard<std::mutex> wl(write_mu_);
    SOCKET s = INVALID_SOCKET;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (stopping_ || client_sock_ == INVALID_SOCKET)
            return false;
        s = client_sock_;
    }
    std::string pkt = cmd_with_tx;
    pkt.push_back('\0');
    const char *p = pkt.data();
    size_t left = pkt.size();
    while (left > 0)
    {
        int sent = send(s, p, (int)left, 0);
        if (sent <= 0)
            return false;
        p += sent;
        left -= (size_t)sent;
    }
    return true;
}

bool DbgpServer::Command(const std::string &cmd_line_no_tx, XmlNode &out_resp, DWORD timeout_ms)
{
    if (HasControlChars(cmd_line_no_tx))
        return false;
    int tx = NextTx();
    size_t sp = cmd_line_no_tx.find(' ');
    std::string pkt;
    if (sp == std::string::npos)
        pkt = cmd_line_no_tx + " -i " + std::to_string(tx);
    else
        pkt = cmd_line_no_tx.substr(0, sp) + " -i " + std::to_string(tx) + cmd_line_no_tx.substr(sp);

    if (!SendRaw(pkt))
        return false;

    std::unique_lock<std::mutex> lock(mu_);
    bool got = cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] {
        return responses_.find(tx) != responses_.end() || stopping_;
    });
    if (!got)
    {
        discard_txs_.insert(tx);
        return false;
    }
    auto it = responses_.find(tx);
    if (it == responses_.end())
        return false;
    out_resp = std::move(it->second);
    responses_.erase(it);
    return true;
}

bool DbgpServer::Continue(const std::string &mode, DWORD wait_ms, bool &out_paused,
                          std::string &out_status, std::string &out_reason, std::string &out_err)
{
    if (HasControlChars(mode))
    {
        out_err = "invalid continue mode";
        return false;
    }
    int tx = NextTx();
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (stopping_ || client_sock_ == INVALID_SOCKET)
        {
            out_err = "debugger is not connected";
            return false;
        }
        status_ = "running";
        pending_cont_tx_ = tx;
    }
    if (!SendRaw(mode + " -i " + std::to_string(tx)))
    {
        out_err = "failed to send " + mode;
        return false;
    }

    if (wait_ms == 0)
    {
        {
            std::lock_guard<std::mutex> lock(mu_);
            discard_txs_.insert(tx);
        }
        out_paused = false;
        out_status = "running";
        return true;
    }

    std::unique_lock<std::mutex> lock(mu_);
    bool got = cv_.wait_for(lock, std::chrono::milliseconds(wait_ms), [&] {
        return responses_.find(tx) != responses_.end() || stopping_;
    });
    if (got)
    {
        auto it = responses_.find(tx);
        if (it != responses_.end())
        {
            std::string err = ExtractErrorText(it->second);
            out_status = it->second.attr("status", status_.c_str());
            out_reason = it->second.attr("reason", last_reason_.c_str());
            responses_.erase(it);
            if (!err.empty())
            {
                out_err = err;
                return false;
            }
            out_paused = true;
            return true;
        }
        out_paused = true;
        out_status = status_;
        out_reason = last_reason_;
        return true;
    }
    discard_txs_.insert(tx);
    out_paused = false;
    out_status = status_;
    return true;
}

bool DbgpServer::ConfigureDefaults()
{
    XmlNode r;
    Command("feature_set -n max_depth -v 3", r, 3000);
    Command("feature_set -n max_children -v 50", r, 3000);
    Command("feature_set -n max_data -v 65536", r, 3000);
    Command("stdout -c 1", r, 3000);
    Command("stderr -c 1", r, 3000);
    return true;
}

bool DbgpServer::Pause(DWORD timeout_ms)
{
    XmlNode r;
    return Command("break", r, timeout_ms);
}

bool DbgpServer::StopTarget(DWORD timeout_ms)
{
    XmlNode r;
    return Command("stop", r, timeout_ms);
}

bool DbgpServer::Detach(DWORD timeout_ms)
{
    XmlNode r;
    return Command("detach", r, timeout_ms);
}

bool DbgpServer::SetLineBreakpoint(const std::string &file_path, int line, bool temporary, bool enabled,
                                   int &out_id, std::string &out_err)
{
    std::string cmd = "breakpoint_set -t line -n " + std::to_string(line) +
                      " -s " + std::string(enabled ? "enabled" : "disabled") +
                      " -r " + std::string(temporary ? "1" : "0");
    if (!file_path.empty())
        cmd += " -f " + EncodeFileUri(file_path);

    XmlNode r;
    if (!Command(cmd, r))
    {
        out_err = "breakpoint_set timed out";
        return false;
    }
    std::string err = ExtractErrorText(r);
    if (!err.empty())
    {
        out_err = err;
        return false;
    }
    std::string id_str = r.attr("id");
    if (id_str.empty())
    {
        out_err = "breakpoint_set missing id";
        return false;
    }
    out_id = atoi(id_str.c_str());
    return true;
}

bool DbgpServer::SetExceptionBreakpoint(bool temporary, bool enabled, int &out_id, std::string &out_err)
{
    std::string cmd = "breakpoint_set -t exception -s " +
                      std::string(enabled ? "enabled" : "disabled") +
                      " -r " + std::string(temporary ? "1" : "0");
    XmlNode r;
    if (!Command(cmd, r))
    {
        out_err = "breakpoint_set timed out";
        return false;
    }
    std::string err = ExtractErrorText(r);
    if (!err.empty())
    {
        out_err = err;
        return false;
    }
    std::string id_str = r.attr("id");
    if (id_str.empty())
    {
        out_err = "breakpoint_set missing id";
        return false;
    }
    out_id = atoi(id_str.c_str());
    return true;
}

bool DbgpServer::RemoveBreakpoint(int id, std::string &out_err)
{
    XmlNode r;
    if (!Command("breakpoint_remove -d " + std::to_string(id), r))
    {
        out_err = "breakpoint_remove timed out";
        return false;
    }
    out_err = ExtractErrorText(r);
    return out_err.empty();
}

bool DbgpServer::UpdateBreakpoint(int id, const std::string &state, int lineno, std::string &out_err)
{
    std::string cmd = "breakpoint_update -d " + std::to_string(id);
    if (!state.empty())
    {
        std::string qstate;
        if (!QuoteDbgpArg(state, qstate))
        {
            out_err = "invalid breakpoint state";
            return false;
        }
        cmd += " -s " + qstate;
    }
    if (lineno > 0)
        cmd += " -n " + std::to_string(lineno);
    XmlNode r;
    if (!Command(cmd, r))
    {
        out_err = "breakpoint_update timed out";
        return false;
    }
    out_err = ExtractErrorText(r);
    return out_err.empty();
}

bool DbgpServer::ListBreakpoints(std::vector<DbgpBreakpoint> &out, std::string &out_err)
{
    out.clear();
    XmlNode r;
    if (!Command("breakpoint_list", r))
    {
        out_err = "breakpoint_list timed out";
        return false;
    }
    out_err = ExtractErrorText(r);
    if (!out_err.empty())
        return false;
    for (const auto &c : r.children)
    {
        if (c.tag == "breakpoint")
        {
            DbgpBreakpoint bp;
            bp.id = atoi(c.attr("id", "0").c_str());
            bp.type = c.attr("type");
            bp.state = c.attr("state");
            bp.filename = DecodeFileUri(c.attr("filename"));
            bp.lineno = atoi(c.attr("lineno", "0").c_str());
            out.push_back(std::move(bp));
        }
    }
    return true;
}

bool DbgpServer::GetStack(std::vector<DbgpStackFrame> &out, std::string &out_err)
{
    out.clear();
    XmlNode r;
    if (!Command("stack_get", r))
    {
        out_err = "stack_get timed out";
        return false;
    }
    out_err = ExtractErrorText(r);
    if (!out_err.empty())
        return false;
    for (const auto &c : r.children)
    {
        if (c.tag == "stack")
        {
            DbgpStackFrame f;
            f.level = atoi(c.attr("level", "0").c_str());
            f.type = c.attr("type");
            f.filename = DecodeFileUri(c.attr("filename"));
            f.lineno = atoi(c.attr("lineno", "0").c_str());
            f.where = c.attr("where");
            out.push_back(std::move(f));
        }
    }
    return true;
}

bool DbgpServer::GetContext(int context_id, int depth, std::vector<DbgpProperty> &out, std::string &out_err)
{
    out.clear();
    std::string cmd = "context_get -c " + std::to_string(context_id) + " -d " + std::to_string(depth);
    XmlNode r;
    if (!Command(cmd, r))
    {
        out_err = "context_get timed out";
        return false;
    }
    out_err = ExtractErrorText(r);
    if (!out_err.empty())
        return false;
    for (const auto &c : r.children)
    {
        if (c.tag == "property")
            out.push_back(ParsePropertyNode(c));
    }
    return true;
}

bool DbgpServer::GetProperty(const std::string &fullname, int context_id, int depth, DbgpProperty &out, std::string &out_err)
{
    std::string qname;
    if (!QuoteDbgpArg(fullname, qname))
    {
        out_err = "invalid property name";
        return false;
    }
    std::string cmd = "property_get -n " + qname + " -c " + std::to_string(context_id) +
                      " -d " + std::to_string(depth);
    XmlNode r;
    if (!Command(cmd, r))
    {
        out_err = "property_get timed out";
        return false;
    }
    out_err = ExtractErrorText(r);
    if (!out_err.empty())
        return false;
    if (const XmlNode *p = r.first_child("property"))
    {
        out = ParsePropertyNode(*p);
        return true;
    }
    out_err = "property not found";
    return false;
}

bool DbgpServer::SetProperty(const std::string &fullname, int context_id, int depth,
                             const std::string &type, const std::string &value, std::string &out_err)
{
    std::string qname, qtype;
    if (!QuoteDbgpArg(fullname, qname) || !QuoteDbgpArg(type, qtype))
    {
        out_err = "invalid property_set argument";
        return false;
    }
    std::string cmd = "property_set -n " + qname +
                      " -c " + std::to_string(context_id) +
                      " -d " + std::to_string(depth) +
                      " -t " + qtype +
                      " -- " + Base64Encode(value);
    XmlNode r;
    if (!Command(cmd, r))
    {
        out_err = "property_set timed out";
        return false;
    }
    out_err = ExtractErrorText(r);
    if (!out_err.empty())
        return false;
    if (r.attr("success", "0") != "1")
    {
        out_err = "property_set failed (read-only or invalid target)";
        return false;
    }
    return true;
}

} // namespace hub
