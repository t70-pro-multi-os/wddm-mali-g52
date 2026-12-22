/* SPDX-License-Identifier: GPL-2.0 */
/*
 * A model of the MT6789 around its GPU, at the register level the power
 * sequence works at: SPM power domains, MFG1's bus protection, the
 * TOPCKGEN muxes and gate, MFGPLL with its frequency hopping, MFG_TOP and
 * the two PMIC rails, with the PMIC executor's address and mask policy. It
 * refuses (and counts) whatever real hardware would not survive or the
 * stock driver never does, fails any one access on request (with or
 * without the access taking effect), and can be made to stick at any of
 * the points the sequence waits on.
 *
 * While the GPU's clock runs, every change of a rail or of MFGPLL is
 * checked against the operating-point rules (mt6789.h): both rails at
 * voltages of their columns, VSRAM_GPU at or above VGPU and at most
 * MT_BUCK_DIFF_UV above it, and the rails at or above what the table
 * gives the slowest row as fast as the clock (during a hop, the faster
 * end of it).
 */
#pragma once
#define MT6789_NO_HOST
#include "mt6789.h"

enum {
    STUCK_NONE,
    STUCK_POWER_ON,             /* a domain's status never comes on (Arg: domain) */
    STUCK_POWER_OFF,            /* ... never goes off */
    STUCK_SRAM_ACK,             /* SRAM_PDN_ACK stays set when SRAM_PDN clears */
    STUCK_SRAM_UNACK,           /* SRAM_PDN_ACK stays clear when SRAM_PDN sets */
    STUCK_PROT_SET,             /* bus protection does not take */
    STUCK_PROT_CLEAR,           /* bus protection does not let go */
    STUCK_REF,                  /* mfg_ref's gate does not open */
    STUCK_PLL,                  /* MFGPLL does not enable */
    STUCK_MUX,                  /* mfg_pll_sel does not move */
    STUCK_BG3D,                 /* the BG3D gate does not open */
    STUCK_TOP_CFG,              /* MFG_TOP 0x24 does not take */
    STUCK_DCM,                  /* MFG_TOP 0x130 reads 0 */
    STUCK_IDLE,                 /* the bus-idle acknowledge never comes */
    STUCK_RAIL_ON,              /* a rail's status never comes on (Arg: rail) */
    STUCK_RAIL_OFF,             /* ... never goes off */
    STUCK_DA,                   /* a rail's readback is one step off */
    STUCK_MAINPLL,              /* MAINPLL not running, mfg_ref on a MAINPLL parent */
    STUCK_HOP,                  /* a hop says done and leaves the PCW as it was */
    STUCK_ACP,                  /* the coherency port's disable does not take */
    STUCK_COUNT
};

typedef struct {
    /* SPM */
    ULONG Con[4];
    int Powered[4];
    int Ack[4];
    /* INFRACFG_AO */
    ULONG ProtA, ProtB, ProtC, Acp;
    /* TOPCKGEN, APMIXEDSYS */
    ULONG Clk, Main0, Main3, Pll0, Pll1, Pll3;
    /* MFG_TOP */
    ULONG Top[0x1000 / 4];
    /* PMIC */
    USHORT En[2], Sel[2];
    int On[2];
    /* faults */
    unsigned Calls, FailAt;
    NTSTATUS FailStatus;
    int FailApplies;            /* the failing access takes effect before it fails */
    int Stuck, StuckArg;
    int PmicShut;               /* its route not open yet: SPM0 answers STATUS_DEVICE_NOT_READY */
    /* what happened */
    unsigned Violations;
    char FirstViolation[160];
    unsigned long long Us;
    unsigned PmicOps, PmicWrites, Writes[5];    /* transfers asked for; register writes by MT_R_* */
    unsigned Steps;
    ULONG Step[1024];
    NTSTATUS StepStatus[1024];
    int Mfg1WentOff;
    /* Rail and clock changes while the rails are on, in order. */
    unsigned Evs;
    struct { int Kind; ULONG A, B; } Ev[512];
} SOC;

enum { EV_SEL, EV_CON1, EV_HOP };      /* A: rail / CON1 / PCW; B: selector */

extern SOC Soc;

/* With SocRing set, every entry the sequences make also goes into that
 * ring through MtRecAppend, as the drivers' record does: SocRingWriter as
 * the writer, SocRingT0 + Soc.Us / 1000 as the time in ms. Not cleared by
 * SocReset. */
extern PUCHAR SocRing;
extern UCHAR SocRingWriter;
extern ULONG SocRingT0;

/* Fresh state: COLD all off as after reset with the firmware leaving
 * nothing; BOOT clocks and rails alone (mfg_ref ungated, MFGPLL running,
 * both rails on at a table voltage); ON everything on at MT_OPP_FIXED, as
 * the firmware's GpuPowerDxe hands it over, and as a start leaves it but
 * for the coherency port; OTHER the same at row 32; PARTIAL MFG0 on and
 * MFG1 half way, rails on. */
enum { SOC_COLD, SOC_BOOT, SOC_ON, SOC_OTHER, SOC_PARTIAL, SOC_STATES };
void SocReset(int State);
void SocIo(MT_IO *Io);
int SocAllOff(void);
int SocAllOn(void);                     /* at MT_OPP_FIXED */
int SocAllOnAt(ULONG Opp);
/* The row the rails hold (both selectors a row's), -1 if none. */
int SocRailsRow(void);
/* A bitmask of what is on: domains 0-3, ref 4, mux 5, PLL 6, rails 7-8. */
#define SOC_RAILS       0x180u
ULONG SocOnSet(void);
