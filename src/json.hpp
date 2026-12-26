// SPDX-License-Identifier: GPL-3.0-or-later
// uperf-open: minimal JSON reader (no external deps, enough for our config).
#pragma once
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>
#include <cstdlib>
#include <cstring>

namespace json {

struct Value {
    enum Type { Null, Bool, Number, String, Array, Object } type = Null;
    bool b = false;
    double n = 0;
    std::string s;
    std::vector<Value> a;
    std::vector<std::pair<std::string, Value>> o;  // keeps file order

    bool isNull() const { return type == Null; }
    bool isObject() const { return type == Object; }
    bool isArray() const { return type == Array; }
    bool isString() const { return type == String; }
    bool isNumber() const { return type == Number; }
    bool isBool() const { return type == Bool; }

    const Value* get(const std::string& k) const {
        if (type != Object) return nullptr;
        for (auto& kv : o)
            if (kv.first == k) return &kv.second;
        return nullptr;
    }
    const Value& operator[](const std::string& k) const {
        static Value nil;
        auto p = get(k);
        return p ? *p : nil;
    }
    double num(double def = 0) const { return type == Number ? n : (type == Bool ? (b ? 1 : 0) : def); }
    bool boolean(bool def = false) const { return type == Bool ? b : (type == Number ? n != 0 : def); }
    std::string str(const std::string& def = "") const { return type == String ? s : def; }
};

class Parser {
public:
    explicit Parser(const std::string& t) : t_(t) {}
    Value parse() {
        ws();
        Value v = value();
        ws();
        if (i_ != t_.size()) fail("trailing characters");
        return v;
    }

private:
    const std::string& t_;
    size_t i_ = 0;

    [[noreturn]] void fail(const char* m) {
        size_t line = 1;
        for (size_t k = 0; k < i_ && k < t_.size(); k++)
            if (t_[k] == '\n') line++;
        throw std::runtime_error(std::string("json: ") + m + " at line " + std::to_string(line));
    }
    void ws() {
        for (;;) {
            while (i_ < t_.size() && (t_[i_] == ' ' || t_[i_] == '\t' || t_[i_] == '\n' || t_[i_] == '\r')) i_++;
            // allow // line comments for hand-edited configs
            if (i_ + 1 < t_.size() && t_[i_] == '/' && t_[i_ + 1] == '/') {
                while (i_ < t_.size() && t_[i_] != '\n') i_++;
                continue;
            }
            break;
        }
    }
    Value value() {
        if (i_ >= t_.size()) fail("unexpected end");
        char c = t_[i_];
        if (c == '{') return object();
        if (c == '[') return array();
        if (c == '"') {
            Value v;
            v.type = Value::String;
            v.s = string();
            return v;
        }
        if (c == 't' && t_.compare(i_, 4, "true") == 0) {
            i_ += 4;
            Value v;
            v.type = Value::Bool;
            v.b = true;
            return v;
        }
        if (c == 'f' && t_.compare(i_, 5, "false") == 0) {
            i_ += 5;
            Value v;
            v.type = Value::Bool;
            return v;
        }
        if (c == 'n' && t_.compare(i_, 4, "null") == 0) {
            i_ += 4;
            return Value();
        }
        if (c == '-' || (c >= '0' && c <= '9')) {
            const char* st = t_.c_str() + i_;
            char* end = nullptr;
            double d = strtod(st, &end);
            if (end == st) fail("bad number");
            i_ += end - st;
            Value v;
            v.type = Value::Number;
            v.n = d;
            return v;
        }
        fail("unexpected character");
    }
    std::string string() {
        std::string r;
        i_++;  // "
        while (i_ < t_.size() && t_[i_] != '"') {
            char c = t_[i_++];
            if (c == '\\') {
                if (i_ >= t_.size()) fail("bad escape");
                char e = t_[i_++];
                switch (e) {
                    case 'n': r += '\n'; break;
                    case 't': r += '\t'; break;
                    case 'r': r += '\r'; break;
                    case 'b': r += '\b'; break;
                    case 'f': r += '\f'; break;
                    case 'u': {
                        if (i_ + 4 > t_.size()) fail("bad \\u");
                        unsigned cp = strtoul(t_.substr(i_, 4).c_str(), nullptr, 16);
                        i_ += 4;
                        if (cp < 0x80) r += (char)cp;
                        else if (cp < 0x800) { r += (char)(0xC0 | (cp >> 6)); r += (char)(0x80 | (cp & 0x3F)); }
                        else { r += (char)(0xE0 | (cp >> 12)); r += (char)(0x80 | ((cp >> 6) & 0x3F)); r += (char)(0x80 | (cp & 0x3F)); }
                        break;
                    }
                    default: r += e;
                }
            } else {
                r += c;
            }
        }
        if (i_ >= t_.size()) fail("unterminated string");
        i_++;
        return r;
    }
    Value array() {
        Value v;
        v.type = Value::Array;
        i_++;
        ws();
        if (i_ < t_.size() && t_[i_] == ']') { i_++; return v; }
        for (;;) {
            ws();
            v.a.push_back(value());
            ws();
            if (i_ >= t_.size()) fail("unterminated array");
            if (t_[i_] == ',') { i_++; ws(); if (i_ < t_.size() && t_[i_] == ']') { i_++; return v; } continue; }
            if (t_[i_] == ']') { i_++; return v; }
            fail("expected , or ]");
        }
    }
    Value object() {
        Value v;
        v.type = Value::Object;
        i_++;
        ws();
        if (i_ < t_.size() && t_[i_] == '}') { i_++; return v; }
        for (;;) {
            ws();
            if (i_ >= t_.size() || t_[i_] != '"') fail("expected key");
            std::string k = string();
            ws();
            if (i_ >= t_.size() || t_[i_] != ':') fail("expected :");
            i_++;
            ws();
            v.o.emplace_back(k, value());
            ws();
            if (i_ >= t_.size()) fail("unterminated object");
            if (t_[i_] == ',') { i_++; ws(); if (i_ < t_.size() && t_[i_] == '}') { i_++; return v; } continue; }
            if (t_[i_] == '}') { i_++; return v; }
            fail("expected , or }");
        }
    }
};

inline Value parse(const std::string& text) { return Parser(text).parse(); }

}  // namespace json
