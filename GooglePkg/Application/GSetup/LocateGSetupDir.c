#include "GSetup.h"

//
// Find the (single) ESP that carries EFI\Google\GSetup.
//
EFI_STATUS
EFIAPI
LocateGSetupDir (
  OUT EFI_FILE_PROTOCOL  **DirOut,
  OUT EFI_HANDLE         *DeviceOut
  )
{
  EFI_STATUS         Status;
  EFI_STATUS         Result;
  EFI_HANDLE         *Handles = NULL;
  EFI_FILE_PROTOCOL  *Dir;
  UINTN              Count;
  UINTN              Index;
  EFI_STATUS         Found;

  *DirOut    = NULL;
  *DeviceOut = NULL;

  Status = gBS->LocateHandleBuffer (ByProtocol, &gEfiSimpleFileSystemProtocolGuid, NULL, &Count, &Handles);
  if (EFI_ERROR (Status)) {
    Result = Status;
    Print (L"Error locating file systems: %r\n", Status);
  } else {
    Result = EFI_INVALID_PARAMETER;
    Index  = 0;
    Found  = EFI_INVALID_PARAMETER;
    while (TRUE) {
      if (Index >= Count) {
        if (!EFI_ERROR (Found)) {
          return EFI_SUCCESS;
        }
        Print (L"Error: Could not find GSetup directory.\n");
        break;
      }
      if (!EFI_ERROR (OpenGSetupDirOnDevice (Handles[Index], &Dir))) {
        if (*DirOut != NULL) {
          Print (L"Error: Found multiple GSetup directories\n");
          Dir->Close (Dir);
          break;
        }
        *DirOut    = Dir;
        *DeviceOut = Handles[Index];
        Found      = EFI_SUCCESS;
      }
      Index++;
    }
  }

  if (*DirOut != NULL) {
    (*DirOut)->Close (*DirOut);
    *DirOut = NULL;
  }
  *DeviceOut = NULL;
  return Result;
}
