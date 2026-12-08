// Small JSON tree: keeps the order of keys (and the ones we do not know) when the
// settings file is saved again. Accepts // and /* */ comments and trailing commas.
#pragma once
#include <string>
#include <utility>
#include <vector>

struct Json
{
    enum Type { Null, Bool, Number, String, Array, Object };
    Type type = Null;
    bool b = false;
    double n = 0;
    std::string s;  // UTF-8
    std::vector<Json> items;
    std::vector<std::pair<std::string, Json>> members;

    Json() = default;
    static Json Of(bool v) { Json j; j.type = Bool; j.b = v; return j; }
    static Json Of(int v) { Json j; j.type = Number; j.n = v; return j; }
    static Json Of(const std::string& v) { Json j; j.type = String; j.s = v; return j; }
    static Json MakeArray() { Json j; j.type = Array; return j; }
    static Json MakeObject() { Json j; j.type = Object; return j; }

    const Json* Find(const char* key) const;
    Json& At(const char* key);  // creates it (and turns this into an object)
    void Remove(const char* key);

    static bool Parse(const std::string& text, Json& out, std::string& error);  // error: "line N: ..."
    std::string Dump(int indent = 0) const;
};
