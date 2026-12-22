#include "GSetup.h"

//
// Is the platform key already set?  GetVariable returns EFI_BUFFER_TOO_SMALL when it exists.
//
BOOLEAN
EFIAPI
IsPkPresent (
  VOID
  )
{
  UINTN       Size;
  EFI_STATUS  Status;

  Size   = 0;
  Status = gRT->GetVariable (L"PK", &gEfiGlobalVariableGuid, NULL, &Size, NULL);
  return (BOOLEAN)(Status == EFI_BUFFER_TOO_SMALL);
}
