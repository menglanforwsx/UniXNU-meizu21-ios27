/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Direct MMIO SM8650 Goodix touch power & QUP1 SE4 clock handoff for Meizu 21 (M2461).
 * Works with open-source Mu UEFI (MEIZU21_VENDOR_HW=0) without vendor DXE binaries:
 *   - cmd-db @ 0x81c60000 (128 KiB): resolves VRM addresses for ldob12 (1.80 V) and ldob9 (2.96 V)
 *   - APSS RSC DRV2 @ 0x17a20000 (TCS 2): enables ldob12 then ldob9 in HPM (mode 7)
 *   - GCC @ 0x00100000: enables GPLL0 + QUP1 wrap core_2x/core/m_ahb/s_ahb/s4 clocks (0x52008)
 */
#ifndef MEIZU_TOUCH_HANDOFF_H
#define MEIZU_TOUCH_HANDOFF_H

#define MEIZU_CMD_DB_BASE   0x81c60000ULL
#define MEIZU_CMD_DB_BYTES  0x20000u
#define MEIZU_CMD_DB_MAGIC  0x0c0330dbu

#define MEIZU_RSC_BASE      0x17a20000ULL
#define MEIZU_RSC_TCS_OFF   0xd00u
#define MEIZU_RSC_TCS_IDX   2u

#define MEIZU_GCC_BASE      0x00100000ULL
#define MEIZU_GCC_PLL_VOTE  0x52020u
#define MEIZU_GCC_QUP1_VOTE 0x52008u
#define MEIZU_GCC_QUP1_MASK ((1u << 18) | (1u << 19) | (1u << 20) | (1u << 21) | (1u << 26))
#define MEIZU_GCC_MAHB_CBCR 0x2313cu
#define MEIZU_GCC_SAHB_CBCR 0x23140u
#define MEIZU_GCC_CORE_CBCR 0x23144u
#define MEIZU_GCC_C2X_CBCR  0x23154u
#define MEIZU_GCC_S4_CBCR   0x183bcu
#define MEIZU_GCC_S4_CMD    0x183c8u
#define MEIZU_GCC_S4_CFG    0x183ccu
#define MEIZU_GCC_S4_DFS    0x183dcu
#define MEIZU_QUP1_SE4_BASE 0x00a90000ULL

STATIC BOOLEAN mTouchHandoffReady;

STATIC UINT32
MeizuMmioRead32 (
  IN UINT64  Addr
  )
{
  UINT32  Val = *(volatile UINT32 *)(UINTN)Addr;
  __asm__ volatile ("dsb ld" ::: "memory");
  return Val;
}

STATIC VOID
MeizuMmioWrite32 (
  IN UINT64  Addr,
  IN UINT32  Val
  )
{
  *(volatile UINT32 *)(UINTN)Addr = Val;
  __asm__ volatile ("dsb sy" ::: "memory");
}

STATIC UINT16
MeizuLe16 (
  IN CONST UINT8  *P
  )
{
  return (UINT16)(P[0] | ((UINT16)P[1] << 8));
}

STATIC UINT32
MeizuLe32 (
  IN CONST UINT8  *P
  )
{
  return (UINT32)MeizuLe16 (P) | ((UINT32)MeizuLe16 (P + 2) << 16);
}

STATIC UINT32
MeizuCmdDbLookup (
  IN CONST CHAR8  *Name
  )
{
  CONST UINT8  *Db = (CONST UINT8 *)(UINTN)MEIZU_CMD_DB_BASE;
  CHAR8        Id[8];
  UINTN        Len;

  if (MeizuLe32 (Db + 4) != MEIZU_CMD_DB_MAGIC) {
    return 0;
  }

  for (Len = 0; Len < 8; Len++) {
    Id[Len] = 0;
  }
  for (Len = 0; Len < 8 && Name[Len] != '\0'; Len++) {
    Id[Len] = Name[Len];
  }
  if (Name[Len] != '\0') {
    return 0;
  }

  for (UINT32 S = 0; S < 8u; S++) {
    CONST UINT8  *Slv = Db + 8u + 16u * S;
    UINT32       Hdrs;
    UINT32       Cnt;

    if (MeizuLe16 (Slv) == 0) {
      break;
    }
    Hdrs = 144u + (UINT32)MeizuLe16 (Slv + 2);
    Cnt  = (UINT32)MeizuLe16 (Slv + 6);
    if (Hdrs > MEIZU_CMD_DB_BYTES || Cnt * 24u > MEIZU_CMD_DB_BYTES - Hdrs) {
      return 0;
    }
    for (UINT32 I = 0; I < Cnt; I++) {
      CONST UINT8  *Ent = Db + Hdrs + 24u * I;
      BOOLEAN      Eq = TRUE;
      for (UINT32 B = 0; B < 8u; B++) {
        if (Ent[B] != (UINT8)Id[B]) {
          Eq = FALSE;
          break;
        }
      }
      if (Eq) {
        return MeizuLe32 (Ent + 16);
      }
    }
  }
  return 0;
}

