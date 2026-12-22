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
| mtkvcu.sys | Service IPI, shared memory, codec sessions and power, the stock DMA routes, interrupt waits and nonsecure GCE. The Windows decoder escape stages access units, follows firmware buffer ownership and copies completed planes. On the tablet it starts at every boot; the service has not attached there yet, so no message, codec power-up or decode has run. |
| The multimedia IOMMU and the display's IOMMU lease (mtkvcu, section 3) | on the tablet mtkvcu takes the IOMMU at every start and leaves the display's ports in bypass; the lease, any translation, faults and the restore after sleep have only run against a model of the IOMMU and larbs |
| The eFuse words for the stock decoder (section 6) | on the tablet the firmware's `DVIN` gives mtkvcu LK's 884 bytes, which it keeps for vcuhost and takes the decoder's limits from |
| DXVA decode | Mesa routes H.264 and HEVC Main to the MediaTek escape and uploads linear NV12 or converted MM21 into the DXVA texture. VP9 and 10-bit DXVA output remain pending. The Windows tablet path still requires the stock service to complete its first decode. |
| H.264/HEVC encoder MFT | mtkvcu's encoder messages (`drivers/mtkvcu/venc_core.c`) written and tested on the host against a made-up H.264 encoder; the MFT designed below, not written |
| ACPI device for the codec | VCU0 in Silicium-ACPI as in section 6; on the tablet all its memory ranges and interrupts arrive |
| SPM0 interface for codec power | The clock-aware lease provides MAINPLL readback and gated VDEC and VENC mux selection. MtkSpm 0.1.2.5 adds the scoped GCE and timer clock hold alongside the DVFSRC vote. mtkvcu gets the lease on the tablet; it has not powered a codec there. |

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
forms), NV12 and YV12. The limits depend on the eFuse words:

| Format | With the tablet's word 3 | Without the words |
|---|---|---|
| H.264, VP9 | 2560x1440 | 1920x1088 |
| HEVC | 4096x2176 | 4096x2176 |
| VP8 | 2048x1088 | 2048x1088 |
| MPEG-2, MPEG-4 | 2048x1088 | 1920x1088 |
| H.263 | 1408x1152 | 1408x1152 |

Android offers H.264, HEVC and VP9 up to 2560x1440, either way up
(`media_codecs_c2.xml`, `can-swap-width-height`), and so does mtkvcu
(`mtk_vdec_fits`): the stock daemon gives the layout of a 1440x2560
sequence of each, and refuses H.264 and VP9 at 1456x2576.
The encoder takes NV12, NV21, I420 and YV12 (in one plane or several),
24-bit and 32-bit RGB, and writes H.264, HEVC, HEIF, MPEG-4 and H.263;
it gives sizes only for H.264 (Baseline, Main and High up to level 5.0)
and HEVC (Main up to 5.0), 128x128 to 2560x1440, and HEVC only when it
has the eFuse words.
The decoder and encoder read `/proc/device-tree/chosen/atag,devinfo`
(eFuse words the bootloader copies there) for their limits; on the
tablet the service gives them the same words (section 6, "The eFuse
words").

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
  only SYSTEM may open and only one service at a time; each ioctl of the contract
  (`vcodec/include/vcu_uapi.h`) becomes a DeviceIoControl with the same
  structure. The driver shares the service's working memory and maps
  approved DMA buffers. The kernel owns the codec clock-gate pages.
- **Decode requests** come from the UMD as escapes to maliwddm, which
  passes them to mtkvcu through a kernel interface (the C2 path of
  [CHROMIUM-VIDEO.md](CHROMIUM-VIDEO.md)), so no player process opens a
  codec device, Edge's sandboxed GPU process included. mtkvcu turns them into the IPI
  messages the kernel's vdec driver sends (`AP_IPIMSG_DEC_INIT`,
  `AP_IPIMSG_DEC_START`, `AP_IPIMSG_DEC_DEINIT` and the parameter
  messages). The escape is the VDPU383 path's `MW_ESCAPE_VDEC_CALL`
  with the MT6789's calls (`video/mtk/mtk_vdec_kmd.h`); maliwddm makes
  them in a decode session of mtkvcu, a kernel-mode open of its decode
  interface that a process cannot make. OPEN negotiates INIT and requires
  a valid VSI. SUBMIT sends an access unit, STATUS reports the current
  layout and oldest display entry, COPY returns its two raw planes, and
  RESET flushes or drains. File or service cleanup ends the session and
  releases its power references.
- **Encoder sessions** use a kernel-mode open of the `venc` interface
  defined in `video/mtk/mtk_venc_kmd.h`. OPEN exchanges INIT and validates
  the VSI. File or service cleanup releases any core-0 power hold.
  An encoder MFT and frame submission are still needed.
- **The stock files** are never in this repository; the install kit runs
  `tools/stock-vcodec/stock-vcodec.py` on the official package and
  installs its output with the service.

### DXVA on a bitstream decoder

The stock decoder parses the bitstream itself (it is the "stateful"
kind): it wants Annex B data with parameter sets, not the parsed fields
DXVA hands over. The backend therefore:

1. rebuilds the parameter sets from the picture parameters and
   quantisation matrices (H.264 SPS and PPS from `DXVA_PicParams_H264`
   and `DXVA_Qmatrix_H264`; HEVC VPS, SPS, PPS; VP8 uncompressed headers;
   MPEG-2 sequence and picture headers; MPEG-4 VOL; H.263 picture
   header), sends them when they change, and then the slice data as it
   came (`ConfigBitstreamRaw` 2 for H.264, start codes present); a VP9
   frame comes whole, uncompressed header first, and goes as it came
   once checked against the picture parameters;
2. gives the decoder the application's output texture for
   `CurrPic` as the frame buffer of `AP_IPIMSG_DEC_START`. The decoder
   keeps its references by address; DXVA keeps the same pictures alive as
   references, so the two agree as long as the rebuilt headers decode to
   the same reference lists, which is what the host tests check;
3. ignores the decoder's display queue (DXVA does its own output order)
   and only uses its free list to know when a texture is no longer read,
   never decoding into a texture the decoder still has (the stock driver
   never hands the decoder a buffer it has not given back).

The last needs one more step for HEVC. H.264 marks references at the end
of each picture, so after a picture the decoder has exactly the next
one's references and the application never reuses a surface it has.
HEVC drops the frames a picture's reference picture set leaves out when
that picture starts, so after a picture the decoder still has the frames
the next one drops, and an application that frees surfaces in the
spec's order (C.5.2.2) decodes the next picture into one of them. That
picture goes into one of 16 spare frame buffers of the backend's own (one
per DPB picture) and is copied into its surface once the decoder gives
the surface's buffer back, which it does while decoding that very
picture, before the application can read it. The decoder then refers to
the spare for that picture and DXVA to the surface, with the same
pixels; the spare is free again when the decoder gives it back. Every
HEVC test stream sends some of its pictures this way.

`video/mtk/mtk_vdec.c` is that part for H.264, HEVC and VP9: the access unit
of a DXVA picture, its surface and its references' surfaces, and
(`mtk_vdec_frames.h`) which frame buffers the decoder still has, the
spare a picture goes into and the copies due.

For H.264 (`video/mtk/h264_ps.h`, which lists every choice):

- the SPS has id 0 and the PPS the id the slice headers name; every
  value the slices' decoding depends on is DXVA's;
