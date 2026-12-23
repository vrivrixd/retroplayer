/* nescore: an NES without a picture, for finding a game's sound code by running the game.
 *
 * The processor runs the whole game
 * from power-on; the picture chip only answers what games wait for; the cartridge's wiring
 * switches the program in; and, while the game runs, the routines being run are followed so that
 * the sound code can be told from the rest. nes.py drives it (the search itself is in Python).
 *
 * Build: gcc -O2 -shared -static -o nescore.dll nescore.c
 */

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define EXPORT __declspec(dllexport)

/* ------------------------------------------------------------------ the processor */

enum { MI, MA, MIM, MZ, MZX, MZY, MABS, MAX_, MAY, MIND, MIX, MIY, MREL };
enum { ADC, AND, ASL, BCC, BCS, BEQ, BIT, BMI, BNE, BPL, BRK, BVC, BVS, CLC, CLD, CLI, CLV, CMP, CPX, CPY, DEC, DEX, DEY,
       EOR, INC, INX, INY, JMP, JSR, LDA, LDX, LDY, LSR, NOP, ORA, PHA, PHP, PLA, PLP, ROL, ROR, RTI, RTS, SBC, SEC, SED,
       SEI, STA, STX, STY, TAX, TAY, TSX, TXA, TXS, TYA, LAX, SAX, DCP, ISB, SLO, RLA, SRE, RRA, ANC, ALR, ARR, AXS, KIL };

static const char *TABLE =
    "BRK i|ORA Ix|KIL i|SLO Ix|NOP z|ORA z|ASL z|SLO z|PHP i|ORA #|ASL a|ANC #|NOP A|ORA A|ASL A|SLO A|"
    "BPL r|ORA Iy|KIL i|SLO Iy|NOP zx|ORA zx|ASL zx|SLO zx|CLC i|ORA Ay|NOP i|SLO Ay|NOP Ax|ORA Ax|ASL Ax|SLO Ax|"
    "JSR A|AND Ix|KIL i|RLA Ix|BIT z|AND z|ROL z|RLA z|PLP i|AND #|ROL a|ANC #|BIT A|AND A|ROL A|RLA A|"
    "BMI r|AND Iy|KIL i|RLA Iy|NOP zx|AND zx|ROL zx|RLA zx|SEC i|AND Ay|NOP i|RLA Ay|NOP Ax|AND Ax|ROL Ax|RLA Ax|"
    "RTI i|EOR Ix|KIL i|SRE Ix|NOP z|EOR z|LSR z|SRE z|PHA i|EOR #|LSR a|ALR #|JMP A|EOR A|LSR A|SRE A|"
    "BVC r|EOR Iy|KIL i|SRE Iy|NOP zx|EOR zx|LSR zx|SRE zx|CLI i|EOR Ay|NOP i|SRE Ay|NOP Ax|EOR Ax|LSR Ax|SRE Ax|"
    "RTS i|ADC Ix|KIL i|RRA Ix|NOP z|ADC z|ROR z|RRA z|PLA i|ADC #|ROR a|ARR #|JMP I|ADC A|ROR A|RRA A|"
    "BVS r|ADC Iy|KIL i|RRA Iy|NOP zx|ADC zx|ROR zx|RRA zx|SEI i|ADC Ay|NOP i|RRA Ay|NOP Ax|ADC Ax|ROR Ax|RRA Ax|"
    "NOP #|STA Ix|NOP #|SAX Ix|STY z|STA z|STX z|SAX z|DEY i|NOP #|TXA i|NOP #|STY A|STA A|STX A|SAX A|"
    "BCC r|STA Iy|KIL i|NOP Iy|STY zx|STA zx|STX zy|SAX zy|TYA i|STA Ay|TXS i|NOP Ay|NOP Ax|STA Ax|NOP Ay|NOP Ay|"
    "LDY #|LDA Ix|LDX #|LAX Ix|LDY z|LDA z|LDX z|LAX z|TAY i|LDA #|TAX i|LAX #|LDY A|LDA A|LDX A|LAX A|"
    "BCS r|LDA Iy|KIL i|LAX Iy|LDY zx|LDA zx|LDX zy|LAX zy|CLV i|LDA Ay|TSX i|NOP Ay|LDY Ax|LDA Ax|LDX Ay|LAX Ay|"
    "CPY #|CMP Ix|NOP #|DCP Ix|CPY z|CMP z|DEC z|DCP z|INY i|CMP #|DEX i|AXS #|CPY A|CMP A|DEC A|DCP A|"
    "BNE r|CMP Iy|KIL i|DCP Iy|NOP zx|CMP zx|DEC zx|DCP zx|CLD i|CMP Ay|NOP i|DCP Ay|NOP Ax|CMP Ax|DEC Ax|DCP Ax|"
    "CPX #|SBC Ix|NOP #|ISB Ix|CPX z|SBC z|INC z|ISB z|INX i|SBC #|NOP i|SBC #|CPX A|SBC A|INC A|ISB A|"
    "BEQ r|SBC Iy|KIL i|ISB Iy|NOP zx|SBC zx|INC zx|ISB zx|SED i|SBC Ay|NOP i|ISB Ay|NOP Ax|SBC Ax|INC Ax|ISB Ax";

static const char *OPS[] = { "ADC", "AND", "ASL", "BCC", "BCS", "BEQ", "BIT", "BMI", "BNE", "BPL", "BRK", "BVC", "BVS",
    "CLC", "CLD", "CLI", "CLV", "CMP", "CPX", "CPY", "DEC", "DEX", "DEY", "EOR", "INC", "INX", "INY", "JMP", "JSR", "LDA",
    "LDX", "LDY", "LSR", "NOP", "ORA", "PHA", "PHP", "PLA", "PLP", "ROL", "ROR", "RTI", "RTS", "SBC", "SEC", "SED", "SEI",
    "STA", "STX", "STY", "TAX", "TAY", "TSX", "TXA", "TXS", "TYA", "LAX", "SAX", "DCP", "ISB", "SLO", "RLA", "SRE", "RRA",
    "ANC", "ALR", "ARR", "AXS", "KIL" };

static uint8_t g_op[256], g_mode[256], g_cost[256];
static int g_ready;

static int rewrites(int op)
{
    return op == ASL || op == LSR || op == ROL || op == ROR || op == INC || op == DEC || op == DCP || op == ISB ||
           op == SLO || op == RLA || op == SRE || op == RRA;
}

static void build_tables(void)
{
    const char *p = TABLE;
    int i;
    if (g_ready) return;
    for (i = 0; i < 256; ++i) {
        char name[4], mode[3];
        int k, n = 0, op = KIL, m = MI, cycles;
        memcpy(name, p, 3); name[3] = 0; p += 4;
        while (*p && *p != '|' && n < 2) mode[n++] = *p++;
        mode[n] = 0;
        if (*p == '|') ++p;
        for (k = 0; k <= KIL; ++k) if (!strcmp(OPS[k], name)) op = k;
        if (!strcmp(mode, "i")) m = MI; else if (!strcmp(mode, "a")) m = MA; else if (!strcmp(mode, "#")) m = MIM;
        else if (!strcmp(mode, "z")) m = MZ; else if (!strcmp(mode, "zx")) m = MZX; else if (!strcmp(mode, "zy")) m = MZY;
        else if (!strcmp(mode, "A")) m = MABS; else if (!strcmp(mode, "Ax")) m = MAX_; else if (!strcmp(mode, "Ay")) m = MAY;
        else if (!strcmp(mode, "I")) m = MIND; else if (!strcmp(mode, "Ix")) m = MIX; else if (!strcmp(mode, "Iy")) m = MIY;
        else m = MREL;
        if (op == JSR || op == RTS || op == RTI) cycles = 6;
        else if (op == BRK) cycles = 7;
        else if (op == PHA || op == PHP) cycles = 3;
        else if (op == PLA || op == PLP) cycles = 4;
        else if (op == JMP) cycles = m == MABS ? 3 : 5;
        else if (m == MZ) cycles = 3;
        else if (m == MZX || m == MZY || m == MABS || m == MAX_ || m == MAY) cycles = 4;
        else if (m == MIX) cycles = 6;
        else if (m == MIY) cycles = 5;
        else cycles = 2;
        if (rewrites(op) && m != MA) cycles += 2;
        g_op[i] = (uint8_t)op; g_mode[i] = (uint8_t)m; g_cost[i] = (uint8_t)cycles;
    }
    g_ready = 1;
}

/* ------------------------------------------------------------------ the sound chip, as followed */

static const uint8_t LENGTHS[32] = { 10, 254, 20, 2, 40, 4, 80, 6, 160, 8, 60, 10, 14, 12, 26, 14, 12, 16, 24, 18, 48,
                                     20, 96, 22, 192, 24, 72, 26, 16, 28, 32, 30 };
