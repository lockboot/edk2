#include "GSetup.h"

//
// Is a .bin payload already an auth2-wrapped PKCS7 blob for our owner?
//
BOOLEAN
EFIAPI
IsAlreadyAuth2 (
  IN UINT8  *Data,
  IN UINTN  Size
  )
{
  EFI_VARIABLE_AUTHENTICATION_2  *Auth;

  Auth = (EFI_VARIABLE_AUTHENTICATION_2 *)Data;
  if ((Size >= sizeof (EFI_VARIABLE_AUTHENTICATION_2)) &&
      (Auth->AuthInfo.Hdr.wCertificateType == WIN_CERT_TYPE_EFI_GUID)) {
    return CompareGuid (&Auth->AuthInfo.CertType, &gEfiCertPkcs7Guid) != 0;
  }
  return FALSE;
}
