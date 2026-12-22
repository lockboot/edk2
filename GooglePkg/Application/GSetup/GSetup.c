/** @file
  Reconstructed source for GCE's GSetup Secure Boot provisioning application.

  Reverse-engineered from the published GCE TDX firmware (DEBUG_CLANGDWARF build). Names are ours;
  behaviour and layout are the evidence. See research/goog-edk2/work/gsetup/RECON.md.

  Flow: locate EFI\Google\GSetup on an ESP, set up boot options from the "Boot" descriptor file,
  check whether PK is already set (exit if so), otherwise enroll KEK/db/dbx/MokList/MokListX then PK
  from the per-type subdirectories, delete Boot0064, and reboot on failure.

  Function definitions are ordered to match the target module's .text layout (callees before callers).
**/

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

//
// Custom vendor GUIDs (not in any edk2 .dec).
//
// Shim MOK list owner: 605dab50-e046-4300-abb6-3dd810dd8b23
STATIC CONST EFI_GUID mMokOwnerGuid =
  { 0x605dab50, 0xe046, 0x4300, { 0xab, 0xb6, 0x3d, 0xd8, 0x10, 0xdd, 0x8b, 0x23 } };
// SignatureOwner stamped into wrapped EFI_SIGNATURE_LISTs: d281fad2-8d88-47a4-9792-5baa47bb1b89
STATIC CONST EFI_GUID mSigOwnerGuid =
  { 0xd281fad2, 0x8d88, 0x47a4, { 0x97, 0x92, 0x5b, 0xaa, 0x47, 0xbb, 0x1b, 0x89 } };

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

//
// Enrollment order: PK last so it locks Secure Boot only once everything else is in place.
//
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
// Open EFI\Google\GSetup on one file-system device. Returns the opened directory handle.
//
STATIC
EFI_STATUS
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

  Text = ConvertDevicePathToText (DevicePathFromHandle (Device), FALSE, FALSE);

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

//
// Find the (single) ESP that carries EFI\Google\GSetup.
//
STATIC
EFI_STATUS
LocateGSetupDir (
  OUT EFI_FILE_PROTOCOL  **DirOut,
  OUT EFI_HANDLE         *DeviceOut
  )
{
  EFI_STATUS  Status;
  EFI_HANDLE  *Handles;
  UINTN       Count;
  UINTN       Index;
  EFI_STATUS  Found;

  *DirOut    = NULL;
  *DeviceOut = NULL;

  Status = gBS->LocateHandleBuffer (ByProtocol, &gEfiSimpleFileSystemProtocolGuid, NULL, &Count, &Handles);
  if (EFI_ERROR (Status)) {
    Print (L"Error locating file systems: %r\n", Status);
    return Status;
  }

  Found = EFI_NOT_FOUND;
  for (Index = 0; Index < Count; Index++) {
    EFI_FILE_PROTOCOL  *Dir;
    if (!EFI_ERROR (OpenGSetupDirOnDevice (Handles[Index], &Dir))) {
      if (*DirOut != NULL) {
        Print (L"Error: Found multiple GSetup directories\n");
        Dir->Close (Dir);
        Found = EFI_NOT_FOUND;
        break;
      }
      *DirOut    = Dir;
      *DeviceOut = Handles[Index];
      Found      = EFI_SUCCESS;
    }
  }

  if (EFI_ERROR (Found) && *DirOut != NULL) {
    (*DirOut)->Close (*DirOut);
    *DirOut = NULL;
  }
  FreePool (Handles);
  return Found;
}

