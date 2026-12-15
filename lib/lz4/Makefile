# -march/-mtune: all three phones are ARMv8.2 Cortex-A7x + A55 (coral and
# sunfish A76, crosshatch A75). Clang has no GCC-style big.LITTLE
# "-mtune=cortex-a76.cortex-a55", so tune for the big core.
# No LZ4_FREESTANDING: it forces LZ4_HEAPMODE/LZ4HC_HEAPMODE to 0, which puts
# a 66 KB HC workspace and a 16 KB LZ4_stream_t on the 16 KB kernel stack
# (LTO builds do not report it). The memcpy/memset/memmove builtins it would
# select are already used unconditionally (lz4.h).
ccflags-y += -O3 \
             -march=armv8.2-a \
             -mtune=cortex-a76 \
             -DLZ4_HEAPMODE=1 \
             -DLZ4HC_HEAPMODE=1 \
             -DLZ4_FAST_DEC_LOOP=1

obj-y += lz4.o lz4hc.o
