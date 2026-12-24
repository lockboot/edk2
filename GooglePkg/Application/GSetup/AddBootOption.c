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
  Status = EFI_INVALID_PARAMETER;
  if (Dp == NULL) {
    Print (L"Invalid boot specifier: %s", Line);
    goto Exit;
  }

  DpText = ConvertDevicePathToText (Dp, TRUE, TRUE);
  if (DpText == NULL) {
    Print (L"Failed to print boot specifier: %s", Line);
    goto FreeDp;
  }

  Print (L"Adding Boot%04x:\n\tDescription: %s\n\tDevicePath: %s\n", Index, Line, DpText);
  FreePool (DpText);

  DescSize = StrSize (Line);
  Total    = DescSize + GetDevicePathSize (Dp) + 8;
  Option   = AllocateZeroPool (Total);
  if (Option == NULL) {
    Status = EFI_OUT_OF_RESOURCES;
    goto FreeDp;
  }

  *(UINT16 *)(Option + 4)   = (UINT16)GetDevicePathSize (Dp);
  *(UINT32 *)Option         = LOAD_OPTION_ACTIVE;
  gBS->CopyMem (Option + 6, Line, StrSize (Line));
  gBS->CopyMem (Option + StrLen (Line) * 2 + 8, Dp, *(UINT16 *)(Option + 4));

  Name = CatSPrint (NULL, L"Boot%04x", Index);
  if (Name == NULL) {
    Status = EFI_OUT_OF_RESOURCES;
    goto FreeOption;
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

FreeOption:
  FreePool (Option);
FreeDp:
  FreePool (Dp);
Exit:
  return Status;
}
