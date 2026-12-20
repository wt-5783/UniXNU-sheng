/** @file
  ShengUfsHcDxe.c - Open-source EDKII UFS Host Controller Protocol DXE for
  Qualcomm SM8550 (Xiaomi Pad 6S Pro / sheng) UFSHCI @ 0x01D84000.

  Pairs with MdeModulePkg UfsPassThruDxe + ScsiBusDxe + ScsiDiskDxe to expose
  internal UFS LUNs without vendor ClockDxe display-off regressions, and cleanly
  quiesces UFSHCI + detaches UFS SMMU SID 0x0060 on ExitBootServices so
  downstream OS UFS takeover starts from a clean bypass/unmapped state.
**/
#include <Uefi.h>
#include <Guid/EventGroup.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/DevicePath.h>
#include <Protocol/UfsHostController.h>
#include <Protocol/UfsHostControllerPlatform.h>

#define SM8550_UFS_HCI_MMIO_BASE  0x01D84000ULL
#define SM8550_UFS_HCI_MMIO_SIZE  0x00004000ULL

#define SM8550_SMMU_BASE          0x15000000ULL
#define SM8550_UFS_STREAM_ID      0x0060U
#define SMMU_GR0_ID0              0x0020U
#define SMMU_GR0_ID1              0x0024U
#define SMMU_GR0_SMR(n)           (0x0800U + ((UINTN)(n) << 2))
#define SMMU_GR0_S2CR(n)          (0x0C00U + ((UINTN)(n) << 2))
#define SMMU_GR1_CBAR(n)          ((UINTN)(n) << 2)
#define SMMU_SMR_VALID            (1U << 31)
#define SMMU_SMR_MASK_SHIFT       16U
#define SMMU_SMR_ID_MASK          0x7FFFU
#define SMMU_S2CR_CBNDX_MASK      0xFFU
#define SMMU_S2CR_TYPE_SHIFT      16U
#define SMMU_S2CR_TYPE_MASK       0x3U
#define SMMU_S2CR_TYPE_TRANS      0U
#define SMMU_S2CR_TYPE_FAULT      2U
#define SMMU_CB_SCTLR             0x000U
#define SMMU_CB_TTBR0             0x020U
#define SMMU_CB_TTBR1             0x028U
#define SMMU_CB_TCR               0x030U
#define SMMU_CB_FSR               0x058U
#define SMMU_CBAR_VMID_MASK       0xFFU
#define SMMU_CBAR_TYPE_SHIFT      16U
#define SMMU_CBAR_TYPE_MASK       0x3U
#define SMMU_CBAR_TYPE_S2_TRANS   0U
#define SMMU_CBAR_TYPE_S1_BYPASS  1U
#define SMMU_CBAR_TYPE_S1_FAULT   2U

#pragma pack(1)
typedef struct {
  VENDOR_DEVICE_PATH       Vendor;
  EFI_DEVICE_PATH_PROTOCOL End;
} SHENG_UFS_DEVICE_PATH;
#pragma pack()

static SHENG_UFS_DEVICE_PATH mUfsDevicePath = {
  {
    {
      HARDWARE_DEVICE_PATH,
      HW_VENDOR_DP,
      { (UINT8)(sizeof (VENDOR_DEVICE_PATH)), (UINT8)((sizeof (VENDOR_DEVICE_PATH)) >> 8) }
    },
    { 0x9F6B4E12, 0x8550, 0x4A1D, { 0x91, 0xA2, 0x53, 0x48, 0x45, 0x4E, 0x47, 0x01 } }
  },
  {
    END_DEVICE_PATH_TYPE,
    END_ENTIRE_DEVICE_PATH_SUBTYPE,
    { (UINT8)(sizeof (EFI_DEVICE_PATH_PROTOCOL)), 0 }
  }
};

typedef struct {
  EFI_PHYSICAL_ADDRESS  HostAddr;
  EFI_PHYSICAL_ADDRESS  BounceAddr;
  UINTN                 BouncePages;
  UINTN                 Bytes;
  EDKII_UFS_HOST_CONTROLLER_OPERATION Op;
} SHENG_UFS_MAP_INFO;

