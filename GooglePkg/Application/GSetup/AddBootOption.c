#include "GSetup.h"

//
// Create one Boot#### option from a descriptor line. A line starting with '\' is a file path on the
// boot device (FileDevicePath); otherwise it is a device-path text (ConvertTextToDevicePath). The
// line text is used as the load-option Description.
//
EFI_STATUS
EFIAPI
AddBootOption (
  IN  EFI_HANDLE  Device,
  IN  UINTN       Index,
  IN  CHAR16      *Line
  )
{
  EFI_STATUS                Status;
  EFI_DEVICE_PATH_PROTOCOL  *Dp;
  CHAR16                    *DpText;
  UINTN                     DescSize;
  UINTN                     Total;
  UINT8                     *Option;
  CHAR16                    *Name;

  if (Line[0] == L'\\') {
    Dp = FileDevicePath (Device, Line);
  } else {
    Dp = ConvertTextToDevicePath (Line);
  }
  if (Dp == NULL) {
    Print (L"Invalid boot specifier: %s\n", Line);
    return EFI_INVALID_PARAMETER;
  }

  DpText = ConvertDevicePathToText (Dp, TRUE, TRUE);
  if (DpText == NULL) {
    Print (L"Failed to print boot specifier: %s\n", Line);
    FreePool (Dp);
    return EFI_INVALID_PARAMETER;
  }

  Print (L"Adding Boot%04x:\n\tDescription: %s\n\tDevicePath: %s\n", Index, Line, DpText);
  FreePool (DpText);

  DescSize = StrSize (Line);
  Total    = DescSize + GetDevicePathSize (Dp) + 8;
  Option   = AllocatePool (Total);
  if (Option == NULL) {
    FreePool (Dp);
    return EFI_OUT_OF_RESOURCES;
  }

  *(UINT16 *)(Option + 4)   = (UINT16)GetDevicePathSize (Dp);  // FilePathListLength
  *(UINT32 *)Option         = LOAD_OPTION_ACTIVE;              // Attributes
  gBS->CopyMem (Option + 6, Line, StrSize (Line));                  // Description
  gBS->CopyMem (Option + StrLen (Line) * 2 + 8, Dp, *(UINT16 *)(Option + 4)); // FilePathList

  Name = CatSPrint (NULL, L"Boot%04x", Index);
  if (Name == NULL) {
    FreePool (Option);
    FreePool (Dp);
    return EFI_OUT_OF_RESOURCES;
  }

  Status = gRT->SetVariable (
                  Name,
                  &gEfiGlobalVariableGuid,
                  EFI_VARIABLE_NON_VOLATILE | EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS,
                  Total,
                  Option
                  );
  if (EFI_ERROR (Status)) {
    Print (L"Error Setting Variable %s: %r\n", Name, Status);
  }
  FreePool (Name);
  FreePool (Option);
  FreePool (Dp);
  return Status;
}
