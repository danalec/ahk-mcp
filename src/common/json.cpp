// Clean-room JSON reader, DOM, and writer for ahk-mcp.

#include "json.h"

#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace json {

namespace {

const int kMaxDepth = 96;

class Reader {
public:
    Reader(const char *begin, const char *end) : p_(begin), end_(end) {}

    bool eof() const { return p_ >= end_; }
    char peek() const { return p_ < end_ ? *p_ : '\0'; }
    void skip_space()
    {
        while (p_ < end_ && (*p_ == ' ' || *p_ == '\t' || *p_ == '\r' || *p_ == '\n'))
            ++p_;
    }
    bool take(char c)
    {
        if (p_ >= end_ || *p_ != c)
            return false;
        ++p_;
        return true;
    }
    const char *&pos() { return p_; }
    const char *end() const { return end_; }

private:
    const char *p_;
    const char *end_;
};

bool read_hex4(Reader &r, unsigned &out)
{
    if (r.end() - r.pos() < 4)
        return false;
    out = 0;
    for (int i = 0; i < 4; ++i)
    {
        char h = *r.pos()++;
        out <<= 4;
        if (h >= '0' && h <= '9')
            out |= (unsigned)(h - '0');
        else if (h >= 'a' && h <= 'f')
            out |= (unsigned)(h - 'a' + 10);
        else if (h >= 'A' && h <= 'F')
            out |= (unsigned)(h - 'A' + 10);
        else
            return false;
    }
    return true;
}

bool read_string(Reader &r, std::string &out)
{
    out.clear();
    if (!r.take('"'))
        return false;
    for (;;)
    {
        const char *p = r.pos();
        const char *end = r.end();
        const char *run = p;
        while (p < end)
        {
            unsigned char uc = (unsigned char)*p;
            if (uc == '"' || uc == '\\' || uc < 0x20)
                break;
            ++p;
        }
        if (p > run)
            out.append(run, (size_t)(p - run));
        r.pos() = p;
        if (p >= end)
            return false;
        unsigned char uc = (unsigned char)*p;
        if (uc < 0x20)
            return false;
        r.pos() = p + 1;
        if (uc == '"')
            return true;
        // uc == '\\'
        if (r.eof())
            return false;
        char e = *r.pos()++;
        switch (e)
        {
        case '"': out += '"'; break;
        case '\\': out += '\\'; break;
        case '/': out += '/'; break;
        case 'b': out += '\b'; break;
        case 'f': out += '\f'; break;
        case 'n': out += '\n'; break;
        case 'r': out += '\r'; break;
        case 't': out += '\t'; break;
        case 'u':
        {
            unsigned cp = 0;
            if (!read_hex4(r, cp))
                return false;
            if (cp >= 0xDC00 && cp <= 0xDFFF)
                return false; // lone low surrogate
            if (cp >= 0xD800 && cp <= 0xDBFF)
            {
                if (!(r.take('\\') && r.take('u')))
                    return false; // lone high surrogate
                unsigned lo = 0;
                if (!read_hex4(r, lo) || lo < 0xDC00 || lo > 0xDFFF)
                    return false;
                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
            }
            AppendUtf8(out, cp);
            break;
        }
        default:
            return false;
        }
    }
}

bool read_value(Reader &r, Value &out, int depth);

bool read_array(Reader &r, Value &out, int depth)
{
    out = Value::Array();
    r.skip_space();
    if (r.take(']'))
        return true;
    for (;;)
    {
        Value item;
        if (!read_value(r, item, depth + 1))
            return false;
        out.items.push_back(std::move(item));
        r.skip_space();
        if (r.take(','))
        {
            r.skip_space();
            continue;
        }
        return r.take(']');
    }
}

bool read_object(Reader &r, Value &out, int depth)
{
    out = Value::Object();
    r.skip_space();
    if (r.take('}'))
        return true;
    for (;;)
    {
        r.skip_space();
        std::string name;
        if (!read_string(r, name))
            return false;
        r.skip_space();
        if (!r.take(':'))
            return false;
        Value member;
        if (!read_value(r, member, depth + 1))
            return false;
        out.Set(name, std::move(member));
        r.skip_space();
        if (r.take(','))
            continue;
        return r.take('}');
    }
}

bool read_number(Reader &r, Value &out)
{
    const char *start = r.pos();
    bool has_dot_or_exp = false;
    if (r.peek() == '-')
        ++r.pos();
    const char *digits = r.pos();
    if (r.eof() || *r.pos() < '0' || *r.pos() > '9')
        return false;
    if (*r.pos() == '0')
    {
        ++r.pos();
    }
    else
    {
        while (!r.eof() && *r.pos() >= '0' && *r.pos() <= '9')
            ++r.pos();
    }
    if (r.pos() == digits)
        return false;

    if (!r.eof() && *r.pos() == '.')
    {
        has_dot_or_exp = true;
        ++r.pos();
        if (r.eof() || *r.pos() < '0' || *r.pos() > '9')
            return false;
        while (!r.eof() && *r.pos() >= '0' && *r.pos() <= '9')
            ++r.pos();
    }
    if (!r.eof() && (*r.pos() == 'e' || *r.pos() == 'E'))
    {
        has_dot_or_exp = true;
        ++r.pos();
        if (!r.eof() && (*r.pos() == '+' || *r.pos() == '-'))
            ++r.pos();
        if (r.eof() || *r.pos() < '0' || *r.pos() > '9')
            return false;
        while (!r.eof() && *r.pos() >= '0' && *r.pos() <= '9')
            ++r.pos();
    }

    std::string tok(start, (size_t)(r.pos() - start));
    out = Value{};
    out.type = Value::Type::Number;
    errno = 0;
    double dv = std::strtod(tok.c_str(), nullptr);
    if (errno == ERANGE || !std::isfinite(dv))
        return false;
    out.number = dv;
    if (!has_dot_or_exp)
    {
        errno = 0;
        char *endp = nullptr;
        long long iv = std::strtoll(tok.c_str(), &endp, 10);
        if (errno == 0 && endp == tok.c_str() + tok.size())
        {
            out.is_int = true;
            out.int_val = (int64_t)iv;
        }
    }
    return true;
}

bool read_word(Reader &r, const char *word)
{
    size_t n = std::strlen(word);
    if ((size_t)(r.end() - r.pos()) < n)
        return false;
    if (std::memcmp(r.pos(), word, n) != 0)
        return false;
    r.pos() += n;
    return true;
}

bool read_value(Reader &r, Value &out, int depth)
{
    if (depth > kMaxDepth)
        return false;
    r.skip_space();
    if (r.eof())
        return false;
    char c = r.peek();
    if (c == '{')
    {
        ++r.pos();
        return read_object(r, out, depth);
    }
    if (c == '[')
    {
        ++r.pos();
        return read_array(r, out, depth);
    }
    if (c == '"')
    {
        out = Value{};
        out.type = Value::Type::String;
        return read_string(r, out.text);
    }
    if (c == 't')
    {
        out = Value::Bool(true);
        return read_word(r, "true");
    }
    if (c == 'f')
    {
        out = Value::Bool(false);
        return read_word(r, "false");
    }
    if (c == 'n')
    {
        out = Value::Null();
        return read_word(r, "null");
    }
    return read_number(r, out);
}

bool skip_raw_value(Reader &r, int depth)
{
    if (depth > kMaxDepth)
        return false;
    r.skip_space();
    if (r.eof())
        return false;
    char c = r.peek();
    if (c == '"')
    {
        std::string tmp;
        return read_string(r, tmp);
    }
    if (c == '{' || c == '[')
    {
        char close = (c == '{') ? '}' : ']';
        bool is_obj = (c == '{');
        ++r.pos();
        r.skip_space();
        if (r.take(close))
            return true;
        for (;;)
        {
            r.skip_space();
            if (is_obj)
            {
                std::string k;
                if (!read_string(r, k))
                    return false;
                r.skip_space();
                if (!r.take(':'))
                    return false;
            }
            if (!skip_raw_value(r, depth + 1))
                return false;
            r.skip_space();
            if (r.take(','))
                continue;
            return r.take(close);
        }
    }
    const char *start = r.pos();
    while (!r.eof())
    {
        char ch = *r.pos();
        if (ch == ',' || ch == '}' || ch == ']' || ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n')
            break;
        ++r.pos();
    }
    return r.pos() > start;
}

bool read_raw_scalar(Reader &r, std::string &out)
{
    out.clear();
    r.skip_space();
    if (r.eof())
        return false;
    if (r.peek() == '"')
    {
        const char *start = r.pos();
        std::string tmp;
        if (!read_string(r, tmp))
            return false;
        out.assign(start, (size_t)(r.pos() - start));
        return true;
    }
    if (r.peek() == '{' || r.peek() == '[')
        return false;
    const char *start = r.pos();
    while (!r.eof())
    {
        char ch = *r.pos();
        if (ch == ',' || ch == '}' || ch == ']' || ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n')
            break;
        ++r.pos();
    }
    if (r.pos() == start)
        return false;
    out.assign(start, (size_t)(r.pos() - start));
    return true;
}

void quote_into(const std::string &text, std::string &out)
{
    out.reserve(out.size() + text.size() + 2);
    out.push_back('"');
    const char *p = text.data();
    const char *end = p + text.size();
    while (p < end)
    {
        const char *run = p;
        while (p < end)
        {
            unsigned char c = (unsigned char)*p;
            if (c < 0x20 || c == '"' || c == '\\')
                break;
            ++p;
        }
        if (p > run)
            out.append(run, (size_t)(p - run));
        if (p >= end)
            break;
        unsigned char c = (unsigned char)*p++;
        switch (c)
        {
        case '"': out.append("\\\"", 2); break;
        case '\\': out.append("\\\\", 2); break;
        case '\b': out.append("\\b", 2); break;
        case '\f': out.append("\\f", 2); break;
        case '\n': out.append("\\n", 2); break;
        case '\r': out.append("\\r", 2); break;
        case '\t': out.append("\\t", 2); break;
        default:
        {
            char buf[8];
            snprintf(buf, sizeof(buf), "\\u%04x", (unsigned)c);
            out.append(buf, 6);
            break;
        }
        }
    }
    out.push_back('"');
}

void dump_into(const Value &v, std::string &out)
{
    switch (v.type)
    {
    case Value::Type::Null:
        out += "null";
        break;
    case Value::Type::Bool:
        out += (v.boolean ? "true" : "false");
        break;
    case Value::Type::Number:
        if (v.is_int)
        {
            char buf[32];
            snprintf(buf, sizeof(buf), "%lld", (long long)v.int_val);
            out += buf;
        }
        else if (std::isfinite(v.number))
        {
            char buf[64];
            snprintf(buf, sizeof(buf), "%.17g", v.number);
            out += buf;
        }
        else
        {
            out += "null";
        }
        break;
    case Value::Type::String:
        quote_into(v.text, out);
        break;
    case Value::Type::Array:
        out += '[';
        for (size_t i = 0; i < v.items.size(); ++i)
        {
            if (i)
                out += ',';
            dump_into(v.items[i], out);
        }
        out += ']';
        break;
    case Value::Type::Object:
        out += '{';
        for (size_t i = 0; i < v.members.size(); ++i)
        {
            if (i)
                out += ',';
            quote_into(v.members[i].first, out);
            out += ':';
            dump_into(v.members[i].second, out);
        }
        out += '}';
        break;
    }
}

void dump_pretty_into(const Value &v, std::string &out, int indent, int depth)
{
    switch (v.type)
    {
    case Value::Type::Null:
    case Value::Type::Bool:
    case Value::Type::Number:
    case Value::Type::String:
        dump_into(v, out);
        break;
    case Value::Type::Array:
        if (v.items.empty())
        {
            out += "[]";
            break;
        }
        out += "[\n";
        for (size_t i = 0; i < v.items.size(); ++i)
        {
            out.append((size_t)((depth + 1) * indent), ' ');
            dump_pretty_into(v.items[i], out, indent, depth + 1);
            if (i + 1 < v.items.size())
                out += ',';
            out += '\n';
        }
        out.append((size_t)(depth * indent), ' ');
        out += ']';
        break;
    case Value::Type::Object:
        if (v.members.empty())
        {
            out += "{}";
            break;
        }
        out += "{\n";
        for (size_t i = 0; i < v.members.size(); ++i)
        {
            out.append((size_t)((depth + 1) * indent), ' ');
            quote_into(v.members[i].first, out);
            out += ": ";
            dump_pretty_into(v.members[i].second, out, indent, depth + 1);
            if (i + 1 < v.members.size())
                out += ',';
            out += '\n';
        }
        out.append((size_t)(depth * indent), ' ');
        out += '}';
        break;
    }
}

} // namespace

bool Parse(const std::string &text, Value &out)
{
    Reader r(text.data(), text.data() + text.size());
    if (!read_value(r, out, 0))
        return false;
    r.skip_space();
    return r.eof();
}

bool ExtractRawId(const std::string &json_obj, bool &has_id, std::string &raw_id)
{
    has_id = false;
    raw_id.clear();
    Reader r(json_obj.data(), json_obj.data() + json_obj.size());
    r.skip_space();
    if (!r.take('{'))
        return false;
    r.skip_space();
    if (r.take('}'))
        return true;
    for (;;)
    {
        r.skip_space();
        std::string key;
        if (!read_string(r, key))
            return false;
        r.skip_space();
        if (!r.take(':'))
            return false;
        r.skip_space();
        if (key == "id")
        {
            if (!read_raw_scalar(r, raw_id))
                return false;
            has_id = true;
        }
        else
        {
            if (!skip_raw_value(r, 0))
                return false;
        }
        r.skip_space();
        if (r.take(','))
            continue;
        return r.take('}');
    }
}

std::string Dump(const Value &v)
{
    std::string out;
    out.reserve(512);
    dump_into(v, out);
    return out;
}

std::string DumpPretty(const Value &v, int indent)
{
    if (indent < 0)
        indent = 0;
    std::string out;
    out.reserve(512);
    dump_pretty_into(v, out, indent, 0);
    out += '\n';
    return out;
}

std::string Quote(const std::string &text)
{
    std::string out;
    quote_into(text, out);
    return out;
}

void AppendUtf8(std::string &out, unsigned cp)
{
    if (cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu))
        cp = 0xFFFDu;
    if (cp < 0x80)
    {
        out += (char)cp;
    }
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
    else
    {
        out += (char)(0xF0 | (cp >> 18));
        out += (char)(0x80 | ((cp >> 12) & 0x3F));
        out += (char)(0x80 | ((cp >> 6) & 0x3F));
        out += (char)(0x80 | (cp & 0x3F));
    }
}

} // namespace json
