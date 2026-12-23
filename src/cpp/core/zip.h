// ZIP archives (the MAME arcade sets): the central directory, and each member read as a stream
// with a small deflate decoder of our own (RFC 1951), so nothing has to be unpacked whole.
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "common.h"

class Inflater {
public:
    Inflater(const u8* data, size_t size);
    // Up to `want` bytes of output; fewer only at the end of the stream.
    size_t read(u8* dst, size_t want);
    // Skips `count` bytes of output.
    size_t skip(size_t count);

private:
    struct Huffman {
        u16 fast[1 << 10];
        u16 count[16];
        u16 symbol[320];
        void build(const u8* lengths, int n);
    };
    const u8* in_;
    size_t n_, pos_ = 0;
    u64 bits_ = 0;
    int nbits_ = 0;
    std::vector<u8> window_;
    size_t written_ = 0;
    int state_ = 0;   // 0 block header, 1 stored, 2 compressed, 3 finished
    bool last_ = false;
    size_t stored_left_ = 0;
    int match_len_ = 0, match_dist_ = 0;
    std::unique_ptr<Huffman> lit_, dist_;

    void refill() {
        while (nbits_ <= 56) {
            u64 b = pos_ < n_ ? in_[pos_] : 0;
            pos_++;
            bits_ |= b << nbits_;
            nbits_ += 8;
        }
    }
    int take(int n) {
        if (nbits_ < n) refill();
        int v = (int)(bits_ & ((1ULL << n) - 1));
        bits_ >>= n;
        nbits_ -= n;
        return v;
    }
    int decode(const Huffman& h);
    void header();
    void put(u8* dst, size_t& made, u8 b) {
        if (dst) dst[made] = b;
        made++;
        window_[written_++ & 0x7FFF] = b;
    }
};

class ZipFile {
public:
    struct Entry {
        std::string name;
        int method = 0;
        u64 packed = 0, size = 0, header = 0;
    };
    explicit ZipFile(const std::string& path);
    const std::vector<Entry>& entries() const { return entries_; }
    const Entry* find(const std::string& name) const;
    // A reader of the member's contents.
    std::unique_ptr<Inflater> open(const Entry& e) const;
    // `size` bytes of the member from `offset` (fewer past its end).
    Bytes read(const Entry& e, u64 offset, size_t size) const;

private:
    MappedFile file_;
    std::vector<Entry> entries_;
};

// Is this a ZIP file (by its first bytes)?
bool is_zip(const Bytes& head);
