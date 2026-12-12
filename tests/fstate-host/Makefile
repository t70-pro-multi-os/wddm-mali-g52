# The GPU's runtime power (drivers/maliwddm/fstate_calc.c) on the host:
# F-state requests, the hold-off, submissions, D-states and resets against a
# model of the adapter, with a failure put in at every step. `make run`.
CFLAGS ?= -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer
CFLAGS += -std=gnu11 -Wall -Wextra -Werror -I../mt6789-host/mock -I../../drivers/common -I../../drivers/maliwddm
WDDM = ../../drivers/maliwddm

SRC = test.c $(WDDM)/fstate_calc.c
DEPS = $(SRC) $(WDDM)/fstate_calc.h ../mt6789-host/mock/ntddk.h ../../drivers/common/mt6789.h

fstate-host: $(DEPS)
	$(CC) $(CFLAGS) -o $@ $(SRC)

run: fstate-host
	./fstate-host

clean:
	rm -f fstate-host
