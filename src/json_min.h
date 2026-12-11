#pragma once

// A minimal JSON reader and writer, enough for the files this project reads and
// writes:
//
//   * `xfile_export.py`'s model JSON and `chr_unpack.py`'s character manifests
//     (read);
//   * the authored data under `data/` - the UI layout registry today, item and
//     fusion overrides later (read);
//   * the in-engine layout editor, which writes the layout back out (write).
//
// It is deliberately small - one value type, a recursive-descent parser, one
// serialiser, no third-party dependency.  `//` line comments are accepted on
// input so an authored file can carry prose, which strict JSON would reject;
// the writer emits plain JSON, so comments do not survive a save.
//
// Diagnostics matter here because mod files are hand-edited.  A parse failure
// reports a line and column rather than silently returning null, so a modder
// with a trailing comma is told where it is instead of wondering why their
// entry did not appear.

#include <cmath>
#include <cstddef>
#include <cstdio>
#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

namespace rec2 {

struct JsonValue {
    enum Type { Null, Bool, Number, String, Array, Object } type = Null;
    bool boolValue = false;
    double numberValue = 0.0;
    std::string stringValue;
    std::vector<JsonValue> arrayValue;
    std::vector<std::pair<std::string, JsonValue>> objectValue;

    const JsonValue* find(const char* key) const {
        if (type != Object) return nullptr;
        for (auto& kv : objectValue) {
            if (kv.first == key) return &kv.second;
        }
        return nullptr;
    }
    double number(size_t i, double fallback = 0.0) const {
        if (type != Array || i >= arrayValue.size()) return fallback;
        return arrayValue[i].numberValue;
    }
    // Convenience readers that tolerate a missing or wrongly-typed member, so
    // callers do not repeat the shape checks.  Deliberately not called
    // `number`: an int argument would be ambiguous with the array accessor
    // above, since `0` converts to both `size_t` and a null `const char*`.
    double num(const char* key, double fallback = 0.0) const {
        const JsonValue* v = find(key);
        return (v && v->type == Number) ? v->numberValue : fallback;
    }
    bool boolean(const char* key, bool fallback = false) const {
        const JsonValue* v = find(key);
        return (v && v->type == Bool) ? v->boolValue : fallback;
    }
    std::string string(const char* key, const char* fallback = "") const {
        const JsonValue* v = find(key);
        return (v && v->type == String) ? v->stringValue : std::string(fallback);
    }
};

namespace json_detail {

inline void appendUtf8(std::string& out, unsigned cp) {
    if (cp < 0x80) {
        out += (char)cp;
    } else if (cp < 0x800) {
        out += (char)(0xC0 | (cp >> 6));
        out += (char)(0x80 | (cp & 0x3F));
    } else {
        out += (char)(0xE0 | (cp >> 12));
        out += (char)(0x80 | ((cp >> 6) & 0x3F));
        out += (char)(0x80 | (cp & 0x3F));
    }
}

inline int hexDigit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// Minimal string escaping for the writer.  Control characters become \u00XX;
// UTF-8 bytes already in the string pass through unchanged, which is valid
// JSON and keeps non-ASCII names readable in the file.
inline void escapeTo(std::string& out, const std::string& s) {
    out += '"';
    for (char c : s) {
        switch (c) {
        case '"':  out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n";  break;
        case '\r': out += "\\r";  break;
        case '\t': out += "\\t";  break;
        default:
            if ((unsigned char)c < 0x20) {
                char buf[8];
                std::snprintf(buf, sizeof(buf), "\\u%04X", (unsigned)(unsigned char)c);
                out += buf;
            } else {
                out += c;
            }
            break;
        }
    }
    out += '"';
}

// Integral values print without a decimal point so coordinates and counts stay
// readable ("445", not "445.000000"); everything else uses six significant
// digits, which is enough for layout constants and avoids the long tail of a
// float round-trip ("-31.999999").
inline void appendNumber(std::string& out, double v) {
    if (v == (double)(long long)v && std::fabs(v) < 1e15) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%lld", (long long)v);
        out += buf;
        return;
    }
    char buf[40];
    std::snprintf(buf, sizeof(buf), "%.6g", v);
    out += buf;
}

inline void indentTo(std::string& out, int indent) {
    out.append((size_t)indent * 2, ' ');
}

inline void dumpTo(std::string& out, const JsonValue& v, bool pretty, int indent) {
    switch (v.type) {
    case JsonValue::Null:   out += "null";  break;
    case JsonValue::Bool:   out += v.boolValue ? "true" : "false"; break;
    case JsonValue::Number: appendNumber(out, v.numberValue); break;
    case JsonValue::String: escapeTo(out, v.stringValue); break;
    case JsonValue::Array: {
        if (v.arrayValue.empty()) { out += "[]"; break; }
        // An array of scalars stays on one line even in pretty mode.  A layout
        // rect is a tuple - [445, 945, 701, 1009] - and one number per line
        // makes the file four times taller for no gain in readability.
        bool flat = true;
        for (const JsonValue& item : v.arrayValue) {
            if (item.type == JsonValue::Array || item.type == JsonValue::Object) {
                flat = false;
                break;
            }
        }
        if (flat) {
            out += '[';
            for (size_t i = 0; i < v.arrayValue.size(); ++i) {
                if (i) out += ", ";
                dumpTo(out, v.arrayValue[i], false, 0);
            }
            out += ']';
            break;
        }
        out += '[';
        for (size_t i = 0; i < v.arrayValue.size(); ++i) {
            if (i) out += ',';
            if (pretty) { out += '\n'; indentTo(out, indent + 1); }
            dumpTo(out, v.arrayValue[i], pretty, indent + 1);
        }
        if (pretty) { out += '\n'; indentTo(out, indent); }
        out += ']';
        break;
    }
    case JsonValue::Object: {
        if (v.objectValue.empty()) { out += "{}"; break; }
        out += '{';
        for (size_t i = 0; i < v.objectValue.size(); ++i) {
            if (i) out += ',';
            if (pretty) { out += '\n'; indentTo(out, indent + 1); }
            escapeTo(out, v.objectValue[i].first);
            out += pretty ? ": " : ":";
            dumpTo(out, v.objectValue[i].second, pretty, indent + 1);
        }
        if (pretty) { out += '\n'; indentTo(out, indent); }
        out += '}';
        break;
    }
    }
}

} // namespace json_detail

