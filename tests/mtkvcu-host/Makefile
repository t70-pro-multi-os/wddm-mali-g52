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

service: service.c $(HOST)/vcu_device.c $(HOST)/rt.h $(HOST)/plat.h $(HOST)/vcu_driver.h $(INC)/mtkvcu_ioctl.h $(INC)/vcu_uapi.h
	$(CC) $(CFLAGS) -I$(HOST) -I$(INC) -pthread -o $@ service.c $(HOST)/vcu_device.c

POWER_SRC = codec-power.c $(MTKVCU)/codec_power.c $(MTKVCU)/mmu_core.c

codec-power: $(POWER_SRC) $(MTKVCU)/codec_power.h $(MTKVCU)/mmu_core.h $(INC)/mtkvcu_ioctl.h
	$(CC) $(CFLAGS) -I$(MTKVCU) -I$(INC) -o $@ $(POWER_SRC)

run: mtkvcu-host service codec-power
	./mtkvcu-host
	./service
	./codec-power

record:
	python3 record-test.py

clean:
	rm -f mtkvcu-host service codec-power
