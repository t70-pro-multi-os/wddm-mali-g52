# MT6789 video decode and encode on Windows

The T70 Pro's MT6789 has one video decoder (VDEC, with a small format
converter beside it) and one H.264/HEVC encoder (VENC). On Android they
are driven by MediaTek's codec daemon in user space; this page is how the
same hardware is used on Windows, what the firmware has to describe, and
what is done.

| Part | State |
|---|---|
| Stock codec files from the official firmware (`tools/stock-vcodec/`) | done; CI on a made-up package |
| The stock daemon on Windows ARM64 (`vcodec/host/`) | loads, starts and answers the decoder's capability query in a Windows ARM64 VM, with /dev/vcu faked in-process |
| mtkvcu.sys, the kernel side of /dev/vcu on Windows | IPI contract (shared with the host tests), shared memory, record, resource check; no register access until SPM0 has the codec lease |
| DXVA decode (H.264 first) | designed below, not written |
| H.264/HEVC encoder MFT | designed below, not written |
| ACPI device for the codec | ASL below; not in the firmware yet |
| SPM0 interface for codec power | specified below; not in MtkSpm yet |

## 1. What the hardware needs

Sources: the stock device tree of firmware V1.08 (`vcu@16000000`,
`vdec@16000000`, `venc@17000000`, `vdec-fmt@16080000`, `gce@10228000`,
the multimedia `iommu@14016000` and its banks, the SMI larbs); MediaTek's
GPL kernel sources for the MT6789 (`mtk_vcu.c`, `mtk_vcu_controls.h`,
`vcodec_ipi_msg.h`, `vdec_ipi_msg.h`, `vdec_vcu_if.c`, the vcodec
decoder and encoder drivers); the stock vendor image's binaries, read for
their imports, strings and init scripts only.

### How Android drives it

- The kernel's decoder and encoder drivers (V4L2) do not program the
  codec. Each request becomes an IPI message that the kernel's mtk_vcu
  driver hands to user space through `/dev/vcu`.
- `v3avpud-64b` (started `v3avpud-64b -f`, user media) and its libraries
  (`libvpudv3a_vcodec.so`, `libvcodecdrv_v3a.so`, the per-codec
  `lib*dec_*.ca7.so` and `lib*enc_*.ca7.so`) take each message, parse the
  bitstream themselves, program the codec registers through mappings of
  `/dev/vcu`, build GCE command lists, wait for the hardware through the
  kernel, and answer with an IPI message.
- The kernel side keeps the parts only it may do: buffer allocation and
  IOVA mapping (the multimedia IOMMU), GCE command submission, interrupts,
  power and clocks, bandwidth and Vcore requests.
- VCP and SCP are not used for video on this chip.

### Blocks

| Block | Registers | Interrupt (SPI, GSIV) | IOMMU ports | Notes |
|---|---|---|---|---|
| VDEC | 0x16000000 (BASE 0x1000), SYS 0x1602F000, VLD 0x16020000, MC 0x16021000, MV 0x16023000, MISC 0x16025000 (0x4000); the daemon maps 0x16000000 + 0x40000 | 458, 490 | larb4 ports 0 to 11 (`0x10080` .. `0x1008B`) | clock gate CORE_MT_CG_VDEC0 in VDEC_SYS |
| VDEC_FMT (mini MDP) | 0x16080000, 0x16081000 | GCE events | larb4 ports 12, 13 | power domain VDEC; GCE thread 13 |
| VENC | 0x17020000 (VENC_SYS, 0x2000), 0x17820000 (0x20000); the daemon maps 0x17020000 + 0x10000 and 0x17820000 + 0x10000 | 342, 374 | larb7 ports 0 to 12 (`0x100E0` .. `0x100EC`) | one core; clock gate MT_CG_VENC0 |
| larb4 | 0x1602E000 | | | MMU enable per port: 0x380 + 4 * port, bit 0 |
| larb7 | 0x17010000 | | | same |
| SMI common | 0x14002000 | | | shared with display |
| MM IOMMU | 0x14016000, banks 0x14017000 .. 0x1401A000 | 303 (335), banks 304 .. 307 (336 .. 339) | | shared with display |
| GCE | 0x10228000 (0x4000) | 235, 267 | | codec threads 7, 12, 23 (normal) and 12 (secure); events listed in `vcu@16000000` |

### Power and clocks

- Power domains in SPM (0x10006000): VDEC `PWR_CON` 0x340, status bit
  16; VENC 0x348, bit 18; both under DISP (0x354, bit 21), which the
  display also needs.
