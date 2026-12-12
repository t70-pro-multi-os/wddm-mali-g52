/* SPDX-License-Identifier: GPL-2.0 */
/*
 * The Mali MMU's two page-table formats, as arithmetic only (no WDK), so
 * the drivers and tests/mt6789-host share one copy.
 *
 * Both formats walk four levels of 9 bits over 4 KiB tables, 48 bits of
 * address, and a table entry is pa | 3 in both. They differ in the leaf
 * entry and in what the address space registers hold:
 *
 *   MKM_LPAE        the legacy Mali LPAE format (TRANSCFG 0), which the
 *                   RK3576's G52 runs: Linux io-pgtable ARM_MALI_LPAE.
 *   MKM_AARCH64_4K  the AArch64 4 KiB format, which MediaTek's G57 parts
 *                   need (Linux panfrost GPU_QUIRK_FORCE_AARCH64_PGTABLE,
 *                   io-pgtable ARM_64_LPAE_S1; Arm's kbase runs the MT6789
 *                   in the same mode).
 *
 * The values are those of Linux panfrost_mmu.c (mmu_cfg_init_mali_lpae,
 * mmu_cfg_init_aarch64_4k, mair_to_memattr) and io-pgtable-arm.c
 * (arm_lpae_prot_to_pte) for the mappings panfrost makes: read, write,
 * cached, optionally no-execute, on a GPU that is not coherent with the CPU.
 * The T70 Pro's own kbase (mali_kbase_mt6789, entry_set_ate) writes the
 * same access bits: 0x40 for read/write, 0xC0 for read-only, no-execute
 * at bit 54.
 */
#pragma once

typedef unsigned long long mkm_u64;
typedef unsigned int mkm_u32;

#define MKM_LPAE                0
#define MKM_AARCH64_4K          1

/* The output address field of both formats' entries, bits 47:12. */
#define MKM_PA_MASK             0x0000FFFFFFFFF000ULL
#define MKM_TABLE               0x3ULL

/* Mali LPAE leaf: block type (1) at the last level, ATTRINDX 1, read 0x40,
 * write 0x80, outer shareable; no access flag. XN is bit 54. */
#define MKM_LPAE_LEAF           0x2C5ULL
#define MKM_LPAE_WRITE          0x080ULL
#define MKM_LPAE_XN             (1ULL << 54)

/* AArch64 leaf: page type (3), ATTRINDX 1, AP[1] (bit 6, unprivileged; the
 * GPU has no privilege levels and kbase calls this bit "read/write"),
 * inner shareable, access flag, not global. AP[2] (bit 7) makes it read
 * only. No-execute is UXN and PXN, bits 54 and 53. */
#define MKM_A64_LEAF            0xF47ULL
#define MKM_A64_RDONLY          0x080ULL
#define MKM_A64_XN              (3ULL << 53)

static __inline mkm_u64 MkmTable(mkm_u64 Pa)
{
    return (Pa & MKM_PA_MASK) | MKM_TABLE;
}

static __inline mkm_u64 MkmLeaf(int Format, mkm_u64 Pa, int ReadOnly, int NoExec)
{
    mkm_u64 e = Pa & MKM_PA_MASK;

    if (Format == MKM_AARCH64_4K) {
        e |= MKM_A64_LEAF;
        if (ReadOnly)
            e |= MKM_A64_RDONLY;
        if (NoExec)
            e |= MKM_A64_XN;
    } else {
        e |= MKM_LPAE_LEAF;
        if (ReadOnly)
            e &= ~MKM_LPAE_WRITE;
        if (NoExec)
            e |= MKM_LPAE_XN;
    }
    return e;
}

/* What a walker of the format makes of a last-level entry: 0 not mapped,
 * otherwise bit 0 readable, bit 1 writable, bit 2 executable. */
