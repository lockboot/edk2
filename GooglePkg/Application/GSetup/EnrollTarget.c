#include "GSetup.h"

//
// Enroll one target: open its subdir, iterate the cert files, set each.
//
EFI_STATUS
EFIAPI
EnrollTarget (
  IN EFI_FILE_PROTOCOL   *Root,
  IN GSETUP_CERT_TARGET  *Target
  )
{
  EFI_STATUS         Status;
  EFI_STATUS         Ret;
  EFI_FILE_PROTOCOL  *Subdir;
  EFI_FILE_INFO      *Info;
  BOOLEAN            NoFile;
  UINTN              Count;

  Subdir = NULL;
  Info   = NULL;
  NoFile = FALSE;
  Count  = 0;
  Ret    = EFI_INVALID_PARAMETER;

  Print (L"Looking for %s certificates...\n", Target->Name);

  Status = Root->Open (Root, &Subdir, Target->Name, EFI_FILE_MODE_READ, 0);
  if (Status == EFI_NOT_FOUND) {
    Print (L"No %s certificate directory found.\n", Target->Name);
    Ret = EFI_SUCCESS;
    goto Exit;
  }
  if (EFI_ERROR (Status)) {
    Print (L"Error: Dir %s not openable: %r\n", Status);
    Ret = Status;
    goto Exit;
  }

  Status = FileHandleFindFirstFile (Subdir, &Info);
  while (!EFI_ERROR (Status) && !NoFile) {
    if (StrCmp (Info->FileName, L".") != 0 && StrCmp (Info->FileName, L"..") != 0) {
      Count++;
      if ((StrCmp (Target->Name, L"PK") == 0) && (Count >= 2)) {
        Print (L"Error: Multiple PK certificates found.\n");
        goto Exit;
      }
      Print (L"Found cert file %s (%d bytes)\n", Info->FileName, Info->FileSize);
      if (ClassifyCert (Info) == 0) {
        Status = SetRawCert (Subdir, Target, Info);
        if (EFI_ERROR (Status)) {
          Print (L"Error: Failed to append bin cert, status: %r\n", Status);
        }
      } else {
        Status = SetWrappedCert (Subdir, Target, Info);
        if (EFI_ERROR (Status)) {
          Print (L"Error: Failed to append cert, status: %r\n", Status);
          Ret = Status;
          goto Exit;
        }
      }
    }
    Status = FileHandleFindNextFile (Subdir, Info, &NoFile);
  }

  if (EFI_ERROR (Status)) {
    Ret = Status;
    goto Exit;
  }
  Info = NULL;
  Ret  = Status;

Exit:
  if (Info != NULL) {
    FreePool (Info);
  }
  if (Subdir != NULL) {
    Subdir->Close (Subdir);
  }
  return Ret;
}
