# mtkvcu's IOMMU part (drivers/mtkvcu/mmu_core.c) against a model of the
# MT6789 multimedia IOMMU and its larbs. `make run`.
CFLAGS ?= -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer
CFLAGS += -std=gnu11 -Wall -Wextra -Werror
MTKVCU = ../../drivers/mtkvcu

SRC = test.c $(MTKVCU)/mmu_core.c
DEPS = $(SRC) $(MTKVCU)/mmu_core.h

mtkvcu-host: $(DEPS)
	$(CC) $(CFLAGS) -I$(MTKVCU) -o $@ $(SRC)

run: mtkvcu-host
	./mtkvcu-host

clean:
	rm -f mtkvcu-host
