// Open any supported file (loader.py's open_rom): each console's module is asked in turn.
#include "../consoles/snes.h"
#include "soundset.h"

namespace gba {
std::unique_ptr<SoundSet> open_tengoku(const std::string& path, const Progress& progress);
std::unique_ptr<SoundSet> open_mp2k(const std::string& path, const Progress& progress, long song_table);
std::unique_ptr<SoundSet> open_sma(const std::string& path);
std::unique_ptr<SoundSet> open_rare_gba(const std::string& path);
}
namespace ctr {
bool is_ctr(const Bytes& head);
std::unique_ptr<SoundSet> open_ctr(const std::string& path);
}
namespace wii {
bool is_brsar(const Bytes& head);
std::unique_ptr<SoundSet> open_wii(const std::string& path);
}
namespace arcade {
bool is_arcade_set(const std::string& path);
std::unique_ptr<SoundSet> open_arcade(const std::string& path);
}
namespace gc {
std::unique_ptr<SoundSet> open_gamecube(const std::string& path, const Progress& progress);
}
namespace n64 {
bool is_n64(const std::string& path, const Bytes& head);
std::unique_ptr<SoundSet> open_n64(const std::string& path);
}
namespace nds {
bool is_nds(const std::string& path, const Bytes& head);
std::unique_ptr<SoundSet> open_nds(const std::string& path);
}
namespace gb {
std::unique_ptr<SoundSet> open_gb(const std::string& path, const Progress& progress);
}
namespace nes {
std::unique_ptr<SoundSet> open_nes(const std::string& path, const Progress& progress);
}

namespace xevious {
bool is_xevious(const std::string& path);
std::unique_ptr<SoundSet> open_xevious(const std::string& path);
}
namespace nx {
bool is_switch(const std::string& path, const Bytes& head);
std::unique_ptr<SoundSet> open_switch(const std::string& path);
}
namespace sms {
bool is_sms(const std::string& path, const Bytes& rom_head_at_7ff0);
std::unique_ptr<SoundSet> open_sms(const std::string& path);
}
namespace md {
bool is_megadrive(const std::string& path, const Bytes& head);
std::unique_ptr<SoundSet> open_megadrive(const std::string& path);
}

std::unique_ptr<SoundSet> open_rom(const std::string& path, const Progress& progress, long song_table) {
    {
        Bytes magic = read_file_part(path, 0, 6);
        if (magic.size() == 6 && !memcmp(magic.data(), "7z\xBC\xAF\x27\x1C", 6))
            throw Error("This is a 7-Zip archive (whatever its name ends in), not a ROM. Extract it with 7-Zip "
                        "(right-click, 7-Zip, Extract Here) and open the file that comes out of it.");
    }
    if (xevious::is_xevious(path)) {
        auto s = xevious::open_xevious(path);
        s->path = path;
        return s;
    }
    if (arcade::is_arcade_set(path)) {
        auto s = arcade::open_arcade(path);
        s->path = path;
        return s;
    }
    Bytes head = read_file_part(path, 0, 0x200);
    std::string ext = path_ext(path);
    if (nx::is_switch(path, head)) {
        auto s = nx::open_switch(path);
        s->path = path;
        return s;
    }
    if (ctr::is_ctr(head)) {
        auto s = ctr::open_ctr(path);
        s->path = path;
        return s;
    }
    if (nds::is_nds(path, head)) {
        auto s = nds::open_nds(path);
        s->path = path;
        return s;
    }
    if (wii::is_brsar(head)) {
        auto s = wii::open_wii(path);
        s->path = path;
        return s;
    }
    // a GameCube disc: its magic word at 0x1C (also inside NKit images)
    if ((head.size() >= 0x20 && be32(&head[0x1C]) == 0xC2339F3D) || ext == ".gcm" || ext == ".nkit.iso") {
        auto s = gc::open_gamecube(path, progress);
        s->path = path;
        return s;
    }
    if (sms::is_sms(path, read_file_part(path, 0x7FF0, 8))) {
        auto s = sms::open_sms(path);
        s->path = path;
        return s;
    }
    if (md::is_megadrive(path, head)) {
        auto s = md::open_megadrive(path);
        s->path = path;
        return s;
    }
    if (n64::is_n64(path, head)) {
        auto s = n64::open_n64(path);
        s->path = path;
        return s;
    }
    if ((head.size() >= 27 && !memcmp(head.data(), "SNES-SPC700 Sound File Data", 27)) || ext == ".sfc" ||
        ext == ".smc") {
        auto s = snes::open_snes(path, progress);
        s->path = path;
        return s;
    }
    if ((head.size() >= 3 && !memcmp(head.data(), "GBS", 3)) ||
        (head.size() >= 0x108 && !memcmp(head.data() + 0x104, "\xCE\xED\x66\x66", 4))) {
        auto s = gb::open_gb(path, progress);
        s->path = path;
        return s;
    }
    if (head.size() >= 5 && (!memcmp(head.data(), "NESM\x1a", 5) || !memcmp(head.data(), "NES\x1a", 4))) {
        auto s = nes::open_nes(path, progress);
        s->path = path;
        return s;
    }
    if (song_table >= 0) {
        auto s = gba::open_mp2k(path, progress, song_table);
        s->path = path;
        return s;
    }
    std::string tengoku_error;
    try {
        auto s = gba::open_tengoku(path, progress);
        s->path = path;
        return s;
    } catch (const Error& tengoku) {
        tengoku_error = tengoku.what();
    }
    try {
        auto s = gba::open_sma(path);
        s->path = path;
        return s;
    } catch (const Error&) {
    }
    try {
        auto s = gba::open_rare_gba(path);
        s->path = path;
        return s;
    } catch (const Error&) {
    }
    try {
        auto s = gba::open_mp2k(path, progress, -1);
        s->path = path;
        return s;
    } catch (const Error& mp2k) {
        throw Error("This is not Rhythm Tengoku (" + tengoku_error + "), it has no Super Mario Advance sound driver, and " +
                    mp2k.what() + ".");
    }
}
