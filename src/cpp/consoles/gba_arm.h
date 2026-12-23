// A GBA as far as a game's own sound code needs one, on the Unicorn ARM emulator (unicorn.dll,
// loaded at run time from the program's folder): memory, the BIOS calls, the sound registers
// (fed to the PSG model), and for Rare's engine immediate DMA and a moving VCOUNT. smadriver.py's
// _Machine and raregba.py's _GbaMachine.
#pragma once

#include "../core/common.h"
#include "gba_audio.h"

namespace gba {

class ArmMachine {
public:
    static const u32 RET = 0x100;
    ArmMachine(const Bytes& rom, Psg& psg, bool dma_and_vcount = false);
    ~ArmMachine();
    ArmMachine(const ArmMachine&) = delete;
    ArmMachine& operator=(const ArmMachine&) = delete;

    // Runs the Thumb function at `address` with r0.. set to `args` until it returns; gives r0.
    u32 call(u32 address, std::initializer_list<u32> args = {});
    u32 u32_at(u32 address);
    Bytes read(u32 address, size_t size);
    double psg_volume = 1.0;

    // (the hooks)
    void bios();
    void io_write(u64 address, int size, s64 value);
    void dma_write(u64 address, int size, s64 value);
    void vcount_read();
    bool unmapped(u64 address);

private:
    void* uc_ = nullptr;
    Psg& psg_;
    u8 io_[0x400] = {};
    int vcount_ = 0;
    void reg(int reg, int value);
};

}  // namespace gba
