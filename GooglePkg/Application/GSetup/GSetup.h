/** @file
  Shared declarations for the reconstructed GCE GSetup provisioning application.

  GSetup is built from one .c file per function (matching the target's external-symbol, isolated-
  compilation codegen and .text layout). This header carries the includes, macros, the enrollment-
  target struct, and cross-file prototypes. Globals live in their sole user's .c.
**/

#ifndef GSETUP_H_
#define GSETUP_H_

#include <Uefi.h>
#include <Guid/GlobalVariable.h>
#include <Guid/ImageAuthentication.h>
#include <Protocol/SimpleFileSystem.h>
#include <Protocol/DevicePath.h>
#include <Protocol/LoadedImage.h>
#include <Library/UefiApplicationEntryPoint.h>
#include <Library/UefiLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/DevicePathLib.h>
#include <Library/FileHandleLib.h>

#define GSETUP_DIR_PATH   L"EFI\\Google\\GSetup"
#define GSETUP_BOOT_FILE  L"Boot"
#define GSETUP_MAX_BOOT   100

//
// One Secure Boot / MOK enrollment target.
//
typedef struct {
  EFI_GUID    VendorGuid;
  CHAR16      *Name;
  UINT32      Attributes;
} GSETUP_CERT_TARGET;

#define ATTR_AUTH_APPEND  (EFI_VARIABLE_NON_VOLATILE | EFI_VARIABLE_BOOTSERVICE_ACCESS | \
                           EFI_VARIABLE_RUNTIME_ACCESS | EFI_VARIABLE_TIME_BASED_AUTHENTICATED_WRITE_ACCESS | \
                           EFI_VARIABLE_APPEND_WRITE)                                   // 0x67
#define ATTR_AUTH_SET     (EFI_VARIABLE_NON_VOLATILE | EFI_VARIABLE_BOOTSERVICE_ACCESS | \
                           EFI_VARIABLE_RUNTIME_ACCESS | EFI_VARIABLE_TIME_BASED_AUTHENTICATED_WRITE_ACCESS) // 0x27
#define ATTR_MOK          (EFI_VARIABLE_NON_VOLATILE | EFI_VARIABLE_BOOTSERVICE_ACCESS) // 0x03

EFI_STATUS EFIAPI OpenGSetupDirOnDevice (IN EFI_HANDLE Device, OUT EFI_FILE_PROTOCOL **DirOut);
EFI_STATUS EFIAPI LocateGSetupDir (OUT EFI_FILE_PROTOCOL **DirOut, OUT EFI_HANDLE *DeviceOut);
EFI_STATUS EFIAPI AddBootOption (IN EFI_HANDLE Device, IN UINTN Index, IN CHAR16 *Line);
EFI_STATUS EFIAPI WriteBootOrder (IN UINTN Count);
EFI_STATUS EFIAPI SetupBootOptions (IN EFI_FILE_PROTOCOL *Dir, IN EFI_HANDLE Device);
UINT32 EFIAPI ClassifyCert (IN EFI_FILE_INFO *Info);
BOOLEAN EFIAPI IsAlreadyAuth2 (IN UINT8 *Data, IN UINTN Size);
EFI_STATUS EFIAPI WrapInAuthV2 (IN OUT UINT8 **Data, IN OUT UINTN *Size);
EFI_STATUS EFIAPI WrapInSignatureList (IN OUT UINT8 **Data, IN OUT UINTN *Size);
EFI_STATUS EFIAPI SetRawCert (IN EFI_FILE_PROTOCOL *Dir, IN GSETUP_CERT_TARGET *Target, IN EFI_FILE_INFO *Info);
EFI_STATUS EFIAPI SetWrappedCert (IN EFI_FILE_PROTOCOL *Dir, IN GSETUP_CERT_TARGET *Target, IN EFI_FILE_INFO *Info);
EFI_STATUS EFIAPI EnrollTarget (IN EFI_FILE_PROTOCOL *Root, IN GSETUP_CERT_TARGET *Target);
EFI_STATUS EFIAPI EnrollAll (IN EFI_FILE_PROTOCOL *Root);
BOOLEAN EFIAPI IsPkPresent (VOID);

#endif // GSETUP_H_
