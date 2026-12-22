#include "GSetup.h"

//
// Enroll a raw ".bin" cert file: it must already be an auth2-wrapped payload, set directly.
//
EFI_STATUS
EFIAPI
SetRawCert (
  IN EFI_FILE_PROTOCOL    *Dir,
  IN GSETUP_CERT_TARGET   *Target,
  IN EFI_FILE_INFO        *Info
  )
{
  EFI_STATUS         Status;
  UINTN              Size;
  UINT8              *Buffer;
  EFI_FILE_PROTOCOL  *File;

  File = NULL;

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
      } else if (!IsAlreadyAuth2 (Buffer, Size)) {
        Print (L"Error, unexpected cert binary format\n");
      } else {
        Status = gRT->SetVariable (Target->Name, &Target->VendorGuid, Target->Attributes, Size, Buffer);
        if (EFI_ERROR (Status)) {
          Print (L"Error, setting Variable %s: %r\n", Target->Name, Status);
        }
      }
      FreePool (Buffer);
    }
  }

  if (File != NULL) {
    File->Close (File);
  }
  return Status;
}
