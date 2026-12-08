#include "json.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

const Json* Json::Find(const char* key) const
{
    for (const auto& m : members)
        if (m.first == key)
            return &m.second;
    return nullptr;
}

Json& Json::At(const char* key)
{
    type = Object;
    for (auto& m : members)
        if (m.first == key)
            return m.second;
    members.emplace_back(key, Json());
    return members.back().second;
}

void Json::Remove(const char* key)
{
    for (size_t i = 0; i < members.size(); ++i)
        if (members[i].first == key)
        {
            members.erase(members.begin() + i);
            return;
        }
}

namespace
{
    struct Parser
    {
        const std::string& t;
        size_t i = 0;
        std::string error;
        int depth = 0;

        bool Fail(const char* what)
        {
            int line = 1;
            for (size_t k = 0; k < i && k < t.size(); ++k)
                line += t[k] == '\n';
            error = std::to_string(line) + ": " + what;
            return false;
        }

        void Space()
        {
            for (;;)
            {
                while (i < t.size() && (t[i] == ' ' || t[i] == '\t' || t[i] == '\r' || t[i] == '\n'))
                    ++i;
                if (t.compare(i, 2, "//") == 0)
                    while (i < t.size() && t[i] != '\n')
                        ++i;
                else if (t.compare(i, 2, "/*") == 0)
                {
                    const size_t e = t.find("*/", i + 2);
                    i = e == std::string::npos ? t.size() : e + 2;
                }
                else
                    return;
            }
        }

        static void Utf8(std::string& o, uint32_t c)
        {
            if (c < 0x80)
                o += char(c);
            else if (c < 0x800)
                o += char(0xC0 | (c >> 6)), o += char(0x80 | (c & 63));
            else if (c < 0x10000)
                o += char(0xE0 | (c >> 12)), o += char(0x80 | ((c >> 6) & 63)), o += char(0x80 | (c & 63));
            else
                o += char(0xF0 | (c >> 18)), o += char(0x80 | ((c >> 12) & 63)), o += char(0x80 | ((c >> 6) & 63)),
                    o += char(0x80 | (c & 63));
        }

        bool Hex4(uint32_t& v)
        {
            if (i + 4 > t.size())
                return false;
            v = 0;
            for (int k = 0; k < 4; ++k)
            {
                const char c = t[i++];
                v = v * 16 + (c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : 0);
            }
            return true;
        }

        bool Str(std::string& o)
        {
            ++i;  // opening quote
            while (i < t.size() && t[i] != '"')
            {
                if (t[i] == '\n')
                    return Fail("falta cerrar las comillas");
                if (t[i] != '\\')
                {
                    o += t[i++];
                    continue;
                }
                if (++i >= t.size())
                    break;
                const char c = t[i++];
                switch (c)
                {
                case 'n': o += '\n'; break;
                case 't': o += '\t'; break;
                case 'r': o += '\r'; break;
                case 'b': o += '\b'; break;
                case 'f': o += '\f'; break;
                case 'u':
                {
                    uint32_t v = 0, lo = 0;
                    if (!Hex4(v))
                        return Fail("\\u incompleto");
                    if (v >= 0xD800 && v < 0xDC00 && t.compare(i, 2, "\\u") == 0)
                    {
                        i += 2;
                        if (!Hex4(lo))
                            return Fail("\\u incompleto");
                        v = 0x10000 + ((v - 0xD800) << 10) + (lo - 0xDC00);
                    }
                    Utf8(o, v);
                    break;
                }
                case '"': case '\\': case '/': o += c; break;
                default: return Fail("barra invertida suelta: en JSON se escribe doble");
                }
            }
            if (i >= t.size())
                return Fail("falta cerrar las comillas");
            ++i;
            return true;
        }