class JsonParser {
public:
    // The text is held by value.  Callers parse literals and temporaries as
    // well as named strings, and a reference member would dangle as soon as the
    // declaration statement ended - which shows up as an error reported at
    // line 1, column 1 because the buffer is gone.  The files are small, so the
    // copy costs nothing.
    explicit JsonParser(std::string text) : m_text(std::move(text)), m_pos(0) {}

    // Returns a Null value on malformed input rather than throwing; callers
    // check the shape they need with find()/type, and check ok() first when the
    // input is hand-written (a mod file), so the message can be surfaced.
    JsonValue parse() {
        skipWs();
        JsonValue v = parseValue();
        skipWs();
        if (m_pos < m_text.size()) fail("trailing characters after the value");
        return v;
    }

    bool ok() const { return m_error.empty(); }
    const std::string& error() const { return m_error; }

private:
    std::string m_text;
    size_t m_pos;
    std::string m_error;

    // Records the first failure only; later ones are consequences of it.  The
    // position is turned into a 1-based line and column immediately because
    // m_pos keeps moving afterwards.
    bool fail(const char* what) {
        if (!m_error.empty()) return false;
        int line = 1, col = 1;
        for (size_t i = 0; i < m_pos && i < m_text.size(); ++i) {
            if (m_text[i] == '\n') { ++line; col = 1; } else { ++col; }
        }
        char buf[64];
        std::snprintf(buf, sizeof(buf), "line %d, column %d: ", line, col);
        m_error = buf;
        m_error += what;
        return false;
    }