- what DXVA does not carry is chosen so that it changes nothing: High
  profile (High 10, 4:2:2 or 4:4:4 Predictive when the format needs
  it), the smallest level that holds the picture and its references
  (3.1 or more when DXVA says the stream's level is), frame_num gaps
  allowed (the application's parser has handled them), the cropping of
  the decoder's sample size, and VUI asking for no reordering, so the
  decoder holds no picture for display order;
- the scaling lists in force go in the PPS when any is not flat;
- `pic_order_cnt_type` 1 (DXVA lacks its offsets) and slice groups are
  refused; field pictures keep the MBAFF flag of the last frame;
- the sets go to the decoder before a picture's slices only when they
  change.

For HEVC (`video/mtk/hevc_ps.h`, which lists every choice):

- the VPS, SPS and PPS have id 0, and every slice segment header is
  written again, naming PPS 0; every value the slices' decoding depends
  on is DXVA's;
- what DXVA does not carry is chosen so that it changes nothing: Main
  (Main 10 when a bit depth is above 8), Main tier, the smallest level
  of table A.8 that holds the picture, its DPB and its tiles; seven
  sub-layers without temporal nesting, so any temporal id the slices
  carry is valid; no reordering and no latency, so the decoder holds no
  picture for display order; the cropping of the decoder's sample size;
- the SPS has no reference picture sets: each slice header carries its
  own, written from DXVA's references and current lists (short-term
  pictures by their distance, used when in `RefPicSetStCurrBefore` or
  `RefPicSetStCurrAfter`; long-term pictures by their whole picture order
  count where the coded MSB cycles allow it, by their LSBs when those
  alone find them, refused otherwise); the rest of each header is copied
  bit for bit, and the slice data as it came;
- the scaling lists in force go in the PPS, coded explicitly;
- only 4:2:0 at 8 or 10 bits is taken;
- the sets go to the decoder before a picture's slices only when they
  change, all three when the SPS does.

For VP9 (`video/mtk/vp9_frame.h`, which lists every field):

- DXVA's bitstream buffer holds the whole frame, uncompressed header
  first, and the picture parameters are that header's values, so nothing
  is rebuilt: the frame goes to the decoder as it came;
- it is checked first: the frame marker and sync code; profile, frame
  type, `show_frame` and error resilience; for key and intra-only frames
  the bit depth, subsampling and size; for inter frames that
  `frame_refs` are the slots the frame names (with their sign bias), the
  size from the reference it names or as coded, high precision motion
  vectors, the interpolation filter and the frame context; for every
  frame the context refresh and parallel mode, and that both headers
  lie inside the frame. The backend follows the decoder's frames by
  DXVA's surfaces, so a frame whose reference slots are not the
  surfaces DXVA names is refused;
- the fields a key or intra-only frame does not code (or resets anyway)
  are not compared, since hosts leave other values there;
- `show_existing_frame` is refused (there is nothing to decode, and
  DXVA hosts never send one), and so is a superframe of more than one
  frame (DXVA hosts split superframes, so a hidden frame comes alone);
- the decoder keeps a frame while a reference slot holds it, which DXVA's
  `ref_frame_map` lists, so the next frame's references are exactly the
  frames it holds, as for H.264.

Profiles are offered only for codecs that pass on the tablet, in the
order H.264, HEVC Main, VP9 profile 0, VP8, MPEG-2, MPEG-4 Part 2, H.263.
HEVC Main 10 and VP9 profile 2 come with P010 output.

### The decoder's messages (`drivers/mtkvcu/vdec_core.c`)

mtkvcu speaks to the daemon as the stock kernel's `vdec_vcu_if.c` and
`vdec_common_if.c` do, with the message and VSI layouts of the 6.12 GPL
headers in `vcodec/include/vcu_uapi.h` (sizes and offsets checked at
compile time):

- an instance is opened with `AP_IPIMSG_DEC_INIT`, its id (never 0) as
  `ap_inst_addr`; the answer names the instance's VSI, a structure in
  the shared memory both sides read and write, and every index and count
  mtkvcu reads from it is checked first;
- the first `AP_IPIMSG_DEC_START` has no frame buffer: the decoder reads
  the sequence header and answers `VDEC_RES_CHANGE` with the picture
  and buffer sizes and the DPB size; each later one names the bitstream
  buffer and the frame buffer (both by IO address) in the VSI;
- while it decodes, the daemon asks on the same IPI id, and mtkvcu
  answers in the message: the codec check (the instance's codec, no
  secure path), the core's lock and unlock (power for one picture, or
  kept between pictures), the wait for its interrupt (one second), a
  frame buffer when it takes them by request, and the frames it put on
  the display and free lists;
- the first START word is the bytes used and the second word is the
  allocation capacity, as in MediaTek's `vdec_common_if.c`. When the
  reply requires replay, reuse the same bitstream index and DMA backing.
- free-bitstream and free-frame lists return ownership;
- a message the daemon does not acknowledge within 5 s
  (`IPI_TIMEOUT_MS`) ends the daemon, as in the stock kernel
  (`vcu_ipi_send`, `mtk_vcu.c:652`): a late acknowledgement could match
  another message. Windows starts the service again (section 4). The
  buffers of a picture it left behind stay mapped until the decoder's
  power is off. Then they are freed, and only then can the next service
  open mtkvcu;
- `AP_IPIMSG_DEC_RESET` flushes (both queues) or drains, and
  `AP_IPIMSG_DEC_DEINIT` closes; closing waits for the daemon's requests
  still being answered, and the instance table is never held across a
  wait for the hardware.

### Surfaces

For the decoder escape, mtkvcu allocates and maps its own bitstream and
frame pages. Caller addresses are used for CPU copies in the process
that opened the session. SUBMIT first takes an access unit with
`MTK_VDEC_NO_FRAME` to read the sequence header. A reply with
`ReplayInput` asks the caller to submit again with a frame ID and zero
data address and length. A later resolution change uses RESET(DRAIN)
before replaying into the new layout.

The display list supplies the output order. A frame stays unavailable
for reuse until its display entries have been copied and the firmware
has released it. STATUS describes the next display entry so the UMD
can size each plane even across a sequence change. COPY returns the
layout used for that frame, including the raw fourcc and crop.

The MT6789 adapter flag selects the MediaTek path in Mesa's D3D11 video
DDI. A capability call checks the VCU service and codec admission.
Each H.264 or HEVC Main decoder uses a separate KMT device and codec
file. At EndFrame the UMD assembles the access unit, handles header
and resolution replay, and uploads the completed coded picture
through the existing NV12 texture path. MM21 conversion copies
16-byte tile rows, with 32 rows per luma tile and 16 per chroma tile.
Playback uses the coded origin so the application can apply its crop.
The UMD advertises the synchronous NV12 profiles covered by this
path. Surface lifetime for hidden VP9 references and 10-bit texture
output need further work.

## 3. The shared multimedia infrastructure

The multimedia IOMMU (`iommu@14016000`), SMI common, the larbs and GCE
are used by the codecs and by the display. mtkvcu owns them and leases
the display what it needs. SPM0 confirms and holds the DISP parent for
the IOMMU, SMI common and larbs 0 and 1. The display lease can operate
before the codec service starts.

### The IOMMU when Windows starts

From the stock LK and Mu-Silicium sources:

- LK never writes the IOMMU (0x14016000 to 0x1401AFFF). Its display
  setup clears `F_MMU_EN` (bit 0 of `SMI_LARB_NONSEC_CON`, 0x380 + 4 x
  port) on ports 0 to 4 of larb0 and larb1, so every display port,
  OVL's included, bypasses it.
- Mu-Silicium writes no IOMMU, SMI or larb register. Its display handoff
  (`MtkDisplayAcquireLkHandoff`) requires OVL's ports to bypass, DISP
  powered, and these MMSYS clocks ungated (`CG_CON0` 0x14000100):
  APB, RDMA, SMI_INFRA, SMI_COMMON, DSI0, SMI_GALS and SMI_IOMMU.