static const short SAMPLE_PERIODS[16] = { 428, 380, 340, 320, 286, 254, 226, 214, 190, 160, 142, 128, 106, 84, 72, 54 };

typedef struct { int start, loop, constant, setting, divider, level; } Env;
typedef struct { Env env; int enabled, duty, period, length, struck, sweep_on, sweep_period, sweep_down, sweep_shift,
                 sweep_reload, sweep_divider, first; } Pulse;
typedef struct {
    Pulse pulse[2];
    Env noise_env;
    int noise_enabled, noise_length, noise_period, noise_short, noise_struck;
    int tri_enabled, tri_period, tri_length, tri_linear, tri_reload, tri_control, tri_reloading, tri_struck;
    int sample_address, sample_length, sample_rate, sample_loops;
    double sample_frames;
} Apu;
typedef struct { int on, period, volume, shape, struck; } Voice;

static int env_volume(const Env *e) { return e->constant ? e->setting : e->level; }

static void env_clock(Env *e)
{
    if (e->start) { e->start = 0; e->level = 15; e->divider = e->setting; }
    else if (e->divider > 0) e->divider--;
    else { e->divider = e->setting; e->level = e->level > 0 ? e->level - 1 : e->loop ? 15 : 0; }
}

static int pulse_target(const Pulse *p)
{
    return p->period + (p->sweep_down ? -(p->period >> p->sweep_shift) - (p->first ? 1 : 0) : p->period >> p->sweep_shift);
}

static int pulse_muted(const Pulse *p) { return p->period < 8 || pulse_target(p) > 0x7FF; }

static void pulse_length(Pulse *p)
{
    if (!p->env.loop && p->length > 0) p->length--;
    if (p->sweep_divider == 0 && p->sweep_on && p->sweep_shift > 0 && !pulse_muted(p)) {
        int t = pulse_target(p);
        p->period = t < 0 ? 0 : t;
    }
    if (p->sweep_divider == 0 || p->sweep_reload) { p->sweep_divider = p->sweep_period; p->sweep_reload = 0; }
    else p->sweep_divider--;
}

static void pulse_write(Pulse *p, int reg, int v)
{
    switch (reg) {
    case 0: p->duty = v >> 6; p->env.loop = (v & 0x20) != 0; p->env.constant = (v & 0x10) != 0; p->env.setting = v & 15; break;
    case 1: p->sweep_on = (v & 0x80) != 0; p->sweep_period = (v >> 4) & 7; p->sweep_down = (v & 8) != 0;
            p->sweep_shift = v & 7; p->sweep_reload = 1; break;
    case 2: p->period = (p->period & 0x700) | v; break;
    default:
        p->period = (p->period & 0xFF) | ((v & 7) << 8);
        if (p->enabled) p->length = LENGTHS[v >> 3];
        p->env.start = 1; p->struck = 1;
    }
}

static void apu_init(Apu *a)
{
    memset(a, 0, sizeof *a);
    a->pulse[0].first = 1;
    a->sample_address = 0xC000;
    a->sample_length = 1;
}

static void apu_quarter(Apu *a)
{
    env_clock(&a->pulse[0].env); env_clock(&a->pulse[1].env); env_clock(&a->noise_env);
    if (a->tri_reloading) a->tri_linear = a->tri_reload;
    else if (a->tri_linear > 0) a->tri_linear--;
    if (!a->tri_control) a->tri_reloading = 0;
}

static void apu_half(Apu *a)
{
    pulse_length(&a->pulse[0]); pulse_length(&a->pulse[1]);
    if (!a->tri_control && a->tri_length > 0) a->tri_length--;
    if (!a->noise_env.loop && a->noise_length > 0) a->noise_length--;
}

static int apu_status(const Apu *a)
{
    return (a->pulse[0].length > 0) | (a->pulse[1].length > 0) << 1 | (a->tri_length > 0) << 2 | (a->noise_length > 0) << 3 |
           (a->sample_frames > 0) << 4;
}

/* One sixtieth: the writes, then the chip's own counters. Fills four voices; returns the address of
 * a sample started, or 0. */
static int apu_frame(Apu *a, const uint16_t *regs, const uint8_t *vals, int n, Voice *out)
{
    int i, started = 0;
    a->pulse[0].struck = a->pulse[1].struck = a->noise_struck = a->tri_struck = 0;
    for (i = 0; i < n; ++i) {
        int r = regs[i], v = vals[i];
        if (r >= 0x4000 && r <= 0x4003) pulse_write(&a->pulse[0], r & 3, v);
        else if (r >= 0x4004 && r <= 0x4007) pulse_write(&a->pulse[1], r & 3, v);
        else switch (r) {
        case 0x4008: a->tri_control = (v & 0x80) != 0; a->tri_reload = v & 0x7F; break;
        case 0x400A: a->tri_period = (a->tri_period & 0x700) | v; break;
        case 0x400B: a->tri_period = (a->tri_period & 0xFF) | ((v & 7) << 8);
                     if (a->tri_enabled) a->tri_length = LENGTHS[v >> 3];
                     a->tri_reloading = 1; a->tri_struck = 1; break;
        case 0x400C: a->noise_env.loop = (v & 0x20) != 0; a->noise_env.constant = (v & 0x10) != 0;
                     a->noise_env.setting = v & 15; break;
        case 0x400E: a->noise_short = (v & 0x80) != 0; a->noise_period = v & 15; break;
        case 0x400F: if (a->noise_enabled) a->noise_length = LENGTHS[v >> 3];
                     a->noise_env.start = 1; a->noise_struck = 1; break;
        case 0x4010: a->sample_loops = (v & 0x40) != 0; a->sample_rate = v & 15; break;
        case 0x4012: a->sample_address = 0xC000 + v * 64; break;
        case 0x4013: a->sample_length = v * 16 + 1; break;
        case 0x4017: if (v & 0x80) { apu_quarter(a); apu_half(a); } break;
        case 0x4015:
            a->pulse[0].enabled = v & 1; a->pulse[1].enabled = (v & 2) != 0;
            a->tri_enabled = (v & 4) != 0; a->noise_enabled = (v & 8) != 0;
            if (!a->pulse[0].enabled) a->pulse[0].length = 0;
            if (!a->pulse[1].enabled) a->pulse[1].length = 0;
            if (!a->tri_enabled) a->tri_length = 0;
            if (!a->noise_enabled) a->noise_length = 0;
            if (!(v & 0x10)) a->sample_frames = 0;
            else if (a->sample_frames <= 0) {
                started = a->sample_address;
                a->sample_frames = a->sample_loops ? 1e300
                    : a->sample_length * 8.0 * SAMPLE_PERIODS[a->sample_rate] / 1789772.7272 * 60.0988;
            }
            break;
        }
    }
    apu_quarter(a);
    if (out) {
        for (i = 0; i < 2; ++i) {
            Pulse *p = &a->pulse[i];
            out[i].on = p->enabled && p->length > 0 && !pulse_muted(p) && env_volume(&p->env) > 0;
            out[i].period = p->period; out[i].volume = env_volume(&p->env); out[i].shape = p->duty; out[i].struck = p->struck;
        }
        out[2].on = a->tri_enabled && a->tri_length > 0 && a->tri_linear > 0 && a->tri_period >= 2;
        out[2].period = a->tri_period; out[2].volume = 15; out[2].shape = 0; out[2].struck = a->tri_struck;
        out[3].on = a->noise_enabled && a->noise_length > 0 && env_volume(&a->noise_env) > 0;
        out[3].period = a->noise_period; out[3].volume = env_volume(&a->noise_env); out[3].shape = a->noise_short;
        out[3].struck = a->noise_struck;
    }
    apu_quarter(a); apu_half(a); apu_quarter(a); apu_quarter(a); apu_half(a);
    if (a->sample_frames > 0 && a->sample_frames < 1e299) a->sample_frames--;
    return started;
}

static uint64_t voice_code(const Voice *v)
{
    return v->on ? 1ull | ((uint64_t)v->period << 1) | ((uint64_t)v->volume << 12) | ((uint64_t)v->shape << 16) : 0;
}

/* ------------------------------------------------------------------ the machine */

#define MAX_WRITES 4096
#define MAX_DEPTH 48
#define MAX_CALLS 32
#define MEM_SIZE 0x2800
#define NREGS (16 + 0x400)
#define RETURN_ADDRESS 0x4100

enum { L_NONE, L_CNROM, L_UXROM, L_AXROM, L_MMC2, L_COLORDREAMS, L_NINA1, L_IREM, L_GXROM, L_SUNSOFT4, L_SUNSOFT5,
       L_CAMERICA, L_NINA3, L_QUATTRO, M_MMC1, M_MMC3, M_MMC3T, M_MMC5 };

typedef struct {
    int id, target, interrupt, other, order, entries, frames_entered, last_frame, first_frame, hits, depth, offset;
    int a, x, y, banks;            /* banks: a snapshot index, or -1 */
} Routine;

