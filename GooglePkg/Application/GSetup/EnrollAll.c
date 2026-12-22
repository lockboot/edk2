#include "GSetup.h"

// Enrollment order: PK last so it locks Secure Boot only once everything else is in place.
STATIC GSETUP_CERT_TARGET mCertTargets[] = {
  { EFI_GLOBAL_VARIABLE,         L"KEK",      ATTR_AUTH_APPEND },
  { EFI_IMAGE_SECURITY_DATABASE_GUID, L"db",  ATTR_AUTH_APPEND },
  { EFI_IMAGE_SECURITY_DATABASE_GUID, L"dbx", ATTR_AUTH_APPEND },
  { { 0x605dab50, 0xe046, 0x4300, { 0xab, 0xb6, 0x3d, 0xd8, 0x10, 0xdd, 0x8b, 0x23 } }, L"MokList",  ATTR_MOK },
  { { 0x605dab50, 0xe046, 0x4300, { 0xab, 0xb6, 0x3d, 0xd8, 0x10, 0xdd, 0x8b, 0x23 } }, L"MokListX", ATTR_MOK },
  { EFI_GLOBAL_VARIABLE,         L"PK",       ATTR_AUTH_SET },
};
#define GSETUP_CERT_COUNT  (sizeof (mCertTargets) / sizeof (mCertTargets[0]))

//
// Enroll every target in order (PK last).
//
EFI_STATUS
EFIAPI
EnrollAll (
  IN EFI_FILE_PROTOCOL  *Root
  )
{
  EFI_STATUS  Status;
  UINTN       Index;

  Status = EFI_SUCCESS;
  for (Index = 0; Index < GSETUP_CERT_COUNT; Index++) {
    Status = EnrollTarget (Root, &mCertTargets[Index]);
    if (EFI_ERROR (Status)) {
      Print (L"Error: Loading certicates from %s: %r\n", mCertTargets[Index].Name, Status);
      break;
    }
  }
  return Status;
}