        bool Value(Json& o)
        {
            Space();
            if (i >= t.size())
                return Fail("falta un valor");
            if (++depth > 64)
                return Fail("demasiados niveles");
            bool ok = true;
            const char c = t[i];
            if (c == '{' || c == '[')
            {
                const bool obj = c == '{';
                o.type = obj ? Json::Object : Json::Array;
                ++i;
                for (;;)
                {
                    Space();
                    if (i >= t.size())
                    {
                        ok = Fail(obj ? "falta }" : "falta ]");
                        break;
                    }
                    if (t[i] == (obj ? '}' : ']'))
                    {
                        ++i;
                        break;
                    }
                    std::string key;
                    if (obj)
                    {
                        if (t[i] != '"')
                        {
                            ok = Fail("se esperaba un nombre entre comillas");
                            break;
                        }
                        if (!Str(key))
                        {
                            ok = false;
                            break;
                        }
                        Space();
                        if (i >= t.size() || t[i] != ':')
                        {
                            ok = Fail("falta :");
                            break;
                        }
                        ++i;
                    }
                    Json v;
                    if (!Value(v))
                    {
                        ok = false;
                        break;
                    }
                    if (obj)
                        o.members.emplace_back(key, std::move(v));
                    else
                        o.items.push_back(std::move(v));
                    Space();
                    if (i < t.size() && t[i] == ',')
                        ++i;
                    else if (i < t.size() && t[i] != '}' && t[i] != ']')
                    {
                        ok = Fail("falta una coma");
                        break;
                    }
                }
            }
            else if (c == '"')
            {
                o.type = Json::String;
                ok = Str(o.s);
            }
            else if (t.compare(i, 4, "true") == 0)
                o = Json::Of(true), i += 4;
            else if (t.compare(i, 5, "false") == 0)
                o = Json::Of(false), i += 5;
            else if (t.compare(i, 4, "null") == 0)
                i += 4;
            else
            {
                const char* s = t.c_str() + i;
                char* e = nullptr;
                o.type = Json::Number;
                o.n = strtod(s, &e);
                if (e == s)
                    ok = Fail("valor no reconocido");
                i += e - s;
            }
            --depth;
            return ok;
        }
    };

    void Quote(std::string& o, const std::string& s)
    {
        o += '"';
        for (const char c : s)
            switch (c)
            {
            case '"': o += "\\\""; break;
            case '\\': o += "\\\\"; break;
            case '\n': o += "\\n"; break;
            case '\r': o += "\\r"; break;
            case '\t': o += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20)
                {
                    char buf[8];
                    snprintf(buf, sizeof(buf), "\\u%04x", c);
                    o += buf;
                }
                else
                    o += c;
            }
        o += '"';
    }
}

bool Json::Parse(const std::string& text, Json& out, std::string& error)
{
    Parser p{ text };
    if (text.compare(0, 3, "\xEF\xBB\xBF") == 0)
        p.i = 3;
    out = Json();
    if (!p.Value(out))
    {
        error = p.error;
        return false;
    }
    p.Space();
    if (p.i < text.size())
    {
        p.Fail("sobra texto al final");
        error = p.error;
        return false;
    }
    return true;
}

std::string Json::Dump(int indent) const
{
    const std::string pad(indent + 2, ' '), end(indent, ' ');
    std::string o;
    switch (type)
    {
    case Null: return "null";
    case Bool: return b ? "true" : "false";
    case Number:
    {
        char buf[32];
        if (n == std::floor(n) && std::fabs(n) < 1e15)
            snprintf(buf, sizeof(buf), "%.0f", n);
        else
            snprintf(buf, sizeof(buf), "%.10g", n);
        return buf;
    }
    case String: Quote(o, s); return o;
    case Array:
        if (items.empty())
            return "[]";
        o = "[\n";
        for (size_t k = 0; k < items.size(); ++k)
            o += pad + items[k].Dump(indent + 2) + (k + 1 < items.size() ? ",\n" : "\n");
        return o + end + "]";
    case Object:
        if (members.empty())
            return "{}";
        o = "{\n";
        for (size_t k = 0; k < members.size(); ++k)
        {
            o += pad;
            Quote(o, members[k].first);
            o += ": " + members[k].second.Dump(indent + 2) + (k + 1 < members.size() ? ",\n" : "\n");
        }
        return o + end + "}";
    }
    return o;
}