typedef struct { int routine, stack, a, x, y, banks, plays; } Call;

typedef struct { int target, id, a, x, y, banks, offset; } PlayCall;

typedef struct {
    uint8_t ram[0x800], wram[0x2000];
    int regs[NREGS];
    int a, x, y, s, p, pc, halted;
    int picture_status, picture_interrupts, picture_interrupt_in, picture_interrupt_due, drawing;
    int frame_interrupts, frame_interrupt_due;
    Apu chip;
} State;

typedef struct Machine {
    const uint8_t *prg; int prg_len;
    const uint8_t *chr; int chr_len;
    int kind, pieces[8];
    int regs[NREGS], nregs, version;
    int64_t mmc1_last;
    uint8_t ram[0x800], wram[0x2000], video[0x4000];
    int video_address, video_second, video_down, video_held, pad, strobe;
    int a, x, y, s, p, pc, halted;
    int64_t cycles, count;
    int picture_status, picture_interrupts, picture_interrupt_in, picture_interrupt_due, drawing;
    int frame_interrupts, frame_interrupt_due, sound_status, buttons, whole, strays;
    int nwrites; uint16_t wreg[MAX_WRITES]; uint8_t wval[MAX_WRITES]; int32_t wcyc[MAX_WRITES];
    int64_t frame_start;
    Apu chip;
    uint64_t last_codes[4];
    /* the watcher */
    int watching, stack_work;
    Call stack[MAX_DEPTH]; int depth, inside, serial;
    int written[MEM_SIZE]; uint8_t found_inputs[MEM_SIZE]; uint8_t *inputs;
    int poke_hits[MEM_SIZE], poke_first[MEM_SIZE];
    Routine *routines; int nroutines, cap_routines; int *rmap; int rmap_cap;
    int *play_ids, nplay, *impure_ids, nimpure;
    int **snapshots; int nsnap, cap_snap, snap_version;
    /* paths of routines running at sound chip writes */
    uint64_t *path_keys; int *path_count, *path_len, *path_routines; int npaths, cap_paths;
    PlayCall calls[MAX_CALLS], last_calls[MAX_CALLS]; int ncalls, nlast_calls;
    int frame, first_play_frame;
    double line_end;
} Machine;

static int read8(Machine *m, int address);
static void write8(Machine *m, int address, int value);

/* --------------------------------------------- the cartridge */

static void map_piece(Machine *m, int place, int offset)
{
    int len = m->prg_len;
    m->pieces[place & 7] = ((offset % len) + len) % len;
}

static void map_page(Machine *m, int place, int offset) { map_piece(m, 2 * place, offset); map_piece(m, 2 * place + 1, offset + 0x1000); }

static void map_bank(Machine *m, int upper, int bank)
{
    map_page(m, upper ? 2 : 0, bank * 0x4000);
    map_page(m, upper ? 3 : 1, bank * 0x4000 + 0x2000);
}

static void mapper_apply(Machine *m)
{
    int *R = m->regs, banks = m->prg_len / 0x4000, pages = m->prg_len / 0x2000, place;
    switch (m->kind) {
    case L_NONE: case L_CNROM: map_bank(m, 0, 0); map_bank(m, 1, banks - 1); break;
    case L_UXROM: case L_CAMERICA: case L_SUNSOFT4: map_bank(m, 0, R[0]); map_bank(m, 1, banks - 1); break;
    case L_AXROM: case L_COLORDREAMS: case L_GXROM: case L_NINA1: case L_NINA3:
        map_bank(m, 0, 2 * R[0]); map_bank(m, 1, 2 * R[0] + 1); break;
    case L_MMC2:
        map_page(m, 0, R[0] * 0x2000);
        for (place = 1; place < 4; ++place) map_page(m, place, (pages - 4 + place) * 0x2000);
        break;
    case L_IREM: case L_SUNSOFT5:
        for (place = 0; place < 3; ++place) map_page(m, place, R[place] * 0x2000);
        map_page(m, 3, (pages - 1) * 0x2000);
        break;
    case L_QUATTRO: map_bank(m, 0, R[0] * 4 + R[1]); map_bank(m, 1, R[0] * 4 + 3); break;
    case M_MMC1: {
        int half = banks > 16 ? R[3] & 0x10 : 0, limit = banks < 16 ? banks : 16, bank = R[5] & 15;
        switch ((R[2] >> 2) & 3) {
        case 2: map_bank(m, 0, half); map_bank(m, 1, half + bank % limit); break;
        case 3: map_bank(m, 0, half + bank % limit); map_bank(m, 1, half + limit - 1); break;
        default: map_bank(m, 0, half + (bank & 14) % limit); map_bank(m, 1, half + (bank | 1) % limit);
        }
        break;
    }
    case M_MMC3: case M_MMC3T: {
        int swapped = (R[16] & 0x40) != 0, p[3];
        if (m->kind == M_MMC3T) { if (swapped) { p[0] = R[15]; p[1] = R[6]; p[2] = R[7]; } else { p[0] = R[6]; p[1] = R[7]; p[2] = R[15]; } }
        else { if (swapped) { p[0] = pages - 2; p[1] = R[7]; p[2] = R[6]; } else { p[0] = R[6]; p[1] = R[7]; p[2] = pages - 2; } }
        for (place = 0; place < 3; ++place) map_page(m, place, (p[place] % pages) * 0x2000);
        map_page(m, 3, (pages - 1) * 0x2000);
        break;
    }
    case M_MMC5: {
#define PG(reg, mask) (((R[1 + (reg)] & 0x7F) & (mask)) * 0x2000)
        switch (R[0]) {
        case 0: for (place = 0; place < 4; ++place) map_page(m, place, PG(3, 0x7C) + place * 0x2000); break;
        case 1: for (place = 0; place < 4; ++place) map_page(m, place, PG(place < 2 ? 1 : 3, 0x7E) + (place & 1) * 0x2000); break;
        case 2: map_page(m, 0, PG(1, 0x7E)); map_page(m, 1, PG(1, 0x7E) + 0x2000); map_page(m, 2, PG(2, 0x7F));
                map_page(m, 3, PG(3, 0x7F)); break;
        default: for (place = 0; place < 4; ++place) map_page(m, place, PG(place, 0x7F));
        }
#undef PG
        break;
    }
    }
}

static int mapper_pictures(Machine *m)
{
    switch (m->kind) {
    case L_CNROM: return m->regs[4];
    case L_GXROM: return m->regs[4] & 3;
    case L_COLORDREAMS: return m->regs[4] >> 4;
    }
    return 0;
}

static void mapper_write(Machine *m, int address, int value)
{
    int *R = m->regs;
    m->version++;
    switch (m->kind) {
    case M_MMC1: {
        int64_t now = m->count;
        int heard = now != m->mmc1_last;
        if (address < 0x8000) return;
        m->mmc1_last = now;
        if (!heard) return;
        if (value & 0x80) { R[0] = R[1] = 0; R[2] |= 0x0C; }
        else {
            R[0] |= (value & 1) << R[1];
            if (++R[1] == 5) { R[2 + ((address >> 13) & 3)] = R[0]; R[0] = R[1] = 0; }
        }
        mapper_apply(m);
        return;
    }
    case M_MMC3: case M_MMC3T:
        switch (address & 0xE001) {
        case 0x8000: R[16] = value; break;
        case 0x8001: R[R[16] & (m->kind == M_MMC3T ? 15 : 7)] = value; break;
        case 0xC000: R[17] = value; break;
        case 0xC001: R[19] = 1; break;
        case 0xE000: R[20] = R[21] = 0; break;
        case 0xE001: R[20] = 1; break;
        default: return;
        }
        mapper_apply(m);
        return;
    case M_MMC5:
        if (address == 0x5100) R[0] = value & 3;
        else if (address >= 0x5114 && address <= 0x5117) R[1 + address - 0x5114] = value;
        else if (address == 0x5203) { R[6] = value; return; }
        else if (address == 0x5204) { R[7] = value >> 7; return; }
        else if (address == 0x5205) { R[10] = value; return; }
        else if (address == 0x5206) { R[11] = value; return; }
        else if (address >= 0x5C00 && address <= 0x5FFF) { R[16 + address - 0x5C00] = value; return; }
        else return;
        mapper_apply(m);
        return;
    }
    if (address >= 0x8000) R[4] = value;
    switch (m->kind) {
    case L_UXROM: if (address >= 0x8000) { R[0] = value; break; } return;
    case L_AXROM: if (address >= 0x8000) { R[0] = value & 15; break; } return;
    case L_COLORDREAMS: if (address >= 0x8000) { R[0] = value & 3; break; } return;
    case L_GXROM: if (address >= 0x8000) { R[0] = (value >> 4) & 3; break; } return;
    case L_NINA1: if (address == 0x7FFD) { R[0] = value & 1; break; } return;
    case L_NINA3: if ((address & 0xE100) == 0x4100) { R[0] = (value >> 3) & 7; break; } return;
    case L_MMC2: if ((address & 0xF000) == 0xA000) { R[0] = value & 15; break; } return;
    case L_CAMERICA: if (address >= 0xC000) { R[0] = value; break; } return;
    case L_SUNSOFT4: if (address >= 0xF000) { R[0] = value; break; } return;
    case L_IREM: if (address == 0x8000 || address == 0xA000 || address == 0xC000) { R[(address - 0x8000) >> 13] = value; break; } return;
    case L_SUNSOFT5:
        if ((address & 0xE000) == 0x8000) { R[3] = value & 15; break; }
        if ((address & 0xE000) == 0xA000 && R[3] >= 9 && R[3] <= 11) { R[R[3] - 9] = value & 0x3F; break; }
        return;
    case L_QUATTRO:
        if (address >= 0xC000) { R[1] = value & 3; break; }
        if (address >= 0x8000) { R[0] = (value >> 3) & 3; break; }
        return;
    default: return;
    }
    mapper_apply(m);
}

