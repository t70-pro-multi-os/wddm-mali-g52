# The codec host, for Linux AArch64 (vcuhost) and Windows ARM64
# (vcuhost.exe). Neither links a C library: the host owns TPIDR_EL0 on its
# threads, which a C library on Linux would use for its own TLS.
#
#   make                 vcuhost, on an AArch64 Linux machine
#   make vcuhost.exe     on any machine
#
# Both need clang and lld; vcuhost.exe also llvm-dlltool, which makes the
# import libraries from win/*.def, so no Windows SDK is needed.

CC ?= clang
ifeq ($(origin CC),default)
CC = clang
endif
DLLTOOL ?= llvm-dlltool
LLD_LINK ?= lld-link

CORE = ../../drivers/mtkvcu
SRC = elf.c main.c rt_fmt.c rt_io.c rt_mem.c rt_misc.c rt_thread.c shims.c vcu_driver.c vcu_device.c vcu_fake.c vdec_drive.c \
      venc_drive.c $(CORE)/vcu_core.c $(CORE)/vdec_core.c $(CORE)/venc_core.c
HDR = plat.h rt.h vcu_driver.h vcu_fake.h ../../video/mtk/mtk_vdec_frames.h ../include/mtkvcu_ioctl.h ../include/vcu_uapi.h $(CORE)/vcu_core.h $(CORE)/vdec_core.h $(CORE)/vcu_devinfo.h $(CORE)/mmu_core.h vdec_mmio_decode.h \
      $(CORE)/venc_core.h ../tests/fakevpud/fakedec.h ../tests/fakevpud/fakeenc.h

COMMON = -O2 -g -std=gnu11 -Wall -Wextra -Wno-unused-parameter \
	 -ffreestanding -fno-builtin -fno-stack-protector -fno-math-errno \
	 -fno-omit-frame-pointer -I../include -I$(CORE)

LINUX_CFLAGS = $(COMMON) --target=aarch64-linux-gnu -fno-pie -mno-outline-atomics
LINUX_LDFLAGS = --target=aarch64-linux-gnu -nostdlib -static -fuse-ld=lld

WIN_CFLAGS = $(COMMON) --target=aarch64-pc-windows-msvc -D_WIN32_WINNT=0x0A00
WIN_OBJ = $(patsubst %.c,win-obj/%.obj,$(notdir $(SRC)) plat_win.c service_win.c provision_win.c)
WIN_LIBS = win-obj/kernel32.lib win-obj/synch.lib win-obj/shell32.lib win-obj/cfgmgr32.lib win-obj/advapi32.lib \
           win-obj/provision_advapi32.lib win-obj/provision_kernel32.lib win-obj/provision_ole32.lib win-obj/provision_shell32.lib

all: vcuhost

vcuhost: $(SRC) plat_linux.c $(HDR)
	$(CC) $(LINUX_CFLAGS) $(LINUX_LDFLAGS) -o $@ $(SRC) plat_linux.c

win-obj/%.obj: %.c $(HDR)
	@mkdir -p win-obj
	$(CC) $(WIN_CFLAGS) -c $< -o $@

win-obj/%.obj: $(CORE)/%.c $(HDR)
	@mkdir -p win-obj
	$(CC) $(WIN_CFLAGS) -c $< -o $@

win-obj/%.lib: win/%.def
	@mkdir -p win-obj
	$(DLLTOOL) -m arm64 -d $< -l $@

vcuhost.exe: $(WIN_OBJ) $(WIN_LIBS)
	$(LLD_LINK) /nologo /out:$@ /entry:mainCRTStartup /subsystem:console \
	  /nodefaultlib /stack:8388608,8388608 /debug:none $(WIN_OBJ) $(WIN_LIBS)

clean:
	rm -rf vcuhost vcuhost.exe win-obj

.PHONY: all clean
