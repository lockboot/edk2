#include "GSetup.h"

//
// Parse the "Boot" descriptor file and set up Boot#### / BootOrder.
//
EFI_STATUS
EFIAPI
SetupBootOptions (
  IN EFI_FILE_PROTOCOL  *Dir,
  IN EFI_HANDLE         Device
  )
{
  EFI_STATUS         Status;
  EFI_FILE_PROTOCOL  *BootFile;
  CHAR16             *Line;
  UINTN              LineSize;
  BOOLEAN            Ascii;
  UINTN              Count;
  UINTN              Size;

  Status = EFI_INVALID_PARAMETER;

  Size = 0;
  if (gRT->GetVariable (L"BootOrder", &gEfiGlobalVariableGuid, NULL, &Size, NULL) == EFI_BUFFER_TOO_SMALL) {
    Print (L"Warning: Overwriting existing BootOption variable\n");
  }

  Status = Dir->Open (Dir, &BootFile, GSETUP_BOOT_FILE, EFI_FILE_MODE_READ, 0);
  if (EFI_ERROR (Status)) {
    Print (L"Error opening Boot file: %r\n", Status);
    return Status;
  }

  Line = AllocatePool (0x400);
  if (Line == NULL) {
    BootFile->Close (BootFile);
    return EFI_OUT_OF_RESOURCES;
  }

  Count = 0;
  while (TRUE) {
    if (FileHandleEof (BootFile) || Count > GSETUP_MAX_BOOT - 1) {
      if (Count == 0) {
        Print (L"No entries found in boot file - missing new line?\n");
        break;
      }
      Status = WriteBootOrder (Count);
      break;
    }

    LineSize = 0x400;
    Ascii    = FALSE;
    Status   = FileHandleReadLine (BootFile, Line, &LineSize, FALSE, &Ascii);
    if (EFI_ERROR (Status)) {
      break;
    }
    if (Line[0] == L'\0' || Line[0] == L'#') {
      continue;
    }
    Status = AddBootOption (Device, Count, Line);
    if (EFI_ERROR (Status)) {
      break;
    }
    Count++;
  }

  BootFile->Close (BootFile);
  FreePool (Line);
  return Status;
}
