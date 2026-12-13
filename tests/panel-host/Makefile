# The MT6789 panel (drivers/maliwddm/panel_calc.c) on the host: the
# brightness curve, DISP_PWM0's writes, and the off and on sequences
# against a model of the panel. `make run`.
CFLAGS ?= -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer
CFLAGS += -std=gnu11 -Wall -Wextra -Werror -I../mt6789-host/mock -I../../drivers/common -I../../drivers/maliwddm
WDDM = ../../drivers/maliwddm

SRC = test.c $(WDDM)/panel_calc.c
DEPS = $(SRC) $(WDDM)/panel_calc.h ../mt6789-host/mock/ntddk.h ../../drivers/common/mt6789.h

panel-host: $(DEPS)
	$(CC) $(CFLAGS) -o $@ $(SRC)

gpio-ready: gpio-ready.c $(WDDM)/panel_gpio.h $(WDDM)/panel_calc.h ../mt6789-host/mock/ntddk.h
	$(CC) $(CFLAGS) -o $@ gpio-ready.c

run: panel-host gpio-ready
	./panel-host
	./gpio-ready

clean:
	rm -f panel-host gpio-ready
