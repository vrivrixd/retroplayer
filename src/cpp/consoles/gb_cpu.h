// A Game Boy / Game Boy Color CPU (Sharp LR35902) and memory map, enough to run a game's sound code
// (gbcpu.py): ROM banking (MBC1, MBC3, MBC5 and GBS files), work RAM with the Color's banks, high
// RAM and the I/O registers; every write to the sound registers is recorded with its cycle.
#pragma once

#include "../core/common.h"

namespace gb {

const int CPU_HZ = 4194304;
const int FRAME_CYCLES = 70224;

struct Event {
    long long cycle;
    int address, value;
};

class Machine {
public:
    // mbc: "mbc1", "mbc3", "mbc5", "gbs", "none"; empty: from the header.
    Machine(const Bytes& rom, std::string mbc = "");
    void select_bank(int bank);
    void write(int address, int value, long long cycle = -1);
    void push(int value);
    // Runs the routine until it returns (true), or past `limit` cycles, HALT or a bad opcode.
    // Before each run of the instruction at `watch` (-1: none), on_watch is called.
    bool call(int address, int a = -1, int de = -1, int hl = -1, int bc = -1, long long limit = 2000000,
              int watch = -1, const std::function<void(Machine&)>& on_watch = nullptr);

    Bytes rom;
    int banks;
    std::string mbc;
    u8 mem[0x10000] = {};
    int rom_bank = 1;
    std::vector<Event> events;
    long long cycles = 0;
    int a = 0, f = 0, b = 0, c = 0, d = 0, e = 0, h = 0, l = 0, sp = 0xFFFE, pc = 0x100;
    bool halted = false;

private:
    int bank_low_ = 1, bank_high_ = 0;
    u8 wram_[8][0x1000] = {};
    int wram_bank_ = 1;
    void run(int stop, long long limit, int watch);
};

}  // namespace gb
