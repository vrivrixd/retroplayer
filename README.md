# Retro Player

A Windows player for the music and sound effects inside game ROMs. Open a ROM and Retro Player finds where the game keeps its music, lists every song and sound, and plays them live. It can also export them as WAV files.

Whenever possible it plays the game's **own** sound code: on emulated sound processors and chips, or on ports of the game's sound engine taken from decompilation projects. So songs loop, fade and sound the way the game makes them.

No ROM, BIOS or console key is included. You need your own files.

## Supported

- **Game Boy Advance**: Rhythm Tengoku (and hacks such as Rhythm Heaven Advance), games with Nintendo's MusicPlayer2000 ("Sappy") driver (most commercial GBA games, Pokémon among them), Super Mario Advance 2, Donkey Kong Country
- **Game Boy / Game Boy Color**: the Pokémon games, Link's Awakening, Tetris and other games with the same driver, GBS files
- **NES**: most games, found by running the game; NSF files
- **SNES**: Nintendo's N-SPC driver, Capcom's, Square's (Chrono Trigger) and Rare's (Donkey Kong Country); SPC files
- **Mega Drive / Master System**: Sonic the Hedgehog and games with the same SMPS build
- **Nintendo 64**: Ocarina of Time, Majora's Mask, Super Mario 64, Mario Kart 64 (and hacks of it), Pokémon Stadium 2, Harvest Moon 64
- **GameCube**: The Wind Waker (JAudio)
- **Nintendo DS**: games with Nintendo's sound library, SDAT files
- **Wii**: BRSAR sound archives (for example Rhythm Heaven Fever)
- **Nintendo 3DS**: decrypted ROMs (for example Rhythm Heaven Megamix, Ocarina of Time 3D)
- **Nintendo Switch**: Rhythm Heaven Groove (XCI/NSP), with **your own** `prod.keys` (the program asks for it the first time; nothing is built in)
- **Arcade (MAME sets)**: Rhythm Tengoku (Sega NAOMI) and Xevious (Namco, 1982)

## Using it

Download `RetroPlayer.exe` from the Releases page (a single file, Windows 64-bit, nothing to install), run it and open a ROM. The window is fully usable from the keyboard and with screen readers (NVDA). Some shortcuts:

| Key | Action |
|---|---|
| Ctrl+O | Open a ROM |
| Enter / Ctrl+P | Play the selected song |
| Escape / Ctrl+S | Stop |
| Ctrl+E / Ctrl+Shift+E | Export WAV / export every listed song |
| Ctrl+Shift+T (or right click) | Export each track of a song as its own WAV, into a folder named after the song (tracks with no sound are left out) |
| Ctrl+1…9, Ctrl+F1…F12 | Turn track 1…21 off or on (add Shift to solo it) |
| Ctrl+T, Ctrl+L | Tempo, loop count and fade |

## Building

C++17 and plain Win32, built with MinGW-w64 ([WinLibs](https://winlibs.com/), UCRT build):

```
cd src/cpp
mingw32-make -j1 all
```

This makes `build/RetroPlayer.exe` (the window) and `build/rpcli.exe` (the same program without a window, for tests: `rpcli list|render|details|time|play|parts <file> ...`).

## License

Retro Player is free software under the [GNU General Public License v3](LICENSE). It builds in code by others under their own licences (LGPL, MIT, BSD, GPL); see [THIRD_PARTY.md](THIRD_PARTY.md), which also credits the projects whose work it is based on.

This project is not affiliated with Nintendo, Sega, Namco or any other company. Game names are used only to say what the program can read.
