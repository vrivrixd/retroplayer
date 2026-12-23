#include "nes_cpu.h"

namespace nes {

Cpu::Cpu(const Bytes& rom, const std::string& m, const std::vector<int>& nsf_banks) : prg(rom), mapper(m) {
    banks8 = std::max<int>(1, (int)(prg.size() / 0x2000));
    slots[0] = 0;
    slots[1] = 1;
    slots[2] = banks8 - 2;
    slots[3] = banks8 - 1;
    if (mapper == "nsf") {
        std::vector<int> banks = nsf_banks;
        if (banks.empty())
            for (int i = 0; i < 8; i++) banks.push_back(i);
        for (size_t i = 0; i < banks.size(); i++) nsf_bank((int)i, banks[i]);
    } else {
        if (banks8 == 1) slots[0] = slots[1] = slots[2] = slots[3] = 0;
        else if (banks8 == 2) { slots[0] = 0; slots[1] = 1; slots[2] = 0; slots[3] = 1; }
        else if (banks8 == 4 && mapper == "nrom") { slots[0] = 0; slots[1] = 1; slots[2] = 2; slots[3] = 3; }
        map();
    }
}

void Cpu::map() {
    for (int i = 0; i < 4; i++) {
        int bank = ((slots[i] % banks8) + banks8) % banks8;   // Python's modulo
        size_t start = (size_t)bank * 0x2000;
        size_t n = start < prg.size() ? std::min<size_t>(0x2000, prg.size() - start) : 0;
        if (n) memcpy(mem + 0x8000 + i * 0x2000, prg.data() + start, n);
    }
}

void Cpu::nsf_bank(int slot, int bank) {
    size_t start = (size_t)bank * 0x1000;
    size_t n = start < prg.size() ? std::min<size_t>(0x1000, prg.size() - start) : 0;
    u8* to = mem + 0x8000 + slot * 0x1000;
    if (n) memcpy(to, prg.data() + start, n);
    if (n < 0x1000) memset(to + n, 0, 0x1000 - n);
}

void Cpu::mmc3_map() {
    int last = banks8 - 1;
    if (mmc3_select_ & 0x40) { slots[0] = last - 1; slots[1] = mmc3_[7]; slots[2] = mmc3_[6]; slots[3] = last; }
    else { slots[0] = mmc3_[6]; slots[1] = mmc3_[7]; slots[2] = last - 1; slots[3] = last; }
    map();
}

void Cpu::write(int address, int value, long long cycle) {
    if (address < 0x2000) {
        mem[address & 0x7FF] = u8(value);
    } else if (address >= 0x4000 && address < 0x4018) {
        events.push_back({cycle, address, value});
        mem[address] = u8(value);
    } else if (address >= 0x8000) {
        if (mapper == "mmc3") {
            if (address < 0xA000) {
                if ((address & 1) == 0) mmc3_select_ = value;
                else mmc3_[mmc3_select_ & 7] = value;
                mmc3_map();
            }
        } else if (mapper == "uxrom") {
            slots[0] = value * 2; slots[1] = value * 2 + 1; slots[2] = banks8 - 2; slots[3] = banks8 - 1;
            map();
        } else if (mapper == "mmc1") {
            if (value & 0x80) {
                mmc1_shift_ = 0x10;
                mmc1_control_ |= 0x0C;
            } else {
                int done = mmc1_shift_ & 1;
                mmc1_shift_ = (mmc1_shift_ >> 1) | ((value & 1) << 4);
                if (done) {
                    int reg = mmc1_shift_;
                    mmc1_shift_ = 0x10;
                    if (address < 0xA000) mmc1_control_ = reg;
                    else if (address >= 0xE000) mmc1_prg_ = reg & 0x0F;
                    int mode = (mmc1_control_ >> 2) & 3;
                    int bank = mmc1_prg_ * 2;
                    if (mode < 2) {
                        bank &= ~3;
                        slots[0] = bank; slots[1] = bank + 1; slots[2] = bank + 2; slots[3] = bank + 3;
                    } else if (mode == 2) {
                        slots[0] = 0; slots[1] = 1; slots[2] = bank; slots[3] = bank + 1;
                    } else {
                        slots[0] = bank; slots[1] = bank + 1; slots[2] = banks8 - 2; slots[3] = banks8 - 1;
                    }
                    map();
                }
            }
        }
    } else if (mapper == "nsf" && address >= 0x5FF8 && address <= 0x5FFF) {
        nsf_bank(address - 0x5FF8, value);
    } else {
        mem[address] = u8(value);
    }
}

bool Cpu::call(int address, int ra, int rx, int ry, long long limit) {
    if (ra >= 0) a = ra & 0xFF;
    if (rx >= 0) x = rx & 0xFF;
    if (ry >= 0) y = ry & 0xFF;
    const int stop = 0x4FFF;   // never code; RTS adds one to the pushed address
    push((stop - 1) >> 8);
    push((stop - 1) & 0xFF);
    pc = address;
    halted = false;
    run(stop, limit);
    return pc == stop;
}

// The interpreter, as nescpu.py's generated one: flags kept as Python keeps them (fn and fz hold
// the last result; only bit 7 and "zero" count).
void Cpu::run(int stop, long long limit) {
    u8* m = mem;
    int A = a, X = x, Y = y, SP = sp, PC = pc;
    long long cyc = cycles;
    int v = p;
    int fn = v & 0x80, fv = (v >> 6) & 1, fd = (v >> 3) & 1, fi = (v >> 2) & 1, fz = (v & 2) ? 0 : 1, fc = v & 1;
    long long end = cyc + limit;
    bool halt = false;
    int t = 0, b = 0, r = 0;

    auto wr = [&](int addr, int val) {
        if (addr < 0x800 || (addr >= 0x6000 && addr < 0x8000)) m[addr] = u8(val);
        else write(addr, val, cyc);
    };
    auto rd16 = [&](int at) { return m[at] | m[(at + 1) & 0xFFFF] << 8; };
    // Addressing modes: set t (and b for the page-cross check)
    auto zp = [&] { t = m[PC]; PC = (PC + 1) & 0xFFFF; };
    auto zpx = [&] { t = (m[PC] + X) & 0xFF; PC = (PC + 1) & 0xFFFF; };
    auto zpy = [&] { t = (m[PC] + Y) & 0xFF; PC = (PC + 1) & 0xFFFF; };
    auto ab = [&] { t = rd16(PC); PC = (PC + 2) & 0xFFFF; };
    auto abx = [&] { b = rd16(PC); PC = (PC + 2) & 0xFFFF; t = (b + X) & 0xFFFF; };
    auto aby = [&] { b = rd16(PC); PC = (PC + 2) & 0xFFFF; t = (b + Y) & 0xFFFF; };
    auto izx = [&] { b = (m[PC] + X) & 0xFF; PC = (PC + 1) & 0xFFFF; t = m[b] | m[(b + 1) & 0xFF] << 8; };
    auto izy = [&] {
        b = m[PC];
        PC = (PC + 1) & 0xFFFF;
        b = m[b] | m[(b + 1) & 0xFF] << 8;
        t = (b + Y) & 0xFFFF;
    };
    auto cross = [&] { if ((b ^ t) & 0xFF00) cyc += 1; };
    auto pack = [&] {
        return ((fn & 0x80) ? 1 : 0) << 7 | fv << 6 | 0x20 | fd << 3 | fi << 2 | ((fz & 0xFF) ? 0 : 1) << 1 | fc;
    };
    auto unpack = [&](int val) {
        fn = val & 0x80; fv = (val >> 6) & 1; fd = (val >> 3) & 1; fi = (val >> 2) & 1;
        fz = (val & 2) ? 0 : 1; fc = val & 1;
    };
    auto pushv = [&](int val) { m[0x100 | SP] = u8(val); SP = (SP - 1) & 0xFF; };
    auto pull = [&] { SP = (SP + 1) & 0xFF; return (int)m[0x100 | SP]; };
    auto adc = [&](int val) {
        r = A + val + fc;
        fv = (~(A ^ val) & (A ^ r) & 0x80) ? 1 : 0;
        fc = r >> 8;
        A = r & 0xFF;
        fn = fz = A;
    };
    auto cmp = [&](int reg, int val) {
        r = reg - val;
        fc = r >= 0 ? 1 : 0;
        fn = fz = r & 0xFF;
    };
    auto branch = [&](bool cond) {
        int off = m[PC];
        PC = (PC + 1) & 0xFFFF;
        if (cond) {
            t = (PC + (off > 127 ? off - 256 : off)) & 0xFFFF;
            cyc += 1 + (((t ^ PC) >> 8) != 0);
            PC = t;
        }
    };
    // Read-modify-write on memory
    auto rmw = [&](int kind) {
        int val = m[t];
        switch (kind) {
            case 0: fc = val >> 7; val = (val << 1) & 0xFF; break;                       // ASL
            case 1: r = ((val << 1) | fc) & 0xFF; fc = val >> 7; val = r; break;          // ROL
            case 2: fc = val & 1; val >>= 1; break;                                      // LSR
            case 3: r = (val >> 1) | (fc << 7); fc = val & 1; val = r; break;            // ROR
            case 4: val = (val + 1) & 0xFF; break;                                        // INC
            case 5: val = (val - 1) & 0xFF; break;                                        // DEC
        }
        wr(t, val);
        fn = fz = val;
    };
    auto acc = [&](int kind) {
        int val = A;
        switch (kind) {
            case 0: fc = val >> 7; val = (val << 1) & 0xFF; break;
            case 1: r = ((val << 1) | fc) & 0xFF; fc = val >> 7; val = r; break;
            case 2: fc = val & 1; val >>= 1; break;
            case 3: r = (val >> 1) | (fc << 7); fc = val & 1; val = r; break;
        }
        A = val;
        fn = fz = val;
    };
    auto imm = [&] { int val = m[PC]; PC = (PC + 1) & 0xFFFF; return val; };

    while (cyc < end) {
        if (PC == stop) break;
        int op = m[PC];
        PC = (PC + 1) & 0xFFFF;
        switch (op) {
// The read group: ORA AND EOR ADC LDA CMP SBC, by addressing mode
#define READ_OPS(base, body)                                              \
    case base + 0x01: cyc += 6; izx(); { int val = m[t]; body; } break;   \
    case base + 0x05: cyc += 3; zp(); { int val = m[t]; body; } break;    \
    case base + 0x09: cyc += 2; { int val = imm(); body; } break;         \
    case base + 0x0D: cyc += 4; ab(); { int val = m[t]; body; } break;    \
    case base + 0x11: cyc += 5; izy(); cross(); { int val = m[t]; body; } break; \
    case base + 0x15: cyc += 4; zpx(); { int val = m[t]; body; } break;   \
    case base + 0x19: cyc += 4; aby(); cross(); { int val = m[t]; body; } break; \
    case base + 0x1D: cyc += 4; abx(); cross(); { int val = m[t]; body; } break;
            READ_OPS(0x00, A |= val; fn = fz = A)
            READ_OPS(0x20, A &= val; fn = fz = A)
            READ_OPS(0x40, A ^= val; fn = fz = A)
            READ_OPS(0x60, adc(val))
            READ_OPS(0xA0, A = val; fn = fz = A)
            READ_OPS(0xC0, cmp(A, val))
            READ_OPS(0xE0, adc(val ^ 0xFF))
#undef READ_OPS
            // STA
            case 0x81: cyc += 6; izx(); wr(t, A); break;
            case 0x85: cyc += 3; zp(); wr(t, A); break;
            case 0x8D: cyc += 4; ab(); wr(t, A); break;
            case 0x91: cyc += 6; izy(); wr(t, A); break;
            case 0x95: cyc += 4; zpx(); wr(t, A); break;
            case 0x99: cyc += 5; aby(); wr(t, A); break;
            case 0x9D: cyc += 5; abx(); wr(t, A); break;
// Shifts: ASL ROL LSR ROR
#define SHIFT_OPS(base, kind)                                    \
    case base + 0x0A: cyc += 2; acc(kind); break;               \
    case base + 0x06: cyc += 5; zp(); rmw(kind); break;         \
    case base + 0x0E: cyc += 6; ab(); rmw(kind); break;         \
    case base + 0x16: cyc += 6; zpx(); rmw(kind); break;        \
    case base + 0x1E: cyc += 7; abx(); rmw(kind); break;
            SHIFT_OPS(0x00, 0)
            SHIFT_OPS(0x20, 1)
            SHIFT_OPS(0x40, 2)
            SHIFT_OPS(0x60, 3)
#undef SHIFT_OPS
            case 0xE6: cyc += 5; zp(); rmw(4); break;
            case 0xEE: cyc += 6; ab(); rmw(4); break;
            case 0xF6: cyc += 6; zpx(); rmw(4); break;
            case 0xFE: cyc += 7; abx(); rmw(4); break;
            case 0xC6: cyc += 5; zp(); rmw(5); break;
            case 0xCE: cyc += 6; ab(); rmw(5); break;
            case 0xD6: cyc += 6; zpx(); rmw(5); break;
            case 0xDE: cyc += 7; abx(); rmw(5); break;
            // LDX
            case 0xA2: cyc += 2; X = imm(); fn = fz = X; break;
            case 0xA6: cyc += 3; zp(); X = m[t]; fn = fz = X; break;
            case 0xAE: cyc += 4; ab(); X = m[t]; fn = fz = X; break;
            case 0xB6: cyc += 4; zpy(); X = m[t]; fn = fz = X; break;
            case 0xBE: cyc += 4; aby(); cross(); X = m[t]; fn = fz = X; break;
            // LDY
            case 0xA0: cyc += 2; Y = imm(); fn = fz = Y; break;
            case 0xA4: cyc += 3; zp(); Y = m[t]; fn = fz = Y; break;
            case 0xAC: cyc += 4; ab(); Y = m[t]; fn = fz = Y; break;
            case 0xB4: cyc += 4; zpx(); Y = m[t]; fn = fz = Y; break;
            case 0xBC: cyc += 4; abx(); cross(); Y = m[t]; fn = fz = Y; break;
            // STX STY
            case 0x86: cyc += 3; zp(); wr(t, X); break;
            case 0x8E: cyc += 4; ab(); wr(t, X); break;
            case 0x96: cyc += 4; zpy(); wr(t, X); break;
            case 0x84: cyc += 3; zp(); wr(t, Y); break;
            case 0x8C: cyc += 4; ab(); wr(t, Y); break;
            case 0x94: cyc += 4; zpx(); wr(t, Y); break;
            // CPX CPY
            case 0xE0: cyc += 2; cmp(X, imm()); break;
            case 0xE4: cyc += 3; zp(); cmp(X, m[t]); break;
            case 0xEC: cyc += 4; ab(); cmp(X, m[t]); break;
            case 0xC0: cyc += 2; cmp(Y, imm()); break;
            case 0xC4: cyc += 3; zp(); cmp(Y, m[t]); break;
            case 0xCC: cyc += 4; ab(); cmp(Y, m[t]); break;
            // BIT
            case 0x24: case 0x2C: {
                cyc += op == 0x24 ? 3 : 4;
                if (op == 0x24) zp(); else ab();
                int val = m[t];
                fn = val;
                fv = (val >> 6) & 1;
                fz = A & val;
                break;
            }
            // Branches
            case 0x10: cyc += 2; branch(!(fn & 0x80)); break;
            case 0x30: cyc += 2; branch(fn & 0x80); break;
            case 0x50: cyc += 2; branch(!fv); break;
            case 0x70: cyc += 2; branch(fv); break;
            case 0x90: cyc += 2; branch(!fc); break;
            case 0xB0: cyc += 2; branch(fc); break;
            case 0xD0: cyc += 2; branch(fz & 0xFF); break;
            case 0xF0: cyc += 2; branch(!(fz & 0xFF)); break;
            // Jumps and the stack
            case 0x20: {
                cyc += 6;
                t = rd16(PC);
                r = (PC + 1) & 0xFFFF;
                pushv(r >> 8);
                pushv(r & 0xFF);
                PC = t;
                break;
            }
            case 0x4C: cyc += 3; PC = rd16(PC); break;
            case 0x6C: cyc += 5; b = rd16(PC); PC = m[b] | m[(b & 0xFF00) | ((b + 1) & 0xFF)] << 8; break;
            case 0x60: { cyc += 6; int lo = pull(); int hi = pull(); PC = ((hi << 8 | lo) + 1) & 0xFFFF; break; }
            case 0x40: { cyc += 6; unpack(pull()); int lo = pull(); int hi = pull(); PC = hi << 8 | lo; break; }
            case 0x00: cyc += 7; halt = true; goto done;
            case 0x08: cyc += 3; pushv(pack() | 0x10); break;
            case 0x28: cyc += 4; unpack(pull()); break;
            case 0x48: cyc += 3; pushv(A); break;
            case 0x68: cyc += 4; A = pull(); fn = fz = A; break;
            // Registers
            case 0xAA: cyc += 2; X = A; fn = fz = X; break;
            case 0xA8: cyc += 2; Y = A; fn = fz = Y; break;
            case 0x8A: cyc += 2; A = X; fn = fz = A; break;
            case 0x98: cyc += 2; A = Y; fn = fz = A; break;
            case 0xBA: cyc += 2; X = SP; fn = fz = X; break;
            case 0x9A: cyc += 2; SP = X; break;
            case 0xE8: cyc += 2; X = (X + 1) & 0xFF; fn = fz = X; break;
            case 0xC8: cyc += 2; Y = (Y + 1) & 0xFF; fn = fz = Y; break;
            case 0xCA: cyc += 2; X = (X - 1) & 0xFF; fn = fz = X; break;
            case 0x88: cyc += 2; Y = (Y - 1) & 0xFF; fn = fz = Y; break;
            // Flags
            case 0x18: cyc += 2; fc = 0; break;
            case 0x38: cyc += 2; fc = 1; break;
            case 0x58: cyc += 2; fi = 0; break;
            case 0x78: cyc += 2; fi = 1; break;
            case 0xB8: cyc += 2; fv = 0; break;
            case 0xD8: cyc += 2; fd = 0; break;
            case 0xF8: cyc += 2; fd = 1; break;
            // NOPs, official and the unofficial ones games and rips contain
            case 0xEA: case 0x1A: case 0x3A: case 0x5A: case 0x7A: case 0xDA: case 0xFA: cyc += 2; break;
            case 0x80: case 0x82: case 0x89: case 0xC2: case 0xE2: cyc += 2; PC = (PC + 1) & 0xFFFF; break;
            case 0x04: case 0x44: case 0x64: cyc += 3; zp(); break;
            case 0x14: case 0x34: case 0x54: case 0x74: case 0xD4: case 0xF4: cyc += 4; zpx(); break;
            case 0x0C: cyc += 4; ab(); break;
            case 0x1C: case 0x3C: case 0x5C: case 0x7C: case 0xDC: case 0xFC: cyc += 4; abx(); cross(); break;
            default:
                cyc += 2;
                halt = true;
                PC = (PC - 1) & 0xFFFF;
                goto done;
        }
    }
done:
    a = A; x = X; y = Y; sp = SP; pc = PC; cycles = cyc; halted = halt;
    p = pack();
}

}  // namespace nes
