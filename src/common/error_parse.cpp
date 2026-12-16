// Multi-line AutoHotkey error/warning parser and fault-code helpers.

#include "error_parse.h"
#include "encoding.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace errparse {

std::vector<std::string> MessagesOf(const std::string &err)
{
    static const char *ARROW = " : ==> ";
    std::vector<std::string> out;
    std::string current;
    bool open = false;
    size_t pos = 0;
    while (pos <= err.size())
    {
        size_t nl = err.find('\n', pos);
        size_t end = (nl == std::string::npos) ? err.size() : nl;
        std::string line = err.substr(pos, end - pos);
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.find(ARROW) != std::string::npos)
        {
            if (open)
                out.push_back(current);
            current = line;
            open = true;
        }
        else if (open)
        {
            current += '\n';
            current += line;
        }
        if (nl == std::string::npos)
            break;
        pos = nl + 1;
    }
    if (open)
        out.push_back(current);
    for (std::string &m : out)
    {
        while (!m.empty() && (m.back() == '\n' || m.back() == '\r'))
            m.pop_back();
    }
    return out;
}

ParsedMessage ParseSingle(const std::string &whole)
{
    static const char *ARROW = " : ==> ";
    static const char *WARNING = "Warning: ";
    static const char *SPECIFICALLY = "\n     Specifically: ";

    ParsedMessage pm;
    pm.raw = whole;
    size_t arrow = whole.find(ARROW);
    if (arrow == std::string::npos)
    {
        pm.message = whole;
        return pm;
    }

    std::string head = whole.substr(0, arrow);
    std::string body = whole.substr(arrow + std::strlen(ARROW));

    size_t open = head.rfind('(');
    size_t close = head.rfind(')');
    if (open != std::string::npos && close != std::string::npos && close > open + 1)
    {
        pm.line = atoi(head.substr(open + 1, close - open - 1).c_str());
        size_t trim = open;
        while (trim > 0 && head[trim - 1] == ' ')
            --trim;
        pm.file = head.substr(0, trim);
    }
    else
    {
        pm.file = head;
    }

    if (body.compare(0, std::strlen(WARNING), WARNING) == 0)
        pm.is_warning = true;

    size_t sp = body.find(SPECIFICALLY);
    if (sp != std::string::npos)
    {
        pm.message = body.substr(0, sp);
        pm.specifically = body.substr(sp + std::strlen(SPECIFICALLY));
    }
    else
    {
        pm.message = body;
    }
    return pm;
}

LoadError ParseStderr(const std::string &err)
{
    LoadError e;
    for (const std::string &whole : MessagesOf(err))
    {
        ParsedMessage pm = ParseSingle(whole);
        if (pm.is_warning)
        {
            e.warnings.push_back(whole);
            continue;
        }
        if (!e.found)
        {
            e.found = true;
            e.line = pm.line;
            e.message = pm.message;
            e.specifically = pm.specifically;
        }
    }
    return e;
}

int ColumnOf(const std::string &source, int line, const std::string &specifically)
{
    if (line <= 0 || specifically.empty())
        return 0;
    size_t pos = 0;
    int current = 1;
    while (current < line)
    {
        size_t nl = source.find('\n', pos);
        if (nl == std::string::npos)
            return 0;
        pos = nl + 1;
        ++current;
    }
    size_t end = source.find('\n', pos);
    if (end == std::string::npos)
        end = source.size();
    std::string the_line = source.substr(pos, end - pos);
    if (!the_line.empty() && the_line.back() == '\r')
        the_line.pop_back();
    size_t at = the_line.find(specifically);
    if (at == std::string::npos)
        return 0;
    return (int)at + 1;
}

bool DiedOfAFault(DWORD code)
{
    return code >= 0x80000000u;
}

std::string CodeOf(DWORD code)
{
    char buf[16];
    snprintf(buf, sizeof(buf), "0x%08lX", (unsigned long)code);
    return buf;
}

std::string FormatDialogAsStderr(const std::wstring &dialog_text, const std::wstring &script_path)
{
    std::string t = enc::WideToUtf8(dialog_text);
    for (char &c : t)
        if (c == '\r')
            c = '\n';

    std::string first;
    std::string about;
    int line = 0;
    size_t pos = 0;
    while (pos <= t.size())
    {
        size_t end = t.find('\n', pos);
        if (end == std::string::npos)
            end = t.size();
        std::string l = t.substr(pos, end - pos);
        pos = end + 1;

        if (first.empty() && !l.empty())
            first = l;
        if (l.rfind("Specifically: ", 0) == 0)
            about = l.substr(14);
        size_t marker = l.find("\xE2\x96\xB6");
        size_t skip = 3;
        if (marker == std::string::npos)
        {
            marker = l.find("--->");
            skip = 4;
        }
        if (marker != std::string::npos)
        {
            size_t i = marker + skip;
            while (i < l.size() && (l[i] == '\t' || l[i] == ' '))
                ++i;
            size_t j = i;
            while (j < l.size() && l[j] >= '0' && l[j] <= '9')
                ++j;
            if (j > i)
                line = atoi(l.substr(i, j - i).c_str());
        }
        if (end == t.size())
            break;
    }
    if (first.empty())
        return std::string();

    std::string kind;
    std::string message = first;
    size_t colon = message.find(':');
    if (colon != std::string::npos && colon < 12)
    {
        std::string word = message.substr(0, colon);
        if (word == "Error" || word == "Warning")
        {
            if (word == "Warning")
                kind = "Warning: ";
            message = message.substr(colon + 1);
        }
    }
    while (!message.empty() && (message[0] == ' ' || message[0] == '\t'))
        message.erase(message.begin());
    if (message.empty())
        return std::string();

    std::string out = enc::WideToUtf8(script_path);
    out += " (" + std::to_string(line) + ") : ==> " + kind + message + "\n";
    if (!about.empty())
        out += "     Specifically: " + about + "\n";
    return out;
}

} // namespace errparse
