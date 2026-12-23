/** @file
  PciCrsWhitelistLib: GCE PCI _CRS firmware data for the guest ACPI/PCI code.

  Reconstructed (semantic) from the published GCE firmware. See
  GooglePkg/Include/Library/PciCrsWhitelistLib.h.

  Copyright (c) 2024, Google LLC. All rights reserved.<BR>
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/PcdLib.h>
#include <Library/QemuFwCfgLib.h>
#include <Library/PciCrsWhitelistLib.h>

VOID
EFIAPI
PopulatePciCrsFirmwareData (
  OUT PCI_CRS_FIRMWARE_DATA  *Data
  )
{
  UINT64                Mmio32Base;
  UINT64                Mmio32Size;
  UINT64                Mmio64Base;
  UINT64                Mmio64Size;
  BOOLEAN               Mmio64AllocationMade;
  RETURN_STATUS         Status;
  FIRMWARE_CONFIG_ITEM  FwCfgItem;
  UINTN                 FwCfgSize;
  UINTN                 NumEntries;
  UINTN                 Index;
  UINT32                Entries[PCI_CRS_WHITELIST_MAX_ENTRIES * 2];

  //
  // 32-bit MMIO window. When no window is configured (Base == 0) the end and
  // length are reported as zero.
  //
  Mmio32Base              = PcdGet64 (PcdPciMmio32Base);
  Mmio32Size              = PcdGet64 (PcdPciMmio32Size);
  Data->PciWindow32Base   = Mmio32Base;
  Data->PciWindow32End    = (Mmio32Base != 0) ? (Mmio32Base + Mmio32Size - 1) : 0;
  Data->PciWindow32Length = (Mmio32Base != 0) ? Mmio32Size : 0;

  //
  // 64-bit MMIO window, reported only when it exists and the host-bridge driver
  // signalled that a 64-bit allocation was made.
  //
  Mmio64Base           = PcdGet64 (PcdPciMmio64Base);
  Mmio64AllocationMade = PcdGetBool (PcdPciMmio64GoogFlag);
  DEBUG ((DEBUG_INFO, "ACPI Pci64BitAllocationMade %d\n", Mmio64AllocationMade));

  if ((Mmio64Base != 0) && Mmio64AllocationMade) {
    Mmio64Size              = PcdGet64 (PcdPciMmio64Size);
    Data->PciWindow64Base   = Mmio64Base;
    Data->PciWindow64End    = Mmio64Base + Mmio64Size - 1;
    Data->PciWindow64Length = Mmio64Size;
  } else {
    Data->PciWindow64Base   = 0;
    Data->PciWindow64End    = 0;
    Data->PciWindow64Length = 0;
  }

  DEBUG ((
    DEBUG_INFO,
    "ACPI PciWindow32: Base=0x%08lx End=0x%08lx Length=0x%08lx\n",
    Data->PciWindow32Base,
    Data->PciWindow32End,
    Data->PciWindow32Length
    ));
  DEBUG ((
    DEBUG_INFO,
    "ACPI PciWindow64: Base=0x%08lx End=0x%08lx Length=0x%08lx\n",
    Data->PciWindow64Base,
    Data->PciWindow64End,
    Data->PciWindow64Length
    ));

  //
  // Host-supplied PCI resource whitelist (optional).
  //
  ZeroMem (Data->PciWhitelist, sizeof (Data->PciWhitelist));

  Status = QemuFwCfgFindFile ("etc/pci-crs-whitelist", &FwCfgItem, &FwCfgSize);
  if (!RETURN_ERROR (Status)) {
    DEBUG ((DEBUG_INFO, "%a: etc/pci-crs-whitelist provided, populating PCI CRS data.\n", __FUNCTION__));

    if ((FwCfgSize % sizeof (UINT64)) == 0) {
      NumEntries = FwCfgSize / sizeof (UINT64);

      if (NumEntries <= PCI_CRS_WHITELIST_MAX_ENTRIES) {
        QemuFwCfgSelectItem (FwCfgItem);
        QemuFwCfgReadBytes (FwCfgSize, Entries);

        for (Index = 0; Index < NumEntries; Index++) {
          UINT32  Base;
          UINT32  Length;

          Base   = Entries[Index * 2];
          Length = Entries[Index * 2 + 1];

          Data->PciWhitelist[Index].Base = Base;
          Data->PciWhitelist[Index].End  = Base + Length - 1;
        }
      } else {
        DEBUG ((
          DEBUG_ERROR,
          "%a: \"etc/pci-crs-whitelist\" has invalid number of entries: 0x%x, max entries: 0x%x, defaulting to ignore etc/pci-crs-whitelist behavior.\n",
          __FUNCTION__,
          NumEntries,
          PCI_CRS_WHITELIST_MAX_ENTRIES
          ));
      }
    } else {
      DEBUG ((
        DEBUG_ERROR,
        "%a: \"etc/pci-crs-whitelist\" has invalid size 0x%Lx, defaulting to ignore etc/pci-crs-whitelist behavior.\n",
        __FUNCTION__,
        (UINT64)FwCfgSize
        ));
    }
  } else {
    DEBUG ((DEBUG_INFO, "%a: etc/pci-crs-whitelist not provided by QEMU.\n", __FUNCTION__));
  }

  for (Index = 0; Index < PCI_CRS_WHITELIST_MAX_ENTRIES; Index++) {
    DEBUG ((
      DEBUG_INFO,
      "ACPI PciWhitelist %d: Base=0x%08x End=0x%08x\n",
      Index,
      Data->PciWhitelist[Index].Base,
      Data->PciWhitelist[Index].End
      ));
  }
}