//
// Create one Boot#### option from a descriptor line. A line starting with '\' is a file path on the
// boot device (FileDevicePath); otherwise it is a device-path text (ConvertTextToDevicePath). The
// line text is used as the load-option Description.
//
STATIC
EFI_STATUS
AddBootOption (
  IN  EFI_HANDLE  Device,
  IN  UINTN       Index,
  IN  CHAR16      *Line
  )
{
  EFI_STATUS                Status;
  EFI_DEVICE_PATH_PROTOCOL  *Dp;
  UINTN                     DescSize;
  UINTN                     Total;
  UINT8                     *Option;
  CHAR16                    *Name;

  if (Line[0] == L'\\') {
    Dp = FileDevicePath (Device, Line);
  } else {
    Dp = ConvertTextToDevicePath (Line);
  }
  if (Dp == NULL) {
    Print (L"Invalid boot specifier: %s\n", Line);
    return EFI_INVALID_PARAMETER;
  }

  if (GetDevicePathSize (Dp) == 0) {
    Print (L"Failed to print boot specifier: %s\n", Line);
    FreePool (Dp);
    return EFI_INVALID_PARAMETER;
  }

  Print (L"Adding Boot%04x:\n\tDescription: %s\n\tDevicePath: %s\n", (UINT32)Index, Line, (CHAR16 *)Dp);

  DescSize = StrSize (Line);
  Total    = DescSize + GetDevicePathSize (Dp) + 8;
  Option   = AllocatePool (Total);
  if (Option == NULL) {
    FreePool (Dp);
    return EFI_OUT_OF_RESOURCES;
  }

  *(UINT32 *)Option         = LOAD_OPTION_ACTIVE;              // Attributes
  *(UINT16 *)(Option + 4)   = (UINT16)GetDevicePathSize (Dp);  // FilePathListLength
  CopyMem (Option + 6, Line, StrSize (Line));                  // Description
  CopyMem (Option + StrLen (Line) * 2 + 8, Dp, GetDevicePathSize (Dp)); // FilePathList

  Name = CatSPrint (NULL, L"Boot%04x", (UINT32)Index);
  if (Name == NULL) {
    FreePool (Option);
    FreePool (Dp);
    return EFI_OUT_OF_RESOURCES;
  }

  Status = gRT->SetVariable (
                  Name,
                  &gEfiGlobalVariableGuid,
                  EFI_VARIABLE_NON_VOLATILE | EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS,
                  Total,
                  Option
                  );
  if (EFI_ERROR (Status)) {
    Print (L"Error Setting Variable %s: %r\n", Name, Status);
  }
  FreePool (Name);
  FreePool (Option);
  FreePool (Dp);
  return Status;
}

//
// Write BootOrder = [0, 1, ..., Count-1].
//
STATIC
EFI_STATUS
WriteBootOrder (
  IN UINTN  Count
  )
{
  EFI_STATUS  Status;
  UINT16      *Order;
  UINTN       Size;
  UINTN       Index;

  if (Count == 0) {
    return EFI_INVALID_PARAMETER;
  }

  Size  = Count * sizeof (UINT16);
  Order = AllocatePool (Size);
  if (Order == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }
  for (Index = 0; Index < Count; Index++) {
    Order[Index] = (UINT16)Index;
  }

  Status = gRT->SetVariable (
                  L"BootOrder",
                  &gEfiGlobalVariableGuid,
                  EFI_VARIABLE_NON_VOLATILE | EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS,
                  Size,
                  Order
                  );
  if (EFI_ERROR (Status)) {
    Print (L"Error Setting Variable BootOrder: %r\n", Status);
  }
  FreePool (Order);
  return Status;
}

//
// Parse the "Boot" descriptor file and set up Boot#### / BootOrder.
//
STATIC
EFI_STATUS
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

//
// Does the file name end in ".bin"?  (classify: raw auth payload vs cert to wrap)
//
STATIC
BOOLEAN
IsBinFile (
  IN CONST CHAR16  *Name
  )
{
  UINTN  Len;

  Len = StrLen (Name);
  if (Len < 4) {
    return FALSE;
  }
  return (BOOLEAN)(StrCmp (Name + Len - 4, L".bin") == 0);
}

//
// Is a .bin payload already an auth2-wrapped PKCS7 blob for our owner?
//
STATIC
BOOLEAN
IsAlreadyAuth2 (
  IN UINT8  *Data,
  IN UINTN  Size
  )
{
  EFI_VARIABLE_AUTHENTICATION_2  *Auth;

  if (Size < sizeof (EFI_VARIABLE_AUTHENTICATION_2)) {
    return FALSE;
  }
  Auth = (EFI_VARIABLE_AUTHENTICATION_2 *)Data;
  if (Auth->AuthInfo.Hdr.wRevision != 0x0200) {
    return FALSE;
  }
  return CompareGuid (&Auth->AuthInfo.CertType, &gEfiCertPkcs7Guid);
}