    void skipWs() {
        while (m_pos < m_text.size()) {
            const char c = m_text[m_pos];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                ++m_pos;
            } else if (c == '/' && m_pos + 1 < m_text.size() && m_text[m_pos + 1] == '/') {
                while (m_pos < m_text.size() && m_text[m_pos] != '\n') ++m_pos;
            } else {
                break;
            }
        }
    }

    JsonValue parseValue() {
        skipWs();
        if (m_pos >= m_text.size()) { fail("unexpected end of input"); return JsonValue(); }
        const char c = m_text[m_pos];
        if (c == '{') return parseObject();
        if (c == '[') return parseArray();
        if (c == '"') return parseString();
        if (c == '-' || (c >= '0' && c <= '9')) return parseNumber();
        if (c == 't' || c == 'f' || c == 'n') return parseLiteral();
        fail("unexpected character (expected a value)");
        ++m_pos;   // make progress so the caller cannot spin
        return JsonValue();
    }

    JsonValue parseObject() {
        JsonValue v;
        v.type = JsonValue::Object;
        ++m_pos;   // '{'
        skipWs();
        if (m_pos < m_text.size() && m_text[m_pos] == '}') { ++m_pos; return v; }
        while (true) {
            skipWs();
            if (m_pos >= m_text.size()) { fail("unterminated object (expected '}')"); break; }
            if (m_text[m_pos] != '"') { fail("expected a quoted key"); break; }
            std::string key = parseString().stringValue;
            skipWs();
            if (m_pos >= m_text.size() || m_text[m_pos] != ':') {
                fail("expected ':' after a key");
                break;
            }
            ++m_pos;
            v.objectValue.emplace_back(std::move(key), parseValue());
            if (!ok()) break;
            skipWs();
            if (m_pos < m_text.size() && m_text[m_pos] == ',') { ++m_pos; continue; }
            if (m_pos < m_text.size() && m_text[m_pos] == '}') { ++m_pos; break; }
            fail("expected ',' or '}'");
            break;
        }
        return v;
    }

    JsonValue parseArray() {
        JsonValue v;
        v.type = JsonValue::Array;
        ++m_pos;   // '['
        skipWs();
        if (m_pos < m_text.size() && m_text[m_pos] == ']') { ++m_pos; return v; }
        while (true) {
            v.arrayValue.push_back(parseValue());
            if (!ok()) break;
            skipWs();
            if (m_pos < m_text.size() && m_text[m_pos] == ',') { ++m_pos; continue; }
            if (m_pos < m_text.size() && m_text[m_pos] == ']') { ++m_pos; break; }
            if (m_pos >= m_text.size()) fail("unterminated array (expected ']')");
            else fail("expected ',' or ']'");
            break;
        }
        return v;
    }

    JsonValue parseString() {
        JsonValue v;
        v.type = JsonValue::String;
        ++m_pos;   // opening quote
        std::string s;
        bool closed = false;
        while (m_pos < m_text.size()) {
            const char c = m_text[m_pos++];
            if (c == '"') { closed = true; break; }
            if (c != '\\') { s += c; continue; }
            if (m_pos >= m_text.size()) break;
            const char e = m_text[m_pos++];
            switch (e) {
            case '"':  s += '"';  break;
            case '\\': s += '\\'; break;
            case '/':  s += '/';  break;
            case 'n':  s += '\n'; break;
            case 't':  s += '\t'; break;
            case 'r':  s += '\r'; break;
            case 'b':  s += '\b'; break;
            case 'f':  s += '\f'; break;
            case 'u': {
                // BMP only.  A surrogate pair would need the second escape to
                // complete the code point; layout and item data never uses the
                // astral planes, so an unpaired half becomes U+FFFD rather than
                // corrupting the string.
                unsigned cp = 0;
                bool ok = true;
                for (int i = 0; i < 4; ++i) {
                    if (m_pos >= m_text.size()) { ok = false; break; }
                    const int d = json_detail::hexDigit(m_text[m_pos++]);
                    if (d < 0) { ok = false; break; }
                    cp = (cp << 4) | (unsigned)d;
                }
                if (!ok) { fail("bad \\u escape"); return v; }
                if (cp >= 0xD800 && cp <= 0xDFFF) cp = 0xFFFD;
                json_detail::appendUtf8(s, cp);
                break;
            }
            default: s += e; break;
            }
        }
        if (!closed) { fail("unterminated string"); return v; }
        v.stringValue = std::move(s);
        return v;
    }

    JsonValue parseNumber() {
        JsonValue v;
        v.type = JsonValue::Number;
        const size_t start = m_pos;
        if (m_text[m_pos] == '-') ++m_pos;
        auto digits = [&] {
            while (m_pos < m_text.size() && m_text[m_pos] >= '0' && m_text[m_pos] <= '9') ++m_pos;
        };
        digits();
        if (m_pos < m_text.size() && m_text[m_pos] == '.') { ++m_pos; digits(); }
        if (m_pos < m_text.size() && (m_text[m_pos] == 'e' || m_text[m_pos] == 'E')) {
            ++m_pos;
            if (m_pos < m_text.size() && (m_text[m_pos] == '+' || m_text[m_pos] == '-')) ++m_pos;
            digits();
        }
        try {
            v.numberValue = std::stod(m_text.substr(start, m_pos - start));
        } catch (...) {
            fail("malformed number");
        }
        return v;
    }

    JsonValue parseLiteral() {
        JsonValue v;
        if (m_text.compare(m_pos, 4, "true") == 0) {
            v.type = JsonValue::Bool;
            v.boolValue = true;
            m_pos += 4;
        } else if (m_text.compare(m_pos, 5, "false") == 0) {
            v.type = JsonValue::Bool;
            m_pos += 5;
        } else if (m_text.compare(m_pos, 4, "null") == 0) {
            m_pos += 4;
        } else {
            fail("expected true, false or null");
        }
        return v;
    }
};