- maliwddm only reads `CG_CON0`; nothing on Windows gates those clocks.

So when Windows starts the IOMMU is expected to be unprogrammed (or to
hold a table nothing uses) with its clock on, and the display reads
physical addresses. mtkvcu checks this before it writes anything:

- **Case A, the expected one.** No table in use: the page table base is
  0, or no OVL port has `F_MMU_EN` set. mtkvcu takes the IOMMU (below)
  and publishes the lease.
- **Case B.** A table in use: a nonzero page table base and at least one
  OVL port translating. mtkvcu does not replace that table, does not
  write into it (its layout and owner are unknown), and publishes no
  lease; the display then stays on its CPU copy. The record says so
  (`VCU_IOMMU` event 3) with the base and the ports, which is what a
  design for adding a domain to a running table would start from.

The check reads only: the page table base, control, the interrupt
controls, `FAULT_ST1` and the four OVL ports, all recorded (`VCU_IOMMU`
events 0 and 1) before any write.

The tablet is case A at every start recorded so far: the base register
reads 0x4 (no table address), control 0x1000, the interrupts are off and
the four OVL ports bypass.

### Taking the IOMMU (`drivers/mtkvcu/mmu_core.c`)

As MediaTek's `mtk_iommu.c` does for the MT6789 (`mt6789_data`) with
the page table of `io-pgtable-arm-v7s.c` under the MediaTek quirks:

- one table shared by every domain, ARMv7 short descriptors with the
  MediaTek bits for physical addresses up to 35 bits and 34-bit IO
  addresses: a 64 KiB first level and 1 KiB second levels;
- the tables occupy one physically contiguous, write-combined block
  below 4 GiB, matching the stock MT6789 table configuration. It holds
  the first level, 960 second levels and the fault protection page.
  Leaf entries can resolve physical DMA pages up to 35 bits.
  A barrier makes table writes visible to the walker.
- bank 0 only (0x14016000, the IOMMU's own page; the stock tree's
  bank1 to bank4 nodes are 0x14017000 to 0x1401A000); the secure banks
  are the TEE's. Domains as
  on Android: the display's IO addresses 0 to 4 GiB (bank 0), the
  codecs' 4 to 8 GiB (bank 1 through the larb's `BANK_SEL`);
- the IOMMU's interrupt (GSIV 335) records translation faults and
  clears them. The rest of the stock handler, everything out of the TLB,
  follows at `PASSIVE_LEVEL` under the table's mutex: a range
  invalidation the display is waiting for must not be interleaved with
  another.
- as in `mtk_iommu_isr_record`, a second interrupt within a second turns
  the interrupts off for 10 s. A port that faults on every access would
  otherwise hold a CPU in the handler of a level interrupt. The faults of
  those 10 s go uncounted.
- a translation fault in the codecs' domain gives no codec DMA until both
  codecs are off. Then everything leaves the TLB and the next picture may
  start. An invalidation that never completed ends codec DMA and changes
  to the codecs' tables until the IOMMU is given back.
- the table base is read back after it is written; if it does not hold the
  table's address, the IOMMU is given back and the start fails.
- the IOMMU loses its registers with DISP's power. mtkvcu reads the table
  base at every D0 entry after the first. If it still holds the table, only
  the interrupts are turned on again, as the display may be translating.
  If not, the registers, the table base and the leased ports are written
  again and the TLB invalidated.

### The display's lease

`drivers/common/MtkMmIommuInterface.h` is the interface, written to the
contract in docs/MT6789-DISPLAY.md ("The IOMMU lease"):

- discovery through `GUID_DEVINTERFACE_MTK_MM_IOMMU` (reference string
  `iommu`, kernel-mode opens only, which are not the codec service) and
  `IRP_MN_QUERY_INTERFACE` for `GUID_MTK_MM_IOMMU_DISPLAY_INTERFACE_V1`;
- `Acquire` enters the framebuffer at its own address, invalidates it,
  and reserves a 128 MiB window at the first 256 MiB boundary from
  0x10000000 that is clear of it, with its second levels attached, so
  `Map` never allocates;
- `Map`, `Unmap` and `Invalidate` under mtkvcu's own mutex; `Ports`
  and `Faults` take no lock (register writes and counters);
- either driver may be back in D0 first after a sleep, so `Ports` does not
  let OVL translate without a table: at `APC_LEVEL` or below it puts the
  table back first, above that it fails and changes nothing;
- `Release` sets the ports back to bypass, then takes the window's and
  the framebuffer's entries out and invalidates them;
- while the interface is referenced mtkvcu refuses to be stopped or
  removed. A shutdown cannot be refused and also ends in D3 for good, with
  OVL still reading its window: while the lease is held the table and the
  ports then stay as they are.

`tests/mtkvcu-host` runs `mmu_core.c` against a model of the IOMMU
(registers, invalidation and its completion, a TLB, the table walker)
and of the larbs: the encodings, the boot check, taking, each call of
the lease, a stalled invalidation, faults, power restore, release, every
framebuffer placement the window must avoid, and a random run of
mapping, unmapping, invalidating and port switching that compares every
translation with the entries the display was given.

### DISP ownership

MtkSpm publishes a codec power interface. Its exclusive token is independent
of the display IOMMU lease. ParentGet checks both SPM status words and the
DISP control word before the initial MMIO snapshot and on each return to D0.
Only older records carry the assumed-power bit. The display continues to own
its domain. The codec must never cycle DISP under a live screen.

SMI common (0x14002000) carries the display's and the codecs' memory
traffic. The stock kernel sets it up each time it resumes
(`mtk_smi_common_resume` in `mtk-smi.c`, with the tables
`mtk_smi_common_mt6789_bwl` and `_misc`); nothing on Windows does. mtkvcu
only records what the firmware left (`VCU_IOMMU` event 9), as the registers
are the live display's.

The service allocates a private buffer, and the kernel pins it and chooses
a bank 1 IO address in a 256 MiB window. A separate 512 MiB window holds the
decoder escape's kernel-owned buffers. A failed invalidation retains the
pinned pages until the IOMMU detaches its table.

What the stock daemon asks for per decoder, up to its first picture:

| Format | 1920x1080 | 2560x1440 | Buffers |
|---|---|---|---|
| H.264 | 20 MiB | 28 MiB | 27 |
| HEVC | 11 MiB | 19 MiB | 24 |
| VP9 | 0.6 MiB | 1.1 MiB | 7 |

When a request is refused, the daemon fails that decoder's sequence header
and goes on with the others.

The effective MT6789 DT puts VDEC and VDEC_FMT on larb4 ports 0 through 13
and VENC on larb7 ports 0 through 12. After power and bus acknowledgments,
mtkvcu sets those ports' MMU_EN and BANK_SEL(1). It verifies each write and
preserves the other fields. It then writes what the stock driver writes when
the larb resumes, as the larb lost it with its power: how many requests each
port may have outstanding (`mtk_smi_larb_mt6789_bwl`), the command throttle
and the ports' bandwidth throttle.

The ports then translate until the codec's power is off. A codec can still
be at a picture when its power goes (its daemon died, or the tablet goes to
sleep), and in bypass its IO addresses would go out as physical ones. So
nothing sets a live port back to bypass, as nothing does in the stock driver
(`mtk_smi_larb_suspend`, `mtk-smi.c:4748`): the bus protection closes first
and the power takes the larb's settings. While the power is not verified
off, the power vote and the DMA table stay. Command queue execution and
frame submission are separate requirements for hardware video.

## 4. Running the stock daemon on Windows (`vcodec/host`)