static int mapper_read(Machine *m, int address)
{
    int *R = m->regs;
    if (m->kind != M_MMC5) return -1;
    if (address == 0x5204) { int st = (R[8] << 7) | 0x40; R[8] = 0; return st; }
    if (address == 0x5205) return (R[10] * R[11]) & 0xFF;
    if (address == 0x5206) return (R[10] * R[11]) >> 8;
    if (address >= 0x5C00 && address <= 0x5FFF) return R[16 + address - 0x5C00];
    return -1;
}

static void mapper_clock_line(Machine *m)
{
    int *R = m->regs;
    if (m->kind == M_MMC3 || m->kind == M_MMC3T) {
        if (R[18] == 0 || R[19]) { R[18] = R[17]; R[19] = 0; } else R[18]--;
        if (R[18] == 0 && R[20]) R[21] = 1;
    } else if (m->kind == M_MMC5) {
        R[9]++;
        if (R[9] == R[6] && R[6]) R[8] = 1;
    }
}

static int mapper_interrupting(Machine *m)
{
    if (m->kind == M_MMC3 || m->kind == M_MMC3T) return m->regs[21] != 0;
    if (m->kind == M_MMC5) return m->regs[8] && m->regs[7];
    return 0;
}

static int mapper_kind(int number, int chr_len)
{
    switch (number) {
    case 0: case 13: return L_NONE;
    case 3: case 87: case 185: return L_CNROM;
    case 1: return M_MMC1;
    case 2: return L_UXROM;
    case 4: case 118: case 119: case 206: return M_MMC3;
    case 5: return M_MMC5;
    case 7: return L_AXROM;
    case 9: return L_MMC2;
    case 11: return L_COLORDREAMS;
    case 34: return chr_len > 0x2000 ? L_NINA1 : L_AXROM;
    case 64: return M_MMC3T;
    case 65: return L_IREM;
    case 66: return L_GXROM;
    case 68: return L_SUNSOFT4;
    case 69: return L_SUNSOFT5;
    case 71: return L_CAMERICA;
    case 79: case 113: return L_NINA3;
    case 232: return L_QUATTRO;
    }
    return -1;
}

/* --------------------------------------------- reading and writing */

static int prg_offset(Machine *m, int address)
{
    return address >= 0x8000 ? (m->pieces[(address - 0x8000) >> 12] + (address & 0xFFF)) % m->prg_len : -1;
}

static int peek(Machine *m, int address)
{
    address &= 0xFFFF;
    if (address < 0x2000) return m->ram[address & 0x7FF];
    if (address >= 0x8000) return m->prg[prg_offset(m, address)];
    if (address >= 0x6000) return m->wram[address - 0x6000];
    return 0;
}

static int routine_id(Machine *m, int address)
{
    uint32_t hash = (uint32_t)address;
    int i;
    if (address < 0x8000) return -1 - address;
    for (i = 0; i < 16; ++i) hash = (hash ^ (uint32_t)peek(m, (address + i) & 0xFFFF)) * 16777619u;
    return (int)(hash & 0x7FFFFFFF);
}

static int contains(const int *ids, int n, int id)
{
    int i;
    for (i = 0; i < n; ++i) if (ids[i] == id) return 1;
    return 0;
}

static int snapshot(Machine *m)
{
    if (m->snap_version == m->version && m->nsnap > 0) return m->nsnap - 1;
    if (m->nsnap == m->cap_snap) {
        m->cap_snap = m->cap_snap ? m->cap_snap * 2 : 64;
        m->snapshots = realloc(m->snapshots, sizeof(int *) * m->cap_snap);
    }
    m->snapshots[m->nsnap] = malloc(sizeof(int) * m->nregs);
    memcpy(m->snapshots[m->nsnap], m->regs, sizeof(int) * m->nregs);
    m->snap_version = m->version;
    return m->nsnap++;
}

static Routine *routine_get(Machine *m, int id, int target, int interrupt, int *index_out)
{
    unsigned h;
    int idx;
    if (!m->rmap) {
        m->rmap_cap = 1 << 14;
        m->rmap = malloc(sizeof(int) * m->rmap_cap);
        memset(m->rmap, 0xFF, sizeof(int) * m->rmap_cap);
    }
    h = ((unsigned)id * 2654435761u) & (m->rmap_cap - 1);
    while ((idx = m->rmap[h]) >= 0) {
        if (m->routines[idx].id == id) { *index_out = idx; return &m->routines[idx]; }
        h = (h + 1) & (m->rmap_cap - 1);
    }
    if (m->nroutines * 2 >= m->rmap_cap) { *index_out = -1; return NULL; }
    if (m->nroutines == m->cap_routines) {
        m->cap_routines = m->cap_routines ? m->cap_routines * 2 : 256;
        m->routines = realloc(m->routines, sizeof(Routine) * m->cap_routines);
    }
    idx = m->nroutines++;
    m->rmap[h] = idx;
    {
        Routine *r = &m->routines[idx];
        memset(r, 0, sizeof *r);
        r->id = id; r->target = target; r->interrupt = interrupt; r->order = idx; r->first_frame = m->frame;
        r->other = contains(m->impure_ids, m->nimpure, id); r->last_frame = -1; r->depth = 0x7FFFFFFF;
        r->offset = prg_offset(m, target); r->banks = -1;
    }
    *index_out = idx;
    return &m->routines[idx];
}

static void enter(Machine *m, int target, int interrupt)
{
    int id = routine_id(m, target), idx, plays, banks;
    Routine *r = routine_get(m, id, target, interrupt, &idx);
    if (!r) return;
    r->entries++;
    if (r->last_frame != m->frame) { r->last_frame = m->frame; r->frames_entered++; }
    if (m->depth == MAX_DEPTH) return;
    plays = m->nplay && contains(m->play_ids, m->nplay, id);
    banks = m->nplay ? snapshot(m) : -1;
    {
        Call *c = &m->stack[m->depth++];
        c->routine = idx; c->stack = m->s; c->a = m->a; c->x = m->x; c->y = m->y; c->banks = banks; c->plays = plays;
    }
    if (plays) {
        if (m->inside == 0 && m->ncalls < MAX_CALLS) {
            PlayCall *pc = &m->calls[m->ncalls++];
            pc->target = target; pc->id = id; pc->a = m->a; pc->x = m->x; pc->y = m->y; pc->banks = banks; pc->offset = r->offset;
        }
        m->inside++;
        m->serial++;
        r->a = m->a; r->x = m->x; r->y = m->y; r->banks = banks;
        if (m->first_play_frame < 0) m->first_play_frame = m->frame;
    }
}

static int on_stack(Machine *m, int index) { return m->stack_work && index >= 0x100 && index < 0x200; }

static void watch_read(Machine *m, int index)
{
    if (m->inside > 0 && m->written[index] != m->serial && !on_stack(m, index)) m->found_inputs[index] = 1;
}

static void watch_write(Machine *m, int index, int value)
{
    int i;
    if (on_stack(m, index)) return;
    if (m->inside > 0) { m->written[index] = m->serial; return; }
    if (!m->inputs || !m->inputs[index]) return;
    for (i = 0; i < m->depth; ++i) {
        Call *c = &m->stack[i];
        Routine *r = &m->routines[c->routine];
        if (r->interrupt || r->other) continue;
        if (r->hits++ == 0) { r->a = c->a; r->x = c->x; r->y = c->y; r->banks = c->banks; }
        if (i < r->depth) r->depth = i;
    }
    {
        Routine *w = m->depth > 0 ? &m->routines[m->stack[m->depth - 1].routine] : NULL;
        if (value != 0 && (!w || w->interrupt || w->other)) {
            if (m->poke_hits[index]++ == 0) m->poke_first[index] = value;
        }
    }
}

