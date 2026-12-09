// Clean-room JSON reader, DOM, and writer for ahk-mcp-injector.
// Supports int64_t, double, strict UTF-8 & surrogate pairs, and raw ID echo.

#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace json {

struct Value {
    enum class Type { Null, Bool, Number, String, Array, Object };

    Type type = Type::Null;
    bool boolean = false;
    bool is_int = false;
    int64_t int_val = 0;
    double number = 0.0;
    std::string text;
    std::vector<Value> items;
    std::vector<std::pair<std::string, Value>> members;

    bool IsNull() const { return type == Type::Null; }
    bool IsBool() const { return type == Type::Bool; }
    bool IsNumber() const { return type == Type::Number; }
    bool IsString() const { return type == Type::String; }
    bool IsArray() const { return type == Type::Array; }
    bool IsObject() const { return type == Type::Object; }

    bool AsBool(bool def = false) const
    {
        return type == Type::Bool ? boolean : def;
    }

    int64_t AsInt64(int64_t def = 0) const
    {
        if (type != Type::Number)
            return def;
        return is_int ? int_val : (int64_t)number;
    }

    double AsDouble(double def = 0.0) const
    {
        return type == Type::Number ? number : def;
    }

    const std::string &AsString() const
    {
        static const std::string kEmpty;
        return type == Type::String ? text : kEmpty;
    }

    const Value *find(const char *name) const
    {
        if (type != Type::Object || !name)
            return nullptr;
        for (const auto &m : members)
            if (m.first == name)
                return &m.second;
        return nullptr;
    }

    Value *find_mut(const char *name)
    {
        if (type != Type::Object || !name)
            return nullptr;
        for (auto &m : members)
            if (m.first == name)
                return &m.second;
        return nullptr;
    }

    void Set(const std::string &key, Value val)
    {
        if (type != Type::Object)
            type = Type::Object;
        for (auto &m : members)
        {
            if (m.first == key)
            {
                m.second = std::move(val);
                return;
            }
        }
        members.emplace_back(key, std::move(val));
    }

    void Push(Value val)
    {
        if (type != Type::Array)
            type = Type::Array;
        items.push_back(std::move(val));
    }

    static Value Null() { return Value{}; }
    static Value Bool(bool b)
    {
        Value v;
        v.type = Type::Bool;
        v.boolean = b;
        return v;
    }
    static Value Int(int64_t n)
    {
        Value v;
        v.type = Type::Number;
        v.is_int = true;
        v.int_val = n;
        v.number = (double)n;
        return v;
    }
    static Value Double(double d)
    {
        Value v;
        v.type = Type::Number;
        v.is_int = false;
        v.number = d;
        return v;
    }
    static Value String(std::string s)
    {
        Value v;
        v.type = Type::String;
        v.text = std::move(s);
        return v;
    }
    static Value Array()
    {
        Value v;
        v.type = Type::Array;
        return v;
    }
    static Value Object()
    {
        Value v;
        v.type = Type::Object;
        return v;
    }
};

// Parses one JSON value out of `text`. Trailing non-whitespace is an error.
bool Parse(const std::string &text, Value &out);

// Extracts the exact raw JSON token for top-level `"id"` if present.
bool ExtractRawId(const std::string &json_obj, bool &has_id, std::string &raw_id);

// Serializes a Value back to compact JSON.
std::string Dump(const Value &v);

// Serializes a Value back to indented, human-readable JSON ending with a newline.
std::string DumpPretty(const Value &v, int indent = 2);

// Quotes and escapes `text` as a JSON string.
std::string Quote(const std::string &text);

// Appends one Unicode code point as UTF-8.
void AppendUtf8(std::string &out, unsigned cp);

} // namespace json