vcuhost is an ELF loader and a set of bionic functions, built with no C
library for AArch64 Linux and Windows ARM64:

- the loader maps, relocates (RELR, Android's packed RELA, GNU and SysV
  hashes) and links the daemon and its libraries, keeps RELRO, and runs
  constructors; `dlopen` of `/vendor/lib/lib*.ca7.so` maps to the 64-bit
  library of the same name;
- the bionic functions the stock files import, with bionic's pthread,
  mutex, condition and semaphore layouts. Variadic imports go through
  trampolines that build an AAPCS64 `va_list` because Windows passes
  variadic floating point arguments in integer registers.
- the pinned extraction includes the original `libmtk_drvb.so`. The
  loader resolves the codec memory validation imports to that library.
  The host provides `vfprintf` and maps the LP64 Bionic `__sF` entries to
  the individual standard streams. Both are exercised by the fake codec
  fixture with ordinary text output.
- the stock code reads its stack guard at TPIDR_EL0 + 0x28 (bionic's
  slot 5) and x18 is never used by it, so the host owns TPIDR_EL0 on
  every thread it starts; Windows keeps that register per thread
  (`--tpidr-test`);
- `/proc/self/maps` lists the loaded objects as bionic maps them; the
  daemon reads it to find its library's data and maps the shared memory
  over it;
- `/proc/device-tree/chosen/atag,devinfo` is LK's devinfo as VCU0's
  `DVIN` gave it (section 6), and is not there when there is none. At its
  first picture the stock library has `libmtk_drvb.so` check all 884 bytes,
  and ends its own process when they are not LK's (`[DRVB]` lines in the
  log). Capability queries and INIT do not depend on that.

### Memory

- **Service buffers** (`VCU_MVA_ALLOCATION`, `VCU_PA_ALLOCATION`) are the
  service's own pages, write-combined as `mtk_vcu.c` maps them, and mtkvcu
  pins them. The stock files flush only what they asked for as cached, and
  the allocation does not say which that is. A load or store exclusive
  faults on such memory: the stock files have no load exclusive of their
  own, and their locks, which are vcuhost's code, lie in heap memory.
- **A picture's buffers** are mtkvcu's. The stock files map the bitstream
  by the IO address the message carries. vcuhost passes an address that is
  none of its own to mtkvcu (`IOCTL_MTKVCU_MAP`), which maps the whole
  buffer into the service once and takes the view back before it frees the
  pages or the service goes.
- **A page for GCE** is mapped by its plain physical address with no
  mapping type set, and freed with that address in `iova` as well.
- **Cache requests** name a range inside a buffer. mtkvcu does the whole
  buffer that holds it, as `mtk_vcodec_mem.c` does; `VCU_CACHE_FLUSH_ALL`
  has no payload.

### Automatic startup in Windows

Build the ARM64 host and stage the app for the existing Windows Setup app
path. The staging tool checks the pinned stock files before assembling
`MtkVcodec/MtkVcodec.exe` and its `stock/vendor` tree.

```sh
make -C vcodec/host vcuhost.exe
python3 tools/stock-vcodec/make-vcodec-app.py \
  --host vcodec/host/vcuhost.exe --stock /path/to/extracted-stock --out /path/to/Apps
```

