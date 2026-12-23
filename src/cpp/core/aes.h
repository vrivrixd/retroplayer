// AES-128 (FIPS-197), and the modes the Switch's files use: ECB, CTR and XTS (Nintendo's sector
// numbering: the tweak is the sector number, big-endian).
#pragma once

#include "common.h"

class Aes128 {
public:
    explicit Aes128(const u8 key[16]);
    void encrypt(const u8 in[16], u8 out[16]) const;
    void decrypt(const u8 in[16], u8 out[16]) const;
    void decrypt_ecb(u8* data, size_t size) const;   // in place, size a multiple of 16
    // In place; `counter` is the counter block of data[0] (it must start on a block).
    void ctr(u8* data, size_t size, u8 counter[16]) const;

private:
    u32 enc_[44], dec_[44];
};

// XTS with two AES-128 keys (key[0..15] for the data, key[16..31] for the tweak), in place, from
// sector `sector` on.
void xts_decrypt(const u8 key[32], u8* data, size_t size, u64 sector, size_t sector_size = 0x200);
