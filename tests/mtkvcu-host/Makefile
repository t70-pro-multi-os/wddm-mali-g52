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

service: service.c $(HOST)/vcu_device.c $(HOST)/rt.h $(HOST)/plat.h $(HOST)/vcu_driver.h $(MTKVCU)/mmu_core.h $(INC)/mtkvcu_ioctl.h $(INC)/vcu_uapi.h
	$(CC) $(CFLAGS) -I$(HOST) -I$(MTKVCU) -I$(INC) -pthread -o $@ service.c $(HOST)/vcu_device.c

POWER_SRC = codec-power.c $(MTKVCU)/codec_power.c $(MTKVCU)/mmu_core.c

codec-power: $(POWER_SRC) $(MTKVCU)/codec_power.h $(MTKVCU)/mmu_core.h $(INC)/mtkvcu_ioctl.h
	$(CC) $(CFLAGS) -I$(MTKVCU) -I$(INC) -o $@ $(POWER_SRC)

IRQ_SRC = $(MTKVCU)/codec_irq_core.c
IRQ_HDR = $(MTKVCU)/codec_irq_core.h $(MTKVCU)/codec_power.h $(INC)/mtkvcu_ioctl.h

codec-irq-test: codec-irq.c $(IRQ_SRC) $(IRQ_HDR)
	$(CC) $(CFLAGS) -I$(MTKVCU) -I$(INC) -o $@ codec-irq.c $(IRQ_SRC)

IRQ_WDM_SRC = codec-irq-wdm.c $(MTKVCU)/codec_interrupt.c $(IRQ_SRC)

codec-irq-wdm-test: $(IRQ_WDM_SRC) $(MTKVCU)/codec_interrupt.h $(IRQ_HDR) irq-shim/ntddk.h irq-shim/wdf.h
	$(CC) $(CFLAGS) -Iirq-shim -I$(MTKVCU) -I$(INC) -o $@ $(IRQ_WDM_SRC)

GCE_SRC = gce.c $(MTKVCU)/gce_core.c $(MTKVCU)/gce_hw.c

gce-test: $(GCE_SRC) $(MTKVCU)/gce_core.h $(MTKVCU)/gce_hw.h $(MTKVCU)/vdec_mmio.h $(INC)/mtkvcu_ioctl.h $(INC)/vcu_uapi.h
	$(CC) $(CFLAGS) -I$(MTKVCU) -I$(INC) -o $@ $(GCE_SRC)

vdec-mmio-test: vdec-mmio.c $(MTKVCU)/vdec_mmio.h $(INC)/mtkvcu_ioctl.h
	$(CC) $(CFLAGS) -I$(MTKVCU) -I$(INC) -o $@ vdec-mmio.c

vdec-mmio-decode-test: ../../vcodec/tests/vdec-mmio-decode.c $(HOST)/vdec_mmio_decode.h
	$(CC) $(CFLAGS) -o $@ $<

run: mtkvcu-host service codec-power codec-irq-test codec-irq-wdm-test gce-test vdec-mmio-test vdec-mmio-decode-test
	./mtkvcu-host
	./service
	./codec-power
	./codec-irq-test
	./codec-irq-wdm-test
	./gce-test
	./vdec-mmio-test
	./vdec-mmio-decode-test

record:
	python3 record-test.py

clean:
	rm -f mtkvcu-host service codec-power codec-irq-test codec-irq-wdm-test gce-test vdec-mmio-test vdec-mmio-decode-test