STATIC EFI_EVENT     mExitBootServicesEvent = NULL;
STATIC CONST UINT16  mMdpProtectedSids[] = { 0x1C00, 0x1C01, 0x1C03, 0x1C04, 0x2801, 0x2C01 };

/* Stop UTRL/UTMRL run bits, mask interrupts, and clear IS while preserving HCE=1 + QMP PHY state. */
STATIC
VOID
ShengQuiesceUfsController (
  VOID
  )
{
  UINT32  Hce;

  Hce = MmioRead32 ((UINTN)(SM8550_UFS_HCI_MMIO_BASE + 0x34));
  if ((Hce & 1U) != 0U) {
    MmioWrite32 ((UINTN)(SM8550_UFS_HCI_MMIO_BASE + 0x24), 0); /* IE = 0 */
    MmioWrite32 ((UINTN)(SM8550_UFS_HCI_MMIO_BASE + 0x60), 0); /* UTRLRSR = 0 */
    MmioWrite32 ((UINTN)(SM8550_UFS_HCI_MMIO_BASE + 0x80), 0); /* UTMRLRSR = 0 */
    MmioWrite32 ((UINTN)(SM8550_UFS_HCI_MMIO_BASE + 0x20),
                 MmioRead32 ((UINTN)(SM8550_UFS_HCI_MMIO_BASE + 0x20)));
    MemoryFence ();
  }
}

