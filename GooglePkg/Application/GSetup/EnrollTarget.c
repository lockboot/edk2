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
  EFI_FILE_PROTOCOL  *Subdir;
  EFI_FILE_INFO      *Info;
  BOOLEAN            NoFile;
  UINTN              Count;

  Info   = NULL;
  NoFile = FALSE;
  Count  = 0;
  Status = EFI_INVALID_PARAMETER;

  Print (L"Looking for %s certificates...\n", Target->Name);

  Status = Root->Open (Root, &Subdir, Target->Name, EFI_FILE_MODE_READ, 0);
  if (Status == EFI_NOT_FOUND) {
    Print (L"No %s certificate directory found.\n", Target->Name);
    return EFI_SUCCESS;
  }
  if (EFI_ERROR (Status)) {
    Print (L"Error: Dir %s not openable: %r\n", Target->Name, Status);
    return Status;
  }

  Status = FileHandleFindFirstFile (Subdir, &Info);
  while (!EFI_ERROR (Status) && !NoFile) {
    if (StrCmp (Info->FileName, L".") != 0 && StrCmp (Info->FileName, L"..") != 0) {
      Count++;
      if ((StrCmp (Target->Name, L"PK") == 0) & (Count >= 2)) {
        Print (L"Error: Multiple PK certificates found.\n");
        break;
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
          break;
        }
      }
    }
    Status = FileHandleFindNextFile (Subdir, Info, &NoFile);
  }

  if (Info != NULL) {
    FreePool (Info);
  }
  Subdir->Close (Subdir);
  return Status;
}
