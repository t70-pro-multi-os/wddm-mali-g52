# Build the WinPE SCM probe with LLVM. No Windows SDK is needed.
ifeq ($(origin CC),default)
CC = clang
endif
DLLTOOL ?= llvm-dlltool
LLD_LINK ?= lld-link
OUT ?= build

all: $(OUT)/scm-check.exe

$(OUT)/scm-check.obj: scm-check.c
	@mkdir -p "$(OUT)"
	$(CC) --target=aarch64-pc-windows-msvc -std=c11 -O2 -Wall -Wextra -Werror \
	  -ffreestanding -fno-builtin -c $< -o "$@"

$(OUT)/%.lib: %.def
	@mkdir -p "$(OUT)"
	$(DLLTOOL) -m arm64 -d $< -l "$@"

$(OUT)/scm-check.exe: $(OUT)/scm-check.obj $(OUT)/advapi32.lib $(OUT)/kernel32.lib
	$(LLD_LINK) /nologo /machine:arm64 /entry:mainCRTStartup /subsystem:console \
	  /nodefaultlib /out:"$@" $^

.PHONY: all