static void watch_sound(Machine *m)
{
    uint64_t key = 17;
    int i, j;
    if (m->nplay || m->depth == 0) return;
    for (i = 0; i < m->depth; ++i) key = key * 1000003ull + (uint64_t)m->routines[m->stack[i].routine].id;
    for (j = 0; j < m->npaths; ++j) if (m->path_keys[j] == key) { m->path_count[j]++; return; }
    if (m->npaths == m->cap_paths) {
        m->cap_paths = m->cap_paths ? m->cap_paths * 2 : 64;
        m->path_keys = realloc(m->path_keys, sizeof(uint64_t) * m->cap_paths);
        m->path_count = realloc(m->path_count, sizeof(int) * m->cap_paths);
        m->path_len = realloc(m->path_len, sizeof(int) * m->cap_paths);
        m->path_routines = realloc(m->path_routines, sizeof(int) * MAX_DEPTH * m->cap_paths);
    }
    j = m->npaths++;
    m->path_keys[j] = key; m->path_count[j] = 1; m->path_len[j] = m->depth;
    for (i = 0; i < m->depth; ++i) m->path_routines[j * MAX_DEPTH + i] = m->stack[i].routine;
}

static void watch_other(Machine *m)
{
    int i;
    for (i = 0; i < m->depth; ++i) m->routines[m->stack[i].routine].other = 1;
}

static int video_read(Machine *m, int address)
{
    if (address < 0x2000 && m->chr_len > 0)
        return m->chr[(mapper_pictures(m) * 0x2000 + address) % m->chr_len];
    return m->video[address >= 0x3000 && address < 0x3F00 ? address - 0x1000 : address];
}

static int read8(Machine *m, int address)
{
    address &= 0xFFFF;
    if (address >= 0x8000) return m->prg[(m->pieces[(address - 0x8000) >> 12] + (address & 0xFFF)) % m->prg_len];
    if (address < 0x2000) {
        if (address >> 11) m->strays++;
        if (m->watching) watch_read(m, address & 0x7FF);
        return m->ram[address & 0x7FF];
    }
    if (address >= 0x6000) {
        if (m->watching) watch_read(m, 0x800 + address - 0x6000);
        return m->wram[address - 0x6000];
    }
    if (address < 0x4000) {
        if (m->watching) watch_other(m);
        if (!m->whole) m->strays++;
        if ((address & 7) == 7) {
            int held = m->video_held;
            m->video_held = video_read(m, m->video_address);
            m->video_address = (m->video_address + (m->video_down ? 32 : 1)) & 0x3FFF;
            return held;
        }
        if ((address & 7) != 2) return 0;
        m->video_second = 0;
        if (!m->whole) return 0x80;
        { int st = m->picture_status; m->picture_status &= 0x7F; return st; }
    }
    switch (address) {
    case 0x4015: { int due = m->frame_interrupt_due ? 0x40 : 0; m->frame_interrupt_due = 0; return due | m->sound_status; }
    case 0x4016: {
        int button;
        if (m->watching) watch_other(m);
        if (m->strobe) return 0x40 | (m->buttons & 1);
        button = m->pad & 1;
        m->pad = (m->pad >> 1) | 0x80;
        return 0x40 | button;
    }
    case 0x4017: if (m->watching) watch_other(m); return 0x40;
    default: {
        int answer = mapper_read(m, address);
        if (answer < 0) { m->strays++; return 0; }
        return answer;
    }
    }
}

static void log_write(Machine *m, int address, int value)
{
    if (m->nwrites < MAX_WRITES) {
        m->wreg[m->nwrites] = (uint16_t)address; m->wval[m->nwrites] = (uint8_t)value;
        m->wcyc[m->nwrites] = (int32_t)(m->cycles - m->frame_start);
        m->nwrites++;
    }
}

static void write8(Machine *m, int address, int value)
{
    address &= 0xFFFF; value &= 0xFF;
    if (address < 0x2000) {
        if (address >> 11) m->strays++;
        if (m->watching) watch_write(m, address & 0x7FF, value);
        m->ram[address & 0x7FF] = (uint8_t)value;
    } else if (address < 0x4000) {
        if (m->watching) watch_other(m);
        if (!m->whole) m->strays++;
        switch (address & 7) {
        case 0: {
            int on = (value & 0x80) != 0;
            if (on && !m->picture_interrupts && (m->picture_status & 0x80)) m->picture_interrupt_in = 2;
            m->picture_interrupts = on;
            m->video_down = (value & 4) != 0;
            break;
        }
        case 1: m->drawing = (value & 0x18) != 0; break;
        case 5: m->video_second = !m->video_second; break;
        case 6:
            m->video_address = m->video_second ? (m->video_address & 0x3F00) | value
                                               : (m->video_address & 0xFF) | ((value & 0x3F) << 8);
            m->video_second = !m->video_second;
            break;
        case 7:
            m->video[m->video_address >= 0x3000 && m->video_address < 0x3F00 ? m->video_address - 0x1000 : m->video_address] = (uint8_t)value;
            m->video_address = (m->video_address + (m->video_down ? 32 : 1)) & 0x3FFF;
            break;
        }
    } else if (address <= 0x4017) {
        switch (address) {
        case 0x4014: if (m->watching) watch_other(m); break;
        case 0x4016: m->strobe = value & 1; m->pad = m->buttons; break;
        case 0x4017:
            m->frame_interrupts = (value & 0xC0) == 0;
            m->frame_interrupt_due &= m->frame_interrupts;
            log_write(m, address, value);
            break;
        default:
            log_write(m, address, value);
            if (m->watching) watch_sound(m);
        }
    } else {
        if (address >= 0x6000 && address < 0x8000) {
            if (m->watching) watch_write(m, 0x800 + address - 0x6000, value);
            m->wram[address - 0x6000] = (uint8_t)value;
        }
        mapper_write(m, address, value);
    }
}

/* --------------------------------------------- the processor */

#define FC 0x01
#define FZ 0x02
#define FI 0x04
#define FD 0x08
#define FB 0x10
#define FA 0x20
#define FV 0x40
#define FN 0x80

static void flag(Machine *m, int f, int on) { m->p = on ? (m->p | f) : (m->p & ~f); }
static int result(Machine *m, int v) { v &= 0xFF; flag(m, FZ, v == 0); flag(m, FN, v & 0x80); return v; }
static void push(Machine *m, int v) { write8(m, 0x100 | m->s, v); m->s = (m->s - 1) & 0xFF; }
static int pull(Machine *m) { m->s = (m->s + 1) & 0xFF; return read8(m, 0x100 | m->s); }
static int word16(Machine *m, int a) { return read8(m, a) | read8(m, (a + 1) & 0xFFFF) << 8; }

static void add(Machine *m, int v)
{
    int sum = m->a + v + (m->p & FC);
    flag(m, FC, sum > 0xFF);
    flag(m, FV, (~(m->a ^ v) & (m->a ^ sum) & 0x80) != 0);
    m->a = result(m, sum);
}

static void compare(Machine *m, int r, int v) { flag(m, FC, r >= v); result(m, r - v); }
static int rol(Machine *m, int v) { int c = m->p & FC; flag(m, FC, v & 0x80); return ((v << 1) | c) & 0xFF; }
static int ror(Machine *m, int v) { int c = m->p & FC; flag(m, FC, v & 1); return (v >> 1) | (c << 7); }