Pass this `Apps` directory to Mu-Silicium's `Windows/Setup/make-kit.py
--apps` option with the matching VCU and display drivers. Setup copies
the app into Program Files and invokes `MtkVcodec.exe /register /quiet`
as SYSTEM. Registration configures the automatic LocalSystem service.
For an installed copy of the app, the same command can be run from an
elevated console.

The SCM entry is `MtkVcodec.exe --service --driver --root <stock-root>`.
Its running state means the host accepts service controls. It waits for
the PnP VCU interface and writes `mtkvcu transport attached` when it has
opened the driver. The decoder's own capability query still depends on
the driver and the real boot data. A stop interrupts the host wait, then
process exit releases the VCU file so mtkvcu runs its cleanup callback.
Registration also sets the service's failure action: when the process ends
without a stop, Windows starts it again after 5 s, as Android's init does
with the daemon (`v3avpud-64b.rc` has no `oneshot`). An open decoder is
lost then, and the application has to open a new one. The log of the run
that ended is kept beside the new one, as `vcuhost.log.old`.
The direct `--driver` console path is also available for diagnostics
under LocalSystem when the service is stopped.

### Tests

| Test | Where | What it shows |
|---|---|---|
| `tools/stock-vcodec/test-stock-vcodec.py` | CI (vcodec.yml) | the extractor on a package built from made-up files through every step: EROFS with LZ4, LP metadata, sparse image, archive; wrong hashes write nothing |
| `vcodec/tests/fakevpud/check.py` | CI, AArch64 Linux and Windows ARM64 runners | a made-up daemon built with clang's Android target and packed relocations runs on vcuhost; its library checks constructors, relocations, printf with doubles, a `va_list` made by Android code, scanf, threads, mutexes, conditions, once, semaphores and realloc from the Android side; its capability answers come back through the shared memory; it reads the devinfo file as the stock decoder does: LK's bytes arrive, and none, an empty buffer or bytes that are not LK's devinfo leave no file; with what `tests/mtkvdec-host` sends for each test stream (`make plans`), mtkvcu's decoder messages (`vdec_core.c`) drive a made-up H.264, HEVC and VP9 decoder (the repository's parsers) in the daemon: each frame holds the picture and the very bytes sent, every picture is on the display list after its decode but hidden VP9 frames, the frames the decoder holds are exactly the next picture's DXVA references (VP9's reference slots; for HEVC they hold those and are among the current picture's and itself), HEVC pictures into a surface the decoder still has go into spare frame buffers and are copied into their surfaces during the same decode, a flush gives every frame back; references the decoder does not hold, a surface it holds (for HEVC, one of the picture's own references), an instance of another codec (also HEVC and VP9 plans on an H.264 instance) and broken plans fail; mtkvcu's encoder messages (`venc_core.c`, driven by `vcuhost --encode`) drive a made-up H.264 encoder (key frames of PCM macroblocks, skipped P frames, an SEI with what it read), synchronous and asynchronous: every frame comes back once and in order, encoded from its own pixels with the configuration it was sent with through forced key frames and changes of bitrate, frame rate, period and QP, an asynchronous encoder's key frames come back in two bitstream buffers, one of them asked for, and both give the same stream; free list entries for buffers mtkvcu did not give are not taken; an unknown profile, a codec the encoder refuses and a bitstream buffer too small fail; on Linux FFmpeg decodes each stream to the pictures sent and reads its profile, level, size and colour description |
| `vcodec/tests/winpe/winpe-check.py` | locally (the disk holds the stock files) | the stock daemon in WinPE from the Windows 11 ARM64 ISO under QEMU. It checks TPIDR_EL0, strict loading, constructors, capability queries and codec instance handshakes. The optional SCM controller starts and stops the service twice while the guest has no VCU device; then the app is registered as Setup does it, its process is ended, and it runs again after 5 s with the first log kept, while a stop holds. |
| `tests/mtkvcu-host` | CI (vcodec.yml), GCC with AddressSanitizer and UBSan, and Clang | mtkvcu's IOMMU part against a model of the IOMMU and larbs (section 3); the checks on `DVIN`'s answer (`vcu_devinfo.h`) that mtkvcu and vcuhost share; vcuhost's `IOCTL_MTKVCU_DEVINFO` client (`vcodec/host/vcu_driver.c`) against mtkvcu's keeping of `DVIN`'s answer and its answer to the ioctl, through `METHOD_BUFFERED`'s copies: LK's bytes and the most mtkvcu keeps arrive whole, none and bad answers give none, a handle that is not the service's and a buffer too small for the bytes are refused; vcuhost's buffers and mappings (`vcodec/host/vcu_device.c`) with the requests in the form the stock library makes them; codec power, interrupts, GCE packets and the register accesses (section 7); the record's names in the decoder (section 5) |

The parameter sets of section 2 are tested on the host
(`tests/mtkvdec-host`, CI in vcodec.yml) against the H.264 streams in
`tests/data` (baseline, main with CAVLC and cropping, high with B
pictures, scaling matrices with three slices and weighted prediction,
constrained intra with deblocking and chroma offsets, MBAFF) and the
HEVC ones (B pyramids, Main 10, the default scaling lists, three slices
with weighted prediction, three temporal layers, open GOPs with CRA and
RASL pictures, cropping with chroma offsets, transform skip, lossless
CUs and constrained intra) and the VP9 ones (hidden alternate reference
frames in superframes, error resilience, profile 2, segmentation,
lossless at an odd size); their recipes are in `video/README.md`:

- every picture, as the repository's H.264 and HEVC parsers give it to
  DXVA, has its sets (and for HEVC its slice headers) built from the
  DXVA values alone; the stream rebuilt from them and the original slice
  data, parsed again, must give the same DXVA picture parameters,
  references (for HEVC by picture order count), scaling lists, cropping
  and slices for every picture, and HEVC slice headers written again
  from the rebuilt stream's DXVA are the same bytes;
- the same with every value the slice headers do not depend on changed
  per picture (chroma offsets, initial QPs, constrained intra, scaling
  lists; for H.264 the level's side of 3.1 and direct 8x8 inference, for
  HEVC transform skip, sign hiding, strong intra smoothing, AMP,
  deblocking offsets, the merge level and the DPB size), so each is seen
  to reach the sets;
- FFmpeg decodes the original and the rebuilt stream to the same
  pictures;
- refusals, and no start code inside any set over every picture size
  (HEVC's escaped where their reserved bits need it); for HEVC,
  random sets with the tools no test stream has (tiles with and without
  uniform spacing, PCM, extra slice header bits, output flags, header
  extensions) read back to the same DXVA with an IDR slice, and slice
  headers with long-term pictures, which no test stream has either,
  read back to the same references or are refused when they cannot be
  coded;
- the access units are made by the backend's code (`mtk_vdec.c`), which
  refuses one too big for its buffer without losing the sets it owes the
  decoder, and `make plans` writes them for every test stream, with
  their surfaces and references, for the decode test of section 4;
- every VP9 frame, as the repository's VP9 parser gives it to DXVA (a
  frame at a time, superframes split), is taken and sent as it came; the
  frames sent, as an IVF stream, give the same DXVA, and FFmpeg decodes
  them to the same pictures as the original; with every value the check
  compares changed in turn, and the bytes it reads, each frame is
  refused, and changes to the values it leaves alone are taken;
- random VP9 headers of every kind of frame, with the kinds no test
  stream has (intra-only frames, profiles 1 and 3, RGB, render sizes,
  sizes from a reference, superframe indexes), are taken, and the same
  changes refused or taken by kind of frame as `vp9_frame.h` has it;
- maliwddm's check of the MT6789's escapes takes the decode calls with
  their sizes only, and none of the VDPU383's.

## 5. Records

mtkvcu keeps a record with the layout of [MT6789-RECORD.md](MT6789-RECORD.md) in its
own Device Parameters key (`ACPI\HANA67C8\<instance>`), writer `V`
(0x56), steps 0xE0 to 0xEF:

| Step | Name | V[0] | V[1] | V[2] | V[3] |
|---|---|---|---|---|---|
| 0xE0 | VCU_START | _CRS ranges found, a bit each in section 6's order | memory ranges | interrupts | ranges at no known address |
| 0xE1 | VCU_SPM_LEASE | interface version | DISP parent held | | |
| 0xE2 | VCU_POWER | domain (1 VDEC, 2 VENC) | 1 on, 0 off | PWR_CON after | bus protection status after |
| 0xE3 | VCU_LARB | larb | ports enabled | MMU_EN of port 0 before | after |
| 0xE4 | VCU_IOMMU | event, below; bit 8: DISP taken to be on (section 3) | | | |
| 0xE5 | VCU_SERVICE | service process id | 1 attached, 0 gone | messages sent | timeouts |
| 0xE6 | VCU_HELLO | firmware version, first 4 bytes | decoder capability | encoder capability | hellos since start |
| 0xE7 | VCU_IPI_TIMEOUT | IPI id | message id | instance | ms waited |
| 0xE8 | VCU_IRQ | 1 VDEC, 2 VENC | sampled status | wait or interrupt failure | |
| 0xE9 | VCU_MAP | IO address of the picture's buffer the service maps, low | length | mappings so far; recorded for the first 8 and every 64th | |
| 0xEA | VCU_LEASE | 1 display lease acquired, 2 released | acquired: window base; released: maps, unmaps << 16 | acquired: framebuffer address, low; released: invalidations, timeouts << 16 | acquired: framebuffer bytes; released: faults, port switches << 16 |
| 0xEB | VCU_DEVINFO | 0 none (no `DVIN`, or an empty buffer), 1 served, 2 `DVIN` failed or not LK's devinfo; the status is the evaluation's | bytes served | the count (word 0) | word 3, the codec's eFuse word |
| 0xEC | VCU_DECODE | 1 for OPEN, recorded for the first 8 requests and every 64th thereafter | codec (`enum mtk_codec_type`) | width, height << 16 | OPEN requests so far |
| | | 2 for the first register access of a service session that the policy refuses (section 7) | offset | 1 read, 2 write | value |
| 0xED | VCU_CODEC_POWER | failed action (0 get, 1 put, 2 drop instance, 3 drain) | 0 VDEC, 1 VENC (both on drain) | instance ID | retained Vcore request in µV |
| 0xEE | VCU_GCE | 0 VDEC, 1 VENC | GCE client index | flush order | error result |
| 0xEF | VCU_STOP | messages sent | timeouts | hellos | buffer cleanup result |

`VCU_IOMMU`'s events (V[0] bits 7 to 0) and their V[1] to V[3]:

| Event | When | V[1] | V[2] | V[3] |
|---|---|---|---|---|
| 0 | the IOMMU as found, before any write | page table base | control (0x110) | `INT_CONTROL0`, `INT_MAIN_CONTROL` << 16 |
| 1 | the OVL ports as found | larb0 port 1, port 2 << 16 | larb1 port 0, port 1 << 16 | `FAULT_ST1` |
| 2 | taken (status: whether the base holds the table) | page table base written | page table base read back; mtkvcu 1.0.93.0 and before wrote 0 here | second-level tables |
| 3 | a table in use, left alone, no lease (case B) | page table base | OVL ports translating, a bit each in event 1's order | |
| 4 | the table in place again after D3 | page table base read back | 0 at mtkvcu's own D0 entry, 1 earlier, for the display's `Ports` | times since the start that DISP's power had taken the table |
| 5 | given up at stop | faults | last `FAULT_ST1` | last fault address |
| 6 | no memory for the tables | bytes asked for | | |
| 7 | no GSIV 335 among the interrupts: not taken | interrupts | first vector | last vector |
| 8 | the interrupts turned off for 10 s (section 3); the first 8 times and every 64th | times so far | last `FAULT_ST1` | last fault address |
| 9 | SMI common as found, before the IOMMU is taken; the stock kernel's values are 0xB, 0x4F1, 0x4514 and 0xE100E10 | `SMI_L1LEN` (0x100), `SMI_DCM` (0x300) << 16 | `SMI_BUS_SEL` (0x220) | `SMI_M4U_TH` (0x234) |

`tools/mt6789-record.py` decodes it with these names, from the raw value,
a `reg export` of VCU0's key or an offline hive; `tools/device-round`
saves it as `vcu-record.bin` and `vcu-record.reg`.
`make -C tests/mtkvcu-host record` checks that every step and event
mtkvcu.c defines has its name there.

## 6. ACPI needs

One new device in the T70 Pro DSDT, after SPM0, and two more changes
for the eFuse words (below): `External (\_SB.DVIF, BuffObj)` at the top
of the DSDT and a `DVIN` method in GPU0. GPU0 keeps its ranges (none of
these overlap them). The memory ranges are in the order of `VCU_START`'s
bits. As built in Silicium-ACPI:

```
        // MT6789 video codec: VDEC, VENC, their larbs, the multimedia IOMMU,
        // SMI common and GCE. Driver mtkvcu (wddm-mali docs/MT6789-VIDEO.md).
        // Power and clocks come from SPM0's codec lease, so SPM0 starts first.
        Device (VCU0)
        {
            Name (_HID, "HANA67C8")
            Name (_UID, Zero)
            Name (_DEP, Package () { \_SB.SPM0 })
            Name (_STA, 0x0F)
            Name (_CCA, Zero)
            Name (_CRS, ResourceTemplate ()
            {
                Memory32Fixed (ReadWrite, 0x16000000, 0x40000) // VDEC (BASE, VLD, MC, MV, MISC, larb4, SYS)
                Memory32Fixed (ReadWrite, 0x16080000, 0x2000)  // VDEC_FMT RDMA/WDMA
                Memory32Fixed (ReadWrite, 0x17010000, 0x1000)  // larb7
                Memory32Fixed (ReadWrite, 0x17020000, 0x10000) // VENC_SYS
                Memory32Fixed (ReadWrite, 0x17820000, 0x20000) // VENC core
                Memory32Fixed (ReadWrite, 0x14002000, 0x1000)  // SMI common
                Memory32Fixed (ReadWrite, 0x14016000, 0x5000)  // MM IOMMU and its banks 1 to 4
                Memory32Fixed (ReadWrite, 0x10228000, 0x4000)  // GCE
                Memory32Fixed (ReadWrite, 0x14003000, 0x1000)  // larb0 (OVL0's ports)
                Memory32Fixed (ReadWrite, 0x14004000, 0x1000)  // larb1 (OVL0_2L's ports)
                Memory32Fixed (ReadWrite, 0x17000000, 0x1000)  // VENC clock gates
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 490 } // VDEC
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 374 } // VENC
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 267 } // GCE
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 335 } // MM IOMMU
            })
            // LK's eFuse words, or an empty buffer (section 6, below).
            Method (DVIN, 0, NotSerialized)
            {
                If (CondRefOf (\_SB.DVIF))
                {
                    Return (\_SB.DVIF)
                }
                Return (Buffer (Zero) {})
            }
        }
