// A C interface to blargg's snes_spc (SPC700 + S-DSP emulator, from Game_Music_Emu, LGPL 2.1),
// for Python's ctypes. Build (MinGW):
//   g++ -O2 -DBLARGG_LITTLE_ENDIAN=1 -shared -static -o snes_spc.dll Snes_Spc.cpp Spc_Cpu.cpp Spc_Dsp.cpp Spc_Filter.cpp spc_wrap.cpp

#include "Snes_Spc.h"
#include "Spc_Filter.h"

#define EXPORT extern "C" __declspec(dllexport)

struct Spc {
	Snes_Spc spc;
	SPC_Filter filter;
};

EXPORT void* spc_new()
{
	Spc* s = new Spc;
	if ( s->spc.init() ) { delete s; return 0; }
	return s;
}

EXPORT void spc_delete( void* s ) { delete (Spc*) s; }

// Loads an SPC file image (also one this program builds from a game's ROM).
EXPORT const char* spc_load( void* s, void const* data, long size )
{
	Spc* p = (Spc*) s;
	const char* err = p->spc.load_spc( data, size );
	if ( !err )
	{
		p->spc.clear_echo();
		p->filter.clear();
	}
	return err;
}

// Renders `count` 16-bit samples (count / 2 stereo pairs) at 32 kHz; filter: the SNES's own
// output filter (low-pass and DC removal) as Spc_Filter models it.
EXPORT const char* spc_play( void* s, int count, short* out, int filter )
{
	Spc* p = (Spc*) s;
	const char* err = p->spc.play( count, out );
	if ( !err && filter )
		p->filter.run( out, count );
	return err;
}

EXPORT void spc_write_port( void* s, int time, int port, int data ) { ((Spc*) s)->spc.write_port( time, port, data ); }
EXPORT int  spc_read_port ( void* s, int time, int port ) { return ((Spc*) s)->spc.read_port( time, port ); }
EXPORT void spc_end_frame ( void* s, int time ) { ((Spc*) s)->spc.end_frame( time ); }
EXPORT void spc_mute      ( void* s, int mask ) { ((Spc*) s)->spc.mute_voices( mask ); }


// The SPC700's 64 KB of RAM, read by the player to follow the song (loops).
EXPORT unsigned char* spc_ram( void* s ) { return ((Spc*) s)->spc.smp_ram(); }
