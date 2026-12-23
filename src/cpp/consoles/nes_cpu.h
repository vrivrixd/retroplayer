// The NES's CPU (a 6502 without decimal mode) and memory map, enough to run a game's sound code or
// an NSF file (nescpu.py): 2 KB of RAM, 8 KB of cartridge RAM, PRG ROM banking (NROM, MMC1, MMC3,
// UxROM and the NSF bank registers); every write to the sound registers is recorded with its cycle.
#pragma once

#include "../core/common.h"

namespace nes {

struct Event {
    long long cycle;
    int address, value;
};

class Cpu {
public:
    Cpu(const Bytes& prg, const std::string& mapper = "nrom", const std::vector<int>& nsf_banks = {});
    void map();
    void write(int address, int value, long long cycle);
    bool call(int address, int a = -1, int x = -1, int y = -1, long long limit = 3000000);

    Bytes prg;
    std::string mapper;
    u8 mem[0x10000] = {};
    std::vector<Event> events;
    long long cycles = 0;
    int a = 0, x = 0, y = 0, sp = 0xFD, p = 0x24, pc = 0;
    bool halted = false;
    int banks8;
    int slots[4];

private:
    int mmc3_[8] = {0, 2, 4, 5, 6, 7, 0, 1};
    int mmc3_select_ = 0;
    int mmc1_shift_ = 0x10, mmc1_control_ = 0x0C, mmc1_prg_ = 0;
    void nsf_bank(int slot, int bank);
    void mmc3_map();
    void push(int v) {
        mem[0x100 | sp] = u8(v);
        sp = (sp - 1) & 0xFF;
    }
    void run(int stop, long long limit);
};

}  // namespace nes