STATIC EFI_STATUS
MeizuRpmhEnableVrm (
  IN UINT32  VrmAddr,
  IN UINT32  Millivolts
  )
{
  UINT64  TcsBlock = MEIZU_RSC_BASE + MEIZU_RSC_TCS_OFF;
  UINT32  DrvId    = MeizuMmioRead32 (MEIZU_RSC_BASE);
  BOOLEAN V3       = (((DrvId >> 16) & 0xffu) >= 3u);
  UINT32  Stride   = 672u;
  UINT32  CmdStr   = V3 ? 24u : 20u;
  UINT32  OffIrqSt = 0x04u;
  UINT32  OffIrqCl = 0x08u;
  UINT32  OffWait  = V3 ? 0x20u : 0x10u;
  UINT32  OffCtrl  = V3 ? 0x24u : 0x14u;
  UINT32  OffStat  = V3 ? 0x28u : 0x18u;
  UINT32  OffCmdEn = V3 ? 0x2cu : 0x1cu;
  UINT32  OffMsgId = V3 ? 0x34u : 0x30u;
  UINT32  OffAddr  = V3 ? 0x38u : 0x34u;
  UINT32  OffData  = V3 ? 0x3cu : 0x38u;
  UINT32  Base     = Stride * MEIZU_RSC_TCS_IDX;
  UINT32  Bit      = 1u << MEIZU_RSC_TCS_IDX;
  UINT32  IrqEn;
  UINT32  Addrs[3];
  UINT32  Vals[3];
  BOOLEAN Ready = FALSE;
  BOOLEAN Done  = FALSE;

  if ((VrmAddr >> 16) != 4u || (VrmAddr & 0xfu) != 0u) {
    return EFI_INVALID_PARAMETER;
  }

  IrqEn = MeizuMmioRead32 (TcsBlock);
  if (IrqEn == 0xffffffffu) {
    return EFI_DEVICE_ERROR;
  }

  for (UINT32 W = 0; W < 500u; W++) {
    if (MeizuMmioRead32 (TcsBlock + Base + OffStat) == 1u) {
      if (MeizuMmioRead32 (TcsBlock + OffIrqSt) & Bit) {
        MeizuMmioWrite32 (TcsBlock + OffIrqCl, Bit);
        MeizuMmioWrite32 (TcsBlock + Base + OffCtrl, 0u);
        MeizuMmioWrite32 (TcsBlock + Base + OffCmdEn, 0u);
        MeizuMmioWrite32 (TcsBlock + Base + OffWait, 0u);
      }
      if ((MeizuMmioRead32 (TcsBlock + OffIrqSt) & Bit) == 0u) {
        Ready = TRUE;
        break;
      }
    }
    gBS->Stall (10);
  }
  if (!Ready) {
    return EFI_NOT_READY;
  }

  /* VRM pmic5-ldo: mode=7 (HPM) at +8, level (mV) at +0, enable=1 at +4. */
  Addrs[0] = VrmAddr + 8u; Vals[0] = 7u;
  Addrs[1] = VrmAddr + 0u; Vals[1] = Millivolts;
  Addrs[2] = VrmAddr + 4u; Vals[2] = 1u;

  MeizuMmioWrite32 (TcsBlock, IrqEn | Bit);
  MeizuMmioWrite32 (TcsBlock + Base + OffCtrl, 0u);
  MeizuMmioWrite32 (TcsBlock + OffIrqCl, Bit);
  for (UINT32 C = 0; C < 3u; C++) {
    UINT32  Cmd = Base + CmdStr * C;
    MeizuMmioWrite32 (TcsBlock + Cmd + OffMsgId, 8u | (1u << 8) | (1u << 16));
    MeizuMmioWrite32 (TcsBlock + Cmd + OffAddr, Addrs[C]);
    MeizuMmioWrite32 (TcsBlock + Cmd + OffData, Vals[C]);
  }
  MeizuMmioWrite32 (TcsBlock + Base + OffWait, 7u);
  MeizuMmioWrite32 (TcsBlock + Base + OffCmdEn, 7u);
  MeizuMmioWrite32 (TcsBlock + Base + OffCtrl, 1u << 16);
  MeizuMmioWrite32 (TcsBlock + Base + OffCtrl, (1u << 16) | (1u << 24));

  for (UINT32 I = 0; I < 3000u; I++) {
    if ((MeizuMmioRead32 (TcsBlock + OffIrqSt) & Bit) != 0u &&
        MeizuMmioRead32 (TcsBlock + Base + OffStat) == 1u) {
      Done = TRUE;
      break;
    }
    gBS->Stall (10);
  }

  MeizuMmioWrite32 (TcsBlock + Base + OffCtrl, 1u << 16);
  MeizuMmioWrite32 (TcsBlock + OffIrqCl, Bit);
  MeizuMmioWrite32 (TcsBlock + Base + OffCtrl, 0u);
  MeizuMmioWrite32 (TcsBlock + Base + OffCmdEn, 0u);
  MeizuMmioWrite32 (TcsBlock + Base + OffWait, 0u);
  MeizuMmioWrite32 (TcsBlock, (MeizuMmioRead32 (TcsBlock) & ~Bit) | (IrqEn & Bit));

  return Done ? EFI_SUCCESS : EFI_TIMEOUT;
}