static void step(Machine *m)
{
    int code = read8(m, m->pc), op, mode, address = 0, v;
    m->pc = (m->pc + 1) & 0xFFFF;
    op = g_op[code]; mode = g_mode[code];
    m->cycles += g_cost[code];
    m->count++;
    switch (mode) {
    case MIM: address = m->pc; m->pc = (m->pc + 1) & 0xFFFF; break;
    case MZ: address = read8(m, m->pc); m->pc = (m->pc + 1) & 0xFFFF; break;
    case MZX: address = (read8(m, m->pc) + m->x) & 0xFF; m->pc = (m->pc + 1) & 0xFFFF; break;
    case MZY: address = (read8(m, m->pc) + m->y) & 0xFF; m->pc = (m->pc + 1) & 0xFFFF; break;
    case MABS: address = word16(m, m->pc); m->pc = (m->pc + 2) & 0xFFFF; break;
    case MAX_: address = (word16(m, m->pc) + m->x) & 0xFFFF; m->pc = (m->pc + 2) & 0xFFFF; break;
    case MAY: address = (word16(m, m->pc) + m->y) & 0xFFFF; m->pc = (m->pc + 2) & 0xFFFF; break;
    case MIND: {
        int ptr = word16(m, m->pc);
        m->pc = (m->pc + 2) & 0xFFFF;
        address = read8(m, ptr) | read8(m, (ptr & 0xFF00) | ((ptr + 1) & 0xFF)) << 8;
        break;
    }
    case MIX: { int ptr = (read8(m, m->pc) + m->x) & 0xFF; m->pc = (m->pc + 1) & 0xFFFF;
                address = read8(m, ptr) | read8(m, (ptr + 1) & 0xFF) << 8; break; }
    case MIY: { int ptr = read8(m, m->pc); m->pc = (m->pc + 1) & 0xFFFF;
                address = ((read8(m, ptr) | read8(m, (ptr + 1) & 0xFF) << 8) + m->y) & 0xFFFF; break; }
    case MREL: address = (m->pc + 1 + (int8_t)read8(m, m->pc)) & 0xFFFF; m->pc = (m->pc + 1) & 0xFFFF; break;
    }
    switch (op) {
    case LDA: m->a = result(m, read8(m, address)); break;
    case LDX: m->x = result(m, read8(m, address)); break;
    case LDY: m->y = result(m, read8(m, address)); break;
    case LAX: m->a = m->x = result(m, read8(m, address)); break;
    case STA: write8(m, address, m->a); break;
    case STX: write8(m, address, m->x); break;
    case STY: write8(m, address, m->y); break;
    case SAX: write8(m, address, m->a & m->x); break;
    case TAX: m->x = result(m, m->a); break;
    case TAY: m->y = result(m, m->a); break;
    case TXA: m->a = result(m, m->x); break;
    case TYA: m->a = result(m, m->y); break;
    case TSX: m->x = result(m, m->s); break;
    case TXS: m->s = m->x; break;
    case PHA: push(m, m->a); break;
    case PHP: push(m, m->p | FB | FA); break;
    case PLA: m->a = result(m, pull(m)); break;
    case PLP: m->p = (pull(m) & ~FB) | FA; break;
    case AND: m->a = result(m, m->a & read8(m, address)); break;
    case ORA: m->a = result(m, m->a | read8(m, address)); break;
    case EOR: m->a = result(m, m->a ^ read8(m, address)); break;
    case BIT: v = read8(m, address); flag(m, FZ, (m->a & v) == 0); flag(m, FN, v & 0x80); flag(m, FV, v & 0x40); break;
    case ADC: add(m, read8(m, address)); break;
    case SBC: add(m, (~read8(m, address)) & 0xFF); break;
    case CMP: compare(m, m->a, read8(m, address)); break;
    case CPX: compare(m, m->x, read8(m, address)); break;
    case CPY: compare(m, m->y, read8(m, address)); break;
    case INC: v = read8(m, address); write8(m, address, v); write8(m, address, result(m, v + 1)); break;
    case DEC: v = read8(m, address); write8(m, address, v); write8(m, address, result(m, v - 1)); break;
    case INX: m->x = result(m, m->x + 1); break;
    case INY: m->y = result(m, m->y + 1); break;
    case DEX: m->x = result(m, m->x - 1); break;
    case DEY: m->y = result(m, m->y - 1); break;
    case ASL: case LSR: case ROL: case ROR: {
        int val = mode == MA ? m->a : read8(m, address), out;
        if (mode != MA) write8(m, address, val);
        if (op == ASL) { flag(m, FC, val & 0x80); out = (val << 1) & 0xFF; }
        else if (op == LSR) { flag(m, FC, val & 1); out = val >> 1; }
        else if (op == ROL) out = rol(m, val);
        else out = ror(m, val);
        out = result(m, out);
        if (mode == MA) m->a = out; else write8(m, address, out);
        break;
    }
    case JMP: m->pc = address; break;
    case JSR: push(m, ((m->pc - 1) >> 8) & 0xFF); push(m, (m->pc - 1) & 0xFF); m->pc = address; break;
    case RTS: { int lo = pull(m), hi = pull(m); m->pc = ((lo | hi << 8) + 1) & 0xFFFF; break; }
    case RTI: { int lo, hi; m->p = (pull(m) & ~FB) | FA; lo = pull(m); hi = pull(m); m->pc = lo | hi << 8; break; }
    case BRK:
        m->pc = (m->pc + 1) & 0xFFFF;
        push(m, m->pc >> 8); push(m, m->pc & 0xFF); push(m, m->p | FB | FA);
        flag(m, FI, 1);
        m->pc = word16(m, 0xFFFE);
        break;
    case BCC: if (!(m->p & FC)) m->pc = address; break;
    case BCS: if (m->p & FC) m->pc = address; break;
    case BNE: if (!(m->p & FZ)) m->pc = address; break;
    case BEQ: if (m->p & FZ) m->pc = address; break;
    case BPL: if (!(m->p & FN)) m->pc = address; break;
    case BMI: if (m->p & FN) m->pc = address; break;
    case BVC: if (!(m->p & FV)) m->pc = address; break;
    case BVS: if (m->p & FV) m->pc = address; break;
    case CLC: flag(m, FC, 0); break;
    case SEC: flag(m, FC, 1); break;
    case CLI: flag(m, FI, 0); break;
    case SEI: flag(m, FI, 1); break;
    case CLD: flag(m, FD, 0); break;
    case SED: flag(m, FD, 1); break;
    case CLV: flag(m, FV, 0); break;
    case NOP: break;
    case DCP: v = (read8(m, address) - 1) & 0xFF; write8(m, address, v); compare(m, m->a, v); break;
    case ISB: v = (read8(m, address) + 1) & 0xFF; write8(m, address, v); add(m, (~v) & 0xFF); break;
    case SLO: v = read8(m, address); flag(m, FC, v & 0x80); v = (v << 1) & 0xFF; write8(m, address, v);
              m->a = result(m, m->a | v); break;
    case RLA: v = rol(m, read8(m, address)); write8(m, address, v); m->a = result(m, m->a & v); break;
    case SRE: v = read8(m, address); flag(m, FC, v & 1); v >>= 1; write8(m, address, v); m->a = result(m, m->a ^ v); break;
    case RRA: v = ror(m, read8(m, address)); write8(m, address, v); add(m, v); break;
    case ANC: m->a = result(m, m->a & read8(m, address)); flag(m, FC, m->a & 0x80); break;
    case ALR: m->a &= read8(m, address); flag(m, FC, m->a & 1); m->a = result(m, m->a >> 1); break;
    case ARR: m->a = result(m, ((m->a & read8(m, address)) >> 1) | ((m->p & FC) << 7));
              flag(m, FC, m->a & 0x40); flag(m, FV, ((m->a >> 6) ^ (m->a >> 5)) & 1); break;
    case AXS: { int d = (m->a & m->x) - read8(m, address); flag(m, FC, d >= 0); m->x = result(m, d); break; }
    case KIL: m->halted = 1; break;
    }
}

static void take_interrupt(Machine *m, int vector)
{
    push(m, m->pc >> 8); push(m, m->pc & 0xFF); push(m, (m->p & ~FB) | FA);
    flag(m, FI, 1);
    m->pc = word16(m, vector);
    m->cycles += 7;
}

/* The console's own step: notes calls and returns for the watcher. */
static void console_step(Machine *m)
{
    int code = peek(m, m->pc);
    m->stack_work = code == 0x20 || code == 0x60 || code == 0x40 || code == 0x48 || code == 0x08 || code == 0x68 ||
                    code == 0x28 || code == 0x00;
    step(m);
    if (code == 0x20) enter(m, m->pc, 0);
    while (m->depth > 0 && m->s > m->stack[m->depth - 1].stack) {
        m->depth--;
        if (m->stack[m->depth].plays) m->inside--;
    }
}

/* ------------------------------------------------------------------ the interface */

EXPORT Machine *nes_new(const uint8_t *prg, int prg_len, const uint8_t *chr, int chr_len, int mapper)
{
    Machine *m;
    int kind = mapper_kind(mapper, chr_len);
    build_tables();
    if (kind < 0 || prg_len < 0x4000) return NULL;
    m = calloc(1, sizeof *m);
    m->prg = prg; m->prg_len = prg_len; m->chr = chr; m->chr_len = chr_len;
    m->kind = kind; m->nregs = NREGS;
    if (kind == M_MMC1) m->regs[2] = 0x0C;
    if (kind == M_MMC5) { m->regs[0] = 3; m->regs[1 + 3] = 0xFF; }
    m->mmc1_last = -1;
    m->frame_interrupts = 1;
    m->s = 0xFD; m->p = FI | FA;
    m->frame = -1; m->first_play_frame = -1;
    m->snap_version = -1;
    apu_init(&m->chip);
    mapper_apply(m);
    return m;
}

EXPORT void nes_free(Machine *m)
{
    int i;
    if (!m) return;
    for (i = 0; i < m->nsnap; ++i) free(m->snapshots[i]);
    free(m->snapshots); free(m->routines); free(m->rmap); free(m->play_ids); free(m->impure_ids); free(m->inputs);
    free(m->path_keys); free(m->path_count); free(m->path_len); free(m->path_routines);
    free(m);
}

/* Switch the console on and watch the game (whole: the picture chip keeps its status). */
EXPORT void nes_power_on(Machine *m)
{
    m->s = 0xFD; m->p = FI | FA; m->halted = 0;
    m->pc = word16(m, 0xFFFC);
    m->whole = 1;
    m->watching = 1;
}