- Bus protection in INFRACFG_AO (0x10001000): set 0x2D4, clear 0x2D8,
  status 0x2EC; bits 24 and 25 VDEC, 26 and 27 VENC. Other domains use
  other bits of the same registers.
- TOPCKGEN muxes `CLK_TOP_VDEC_SEL` (44) and `CLK_TOP_VENC_SEL` (43);
  the block clock gates are in VDEC_SYS and VENC_SYS, inside the codec's
  own ranges.
- Vcore 550 to 725 mV through DVFSRC (`mmdvfs-dvfsrc-vcore-supply`); the
  decoder's operating points and throughput tables are in its node.

### What the stock daemon answers

From `vcodec/host` running the stock daemon (section 4): firmware version
0.2.14; coded formats H.264, HEVC, HEIF, MPEG-2, MPEG-4, H.263, VP8, VP9
and VC-1; output layouts MM21, MT21 (and their 10-bit and compressed
forms), NV12 and YV12; limits H.264 1920x1088, HEVC 4096x2176, VP9
1920x1088, VP8 2048x1088, MPEG-2 and MPEG-4 1920x1088, H.263 1408x1152.
The decoder reads `/proc/device-tree/chosen/atag,devinfo` (eFuse words
the bootloader copies there) and limits itself to 720p when it is
missing; on the tablet the service has to give it the same words.

## 2. Design (option B: the stock libraries on Windows)

```
 player (Edge, Movies, mpv)
   | ID3D11VideoDevice (Mesa UMD video DDI, VIDEO-DECODE.md)
   v
 UMD MT6789 backend --escape--> maliwddm.sys --> mtkvcu.sys (ACPI\HANA67C8)
                                                   |  /dev/vcu contract
                                                   v
                           MtkVcodec service (SYSTEM): vcuhost + stock daemon
                                                   | registers, GCE, waits
                                                   v
                                         VDEC / VENC hardware
```

- **mtkvcu.sys** (KMDF, `ACPI\HANA67C8`) is the kernel side mtk_vcu is
  on Android: the IPI objects and acks, the shared memory, buffer
  allocation and IOVA mapping, GCE submission and waits, interrupts,
  power and clocks. It also owns, for now, the shared multimedia
  infrastructure (section 3).
- **MtkVcodec service** is `vcodec/host` running the stock daemon as a
  SYSTEM service. In place of `/dev/vcu` it opens mtkvcu's device, which
  only that service may open; each ioctl of the contract
  (`vcodec/include/vcu_uapi.h`) becomes a DeviceIoControl with the same
  structure, and each mapping of the register windows or shared memory
  becomes a mapping the driver makes into the service's process. The
  register windows are exactly the three ranges of `vcu@16000000`.
- **Decode requests** come from the UMD as escapes to maliwddm, which
  passes them to mtkvcu through a kernel interface (the C2 path of
  [CHROMIUM-VIDEO.md](CHROMIUM-VIDEO.md)), so no player process opens a
  codec device, Edge's sandboxed GPU process included. mtkvcu turns them into the IPI
  messages the kernel's vdec driver sends (`AP_IPIMSG_DEC_INIT`,
  `AP_IPIMSG_DEC_START`, `AP_IPIMSG_DEC_END` and the parameter
  messages).
- **The stock files** are never in this repository; the install kit runs
  `tools/stock-vcodec/stock-vcodec.py` on the official package and
  installs its output with the service.

### DXVA on a bitstream decoder

The stock decoder parses the bitstream itself (it is the "stateful"
kind): it wants Annex B data with parameter sets, not the parsed fields
DXVA hands over. The backend therefore:

1. rebuilds the parameter sets from the picture parameters and
   quantisation matrices (H.264 SPS and PPS from `DXVA_PicParams_H264`
   and `DXVA_Qmatrix_H264`; HEVC VPS, SPS, PPS; VP9 and VP8 uncompressed
   headers; MPEG-2 sequence and picture headers; MPEG-4 VOL; H.263
   picture header), sends them when they change, and then the slice data
   as it came (`ConfigBitstreamRaw` 2 for H.264, start codes present);
2. gives the decoder the application's output texture for
   `CurrPic` as the frame buffer of `AP_IPIMSG_DEC_START`. The decoder
   keeps its references by address; DXVA keeps the same pictures alive as
   references, so the two agree as long as the rebuilt headers decode to
   the same reference lists, which is what the host tests check;
