# The MT6789 power sequence against a model of the SoC, and the MT6789's
# tables and checks. `make run`.
CFLAGS ?= -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer
CFLAGS += -std=gnu11 -Wall -Wextra -Werror -Imock -I../../drivers/common -pthread
COMMON = ../../drivers/common

SRC = test.c model.c $(COMMON)/mt6789_power.c $(COMMON)/mt6789_calc.c
DEPS = $(SRC) model.h mock/ntddk.h $(COMMON)/mt6789.h $(COMMON)/malimmu_calc.h

mt6789-host: $(DEPS)
	$(CC) $(CFLAGS) -o $@ $(SRC)

run: mt6789-host
	./mt6789-host

clean:
	rm -f mt6789-host