EXPORT void nes_set_play(Machine *m, const int *ids, int n)
{
    free(m->play_ids);
    m->play_ids = n ? malloc(sizeof(int) * n) : NULL;
    if (n) memcpy(m->play_ids, ids, sizeof(int) * n);
    m->nplay = n;
}

EXPORT void nes_set_impure(Machine *m, const int *ids, int n)
{
    free(m->impure_ids);
    m->impure_ids = n ? malloc(sizeof(int) * n) : NULL;
    if (n) memcpy(m->impure_ids, ids, sizeof(int) * n);
    m->nimpure = n;
}

EXPORT void nes_set_inputs(Machine *m, const uint8_t *inputs)
{
    free(m->inputs);
    m->inputs = malloc(MEM_SIZE);
    memcpy(m->inputs, inputs, MEM_SIZE);
}

/* One sixtieth of a second of the whole game (NesConsole.RunFrame). Returns whether anything was
 * heard; *halted is set when the processor stopped. */
EXPORT int nes_run_frame(Machine *m, int buttons, int *halted)
{
    const double line_cycles = 341.0 / 3;
    int line, i;
    Voice v[4];
    int started;
    m->frame++;
    m->buttons = buttons;
    if (m->kind == M_MMC5) m->regs[9] = 0;
    m->frame_start = m->cycles;
    m->nwrites = 0;
    for (line = 0; line < 262; ++line) {
        if (line == 0) {
            m->picture_status |= 0x80;
            if (!m->halted) console_step(m);
            m->picture_interrupt_due = m->picture_interrupts;
        } else if (line == 261) {
            m->frame_interrupt_due |= m->frame_interrupts;
        } else if (line == 20) {
            m->picture_status = 0;
        } else if (line == 51) {
            m->picture_status |= m->drawing ? 0x40 : 0;
        }
        if (line > 20 && line <= 260 && m->drawing) mapper_clock_line(m);
        m->line_end += line_cycles;
        while (m->cycles < m->line_end && !m->halted) {
            if (m->picture_interrupt_in > 0 && --m->picture_interrupt_in == 0) m->picture_interrupt_due = m->picture_interrupts;
            if (m->picture_interrupt_due) {
                m->picture_interrupt_due = 0;
                take_interrupt(m, 0xFFFA);
                enter(m, m->pc, 1);
            } else if (!(m->p & FI) && (m->frame_interrupt_due || mapper_interrupting(m))) {
                take_interrupt(m, 0xFFFE);
                enter(m, m->pc, 1);
            }
            console_step(m);
        }
    }
    if (m->ncalls > 0) {
        memcpy(m->last_calls, m->calls, sizeof(PlayCall) * m->ncalls);
        m->nlast_calls = m->ncalls;
        m->ncalls = 0;
    }
    {
        uint16_t regs[MAX_WRITES]; uint8_t vals[MAX_WRITES];
        for (i = 0; i < m->nwrites; ++i) { regs[i] = m->wreg[i]; vals[i] = m->wval[i]; }
        started = apu_frame(&m->chip, regs, vals, m->nwrites, v);
        for (i = 0; i < 4; ++i) m->last_codes[i] = voice_code(&v[i]);
    }
    m->sound_status = apu_status(&m->chip);
    m->nwrites = 0;
    *halted = m->halted;
    return v[0].on || v[1].on || v[2].on || v[3].on || started;
}

/* --------------------------------------------- what the watcher found */

EXPORT int nes_routine_count(Machine *m) { return m->nroutines; }

/* id, target, interrupt, other, order, entries, frames_entered, first_frame, hits, depth, offset, a, x, y, banks */
EXPORT void nes_routine(Machine *m, int i, int *out)
{
    Routine *r = &m->routines[i];
    out[0] = r->id; out[1] = r->target; out[2] = r->interrupt; out[3] = r->other; out[4] = r->order; out[5] = r->entries;
    out[6] = r->frames_entered; out[7] = r->first_frame; out[8] = r->hits; out[9] = r->depth; out[10] = r->offset;
    out[11] = r->a; out[12] = r->x; out[13] = r->y; out[14] = r->banks;
}

EXPORT int nes_path_count(Machine *m) { return m->npaths; }

/* Returns the path's length; fills its routine indices and its count. */
EXPORT int nes_path(Machine *m, int i, int *routines, int *count)
{
    int k;
    for (k = 0; k < m->path_len[i]; ++k) routines[k] = m->path_routines[i * MAX_DEPTH + k];
    *count = m->path_count[i];
    return m->path_len[i];
}

EXPORT void nes_found_inputs(Machine *m, uint8_t *out) { memcpy(out, m->found_inputs, MEM_SIZE); }

EXPORT void nes_pokes(Machine *m, int *hits, int *first)
{
    memcpy(hits, m->poke_hits, sizeof(int) * MEM_SIZE);
    memcpy(first, m->poke_first, sizeof(int) * MEM_SIZE);
}

EXPORT int nes_first_play_frame(Machine *m) { return m->first_play_frame; }

/* The calls made to the sound code in the last frame it was called: target, id, a, x, y, banks, offset each. */
EXPORT int nes_calls(Machine *m, int *out)
{
    int i;
    for (i = 0; i < m->nlast_calls; ++i) {
        PlayCall *c = &m->last_calls[i];
        out[i * 7] = c->target; out[i * 7 + 1] = c->id; out[i * 7 + 2] = c->a; out[i * 7 + 3] = c->x;
        out[i * 7 + 4] = c->y; out[i * 7 + 5] = c->banks; out[i * 7 + 6] = c->offset;
    }
    return m->nlast_calls;
}

/* A bank snapshot of this machine copied out (so another machine can use it): returns its size. */
EXPORT int nes_snapshot(Machine *m, int index, int *out)
{
    if (index < 0 || index >= m->nsnap) return 0;
    memcpy(out, m->snapshots[index], sizeof(int) * m->nregs);
    return m->nregs;
}

EXPORT int nes_state_size(void) { return (int)sizeof(State); }

EXPORT void nes_save(Machine *m, State *st)
{
    memcpy(st->ram, m->ram, 0x800); memcpy(st->wram, m->wram, 0x2000); memcpy(st->regs, m->regs, sizeof m->regs);
    st->a = m->a; st->x = m->x; st->y = m->y; st->s = m->s; st->p = m->p; st->pc = m->pc; st->halted = 0;
    st->picture_status = m->picture_status; st->picture_interrupts = m->picture_interrupts;
    st->picture_interrupt_in = 0; st->picture_interrupt_due = 0; st->drawing = m->drawing;
    st->frame_interrupts = m->frame_interrupts; st->frame_interrupt_due = m->frame_interrupt_due;
    st->chip = m->chip;
}

/* A machine for trying songs: no watcher, no whole game (the picture chip always says it has drawn). */
EXPORT Machine *nes_new_player(const uint8_t *prg, int prg_len, const uint8_t *chr, int chr_len, int mapper)
{
    Machine *m = nes_new(prg, prg_len, chr, chr_len, mapper);
    if (m) { m->whole = 0; m->watching = 0; }
    return m;
}

EXPORT void nes_load(Machine *m, const State *st)
{
    memcpy(m->ram, st->ram, 0x800); memcpy(m->wram, st->wram, 0x2000); memcpy(m->regs, st->regs, sizeof m->regs);
    m->version++;
    mapper_apply(m);
    m->a = st->a; m->x = st->x; m->y = st->y; m->s = st->s; m->p = st->p; m->pc = st->pc; m->halted = 0;
    m->picture_status = st->picture_status; m->picture_interrupts = st->picture_interrupts; m->drawing = st->drawing;
    m->frame_interrupts = st->frame_interrupts; m->frame_interrupt_due = st->frame_interrupt_due;
    m->picture_interrupt_due = 0;
    m->strays = 0;
    m->nwrites = 0;
    m->chip = st->chip;
    m->sound_status = apu_status(&m->chip);
}

EXPORT void nes_load_banks(Machine *m, const int *regs)
{
    memcpy(m->regs, regs, sizeof(int) * m->nregs);
    m->version++;
    mapper_apply(m);
}

EXPORT int nes_routine_id(Machine *m, int address) { return routine_id(m, address); }

/* Calls a routine with A, X and Y; returns whether it came back within `limit` instructions. */
EXPORT int nes_call(Machine *m, int address, int a, int x, int y, int limit)
{
    int i;
    m->a = a & 0xFF; m->x = x & 0xFF; m->y = y & 0xFF;
    push(m, ((RETURN_ADDRESS - 1) >> 8) & 0xFF);
    push(m, (RETURN_ADDRESS - 1) & 0xFF);
    m->pc = address;
    for (i = 0; i < limit && !m->halted; ++i) {
        if (m->pc == RETURN_ADDRESS) return 1;
        step(m);
    }
    return m->pc == RETURN_ADDRESS;
}