3. ignores the decoder's display queue (DXVA does its own output order)
   and only uses its free list to know when a texture is no longer read.

Profiles are offered only for codecs that pass on the tablet, in the
order H.264, HEVC Main, VP9 profile 0, VP8, MPEG-2, MPEG-4 Part 2, H.263.
HEVC Main 10 and VP9 profile 2 come with P010 output.

### Surfaces

Decode surfaces are NV12 (8 bit) and P010 (10 bit) allocations of
maliwddm, shared with the render side as the VDPU383 path does
([VIDEO-DECODE.md](VIDEO-DECODE.md) section 8): the decoder writes straight into the
texture through the IOVA mtkvcu maps for the allocation's pages on larb4.
The stock decoder lists NV12 output; if on the tablet it only writes its
block layout (MM21) to the output buffer, the backend decodes into an
MM21 surface of its own and a GPU pass writes NV12; that is a tablet
question.

## 3. The shared multimedia infrastructure

The multimedia IOMMU (0x14016000 and its banks), SMI common and the
larbs, and the GCE are used by the codec and by the display. For now the
video driver owns them and offers a small leased interface the display
side can take later, in the style of MtkSpm's MFG lease:

- `GUID_DEVINTERFACE_MTK_MM_INFRA` and
  `MTK_MM_INFRA_INTERFACE` V1 from mtkvcu: `Acquire(Client, &Token)`
  for a named client (display), `MapPages`/`UnmapPages` on the client's
  own IOMMU domain, `EnablePorts(Token, Larb, PortMask)` limited to the
  client's larb ports, `GceSubmit`/`GceWait` on the client's GCE
  threads, `Release`. All at PASSIVE_LEVEL.
- Translation is turned on only for the video larb ports (larb4 ports 0
  to 13, larb7 ports 0 to 12). Display ports stay as the firmware left
  them; mtkvcu never writes them.
