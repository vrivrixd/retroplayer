// The decoders of native/adpcm/adpcm.c (compiled into the program): DS IMA ADPCM, Wii/GameCube
// DSP ADPCM, N64 VADPCM, GameCube AFC and the Yaz0 unpacker.
#pragma once

#include <stdint.h>

extern "C" {
uint32_t adpcm_decode(const uint8_t* src, uint32_t count, int16_t* dst, int sample, int index);
void dsp_adpcm_decode(const uint8_t* src, uint32_t samples, int16_t* dst, const int16_t* coefs, int yn1, int yn2);
void vadpcm_decode(const uint8_t* src, uint32_t frames, int frame_size, const int16_t* book, int npred, int16_t* dst);
uint32_t yaz0_decode(const uint8_t* src, uint32_t srclen, uint8_t* dst, uint32_t dstlen);
void afc_decode(const uint8_t* src, uint32_t frames, int frame_size, int stride, int16_t* dst);
}
