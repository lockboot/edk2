#include "GSetup.h"

//
// Enroll a cert file that must be wrapped: EFI_SIGNATURE_LIST and, for time-authenticated targets,
// an EFI_VARIABLE_AUTHENTICATION_2 descriptor, before SetVariable.
//
EFI_STATUS
EFIAPI
SetWrappedCert (
  IN EFI_FILE_PROTOCOL    *Dir,
  IN GSETUP_CERT_TARGET   *Target,
  IN EFI_FILE_INFO        *Info
  )
{
  EFI_STATUS         Status;
  UINTN              Size;
  UINT8              *Buffer;
  EFI_FILE_PROTOCOL  *File;

  Buffer = NULL;
  File   = NULL;

  Status = Dir->Open (Dir, &File, Info->FileName, EFI_FILE_MODE_READ, 0);
  if (EFI_ERROR (Status)) {
    goto Exit;
  }

  Size   = (UINTN)Info->FileSize;
  Buffer = AllocatePool (Size);
  if (Buffer == NULL) {
    Status = EFI_OUT_OF_RESOURCES;
    goto Exit;
  }

  Status = FileHandleRead (File, &Size, Buffer);
  if (EFI_ERROR (Status)) {
    Print (L"Error Reading File %s: %r\n", Target->Name, Status);
    goto Exit;
  }

  Status = WrapInSignatureList (&Buffer, &Size);
  if (EFI_ERROR (Status)) {
    Print (L"Error: Failed to prepend signature: %r\n", Status);
    goto Exit;
  }

  if ((Target->Attributes & EFI_VARIABLE_TIME_BASED_AUTHENTICATED_WRITE_ACCESS) != 0) {
    Status = WrapInAuthV2 (&Buffer, &Size);
    if (EFI_ERROR (Status)) {
      Print (L"Error: Failed to prepend auth: %r\n", Status);
      goto Exit;
    }
  }

  Status = gRT->SetVariable (Target->Name, &Target->VendorGuid, Target->Attributes, Size, Buffer);
  if (EFI_ERROR (Status)) {
    Print (L"Error Setting Variable %s: %r\n", Target->Name, Status);
    goto Exit;
  }
  return EFI_SUCCESS;

Exit:
  if (Buffer != NULL) {
    FreePool (Buffer);
  }
  if (File != NULL) {
    File->Close (File);
  }
  return Status;
}
