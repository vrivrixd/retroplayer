#include "json.h"

#include <cmath>

#include "common.h"

static const Json NOTHING;

const Json& Json::operator[](size_t i) const { return type_ == Array && i < items_.size() ? items_[i] : NOTHING; }

void Json::push(Json v) {
    if (type_ != Array) { *this = array(); }
    items_.push_back(std::move(v));
}

bool Json::has(const std::string& key) const { return type_ == Object && index_.count(key); }

const Json& Json::operator[](const std::string& key) const {
    if (type_ != Object) return NOTHING;
    auto it = index_.find(key);
    return it == index_.end() ? NOTHING : items_[it->second];
}

Json& Json::set(const std::string& key, Json v) {
    if (type_ != Object) *this = object();
    auto it = index_.find(key);
    if (it != index_.end()) return items_[it->second] = std::move(v);
    index_[key] = items_.size();
    keys_.push_back(key);
    items_.push_back(std::move(v));
    return items_.back();
}

void Json::erase(const std::string& key) {
    auto it = index_.find(key);
    if (it == index_.end()) return;
    size_t at = it->second;
    items_.erase(items_.begin() + at);
    keys_.erase(keys_.begin() + at);
    index_.clear();
    for (size_t i = 0; i < keys_.size(); i++) index_[keys_[i]] = i;
}

struct JsonParser {
    const std::string& s;
    size_t i = 0;

    void space() {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\n' || s[i] == '\r' || s[i] == '\t')) i++;
    }
    [[noreturn]] void fail() { throw Error(fmt("bad JSON at character %zu", i)); }

    static void utf8(std::string& out, unsigned c) {
        if (c < 0x80) out += char(c);
        else if (c < 0x800) { out += char(0xC0 | c >> 6); out += char(0x80 | (c & 0x3F)); }
        else if (c < 0x10000) {
            out += char(0xE0 | c >> 12); out += char(0x80 | (c >> 6 & 0x3F)); out += char(0x80 | (c & 0x3F));
        } else {
            out += char(0xF0 | c >> 18); out += char(0x80 | (c >> 12 & 0x3F));
            out += char(0x80 | (c >> 6 & 0x3F)); out += char(0x80 | (c & 0x3F));
        }
    }

    unsigned hex4() {
        if (i + 4 > s.size()) fail();
        unsigned v = (unsigned)strtoul(s.substr(i, 4).c_str(), nullptr, 16);
        i += 4;
        return v;
    }

    std::string string() {
        if (s[i] != '"') fail();
        i++;
        std::string out;
        while (i < s.size() && s[i] != '"') {
            char c = s[i++];
            if (c != '\\') { out += c; continue; }
            if (i >= s.size()) fail();
            char e = s[i++];
            switch (e) {
                case 'n': out += '\n'; break;
                case 't': out += '\t'; break;
                case 'r': out += '\r'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'u': {
                    unsigned c1 = hex4();
                    if (c1 >= 0xD800 && c1 < 0xDC00 && i + 6 <= s.size() && s[i] == '\\' && s[i + 1] == 'u') {
                        i += 2;
                        unsigned c2 = hex4();
                        c1 = 0x10000 + ((c1 - 0xD800) << 10) + (c2 - 0xDC00);
                    }
                    utf8(out, c1);
                    break;
                }
                default: out += e;
            }
        }
        if (i >= s.size()) fail();
        i++;
        return out;
    }

    Json value() {
        space();
        if (i >= s.size()) fail();
        char c = s[i];
        if (c == '{') {
            i++;
            Json o = Json::object();
            space();
            if (s[i] == '}') { i++; return o; }
            for (;;) {
                space();
                std::string k = string();
                space();
                if (s[i++] != ':') fail();
                o.set(k, value());
                space();
                if (s[i] == ',') { i++; continue; }
                if (s[i] == '}') { i++; return o; }
                fail();
            }
        }
        if (c == '[') {
            i++;
            Json a = Json::array();
            space();
            if (s[i] == ']') { i++; return a; }
            for (;;) {
                a.items_.push_back(value());
                space();
                if (s[i] == ',') { i++; continue; }
                if (s[i] == ']') { i++; return a; }
                fail();
            }
        }
        if (c == '"') return Json(string());
        if (!s.compare(i, 4, "true")) { i += 4; return Json(true); }
        if (!s.compare(i, 5, "false")) { i += 5; return Json(false); }
        if (!s.compare(i, 4, "null")) { i += 4; return Json(); }
        if (!s.compare(i, 3, "NaN")) { i += 3; return Json(NAN); }
        char* end = nullptr;
        double d = strtod(s.c_str() + i, &end);
        if (end == s.c_str() + i) fail();
        std::string text(s.c_str() + i, (const char*)end);
        i = end - s.c_str();
        if (text.find_first_of(".eE") == std::string::npos) return Json((long long)d);
        return Json(d);
    }
};

Json Json::parse(const std::string& text) {
    JsonParser p{text};
    Json v = p.value();
    return v;
}

Json Json::load(const std::string& path) {
    try {
        if (!file_exists(path)) return Json();
        return parse(read_text(path));
    } catch (...) {
        return Json();
    }
}

static void quote(std::string& out, const std::string& s) {
    out += '"';
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) out += fmt("\\u%04x", c);
                else out += char(c);
        }
    }
    out += '"';
}

void Json::dump_to(std::string& out, int indent, int depth) const {
    auto newline = [&](int d) {
        if (indent < 0) return;
        out += '\n';
        out.append((size_t)(indent * d), ' ');
    };
    switch (type_) {
        case Null: out += "null"; break;
        case Bool: out += bool_ ? "true" : "false"; break;
        case Number:
            if (std::floor(num_) == num_ && std::fabs(num_) < 1e15) out += fmt("%lld", (long long)num_);
            else out += fmt("%.17g", num_);
            break;
        case String: quote(out, str_); break;
        case Array:
            out += '[';
            for (size_t k = 0; k < items_.size(); k++) {
                if (k) out += indent < 0 ? ", " : ",";
                newline(depth + 1);
                items_[k].dump_to(out, indent, depth + 1);
            }
            if (!items_.empty()) newline(depth);
            out += ']';
            break;
        case Object:
            out += '{';
            for (size_t k = 0; k < keys_.size(); k++) {
                if (k) out += indent < 0 ? ", " : ",";
                newline(depth + 1);
                quote(out, keys_[k]);
                out += ": ";
                items_[k].dump_to(out, indent, depth + 1);
            }
            if (!keys_.empty()) newline(depth);
            out += '}';
            break;
    }
}

std::string Json::dump(int indent) const {
    std::string out;
    dump_to(out, indent, 0);
    return out;
}
