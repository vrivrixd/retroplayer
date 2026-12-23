/* A C interface to the Dreamcast sound emulation of Highly Theoretical (Neill Corlett, kode54;
   GPL 3): the ARM7 and the AICA sound chip with its 2 MB of sound RAM, for Python's ctypes.
   Build (MinGW):
     gcc -O2 -DEMU_COMPILE -DEMU_LITTLE_ENDIAN -shared -static -o aica.dll dcsound.c yam.c arm.c aica_wrap.c */
#include <stdlib.h>
#include "dcsound.h"
#include "yam.h"
#include "arm.h"

#define EXPORT __declspec(dllexport)

static int ready = 0;

EXPORT void* aica_new(void)
{
	void *state;
	if (!ready) {
		if (dcsound_init() || arm_init() || yam_init()) return 0;
		ready = 1;
	}
	state = malloc(dcsound_get_state_size());
	if (state) dcsound_clear_state(state);
	return state;
}

EXPORT void aica_delete(void *state) { free(state); }

EXPORT void aica_upload(void *state, unsigned int address, void *src, unsigned int len)
{
	dcsound_upload_to_ram(state, address, src, len);
}

EXPORT unsigned int aica_get32(void *state, unsigned int address) { return dcsound_getword(state, address); }
EXPORT void aica_set32(void *state, unsigned int address, unsigned int value) { dcsound_setword(state, address, value); }

/* Runs up to `cycles` ARM cycles or `samples` samples (44.1 kHz stereo, 16-bit, interleaved),
   whichever comes first; returns the samples made in *made, or a negative number on error. */
EXPORT int aica_run(void *state, int cycles, short *buffer, unsigned int samples, unsigned int *made)
{
	*made = samples;
	return dcsound_execute(state, cycles, buffer, made);
}

EXPORT unsigned int aica_pc(void *state) { return dcsound_get_pc(state); }

/* The AICA's registers (0x0000-0x7FFF of its register space), as the ARM sees them at 0x800000. */
EXPORT unsigned int aica_reg_get(void *state, unsigned int address)
{
	return yam_aica_load_reg(dcsound_get_yam_state(state), address, 0xFFFF);
}

EXPORT void aica_reg_set(void *state, unsigned int address, unsigned int value)
{
	unsigned char breakcpu = 0;
	yam_aica_store_reg(dcsound_get_yam_state(state), address, value, 0xFFFF, &breakcpu);
}

/* Copies `len` bytes of sound RAM from `address` (multiples of 4). */
EXPORT void aica_read(void *state, unsigned int address, unsigned int *dest, unsigned int len)
{
	unsigned int i;
	for (i = 0; i < len / 4; i++) dest[i] = dcsound_getword(state, address + 4 * i);
}
