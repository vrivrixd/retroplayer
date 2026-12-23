#include "aes.h"

#include <cstring>

namespace {

u8 SBOX[256], INV[256];
u32 TE[4][256], TD[4][256];

u8 xtime(u8 x) { return u8((x << 1) ^ ((x & 0x80) ? 0x1B : 0)); }
u8 mul(u8 a, u8 b) {
    u8 r = 0;
    while (b) {
        if (b & 1) r ^= a;
        a = xtime(a);
        b >>= 1;
    }
    return r;
}

// The S-box from the multiplicative inverse in GF(2^8) and the affine map; then the round tables.
struct Tables {
    Tables() {
        u8 p = 1, q = 1;
        SBOX[0] = 0x63;
        do {
            p = u8(p ^ (p << 1) ^ ((p & 0x80) ? 0x1B : 0));   // p * 3
            q ^= u8(q << 1);
            q ^= u8(q << 2);
            q ^= u8(q << 4);
            if (q & 0x80) q ^= 0x09;                          // q / 3
            u8 x = u8(q ^ (q << 1 | q >> 7) ^ (q << 2 | q >> 6) ^ (q << 3 | q >> 5) ^ (q << 4 | q >> 4));
            SBOX[p] = u8(x ^ 0x63);
        } while (p != 1);
        for (int i = 0; i < 256; i++) INV[SBOX[i]] = (u8)i;
        for (int i = 0; i < 256; i++) {
            u8 s = SBOX[i], v = INV[i];
            u32 e = u32(mul(s, 2)) << 24 | u32(s) << 16 | u32(s) << 8 | mul(s, 3);
            u32 d = u32(mul(v, 14)) << 24 | u32(mul(v, 9)) << 16 | u32(mul(v, 13)) << 8 | mul(v, 11);
            for (int k = 0; k < 4; k++) {
                TE[k][i] = e;
                TD[k][i] = d;
                e = e >> 8 | e << 24;
                d = d >> 8 | d << 24;
            }
        }
    }
};
const Tables& tables() {
    static Tables t;
    return t;
}

u32 get(const u8* p) { return u32(p[0]) << 24 | u32(p[1]) << 16 | u32(p[2]) << 8 | p[3]; }
void put(u8* p, u32 v) { p[0] = u8(v >> 24), p[1] = u8(v >> 16), p[2] = u8(v >> 8), p[3] = u8(v); }
u32 sub_word(u32 w) {
    return u32(SBOX[w >> 24]) << 24 | u32(SBOX[(w >> 16) & 255]) << 16 | u32(SBOX[(w >> 8) & 255]) << 8 | SBOX[w & 255];
}

}  // namespace

Aes128::Aes128(const u8 key[16]) {
    tables();
    for (int i = 0; i < 4; i++) enc_[i] = get(key + 4 * i);
    u8 rcon = 1;
    for (int i = 4; i < 44; i++) {
        u32 t = enc_[i - 1];
        if (i % 4 == 0) {
            t = sub_word(t << 8 | t >> 24) ^ (u32(rcon) << 24);
            rcon = xtime(rcon);
        }
        enc_[i] = enc_[i - 4] ^ t;
    }
    // the decryption schedule: the round keys reversed, InvMixColumns applied to the middle ones
    for (int r = 0; r <= 10; r++)
        for (int c = 0; c < 4; c++) {
            u32 w = enc_[(10 - r) * 4 + c];
            if (r > 0 && r < 10)
                w = TD[0][SBOX[w >> 24]] ^ TD[1][SBOX[(w >> 16) & 255]] ^ TD[2][SBOX[(w >> 8) & 255]] ^ TD[3][SBOX[w & 255]];
            dec_[r * 4 + c] = w;
        }
}

void Aes128::encrypt(const u8 in[16], u8 out[16]) const {
    u32 s[4], t[4];
    for (int i = 0; i < 4; i++) s[i] = get(in + 4 * i) ^ enc_[i];
    for (int r = 1; r < 10; r++) {
        for (int i = 0; i < 4; i++)
            t[i] = TE[0][s[i] >> 24] ^ TE[1][(s[(i + 1) & 3] >> 16) & 255] ^ TE[2][(s[(i + 2) & 3] >> 8) & 255] ^
                   TE[3][s[(i + 3) & 3] & 255] ^ enc_[r * 4 + i];
        memcpy(s, t, sizeof s);
    }
    for (int i = 0; i < 4; i++) {
        u32 v = u32(SBOX[s[i] >> 24]) << 24 | u32(SBOX[(s[(i + 1) & 3] >> 16) & 255]) << 16 |
                u32(SBOX[(s[(i + 2) & 3] >> 8) & 255]) << 8 | SBOX[s[(i + 3) & 3] & 255];
        put(out + 4 * i, v ^ enc_[40 + i]);
    }
}

void Aes128::decrypt(const u8 in[16], u8 out[16]) const {
    u32 s[4], t[4];
    for (int i = 0; i < 4; i++) s[i] = get(in + 4 * i) ^ dec_[i];
    for (int r = 1; r < 10; r++) {
        for (int i = 0; i < 4; i++)
            t[i] = TD[0][s[i] >> 24] ^ TD[1][(s[(i + 3) & 3] >> 16) & 255] ^ TD[2][(s[(i + 2) & 3] >> 8) & 255] ^
                   TD[3][s[(i + 1) & 3] & 255] ^ dec_[r * 4 + i];
        memcpy(s, t, sizeof s);
    }
    for (int i = 0; i < 4; i++) {
        u32 v = u32(INV[s[i] >> 24]) << 24 | u32(INV[(s[(i + 3) & 3] >> 16) & 255]) << 16 |
                u32(INV[(s[(i + 2) & 3] >> 8) & 255]) << 8 | INV[s[(i + 1) & 3] & 255];
        put(out + 4 * i, v ^ dec_[40 + i]);
    }
}

void Aes128::decrypt_ecb(u8* data, size_t size) const {
    for (size_t i = 0; i + 16 <= size; i += 16) decrypt(data + i, data + i);
}

void Aes128::ctr(u8* data, size_t size, u8 counter[16]) const {
    u8 pad[16];
    for (size_t i = 0; i < size; i += 16) {
        encrypt(counter, pad);
        size_t n = std::min<size_t>(16, size - i);
        for (size_t k = 0; k < n; k++) data[i + k] ^= pad[k];
        for (int k = 15; k >= 0 && ++counter[k] == 0; k--) {
        }
    }
}

void xts_decrypt(const u8 key[32], u8* data, size_t size, u64 sector, size_t sector_size) {
    Aes128 k1(key), k2(key + 16);
    for (size_t at = 0; at < size; at += sector_size, sector++) {
        u8 tweak[16] = {};
        for (int i = 0; i < 8; i++) tweak[15 - i] = u8(sector >> (8 * i));
        k2.encrypt(tweak, tweak);
        for (size_t b = at; b < std::min(size, at + sector_size); b += 16) {
            u8 x[16];
            for (int i = 0; i < 16; i++) x[i] = data[b + i] ^ tweak[i];
            k1.decrypt(x, x);
            for (int i = 0; i < 16; i++) data[b + i] = x[i] ^ tweak[i];
            // the tweak times x in GF(2^128), little-endian
            u8 carry = 0;
            for (int i = 0; i < 16; i++) {
                u8 next = tweak[i] >> 7;
                tweak[i] = u8(tweak[i] << 1 | carry);
                carry = next;
            }
            if (carry) tweak[0] ^= 0x87;
        }
    }
}