/* Detach UFS SID 0x0060 from apps_smmu after stopping UFS DMA, without disturbing MDP display streams or using gBS/DEBUG. */
STATIC
VOID
ShengDetachUfsSmmu (
  VOID
  )
{
  UINT32   Idr0;
  UINT32   Idr1;
  UINT32   SmrCount;
  UINT32   Banks;
  UINTN    PageShift;
  UINT32   NumPages;
  BOOLEAN  CandidateCb[128];
  UINT32   I;
  UINTN    K;
  UINT32   Cb;

  Idr0      = MmioRead32 ((UINTN)(SM8550_SMMU_BASE + SMMU_GR0_ID0));
  Idr1      = MmioRead32 ((UINTN)(SM8550_SMMU_BASE + SMMU_GR0_ID1));
  SmrCount  = Idr0 & 0xFFU;
  if (SmrCount > 128U) {
    SmrCount = 128U;
  }
  Banks     = Idr1 & 0xFFU;
  PageShift = ((Idr1 & 0x80000000U) != 0U) ? 16U : 12U;
  NumPages  = 1U << (((Idr1 >> 28) & 7U) + 1U);

  if ((SmrCount == 0U) || (Banks == 0U) || (Banks > 128U) || (NumPages > 128U)) {
    return;
  }

  ZeroMem (CandidateCb, sizeof (CandidateCb));

  for (I = 0; I < SmrCount; I++) {
    UINT32   Smr;
    UINT32   SmrId;
    UINT32   SmrMask;
    UINT32   S2cr;
    UINT32   S2crType;
    BOOLEAN  TouchesMdp;

    Smr = MmioRead32 ((UINTN)(SM8550_SMMU_BASE + SMMU_GR0_SMR (I)));
    if ((Smr & SMMU_SMR_VALID) == 0U) {
      continue;
    }

    SmrId   = Smr & SMMU_SMR_ID_MASK;
    SmrMask = (Smr >> SMMU_SMR_MASK_SHIFT) & SMMU_SMR_ID_MASK;
    if (((SmrId ^ SM8550_UFS_STREAM_ID) & ~SmrMask) != 0U) {
      continue;
    }

    TouchesMdp = FALSE;
    for (K = 0; K < ARRAY_SIZE (mMdpProtectedSids); K++) {
      if (((SmrId ^ mMdpProtectedSids[K]) & ~SmrMask) == 0U) {
        TouchesMdp = TRUE;
        break;
      }
    }
    if (TouchesMdp) {
      continue;
    }

    S2cr     = MmioRead32 ((UINTN)(SM8550_SMMU_BASE + SMMU_GR0_S2CR (I)));
    S2crType = (S2cr >> SMMU_S2CR_TYPE_SHIFT) & SMMU_S2CR_TYPE_MASK;
    Cb       = S2cr & SMMU_S2CR_CBNDX_MASK;
    if ((S2crType == SMMU_S2CR_TYPE_TRANS) && (Cb < Banks)) {
      CandidateCb[Cb] = TRUE;
    }

    MmioWrite32 ((UINTN)(SM8550_SMMU_BASE + SMMU_GR0_S2CR (I)),
                 (SMMU_S2CR_TYPE_FAULT << SMMU_S2CR_TYPE_SHIFT) | Cb);
    MemoryFence ();
    MmioWrite32 ((UINTN)(SM8550_SMMU_BASE + SMMU_GR0_SMR (I)), Smr & ~SMMU_SMR_VALID);
    MemoryFence ();
  }

  for (I = 0; I < SmrCount; I++) {
    UINT32  Smr;
    UINT32  S2cr;

    Smr = MmioRead32 ((UINTN)(SM8550_SMMU_BASE + SMMU_GR0_SMR (I)));
    if ((Smr & SMMU_SMR_VALID) == 0U) {
      continue;
    }

    S2cr = MmioRead32 ((UINTN)(SM8550_SMMU_BASE + SMMU_GR0_S2CR (I)));
    Cb   = S2cr & SMMU_S2CR_CBNDX_MASK;
    if (Cb < Banks) {
      CandidateCb[Cb] = FALSE;
    }
  }

  for (Cb = 0; Cb < Banks; Cb++) {
    UINTN   CbBase;
    UINTN   Gr1Base;
    UINT32  Fsr;
    UINT32  Cbar;
    UINT32  CbarType;
    UINT32  CbarVmid;

    if (!CandidateCb[Cb]) {
      continue;
    }

    CbBase = (UINTN)(SM8550_SMMU_BASE + ((UINT64)(NumPages + Cb) << PageShift));
    MmioWrite32 (CbBase + SMMU_CB_SCTLR, 0U);
    MmioWrite32 (CbBase + SMMU_CB_TTBR0, 0U);
    MmioWrite32 (CbBase + SMMU_CB_TTBR0 + 4U, 0U);
    MmioWrite32 (CbBase + SMMU_CB_TTBR1, 0U);
    MmioWrite32 (CbBase + SMMU_CB_TTBR1 + 4U, 0U);
    MmioWrite32 (CbBase + SMMU_CB_TCR, 0U);
    Fsr = MmioRead32 (CbBase + SMMU_CB_FSR);
    if (Fsr != 0U) {
      MmioWrite32 (CbBase + SMMU_CB_FSR, Fsr);
    }

    Gr1Base  = (UINTN)(SM8550_SMMU_BASE + (1ULL << PageShift));
    Cbar     = MmioRead32 (Gr1Base + SMMU_GR1_CBAR (Cb));
    CbarType = (Cbar >> SMMU_CBAR_TYPE_SHIFT) & SMMU_CBAR_TYPE_MASK;
    CbarVmid = Cbar & SMMU_CBAR_VMID_MASK;
    if ((CbarType != SMMU_CBAR_TYPE_S2_TRANS) &&
        (CbarType != SMMU_CBAR_TYPE_S1_FAULT) &&
        ((CbarType != SMMU_CBAR_TYPE_S1_BYPASS) || (CbarVmid != 0xFFU))) {
      MmioWrite32 (Gr1Base + SMMU_GR1_CBAR (Cb),
                   (SMMU_CBAR_TYPE_S1_BYPASS << SMMU_CBAR_TYPE_SHIFT) | 0xFFU);
    }
    MemoryFence ();
  }
}

STATIC
VOID
EFIAPI
ShengUfsExitBootServices (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  (VOID)Event;
  (VOID)Context;
  ShengQuiesceUfsController ();
  ShengDetachUfsSmmu ();
}

