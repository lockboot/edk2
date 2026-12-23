/** @file
  PciCrsWhitelistLib: GCE PCI _CRS firmware data for the guest ACPI/PCI code.

  Reconstructed from the published GCE firmware (no vendor source). Collects the
  32-bit and 64-bit PCI MMIO windows (from the OvmfPkg MMIO PCDs) and an
  optional host-supplied PCI resource whitelist read from the fw_cfg file
  "etc/pci-crs-whitelist", for use when emitting the PCI root bridge _CRS and
  when allocating PCI resources. The same reader appears in GCE's
  QemuFwCfgAcpiPlatform and PciHostBridgeDxe, so it lives in one library.

  Copyright (c) 2024, Google LLC. All rights reserved.<BR>
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef PCI_CRS_WHITELIST_LIB_H_
#define PCI_CRS_WHITELIST_LIB_H_

#include <Uefi/UefiBaseType.h>

//
// Maximum number of whitelist entries carried in "etc/pci-crs-whitelist".
//
#define PCI_CRS_WHITELIST_MAX_ENTRIES  11

//
// One host-whitelisted PCI resource window, stored as an inclusive range.
//
typedef struct {
  UINT32    Base;
  UINT32    End;   // Base + Length - 1
} PCI_CRS_WHITELIST_ENTRY;

//
// PCI _CRS firmware data: the platform MMIO windows plus the host whitelist.
//
typedef struct {
  UINT64                     PciWindow32Base;
  UINT64                     PciWindow32End;
  UINT64                     PciWindow32Length;
  UINT64                     PciWindow64Base;
  UINT64                     PciWindow64End;
  UINT64                     PciWindow64Length;
  PCI_CRS_WHITELIST_ENTRY    PciWhitelist[PCI_CRS_WHITELIST_MAX_ENTRIES];
} PCI_CRS_FIRMWARE_DATA;

/**
  Populate the PCI _CRS firmware data.

  Fills the 32-bit and 64-bit MMIO window fields from the platform PCDs (the
  64-bit window only when PcdPciMmio64Base is set and PcdPciMmio64GoogFlag is
  TRUE), then zeroes the whitelist and, if the fw_cfg file
  "etc/pci-crs-whitelist" is present and well-formed (a multiple of 8 bytes and
  no more than PCI_CRS_WHITELIST_MAX_ENTRIES {UINT32 base, UINT32 length}
  pairs), converts each pair into an inclusive {Base, End} entry. Malformed or
  absent input leaves the whitelist zeroed.

  @param[out]  Data  The firmware data structure to populate.
**/
VOID
EFIAPI
PopulatePciCrsFirmwareData (
  OUT PCI_CRS_FIRMWARE_DATA  *Data
  );

#endif // PCI_CRS_WHITELIST_LIB_H_
