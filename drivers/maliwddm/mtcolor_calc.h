/* SPDX-License-Identifier: GPL-2.0 */
/*
 * MT6789 colour, the arithmetic only (color_mt6789.c writes the registers;
 * docs/MT6789-DISPLAY.md has the sources). tests/mtdisplay-host runs it.
 *
 * What Windows hands over is the gamma ramp of UpdateActiveVidPnPresentPath,
 * 3 x 256 16-bit values. Night light's ramps scale each channel by a factor
 * and are otherwise the identity; such a ramp is exactly a diagonal colour
 * matrix, which DISP_CCORR0 applies. A ramp of any other shape (a curve, a
 * black level) would need DISP_GAMMA0's table, whose 12-bit word layout the
 * T70's stock driver leaves to user space and no source here pins down, so
 * it is refused rather than guessed at.
 *
 * CCORR (stock mtk_disp_ccorr.c, DT ccorr-bit 13): nine 13-bit coefficients,
 * two to a register, the first in the upper half; 1.0 is 2048. The stock
 * driver treats them as two's complement (-4096 to 4095); upstream Linux
 * writes sign and magnitude. The two agree on every value used here, which
 * are 0 to 2048.
 */
#ifndef MW_MTCOLOR_CALC_H
#define MW_MTCOLOR_CALC_H

#ifdef _MSC_VER
#define MTC_INLINE static __inline
#else
#define MTC_INLINE static inline
#endif

typedef unsigned int mtc_u32;
typedef unsigned short mtc_u16;
typedef long long mtc_s64;
typedef unsigned long long mtc_u64;

#define MTC_ONE                 2048u           /* 1.0 in a CCORR coefficient */
#define MTC_COEF_MASK           0x1FFFu
#define MTC_Q16_ONE             65536u          /* gains as 16.16 */

/* A ramp value for entry I of the identity: 0, 257, ..., 65535. */
MTC_INLINE mtc_u32 MtcIdentity(mtc_u32 I)
{
    return I * 257u;
}

/* How far a ramp may stray from its fit, in 16-bit units: half an 8-bit
 * step, which is what reaches the panel. */
#define MTC_RAMP_TOL            128

#define MTC_RAMP_IDENTITY       0       /* nothing to do */
#define MTC_RAMP_GAINS          1       /* a factor per channel: CCORR's diagonal */
#define MTC_RAMP_OTHER          2       /* any other shape: refused */

/* One channel: the factor (16.16) that fits Ramp best through 0, and
 * whether every entry is within the tolerance of it. */
MTC_INLINE int MtcChannelGain(const mtc_u16 *Ramp, mtc_u32 *GainQ16)
{
    mtc_u64 sxy = 0, sxx = 0;
    mtc_s64 g, d;

    for (mtc_u32 i = 0; i < 256; i++) {
        mtc_u64 x = MtcIdentity(i);
        sxy += x * Ramp[i];
        sxx += x * x;
    }
    g = (mtc_s64)((sxy * MTC_Q16_ONE + sxx / 2) / sxx);
    for (mtc_u32 i = 0; i < 256; i++) {
        mtc_s64 fit = ((mtc_s64)MtcIdentity(i) * g + MTC_Q16_ONE / 2) / MTC_Q16_ONE;
        d = (mtc_s64)Ramp[i] - fit;
        if (d > MTC_RAMP_TOL || d < -MTC_RAMP_TOL)
            return 0;
    }
    /* No channel is ever brightened: a factor above 1 can only clip. */
    if (g > (mtc_s64)MTC_Q16_ONE)
        g = MTC_Q16_ONE;
    *GainQ16 = (mtc_u32)g;
    return 1;
}

/* Red, green and blue, 256 entries each, as D3DDDI_GAMMA_RAMP_RGB256x3x16. */
MTC_INLINE int MtcRampKind(const mtc_u16 *Red, const mtc_u16 *Green, const mtc_u16 *Blue, mtc_u32 GainQ16[3])
{
    const mtc_u16 *ch[3];
    int identity = 1;

    ch[0] = Red;
    ch[1] = Green;
    ch[2] = Blue;

    for (int c = 0; c < 3; c++) {
        if (!MtcChannelGain(ch[c], &GainQ16[c]))
            return MTC_RAMP_OTHER;
        for (mtc_u32 i = 0; i < 256; i++) {
            int d = (int)ch[c][i] - (int)MtcIdentity(i);
            if (d > MTC_RAMP_TOL || d < -MTC_RAMP_TOL)
                identity = 0;
        }
    }
    return identity ? MTC_RAMP_IDENTITY : MTC_RAMP_GAINS;
}

/* A factor (16.16, 0 to 1.0) as a CCORR coefficient. */
MTC_INLINE mtc_u32 MtcCoefFromGain(mtc_u32 GainQ16)
{
    mtc_u64 c = ((mtc_u64)GainQ16 * MTC_ONE + MTC_Q16_ONE / 2) / MTC_Q16_ONE;
    return (mtc_u32)(c > MTC_ONE ? MTC_ONE : c);
}

/* A signed coefficient in the stock driver's 13-bit two's complement,
 * clamped to its range. */
MTC_INLINE mtc_u32 MtcCoef13(int V)
{
    if (V > 4095)
        V = 4095;
    if (V < -4096)
        V = -4096;
    return (mtc_u32)V & MTC_COEF_MASK;
}

