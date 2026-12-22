# The MT6789 power sequence against a model of the SoC, the MT6789's tables
# and checks, and its Windows side (mt6789_host.c) on a kernel of host.c's.
# `make run`; `make record` for the record's decoder.
CFLAGS ?= -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer
CFLAGS += -std=gnu11 -Wall -Wextra -Wno-multichar -Werror -Imock -I../../drivers/common -pthread
COMMON = ../../drivers/common

SRC = test.c dvfs.c host.c model.c $(COMMON)/mt6789_power.c $(COMMON)/mt6789_calc.c $(COMMON)/mt6789_host.c
DEPS = $(SRC) model.h check.h mock/ntddk.h mock/wdm.h $(COMMON)/mt6789.h $(COMMON)/MfgPowerInterface.h \
       $(COMMON)/malimmu_calc.h

mt6789-host: $(DEPS)
	$(CC) $(CFLAGS) -o $@ $(SRC)

run: mt6789-host
	./mt6789-host

# The record as the drivers write it (ring.bin), the same ring after starts
# the start guard refused (guard.bin), a start with DVFS (dvfs.bin), and
# tools/mt6789-record.py reading them back. guard-cases.* are every earlier
# state of those rings with the decoder's start-guard verdict on each, for
# guard-check.ps1 (CI runs it on Windows against tools/device-round/guard.ps1).
record: mt6789-host
	./mt6789-host --record ring.bin guard.bin dvfs.bin
	python3 record-test.py ring.bin guard.bin dvfs.bin
	python3 guard-cases.py guard-cases ring.bin guard.bin dvfs.bin

clean:
	rm -f mt6789-host ring.bin guard.bin dvfs.bin guard-cases.bin guard-cases.json
