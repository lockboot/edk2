/** @file
  PvUefiPei: publishes the PEI Read-Only Variable2 PPI, backed by GCE's paravirtual UEFI host-call
  interface (PvUefiLib). PEI-phase code that reads UEFI variables (e.g. measured boot) gets them from
  the hypervisor through this PPI instead of an in-guest variable store.

  Reconstructed from the published GCE TDX firmware (no vendor source; FILE_GUID matches the target
  PvUefiPei FFS). Replaces the F4 binary stand-in. See research/goog-edk2/tools/pvuefi-recon.md.
**/

#include <PiPei.h>
#include <Ppi/ReadOnlyVariable2.h>
#include <Library/PeiServicesLib.h>
#include <Library/DebugLib.h>
#include <Library/PvUefiLib.h>

//
// ReadOnlyVariable2 PPI shims: drop the PPI `This` pointer and forward to PvUefiLib.
//
STATIC
EFI_STATUS
EFIAPI
PvUefiPeiGetVariable (
  IN CONST EFI_PEI_READ_ONLY_VARIABLE2_PPI  *This,
  IN CONST CHAR16                           *VariableName,
  IN CONST EFI_GUID                         *VariableGuid,
  OUT UINT32                                *Attributes OPTIONAL,
  IN OUT UINTN                              *DataSize,
  OUT VOID                                  *Data OPTIONAL
  )
{
  return PvUefiGetVariable (
           (CHAR16 *)VariableName,
           (EFI_GUID *)VariableGuid,
           Attributes,
           DataSize,
           Data
           );
}

STATIC
EFI_STATUS
EFIAPI
PvUefiPeiGetNextVariableName (
  IN CONST EFI_PEI_READ_ONLY_VARIABLE2_PPI  *This,
  IN OUT UINTN                              *VariableNameSize,
  IN OUT CHAR16                             *VariableName,
  IN OUT EFI_GUID                           *VariableGuid
  )
{
  return PvUefiGetNextVariableName (VariableNameSize, VariableName, VariableGuid);
}

STATIC CONST EFI_PEI_READ_ONLY_VARIABLE2_PPI  mPvUefiReadOnlyVariable2Ppi = {
  PvUefiPeiGetVariable,
  PvUefiPeiGetNextVariableName
};

STATIC CONST EFI_PEI_PPI_DESCRIPTOR  mPvUefiPpiList = {
  (EFI_PEI_PPI_DESCRIPTOR_PPI | EFI_PEI_PPI_DESCRIPTOR_TERMINATE_LIST),
  &gEfiPeiReadOnlyVariable2PpiGuid,
  (VOID *)&mPvUefiReadOnlyVariable2Ppi
};

/**
  PvUefiPei entry point: install the Read-Only Variable2 PPI.
**/
EFI_STATUS
EFIAPI
PvUefiPeiEntryPoint (
  IN       EFI_PEI_FILE_HANDLE  FileHandle,
  IN CONST EFI_PEI_SERVICES     **PeiServices
  )
{
  return PeiServicesInstallPpi (&mPvUefiPpiList);
}