STATIC
EFI_STATUS
EFIAPI
ShengUfsGetMmioBar (
  IN  EDKII_UFS_HOST_CONTROLLER_PROTOCOL  *This,
  OUT UINTN                               *MmioBar
  )
{
  if (MmioBar == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  *MmioBar = (UINTN)SM8550_UFS_HCI_MMIO_BASE;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
ShengUfsAllocateBuffer (
  IN  EDKII_UFS_HOST_CONTROLLER_PROTOCOL  *This,
  IN  EFI_ALLOCATE_TYPE                   Type,
  IN  EFI_MEMORY_TYPE                     MemoryType,
  IN  UINTN                               Pages,
  OUT VOID                                **HostAddress,
  IN  UINT64                              Attributes
  )
{
  EFI_PHYSICAL_ADDRESS  Addr;
  EFI_STATUS            Status;

  if (HostAddress == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  /* Allocate below 4 GiB for maximum UFSHCI DMA compatibility */
  Addr   = 0xFFFFFFFFULL;
  Status = gBS->AllocatePages (AllocateMaxAddress, MemoryType, Pages, &Addr);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  ZeroMem ((VOID *)(UINTN)Addr, EFI_PAGES_TO_SIZE (Pages));
  WriteBackInvalidateDataCacheRange ((VOID *)(UINTN)Addr, EFI_PAGES_TO_SIZE (Pages));
  *HostAddress = (VOID *)(UINTN)Addr;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
ShengUfsFreeBuffer (
  IN EDKII_UFS_HOST_CONTROLLER_PROTOCOL  *This,
  IN UINTN                               Pages,
  IN VOID                                *HostAddress
  )
{
  if (HostAddress == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  return gBS->FreePages ((EFI_PHYSICAL_ADDRESS)(UINTN)HostAddress, Pages);
}

STATIC
EFI_STATUS
EFIAPI
ShengUfsMap (
  IN     EDKII_UFS_HOST_CONTROLLER_PROTOCOL   *This,
  IN     EDKII_UFS_HOST_CONTROLLER_OPERATION  Operation,
  IN     VOID                                 *HostAddress,
  IN OUT UINTN                                *NumberOfBytes,
  OUT    EFI_PHYSICAL_ADDRESS                 *DeviceAddress,
  OUT    VOID                                 **Mapping
  )
{
  SHENG_UFS_MAP_INFO    *Info;
  EFI_PHYSICAL_ADDRESS  HostPhy;
  EFI_PHYSICAL_ADDRESS  BounceAddr;
  UINTN                 BouncePages;
  EFI_STATUS            Status;

  if ((HostAddress == NULL) || (NumberOfBytes == NULL) || (DeviceAddress == NULL) || (Mapping == NULL)) {
    return EFI_INVALID_PARAMETER;
  }
  Info = AllocateZeroPool (sizeof (SHENG_UFS_MAP_INFO));
  if (Info == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }
  HostPhy        = (EFI_PHYSICAL_ADDRESS)(UINTN)HostAddress;
  Info->HostAddr = HostPhy;
  Info->Bytes    = *NumberOfBytes;
  Info->Op       = Operation;

  if ((HostPhy + *NumberOfBytes) > 0x100000000ULL) {
    BouncePages = EFI_SIZE_TO_PAGES (*NumberOfBytes);
    if (BouncePages == 0) {
      BouncePages = 1;
    }
    BounceAddr = 0xFFFFFFFFULL;
    Status     = gBS->AllocatePages (AllocateMaxAddress, EfiBootServicesData, BouncePages, &BounceAddr);
    if (EFI_ERROR (Status)) {
      FreePool (Info);
      return Status;
    }
    Info->BounceAddr  = BounceAddr;
    Info->BouncePages = BouncePages;
    if (Operation != EdkiiUfsHcOperationBusMasterWrite) {
      CopyMem ((VOID *)(UINTN)BounceAddr, HostAddress, *NumberOfBytes);
    } else {
      ZeroMem ((VOID *)(UINTN)BounceAddr, *NumberOfBytes);
    }
    WriteBackInvalidateDataCacheRange ((VOID *)(UINTN)BounceAddr, *NumberOfBytes);
    MemoryFence ();
    *DeviceAddress = BounceAddr;
  } else {
    if (Operation == EdkiiUfsHcOperationBusMasterRead) {
      WriteBackDataCacheRange (HostAddress, *NumberOfBytes);
    } else {
      WriteBackInvalidateDataCacheRange (HostAddress, *NumberOfBytes);
    }
    MemoryFence ();
    *DeviceAddress = HostPhy;
  }

  *Mapping = Info;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
ShengUfsUnmap (
  IN EDKII_UFS_HOST_CONTROLLER_PROTOCOL  *This,
  IN VOID                                *Mapping
  )
{
  SHENG_UFS_MAP_INFO  *Info;

  if (Mapping == NULL) {
    return EFI_SUCCESS;
  }
  Info = (SHENG_UFS_MAP_INFO *)Mapping;
  if (Info->BounceAddr != 0) {
    InvalidateDataCacheRange ((VOID *)(UINTN)Info->BounceAddr, Info->Bytes);
    MemoryFence ();
    if (Info->Op != EdkiiUfsHcOperationBusMasterRead) {
      CopyMem ((VOID *)(UINTN)Info->HostAddr, (VOID *)(UINTN)Info->BounceAddr, Info->Bytes);
    }
    gBS->FreePages (Info->BounceAddr, Info->BouncePages);
  } else if (Info->Op != EdkiiUfsHcOperationBusMasterRead) {
    InvalidateDataCacheRange ((VOID *)(UINTN)Info->HostAddr, Info->Bytes);
  }
  MemoryFence ();
  FreePool (Info);
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
ShengUfsFlush (
  IN EDKII_UFS_HOST_CONTROLLER_PROTOCOL  *This
  )
{
  MemoryFence ();
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
ShengUfsMmioRead (
  IN     EDKII_UFS_HOST_CONTROLLER_PROTOCOL        *This,
  IN     EDKII_UFS_HOST_CONTROLLER_PROTOCOL_WIDTH  Width,
  IN     UINT64                                    Offset,
  IN     UINTN                                     Count,
  IN OUT VOID                                      *Buffer
  )
{
  UINTN  i;
  UINTN  Addr;

  if ((Buffer == NULL) || (Offset >= SM8550_UFS_HCI_MMIO_SIZE)) {
    return EFI_INVALID_PARAMETER;
  }
  Addr = (UINTN)(SM8550_UFS_HCI_MMIO_BASE + Offset);
  MemoryFence ();
  for (i = 0; i < Count; i++) {
    switch (Width) {
      case EfiUfsHcWidthUint8:
        ((UINT8 *)Buffer)[i] = MmioRead8 (Addr + i);
        break;
      case EfiUfsHcWidthUint16:
        ((UINT16 *)Buffer)[i] = MmioRead16 (Addr + i * 2);
        break;
      case EfiUfsHcWidthUint32:
        ((UINT32 *)Buffer)[i] = MmioRead32 (Addr + i * 4);
        break;
      case EfiUfsHcWidthUint64:
        ((UINT64 *)Buffer)[i] = MmioRead64 (Addr + i * 8);
        break;
      default:
        return EFI_INVALID_PARAMETER;
    }
  }
  MemoryFence ();
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
ShengUfsMmioWrite (
  IN     EDKII_UFS_HOST_CONTROLLER_PROTOCOL        *This,
  IN     EDKII_UFS_HOST_CONTROLLER_PROTOCOL_WIDTH  Width,
  IN     UINT64                                    Offset,
  IN     UINTN                                     Count,
  IN OUT VOID                                      *Buffer
  )
{
  UINTN  i;
  UINTN  Addr;

  if ((Buffer == NULL) || (Offset >= SM8550_UFS_HCI_MMIO_SIZE)) {
    return EFI_INVALID_PARAMETER;
  }
  Addr = (UINTN)(SM8550_UFS_HCI_MMIO_BASE + Offset);
  MemoryFence ();
  for (i = 0; i < Count; i++) {
    switch (Width) {
      case EfiUfsHcWidthUint8:
        MmioWrite8 (Addr + i, ((UINT8 *)Buffer)[i]);
        break;
      case EfiUfsHcWidthUint16:
        MmioWrite16 (Addr + i * 2, ((UINT16 *)Buffer)[i]);
        break;
      case EfiUfsHcWidthUint32:
        MmioWrite32 (Addr + i * 4, ((UINT32 *)Buffer)[i]);
        break;
      case EfiUfsHcWidthUint64:
        MmioWrite64 (Addr + i * 8, ((UINT64 *)Buffer)[i]);
        break;
      default:
        return EFI_INVALID_PARAMETER;
    }
  }
  MemoryFence ();
  return EFI_SUCCESS;
}

STATIC EDKII_UFS_HOST_CONTROLLER_PROTOCOL mShengUfsHc = {
  ShengUfsGetMmioBar,
  ShengUfsAllocateBuffer,
  ShengUfsFreeBuffer,
  ShengUfsMap,
  ShengUfsUnmap,
  ShengUfsFlush,
  ShengUfsMmioRead,
  ShengUfsMmioWrite
};

STATIC EDKII_UFS_HC_PLATFORM_PROTOCOL mShengUfsPlatform = {
  EDKII_UFS_HC_PLATFORM_PROTOCOL_VERSION,
  NULL,
  NULL,
  EdkiiUfsCardRefClkFreqObsolete,
  TRUE,  /* SkipHceReenable: preserve ABL live UFSHCI + QMP PHY state */
  TRUE   /* SkipLinkStartup: preserve ABL live UniPro gear link */
};

EFI_STATUS
EFIAPI
ShengUfsHcDxeEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_HANDLE  Handle = NULL;
  EFI_HANDLE  PlatHandle = NULL;
  EFI_STATUS  Status;
  EFI_STATUS  EvtStatus;
  UINT32      Cap, Ver, Hcs, Hce;

  Cap = MmioRead32 ((UINTN)(SM8550_UFS_HCI_MMIO_BASE + 0x00));
  Ver = MmioRead32 ((UINTN)(SM8550_UFS_HCI_MMIO_BASE + 0x08));
  Hcs = MmioRead32 ((UINTN)(SM8550_UFS_HCI_MMIO_BASE + 0x30));
  Hce = MmioRead32 ((UINTN)(SM8550_UFS_HCI_MMIO_BASE + 0x34));
  DEBUG ((DEBUG_ERROR, "ShengUfsHcDxe: CAP=%08x VER=%08x HCS=%08x HCE=%08x\n", Cap, Ver, Hcs, Hce));

  /* Stop ABL's old UTRL/UTMRL rings (0x60/0x80), mask IE (0x24), and clear IS (0x20) while keeping HCE=1 and UniPro link alive,
     so UfsPassThruDxe can safely reprogram UTRLBA/UTMRLBA without HCE=0 killing SM8550 QMP PHY! */
  ShengQuiesceUfsController ();

  Status = gBS->InstallProtocolInterface (
                  &PlatHandle,
                  &gEdkiiUfsHcPlatformProtocolGuid,
                  EFI_NATIVE_INTERFACE,
                  &mShengUfsPlatform
                  );
  DEBUG ((DEBUG_ERROR, "ShengUfsHcDxe: Install UfsHcPlatform(SkipHce+SkipLink) -> %r\n", Status));

  Status = gBS->InstallMultipleProtocolInterfaces (
                  &Handle,
                  &gEfiDevicePathProtocolGuid,
                  &mUfsDevicePath,
                  &gEdkiiUfsHostControllerProtocolGuid,
                  &mShengUfsHc,
                  NULL
                  );
  DEBUG ((DEBUG_ERROR, "ShengUfsHcDxe: Installed UFSHCI @ 0x%lx -> %r\n", SM8550_UFS_HCI_MMIO_BASE, Status));

  if (!EFI_ERROR (Status)) {
    EvtStatus = gBS->CreateEventEx (
                       EVT_NOTIFY_SIGNAL,
                       TPL_CALLBACK,
                       ShengUfsExitBootServices,
                       NULL,
                       &gEfiEventExitBootServicesGuid,
                       &mExitBootServicesEvent
                       );
    DEBUG ((DEBUG_ERROR, "ShengUfsHcDxe: ExitBootServices hook -> %r\n", EvtStatus));
  }

  return Status;
}