//
// Wrap a payload in an EFI_VARIABLE_AUTHENTICATION_2 descriptor (timestamp + PKCS7 cert header).
//
STATIC
EFI_STATUS
WrapInAuthV2 (
  IN OUT UINT8  **Data,
  IN OUT UINTN  *Size
  )
{
  UINTN                          NewSize;
  EFI_VARIABLE_AUTHENTICATION_2  *Auth;
  EFI_STATUS                     Status;

  NewSize = *Size + sizeof (EFI_VARIABLE_AUTHENTICATION_2);
  Auth    = AllocatePool (NewSize);
  if (Auth == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Print (L"Prepend auth2 - in size = %d out size = %d delta = %d\n", *Size, NewSize, NewSize - *Size);

  Status = gRT->GetTime (&Auth->TimeStamp, NULL);
  if (EFI_ERROR (Status)) {
    FreePool (Auth);
    return Status;
  }
  Auth->TimeStamp.Pad1       = 0;
  Auth->TimeStamp.Nanosecond = 0;
  Auth->TimeStamp.TimeZone   = 0;
  Auth->TimeStamp.Daylight   = 0;
  Auth->TimeStamp.Pad2       = 0;
  Auth->AuthInfo.Hdr.dwLength         = OFFSET_OF (WIN_CERTIFICATE_UEFI_GUID, CertData) ; // 0x1c
  Auth->AuthInfo.Hdr.wRevision        = 0x0200;
  Auth->AuthInfo.Hdr.wCertificateType = WIN_CERT_TYPE_EFI_GUID;
  CopyGuid (&Auth->AuthInfo.CertType, &gEfiCertPkcs7Guid);

  CopyMem ((UINT8 *)Auth + sizeof (EFI_VARIABLE_AUTHENTICATION_2), *Data, *Size);

  FreePool (*Data);
  *Data = (UINT8 *)Auth;
  *Size = NewSize;
  return EFI_SUCCESS;
}

//
// Wrap a raw cert payload in an EFI_SIGNATURE_LIST (type X509, one EFI_SIGNATURE_DATA entry whose
// owner is mSigOwnerGuid). *Data/*Size are reallocated to the wrapped form.
//
STATIC
EFI_STATUS
WrapInSignatureList (
  IN OUT UINT8  **Data,
  IN OUT UINTN  *Size
  )
{
  UINTN              NewSize;
  EFI_SIGNATURE_LIST *List;

  NewSize = *Size + (sizeof (EFI_SIGNATURE_LIST) + sizeof (EFI_GUID)); // header + signature owner
  List    = AllocatePool (NewSize);
  if (List == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Print (L"Prepend siglist - in size = %d out size = %d delta = %d\n", *Size, NewSize, NewSize - *Size);

  CopyGuid (&List->SignatureType, &gEfiCertX509Guid);
  List->SignatureListSize   = (UINT32)NewSize;
  List->SignatureHeaderSize = 0;
  List->SignatureSize       = (UINT32)(*Size + sizeof (EFI_GUID));
  CopyGuid ((EFI_GUID *)(List + 1), &mSigOwnerGuid);
  CopyMem ((UINT8 *)(List + 1) + sizeof (EFI_GUID), *Data, *Size);

  FreePool (*Data);
  *Data = (UINT8 *)List;
  *Size = NewSize;
  return EFI_SUCCESS;
}

//
// Enroll a raw ".bin" cert file: it must already be an auth2-wrapped payload, set directly.
//
STATIC
EFI_STATUS
SetRawCert (
  IN EFI_FILE_PROTOCOL    *Dir,
  IN GSETUP_CERT_TARGET   *Target,
  IN EFI_FILE_INFO        *Info
  )
{
  EFI_STATUS         Status;
  EFI_FILE_PROTOCOL  *File;
  UINT8              *Buffer;
  UINTN              Size;

  File = NULL;

  Status = Dir->Open (Dir, &File, Info->FileName, EFI_FILE_MODE_READ, 0);
  if (!EFI_ERROR (Status)) {
    Buffer = AllocatePool ((UINTN)Info->FileSize);
    if (Buffer == NULL) {
      Status = EFI_OUT_OF_RESOURCES;
    } else {
      Size   = (UINTN)Info->FileSize;
      Status = FileHandleRead (File, &Size, Buffer);
      if (EFI_ERROR (Status)) {
        Print (L"Error Reading File %s: %r\n", Target->Name, Status);
      } else if (!IsAlreadyAuth2 (Buffer, Size)) {
        Print (L"Error, unexpected cert binary format\n");
      } else {
        Status = gRT->SetVariable (Target->Name, &Target->VendorGuid, Target->Attributes, Size, Buffer);
        if (EFI_ERROR (Status)) {
          Print (L"Error, setting Variable %s: %r\n", Target->Name, Status);
        }
      }
      FreePool (Buffer);
    }
  }

  if (File != NULL) {
    File->Close (File);
  }
  return Status;
}

//
// Enroll a cert file that must be wrapped: EFI_SIGNATURE_LIST and, for time-authenticated targets,
// an EFI_VARIABLE_AUTHENTICATION_2 descriptor, before SetVariable.
//
STATIC
EFI_STATUS
SetWrappedCert (
  IN EFI_FILE_PROTOCOL    *Dir,
  IN GSETUP_CERT_TARGET   *Target,
  IN EFI_FILE_INFO        *Info
  )
{
  EFI_STATUS         Status;
  EFI_FILE_PROTOCOL  *File;
  UINT8              *Buffer;
  UINTN              Size;

  File   = NULL;
  Buffer = NULL;

  Status = Dir->Open (Dir, &File, Info->FileName, EFI_FILE_MODE_READ, 0);
  if (!EFI_ERROR (Status)) {
    Buffer = AllocatePool ((UINTN)Info->FileSize);
    if (Buffer == NULL) {
      Status = EFI_OUT_OF_RESOURCES;
    } else {
      Size   = (UINTN)Info->FileSize;
      Status = FileHandleRead (File, &Size, Buffer);
      if (EFI_ERROR (Status)) {
        Print (L"Error Reading File %s: %r\n", Target->Name, Status);
      } else {
        Status = WrapInSignatureList (&Buffer, &Size);
        if (EFI_ERROR (Status)) {
          Print (L"Error: Failed to prepend signature: %r\n", Status);
        } else {
          if ((Target->Attributes & EFI_VARIABLE_TIME_BASED_AUTHENTICATED_WRITE_ACCESS) != 0) {
            Status = WrapInAuthV2 (&Buffer, &Size);
          }
          if (EFI_ERROR (Status)) {
            Print (L"Error: Failed to prepend auth: %r\n", Status);
          } else {
            Status = gRT->SetVariable (Target->Name, &Target->VendorGuid, Target->Attributes, Size, Buffer);
            if (EFI_ERROR (Status)) {
              Print (L"Error Setting Variable %s: %r\n", Target->Name, Status);
            }
          }
        }
      }
    }
  }

  if (Buffer != NULL) {
    FreePool (Buffer);
  }
  if (File != NULL) {
    File->Close (File);
  }
  return Status;
}

//
// Enroll one target: open its subdir, iterate the cert files, set each.
//
STATIC
EFI_STATUS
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

  Count  = 0;
  Status = FileHandleFindFirstFile (Subdir, &Info);
  while (!EFI_ERROR (Status) && Info != NULL) {
    if (StrCmp (Info->FileName, L".") != 0 && StrCmp (Info->FileName, L"..") != 0) {
      Count++;
      if (Count >= 2 && StrCmp (Target->Name, L"PK") == 0) {
        Print (L"Error: Multiple PK certificates found.\n");
        Status = EFI_INVALID_PARAMETER;
        break;
      }
      Print (L"Found cert file %s (%d bytes)\n", Info->FileName, Info->FileSize);
      if (IsBinFile (Info->FileName)) {
        Status = SetRawCert (Subdir, Target, Info);
      } else {
        Status = SetWrappedCert (Subdir, Target, Info);
      }
      if (EFI_ERROR (Status)) {
        break;
      }
    }
    Status = FileHandleFindNextFile (Subdir, Info, &NoFile);
    if (NoFile) {
      break;
    }
  }

  Subdir->Close (Subdir);
  return Status;
}

//
// Enroll every target in order (PK last).
//
STATIC
EFI_STATUS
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

//
// Is the platform key already set?  GetVariable returns EFI_BUFFER_TOO_SMALL when it exists.
//
STATIC
BOOLEAN
IsPkPresent (
  VOID
  )
{
  UINTN       Size;
  EFI_STATUS  Status;

  Size   = 0;
  Status = gRT->GetVariable (L"PK", &gEfiGlobalVariableGuid, NULL, &Size, NULL);
  return (BOOLEAN)(Status == EFI_BUFFER_TOO_SMALL);
}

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
  EFI_FILE_PROTOCOL  *Dir;
  EFI_HANDLE         Device;
  BOOLEAN            Ok;

  Print (L"GSetup Build: Fri Jan 10 09:00:00 2025\n");

  Status = LocateGSetupDir (&Dir, &Device);
  if (EFI_ERROR (Status)) {
    Print (L"Error: GSetup failed to find GSetup directory.\n");
    return Status;
  }

  Ok     = TRUE;
  Status = SetupBootOptions (Dir, Device);
  if (EFI_ERROR (Status)) {
    Print (L"Error: GSetup failed to setup Bootxxxx and BootOrder.\n");
    Ok = FALSE;
  }

  Print (L"Checking for presence of PK...\n");
  if (IsPkPresent ()) {
    Status = EFI_SECURITY_VIOLATION;
    Print (L"GSetup exiting as PK is already set.\n");
    Ok = FALSE;
  } else {
    Status = EnrollAll (Dir);
    if (EFI_ERROR (Status)) {
      Print (L"Error: GSetup failed loading certs.\n");
      Ok = FALSE;
    }
  }

  Print (L"Deleting GSetup boot entry: Boot0064\n");
  gRT->SetVariable (
         L"Boot0064",
         &gEfiGlobalVariableGuid,
         EFI_VARIABLE_NON_VOLATILE | EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS,
         0,
         NULL
         );

  if (!Ok) {
    Print (L"GSetup Rebooting System...\n");
    gRT->ResetSystem (EfiResetWarm, EFI_SUCCESS, 0, NULL);
  }

  if (Dir != NULL) {
    Dir->Close (Dir);
  }
  return Status;
}
