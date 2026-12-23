#include "GSetup.h"

//
// Classify a cert file by its name: 0 if it ends in ".bin" (raw auth payload), else 2 (cert to wrap).
//
UINT32
EFIAPI
ClassifyCert (
  IN EFI_FILE_INFO  *Info
  )
{
  UINTN  Len;

  Len = StrLen (Info->FileName);
  if (Len < 4) {
    return 2;
  }
  return (StrCmp (Info->FileName + Len - 4, L".bin") != 0) ? 2 : 0;
}
