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
  EFI_STATUS         Ret;
  EFI_FILE_PROTOCOL  *BootFile;
  CHAR16             *Line;
  BOOLEAN            Ascii;
  UINTN              Count;
  UINTN              Size;

  Ret      = EFI_INVALID_PARAMETER;
  BootFile = NULL;
  Line     = NULL;

  Size = 0;
  if (gRT->GetVariable (L"BootOrder", &gEfiGlobalVariableGuid, NULL, &Size, NULL) == EFI_BUFFER_TOO_SMALL) {
    Print (L"Warning: Overwriting existing BootOption variable\n");
  }

  Status = Dir->Open (Dir, &BootFile, GSETUP_BOOT_FILE, EFI_FILE_MODE_READ, 0);
  if (EFI_ERROR (Status)) {
    Print (L"Error opening Boot file: %r\n", Status);
    Ret = Status;
    goto Exit;
  }

  Size = 0x400;
  Line = AllocateZeroPool (Size);
  if (Line == NULL) {
    Ret = EFI_OUT_OF_RESOURCES;
    goto Exit;
  }

  Count = 0;
  while (!FileHandleEof (BootFile) && Count < GSETUP_MAX_BOOT) {
    Size   = 0x400;
    Status = FileHandleReadLine (BootFile, Line, &Size, FALSE, &Ascii);
    if (EFI_ERROR (Status)) {
      Ret = Status;
      goto Exit;
    }
    if (Line[0] == L'\0' || Line[0] == L'#') {
      continue;
    }
    Status = AddBootOption (Device, Count, Line);
    if (EFI_ERROR (Status)) {
      Ret = Status;
      goto Exit;
    }
    Count++;
  }

  if (Count == 0) {
    Print (L"No entries found in boot file - missing new line?\n");
    goto Exit;
  }
  Ret = WriteBootOrder (Count);

Exit:
  if (BootFile != NULL) {
    BootFile->Close (BootFile);
  }
  if (Line != NULL) {
    FreePool (Line);
  }
  return Ret;
}