static __inline int MkmLeafAccess(int Format, mkm_u64 E)
{
    if (Format == MKM_AARCH64_4K) {
        if ((E & 3) != 3 || !(E & (1ULL << 10)) || !(E & (1ULL << 6)))
            return 0;
        return 1 | ((E & MKM_A64_RDONLY) ? 0 : 2) | ((E & (1ULL << 54)) ? 0 : 4);
    }
    if ((E & 3) != 1 || !(E & 0x40))
        return 0;
    return 1 | ((E & MKM_LPAE_WRITE) ? 2 : 0) | ((E & MKM_LPAE_XN) ? 0 : 4);
}

/* panfrost_mmu.c mair_to_memattr: the CPU-style MAIR bytes io-pgtable
 * programs for stage 1, as the Mali's AS_MEMATTR bytes. */
static __inline mkm_u64 MkmMairToMemattr(mkm_u64 Mair, int Coherent)
{
    mkm_u64 memattr = 0;

    for (int i = 0; i < 8; i++) {
        unsigned in = (unsigned)(Mair >> (8 * i)) & 0xFF, out;
        unsigned outer = in >> 4, inner = in & 0xF;

        if (!(outer & 3) || !(outer & 4) || !(inner & 4)) {
            /* not write-back on both sides: non-cacheable */
            out = (1u << 6) | (0u << 4) | (3u << 2);
        } else {
            out = (2u << 6) | (3u << 2) | ((inner & 1) ? 1u : 0) | ((inner & 2) ? 2u : 0);
            out |= Coherent ? (1u << 4) : (0u << 4);
        }
        memattr |= (mkm_u64)out << (8 * i);
    }
    return memattr;
}

/* io-pgtable-arm.c's stage-1 MAIR: non-cacheable, write-back read/write
 * allocate, device, inner non-cacheable with outer write-back. */
#define MKM_A64_MAIR            0xF404FF44ULL

/* AS_MEMATTR. LPAE: the value Linux gives ARM_MALI_LPAE, whose ATTRINDX 1
 * is write-allocate. */
static __inline mkm_u64 MkmMemattr(int Format)
{
    return Format == MKM_AARCH64_4K ? MkmMairToMemattr(MKM_A64_MAIR, 0) : 0x00888D88ULL;
}

/* AS_TRANSTAB. LPAE carries the mode in the low bits: table (3) and
 * read-inner (4). AArch64 carries only the address. */
static __inline mkm_u64 MkmTranstab(int Format, mkm_u64 RootPa)
{
    return Format == MKM_AARCH64_4K ? (RootPa & MKM_PA_MASK) : ((RootPa & MKM_PA_MASK) | 0x7);
}

/* The input address size both formats are set up for: four levels from
 * the table AS_TRANSTAB names (an AArch64 walk starts at level 0 above 39
 * bits). The drivers' addresses end at 4 GiB; the G57 reports 48 VA bits
 * in MMU_FEATURES, as panfrost's ias. */
#define MKM_VA_BITS             48u

/* AS_TRANSCFG. AArch64: address mode 6 (AArch64 4 KiB), the input address
 * size as 55 - bits, page-table walks through write-back memory with
 * read-allocate. LPAE: 0, the legacy mode. */
static __inline mkm_u64 MkmTranscfg(int Format)
{
    if (Format != MKM_AARCH64_4K)
        return 0;
    return (2ULL << 24) | (1ULL << 30) | 6ULL | ((mkm_u64)(55 - MKM_VA_BITS) << 6);
}

/* AS_LOCKADDR for a flush of [Va, Va + Size): the smallest naturally
 * aligned power-of-two block that holds the range, at least 32 KiB, as its
 * base | (log2(size) - 1). Size is not 0. */
static __inline mkm_u64 MkmLockRegion(mkm_u64 Va, mkm_u64 Size)
{
    mkm_u64 diff = Va ^ (Va + Size - 1);
    unsigned width = 0;

    while (diff != 0) {
        width++;
        diff >>= 1;
    }
    if (width < 15)
        width = 15;
    width -= 1;
    return (Va & ~((1ULL << width) - 1)) | width;
}
