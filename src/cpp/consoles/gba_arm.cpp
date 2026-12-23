#include "gba_arm.h"

#include <windows.h>

#include <cmath>

#include "../third_party/unicorn/include/unicorn/unicorn.h"

namespace gba {

namespace {

const u32 ROM_BASE = 0x08000000;

// The functions of unicorn.dll the machine uses, loaded once.
struct Unicorn {
    decltype(&uc_open) open = nullptr;
    decltype(&uc_close) close = nullptr;
    decltype(&uc_strerror) strerror = nullptr;
    decltype(&uc_reg_write) reg_write = nullptr;
    decltype(&uc_reg_read) reg_read = nullptr;
    decltype(&uc_mem_write) mem_write = nullptr;
    decltype(&uc_mem_read) mem_read = nullptr;
    decltype(&uc_mem_map) mem_map = nullptr;
    decltype(&uc_emu_start) emu_start = nullptr;
    decltype(&uc_hook_add) hook_add = nullptr;
    std::string error;
};

// A DLL built into the program as RCDATA (dlls.rc).
std::pair<const char*, DWORD> builtin(const wchar_t* id) {
    HRSRC found = FindResourceW(nullptr, id, (LPCWSTR)RT_RCDATA);
    if (!found) return {nullptr, 0};
    HGLOBAL h = LoadResource(nullptr, found);
    return {h ? (const char*)LockResource(h) : nullptr, SizeofResource(nullptr, found)};
}

// Windows loads DLLs from files only, so the built-in ones are written once to
// %LOCALAPPDATA%\RetroPlayer\dlls-<checksum> (a new folder when they change) and loaded from there.
HMODULE load_builtin_unicorn(std::string& why) {
    auto dll = builtin(L"UNICORN_DLL");
    auto runtime = builtin(L"VCRUNTIME140_DLL");
    if (!dll.first || !runtime.first) return nullptr;
    u32 sum = 2166136261u;
    for (auto [p, n] : {dll, runtime})
        for (DWORD i = 0; i < n; i++) sum = (sum ^ (u8)p[i]) * 16777619u;
    wchar_t base[MAX_PATH];
    DWORD got = GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH);
    if (!got || got >= MAX_PATH) got = GetTempPathW(MAX_PATH, base);
    std::string root = narrow(std::wstring(base, got));
    std::string folder = path_join(path_join(root, "RetroPlayer"), fmt("dlls-%08x", sum));
    CreateDirectoryW(widen(path_join(root, "RetroPlayer")).c_str(), nullptr);
    CreateDirectoryW(widen(folder).c_str(), nullptr);
    for (auto [name, data] : {std::pair<const char*, std::pair<const char*, DWORD>>{"vcruntime140.dll", runtime}, {"unicorn.dll", dll}}) {
        std::string path = path_join(folder, name);
        WIN32_FILE_ATTRIBUTE_DATA info;
        bool there = GetFileAttributesExW(widen(path).c_str(), GetFileExInfoStandard, &info) && info.nFileSizeHigh == 0 &&
                     info.nFileSizeLow == data.second;
        if (!there) {
            // written under another name first, so a half-written file is never loaded
            std::string part = path + fmt(".%lu.tmp", GetCurrentProcessId());
            if (!write_file(part, data.first, data.second) || !MoveFileExW(widen(part).c_str(), widen(path).c_str(), MOVEFILE_REPLACE_EXISTING)) {
                DeleteFileW(widen(part).c_str());
                if (!file_exists(path)) {
                    why = "could not write " + path;
                    return nullptr;
                }
            }
        }
    }
    // the runtime first, from the same folder, unless Windows already has one loaded
    if (!GetModuleHandleW(L"vcruntime140.dll")) LoadLibraryExW(widen(path_join(folder, "vcruntime140.dll")).c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    HMODULE h = LoadLibraryExW(widen(path_join(folder, "unicorn.dll")).c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!h) why = fmt("Windows could not load the built-in unicorn.dll (error %lu)", GetLastError());
    return h;
}

const Unicorn& unicorn() {
    static Unicorn u = [] {
        Unicorn u;
        // a unicorn.dll next to the program wins (while developing), else the built-in one
        HMODULE dll = nullptr;
        std::string beside = path_join(exe_folder(), "unicorn.dll");
        if (file_exists(beside)) dll = LoadLibraryExW(widen(beside).c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        std::string why;
        if (!dll) dll = load_builtin_unicorn(why);
        if (!dll) {
            u.error = "the ARM emulator this game's sound driver runs on (unicorn.dll) could not be loaded" +
                      (why.empty() ? std::string() : ": " + why);
            return u;
        }
        auto get = [&](auto& f, const char* name) { f = reinterpret_cast<std::remove_reference_t<decltype(f)>>(GetProcAddress(dll, name)); };
        get(u.open, "uc_open");
        get(u.close, "uc_close");
        get(u.strerror, "uc_strerror");
        get(u.reg_write, "uc_reg_write");
        get(u.reg_read, "uc_reg_read");
        get(u.mem_write, "uc_mem_write");
        get(u.mem_read, "uc_mem_read");
        get(u.mem_map, "uc_mem_map");
        get(u.emu_start, "uc_emu_start");
        get(u.hook_add, "uc_hook_add");
        if (!u.open || !u.close || !u.strerror || !u.reg_write || !u.reg_read || !u.mem_write || !u.mem_read ||
            !u.mem_map || !u.emu_start || !u.hook_add)
            u.error = "unicorn.dll is not the expected version";
        return u;
    }();
    return u;
}

uc_engine* E(void* p) { return static_cast<uc_engine*>(p); }

u32 reg_get(uc_engine* uc, int r) {
    u32 v = 0;
    unicorn().reg_read(uc, r, &v);
    return v;
}
void reg_set(uc_engine* uc, int r, u32 v) { unicorn().reg_write(uc, r, &v); }

void hook_intr(uc_engine*, uint32_t, void* user) { static_cast<ArmMachine*>(user)->bios(); }
bool hook_unmapped(uc_engine*, uc_mem_type, uint64_t address, int, int64_t, void* user) {
    return static_cast<ArmMachine*>(user)->unmapped(address);
}
void hook_io(uc_engine*, uc_mem_type, uint64_t address, int size, int64_t value, void* user) {
    static_cast<ArmMachine*>(user)->io_write(address, size, value);
}
void hook_dma(uc_engine*, uc_mem_type, uint64_t address, int size, int64_t value, void* user) {
    static_cast<ArmMachine*>(user)->dma_write(address, size, value);
}
void hook_vcount(uc_engine*, uc_mem_type, uint64_t, int, int64_t, void* user) {
    static_cast<ArmMachine*>(user)->vcount_read();
}

}  // namespace

ArmMachine::ArmMachine(const Bytes& rom, Psg& psg, bool dma_and_vcount) : psg_(psg) {
    const Unicorn& u = unicorn();
    if (!u.error.empty()) throw Error(u.error);
    uc_engine* uc = nullptr;
    uc_err err = u.open(UC_ARCH_ARM, UC_MODE_ARM, &uc);
    if (err != UC_ERR_OK) throw Error(std::string("the ARM emulator did not start: ") + u.strerror(err));
    uc_ = uc;
    u.mem_map(uc, 0x00000000, 0x4000, UC_PROT_ALL);
    u.mem_map(uc, 0x02000000, 0x40000, UC_PROT_ALL);
    u.mem_map(uc, 0x03000000, 0x8000, UC_PROT_ALL);
    u.mem_map(uc, 0x04000000, 0x1000, UC_PROT_ALL);
    u.mem_map(uc, ROM_BASE, (rom.size() + 0xFFFF) & ~(size_t)0xFFFF, UC_PROT_ALL);
    u.mem_write(uc, ROM_BASE, rom.data(), rom.size());
    const u8 loop[4] = {0xFE, 0xFF, 0xFF, 0xEA};
    u.mem_write(uc, RET, loop, 4);
    uc_hook h;
    u.hook_add(uc, &h, UC_HOOK_INTR, (void*)hook_intr, this, 1, 0);
    u.hook_add(uc, &h, UC_HOOK_MEM_UNMAPPED, (void*)hook_unmapped, this, 1, 0);
    u.hook_add(uc, &h, UC_HOOK_MEM_WRITE, (void*)hook_io, this, 0x04000060, 0x040000A7);
    if (dma_and_vcount) {
        u.hook_add(uc, &h, UC_HOOK_MEM_WRITE, (void*)hook_dma, this, 0x040000B0, 0x040000DF);
        u.hook_add(uc, &h, UC_HOOK_MEM_READ, (void*)hook_vcount, this, 0x04000006, 0x04000007);
    }
}

ArmMachine::~ArmMachine() {
    if (uc_) unicorn().close(E(uc_));
}

u32 ArmMachine::call(u32 address, std::initializer_list<u32> args) {
    uc_engine* uc = E(uc_);
    reg_set(uc, UC_ARM_REG_CPSR, 0x1F);   // system mode first: SP and LR are banked
    static const int regs[4] = {UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3};
    int i = 0;
    for (u32 v : args)
        if (i < 4) reg_set(uc, regs[i++], v);
    reg_set(uc, UC_ARM_REG_SP, 0x03007E00);
    reg_set(uc, UC_ARM_REG_LR, RET);
    uc_err err = unicorn().emu_start(uc, address | 1, RET, 0, 20000000);
    if (err != UC_ERR_OK) throw Error(std::string("the game's sound code stopped: ") + unicorn().strerror(err));
    return reg_get(uc, UC_ARM_REG_R0);
}

Bytes ArmMachine::read(u32 address, size_t size) {
    Bytes out(size);
    if (size) unicorn().mem_read(E(uc_), address, out.data(), size);
    return out;
}

u32 ArmMachine::u32_at(u32 address) {
    Bytes b = read(address, 4);
    return le32(b.data());
}

bool ArmMachine::unmapped(u64 address) {
    // The GBA never faults: a stray read returns junk and a stray write goes nowhere.
    return unicorn().mem_map(E(uc_), address & ~(u64)0xFFF, 0x2000, UC_PROT_ALL) == UC_ERR_OK;
}

void ArmMachine::bios() {
    uc_engine* uc = E(uc_);
    const Unicorn& u = unicorn();
    u32 pc = reg_get(uc, UC_ARM_REG_PC);
    bool thumb = reg_get(uc, UC_ARM_REG_CPSR) & 0x20;
    u8 code[3] = {0, 0, 0};
    int number;
    if (thumb) {
        u.mem_read(uc, pc - 2, code, 1);
        number = code[0];
    } else {
        u.mem_read(uc, pc - 4, code, 3);
        number = code[2];
    }
    u32 r0 = reg_get(uc, UC_ARM_REG_R0), r1 = reg_get(uc, UC_ARM_REG_R1), r2 = reg_get(uc, UC_ARM_REG_R2);
    if (number == 0x0B || number == 0x0C) {   // CpuSet, CpuFastSet
        u32 count = r2 & 0x1FFFFF;
        u32 unit = number == 0x0C || r2 & (1 << 26) ? 4 : 2;
        if (number == 0x0C) count = (count + 7) & ~7u;
        if (r2 & (1 << 24)) {
            Bytes one = read(r0, unit), fill;
            fill.reserve((size_t)unit * count);
            for (u32 i = 0; i < count; i++) fill.insert(fill.end(), one.begin(), one.end());
            if (!fill.empty()) u.mem_write(uc, r1, fill.data(), fill.size());
        } else {
            Bytes data = read(r0, (size_t)unit * count);
            if (!data.empty()) u.mem_write(uc, r1, data.data(), data.size());
        }
    } else if (number == 0x06 || number == 0x07) {   // Div, DivArm
        if (number == 0x07) std::swap(r0, r1);
        long long a = (s32)r0, b = (s32)r1;
        long long q = b ? (long long)((double)a / (double)b) : 0;
        reg_set(uc, UC_ARM_REG_R0, (u32)q);
        reg_set(uc, UC_ARM_REG_R1, (u32)(a - q * b));
        reg_set(uc, UC_ARM_REG_R3, (u32)std::llabs(q));
    } else if (number == 0x08) {   // Sqrt
        reg_set(uc, UC_ARM_REG_R0, (u32)std::sqrt((double)r0));
    }
}

void ArmMachine::io_write(u64 address, int size, s64 value) {
    int offset = (int)(address - 0x04000000);
    for (int i = 0; i < size; i++) io_[offset + i] = (u8)(value >> (8 * i));
    for (int r = offset & ~1; r < offset + size; r += 2) reg(r, io_[r] | io_[r + 1] << 8);
}

void ArmMachine::reg(int r, int value) {
    Psg& psg = psg_;
    if (r == 0x60) psg.write_sweep(value);
    else if (r == 0x62 || r == 0x68 || r == 0x72 || r == 0x78) psg.write_env(r == 0x62 ? 0 : r == 0x68 ? 1 : r == 0x72 ? 2 : 3, value);
    else if (r == 0x64 || r == 0x6C || r == 0x74 || r == 0x7C) psg.write_freq(r == 0x64 ? 0 : r == 0x6C ? 1 : r == 0x74 ? 2 : 3, value);
    else if (r == 0x70) {
        psg.wave_enabled_ = value & 0x80;
        psg.wave_bank_ = (value >> 6) & 1;
        psg.ch_[2].dac = value & 0x80;
    } else if (r == 0x80) psg.write_soundcnt_l(value);
    else if (r == 0x82) {
        static const double v[4] = {0.25, 0.5, 1.0, 0.0};
        psg_volume = v[value & 3];
    } else if (0x90 <= r && r < 0xA0) {
        // Wave RAM writes land in the bank that is not playing.
        for (int i = 0; i < 16; i++) {
            psg.wave_banks_[psg.wave_bank_ ^ 1][2 * i] = io_[0x90 + i] >> 4;
            psg.wave_banks_[psg.wave_bank_ ^ 1][2 * i + 1] = io_[0x90 + i] & 0xF;
        }
    }
}

void ArmMachine::vcount_read() {
    vcount_ = (vcount_ + 1) % 228;
    u8 v[2] = {(u8)vcount_, 0};
    unicorn().mem_write(E(uc_), 0x04000006, v, 2);
}

void ArmMachine::dma_write(u64 address, int size, s64 value) {
    int off = (int)(address - 0x040000B0);
    int ch = off / 12, r = off % 12;
    for (int i = 0; i < size; i++) io_[0xB0 + off + i] = (u8)(value >> (8 * i));
    if (r + size <= 8 || ch > 3) return;
    int base = 0xB0 + 12 * ch;
    u32 src = le32(&io_[base]), dst = le32(&io_[base + 4]);
    u32 count = le16(&io_[base + 8]), ctrl = le16(&io_[base + 10]);
    if (!(ctrl & 0x8000) || (ctrl >> 12) & 3) return;   // only "start now"; the sound DMA is read directly
    int unit = ctrl & 0x400 ? 4 : 2;
    if (!count) count = ch == 3 ? 0x10000 : 0x4000;
    const int steps[4] = {unit, -unit, 0, unit};
    int sstep = steps[(ctrl >> 7) & 3], dstep = steps[(ctrl >> 5) & 3];
    uc_engine* uc = E(uc_);
    const Unicorn& u = unicorn();
    if (sstep == unit && dstep == unit) {
        Bytes d = read(src, (size_t)unit * count);
        u.mem_write(uc, dst, d.data(), d.size());
    } else if (sstep == 0 && dstep == unit) {
        Bytes one = read(src, unit), fill;
        for (u32 i = 0; i < count; i++) fill.insert(fill.end(), one.begin(), one.end());
        u.mem_write(uc, dst, fill.data(), fill.size());
    } else {
        for (u32 i = 0; i < count; i++) {
            Bytes one = read(src + i * sstep, unit);
            u.mem_write(uc, dst + i * dstep, one.data(), unit);
        }
    }
    io_[base + 11] &= 0x7F;
}

}  // namespace gba
