// A small JSON reader and writer (the name tables, profiles, settings and cache files).
#pragma once

#include <map>
#include <string>
#include <utility>
#include <vector>

class Json {
public:
    enum Type { Null, Bool, Number, String, Array, Object };

    Json() = default;
    Json(bool b) : type_(Bool), bool_(b) {}
    Json(int n) : type_(Number), num_(n), int_(true) {}
    Json(long long n) : type_(Number), num_((double)n), int_(true) {}
    Json(double n) : type_(Number), num_(n) {}
    Json(const char* s) : type_(String), str_(s) {}
    Json(std::string s) : type_(String), str_(std::move(s)) {}
    static Json array() { Json j; j.type_ = Array; return j; }
    static Json object() { Json j; j.type_ = Object; return j; }

    static Json parse(const std::string& text);          // throws Error
    static Json load(const std::string& path);           // Null if missing or bad
    std::string dump(int indent = -1) const;

    Type type() const { return type_; }
    bool is_null() const { return type_ == Null; }
    bool is_object() const { return type_ == Object; }
    bool is_array() const { return type_ == Array; }
    bool is_string() const { return type_ == String; }
    bool is_number() const { return type_ == Number; }
    bool is_float() const { return type_ == Number && !int_; }   // written with a point, as Python's floats

    double num(double fallback = 0) const { return type_ == Number ? num_ : fallback; }
    long long integer(long long fallback = 0) const { return type_ == Number ? (long long)num_ : fallback; }
    bool boolean(bool fallback = false) const { return type_ == Bool ? bool_ : fallback; }
    const std::string& str() const { return str_; }
    std::string str(const std::string& fallback) const { return type_ == String ? str_ : fallback; }

    // Arrays
    size_t size() const { return type_ == Array ? items_.size() : type_ == Object ? keys_.size() : 0; }
    const Json& operator[](size_t i) const;
    const Json& operator[](int i) const { return (*this)[(size_t)i]; }
    void push(Json v);
    const std::vector<Json>& items() const { return items_; }

    // Objects (keys keep their order, as Python's dicts do)
    bool has(const std::string& key) const;
    const Json& operator[](const std::string& key) const;   // Null when missing
    const Json& operator[](const char* key) const { return (*this)[std::string(key)]; }
    Json& set(const std::string& key, Json v);
    const std::vector<std::string>& keys() const { return keys_; }
    void erase(const std::string& key);

private:
    Type type_ = Null;
    bool bool_ = false;
    double num_ = 0;
    bool int_ = false;
    std::string str_;
    std::vector<Json> items_;               // array items, or object values in key order
    std::vector<std::string> keys_;
    std::map<std::string, size_t> index_;
    void dump_to(std::string& out, int indent, int depth) const;
    friend struct JsonParser;
};
