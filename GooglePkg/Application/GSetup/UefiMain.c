#include "GSetup.h"

/**
  GSetup entry point.
**/
EFI_STATUS
EFIAPI
UefiMain (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS         Status;
  EFI_FILE_PROTOCOL  *Dir    = NULL;
  EFI_HANDLE         Device = NULL;
  BOOLEAN            Reboot;

  Reboot = FALSE;

  Print (L"GSetup Build: Fri Jan 10 09:00:00 2025\n");

  Status = LocateGSetupDir (&Dir, &Device);
  if (EFI_ERROR (Status)) {
    Print (L"Error: GSetup failed to find GSetup directory.\n");
    goto Exit;
  }

  Status = SetupBootOptions (Dir, Device);
  if (EFI_ERROR (Status)) {
    Print (L"Error: GSetup failed to setup Bootxxxx and BootOrder.\n");
  } else {
    Reboot = TRUE;
  }

  Print (L"Checking for presence of PK...\n");
  if (IsPkPresent ()) {
    Status = EFI_SECURITY_VIOLATION;
    Print (L"GSetup exiting as PK is already set.\n");
    goto Exit;
  }

  Status = EnrollAll (Dir);
  if (EFI_ERROR (Status)) {
    Print (L"Error: GSetup failed loading certs.\n");
    goto Exit;
  }
  Reboot = TRUE;

Exit:
  Print (L"Deleting GSetup boot entry: Boot0064\n");
  gRT->SetVariable (
         L"Boot0064",
         &gEfiGlobalVariableGuid,
         EFI_VARIABLE_NON_VOLATILE | EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS,
         0,
         NULL
         );

  if (Reboot) {
    Print (L"GSetup Rebooting System...\n");
    gRT->ResetSystem (EfiResetWarm, EFI_SUCCESS, 0, NULL);
  }

  if (Dir != NULL) {
    Dir->Close (Dir);
  }
  return Status;
}