```

Checks against the stock device tree: the interrupts are level, active
high (`interrupts = <0 SPI 4 0>`), GSIV = SPI + 32. The 0x16000000 range
covers every VDEC register block and larb4 (0x1602E000); the daemon maps
the same 0x40000. The IOMMU range is the IOMMU's own page at 0x14016000
and the stock tree's bank1 to bank4 nodes at 0x14017000 to 0x1401A000.
The bank interrupts (GSIV 336 to 339) are deliberately not listed until a
driver handles bank faults.

Checked against GPU0's `_CRS` (the woa/gpu-acpi branch of
Silicium-ACPI): its memory ranges are 0x13000000, 0x13FBF000,
0x14000000 (MMSYS config, 0x1000), 0x14005000 (0x2000), 0x14007000,
0x14009000 (0x7000), 0x14013000 and 0x1100E000, its interrupts 428 to
430. It lists none of the IOMMU (0x14016000 to 0x1401AFFF), larb0, larb1,
SMI common or GSIV 335, and must not: they are VCU0's alone. The
display reaches them only through the lease (section 3).

The display's lease needs nothing else from ACPI: the MMSYS clocks of
the IOMMU and SMI (`CG_CON0`, in GPU0's MMSYS range) are left ungated by
the firmware and only read by maliwddm.

### The eFuse words (`atag,devinfo`)

**What the stock files read.** The bootloader copies eFuse words into
the device tree as `/chosen` `atag,devinfo`: a little-endian word count,
220 (0xDC), then 220 words, 884 bytes. Most words are eFuse shadow
registers of the block at 0x11C10000 (word 0 is 0x11C10020, word 3 is
0x11C10040); a few are LK's own (word 7 mixes 0x11C10050 with a cached
byte, word 10 is 0x56AB0004, word 29 is 0x11C107A0 or 0x11C107CC, word 30
the cached byte, word 49 is 0xEEEEEEEE, words 212 to 219 are 0).

- The decoder and the encoder (`libvcodecdrv_v3a.so`) read the first 404
  bytes and use word 3 (byte 16, eFuse 0x11C10040). Decoder: bits 7 and 6
  pick the size limit (00 and 01: 2560x1440; 10: 1920x1088; 11:
  2048x1088, with `vendor.mtk.vcodec.720p` at its default), bit 8 turns
  HEVC off, bit 10 VP9, bit 12 10-bit decoding. When the file cannot be
  read the decoder takes 1920x1088 and keeps HEVC, VP9 and 10-bit.
  Encoder: bits 8 and 13; its limit is 2560x1440 either way. mtkvcu
  takes what it tells the UMD about the decoder from the same bits
  (`vcu_devinfo_picture`). On the tablet word 3 is 0x40004000: 2560x1440,
  with HEVC, VP9 and 10-bit.
- `libmtk_drvb.so` checks all 884 bytes before the first picture
  (section 4).
- `libvcodec_oal.so` reads word 20 (byte 0x54, the chip code register at
  0x08000000), from `/sys/bus/platform/drivers/dev_info/dev_info` first.

**How Windows gets them: the firmware passes LK's own bytes.**
Mu-Silicium already keeps LK's boot device tree: `BootStatusDxe`
publishes a validated copy as the `gFdtTableGuid` configuration table
(and in the handoff page at 0x43F7F048, 0x43F7F050, 0x43F7F058), and
`MtkUsbPhyPlatform.c` (`ReadBootIntrCal`) already reads `atag,devinfo`
word 108 from it rather than the eFuse registers. The words come from
the same place on Windows as on Android, special words included, and
nothing on Windows reads the eFuse block.

The GPU's DVFS reads the same words. The stock gpufreq module takes its
segment from offset 0x78 of the `mediatek,devinfo` nvmem provider, and
that provider reads offset R as word R / 4 of `atag,devinfo`: the
segment is word 30, one of LK's special words (the low byte of eFuse
0x11C10050). Its AVS words are 66 to 68 (eFuse 0x11C105C0, 0x11C105C4,
0x11C105C8, plain copies in LK's table). Word 78 (the raw eFuse word at
0x11C10078) is not used. The details are in
[MT6789-POWER.md](MT6789-POWER.md) as the `mt6789-dvfs` branch has it
("What the firmware has to publish").
So the firmware publishes LK's bytes once, special words included, and
each device that needs them reads them through a method of its own.

The change for the WoA session (firmware and ACPI):

1. A small DXE driver (`DevinfoAcpiDxe` in Mu-Silicium) reads `/chosen`
   `atag,devinfo` from that copy at EndOfDxe (the order of the drivers
   in the FV does not make it run after `BootStatusDxe`), with the checks of `ReadBootIntrCal`
   (the copy is the one published, the property exists, its length is
   exactly 884 and its count is 220).
2. If they pass, it installs one SSDT through `EFI_ACPI_TABLE_PROTOCOL`,
   as `DriverDiskDxe` installs its own: the template below, built with
   iasl at firmware build time, with the 884 bytes copied over the
   buffer's contents and the checksum fixed. The contents are the run of
   884 fill bytes (0xA5) right after the buffer's size (`0B 74 03`, a
   word of 884); the template has to list them, as `Buffer (884) { }`
   with no data compiles to no data bytes. If any check fails it installs
   nothing.
3. In the DSDT, VCU0 and GPU0 each get `DVIN`, which returns the bytes,
   or an empty buffer when the firmware installed no SSDT.

```
DefinitionBlock ("", "SSDT", 2, "T70PRO", "T70DVINF", 1)
{
    // LK's /chosen atag,devinfo, byte for byte: count (220), then the
    // words, little-endian. The firmware copies them over the fill.
    Scope (\_SB)
    {
        Name (DVIF, Buffer (884)
        {
            /* 0000 */  0xA5, 0xA5, 0xA5, 0xA5, 0xA5, 0xA5, 0xA5, 0xA5, 0xA5, 0xA5, 0xA5, 0xA5, 0xA5, 0xA5, 0xA5, 0xA5,
            ...         (884 bytes of 0xA5 in all)
            /* 0370 */  0xA5, 0xA5, 0xA5, 0xA5
        })
    }
}
```

The DSDT declares `External (\_SB.DVIF, BuffObj)` once at its top, and
Device (VCU0) and Device (GPU0) each get the same method:

```asl
Method (DVIN, 0, NotSerialized)
{
    If (CondRefOf (\_SB.DVIF))
    {
        Return (\_SB.DVIF)
    }
    Return (Buffer (Zero) {})
}
```

On the Windows side, mtkvcu evaluates VCU0's `DVIN`
(`IOCTL_ACPI_EVAL_METHOD`) at each start, before it looks at the IOMMU,
and keeps the buffer when it is LK's devinfo: a count of at most
400 words (the stock nvmem provider's limit) and that many words
(`drivers/mtkvcu/vcu_devinfo.h`, shared with vcuhost and the host
tests). The codec service takes it with `IOCTL_MTKVCU_DEVINFO`, and
vcuhost serves it as `/proc/device-tree/chosen/atag,devinfo`
(`libvcodec_oal.so` falls back to it when the `dev_info` file is absent).
An empty or invalid `DVIN` result leaves the file absent. Capability
queries and the instance handshake can still complete, but no picture:
the stock library's check needs LK's own bytes, so decoding with the stock
files only works on the tablet. `VCU_DEVINFO` records the acquisition result
(section 5). `vcuhost --devinfo-driver` takes them from mtkvcu
that way, as the service will (as SYSTEM, while no other service holds
mtkvcu: the handle is the service's, and is closed again), so the stock
decoder sees the tablet's eFuse words and resolution class even before
vcuhost forwards `/dev/vcu` to mtkvcu; `vcuhost --devinfo FILE` serves a
file of the same bytes, which the host tests use. maliwddm
evaluates GPU0's `DVIN` once a start and takes word 30, the segment
(bytes 124 to 127 of the buffer); words 66 to 68 (bytes 268 to 279) are
there for AVS, which it does not apply.

Reading the eFuse block from mtkvcu instead would work (the eFuse
shadow registers are read-only, and NTC0 already lists parts of the
block for MtkThermal), but it gives other values than Android's for
LK's special words and moves the source of the values away from the
bootloader, so it is not done.

## 7. SPM0 codec lease

The VCU device acquires one SPM0 token. Enter and Leave hold the
provider's mutex for each hardware transition on the same PASSIVE_LEVEL
thread. The DISP hold covers both the IOMMU and the codec power islands.
The driver can query V1 for the display lease when the clock-aware V2
interface is unavailable. Codec power requires V2 and an initialized
DVFSRC owner. VENC also requires the clock-gate page in VCU0's resources.

VDEC selects the stock MAINPLL / 10 path and VENC the MAINPLL / 6 path.
The driver reads the PLL's current rate and votes for the lowest stock
OPP voltage covering the selected rate. The higher request wins if
both engines are powered. The provider permits a selector change while
its gate is closed. MAINPLL itself is shared and read-only.

MAINPLL / 10 is 218 MHz, the lowest of the stock decoder's operating
points (`throughput-min` of `vdec@16000000`). The stock kernel picks the
operating point from the picture size and the frame rate, 637 cycles for a
macroblock of H.264, HEVC or VP9 (`throughput-table`,
`vdvfs_vqos/vcodec_dvfs.c`): 156 MHz for 1920x1080 at 30 pictures a second,
275 MHz for 2560x1440 at 30, 312 MHz for 1920x1080 at 60. The last two run
at its 312 MHz point, which is a UNIVPLL output that the lease cannot read
back yet, so they would be late here. DXVA names no frame rate; for a player
that names none the stock kernel takes 30 above 1280x720
(`max-op-rate-table`), which makes 218 MHz its own choice up to 1920x1080.

After the Vcore request succeeds, the driver selects the top clock,
powers the island, opens its local gates, releases SRAM and clears the
two bus protections. Shutdown restores protection first and verifies
both power status words before lowering the vote. If shutdown cannot
be confirmed, the provider retains the vote and quarantines the token.

Codec IPI lock and power messages hold the corresponding instance's
references. File and daemon cleanup release those references. D0 exit
lets the decode in progress end (120 ms at most, as the stock kernel waits
before a sleep, `mtk_vcodec_dec_drv.c:396`), closes admissions and turns the
codecs off before releasing DISP.
The final D0 exit detaches the multimedia IOMMU table while DISP is held.
ReleaseHardware unmaps MMIO. If detachment could not be verified, it
retains the backing pages until restart. Firmware-owned running islands
are rejected. Host fixtures cover the power and DMA routing sequences
with software registers and an IOMMU page walker. The MediaTek UMD
dispatch and real hardware validation remain pending.

### Native codec interrupts

VDEC uses the level-high line GSIV 490 and VENC core 0 uses GSIV 374.
For an active codec lock, mtkvcu powers the island and verifies DMA routing
before it clears stale status and activates the line. The codec ISR runs
at passive level. A lightweight WDM interrupt activation lets the driver
reuse the connection for later locks while the device stays in D0.

VDEC checks the active bit, completion, CRC state and MCORE selector,
then acknowledges the primary VDEC_MISC status through the two stock
writes at 0x160250A4. The board's decoder resource list omits VDEC_SOC_GCON.
The driver rejects MCORE mode. VENC core 0 uses VENC_SYS and acknowledges
the known status bits at 0x17020060, in the order used by stock.

A generation tags each active owner. The codec wait messages use the
calling instance ID and consume only that owner's queued completions.
The decoder waits up to 1 second and the encoder up to 500 ms. Lock
release and D0 exit wake pending waiters, close admissions and fence off
register access before power-down. Timeouts and persistent unhandled
interrupts make the source inactive. A verified power-off clears the
interrupt fault for the next acquisition. The host suite exercises both the
register sequences and the Windows adapter against simulated interrupts.
Windows device-side IRQ delivery and first-frame setup still require
hardware validation.

The Windows transport is selected with --driver. It requires a SYSTEM
caller, opens a single active mtkvcu interface and uses a distinct overlapped
event per message. The alternate --fake mode is for the host models only.
The --check-session operation in that mode stops after INIT and DEINIT.

### VDEC CPU register accesses

The Windows service reserves an inaccessible marker for a VDEC register
window requested through the stock mmap interface. The ARM64 exception
handler recognizes the scalar 32-bit loads and stores used by the VDEC
HAL, those with a register offset included. It checks the instruction
against an executable vendor ELF segment
and checks the effective address against the marker. A typed
`IOCTL_MTKVCU_VDEC_REG32` carries a VDEC-relative word offset, operation
and value to mtkvcu. A query on the same interface verifies compatibility
when the service creates the marker.

mtkvcu maps the selected VDEC pages in kernel space from VCU0's translated
resources. The request must come from the service process that opened the
file. A transfer requires the active decoder hardware lock and verified
IOMMU route while the codec is powered. Transfers are serialized with
power-down and with command-queue admission.

`drivers/mtkvcu/vdec_mmio.h` is the policy, one list of pages for the CPU
and for GCE packets: the codec node's register resources and the pages at
0x16022000, 0x16024000 and 0x16029000, which the stock library uses
besides. Of VDEC_SYS only the two registers it writes are open, with the
value it writes. The CPU may not write the registers of the kernel's
completion and interrupt-acknowledgement protocol; HEVC may set the other
bits of the acknowledgement word. The larb and the gaps are closed. The
first access refused in a service session is recorded (`VCU_DECODE`
event 2).

Portable checks cover register-window negotiation, omitted pages, the
CPU word encodings and the device's admission checks. An ARM64 WinPE
fixture exercises load and store emulation through a model register
backend. Native stock playback with actual boot data and VDEC hardware
still requires verification.

### Nonsecure GCE packets

The service converts each Linux flush IOCTL into a flat snapshot for
mtkvcu and keeps the existing callback-wait IOCTL. The compiler emits
checked register reads and writes, polls, waits for the selected codec's
DT events and moves involving driver-owned scratch DMA addresses. The
driver supplies branch targets and final instructions. VDEC uses thread
7 and VENC's normal mailbox uses thread 12 or 23 on the board's GCE.

The firmware assigns GCE MMIO to VCU0. The Windows driver checks that
the codec's assigned channels are idle before touching their registers
or clearing their event tokens. It uses nonsecure jobs, leaves global
controller settings alone and holds both GCE clocks through SPM0.
One command buffer uses a logical address from the Windows DMA adapter.
The scheduler accepts a bounded queue and completes waits in submission
order per handle. It keeps the relevant DMA pins until the thread has
stopped and preserves the hardware references on an unconfirmed stop.

Scratch can use a DMA common-buffer mapping of the service's locked
page when the adapter supports it. The alternate common buffer copies
scratch data at the job boundaries. Concurrent CPU changes during a
job require the direct mapping. Completion uses thread status and the
execution cookie, with a passive timer for timeout and abort. The host
fixtures emulate the packet contents and thread registers.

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

### The encoder's messages (`drivers/mtkvcu/venc_core.c`)

mtkvcu speaks to the daemon as the stock kernel's `venc_vcu_if.c`,
`venc_common_if.c` and `mtk_enc_put_buf` do, with the encoder's message
and VSI layouts of the same GPL headers in `vcu_uapi.h` (sizes and
offsets checked at compile time):

- an instance is opened with `AP_IPIMSG_ENC_INIT`, its id (never 0) as
  `ap_inst_addr`; the answer names the VSI. The configuration is written
  into the VSI field by field and sent with `VENC_SET_PARAM_ENC`; the
  answer gives each input plane's size and whether the encoder is
  synchronous. Later changes (bitrate, frame rate, period, QP range,
  forced key frame) are single `AP_IPIMSG_ENC_SET_PARAM` messages with
  the value in the message, and take effect from the next frame sent;
- `AP_IPIMSG_ENC_ENCODE` sends the sequence header (a bitstream buffer
  alone), a frame (its planes and a bitstream buffer, by IO address in
  the VSI), or the end of the stream; finished bitstreams are only ever
  read off the VSI's free list, after the header, after each frame of a
  synchronous encoder, and when an asynchronous one says so
  (`VCU_IPIMSG_ENC_PUT_BUFFER`). An entry names its bitstream buffer and
  frame by address; one that names a buffer mtkvcu did not give, or more
  bytes than it holds, is not taken. A frame comes back with the entry
  marked as its last; a frame in several bitstream buffers comes back
  in that many entries;
- an asynchronous encoder may ask for another bitstream buffer
  (`VCU_IPIMSG_ENC_GET_BS_BUFFER`), at the end of the stream or for a
  frame larger than one; mtkvcu keeps one ready for it;
- while it encodes, the daemon asks for the core's power and the wait
  for its interrupt (500 ms) by core number, and checks the instance's
  codec; mtkvcu answers in the message;
- `AP_IPIMSG_ENC_DEINIT` closes, after the daemon's requests still being
  answered.

### Stock service probe in the host model

The host resolves all imports in the 16-file stock extraction and
runs QUERY_CAP and the H.264, HEVC and VP9 INIT/DEINIT pairs. The model
leaves the real boot data absent. With the original validation library
loaded, its first H.264 START reports vendor status 0x1004 before the
utility library's stack protection check terminates the host. The
native decoder query therefore leaves the profile mask empty when the
validated boot data has no words, and SUBMIT returns DEVICE_NOT_READY.
Made-up bytes of the right shape do not help: the check fails with status
0x1000 and the library ends the process. Actual frame execution needs a run
with the firmware's boot data and the VDEC register resources.

## 9. Only the tablet can show

- The daemon's register programming against the real VDEC and VENC: the
  VM gives it zeroed memory for the register windows, so it starts and
  answers queries but never decodes.
- Power: that the VDEC and VENC sequences come up under SPM0's lease and
  the parent domain stays on for the display.
- The IOMMU. Shown already: the firmware leaves no table in use, and
  taking the IOMMU with the display's ports in bypass leaves the picture
  alone. Still open: that the display's ports translate through the lease,
  any codec DMA, and that the table is in place again after a sleep
  (`VCU_IOMMU` event 4).
- That the stock library accepts the words of the firmware's `DVIN` (no
  `[DRVB]` line at the first picture), and whether NV12 output is written
  by the decoder or needs the MM21 pass.
- That the stock daemon's messages and VSI have the layout of the 6.12
  GPL headers `vcu_uapi.h` follows, and that it keeps references and
  gives frames back as the made-up decoder does: an HEVC frame the next
  picture's reference picture set drops comes back while that picture
  is decoded, so a spare's copy is never late; a VP9 frame no reference
  slot holds comes back after its decode (one kept longer for its
  motion vectors would send the next picture to a spare, as for HEVC).
  That it takes VP9 frames one at a time, a hidden frame alone, where
  Android gives it whole packets.
- That the stock encoder's messages and VSI have the layout of the same
  headers, which of its modes (synchronous or not) the MT6789's encoder
  runs in, which cores it asks for, and that it gives frames back on the
  free list as the made-up encoder does.
- Every profile's output against software decode, and the encoder's
  output in a player.

## 10. Open questions

- How to request and release a measured DVFSRC floor alongside other clients.
- The decoder above 218 MHz (section 7): SPM0's codec lease would have to
  let mtkvcu read UNIVPLL back, and DXVA does not say the frame rate, so
  the time a picture takes has to be measured first.
- Whether SMI common needs the stock kernel's settings (section 3). If the
  recorded values differ, the display's owner has to write them.
- Validate the original library's first START with the tablet's boot data,
  then verify register access and output on the tablet, including GCE
  and direct codec interrupts.
- Validate the Windows DXVA texture path with the shipping service and
  extend profile coverage to VP9 and 10-bit output.
- Secure video (Widevine L1 on Windows) is out of scope: the stock
  secure path (`svp-mtee`) runs in the TEE.
