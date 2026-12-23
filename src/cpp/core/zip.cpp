#include "zip.h"

#include <algorithm>
#include <cstring>

namespace {

const u16 LBASE[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
const u8 LEXT[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
const u16 DBASE[30] = {1,   2,   3,   4,   5,   7,    9,    13,   17,   25,   33,   49,   65,    97,    129,
                       193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
const u8 DEXT[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
const u8 ORDER[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};


}  // namespace

void Inflater::Huffman::build(const u8* lengths, int n) {
    memset(count, 0, sizeof count);
    for (int i = 0; i < n; i++) count[lengths[i]]++;
    count[0] = 0;
    u16 offs[16] = {0};
    for (int len = 1; len < 15; len++) offs[len + 1] = (u16)(offs[len] + count[len]);
    for (int s = 0; s < n; s++)
        if (lengths[s]) symbol[offs[lengths[s]]++] = (u16)s;
    memset(fast, 0, sizeof fast);
    int next[16] = {0}, code = 0;
    for (int bits = 1; bits < 16; bits++) {
        code = (code + count[bits - 1]) << 1;
        next[bits] = code;
    }
    for (int s = 0; s < n; s++) {
        int len = lengths[s];
        if (!len) continue;
        int c = next[len]++;
        if (len > 10) continue;
        int rev = 0;
        for (int i = 0; i < len; i++) rev |= ((c >> i) & 1) << (len - 1 - i);
        for (int j = rev; j < 1024; j += 1 << len) fast[j] = (u16)(s << 4 | len);
    }
}

Inflater::Inflater(const u8* data, size_t size) : in_(data), n_(size), window_(0x8000, 0) {}

int Inflater::decode(const Huffman& h) {
    if (nbits_ < 16) refill();
    if (pos_ > n_ + 16) throw Error("the packed data ends too early");
    u16 e = h.fast[bits_ & 1023];
    if (e & 15) {
        int l = e & 15;
        bits_ >>= l;
        nbits_ -= l;
        return e >> 4;
    }
    int code = 0, first = 0, index = 0;
    for (int len = 1; len <= 15; len++) {
        code |= (int)((bits_ >> (len - 1)) & 1);
        int count = h.count[len];
        if (code - count < first) {
            bits_ >>= len;
            nbits_ -= len;
            return h.symbol[index + (code - first)];
        }
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    throw Error("damaged packed data");
}

void Inflater::header() {
    last_ = take(1) != 0;
    int type = take(2);
    if (type == 0) {
        take(nbits_ & 7);
        int len = take(16), nlen = take(16);
        if ((len ^ 0xFFFF) != nlen) throw Error("damaged packed data");
        stored_left_ = len;
        state_ = 1;
        return;
    }
    if (!lit_) {
        lit_ = std::make_unique<Huffman>();
        dist_ = std::make_unique<Huffman>();
    }
    u8 lengths[320];
    if (type == 1) {
        for (int i = 0; i < 288; i++) lengths[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
        lit_->build(lengths, 288);
        for (int i = 0; i < 30; i++) lengths[i] = 5;
        dist_->build(lengths, 30);
    } else if (type == 2) {
        int hlit = take(5) + 257, hdist = take(5) + 1, hclen = take(4) + 4;
        u8 cl[19] = {0};
        for (int i = 0; i < hclen; i++) cl[ORDER[i]] = (u8)take(3);
        Huffman lens;
        lens.build(cl, 19);
        int i = 0;
        while (i < hlit + hdist) {
            int sym = decode(lens);
            if (sym < 16) {
                lengths[i++] = (u8)sym;
                continue;
            }
            int repeat, value = 0;
            if (sym == 16) {
                if (!i) throw Error("damaged packed data");
                value = lengths[i - 1];
                repeat = 3 + take(2);
            } else if (sym == 17) {
                repeat = 3 + take(3);
            } else {
                repeat = 11 + take(7);
            }
            if (i + repeat > hlit + hdist) throw Error("damaged packed data");
            while (repeat--) lengths[i++] = (u8)value;
        }
        lit_->build(lengths, hlit);
        dist_->build(lengths + hlit, hdist);
    } else {
        throw Error("damaged packed data");
    }
    state_ = 2;
}

size_t Inflater::read(u8* dst, size_t want) {
    size_t made = 0;
    while (made < want) {
        if (match_len_) {
            while (match_len_ && made < want) {
                put(dst, made, window_[(written_ - match_dist_) & 0x7FFF]);
                match_len_--;
            }
            continue;
        }
        if (state_ == 3) break;
        if (state_ == 0) {
            if (last_) {
                state_ = 3;
                break;
            }
            header();
            continue;
        }
        if (state_ == 1) {
            if (!stored_left_) {
                state_ = 0;
                continue;
            }
            put(dst, made, (u8)take(8));
            stored_left_--;
            continue;
        }
        int sym = decode(*lit_);
        if (sym < 256) {
            put(dst, made, (u8)sym);
        } else if (sym == 256) {
            state_ = 0;
        } else {
            sym -= 257;
            if (sym >= 29) throw Error("damaged packed data");
            int len = LBASE[sym] + take(LEXT[sym]);
            int d = decode(*dist_);
            if (d >= 30) throw Error("damaged packed data");
            int dist = DBASE[d] + take(DEXT[d]);
            if ((size_t)dist > written_) throw Error("damaged packed data");
            match_len_ = len;
            match_dist_ = dist;
        }
    }
    return made;
}

size_t Inflater::skip(size_t count) { return read(nullptr, count); }

ZipFile::ZipFile(const std::string& path) : file_(path) {
    const u8* d = file_.data();
    size_t n = file_.size();
    if (n < 22) throw Error("not a ZIP file");
    size_t lowest = n > 0x10000 + 22 ? n - 0x10000 - 22 : 0;
    size_t eocd = 0;
    bool found = false;
    for (size_t at = n - 22 + 1; at-- > lowest;)
        if (le32(d + at) == 0x06054B50) {
            eocd = at;
            found = true;
            break;
        }
    if (!found) throw Error("not a ZIP file");
    size_t count = le16(d + eocd + 10);
    size_t at = le32(d + eocd + 16);
    for (size_t i = 0; i < count; i++) {
        if (at + 46 > n || le32(d + at) != 0x02014B50) throw Error("the ZIP file's directory is damaged");
        Entry e;
        e.method = le16(d + at + 10);
        e.packed = le32(d + at + 20);
        e.size = le32(d + at + 24);
        size_t name_len = le16(d + at + 28), extra = le16(d + at + 30), comment = le16(d + at + 32);
        u64 local = le32(d + at + 42);
        if (at + 46 + name_len > n) throw Error("the ZIP file's directory is damaged");
        e.name.assign((const char*)d + at + 46, name_len);
        if (local + 30 <= n && le32(d + local) == 0x04034B50)
            e.header = local + 30 + le16(d + local + 26) + le16(d + local + 28);
        else
            e.header = n;
        entries_.push_back(e);
        at += 46 + name_len + extra + comment;
    }
}

const ZipFile::Entry* ZipFile::find(const std::string& name) const {
    for (auto& e : entries_)
        if (e.name == name) return &e;
    return nullptr;
}

std::unique_ptr<Inflater> ZipFile::open(const Entry& e) const {
    if (e.method != 8 && e.method != 0) throw Error("a ZIP member packed in a way this program does not read: " + e.name);
    size_t start = std::min<size_t>(e.header, file_.size());
    size_t len = std::min<size_t>(e.packed, file_.size() - start);
    if (e.method == 0) throw Error("stored member");   // read() handles these directly
    return std::make_unique<Inflater>(file_.data() + start, len);
}

Bytes ZipFile::read(const Entry& e, u64 offset, size_t size) const {
    if (offset >= e.size) return {};
    size = (size_t)std::min<u64>(size, e.size - offset);
    if (e.method == 0) {
        size_t start = std::min<size_t>(e.header + offset, file_.size());
        size_t end = std::min<size_t>(start + size, file_.size());
        return Bytes(file_.data() + start, file_.data() + end);
    }
    auto inf = open(e);
    inf->skip((size_t)offset);
    Bytes out(size);
    out.resize(inf->read(out.data(), size));
    return out;
}

bool is_zip(const Bytes& head) { return head.size() >= 4 && head[0] == 'P' && head[1] == 'K' && head[2] == 3 && head[3] == 4; }
