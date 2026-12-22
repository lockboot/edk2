#include "GSetup.h"

//
// Open EFI\Google\GSetup on one file-system device. Returns the opened directory handle.
//
EFI_STATUS
EFIAPI
OpenGSetupDirOnDevice (
  IN  EFI_HANDLE         Device,
  OUT EFI_FILE_PROTOCOL  **DirOut
  )
{
  EFI_STATUS                      Status;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *Fs;
  EFI_FILE_PROTOCOL               *Root;
  CHAR16                          *Text;

  Fs   = NULL;
  Root = NULL;

  Status = gBS->OpenProtocol (
                  Device,
                  &gEfiSimpleFileSystemProtocolGuid,
                  (VOID **)&Fs,
                  gImageHandle,
                  NULL,
                  EFI_OPEN_PROTOCOL_GET_PROTOCOL
                  );

  Text = ConvertDevicePathToText (DevicePathFromHandle (Device), TRUE, TRUE);

  if (EFI_ERROR (Status)) {
    Print (L"Error opening file system on %s: %r\n", Text, Status);
  } else {
    Status = Fs->OpenVolume (Fs, &Root);
    if (EFI_ERROR (Status)) {
      Print (L"Error opening volume on %s: %r\n", Text, Status);
    } else {
      Status = Root->Open (Root, DirOut, GSETUP_DIR_PATH, EFI_FILE_MODE_READ, 0);
      if (!EFI_ERROR (Status)) {
        Print (L"Located GSetup directory on %s device\n", Text);
      }
    }
  }

  if (Root != NULL) {
    Root->Close (Root);
  }
  if (Fs != NULL) {
    gBS->CloseProtocol (Device, &gEfiSimpleFileSystemProtocolGuid, gImageHandle, NULL);
  }
  if (Text != NULL) {
    FreePool (Text);
  }
  return Status;
}