// ---- writer ---------------------------------------------------------------

// Serialises a value.  `pretty` adds newlines and two-space indentation, which
// is what the layout editor saves: the file is meant to be read and edited by
// hand, and a diff of it should be legible.
inline std::string JsonDump(const JsonValue& v, bool pretty = true) {
    std::string out;
    json_detail::dumpTo(out, v, pretty, 0);
    if (pretty) out += '\n';
    return out;
}

// Small builders so callers do not hand-assemble the tagged union.
inline JsonValue JsonNum(double v) {
    JsonValue j;
    j.type = JsonValue::Number;
    j.numberValue = v;
    return j;
}

inline JsonValue JsonStr(std::string s) {
    JsonValue j;
    j.type = JsonValue::String;
    j.stringValue = std::move(s);
    return j;
}

inline JsonValue JsonBool(bool b) {
    JsonValue j;
    j.type = JsonValue::Bool;
    j.boolValue = b;
    return j;
}

inline JsonValue JsonArray(std::initializer_list<JsonValue> items) {
    JsonValue j;
    j.type = JsonValue::Array;
    j.arrayValue.assign(items.begin(), items.end());
    return j;
}

inline JsonValue JsonObject() {
    JsonValue j;
    j.type = JsonValue::Object;
    return j;
}

// Adds or replaces a member; returns the object so calls can chain.
inline JsonValue& JsonSet(JsonValue& obj, const char* key, JsonValue v) {
    if (obj.type != JsonValue::Object) obj.type = JsonValue::Object;
    for (auto& kv : obj.objectValue) {
        if (kv.first == key) { kv.second = std::move(v); return obj; }
    }
    obj.objectValue.emplace_back(key, std::move(v));
    return obj;
}

} // namespace rec

