# maliwddm's MT6789 scan-out, display IOMMU slot and lease, and colour arithmetic
# (drivers/maliwddm/mtscan_calc.h, mtiova_calc.h, mtcolor_calc.h) on the
# host. `make run`.
CFLAGS ?= -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer
CFLAGS += -std=gnu11 -Wall -Wextra -Werror
DRV = ../../drivers/maliwddm

mtdisplay-host: test.c $(DRV)/mtscan_calc.h $(DRV)/mtiova_calc.h $(DRV)/mtcolor_calc.h $(DRV)/rotate.h
	$(CC) $(CFLAGS) -o $@ test.c -lm

run: mtdisplay-host
	./mtdisplay-host

clean:
	rm -f mtdisplay-host
