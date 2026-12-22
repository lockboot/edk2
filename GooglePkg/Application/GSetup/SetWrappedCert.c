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

  File   = NULL;
  Buffer = NULL;

  Status = Dir->Open (Dir, &File, Info->FileName, EFI_FILE_MODE_READ, 0);
  if (!EFI_ERROR (Status)) {
    Buffer = AllocatePool ((UINTN)Info->FileSize);
    if (Buffer == NULL) {
      Status = EFI_OUT_OF_RESOURCES;
    } else {
      Size   = (UINTN)Info->FileSize;
      Status = FileHandleRead (File, &Size, Buffer);
      if (EFI_ERROR (Status)) {
        Print (L"Error Reading File %s: %r\n", Target->Name, Status);
      } else {
        Status = WrapInSignatureList (&Buffer, &Size);
        if (EFI_ERROR (Status)) {
          Print (L"Error: Failed to prepend signature: %r\n", Status);
        } else {
          if ((Target->Attributes & EFI_VARIABLE_TIME_BASED_AUTHENTICATED_WRITE_ACCESS) != 0) {
            Status = WrapInAuthV2 (&Buffer, &Size);
          }
          if (EFI_ERROR (Status)) {
            Print (L"Error: Failed to prepend auth: %r\n", Status);
          } else {
            Status = gRT->SetVariable (Target->Name, &Target->VendorGuid, Target->Attributes, Size, Buffer);
            if (EFI_ERROR (Status)) {
              Print (L"Error Setting Variable %s: %r\n", Target->Name, Status);
            }
          }
        }
      }
    }
  }

  if (Buffer != NULL) {
    FreePool (Buffer);
  }
  if (File != NULL) {
    File->Close (File);
  }
  return Status;
}
