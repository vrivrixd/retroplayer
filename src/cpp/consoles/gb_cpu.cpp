#include "gb_cpu.h"

namespace gb {

Machine::Machine(const Bytes& r, std::string m) {
    size_t size = std::max<size_t>(0x8000, (r.size() + 0x3FFF) & ~(size_t)0x3FFF);
    rom = r;
    rom.resize(size, 0);
    banks = (int)(size / 0x4000);
    if (m.empty()) {
        int kind = rom[0x147];
        if (kind >= 0x01 && kind <= 0x03) m = "mbc1";
        else if (kind >= 0x0F && kind <= 0x13) m = "mbc3";
        else if (kind >= 0x19 && kind <= 0x1E) m = "mbc5";
        else m = "none";
    }
    mbc = m;
    memcpy(mem, rom.data(), 0x8000);
}

void Machine::select_bank(int bank) {
    bank %= banks;
    if (bank != rom_bank) {
        rom_bank = bank;
        memcpy(mem + 0x4000, rom.data() + (size_t)bank * 0x4000, 0x4000);
    }
}

void Machine::write(int address, int value, long long cycle) {
    if (address < 0x8000) {
        if (mbc == "gbs") {
            if (address >= 0x2000 && address < 0x4000 && value) select_bank(value);
        } else if (mbc == "mbc1") {
            if (address >= 0x2000 && address < 0x4000) bank_low_ = (value & 0x1F) ? (value & 0x1F) : 1;
            else if (address >= 0x4000 && address < 0x6000) bank_high_ = value & 3;
            else return;
            select_bank(bank_high_ << 5 | bank_low_);
        } else if (mbc == "mbc3") {
            if (address >= 0x2000 && address < 0x4000) select_bank((value & 0x7F) ? (value & 0x7F) : 1);
        } else if (mbc == "mbc5") {
            if (address >= 0x2000 && address < 0x3000) bank_low_ = value;
            else if (address >= 0x3000 && address < 0x4000) bank_high_ = value & 1;
            else return;
            select_bank(bank_high_ << 8 | bank_low_);
        }
        return;
    }
    if (address >= 0xE000 && address < 0xFE00) {
        write(address - 0x2000, value, cycle);
        return;
    }
    if (address >= 0xFF10 && address < 0xFF40) {
        events.push_back({cycle < 0 ? cycles : cycle, address, value});
    } else if (address == 0xFF70) {
        int bank = (value & 7) ? (value & 7) : 1;
        if (bank != wram_bank_) {
            memcpy(wram_[wram_bank_], mem + 0xD000, 0x1000);
            memcpy(mem + 0xD000, wram_[bank], 0x1000);
            wram_bank_ = bank;
        }
    } else if (address == 0xFF04) {
        value = 0;
    }
    mem[address] = u8(value);
}

void Machine::push(int value) {
    sp = (sp - 2) & 0xFFFF;
    mem[sp] = u8(value & 0xFF);
    mem[(sp + 1) & 0xFFFF] = u8(value >> 8);
}

bool Machine::call(int address, int ra, int de, int hl, int bc, long long limit, int watch,
                   const std::function<void(Machine&)>& on_watch) {
    if (ra >= 0) a = ra & 0xFF;
    if (de >= 0) { d = (de >> 8) & 0xFF; e = de & 0xFF; }
    if (hl >= 0) { h = (hl >> 8) & 0xFF; l = hl & 0xFF; }
    if (bc >= 0) { b = (bc >> 8) & 0xFF; c = bc & 0xFF; }
    const int stop = 0xFEED;
    push(stop);
    pc = address;
    if (watch < 0) {
        halted = false;
        run(stop, limit, -1);
        return pc == stop;
    }
    long long end = cycles + limit;
    for (;;) {
        halted = false;
        run(stop, end - cycles, watch);
        if (pc != watch || halted || cycles >= end) return pc == stop;
        on_watch(*this);
        run(stop, 1, -1);
    }
}

void Machine::run(int stop, long long limit, int watch) {
    u8* m = mem;
    int A = a, F = f, B = b, C = c, D = d, E = e, H = h, L = l, SP = sp, PC = pc;
    long long cyc = cycles;
    long long end = cyc + limit;
    bool halt = false;
    int n = 0, t = 0, v = 0, k = 0;

    auto wr = [&](int x, int val) {
        if ((x >= 0x8000 && x < 0xE000) || (x >= 0xFF80 && x < 0xFFFF)) m[x] = u8(val);
        else write(x, val, cyc);
    };
    auto hl = [&] { return H << 8 | L; };
    auto imm8 = [&] { n = m[PC]; PC = (PC + 1) & 0xFFFF; };
    auto imm16 = [&] { n = m[PC] | m[(PC + 1) & 0xFFFF] << 8; PC = (PC + 2) & 0xFFFF; };
    auto pushw = [&](int hi, int lo) {
        SP = (SP - 1) & 0xFFFF;
        wr(SP, hi);
        SP = (SP - 1) & 0xFFFF;
        wr(SP, lo);
    };
    auto cond = [&](int y) {
        switch (y) {
            case 0: return !(F & 0x80);
            case 1: return (F & 0x80) != 0;
            case 2: return !(F & 0x10);
            default: return (F & 0x10) != 0;
        }
    };
    auto reg = [&](int z) -> int& {
        static int dummy;
        switch (z) {
            case 0: return B;
            case 1: return C;
            case 2: return D;
            case 3: return E;
            case 4: return H;
            case 5: return L;
            case 7: return A;
        }
        return dummy;
    };
    auto alu = [&](int op, int val) {
        v = val;
        switch (op) {
            case 0:
                t = A + v;
                F = (!(t & 0xFF)) << 7 | (((A & 15) + (v & 15)) > 15) << 5 | (t > 255) << 4;
                A = t & 0xFF;
                break;
            case 1:
                k = (F >> 4) & 1;
                t = A + v + k;
                F = (!(t & 0xFF)) << 7 | (((A & 15) + (v & 15) + k) > 15) << 5 | (t > 255) << 4;
                A = t & 0xFF;
                break;
            case 2:
            case 7:
                t = A - v;
                F = 0x40 | (!(t & 0xFF)) << 7 | ((A & 15) < (v & 15)) << 5 | (t < 0) << 4;
                if (op == 2) A = t & 0xFF;
                break;
            case 3:
                k = (F >> 4) & 1;
                t = A - v - k;
                F = 0x40 | (!(t & 0xFF)) << 7 | (((A & 15) - (v & 15) - k) < 0) << 5 | (t < 0) << 4;
                A = t & 0xFF;
                break;
            case 4: A &= v; F = (!A) << 7 | 0x20; break;
            case 5: A ^= v; F = (!A) << 7; break;
            default: A |= v; F = (!A) << 7; break;
        }
    };
    auto ret = [&] {
        n = m[SP];
        t = m[(SP + 1) & 0xFFFF];
        SP = (SP + 2) & 0xFFFF;
        PC = t << 8 | n;
    };
    auto invalid = [&] {
        halt = true;
        PC = (PC - 1) & 0xFFFF;
    };

    while (cyc < end) {
        if (PC == stop || PC == watch) break;
        int op = m[PC];
        PC = (PC + 1) & 0xFFFF;
        int x = op >> 6, y = (op >> 3) & 7, z = op & 7, p = y >> 1, q = y & 1;
        if (x == 1) {
            if (op == 0x76) {
                cyc += 4;
                halt = true;
                break;
            }
            if (y == 6) { cyc += 8; wr(hl(), reg(z)); }
            else if (z == 6) { cyc += 8; reg(y) = m[hl()]; }
            else { cyc += 4; reg(y) = reg(z); }
            continue;
        }
        if (x == 2) {
            if (z == 6) { cyc += 8; alu(y, m[hl()]); }
            else { cyc += 4; alu(y, reg(z)); }
            continue;
        }
        if (x == 0) {
            switch (z) {
                case 0:
                    if (y == 0) cyc += 4;
                    else if (y == 1) {
                        cyc += 20;
                        imm16();
                        wr(n, SP & 0xFF);
                        wr((n + 1) & 0xFFFF, SP >> 8);
                    } else if (y == 2) {
                        cyc += 4;
                        PC = (PC + 1) & 0xFFFF;
                    } else if (y == 3) {
                        cyc += 12;
                        n = m[PC];
                        PC = (PC + 1 + (n > 127 ? n - 256 : n)) & 0xFFFF;
                    } else {
                        cyc += 8;
                        if (cond(y - 4)) {
                            n = m[PC];
                            PC = (PC + 1 + (n > 127 ? n - 256 : n)) & 0xFFFF;
                            cyc += 4;
                        } else {
                            PC = (PC + 1) & 0xFFFF;
                        }
                    }
                    break;
                case 1:
                    cyc += q == 0 ? 12 : 8;
                    if (q == 0) {
                        imm16();
                        if (p == 3) SP = n;
                        else if (p == 0) { B = n >> 8; C = n & 0xFF; }
                        else if (p == 1) { D = n >> 8; E = n & 0xFF; }
                        else { H = n >> 8; L = n & 0xFF; }
                    } else {
                        int rr = p == 3 ? SP : p == 0 ? (B << 8 | C) : p == 1 ? (D << 8 | E) : (H << 8 | L);
                        n = hl();
                        t = n + rr;
                        F = (F & 0x80) | (((n & 0xFFF) + (rr & 0xFFF)) > 0xFFF) << 5 | (t > 0xFFFF) << 4;
                        H = (t >> 8) & 0xFF;
                        L = t & 0xFF;
                    }
                    break;
                case 2: {
                    cyc += 8;
                    int address = p == 0 ? (B << 8 | C) : p == 1 ? (D << 8 | E) : hl();
                    if (q == 0) wr(address, A);
                    else A = m[address];
                    if (p == 2) { n = (hl() + 1) & 0xFFFF; H = n >> 8; L = n & 0xFF; }
                    else if (p == 3) { n = (hl() - 1) & 0xFFFF; H = n >> 8; L = n & 0xFF; }
                    break;
                }
                case 3:
                    cyc += 8;
                    if (p == 3) SP = (SP + (q == 0 ? 1 : -1)) & 0xFFFF;
                    else {
                        int& hi = p == 0 ? B : p == 1 ? D : H;
                        int& lo = p == 0 ? C : p == 1 ? E : L;
                        if (q == 0) { lo = (lo + 1) & 0xFF; if (lo == 0) hi = (hi + 1) & 0xFF; }
                        else { lo = (lo - 1) & 0xFF; if (lo == 0xFF) hi = (hi - 1) & 0xFF; }
                    }
                    break;
                case 4:
                case 5: {
                    int src = y == 6 ? m[hl()] : reg(y);
                    if (z == 4) {
                        t = (src + 1) & 0xFF;
                        F = (F & 0x10) | (!t) << 7 | ((t & 15) == 0) << 5;
                    } else {
                        t = (src - 1) & 0xFF;
                        F = (F & 0x10) | 0x40 | (!t) << 7 | ((t & 15) == 15) << 5;
                    }
                    if (y == 6) { cyc += 12; wr(hl(), t); }
                    else { cyc += 4; reg(y) = t; }
                    break;
                }
                case 6:
                    if (y == 6) { cyc += 12; imm8(); wr(hl(), n); }
                    else { cyc += 8; imm8(); reg(y) = n; }
                    break;
                default:
                    cyc += 4;
                    switch (y) {
                        case 0: k = A >> 7; A = ((A << 1) | k) & 0xFF; F = k << 4; break;
                        case 1: k = A & 1; A = (A >> 1) | (k << 7); F = k << 4; break;
                        case 2: k = A >> 7; A = ((A << 1) | ((F >> 4) & 1)) & 0xFF; F = k << 4; break;
                        case 3: k = A & 1; A = (A >> 1) | ((F & 0x10) << 3); F = k << 4; break;
                        case 4:
                            if (!(F & 0x40)) {
                                if ((F & 0x10) || A > 0x99) { A += 0x60; F |= 0x10; }
                                if ((F & 0x20) || (A & 0xF) > 9) A += 6;
                            } else {
                                if (F & 0x10) A -= 0x60;
                                if (F & 0x20) A -= 6;
                            }
                            A &= 0xFF;
                            F = (F & 0x50) | (!A) << 7;
                            break;
                        case 5: A ^= 0xFF; F |= 0x60; break;
                        case 6: F = (F & 0x80) | 0x10; break;
                        default: F = (F & 0x80) | ((F & 0x10) ^ 0x10); break;
                    }
            }
            if (halt) break;
            continue;
        }
        // x == 3
        switch (z) {
            case 0:
                if (y < 4) {
                    cyc += 8;
                    if (cond(y)) { ret(); cyc += 12; }
                } else if (y == 4) { cyc += 12; imm8(); wr(0xFF00 | n, A); }
                else if (y == 6) { cyc += 12; imm8(); A = m[0xFF00 | n]; }
                else {
                    cyc += y == 5 ? 16 : 12;
                    n = m[PC];
                    PC = (PC + 1) & 0xFFFF;
                    int s = n > 127 ? n - 256 : n;
                    int fl = (((SP & 15) + (n & 15)) > 15) << 5 | (((SP & 0xFF) + n) > 0xFF) << 4;
                    if (y == 5) { SP = (SP + s) & 0xFFFF; F = fl; }
                    else { t = (SP + s) & 0xFFFF; H = t >> 8; L = t & 0xFF; F = fl; }
                }
                break;
            case 1:
                if (q == 0) {
                    cyc += 12;
                    int lo = m[SP], hi = m[(SP + 1) & 0xFFFF];
                    SP = (SP + 2) & 0xFFFF;
                    if (p == 3) { F = lo & 0xF0; A = hi; }
                    else if (p == 0) { C = lo; B = hi; }
                    else if (p == 1) { E = lo; D = hi; }
                    else { L = lo; H = hi; }
                } else if (p == 0 || p == 1) { cyc += 16; ret(); }
                else if (p == 2) { cyc += 4; PC = hl(); }
                else { cyc += 8; SP = hl(); }
                break;
            case 2:
                if (y < 4) {
                    cyc += 12;
                    imm16();
                    if (cond(y)) { PC = n; cyc += 4; }
                } else if (y == 4) { cyc += 8; wr(0xFF00 | C, A); }
                else if (y == 6) { cyc += 8; A = m[0xFF00 | C]; }
                else if (y == 5) { cyc += 16; imm16(); wr(n, A); }
                else { cyc += 16; imm16(); A = m[n]; }
                break;
            case 3:
                if (y == 0) { cyc += 16; imm16(); PC = n; }
                else if (y == 1) {
                    op = m[PC];
                    PC = (PC + 1) & 0xFFFF;
                    int cx = op >> 6, cy = (op >> 3) & 7, cz = op & 7;
                    bool memory = cz == 6;
                    v = memory ? m[hl()] : reg(cz);
                    if (cx == 0) {
                        cyc += memory ? 16 : 8;
                        switch (cy) {
                            case 0: k = v >> 7; v = ((v << 1) | k) & 0xFF; break;
                            case 1: k = v & 1; v = (v >> 1) | (k << 7); break;
                            case 2: k = v >> 7; v = ((v << 1) | ((F >> 4) & 1)) & 0xFF; break;
                            case 3: k = v & 1; v = (v >> 1) | ((F & 0x10) << 3); break;
                            case 4: k = v >> 7; v = (v << 1) & 0xFF; break;
                            case 5: k = v & 1; v = (v >> 1) | (v & 0x80); break;
                            case 6: k = 0; v = ((v << 4) | (v >> 4)) & 0xFF; break;
                            default: k = v & 1; v >>= 1; break;
                        }
                        F = (!v) << 7 | k << 4;
                    } else if (cx == 1) {
                        cyc += memory ? 12 : 8;
                        F = (F & 0x10) | 0x20 | (!(v & (1 << cy))) << 7;
                        break;
                    } else if (cx == 2) {
                        cyc += memory ? 16 : 8;
                        v &= 0xFF ^ (1 << cy);
                    } else {
                        cyc += memory ? 16 : 8;
                        v |= 1 << cy;
                    }
                    if (memory) wr(hl(), v);
                    else reg(cz) = v;
                } else if (y == 6) cyc += 4;
                else if (y == 7) cyc += 4;
                else { cyc += 4; invalid(); }
                break;
            case 4:
                if (y < 4) {
                    cyc += 12;
                    imm16();
                    if (cond(y)) { pushw(PC >> 8, PC & 0xFF); PC = n; cyc += 12; }
                } else { cyc += 4; invalid(); }
                break;
            case 5:
                if (q == 0) {
                    cyc += 16;
                    if (p == 3) pushw(A, F);
                    else if (p == 0) pushw(B, C);
                    else if (p == 1) pushw(D, E);
                    else pushw(H, L);
                } else if (p == 0) { cyc += 24; imm16(); pushw(PC >> 8, PC & 0xFF); PC = n; }
                else { cyc += 4; invalid(); }
                break;
            case 6: cyc += 8; alu(y, m[PC]); PC = (PC + 1) & 0xFFFF; break;
            default: cyc += 16; pushw(PC >> 8, PC & 0xFF); PC = y * 8; break;
        }
        if (halt) break;
    }
    a = A; f = F; b = B; c = C; d = D; e = E; h = H; l = L; sp = SP; pc = PC; cycles = cyc; halted = halt;
}

}  // namespace gb