STATIC EFI_STATUS
PrepareTouchHandoff (
  VOID
  )
{
  UINT32      DrvId   = MeizuMmioRead32 (MEIZU_RSC_BASE);
  UINT32      Ldob12  = MeizuCmdDbLookup ("ldob12");
  UINT32      Ldob9   = MeizuCmdDbLookup ("ldob9");
  EFI_STATUS  St12    = EFI_NOT_FOUND;
  EFI_STATUS  St9     = EFI_NOT_FOUND;
  BOOLEAN     ClkOn   = FALSE;
  UINT32      Branch  = 0xffffffffu;
  UINT32      SeFw    = 0;
  UINT32      SeStat  = 0;

  /* 1. Goodix power-on order: 1.80 V IOVDD (ldob12) first, then 2.96 V AVDD (ldob9). */
  if (Ldob12 != 0u) {
    St12 = MeizuRpmhEnableVrm (Ldob12, 1800u);
    gBS->Stall (3000);
  }
  if (Ldob9 != 0u) {
    St9 = MeizuRpmhEnableVrm (Ldob9, 2960u);
    gBS->Stall (15000);
  }

  /* 2. Enable GPLL0 + QUP1 wrap core_2x/core/m_ahb/s_ahb/s4 clocks via SM8650 GCC. */
  MeizuMmioWrite32 (MEIZU_GCC_BASE + MEIZU_GCC_PLL_VOTE,
                    MeizuMmioRead32 (MEIZU_GCC_BASE + MEIZU_GCC_PLL_VOTE) | 1u);
  MeizuMmioWrite32 (MEIZU_GCC_BASE + MEIZU_GCC_QUP1_VOTE,
                    MeizuMmioRead32 (MEIZU_GCC_BASE + MEIZU_GCC_QUP1_VOTE) | MEIZU_GCC_QUP1_MASK);

  /* Ensure SE4 RCG is clocked on XO (19.2 MHz) if DFS mode is not active. */
  if ((MeizuMmioRead32 (MEIZU_GCC_BASE + MEIZU_GCC_S4_DFS) & (1u << 11)) == 0u) {
    MeizuMmioWrite32 (MEIZU_GCC_BASE + MEIZU_GCC_S4_CFG, 0u);
    MeizuMmioWrite32 (MEIZU_GCC_BASE + MEIZU_GCC_S4_CMD, 1u);
    for (UINT32 W = 0; W < 1000u; W++) {
      if ((MeizuMmioRead32 (MEIZU_GCC_BASE + MEIZU_GCC_S4_CMD) & 1u) == 0u) {
        break;
      }
      gBS->Stall (10);
    }
  }

  for (UINT32 I = 0; I < 2000u; I++) {
    UINT32  M  = MeizuMmioRead32 (MEIZU_GCC_BASE + MEIZU_GCC_MAHB_CBCR);
    UINT32  S  = MeizuMmioRead32 (MEIZU_GCC_BASE + MEIZU_GCC_SAHB_CBCR);
    UINT32  C  = MeizuMmioRead32 (MEIZU_GCC_BASE + MEIZU_GCC_CORE_CBCR);
    UINT32  C2 = MeizuMmioRead32 (MEIZU_GCC_BASE + MEIZU_GCC_C2X_CBCR);
    Branch     = MeizuMmioRead32 (MEIZU_GCC_BASE + MEIZU_GCC_S4_CBCR);
    if (((M & 0x80000000u) == 0u || (M & 2u) != 0u) &&
        ((S & 0x80000000u) == 0u || (S & 2u) != 0u) &&
        (C & 0x80000000u) == 0u &&
        (C2 & 0x80000000u) == 0u &&
        (Branch & 0x80000000u) == 0u) {
      ClkOn = TRUE;
      break;
    }
    gBS->Stall (10);
  }

  if (ClkOn) {
    SeFw   = MeizuMmioRead32 (MEIZU_QUP1_SE4_BASE + 0x68u);
    SeStat = MeizuMmioRead32 (MEIZU_QUP1_SE4_BASE + 0x40u);
  }

  Print (L"MEIZU GOODIX UEFI: drv=%x ldob12=%x(%r) ldob9=%x(%r) br=%x fw=%x st=%x\n",
         DrvId, Ldob12, St12, Ldob9, St9, Branch, SeFw, SeStat);

  if (EFI_ERROR (St12) || EFI_ERROR (St9) || !ClkOn) {
    return EFI_ERROR (St12) ? St12 : (EFI_ERROR (St9) ? St9 : EFI_NOT_READY);
  }

  mTouchHandoffReady = TRUE;
  return EFI_SUCCESS;
}

#endif
