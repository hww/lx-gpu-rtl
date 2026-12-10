# Положите этот Makefile и gpuprobe.cpp рядом с исходниками эмулятора
# (gpu_top.cpp, ch_*.cpp, core_alu.cpp, memory.cpp) и asm.h / isa.h.
# Либо поменяйте EMU на путь к ним.
EMU ?= .
SRC  = gpuprobe.cpp $(EMU)/ch_addr_gen.cpp $(EMU)/ch_blender.cpp $(EMU)/ch_cache.cpp \
       $(EMU)/core_alu.cpp $(EMU)/gpu_top.cpp $(EMU)/memory.cpp
gpuprobe: $(SRC)
	g++ -std=c++17 -O2 -I$(EMU) -o $@ $(SRC)
clean:
	rm -f gpuprobe