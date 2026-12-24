#include "GSetup.h"

//
// Write BootOrder = [0, 1, ..., Count-1].
//
EFI_STATUS
EFIAPI
WriteBootOrder (
  IN UINTN  Count
  )
{
  EFI_STATUS  Status;
  UINT16      *Order;
  UINTN       Size;
  UINTN       Index;

  if (Count == 0) {
    Print (L"Error no boot options found in Boot file\n");
    return EFI_INVALID_PARAMETER;
  }

  Size  = Count * sizeof (UINT16);
  Order = AllocateZeroPool (Size);
  if (Order == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }
  for (Index = 0; Index < Count; Index++) {
    Order[Index] = (UINT16)Index;
  }

  Status = gRT->SetVariable (
                  L"BootOrder",
                  &gEfiGlobalVariableGuid,
                  EFI_VARIABLE_NON_VOLATILE | EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS,
                  Size,
                  Order
                  );
  if (EFI_ERROR (Status)) {
    Print (L"Error Setting Variable BootOrder: %r\n", Status);
  }
  FreePool (Order);
  return Status;
}
