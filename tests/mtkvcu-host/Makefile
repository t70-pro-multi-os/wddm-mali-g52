# mtkvcu's IOMMU part (drivers/mtkvcu/mmu_core.c) against a model of the
# MT6789 multimedia IOMMU and its larbs, and vcuhost's IOCTL_MTKVCU_DEVINFO
# client (vcodec/host/vcu_driver.c) against mtkvcu's answer. `make run`; `make record` for
# tools/mt6789-record.py on mtkvcu's record.
CFLAGS ?= -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer
CFLAGS += -std=gnu11 -Wall -Wextra -Werror
MTKVCU = ../../drivers/mtkvcu
HOST = ../../vcodec/host
INC = ../../vcodec/include

SRC = test.c $(MTKVCU)/mmu_core.c $(HOST)/vcu_driver.c
DEPS = $(SRC) $(MTKVCU)/mmu_core.h $(MTKVCU)/vcu_devinfo.h $(HOST)/vcu_driver.h $(INC)/mtkvcu_ioctl.h

mtkvcu-host: $(DEPS)
	$(CC) $(CFLAGS) -I$(MTKVCU) -I$(HOST) -I$(INC) -o $@ $(SRC)

run: mtkvcu-host
	./mtkvcu-host

record:
	python3 record-test.py

clean:
	rm -f mtkvcu-host
