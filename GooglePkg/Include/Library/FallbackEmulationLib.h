/** @file
  FallbackEmulationLib: GCE emulation of shim's fallback.efi in the boot manager.

  Reconstructed from the published GCE TDX firmware (BdsDxe; semantic, not byte-identical).
  The library class name and the function name are ours; the image does not reveal them.
**/

#ifndef FALLBACK_EMULATION_LIB_H_
#define FALLBACK_EMULATION_LIB_H_

#include <Uefi.h>

/**
  GCE: if the host offers the PvUefi fallback-emulation feature, look for exactly one
  \EFI\<vendor>\BOOTX64.CSV (or BOOT.CSV) on the one file system that has an \EFI directory,
  and add the boot option it describes at the front of BootOrder, provided the CSV's target
  matches \EFI\BOOT\BOOTX64.EFI (same size, same first 4000 bytes) and \EFI\BOOT\FBX64.EFI
  exists. Errors are logged and otherwise ignored.
**/
VOID
EFIAPI
EmulateFallbackShim (
  VOID
  );

#endif // FALLBACK_EMULATION_LIB_H_
