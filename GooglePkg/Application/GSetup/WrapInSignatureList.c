#include "GSetup.h"

// SignatureOwner stamped into wrapped EFI_SIGNATURE_LISTs: d281fad2-8d88-47a4-9792-5baa47bb1b89
EFI_GUID mSigOwnerGuid =
  { 0xd281fad2, 0x8d88, 0x47a4, { 0x97, 0x92, 0x5b, 0xaa, 0x47, 0xbb, 0x1b, 0x89 } };

//
// Wrap a raw cert payload in an EFI_SIGNATURE_LIST (type X509, one EFI_SIGNATURE_DATA entry whose
// owner is mSigOwnerGuid). *Data/*Size are reallocated to the wrapped form.
//
EFI_STATUS
EFIAPI
WrapInSignatureList (
  IN OUT UINT8  **Data,
  IN OUT UINTN  *Size
  )
{
  UINTN              NewSize;
  EFI_SIGNATURE_LIST *List;

  NewSize = *Size + (sizeof (EFI_SIGNATURE_LIST) + sizeof (EFI_GUID)); // header + signature owner
  List    = AllocateZeroPool (NewSize);
  if (List == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Print (L"Prepend siglist - in size = %d out size = %d delta = %d\n", *Size, NewSize, NewSize - *Size);

  List->SignatureType       = gEfiCertX509Guid;
  List->SignatureListSize   = (UINT32)NewSize;
  List->SignatureHeaderSize = 0;
  List->SignatureSize       = (UINT32)(*Size + sizeof (EFI_GUID));
  *(EFI_GUID *)(List + 1)   = mSigOwnerGuid;
  gBS->CopyMem ((UINT8 *)(List + 1) + sizeof (EFI_GUID), *Data, *Size);

  FreePool (*Data);
  *Data = (UINT8 *)List;
  *Size = NewSize;
  return EFI_SUCCESS;
}
