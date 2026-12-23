// nescore (../native/nescore/nescore.c): an NES without a picture, for finding a game's sound code
// by running the game (compiled into the program).
#pragma once

#include <cstdint>

extern "C" {
typedef struct NesMachine NesMachine;
NesMachine* nes_new(const uint8_t* prg, int prg_len, const uint8_t* chr, int chr_len, int mapper);
NesMachine* nes_new_player(const uint8_t* prg, int prg_len, const uint8_t* chr, int chr_len, int mapper);
void nes_free(NesMachine* m);
void nes_power_on(NesMachine* m);
void nes_set_play(NesMachine* m, const int* ids, int n);
void nes_set_impure(NesMachine* m, const int* ids, int n);
void nes_set_inputs(NesMachine* m, const uint8_t* inputs);
int nes_run_frame(NesMachine* m, int buttons, int* halted);
int nes_routine_count(NesMachine* m);
void nes_routine(NesMachine* m, int i, int* out);
int nes_path_count(NesMachine* m);
int nes_path(NesMachine* m, int i, int* routines, int* count);
void nes_found_inputs(NesMachine* m, uint8_t* out);
void nes_pokes(NesMachine* m, int* hits, int* first);
int nes_first_play_frame(NesMachine* m);
int nes_calls(NesMachine* m, int* out);
int nes_snapshot(NesMachine* m, int index, int* out);
int nes_state_size(void);
void nes_save(NesMachine* m, void* st);
void nes_load(NesMachine* m, const void* st);
void nes_state_clear_chip(void* st);
void nes_try(NesMachine* m, const void* st, const int* calls, int ncalls, const int* banks, int nregs,
             const int* trigger, int value, int frames, int* out, uint64_t* sig);
int nes_hear(NesMachine* m, const void* st, const int* calls, int ncalls, const int* banks, int nregs,
             const int* trigger, int value, int frames, uint32_t* voices);
int nes_wipes(NesMachine* m, const void* st, const int* calls, int ncalls, const int* banks, int nregs, int index);
int nes_begin(NesMachine* m, const void* st, const int* trigger, int value, const int* banks, int nregs);
int nes_play_frame(NesMachine* m, const int* calls, int ncalls, const int* banks, int nregs);
int nes_take_writes(NesMachine* m, int* out, int max);
int nes_chip_frame(NesMachine* m, const int* writes, int n, uint64_t* codes);
int64_t nes_count(NesMachine* m);
int nes_peek(NesMachine* m, int address);
int nes_peek_index(NesMachine* m, int index);
int nes_nregs(void);
void nes_ram(NesMachine* m, uint8_t* out);
}
