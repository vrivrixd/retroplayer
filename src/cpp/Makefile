# Retro Player in C++. Build with WinLibs (MinGW-w64 g++):  mingw32-make        (one file at a time)
# Outputs: build/RetroPlayer.exe (the window) and build/rpcli.exe (console tests, no window).
CXX      = g++
CC       = gcc
WINDRES  = windres
FLAGS    = -O2 -DNDEBUG -D_WIN32_WINNT=0x0A00 -DWINVER=0x0A00 -DBLARGG_LITTLE_ENDIAN=1 -MMD -MP
CXXFLAGS = $(FLAGS) -std=c++17 -Wall -Wno-trigraphs -Wno-unused-function -Ithird_party/unicorn/include
CFLAGS   = $(FLAGS)
LDFLAGS  = -static -s
LIBS     = -lmfplat -lmfreadwrite -lmfuuid -lshlwapi -lole32 -luuid -lwinmm -lcomdlg32 -lcomctl32 -lgdi32 -luser32 -lshell32

B = build
CORE   = $(wildcard core/*.cpp) $(wildcard consoles/*.cpp)
NATIVE = ../native/snes_spc/Snes_Spc.cpp ../native/snes_spc/Spc_Cpu.cpp ../native/snes_spc/Spc_Dsp.cpp \
         ../native/snes_spc/Spc_Filter.cpp
NATIVEC = ../native/nescore/nescore.c ../native/adpcm/adpcm.c \
          ../native/aica/dcsound.c ../native/aica/yam.c ../native/aica/arm.c ../native/aica/aica_wrap.c \
          ../native/musashi/m68kcpu.c ../native/musashi/m68kops.c ../native/musashi/softfloat/softfloat.c \
          ../native/nuked_opn2/ym3438.c ../native/z80/z80.c
OBJS   = $(patsubst %.cpp,$(B)/%.o,$(CORE)) $(patsubst ../native/%.cpp,$(B)/native/%.o,$(NATIVE)) \
         $(patsubst ../native/%.c,$(B)/native/%.o,$(NATIVEC)) $(B)/resources.o $(B)/dlls.o

all: $(B)/rpcli.exe $(B)/RetroPlayer.exe $(B)/unicorn.dll

# The ARM emulator the GBA games with their own sound code run on (Unicorn 2.1.4, loaded at run time).
$(B)/unicorn.dll: third_party/unicorn/unicorn.dll
	@mkdir -p $(B)
	cp $< $@

$(B)/dlls.o: third_party/unicorn/dlls.rc third_party/unicorn/unicorn.dll third_party/unicorn/vcruntime140.dll
	@mkdir -p $(B)
	$(WINDRES) -I third_party/unicorn $< -O coff -o $@

$(B)/rpcli.exe: $(OBJS) $(B)/cli/rpcli.o | $(B)/unicorn.dll
	$(CXX) -municode -o $@ $^ $(LDFLAGS) $(LIBS)

$(B)/RetroPlayer.exe: $(OBJS) $(B)/gui/main.o $(B)/gui/app.o
	$(CXX) -municode -mwindows -o $@ $^ $(LDFLAGS) $(LIBS)

$(B)/%.o: %.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(B)/native/%.o: ../native/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(FLAGS) -std=c++17 -w -c $< -o $@

# Highly Theoretical's Dreamcast sound (ARM7 + AICA), for the NAOMI arcade game.
$(B)/native/aica/%.o: ../native/aica/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -DEMU_COMPILE -DEMU_LITTLE_ENDIAN -w -c $< -o $@

$(B)/native/%.o: ../native/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -w -c $< -o $@

$(B)/resources.o: data/resources.rc $(wildcard data/*.json)
	@mkdir -p $(B)
	$(WINDRES) -I data data/resources.rc -O coff -o $@

$(B)/gui/app.o: gui/app.rc gui/app.manifest
	@mkdir -p $(B)/gui
	$(WINDRES) -I gui gui/app.rc -O coff -o $@

clean:
	rm -rf $(B)/core $(B)/consoles $(B)/cli $(B)/gui $(B)/native $(B)/*.o $(B)/*.exe   # the cache and settings stay

-include $(OBJS:.o=.d) $(B)/cli/rpcli.d $(B)/gui/main.d