EXPORT void nes_poke(Machine *m, int index, int value)
{
    if (index < 0x800) m->ram[index] = (uint8_t)value; else m->wram[index - 0x800] = (uint8_t)value;
}

EXPORT int nes_peek_index(Machine *m, int index) { return index < 0x800 ? m->ram[index] : m->wram[index - 0x800]; }

EXPORT int64_t nes_count(Machine *m) { return m->count; }
EXPORT int nes_strays(Machine *m) { return m->strays; }

/* Takes the writes made since the last call: fills (cycle within the frame, register, value). */
EXPORT int nes_take_writes(Machine *m, int *out, int max)
{
    int i, n = m->nwrites < max ? m->nwrites : max;
    for (i = 0; i < n; ++i) { out[i * 3] = m->wcyc[i]; out[i * 3 + 1] = m->wreg[i]; out[i * 3 + 2] = m->wval[i]; }
    m->nwrites = 0;
    m->frame_start = m->cycles;
    return n;
}

/* The followed chip takes a frame of writes (as nes_take_writes gave them) and sets the status the
 * game reads; fills four voice codes. */
EXPORT int nes_chip_frame(Machine *m, const int *writes, int n, uint64_t *codes)
{
    uint16_t regs[MAX_WRITES]; uint8_t vals[MAX_WRITES];
    Voice v[4];
    int i, started;
    if (n > MAX_WRITES) n = MAX_WRITES;
    for (i = 0; i < n; ++i) { regs[i] = (uint16_t)writes[i * 3 + 1]; vals[i] = (uint8_t)writes[i * 3 + 2]; }
    started = apu_frame(&m->chip, regs, vals, n, v);
    m->sound_status = apu_status(&m->chip);
    if (codes) for (i = 0; i < 4; ++i) codes[i] = voice_code(&v[i]);
    return started;
}

/* A frame of the sound code: each play call in turn (target, a, x, y, banks index into `banks`
 * or -1), the cartridge set as it was for calls whose code is not in view. Returns 0 when one
 * did not come back. */
static int play_frame(Machine *m, const int *calls, int ncalls, const int *banks, int nregs, int limit)
{
    int i;
    for (i = 0; i < ncalls; ++i) {
        const int *c = calls + i * 6;   /* target, id, a, x, y, banks */
        if (c[1] >= 0 && routine_id(m, c[0]) != c[1] && c[5] >= 0) nes_load_banks(m, banks + c[5] * nregs);
        if (!nes_call(m, c[0], c[2], c[3], c[4], limit)) return 0;
    }
    return 1;
}

/* Puts the console at a moment and asks for a sound: by a routine (kind 1: target, id, register
 * 0 A / 1 X / 2 Y / 3 all, a, x, y, banks) or by memory (kind 2: index), or nothing (kind 0). */
static int begin(Machine *m, const State *st, const int *trigger, int value, const int *banks, int nregs)
{
    nes_load(m, st);
    if (trigger[0] == 1) {
        int reg = trigger[3];
        int a = (reg == 0 || reg == 3) ? value : trigger[4];
        int x = (reg == 1 || reg == 3) ? value : trigger[5];
        int y = (reg == 2 || reg == 3) ? value : trigger[6];
        if (trigger[2] >= 0 && routine_id(m, trigger[1]) != trigger[2] && trigger[7] >= 0)
            nes_load_banks(m, banks + trigger[7] * nregs);
        return nes_call(m, trigger[1], a, x, y, 60000);
    }
    if (trigger[0] == 2) nes_poke(m, trigger[1], value);
    if (trigger[0] == 3) {   /* bytes next to each other the game sets together (Xevious) */
        int i;
        for (i = 0; i < trigger[2]; ++i) nes_poke(m, trigger[1] + i, value);
    }
    return 1;
}

/* NesFoundGame.Try: out = ok, sounding, last, strays; sig = signature, tail. */
EXPORT void nes_try(Machine *m, const State *st, const int *calls, int ncalls, const int *banks, int nregs,
                    const int *trigger, int value, int frames, int *out, uint64_t *sig)
{
    uint64_t signature = 14695981039346656037ull, tail = signature;
    int sounding = 0, last = -1, frame;
    Voice v[4];
    out[0] = 0;
    if (!begin(m, st, trigger, value, banks, nregs)) return;
    for (frame = 0; frame < frames; ++frame) {
        uint16_t regs[MAX_WRITES]; uint8_t vals[MAX_WRITES];
        int i, started;
        uint64_t code;
        m->nwrites = 0;
        if (!play_frame(m, calls, ncalls, banks, nregs, 60000)) return;
        for (i = 0; i < m->nwrites; ++i) { regs[i] = m->wreg[i]; vals[i] = m->wval[i]; }
        started = apu_frame(&m->chip, regs, vals, m->nwrites, v);
        m->sound_status = apu_status(&m->chip);
        m->nwrites = 0;
        code = voice_code(&v[0]) ^ (voice_code(&v[1]) << 14) ^ (voice_code(&v[2]) << 28) ^ (voice_code(&v[3]) << 42) ^
               ((uint64_t)started << 48);
        signature = (signature ^ code) * 1099511628211ull;
        if (frame >= frames - frames / 4) tail = (tail ^ code) * 1099511628211ull;
        if (code) { sounding++; last = frame; }
    }
    out[0] = 1; out[1] = sounding; out[2] = last; out[3] = m->strays;
    sig[0] = signature; sig[1] = tail;
}

/* NesFoundGame.Hear: four voice codes (low 32 bits) a frame; returns 0 when it failed. */
EXPORT int nes_hear(Machine *m, const State *st, const int *calls, int ncalls, const int *banks, int nregs,
                    const int *trigger, int value, int frames, uint32_t *voices)
{
    int frame;
    Voice v[4];
    if (!begin(m, st, trigger, value, banks, nregs)) return 0;
    for (frame = 0; frame < frames; ++frame) {
        uint16_t regs[MAX_WRITES]; uint8_t vals[MAX_WRITES];
        int i;
        m->nwrites = 0;
        if (!play_frame(m, calls, ncalls, banks, nregs, 60000)) return 0;
        for (i = 0; i < m->nwrites; ++i) { regs[i] = m->wreg[i]; vals[i] = m->wval[i]; }
        apu_frame(&m->chip, regs, vals, m->nwrites, v);
        m->sound_status = apu_status(&m->chip);
        m->nwrites = 0;
        for (i = 0; i < 4; ++i) voices[frame * 4 + i] = (uint32_t)voice_code(&v[i]);
    }
    return 1;
}

/* NesFoundGame.Wipes. */
EXPORT int nes_wipes(Machine *m, const State *st, const int *calls, int ncalls, const int *banks, int nregs, int index)
{
    static const int none[8] = { 0 };
    int left, k;
    static const int values[2] = { 0x02, 0x40 };
    begin(m, st, none, 0, banks, nregs);
    if (!play_frame(m, calls, ncalls, banks, nregs, 60000)) return 0;
    left = nes_peek_index(m, index);
    for (k = 0; k < 2; ++k) {
        begin(m, st, none, 0, banks, nregs);
        nes_poke(m, index, values[k]);
        if (values[k] == left || !play_frame(m, calls, ncalls, banks, nregs, 60000) || nes_peek_index(m, index) != left)
            return 0;
    }
    return 1;
}

/* For playing a song: begin, then frames of the sound code with their writes (nes_take_writes). */
EXPORT int nes_begin(Machine *m, const State *st, const int *trigger, int value, const int *banks, int nregs)
{
    int ok = begin(m, st, trigger, value, banks, nregs);
    m->nwrites = 0;
    m->frame_start = m->cycles;
    return ok;
}

EXPORT int nes_play_frame(Machine *m, const int *calls, int ncalls, const int *banks, int nregs)
{
    return play_frame(m, calls, ncalls, banks, nregs, 60000);
}

EXPORT int nes_nregs(void) { return NREGS; }
EXPORT int64_t nes_cycles(Machine *m) { return m->cycles; }

/* A byte as the processor sees it now (for the sound chip's sample reads). */
EXPORT int nes_peek(Machine *m, int address) { return peek(m, address); }

/* The sound chip in a saved moment put back as the console starts it (and as most sound code
 * finds it before its first song). */
EXPORT void nes_state_clear_chip(State *st)
{
    uint16_t regs[2] = { 0x4015, 0x4017 };
    uint8_t vals[2] = { 0x0F, 0x40 };
    apu_init(&st->chip);
    apu_frame(&st->chip, regs, vals, 2, NULL);
}

/* The console's 2 KB of RAM (for telling when a song has come round). */
EXPORT void nes_ram(Machine *m, uint8_t *out) { memcpy(out, m->ram, 0x800); }

/* What each voice did in the last frame nes_run_frame ran. */
EXPORT void nes_last_codes(Machine *m, uint64_t *out) { memcpy(out, m->last_codes, sizeof m->last_codes); }