- mtkvcu programs the IOMMU page table base only if the firmware left the
  IOMMU off; if it is on (the display's scanout may use it), mtkvcu
  stops and records it rather than replace a table it did not build.

## 4. Running the stock daemon on Windows (`vcodec/host`)

vcuhost is an ELF loader and a set of bionic functions, built with no C
library for AArch64 Linux and Windows ARM64:

- the loader maps, relocates (RELR, Android's packed RELA, GNU and SysV
  hashes) and links the daemon and its libraries, keeps RELRO, and runs
  constructors; `dlopen` of `/vendor/lib/lib*.ca7.so` maps to the 64-bit
  library of the same name;
- the bionic functions the stock files import (143 of them), with
  bionic's pthread, mutex, condition and semaphore layouts; variadic
  imports go through trampolines that build an AAPCS64 `va_list`,
  because Windows passes variadic floating point arguments in integer
  registers;
- the stock code reads its stack guard at TPIDR_EL0 + 0x28 (bionic's
  slot 5) and x18 is never used by it, so the host owns TPIDR_EL0 on
  every thread it starts; Windows keeps that register per thread
  (`--tpidr-test`);
- `/proc/self/maps` lists the loaded objects as bionic maps them; the
  daemon reads it to find its library's data and maps the shared memory
  over it.

### Tests

| Test | Where | What it shows |
|---|---|---|
| `tools/stock-vcodec/test-stock-vcodec.py` | CI (vcodec.yml) | the extractor on a package built from made-up files through every step: EROFS with LZ4, LP metadata, sparse image, archive; wrong hashes write nothing |
| `vcodec/tests/fakevpud/check.py` | CI, AArch64 Linux and Windows ARM64 runners | a made-up daemon built with clang's Android target and packed relocations runs on vcuhost; its library checks constructors, relocations, printf with doubles, a `va_list` made by Android code, scanf, threads, mutexes, conditions, once, semaphores and realloc from the Android side; its capability answers come back through the shared memory |
| `vcodec/tests/winpe/winpe-check.py` | locally (the disk holds the stock files) | the stock daemon in the WinPE of the official Windows 11 ARM64 ISO under QEMU: TPIDR_EL0 kept, every import provided, constructors run, hello and QUERY_CAP answered |

The parameter set rebuilding of section 2 gets host tests against the
streams in `tests/data`: the rebuilt SPS, PPS and slice headers must be
the stream's own, bit for bit, for every picture.

## 5. Records

mtkvcu keeps a record with the layout of [MT6789-RECORD.md](MT6789-RECORD.md) in its
own Device Parameters key (`ACPI\HANA67C8\<instance>`), writer `V`
(0x56), steps 0xE0 to 0xEF:

| Step | Name | V[0] | V[1] | V[2] | V[3] |
|---|---|---|---|---|---|
| 0xE0 | VCU_START | _CRS ranges found, a bit each in section 6's order | memory ranges | interrupts | ranges at no known address |
| 0xE1 | VCU_SPM_LEASE | interface version (`STATUS_NOT_FOUND` until MtkSpm has the codec lease) | | | |
| 0xE2 | VCU_POWER | domain (1 VDEC, 2 VENC) | 1 on, 0 off | PWR_CON after | bus protection status after |
| 0xE3 | VCU_LARB | larb | ports enabled | MMU_EN of port 0 before | after |
| 0xE4 | VCU_IOMMU | IOMMU control before | page table base before, low | high | taken (1) or refused (0) |
| 0xE5 | VCU_SERVICE | service process id | 1 attached, 0 gone | messages sent | timeouts |
| 0xE6 | VCU_HELLO | firmware version, first 4 bytes | decoder capability | encoder capability | hellos since start |
| 0xE7 | VCU_IPI_TIMEOUT | IPI id | message id | instance | ms waited |
| 0xE8 | VCU_IRQ | VDEC or VENC | status register | | |
| 0xE9 | VCU_MAP | mmap offset, low | length | | |
| 0xEF | VCU_STOP | messages sent | timeouts | hellos | |

## 6. ACPI needs

One new device in the T70 Pro DSDT, after SPM0. Nothing else in the DSDT
changes; GPU0 keeps its ranges (none of these overlap them).

```
        // MT6789 video codec: VDEC, VENC, their larbs, the multimedia IOMMU,
        // SMI common and GCE. Driver mtkvcu (wddm-mali docs/MT6789-VIDEO.md).
        // Power and clocks come from SPM0's codec lease, so SPM0 starts first.
        Device (VCU0)
        {
            Name (_HID, "HANA67C8")
            Name (_UID, Zero)
            Name (_DEP, Package () { \_SB.SPM0 })
            Name (_CCA, Zero)
            Method (_STA, 0, NotSerialized) { Return (0x0F) }
            Name (_CRS, ResourceTemplate ()
            {
                Memory32Fixed (ReadWrite, 0x16000000, 0x40000) // VDEC (BASE, VLD, MC, MV, MISC, larb4, SYS)
                Memory32Fixed (ReadWrite, 0x16080000, 0x2000)  // VDEC_FMT RDMA/WDMA
                Memory32Fixed (ReadWrite, 0x17010000, 0x1000)  // larb7
                Memory32Fixed (ReadWrite, 0x17020000, 0x10000) // VENC_SYS
                Memory32Fixed (ReadWrite, 0x17820000, 0x20000) // VENC core
                Memory32Fixed (ReadWrite, 0x14002000, 0x1000)  // SMI common
                Memory32Fixed (ReadWrite, 0x14016000, 0x5000)  // MM IOMMU and banks 0..3
                Memory32Fixed (ReadWrite, 0x10228000, 0x4000)  // GCE
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 490 } // VDEC
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 374 } // VENC
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 267 } // GCE
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 335 } // MM IOMMU
            })
        }
```

Checks against the stock device tree: the interrupts are level, active
high (`interrupts = <0 SPI 4 0>`), GSIV = SPI + 32. The 0x16000000 range
covers every VDEC register block and larb4 (0x1602E000); the daemon maps
the same 0x40000. The IOMMU bank interrupts (336 to 339) are left out
until the driver handles bank faults.

## 7. What MtkSpm needs to add

A second lease on SPM0, next to MFG, for the codec. It follows
`Windows/MtkSpm/MfgPowerInterface.h` of Mu-Silicium; the WoA session owns
it and picks the GUIDs.

```
GUID_DEVINTERFACE_MTK_VCODEC_POWER     (new)
GUID_MTK_VCODEC_POWER_INTERFACE_V1      (new)
#define MTK_VCODEC_POWER_INTERFACE_VERSION 1U

typedef enum {
    MtkVcodecPowerSpm = 0,       /* 0x10006000 */
    MtkVcodecPowerInfra = 1,     /* 0x10001000 */
    MtkVcodecPowerTopckgen = 2,  /* 0x10000000 */
} MTK_VCODEC_POWER_REGION;

typedef enum { MtkVcodecDomainVdec = 0, MtkVcodecDomainVenc = 1 } MTK_VCODEC_DOMAIN;

typedef struct {
    INTERFACE Header;
    NTSTATUS (NTAPI *Acquire)(PVOID Context, PULONGLONG Token);
    NTSTATUS (NTAPI *Enter)(PVOID Context, ULONGLONG Token);
    NTSTATUS (NTAPI *Read32)(PVOID Context, ULONGLONG Token, MTK_VCODEC_POWER_REGION Region,
                             ULONG Offset, PULONG Value);
    NTSTATUS (NTAPI *Write32)(PVOID Context, ULONGLONG Token, MTK_VCODEC_POWER_REGION Region,
                              ULONG Offset, ULONG Value);
    /* Reference-counted parent (DISP/MM) domain: on at the first get, off
     * at the last put, shared with the display's own requests. */
    NTSTATUS (NTAPI *ParentGet)(PVOID Context, ULONGLONG Token);
    NTSTATUS (NTAPI *ParentPut)(PVOID Context, ULONGLONG Token);
    /* Lowest Vcore the codec needs, in microvolts (0: no request); the
     * provider turns it into a DVFSRC request. */
    NTSTATUS (NTAPI *SetVcoreFloor)(PVOID Context, ULONGLONG Token, ULONG Microvolts);
    VOID (NTAPI *Leave)(PVOID Context, ULONGLONG Token, BOOLEAN Quarantine);
    NTSTATUS (NTAPI *Release)(PVOID Context, ULONGLONG Token);
} MTK_VCODEC_POWER_INTERFACE;
```

Rules, as for MFG: one exclusive lease; Read32 and Write32 only between
Enter and Leave on the same thread, one access each, dword-aligned
offsets below 0x1000; Enter serialises with the other leases on the same
hardware gate (INFRACFG_AO bus protection and the SPM registers are
shared); Leave with Quarantine poisons only this lease. The client owns
the VDEC and VENC sequences (PWR_CON bits, bus protection bits 24 to 27,
the TOPCKGEN muxes 43 and 44); the provider owns the parent domain and
Vcore because other clients share them. The provider's policy may limit
Write32 to the VDEC and VENC PWR_CON words, the bus protection set and
clear words with bits 24 to 27, and the two mux registers.

## 8. The encoder MFT

Windows has no inbox route from Media Foundation to a vendor encoder
except a hardware MFT, so the encoder is one (H.264 and HEVC), registered
under `MFT_CATEGORY_VIDEO_ENCODER` with `MFT_ENUM_FLAG_HARDWARE`:

- asynchronous MFT (`MF_TRANSFORM_ASYNC`), D3D11-aware
  (`MF_SA_D3D11_AWARE`); input NV12 textures from the app's device,
  output H.264 or HEVC Annex B samples;
- `ICodecAPI`: rate control (CBR, VBR, quality), mean and peak bitrate,
  GOP size, B frames off, profile and level, low latency, force key
  frame; the values map to the encoder's `venc_set_param` messages
  (`AP_IPIMSG_ENC_SET_PARAM`), the frames to `AP_IPIMSG_ENC_ENCODE`;
- the MFT talks to mtkvcu through maliwddm escapes, as the decoder does;
  the input texture's pages are mapped on larb7;
- it is listed only after decode works, and only the profiles that pass
  on the tablet are offered (H.264 Baseline, Main, High; HEVC Main).

## 9. Only the tablet can show

- The daemon's register programming against the real VDEC and VENC: the
  VM gives it zeroed memory for the register windows, so it starts and
  answers queries but never decodes.
- Power: that the VDEC and VENC sequences come up under SPM0's lease and
  the parent domain stays on for the display.
- The IOMMU: whether the firmware leaves it on for the display, and that
  enabling the video ports does not disturb scanout.
- The eFuse words the decoder reads, and whether NV12 output is written
  by the decoder or needs the MM21 pass.
- Every profile's output against software decode, and the encoder's
  output in a player.

## 10. Open questions

- The eFuse words: the decoder reads `atag,devinfo`; the values come
  from the tablet's own device tree (no device access is planned for
  this). Until then it limits itself to 720p.
- The GUIDs of the SPM0 codec lease, and whether SPM0 can own the Vcore
  floor (DVFSRC) on Windows; this is the WoA session's call.
- Whether the multimedia IOMMU is on when Windows starts; if it is, the
  display owns its table and the video side needs a domain in it.
- Secure video (Widevine L1 on Windows) is out of scope: the stock
  secure path (`svp-mtee`) runs in the TEE.
