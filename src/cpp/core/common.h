// Shared helpers: byte buffers, little/big endian reads, text formatting, files, hex patterns.
#pragma once

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

using u8 = uint8_t;
using u16 = uint16_t;
using u32 = uint32_t;
using u64 = uint64_t;
using s8 = int8_t;
using s16 = int16_t;
using s32 = int32_t;
using s64 = int64_t;
using Bytes = std::vector<u8>;
using Lines = std::vector<std::string>;
using Progress = std::function<void(const std::string&)>;

// An error shown to the user (Python's ValueError / RuntimeError).
struct Error : std::runtime_error {
    explicit Error(const std::string& text) : std::runtime_error(text) {}
};

std::string fmt(const char* format, ...)
#ifdef __GNUC__
    __attribute__((format(gnu_printf, 1, 2)))
#endif
    ;

inline u16 le16(const u8* p) { return u16(p[0] | p[1] << 8); }
inline u32 le24(const u8* p) { return u32(p[0] | p[1] << 8 | p[2] << 16); }
inline u32 le32(const u8* p) { return u32(p[0] | p[1] << 8 | p[2] << 16 | u32(p[3]) << 24); }
inline u16 be16(const u8* p) { return u16(p[0] << 8 | p[1]); }
inline u32 be24(const u8* p) { return u32(p[0] << 16 | p[1] << 8 | p[2]); }
inline u32 be32(const u8* p) { return u32(u32(p[0]) << 24 | p[1] << 16 | p[2] << 8 | p[3]); }
inline u64 be64(const u8* p) { return u64(be32(p)) << 32 | be32(p + 4); }
inline u64 le64(const u8* p) { return u64(le32(p + 4)) << 32 | le32(p); }

// Bounds-checked reads of a buffer (0 past the end, as a missing byte would be).
inline u8 at8(const Bytes& b, size_t i) { return i < b.size() ? b[i] : 0; }
inline u16 at16(const Bytes& b, size_t i) { return u16(at8(b, i) | at8(b, i + 1) << 8); }

// Files (paths are UTF-8; Windows wide-character APIs underneath).
Bytes read_file(const std::string& path);
Bytes read_file_part(const std::string& path, u64 offset, size_t size);
u64 file_size(const std::string& path);
bool file_exists(const std::string& path);
bool write_file(const std::string& path, const void* data, size_t size);
std::string read_text(const std::string& path);
std::vector<std::string> list_dir(const std::string& folder);   // file names only
std::string path_name(const std::string& path);                // "C:/a/b.sfc" -> "b.sfc"
std::string path_stem(const std::string& path);                // -> "b"
std::string path_ext(const std::string& path);                 // -> ".sfc" (lower case)
std::string path_parent(const std::string& path);              // -> "C:/a"
std::string path_join(const std::string& a, const std::string& b);
std::string exe_folder();                                      // where the program's files are
std::string lower(std::string s);
std::string upper(std::string s);
std::string trim(const std::string& s);
bool starts_with(const std::string& s, const std::string& prefix);
bool ends_with(const std::string& s, const std::string& suffix);
std::string latin1_to_utf8(const u8* p, size_t n);
std::string title_case(const std::string& s);   // Python's str.title()
std::string join(const Lines& parts, const std::string& sep);
std::string thousands(long long n);            // 1234567 -> "1,234,567"

std::wstring widen(const std::string& s);
std::string narrow(const std::wstring& s);

// A file mapped into memory, read only (big cartridges: DS, 3DS, Wii discs).
class MappedFile {
public:
    explicit MappedFile(const std::string& path);   // throws Error
    ~MappedFile();
    MappedFile(const MappedFile&) = delete;
    MappedFile& operator=(const MappedFile&) = delete;
    const u8* data() const { return data_; }
    size_t size() const { return size_; }

private:
    void* file_ = nullptr;
    void* mapping_ = nullptr;
    const u8* data_ = nullptr;
    size_t size_ = 0;
};

// Hex patterns with "??" wildcards, as VGMTrans writes them ("8d 00 f7 ?? 3a").
struct Pattern {
    std::vector<int> bytes;   // -1 = any
    explicit Pattern(const std::string& text);
};
// First match at or after `start` within [start, end), or -1.
long find_pattern(const u8* data, size_t size, const Pattern& p, size_t start = 0);
long find_pattern(const Bytes& data, const std::string& pattern, size_t start = 0, size_t end = SIZE_MAX);
long find_bytes(const Bytes& data, const u8* needle, size_t n, size_t start = 0);
long find_bytes(const Bytes& data, const std::string& needle, size_t start = 0);
Bytes from_hex(const std::string& hex);

// SHA-1 (cache keys are the same as the Python version's) and MD5 (names tables).
std::string sha1_hex(const u8* data, size_t n);
std::string md5_hex(const u8* data, size_t n);

// Copies [from, from+n) of src into dst at `to`, clipped to both buffers (Python slice stores).
inline void put(Bytes& dst, size_t to, const u8* src, size_t n) {
    if (to >= dst.size()) return;
    if (to + n > dst.size()) n = dst.size() - to;
    memcpy(dst.data() + to, src, n);
}
inline void put(Bytes& dst, size_t to, const Bytes& src, size_t from, size_t n) {
    if (from >= src.size()) return;
    if (from + n > src.size()) n = src.size() - from;
    put(dst, to, src.data() + from, n);
}
