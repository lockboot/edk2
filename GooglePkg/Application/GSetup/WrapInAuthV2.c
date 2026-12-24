#include "GSetup.h"

//
// Wrap a payload in an EFI_VARIABLE_AUTHENTICATION_2 descriptor (timestamp + PKCS7 cert header).
//
EFI_STATUS
EFIAPI
WrapInAuthV2 (
  IN OUT UINT8  **Data,
  IN OUT UINTN  *Size
  )
{
  UINTN                          NewSize;
  EFI_VARIABLE_AUTHENTICATION_2  *Auth;
  EFI_STATUS                     Status;

  NewSize = *Size + sizeof (EFI_VARIABLE_AUTHENTICATION_2);
  Print (L"Prepend auth2 - in size = %d out size = %d delta = %d\n", *Size, NewSize, sizeof (EFI_VARIABLE_AUTHENTICATION_2));
  Auth    = AllocateZeroPool (NewSize);
  if (Auth == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Status = gRT->GetTime (&Auth->TimeStamp, NULL);
  if (EFI_ERROR (Status)) {
    FreePool (Auth);
    return Status;
  }
  Auth->TimeStamp.Nanosecond = 0;
  Auth->TimeStamp.TimeZone   = 0;
  Auth->TimeStamp.Daylight   = 0;
  Auth->TimeStamp.Pad2       = 0;
  Auth->TimeStamp.Pad1       = 0;
  Auth->AuthInfo.Hdr.wRevision        = 0x0200;
  Auth->AuthInfo.Hdr.wCertificateType = WIN_CERT_TYPE_EFI_GUID;
  Auth->AuthInfo.CertType             = gEfiCertPkcs7Guid;
  Auth->AuthInfo.Hdr.dwLength         = sizeof (WIN_CERTIFICATE_UEFI_GUID); // 0x1c
  gBS->CopyMem ((UINT8 *)Auth + sizeof (EFI_VARIABLE_AUTHENTICATION_2), *Data, *Size);

  FreePool (*Data);
  *Data = (UINT8 *)Auth;
  *Size = NewSize;
  return EFI_SUCCESS;
}
