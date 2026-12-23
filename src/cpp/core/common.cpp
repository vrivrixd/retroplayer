#include "common.h"

#include <windows.h>

#include <algorithm>
#include <cstdarg>

std::string fmt(const char* format, ...) {
    va_list args;
    va_start(args, format);
    char small[512];
    va_list copy;
    va_copy(copy, args);
    int n = vsnprintf(small, sizeof small, format, copy);
    va_end(copy);
    std::string out;
    if (n < (int)sizeof small) {
        out.assign(small, n < 0 ? 0 : n);
    } else {
        out.resize(n);
        vsnprintf(&out[0], n + 1, format, args);
    }
    va_end(args);
    return out;
}

std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}

std::string narrow(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, 0);
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}

static HANDLE open_read(const std::string& path) {
    return CreateFileW(widen(path).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                       FILE_ATTRIBUTE_NORMAL, nullptr);
}

u64 file_size(const std::string& path) {
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!GetFileAttributesExW(widen(path).c_str(), GetFileExInfoStandard, &a)) return 0;
    return (u64)a.nFileSizeHigh << 32 | a.nFileSizeLow;
}

bool file_exists(const std::string& path) {
    DWORD a = GetFileAttributesW(widen(path).c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

Bytes read_file_part(const std::string& path, u64 offset, size_t size) {
    HANDLE h = open_read(path);
    if (h == INVALID_HANDLE_VALUE) throw Error("could not open " + path);
    LARGE_INTEGER at;
    at.QuadPart = (LONGLONG)offset;
    SetFilePointerEx(h, at, nullptr, FILE_BEGIN);
    Bytes out(size);
    size_t done = 0;
    while (done < size) {
        DWORD chunk = (DWORD)std::min<size_t>(size - done, 1 << 30), got = 0;
        if (!ReadFile(h, out.data() + done, chunk, &got, nullptr) || got == 0) break;
        done += got;
    }
    CloseHandle(h);
    out.resize(done);
    return out;
}

Bytes read_file(const std::string& path) {
    if (!file_exists(path)) throw Error("could not open " + path);
    return read_file_part(path, 0, (size_t)file_size(path));
}

MappedFile::MappedFile(const std::string& path) {
    HANDLE h = CreateFileW(widen(path).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) throw Error("could not open " + path);
    file_ = h;
    LARGE_INTEGER size;
    GetFileSizeEx(h, &size);
    size_ = (size_t)size.QuadPart;
    if (!size_) return;
    mapping_ = CreateFileMappingW(h, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (!mapping_) throw Error("could not read " + path);
    data_ = (const u8*)MapViewOfFile(mapping_, FILE_MAP_READ, 0, 0, 0);
    if (!data_) throw Error("could not read " + path);
}

MappedFile::~MappedFile() {
    if (data_) UnmapViewOfFile(data_);
    if (mapping_) CloseHandle(mapping_);
    if (file_) CloseHandle(file_);
}

std::string read_text(const std::string& path) {
    Bytes b = read_file(path);
    size_t skip = b.size() >= 3 && b[0] == 0xEF && b[1] == 0xBB && b[2] == 0xBF ? 3 : 0;
    return std::string(b.begin() + skip, b.end());
}

bool write_file(const std::string& path, const void* data, size_t size) {
    HANDLE h = CreateFileW(widen(path).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    const u8* p = (const u8*)data;
    bool ok = true;
    while (size) {
        DWORD chunk = (DWORD)std::min<size_t>(size, 1 << 30), wrote = 0;
        if (!WriteFile(h, p, chunk, &wrote, nullptr) || !wrote) { ok = false; break; }
        p += wrote;
        size -= wrote;
    }
    CloseHandle(h);
    return ok;
}

std::vector<std::string> list_dir(const std::string& folder) {
    std::vector<std::string> out;
    WIN32_FIND_DATAW d;
    HANDLE h = FindFirstFileW(widen(path_join(folder, "*")).c_str(), &d);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        if (!(d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) out.push_back(narrow(d.cFileName));
    } while (FindNextFileW(h, &d));
    FindClose(h);
    std::sort(out.begin(), out.end());
    return out;
}

static size_t last_sep(const std::string& p) {
    size_t a = p.find_last_of("/\\");
    return a;
}

std::string path_name(const std::string& p) {
    size_t a = last_sep(p);
    return a == std::string::npos ? p : p.substr(a + 1);
}

std::string path_stem(const std::string& p) {
    std::string n = path_name(p);
    size_t dot = n.rfind('.');
    return dot == std::string::npos || dot == 0 ? n : n.substr(0, dot);
}

std::string path_ext(const std::string& p) {
    std::string n = path_name(p);
    size_t dot = n.rfind('.');
    return dot == std::string::npos || dot == 0 ? "" : lower(n.substr(dot));
}

std::string path_parent(const std::string& p) {
    size_t a = last_sep(p);
    return a == std::string::npos ? "." : p.substr(0, a);
}

std::string path_join(const std::string& a, const std::string& b) {
    if (a.empty()) return b;
    char last = a.back();
    return last == '/' || last == '\\' ? a + b : a + "\\" + b;
}

std::string exe_folder() {
    wchar_t buf[MAX_PATH * 2];
    DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH * 2);
    return path_parent(narrow(std::wstring(buf, n)));
}

std::string lower(std::string s) {
    for (char& c : s) if (c >= 'A' && c <= 'Z') c = char(c + 32);
    return s;
}

std::string upper(std::string s) {
    for (char& c : s) if (c >= 'a' && c <= 'z') c = char(c - 32);
    return s;
}

std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (unsigned char)s[a] <= ' ') a++;
    while (b > a && (unsigned char)s[b - 1] <= ' ') b--;
    return s.substr(a, b - a);
}

bool starts_with(const std::string& s, const std::string& p) { return s.compare(0, p.size(), p) == 0; }
bool ends_with(const std::string& s, const std::string& p) {
    return s.size() >= p.size() && s.compare(s.size() - p.size(), p.size(), p) == 0;
}

std::string latin1_to_utf8(const u8* p, size_t n) {
    std::string out;
    for (size_t i = 0; i < n; i++) {
        u8 c = p[i];
        if (c < 0x80) out += char(c);
        else { out += char(0xC0 | c >> 6); out += char(0x80 | (c & 0x3F)); }
    }
    return out;
}

std::string title_case(const std::string& s) {
    std::string out = s;
    bool previous_letter = false;
    for (char& c : out) {
        bool letter = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        if (letter) c = previous_letter ? (char)tolower(c) : (char)toupper(c);
        previous_letter = letter;
    }
    return out;
}

std::string join(const Lines& parts, const std::string& sep) {
    std::string out;
    for (size_t i = 0; i < parts.size(); i++) {
        if (i) out += sep;
        out += parts[i];
    }
    return out;
}

std::string thousands(long long n) {
    std::string digits = std::to_string(n < 0 ? -n : n), out;
    for (size_t i = 0; i < digits.size(); i++) {
        if (i && (digits.size() - i) % 3 == 0) out += ',';
        out += digits[i];
    }
    return n < 0 ? "-" + out : out;
}

// ------------------------------------------------------------------ patterns

Pattern::Pattern(const std::string& text) {
    size_t i = 0;
    while (i < text.size()) {
        while (i < text.size() && text[i] == ' ') i++;
        if (i + 1 >= text.size() + 1 || i >= text.size()) break;
        std::string tok = text.substr(i, 2);
        i += 2;
        bytes.push_back(tok == "??" ? -1 : (int)strtol(tok.c_str(), nullptr, 16));
    }
}

long find_pattern(const u8* data, size_t size, const Pattern& p, size_t start) {
    size_t n = p.bytes.size();
    if (!n || size < n) return -1;
    // The first fixed byte, found with memchr, then the rest compared.
    size_t anchor = 0;
    while (anchor < n && p.bytes[anchor] < 0) anchor++;
    for (size_t at = start; at + n <= size;) {
        if (anchor < n) {
            const void* hit = memchr(data + at + anchor, p.bytes[anchor], size - n + 1 - at);
            if (!hit) return -1;
            at = (const u8*)hit - data - anchor;
        }
        size_t k = 0;
        while (k < n && (p.bytes[k] < 0 || data[at + k] == p.bytes[k])) k++;
        if (k == n) return (long)at;
        at++;
    }
    return -1;
}

long find_pattern(const Bytes& data, const std::string& pattern, size_t start, size_t end) {
    Pattern p(pattern);
    size_t size = std::min(end, data.size());
    if (start >= size) return -1;
    return find_pattern(data.data(), size, p, start);
}

long find_bytes(const Bytes& data, const u8* needle, size_t n, size_t start) {
    if (!n) return (long)start;
    if (data.size() < n) return -1;
    for (size_t at = start; at + n <= data.size();) {
        const void* hit = memchr(data.data() + at, needle[0], data.size() - n + 1 - at);
        if (!hit) return -1;
        at = (const u8*)hit - data.data();
        if (!memcmp(data.data() + at, needle, n)) return (long)at;
        at++;
    }
    return -1;
}

long find_bytes(const Bytes& data, const std::string& needle, size_t start) {
    return find_bytes(data, (const u8*)needle.data(), needle.size(), start);
}

Bytes from_hex(const std::string& hex) {
    Bytes out;
    for (size_t i = 0; i + 1 < hex.size();) {
        if (hex[i] == ' ') { i++; continue; }
        out.push_back((u8)strtol(hex.substr(i, 2).c_str(), nullptr, 16));
        i += 2;
    }
    return out;
}

// ------------------------------------------------------------------- hashes

static u32 rol(u32 x, int n) { return x << n | x >> (32 - n); }

std::string sha1_hex(const u8* data, size_t n) {
    u32 h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
    u64 bits = (u64)n * 8;
    size_t total = ((n + 9 + 63) / 64) * 64;
    u8 block[64];
    for (size_t off = 0; off < total; off += 64) {
        for (int i = 0; i < 64; i++) {
            size_t k = off + i;
            if (k < n) block[i] = data[k];
            else if (k == n) block[i] = 0x80;
            else if (k >= total - 8) block[i] = u8(bits >> (8 * (total - 1 - k)));
            else block[i] = 0;
        }
        u32 w[80];
        for (int i = 0; i < 16; i++) w[i] = be32(block + 4 * i);
        for (int i = 16; i < 80; i++) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        u32 a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; i++) {
            u32 f, k;
            if (i < 20) { f = (b & c) | (~b & d); k = 0x5A827999; }
            else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
            else { f = b ^ c ^ d; k = 0xCA62C1D6; }
            u32 t = rol(a, 5) + f + e + k + w[i];
            e = d; d = c; c = rol(b, 30); b = a; a = t;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
    }
    std::string out;
    for (u32 v : h) out += fmt("%08x", v);
    return out;
}

std::string md5_hex(const u8* data, size_t n) {
    static const u32 K[64] = {
        0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
        0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
        0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
        0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
        0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
        0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
        0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
        0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391};
    static const int R[64] = {7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
                              5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20,
                              4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
                              6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};
    u32 h[4] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476};
    u64 bits = (u64)n * 8;
    size_t total = ((n + 9 + 63) / 64) * 64;
    u8 block[64];
    for (size_t off = 0; off < total; off += 64) {
        for (int i = 0; i < 64; i++) {
            size_t k = off + i;
            if (k < n) block[i] = data[k];
            else if (k == n) block[i] = 0x80;
            else if (k >= total - 8) block[i] = u8(bits >> (8 * (k - (total - 8))));
            else block[i] = 0;
        }
        u32 m[16];
        for (int i = 0; i < 16; i++) m[i] = le32(block + 4 * i);
        u32 a = h[0], b = h[1], c = h[2], d = h[3];
        for (int i = 0; i < 64; i++) {
            u32 f;
            int g;
            if (i < 16) { f = (b & c) | (~b & d); g = i; }
            else if (i < 32) { f = (d & b) | (~d & c); g = (5 * i + 1) % 16; }
            else if (i < 48) { f = b ^ c ^ d; g = (3 * i + 5) % 16; }
            else { f = c ^ (b | ~d); g = (7 * i) % 16; }
            u32 t = d;
            d = c;
            c = b;
            b = b + rol(a + f + K[i] + m[g], R[i]);
            a = t;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
    }
    std::string out;
    for (u32 v : h)
        for (int i = 0; i < 4; i++) out += fmt("%02x", (v >> (8 * i)) & 0xFF);
    return out;
}