/* The five CCORR coefficient registers (0x80 to 0x90) for a row-major
 * 3x3 matrix of 13-bit fields. */
MTC_INLINE void MtcPackCoef(const mtc_u32 M[9], mtc_u32 Reg[5])
{
    Reg[0] = (M[0] & MTC_COEF_MASK) << 16 | (M[1] & MTC_COEF_MASK);
    Reg[1] = (M[2] & MTC_COEF_MASK) << 16 | (M[3] & MTC_COEF_MASK);
    Reg[2] = (M[4] & MTC_COEF_MASK) << 16 | (M[5] & MTC_COEF_MASK);
    Reg[3] = (M[6] & MTC_COEF_MASK) << 16 | (M[7] & MTC_COEF_MASK);
    Reg[4] = (M[8] & MTC_COEF_MASK) << 16;
}

/* What CCORR holds: what the firmware left, or what a ramp needs. */
typedef struct _MTC_CCORR {
    mtc_u32 En, Cfg, Size, Shadow;
    mtc_u32 Coef[5];
    mtc_u32 Offset[3];          /* 0x100 to 0x108; bit 31 of the first turns them on */
} MTC_CCORR;

/* CCORR for three channel factors, from the firmware's state Base: engine
 * on, relay off, its own size, the diagonal, no offsets (whatever the
 * firmware left in them); the rest of CFG as it was. */
MTC_INLINE MTC_CCORR MtcCcorrGains(const MTC_CCORR *Base, const mtc_u32 GainQ16[3], mtc_u32 Width,
                                   mtc_u32 Height)
{
    MTC_CCORR c = *Base;
    mtc_u32 m[9] = { 0 };

    m[0] = MtcCoefFromGain(GainQ16[0]);
    m[4] = MtcCoefFromGain(GainQ16[1]);
    m[8] = MtcCoefFromGain(GainQ16[2]);
    MtcPackCoef(m, c.Coef);
    c.Offset[0] = c.Offset[1] = c.Offset[2] = 0;
    c.En = Base->En | 1u;
    /* Bit 0 relay off, bit 1 engine on, bit 2 GAMMA_OFF: the matrix on
     * the values as they are, which is what a ramp is applied to (the
     * stock driver's disp_ccorr_linear). Bit 10 (8-bit) as it was. */
    c.Cfg = (Base->Cfg & ~0x7u) | 0x6u;
    c.Size = (Width & 0x1FFFu) << 16 | (Height & 0x1FFFu);
    c.Shadow = Base->Shadow | (1u << 2);         /* bypass, as the stock driver sets on MT6789 */
    return c;
}

/* ---- DITHER0, to the panel's 8 bits ---- */

/* DITHER's REG(5) to REG(16) (0x114 to 0x140), and the rest. */
#define MTC_DITHER_FIRST        5u
#define MTC_DITHER_REGS         12u

typedef struct _MTC_DITHER {
    mtc_u32 En, Cfg, Size, Shadow;
    mtc_u32 Reg[MTC_DITHER_REGS];       /* REG(5) .. REG(16) */
} MTC_DITHER;

/* Whether DITHER is dithering: enabled, engine on, not in relay. */
MTC_INLINE int MtcDitherOn(const MTC_DITHER *D)
{
    return (D->En & 1u) && (D->Cfg & 3u) == 2u;
}

/* The firmware's own set for a 24-bit panel (LK's disp_dither config: the
 * 10-bit pipeline OVL0 feeds, to 8 bits), engine on, from the state Base. */
MTC_INLINE MTC_DITHER MtcDither8(const MTC_DITHER *Base, mtc_u32 Width, mtc_u32 Height)
{
    MTC_DITHER d = *Base;

    for (mtc_u32 i = 0; i < MTC_DITHER_REGS; i++)
        d.Reg[i] = 0;
    d.Reg[6 - MTC_DITHER_FIRST] = 0x3004u;
    d.Reg[12 - MTC_DITHER_FIRST] = 0x11u;
    d.Reg[15 - MTC_DITHER_FIRST] = 0x20200001u;
    d.Reg[16 - MTC_DITHER_FIRST] = 0x20202020u;
    d.En = Base->En | 1u;
    d.Cfg = (Base->Cfg & ~0x3u) | 0x2u;
    d.Size = (Width & 0x1FFFu) << 16 | (Height & 0x1FFFu);
    d.Shadow = Base->Shadow | 1u;                /* bypass */
    return d;
}

/* ---- the path, from MMSYS ---- */

/* The colour blocks are between RDMA0 and DSI0 when RDMA0's output goes to
 * COLOR0, DITHER0's goes to DSI0 and DSI0 takes DITHER0's (LK's scenario
 * 0, the stock main path). With RDMA0 straight into DSI0 (scenario 1) they
 * are out of the path and nothing here changes that. */
MTC_INLINE int MtcColorPath(mtc_u32 RdmaSout, mtc_u32 DitherMout, mtc_u32 DsiSelIn)
{
    return RdmaSout == 1u && (DitherMout & 7u) == 1u && DsiSelIn == 1u;
}

/* The blocks' clocks are on (CG_CON0: 1 is gated). */
MTC_INLINE int MtcClocksOn(mtc_u32 CgCon0, mtc_u32 Mask)
{
    return (CgCon0 & Mask) == 0;
}

#endif
