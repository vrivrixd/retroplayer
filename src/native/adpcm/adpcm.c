/* ADPCM decoders for nds.py, wii.py and n64.py (and the Yaz0 unpacker n64.py needs).
 *
 * IMA ADPCM as the Nintendo DS sound hardware decodes it (GBATEK, "DS Sound"): a 32-bit header
 * (initial PCM16 value, initial step index), then 4-bit values, low nibble first. The sum is
 * clipped to +7FFFh and -7FFFh; the difference is built from the step with the hardware's
 * rounding. nds.py has the same in Python. */

#include <stdint.h>

static const int16_t STEPS[89] = {
	7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45,
	50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307,
	337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066,
	2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899,
	15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767
};
static const int8_t INDEX[8] = { -1, -1, -1, -1, 2, 4, 6, 8 };

/* Decodes `count` nibbles from `src` (after the header) into `dst`, starting from `sample`
 * and `index`. Returns the state after the last nibble as (index << 16) | (sample & 0xFFFF). */
__declspec(dllexport) uint32_t adpcm_decode(const uint8_t *src, uint32_t count, int16_t *dst, int sample, int index)
{
	uint32_t i;
	if (index < 0) index = 0;
	if (index > 88) index = 88;
	for (i = 0; i < count; ++i) {
		int nibble = (src[i >> 1] >> ((i & 1) << 2)) & 0xF;
		int step = STEPS[index];
		int diff = step >> 3;
		if (nibble & 1) diff += step >> 2;
		if (nibble & 2) diff += step >> 1;
		if (nibble & 4) diff += step;
		if (nibble & 8) {
			sample -= diff;
			if (sample < -0x7FFF) sample = -0x7FFF;
		} else {
			sample += diff;
			if (sample > 0x7FFF) sample = 0x7FFF;
		}
		index += INDEX[nibble & 7];
		if (index < 0) index = 0;
		if (index > 88) index = 88;
		dst[i] = (int16_t)sample;
	}
	return ((uint32_t)index << 16) | ((uint32_t)sample & 0xFFFF);
}

/* DSP ADPCM, as the Wii's (and GameCube's) DSP decodes it (nw4r's DecodeDspAdpcm): frames of
 * 8 bytes, a header (predictor index << 4 | scale shift) and 14 4-bit samples, high nibble
 * first; each sample is predicted from the two before it with the predictor's coefficient pair.
 * `coefs` holds the 8 pairs. Decodes `samples` samples starting with the history yn1, yn2. */
__declspec(dllexport) void dsp_adpcm_decode(const uint8_t *src, uint32_t samples, int16_t *dst,
                                            const int16_t *coefs, int yn1, int yn2)
{
	uint32_t i;
	int scale = 1, c0 = 0, c1 = 0;
	for (i = 0; i < samples; ++i) {
		uint32_t frame = i / 14, n = i % 14;
		const uint8_t *f = src + frame * 8;
		int nibble, sample;
		if (n == 0) {
			int ps = f[0];
			scale = 1 << (ps & 0xF);
			c0 = coefs[(ps >> 4 & 7) * 2];
			c1 = coefs[(ps >> 4 & 7) * 2 + 1];
		}
		nibble = (f[1 + (n >> 1)] >> ((n & 1) ? 0 : 4)) & 0xF;
		if (nibble >= 8) nibble -= 16;
		sample = c0 * yn1 + c1 * yn2 + scale * (nibble << 11);
		sample >>= 10;
		sample += 1;
		sample >>= 1;
		if (sample > 32767) sample = 32767;
		if (sample < -32768) sample = -32768;
		yn2 = yn1;
		yn1 = sample;
		dst[i] = (int16_t)sample;
	}
}

/* VADPCM, as the Nintendo 64's audio microcode decodes it (aADPCMdec): frames of 16 samples, a
 * header byte (scale shift << 4 | predictor index) and 4-bit (frame_size 9) or 2-bit (frame_size
 * 5) values, high bits first. Each half frame of 8 samples is predicted from the last two output
 * samples and the half's own values so far through the predictor's two rows of 8 coefficients
 * (book: npred * 16 values); every output is kept to 16 bits, as the microcode keeps it. Decodes
 * `frames` frames from a zero state. */
