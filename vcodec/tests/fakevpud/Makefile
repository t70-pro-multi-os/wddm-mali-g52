# The made-up daemon and codec library, laid out as tools/stock-vcodec lays
# out the stock files:
#
#   root/vendor/bin/v3avpud-64b
#   root/vendor/lib64/libfakecodec.so
#
# Built with clang's Android target, lld and no NDK; the relocations are
# packed (RELR and Android's APS2) as in the stock binaries.

CC ?= clang
ifeq ($(origin CC),default)
CC = clang
endif

TARGET = --target=aarch64-linux-android29 -fuse-ld=lld
CFLAGS = $(TARGET) -O2 -std=gnu11 -Wall -Wextra -ffreestanding -fPIC -fstack-protector-all \
	 -mno-outline-atomics -I../../include
LDFLAGS = $(TARGET) -nostdlib -Wl,-z,now -Wl,--hash-style=gnu \
	  -Wl,--pack-dyn-relocs=android+relr -Wl,--use-android-relr-tags

LIB = root/vendor/lib64/libfakecodec.so
EXE = root/vendor/bin/v3avpud-64b

all: $(EXE) $(LIB)

stub/libc.so: stubs.c
	@mkdir -p stub
	$(CC) $(CFLAGS) $(LDFLAGS) -shared -Wl,-soname,libc.so -o $@ $<

stub/liblog.so: stubs.c
	@mkdir -p stub
	$(CC) $(CFLAGS) $(LDFLAGS) -DSTUB_LIBLOG -shared -Wl,-soname,liblog.so -o $@ $<

# The decoder (fakedec.c) runs the repository's H.264, HEVC and VP9
# parsers, built against bionic through libc/; the encoder (fakeenc.c)
# writes its streams itself.
PARSER = ../../../tools/windows/vdectest/h264parse.c ../../../tools/windows/vdectest/hevcparse.c \
	 ../../../tools/windows/vdectest/vp9parse.c
LIBSRC = libfakecodec.c fakedec.c fakeenc.c $(PARSER)

$(LIB): $(LIBSRC) fakedec.h fakeenc.h bionic.h libc/*.h ../../include/vcu_uapi.h \
	../../../tools/windows/vdectest/h264parse.h ../../../tools/windows/vdectest/hevcparse.h \
	../../../tools/windows/vdectest/vp9parse.h stub/libc.so stub/liblog.so
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -Ilibc $(LDFLAGS) -shared -Wl,-soname,libfakecodec.so -o $@ $(LIBSRC) -Lstub -lc -llog

$(EXE): fakevpud.c bionic.h ../../include/vcu_uapi.h $(LIB) stub/libc.so stub/liblog.so
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(LDFLAGS) -fPIE -pie -Wl,--dynamic-linker=/system/bin/linker64 -o $@ $< \
	  -Lstub -L$(dir $(LIB)) -lfakecodec -lc -llog

clean:
	rm -rf stub root

.PHONY: all clean
