# Third-party code

Retro Player builds in, or is based on, the work below. Each keeps its own licence; the licence files are next to the code where the project ships them.

| Component | Where | Author(s) | Licence |
|---|---|---|---|
| snes_spc (SNES sound) | `src/native/snes_spc` | Shay Green (blargg), from Game_Music_Emu | LGPL 2.1 (`LICENSE-LGPL.txt`) |
| Highly Theoretical: ARM7 and AICA (NAOMI sound) | `src/native/aica` | Neill Corlett, kode54 | GPL 3 (`COPYING.txt`, `LICENSE-HT.txt`) |
| Musashi (68000) | `src/native/musashi` | Karl Stenerud | MIT-style (`readme.txt`) |
| Nuked-OPN2 (YM2612), with two small changes (noted in its README) | `src/native/nuked_opn2` | Alexey Khokholov (Nuke.YKT) | LGPL 2.1 (`LICENSE`) |
| z80 | `src/native/z80` | Nicolas Allemand (superzazu) | MIT (`LICENSE`) |
| nescore: an NES without a picture, for finding a game's sound code | `src/native/nescore` | | GPL 3 |
| Unicorn CPU emulator (binary `unicorn.dll` and headers) | `src/cpp/third_party/unicorn` | Nguyen Anh Quynh, Dang Hoang Vu and contributors | GPL 2 (library), LGPL 2 (headers) |
| Microsoft Visual C++ runtime (`vcruntime140.dll`) | `src/cpp/third_party/unicorn` | Microsoft | Redistributable under Microsoft's terms |
| MB88xx MCU, Namco 54xx, Galaga/Xevious filter circuit and WSG behaviour, ported in `src/cpp/consoles/xevious.cpp` | | MAME: Ernesto Corvi, Aaron Giles, Derrick Renaud, Nicola Salmoria and contributors | BSD-3-Clause |
| M4 cartridge decryption (NAOMI), ported in `src/cpp/consoles/arcade.cpp` | | MAME: Olivier Galibert, Andreas Naive | BSD-3-Clause |
| CWV format and its step table (Rhythm Heaven Groove), in `src/cpp/consoles/nx_cwv_steps.inc` | | conhlee (cwvtool) | MIT |

## Credits

- **Rhythm Tengoku**: the sound engine is a port of the MIDI library of the Rhythm Tengoku decompilation project, which also supplied the song and sample names.
- **MusicPlayer2000 (GBA)**: finding the driver, its song table and instruments follows GBA Mus Ripper by Bregalad and CaptainSwag101, with loveemu's detection routine.
- **Pokémon**: song and cry names from the pret decompilation projects (pokefirered, pokeemerald, pokeruby; pokered, pokeyellow, pokecrystal for the Game Boy games, whose code also showed where each sound routine is).
- **Game Boy / NES processors**: written for this program, checked with Blargg's cpu_instrs test ROMs and the nestest ROM.
- **NES and SNES song names**: the zophar.net rips' playlists and tags.
- **Link's Awakening** names from the zladx disassembly.
- **Nintendo 64**: the sound engine, tables and VADPCM codec as the zeldaret decompilations of Ocarina of Time and Majora's Mask have them; Super Mario 64's as n64decomp/sm64 has it; Mario Kart 64's sequence names and its engine's differences (the 0xE9 command, the reverb) as n64decomp/mk64 has them; Harvest Moon 64's sound player (Software Creations' libmus), its names and where its tables are, as the harvestwhisperer/hm64-decomp decompilation (CC0-1.0) has them, with libultra's voices and big room reverb as that project's copy of libultra has them.
- **GameCube**: the JAudio engine as the zeldaret/tww decompilation has it.
- **Nintendo DS**: the SDAT format as VGMTrans and the Nitro Composer specification document it; driver behaviour and tables from the FeOS Sound System (fincs) and SSEQ Player (Naram Qashat), corrected after the DS driver decompiled by pret/pokediamond.
- **Wii**: the sound library as the Wii Sports decompilation (ogws: kiwi515 and contributors) has it; newer sequence commands as Citric Composer (Gota7) documents them. **3DS**: the file formats as Citric Composer reads them.
- **Mega Drive / Master System**: Sonic the Hedgehog's driver and names from the Sonic Retro disassembly (s1disasm) and, for the Master System, the Sonic1-Z80-ASM (ValleyBell, Kroc Camen) and SONIC1-SMS-OZ80 disassemblies.
- **Switch**: the XCI, NSP, NCA and RomFS formats as the SwitchBrew wiki and hactool document them; the AES code is the program's own.
- **Arcade**: the NAOMI M4 decryption and the Xevious hardware as MAME has them (see the table above).

## BSD-3-Clause (MAME)

```
Redistribution and use in source and binary forms, with or without modification, are permitted
provided that the following conditions are met:

1. Redistributions of source code must retain the above copyright notice, this list of conditions
   and the following disclaimer.
2. Redistributions in binary form must reproduce the above copyright notice, this list of
   conditions and the following disclaimer in the documentation and/or other materials provided
   with the distribution.
3. Neither the name of the copyright holder nor the names of its contributors may be used to
   endorse or promote products derived from this software without specific prior written
   permission.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND ANY EXPRESS OR
IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND
FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR
CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER
IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT
OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
```

## MIT (cwvtool)

```
Copyright (c) 2026 conhlee

Permission is hereby granted, free of charge, to any person obtaining a copy of this software and
associated documentation files (the "Software"), to deal in the Software without restriction,
including without limitation the rights to use, copy, modify, merge, publish, distribute,
sublicense, and/or sell copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all copies or
substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT
NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM,
DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT
OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
```