__declspec(dllexport) void vadpcm_decode(const uint8_t *src, uint32_t frames, int frame_size,
                                         const int16_t *book, int npred, int16_t *dst)
{
	int prev1 = 0, prev2 = 0;
	uint32_t f;
	for (f = 0; f < frames; ++f) {
		const uint8_t *fr = src + f * frame_size;
		int shift = fr[0] >> 4, pred = fr[0] & 0xF, ix[16], i, half;
		const int16_t *c0, *c1;
		if (pred >= npred) pred = 0;
		c0 = book + pred * 16;
		c1 = c0 + 8;
		for (i = 0; i < 16; ++i) {
			int v;
			if (frame_size == 5) {
				v = (fr[1 + i / 4] >> (6 - 2 * (i % 4))) & 3;
				if (v >= 2) v -= 4;
			} else {
				v = (fr[1 + i / 2] >> ((i & 1) ? 0 : 4)) & 0xF;
				if (v >= 8) v -= 16;
			}
			ix[i] = (int16_t)(v << shift);
		}
		for (half = 0; half < 2; ++half) {
			const int *in = ix + half * 8;
			int out[8];
			for (i = 0; i < 8; ++i) {
				int k;
				int32_t acc = c0[i] * prev2 + c1[i] * prev1 + (in[i] << 11);
				for (k = 0; k < i; ++k)
					acc += c1[i - 1 - k] * in[k];
				acc >>= 11;
				if (acc > 32767) acc = 32767;
				if (acc < -32768) acc = -32768;
				out[i] = acc;
				dst[f * 16 + half * 8 + i] = (int16_t)acc;
			}
			prev2 = out[6];
			prev1 = out[7];
		}
	}
}

/* Yaz0, the packing the Nintendo 64 Zelda games use for their files: after a 16-byte header, a
 * flag byte, then for each of its bits from the top either one byte as it stands or a back
 * reference of two bytes (length - 2 in the high nibble, distance - 1 in the other 12 bits) or
 * three (a zero nibble, then length - 0x12 in the third byte). Returns the bytes written. */
__declspec(dllexport) uint32_t yaz0_decode(const uint8_t *src, uint32_t srclen, uint8_t *dst, uint32_t dstlen)
{
	uint32_t from = 16, to = 0;
	while (to < dstlen && from < srclen) {
		int flags = src[from++], bit;
		for (bit = 0; bit < 8 && to < dstlen && from < srclen; ++bit, flags <<= 1) {
			if (flags & 0x80) {
				dst[to++] = src[from++];
			} else {
				uint32_t first, distance, length, i;
				if (from + 2 > srclen) return to;
				first = src[from++];
				distance = (((first & 0xF) << 8) | src[from++]) + 1;
				if ((first >> 4) == 0) {
					if (from >= srclen) return to;
					length = src[from++] + 0x12;
				} else {
					length = (first >> 4) + 2;
				}
				for (i = 0; i < length && to < dstlen; ++i, ++to)
					dst[to] = to >= distance ? dst[to - distance] : 0;
			}
		}
	}
	return to;
}

/* AFC: the GameCube's ADPCM of JAudio (wave banks and streams). Frames of 16 samples: a header
 * byte (shift in the high nibble, coefficient pair in the low) and 8 bytes of 4-bit values, high
 * nibble first (frame_size 9), or 4 bytes of 2-bit values (frame_size 5). The prediction pairs
 * are fixed. `stride` is the distance between one frame and the next of the same channel (a
 * stream interleaves the channels frame by frame). */
static const int16_t AFC_COEFS[16][2] = {
	{0, 0}, {2048, 0}, {0, 2048}, {1024, 1024}, {4096, -2048}, {3584, -1536}, {3072, -1024}, {4608, -2560},
	{4200, -2248}, {4800, -2300}, {5120, -3072}, {2048, -2048}, {1024, -1024}, {-1024, 1024}, {-1024, 0}, {-2048, 0}
};

__declspec(dllexport) void afc_decode(const uint8_t *src, uint32_t frames, int frame_size, int stride, int16_t *dst)
{
	int hist1 = 0, hist2 = 0;
	uint32_t f;
	for (f = 0; f < frames; ++f) {
		const uint8_t *fr = src + (size_t)f * stride;
		int shift = fr[0] >> 4, pair = fr[0] & 0xF;
		int c1 = AFC_COEFS[pair][0], c2 = AFC_COEFS[pair][1];
		int i;
		for (i = 0; i < 16; ++i) {
			int code;
			if (frame_size == 5) {
				static const int two[4] = {0, 1, -2, -1};
				code = two[(fr[1 + (i >> 2)] >> (6 - 2 * (i & 3))) & 3];
			} else {
				code = (fr[1 + (i >> 1)] >> ((i & 1) ? 0 : 4)) & 0xF;
				if (code >= 8) code -= 16;
			}
			int s = (((code << shift) << 11) + c1 * hist1 + c2 * hist2) >> 11;
			if (s > 32767) s = 32767;
			if (s < -32768) s = -32768;
			*dst++ = (int16_t)s;
			hist2 = hist1;
			hist1 = s;
		}
	}
}
