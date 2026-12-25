/** @file
  GCE: emulation of shim's fallback.efi (fbx64.efi) in the firmware boot manager.

  Reconstructed from the published GCE TDX firmware (BdsDxe, RVA 0x15b58..0x1793d; semantic,
  not byte-identical). In the image this code is its own library: it is linked after
  LoadLinuxLib and before Tcg2PhysicalPresenceLib, outside UefiBootManagerLib, and its only
  caller is PlatformBootManagerAfterConsole(), right after EfiBootManagerRefreshAllBootOption().

  Names: ReadDirectory, GetFileInfo, ReadFileToNewBuffer, OpenFile, FindBootCsvWithinDirectory,
  FindBootCsvDirectory, GetBootInfo and ProcessCsv are Google's (from the DEBUG "%a" strings).
  Everything else is ours: the library name, EmulateFallbackShim, FallbackEmulationEnabled,
  PvUefiQueryFallbackEmulation, StrCaseCmp, BuildCsvTargetPath, CompareCsvTargetToBootLoader,
  ParseCsvAndAddBootOption,
  FALLBACK_BOOT_INFO and the FALLBACK_* constants. DEBUG strings (typos included) are Google's.
  The helpers are external, non-EFIAPI functions: in the image each is a separate function with
  the default (SysV) calling convention, not inlined into its caller.

  What it does
  ------------
  1. Runs only if the fallback-emulation feature HOB is present (PvUefiQueryFallbackEmulation()).
  2. Walks every Simple File System. The first one with an \EFI directory is the only one
     scanned. Under \EFI, every subdirectory except ".", ".." and "BOOT" (case-insensitive) is
     searched for BOOT.CSV and BOOTX64.CSV (case-insensitive). CSVs in more than one directory,
     a duplicate CSV, a directory with more than 24 entries, a CSV that is a directory, or a
     second file system with an \EFI directory after a CSV was found all abort the emulation.
     \EFI\BOOT\BOOTX64.EFI and \EFI\BOOT\FBX64.EFI must both exist on that file system.
  3. Reads BOOTX64.CSV (else BOOT.CSV): UCS-2, optional BOM, a single line
     "filename,label,options[,...]". The target \EFI\<dir>\<filename> must have the same size
     as \EFI\BOOT\BOOTX64.EFI and the same first 4000 bytes.
  4. Adds an active Boot#### (description = label, optional data = the options string as
     UCS-2 without terminator) at the front of BootOrder. No duplicate check is made.
**/

#include <Uefi.h>
#include <Guid/FileInfo.h>
#include <Protocol/SimpleFileSystem.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/DevicePathLib.h>
#include <Library/FallbackEmulationLib.h>
#include <Library/HobLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PvUefiLib.h>
#include <Library/UefiBootManagerLib.h>
#include <Library/UefiBootServicesTableLib.h>

//
// Limits from the image (names ours).
//
#define FALLBACK_MAX_INFO_SIZE    0x4000    // largest EFI_FILE_INFO / directory entry accepted
#define FALLBACK_MAX_DIR_ENTRIES  24        // entries read per \EFI\<dir> (".", ".." included)
#define FALLBACK_MAX_FILE_SIZE    SIZE_4MB  // ReadFileToNewBuffer upper bound
#define FALLBACK_COMPARE_SIZE     4000      // bytes of CSV target and BOOTX64.EFI compared

#define FALLBACK_BOOT_CSV         L"BOOT.CSV"
#define FALLBACK_ARCH_CSV         L"BOOTX64.CSV"
#define FALLBACK_BOOT_LOADER      L"\\EFI\\BOOT\\BOOTX64.EFI"
#define FALLBACK_FALLBACK_LOADER  L"\\EFI\\BOOT\\FBX64.EFI"

//
// File handles collected by GetBootInfo() (names ours; layout follows the image).
//
typedef struct {
  EFI_FILE_PROTOCOL    *CsvDir;     // \EFI\<dir> that holds the CSV(s)
  EFI_FILE_PROTOCOL    *BootCsv;    // <CsvDir>\BOOT.CSV
  EFI_FILE_PROTOCOL    *ArchCsv;    // <CsvDir>\BOOTX64.CSV
  EFI_FILE_PROTOCOL    *BootLoader; // \EFI\BOOT\BOOTX64.EFI
  EFI_FILE_PROTOCOL    *EfiDir;     // \EFI
} FALLBACK_BOOT_INFO;

//
// GCE fallback-shim emulation gate. The image reads a GUID HOB with this GUID and returns its data
// via GET_GUID_HOB_DATA, but only the HOB's presence enables emulation. No SEC/PEI module in the
// published firmware produces this HOB, so emulation stays off. In the image this GUID is a local
// constant, not an AutoGen [Guids] declaration; the value is Google's, the name is ours.
//
STATIC CONST EFI_GUID  mFallbackEmulationHobGuid = {
  0xD3B46F3B, 0xD441, 0x1244, { 0x9A, 0x12, 0x00, 0x12, 0x27, 0x3F, 0xC1, 0x4D }
};

/**
  GCE: TRUE if fallback-shim emulation is enabled. The image gates this on the host feature word
  (PvUefiFallbackEmulationSupported negotiates and checks the fallback-emulation feature bit), not
  a GUID HOB; the sole call also keeps that PvUefiLib function emitted in BdsDxe (else gc-sections'd).
  The HOB probe PvUefiQueryFallbackEmulation is defined at end of file: the image keeps it at
  .text 0x1794e (after EmulateFallbackShim) although nothing calls it, so it is retained there.
**/
extern EFI_STATUS  PvUefiFallbackEmulationSupported ();

BOOLEAN
FallbackEmulationEnabled (
  VOID
  )
{
  return (BOOLEAN)!EFI_ERROR (PvUefiFallbackEmulationSupported ());
}

/**
  Compare two strings, folding ASCII a-z to upper case. Returns 1 if either is NULL.
**/
INTN
StrCaseCmp (
  IN CONST CHAR16  *First,
  IN CONST CHAR16  *Second
  )
{
  CHAR16  A;
  CHAR16  B;

  if ((First == NULL) || (Second == NULL)) {
    return 1;
  }

  while ((*First != L'\0') && (*Second != L'\0')) {
    A = ((CHAR16)(*First - L'a') < 26) ? (CHAR16)(*First - 0x20) : *First;
    B = ((CHAR16)(*Second - L'a') < 26) ? (CHAR16)(*Second - 0x20) : *Second;
    if (A != B) {
      break;
    }

    First++;
    Second++;
  }

  return (INTN)(CHAR16)(((CHAR16)(*First - L'a') < 26) ? (CHAR16)(*First - 0x20) : *First) -
         (INTN)(CHAR16)(((CHAR16)(*Second - L'a') < 26) ? (CHAR16)(*Second - 0x20) :
                        *Second);
}

/**
  Read the next directory entry of Dir into *Buffer, growing it (up to FALLBACK_MAX_INFO_SIZE)
  as needed. *ReadSize is 0 at the end of the directory.
**/
EFI_STATUS
ReadDirectory (
  IN     EFI_FILE_PROTOCOL  *Dir,
  OUT    UINTN              *ReadSize,
  IN OUT EFI_FILE_INFO      **Buffer,
  IN OUT UINTN              *BufferSize
  )
{
  EFI_STATUS  Status;
  UINTN       Size;

  if ((Dir == NULL) || (ReadSize == NULL) || (Buffer == NULL) || (BufferSize == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  Size      = 0;
  *ReadSize = 0;
  Status    = Dir->Read (Dir, &Size, NULL);
  if (EFI_ERROR (Status) && (Status != EFI_BUFFER_TOO_SMALL)) {
    return Status;
  }

  if (Size > FALLBACK_MAX_INFO_SIZE) {
    DEBUG ((
      DEBUG_WARN,
      "%a: Unable to resize buffer to %d above max size: %d\n",
      __func__,
      (UINT32)Size,
      FALLBACK_MAX_INFO_SIZE
      ));
    return EFI_OUT_OF_RESOURCES;
  }

  if (*BufferSize < Size) {
    //
    // As in the image: the old buffer pointer is overwritten even if ReallocatePool() fails.
    //
    *Buffer = ReallocatePool (*BufferSize, Size, *Buffer);
    if (*Buffer == NULL) {
      *BufferSize = 0;
      DEBUG ((DEBUG_INFO, "%a: Unable to resize buffer to %d from %d\n", __func__, (UINT32)Size, (UINT32)*BufferSize));
      return EFI_OUT_OF_RESOURCES;
    }

    *BufferSize = Size;
  }

  *ReadSize = Size;
  return Dir->Read (Dir, ReadSize, *Buffer);
}

/**
  Get the EFI_FILE_INFO of File into *Buffer (grown up to FALLBACK_MAX_INFO_SIZE as needed)
  and report whether File is a directory.
**/
EFI_STATUS
GetFileInfo (
  IN     EFI_FILE_PROTOCOL  *File,
  IN OUT UINTN              *BufferSize,
  IN OUT EFI_FILE_INFO      **Buffer,
  OUT    BOOLEAN            *IsDir
  )
{
  EFI_STATUS      Status;
  UINTN           Size;
  EFI_FILE_INFO   *Info;

  if ((Buffer == NULL) || (File == NULL) || (BufferSize == NULL) || (IsDir == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  Size   = 0;
  *IsDir = FALSE;
  Status = File->GetInfo (File, &gEfiFileInfoGuid, &Size, NULL);
  if (Status != EFI_BUFFER_TOO_SMALL) {
    DEBUG ((DEBUG_WARN, "%a: File GetInfo failed: %r\n", __func__, Status));
    return EFI_INVALID_PARAMETER;
  }

  if (Size > FALLBACK_MAX_INFO_SIZE) {
    DEBUG ((
      DEBUG_WARN,
      "%a: Unable to resize buffer to %d above max size: %d\n",
      __func__,
      (UINT32)Size,
      FALLBACK_MAX_INFO_SIZE
      ));
    return EFI_OUT_OF_RESOURCES;
  }

  if (*BufferSize < Size) {
    *Buffer = ReallocatePool (*BufferSize, Size, *Buffer);
    if (*Buffer == NULL) {
      *BufferSize = 0;
      DEBUG ((DEBUG_WARN, "%a: Unable to resize buffer to %d from %d\n", __func__, (UINT32)Size, (UINT32)*BufferSize));
      return EFI_OUT_OF_RESOURCES;
    }

    *BufferSize = Size;
  }

  Status = File->GetInfo (File, &gEfiFileInfoGuid, &Size, *Buffer);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_WARN, "%a: File GetInfo2 failed: %r\n", __func__, Status));
    return Status;
  }

  if (Size < sizeof (EFI_FILE_INFO)) {
    DEBUG ((DEBUG_WARN, "%a: File GetInfo returned invalid size %d.\n", __func__, (UINT32)Size));
    return EFI_INVALID_PARAMETER;
  }

  Info = *Buffer;
  if (Size < Info->Size) {
    DEBUG ((
      DEBUG_WARN,
      "%a: GetInfo size %d but struct had size %d.\n",
      __func__,
      (UINT32)Size,
      (UINT32)Info->Size
      ));
    return EFI_INVALID_PARAMETER;
  }

  *IsDir = (BOOLEAN)((Info->Attribute & EFI_FILE_DIRECTORY) != 0);
  return Status;
}

/**
  Read up to MaxSize bytes (and never more than FALLBACK_MAX_FILE_SIZE) from the start of
  File into a new zeroed pool buffer with room for a trailing CHAR16 NUL.
**/
EFI_STATUS
ReadFileToNewBuffer (
  IN  EFI_FILE_PROTOCOL  *File,
  OUT VOID               **Buffer,
  OUT UINTN              *BufferSize,
  IN  UINTN              MaxSize
  )
{
  EFI_STATUS     Status;
  EFI_STATUS     InfoStatus;
  EFI_FILE_INFO  *Info;
  UINTN          InfoSize;
  BOOLEAN        IsDir;
  UINTN          ReadSize;
  VOID           *Data;

  Status = EFI_INVALID_PARAMETER;
  if ((Buffer == NULL) || (BufferSize == NULL)) {
    return Status;
  }

  *Buffer     = NULL;
  *BufferSize = 0;
  Info        = NULL;
  InfoSize    = 0;
  IsDir       = TRUE;
  Data        = NULL;

  InfoStatus = File->SetPosition (File, 0);
  if (EFI_ERROR (InfoStatus)) {
    DEBUG ((DEBUG_INFO, "%a: Unable to set position for file: %r\n", __func__, InfoStatus));
    return InfoStatus;
  }

  InfoStatus = GetFileInfo (File, &InfoSize, &Info, &IsDir);
  if (EFI_ERROR (InfoStatus) || IsDir) {
    DEBUG ((DEBUG_INFO, "%a: Unable to get info for file: %r, IsDir:%d\n", __func__, InfoStatus, IsDir));
    if (EFI_ERROR (InfoStatus)) {
      Status = InfoStatus;
    }

    goto Done;
  }

  ReadSize = MIN (MaxSize, (UINTN)Info->FileSize);
  if (ReadSize > FALLBACK_MAX_FILE_SIZE) {
    DEBUG ((
      DEBUG_WARN,
      "%a: File %s too large: %d > %d.\n",
      __func__,
      Info->FileName,
      (UINT32)ReadSize,
      FALLBACK_MAX_FILE_SIZE
      ));
    goto Done;
  }

  Data = AllocateZeroPool (ReadSize + sizeof (CHAR16));
  if (Data == NULL) {
    Status = EFI_OUT_OF_RESOURCES;
    DEBUG ((DEBUG_WARN, "%a: Unable to allocate buffer.\n", __func__));
    goto Done;
  }

  Status = File->Read (File, &ReadSize, Data);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_WARN, "%a: File %s too large: %r.\n", __func__, Info->FileName, Status));
  } else {
    *Buffer     = Data;
    *BufferSize = ReadSize;
    Status      = EFI_SUCCESS;
  }

Done:
  if (Info != NULL) {
    FreePool (Info);
  }

  if ((Data != NULL) && EFI_ERROR (Status)) {
    FreePool (Data);
  }

  return Status;
}

/**
  Open FileName (read-only) relative to Dir and report whether it is a directory. The info
  buffer is shared with the caller.

  As in the image: if Open() succeeds but GetFileInfo() fails, the new handle is closed but
  *File is left pointing at it (callers close it again on their cleanup path); if Open()
  succeeds with a NULL handle, the success status is returned.
**/
EFI_STATUS
OpenFile (
  IN     EFI_FILE_PROTOCOL  *Dir,
  OUT    EFI_FILE_PROTOCOL  **File,
  IN     CHAR16             *FileName,
  IN OUT UINTN              *InfoSize,
  IN OUT EFI_FILE_INFO      **Info,
  OUT    BOOLEAN            *IsDir
  )
{
  EFI_STATUS  Status;

  if ((Dir == NULL) || (File == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  *File  = NULL;
  Status = Dir->Open (Dir, File, FileName, EFI_FILE_MODE_READ, 0);
  if (EFI_ERROR (Status) || (*File == NULL)) {
    DEBUG ((DEBUG_WARN, "%a: Open file failed %s: %r\n", __func__, FileName, Status));
    if (!EFI_ERROR (Status)) {
      return Status;
    }
  } else {
    Status = GetFileInfo (*File, InfoSize, Info, IsDir);
    if (!EFI_ERROR (Status)) {
      return Status;
    }

    DEBUG ((DEBUG_WARN, "%a: Determining file type failed %s: %r\n", __func__, FileName, Status));
    Status = EFI_INVALID_PARAMETER;
  }

  if (*File != NULL) {
    (*File)->Close (*File);
  }

  return Status;
}

/**
  Look in Dir (an \EFI\<dir>) for BOOT.CSV and BOOTX64.CSV and record them in BootInfo.
**/
EFI_STATUS
FindBootCsvWithinDirectory (
  IN     EFI_FILE_PROTOCOL   *Dir,
  IN OUT FALLBACK_BOOT_INFO  *BootInfo,
  IN OUT EFI_FILE_INFO       **Buffer,
  IN OUT UINTN               *BufferSize
  )
{
  EFI_STATUS         Status;
  UINTN              ReadSize;
  UINTN              Remaining;
  EFI_FILE_INFO      *Info;
  EFI_FILE_PROTOCOL  **Slot;
  EFI_FILE_PROTOCOL  *Csv;
  BOOLEAN            IsDir;

  if ((Dir == NULL) || (BootInfo == NULL) || (Buffer == NULL) || (BufferSize == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  Status = Dir->SetPosition (Dir, 0);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_WARN, "%a: Unable to set directory position: %r\n", __func__, Status));
    return Status;
  }

  Remaining = FALLBACK_MAX_DIR_ENTRIES;
  for ( ; ;) {
    ReadSize = 0;
    Status   = ReadDirectory (Dir, &ReadSize, Buffer, BufferSize);
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_WARN, "%a Unable to read directory %r\n", __func__, Status));
      return Status;
    }

    if (ReadSize == 0) {
      return EFI_SUCCESS;
    }

    if (Remaining-- == 0) {
      DEBUG ((DEBUG_WARN, "%a: Directory had too many files %d\n", __func__, FALLBACK_MAX_DIR_ENTRIES));
      return EFI_INVALID_PARAMETER;
    }

    Info = *Buffer;
    if (Info == NULL) {
      DEBUG ((DEBUG_WARN, "%a: Info was unexpectedly NULL!\n", __func__));
      return EFI_INVALID_PARAMETER;
    }

    DEBUG ((DEBUG_INFO, "%a: Looking at %s to see if it is a csv.\n", __func__, Info->FileName));

    if (StrCaseCmp (Info->FileName, FALLBACK_BOOT_CSV) == 0) {
      Slot = &BootInfo->BootCsv;
    } else if (StrCaseCmp (Info->FileName, FALLBACK_ARCH_CSV) == 0) {
      Slot = &BootInfo->ArchCsv;
    } else {
      continue;
    }

    DEBUG ((DEBUG_INFO, "%s is a csv!\n", Info->FileName));

    if ((BootInfo->CsvDir != Dir) && (BootInfo->CsvDir != NULL)) {
      DEBUG ((DEBUG_WARN, "%a: Found multiple dirs with a csv.\n", __func__));
      return EFI_INVALID_PARAMETER;
    }

    if (*Slot != NULL) {
      DEBUG ((DEBUG_WARN, "%a: Found duplicate csv: %s\n", __func__, Info->FileName));
      return EFI_INVALID_PARAMETER;
    }

    Csv    = NULL;
    IsDir  = TRUE;
    Status = OpenFile (Dir, &Csv, Info->FileName, BufferSize, Buffer, &IsDir);
    if (EFI_ERROR (Status) || (Csv == NULL)) {
      //
      // (sic) The image passes the EFI_FILE_INFO pointer, not its FileName, for %s here and below.
      //
      DEBUG ((DEBUG_WARN, "%a: Open EFI file %s failed: %r\n", __func__, (CHAR16 *)Info, Status));
      return EFI_INVALID_PARAMETER;
    }

    if (IsDir) {
      DEBUG ((DEBUG_WARN, "%a: CSV %s was a directory\n", __func__, (CHAR16 *)Info));
      Csv->Close (Csv);
      return EFI_INVALID_PARAMETER;
    }

    *Slot            = Csv;
    BootInfo->CsvDir = Dir;
  }
}

/**
  Scan the subdirectories of \EFI (skipping ".", ".." and "BOOT") for the boot CSVs.
**/
EFI_STATUS
FindBootCsvDirectory (
  IN     EFI_FILE_PROTOCOL   *EfiDir,
  IN OUT FALLBACK_BOOT_INFO  *BootInfo,
  IN OUT EFI_FILE_INFO       **Buffer,
  IN OUT UINTN               *BufferSize
  )
{
  EFI_STATUS         Status;
  EFI_STATUS         CloseStatus;
  UINTN              ReadSize;
  CHAR16             *Name;
  EFI_FILE_PROTOCOL  *SubDir;
  BOOLEAN            IsDir;

  if ((EfiDir == NULL) || (BootInfo == NULL) || (Buffer == NULL) || (BufferSize == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  Status = EfiDir->SetPosition (EfiDir, 0);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_WARN, "%a: Set position EFI directory failed: %r\n", __func__, Status));
    return Status;
  }

  for ( ; ;) {
    ReadSize = 0;
    Status   = ReadDirectory (EfiDir, &ReadSize, Buffer, BufferSize);
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_WARN, "%a: Unable to read directory %r\n", __func__, Status));
      return Status;
    }

    if (ReadSize == 0) {
      DEBUG ((DEBUG_INFO, "%a: Done Scanning for directories\n", __func__));
      return EFI_SUCCESS;
    }

    Name = (*Buffer)->FileName;
    if ((StrCaseCmp (Name, L".") == 0) ||
        (StrCaseCmp (Name, L"..") == 0) ||
        (StrCaseCmp (Name, L"boot") == 0))
    {
      continue;
    }

    DEBUG ((DEBUG_INFO, "%a: Scanning %s for csv.\n", __func__, Name));

    //
    // Name points into *Buffer, which OpenFile() reuses for the subdirectory's own info.
    //
    Status = OpenFile (EfiDir, &SubDir, Name, BufferSize, Buffer, &IsDir);
    if (EFI_ERROR (Status) || (SubDir == NULL)) {
      DEBUG ((DEBUG_WARN, "%a: Open EFI file failed: %r\n", __func__, Status));
      return Status;
    }

    if (!IsDir) {
      DEBUG ((DEBUG_INFO, "%a: Skipping previous file as it is not a dir\n", __func__));
    } else {
      Status = FindBootCsvWithinDirectory (SubDir, BootInfo, Buffer, BufferSize);
    }

    //
    // Keep the directory open if it is the one holding the CSV(s).
    //
    if ((SubDir != NULL) && (BootInfo->CsvDir != SubDir)) {
      CloseStatus = SubDir->Close (SubDir);
      Status = EFI_ERROR (Status) ? Status
               : EFI_ERROR (CloseStatus) ? CloseStatus
               : EFI_SUCCESS;
    }

    if (EFI_ERROR (Status)) {
      return Status;
    }
  }
}

/**
  Collect the fallback-relevant handles of one file system into BootInfo. *Found is set if
  the volume has an \EFI directory. Volumes that cannot be opened, or have no \EFI
  directory, are not errors.
**/
EFI_STATUS
GetBootInfo (
  IN     EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Sfs,
  IN OUT FALLBACK_BOOT_INFO               *BootInfo,
  OUT    BOOLEAN                          *Found
  )
{
  EFI_STATUS         Status;
  EFI_STATUS         CloseStatus;
  EFI_FILE_PROTOCOL  *Root;
  EFI_FILE_PROTOCOL  *EfiDir;
  EFI_FILE_PROTOCOL  *BootLoader;
  EFI_FILE_PROTOCOL  *Fallback;
  EFI_FILE_INFO      *Info;
  UINTN              InfoSize;
  BOOLEAN            IsDir;

  if ((Found == NULL) || (Sfs == NULL) || (BootInfo == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  *Found     = FALSE;
  Root       = NULL;
  EfiDir     = NULL;
  BootLoader = NULL;
  Fallback   = NULL;
  Info       = NULL;
  InfoSize   = 0;

  Status = Sfs->OpenVolume (Sfs, &Root);
  if (EFI_ERROR (Status) || (Root == NULL)) {
    DEBUG ((DEBUG_WARN, "%a: File system open failed: %r\n", __func__, Status));
    Status = EFI_SUCCESS;
    goto Done;
  }

  *Found = FALSE;
  IsDir  = TRUE;
  Status = OpenFile (Root, &EfiDir, L"EFI", &InfoSize, &Info, &IsDir);
  if (EFI_ERROR (Status) || (EfiDir == NULL) || !IsDir) {
    DEBUG ((DEBUG_INFO, "%a: Open EFI directory failed: %r\n", __func__, Status));
    Status = EFI_SUCCESS;
    goto Done;
  }

  *Found = TRUE;
  if (BootInfo->EfiDir != NULL) {
    DEBUG ((DEBUG_WARN, "%a: Found two volumes with EFI Dirs.\n", __func__));
    Status = EFI_SUCCESS;
    goto Done;
  }

  BootInfo->EfiDir = EfiDir;
  Status           = FindBootCsvDirectory (EfiDir, BootInfo, &Info, &InfoSize);
  if (EFI_ERROR (Status)) {
    goto Done;
  }

  Status = OpenFile (Root, &BootLoader, FALLBACK_BOOT_LOADER, &InfoSize, &Info, &IsDir);
  if (EFI_ERROR (Status) || IsDir) {
    DEBUG ((DEBUG_WARN, "%a: Unable to find bootloader: %r, IsDir:%d\n", __func__, Status, IsDir));
    goto Done;
  }

  //
  // As in the image: the FBX64.EFI handle is only an existence check and is never closed.
  //
  IsDir  = TRUE;
  Status = OpenFile (Root, &Fallback, FALLBACK_FALLBACK_LOADER, &InfoSize, &Info, &IsDir);
  if (EFI_ERROR (Status) || IsDir) {
    DEBUG ((DEBUG_WARN, "%a: Unable to find fallback: %r, IsDir:%d\n", __func__, Status, IsDir));
    goto Done;
  }

  if ((BootInfo->CsvDir != NULL) && (BootInfo->BootLoader == NULL)) {
    BootInfo->BootLoader = BootLoader;
  }

  Status = EFI_SUCCESS;

Done:
  if (Root != NULL) {
    CloseStatus = Root->Close (Root);
    Status = EFI_ERROR (Status) ? Status
             : EFI_ERROR (CloseStatus) ? CloseStatus
             : EFI_SUCCESS;
  }

  if ((EfiDir != NULL) && (EfiDir != BootInfo->EfiDir)) {
    CloseStatus = EfiDir->Close (EfiDir);
    Status = EFI_ERROR (Status) ? Status
             : EFI_ERROR (CloseStatus) ? CloseStatus
             : EFI_SUCCESS;
  }

  if ((BootLoader != NULL) && (BootLoader != BootInfo->BootLoader)) {
    CloseStatus = BootLoader->Close (BootLoader);
    Status = EFI_ERROR (Status) ? Status
             : EFI_ERROR (CloseStatus) ? CloseStatus
             : EFI_SUCCESS;
  }

  if (Info != NULL) {
    FreePool (Info);
  }

  return Status;
}

/**
  Build L"\EFI\<CsvDir name>\<FileName>". Returns NULL on failure.
**/
CHAR16 *
BuildCsvTargetPath (
  IN CHAR16             *FileName,
  IN EFI_FILE_PROTOCOL  *CsvDir
  )
{
  EFI_STATUS     Status;
  EFI_FILE_INFO  *Info;
  UINTN          InfoSize;
  BOOLEAN        IsDir;
  UINTN          Length;
  CHAR16         *Path;
  BOOLEAN        Failed;

  Path = NULL;
  if ((FileName == NULL) || (CsvDir == NULL)) {
    return Path;
  }

  Info     = NULL;
  InfoSize = 0;
  Status   = GetFileInfo (CsvDir, &InfoSize, &Info, &IsDir);
  if (EFI_ERROR (Status)) {
    Failed = TRUE;
    DEBUG ((DEBUG_INFO, "Unable to get Dir Info\n"));
  } else {
    Length = StrLen (L"\\EFI\\") + StrLen (Info->FileName) + StrLen (L"\\") + StrLen (FileName);
    Path   = AllocateZeroPool ((Length + 1) * sizeof (CHAR16));
    Failed = TRUE;
    if (!EFI_ERROR (StrCatS (Path, Length + 1, L"\\EFI\\")) &&
        !EFI_ERROR (StrCatS (Path, Length + 1, Info->FileName)) &&
        !EFI_ERROR (StrCatS (Path, Length + 1, L"\\")) &&
        !EFI_ERROR (StrCatS (Path, Length + 1, FileName)))
    {
      DEBUG ((DEBUG_INFO, "Constructed full path at %s\n", Path));
      Failed = FALSE;
    }
  }

  if (Info != NULL) {
    FreePool (Info);
  }

  if (Failed && (Path != NULL)) {
    FreePool (Path);
    return NULL;
  }

  return Path;
}

/**
  Succeed only if <CsvDir>\FileName (Google calls it the shim) has the same size as
  BootLoader (\EFI\BOOT\BOOTX64.EFI, "the default loader") and the same first
  FALLBACK_COMPARE_SIZE bytes.
**/
EFI_STATUS
CompareCsvTargetToBootLoader (
  IN EFI_FILE_PROTOCOL  *CsvDir,
  IN EFI_FILE_PROTOCOL  *BootLoader,
  IN CHAR16             *FileName
  )
{
  EFI_STATUS         Status;
  EFI_STATUS         OpenStatus;
  EFI_STATUS         ReadStatus;
  EFI_FILE_PROTOCOL  *Shim;
  EFI_FILE_INFO      *ShimInfo;
  UINTN              ShimInfoSize;
  EFI_FILE_INFO      *LoaderInfo;
  UINTN              LoaderInfoSize;
  VOID               *ShimData;
  UINTN              ShimDataSize;
  VOID               *LoaderData;
  UINTN              LoaderDataSize;
  BOOLEAN            IsDir;
  BOOLEAN            LoaderIsDir;

  Status = EFI_INVALID_PARAMETER;
  if ((FileName == NULL) || (BootLoader == NULL) || (CsvDir == NULL)) {
    return Status;
  }

  Shim           = NULL;
  ShimInfo       = NULL;
  ShimInfoSize   = 0;
  LoaderInfo     = NULL;
  LoaderInfoSize = 0;
  ShimData       = NULL;
  LoaderData     = NULL;
  IsDir          = TRUE;

  OpenStatus = OpenFile (CsvDir, &Shim, FileName, &ShimInfoSize, &ShimInfo, &IsDir);
  if (EFI_ERROR (OpenStatus) || (Shim == NULL) || IsDir) {
    if (EFI_ERROR (OpenStatus)) {
      Status = OpenStatus;
    }

    DEBUG ((DEBUG_WARN, "Unable to open shim %r, IsDir:%d\n", Status, IsDir));
    goto Done;
  }

  ReadStatus = GetFileInfo (BootLoader, &LoaderInfoSize, &LoaderInfo, &LoaderIsDir);
  if (EFI_ERROR (ReadStatus)) {
    DEBUG ((DEBUG_WARN, "Unable to get loader info %r\n", ReadStatus));
    Status = ReadStatus;
    goto Done;
  }

  if (LoaderInfo->FileSize != ShimInfo->FileSize) {
    DEBUG ((
      DEBUG_WARN,
      "Loader size %d differed from shim size %d\n",
      LoaderInfo->FileSize,
      ShimInfo->FileSize
      ));
    goto Done;
  }

  ReadStatus = ReadFileToNewBuffer (Shim, &ShimData, &ShimDataSize, FALLBACK_COMPARE_SIZE);
  if (EFI_ERROR (ReadStatus)) {
    DEBUG ((DEBUG_WARN, "Unable to read shim %r\n", ReadStatus));
    Status = ReadStatus;
    goto Done;
  }

  ReadStatus = ReadFileToNewBuffer (BootLoader, &LoaderData, &LoaderDataSize, FALLBACK_COMPARE_SIZE);
  if (EFI_ERROR (ReadStatus)) {
    DEBUG ((DEBUG_WARN, "Unable to read loader %r\n", ReadStatus));
    Status = ReadStatus;
    goto Done;
  }

  if (LoaderDataSize != ShimDataSize) {
    DEBUG ((DEBUG_WARN, "Shim and Loader size differs\n"));
  } else if (CompareMem (LoaderData, ShimData, LoaderDataSize) == 0) {
    DEBUG ((DEBUG_INFO, "Shim and default loader were the same!\n"));
    Status = EFI_SUCCESS;
  } else {
    DEBUG ((DEBUG_WARN, "Shim and Loader data differs\n"));
  }

Done:
  //
  // As in the image: if OpenFile() failed after Open() succeeded, Shim was already closed.
  //
  if (Shim != NULL) {
    Shim->Close (Shim);
  }

  if (ShimInfo != NULL) {
    FreePool (ShimInfo);
  }

  if (ShimData != NULL) {
    FreePool (ShimData);
  }

  if (LoaderData != NULL) {
    FreePool (LoaderData);
  }

  if (LoaderInfo != NULL) {
    FreePool (LoaderInfo);
  }

  return Status;
}

/**
  Parse a boot CSV (UCS-2, optional BOM, one line "filename,label,options[,...]") and, if its
  target matches \EFI\BOOT\BOOTX64.EFI, add it as the first Boot#### option.
**/
EFI_STATUS
ParseCsvAndAddBootOption (
  IN CHAR16             *Csv,
  IN EFI_FILE_PROTOCOL  *CsvDir,
  IN EFI_FILE_PROTOCOL  *BootLoader,
  IN EFI_HANDLE         DeviceHandle
  )
{
  EFI_STATUS                    Status;
  CHAR16                        *Line;
  CHAR16                        *NewLine;
  CHAR16                        *Comma;
  CHAR16                        *Label;
  CHAR16                        *Options;
  UINT32                        OptionsLength;
  CHAR16                        *FullPath;
  CHAR16                        *Ptr;
  EFI_DEVICE_PATH_PROTOCOL      *DevicePath;
  EFI_BOOT_MANAGER_LOAD_OPTION  Option;
  UINT32                        Index;

  if ((Csv == NULL) || (CsvDir == NULL) || (BootLoader == NULL) || (DeviceHandle == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  Status = EFI_INVALID_PARAMETER;
  Line   = Csv;
  if (*Line == 0xFEFF) {
    Line++;
  }

  //
  // Only one line is accepted: a newline may only be followed by text without a comma.
  //
  NewLine = StrStr (Line, L"\n");
  if (NewLine != NULL) {
    if (StrStr (NewLine, L",") != NULL) {
      DEBUG ((DEBUG_WARN, "CSV Had multiple lines.\n"));
      goto Dump;
    }

    if ((NewLine != Line) && (NewLine[-1] == L'\r')) {
      NewLine[-1] = L'\0';
    }

    *NewLine = L'\0';
  }

  Comma = StrStr (Line, L",");
  if (Comma == NULL) {
    DEBUG ((DEBUG_WARN, "CSV had no filename.\n"));
    goto Dump;
  }

  *Comma = L'\0';
  Label  = Comma + 1;
  Comma  = StrStr (Label, L",");
  if (Comma == NULL) {
    DEBUG ((DEBUG_WARN, "CSV had no label.\n"));
    goto Dump;
  }

  *Comma  = L'\0';
  Options = Comma + 1;
  Comma   = StrStr (Options, L",");
  if (Comma != NULL) {
    *Comma = L'\0';
  }

  FullPath = BuildCsvTargetPath (Line, CsvDir);
  if (FullPath == NULL) {
    goto Dump;
  }

  DevicePath = FileDevicePath (DeviceHandle, FullPath);
  if (DevicePath == NULL) {
    DEBUG ((DEBUG_WARN, "Unable to make device path.\n"));
  } else {
    DEBUG ((DEBUG_INFO, "Comparing csv target to boot.efi\n"));
    Status = CompareCsvTargetToBootLoader (CsvDir, BootLoader, Line);
    if (!EFI_ERROR (Status)) {
      OptionsLength = StrLen (Options);
      Status        = EfiBootManagerInitializeLoadOption (
                        &Option,
                        LoadOptionNumberUnassigned,
                        LoadOptionTypeBoot,
                        LOAD_OPTION_ACTIVE,
                        Label,
                        DevicePath,
                        (OptionsLength != 0) ? (UINT8 *)Options : NULL,
                        (UINT32)(OptionsLength * sizeof (CHAR16))
                        );
      if (EFI_ERROR (Status)) {
        DEBUG ((DEBUG_WARN, "Unable to init load option %r.\n", Status));
      } else {
        //
        // Position 0: the new option goes to the front of BootOrder.
        //
        Status = EfiBootManagerAddLoadOptionVariable (&Option, 0);
        EfiBootManagerFreeLoadOption (&Option);
        if (EFI_ERROR (Status)) {
          DEBUG ((DEBUG_WARN, "Unable to add load option %r.\n", Status));
        } else {
          DEBUG ((DEBUG_INFO, "Fallback Success: Added boot option to %x.\n", (UINT32)Option.OptionNumber));
        }
      }
    }
  }

  FreePool (FullPath);
  if (DevicePath != NULL) {
    FreePool (DevicePath);
  }

  if (!EFI_ERROR (Status)) {
    return EFI_SUCCESS;
  }

Dump:
  //
  // Dumps from the start of the line; fields already split off end at the first NUL written.
  //
  DEBUG ((DEBUG_INFO, "Dumping CSV On Error:"));
  for (Index = 0, Ptr = Line; *Ptr != L'\0'; Index++, Ptr++) {
    if ((Index % 10) == 0) {
      DEBUG ((DEBUG_INFO, "\n"));
    }

    DEBUG ((DEBUG_INFO, "%c(0x%x), ", (UINT8)*Ptr, *Ptr));
  }

  DEBUG ((DEBUG_INFO, "\n"));
  return Status;
}

/**
  Read CsvFile and hand it to ParseCsvAndAddBootOption().
**/
EFI_STATUS
ProcessCsv (
  IN EFI_FILE_PROTOCOL  *CsvFile,
  IN EFI_FILE_PROTOCOL  *CsvDir,
  IN EFI_FILE_PROTOCOL  *BootLoader,
  IN EFI_HANDLE         DeviceHandle
  )
{
  EFI_STATUS  Status;
  VOID        *Csv;
  UINTN       CsvSize;

  if ((CsvDir == NULL) || (CsvFile == NULL) || (BootLoader == NULL) || (DeviceHandle == NULL)) {
    DEBUG ((DEBUG_WARN, "%a: One Handle was NULL\n", __func__));
    return EFI_INVALID_PARAMETER;
  }

  Csv     = NULL;
  CsvSize = 0;
  Status  = ReadFileToNewBuffer (CsvFile, &Csv, &CsvSize, MAX_UINT32);
  if (EFI_ERROR (Status) || (Csv == NULL) || (CsvSize == 0)) {
    Status = EFI_ERROR (Status) ? Status : EFI_INVALID_PARAMETER;
  } else {
    Status = ParseCsvAndAddBootOption (Csv, CsvDir, BootLoader, DeviceHandle);
  }

  if (Csv != NULL) {
    FreePool (Csv);
  }

  return Status;
}

/**
  GCE: emulate shim's fallback.efi. See the file header.
**/
VOID
EFIAPI
EmulateFallbackShim (
  VOID
  )
{
  EFI_STATUS                       Status;
  EFI_HANDLE                       *Handles;
  UINTN                            HandleCount;
  UINTN                            Index;
  INT32                            FoundIndex;
  BOOLEAN                          Found;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Sfs;
  FALLBACK_BOOT_INFO               BootInfo;

  if (!FallbackEmulationEnabled ()) {
    DEBUG ((DEBUG_INFO, "Emulating fallback is disabled for this boot.\n"));
    return;
  }

  DEBUG ((DEBUG_INFO, "Attemping to emulate the fallback shim.\n"));

  Handles     = NULL;
  HandleCount = 0;
  Status      = gBS->LocateHandleBuffer (
                       ByProtocol,
                       &gEfiSimpleFileSystemProtocolGuid,
                       NULL,
                       &HandleCount,
                       &Handles
                       );
  BootInfo.CsvDir     = NULL;
  BootInfo.BootCsv    = NULL;
  BootInfo.ArchCsv    = NULL;
  BootInfo.BootLoader = NULL;
  BootInfo.EfiDir     = NULL;
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_INFO, "Found no filesystems - skipping fallback emulation.\n"));
    goto Done;
  }

  DEBUG ((DEBUG_INFO, "Found %d file systems\n", (UINT32)HandleCount));

  FoundIndex = -1;
  for (Index = 0; Index < HandleCount; Index++) {
    DEBUG ((DEBUG_INFO, "Processing file system %d\n", (UINT32)Index));

    Sfs    = NULL;
    Status = gBS->OpenProtocol (
                    Handles[Index],
                    &gEfiSimpleFileSystemProtocolGuid,
                    (VOID **)&Sfs,
                    gImageHandle,
                    NULL,
                    EFI_OPEN_PROTOCOL_GET_PROTOCOL
                    );
    if (EFI_ERROR (Status) || (Sfs == NULL)) {
      DEBUG ((DEBUG_INFO, "Unable to open file system protocol.\n"));
      continue;
    }

    Found  = FALSE;
    Status = GetBootInfo (Sfs, &BootInfo, &Found);
    gBS->CloseProtocol (Handles[Index], &gEfiSimpleFileSystemProtocolGuid, gImageHandle, NULL);
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_WARN, "Unable to get boot info for file system %r\n", Status));
      goto Done;
    }

    if (Found && (FoundIndex != -1)) {
      DEBUG ((DEBUG_WARN, "Found two filesystems with boot dirs %d and %d\n", FoundIndex, (UINT32)Index));
      goto Done;
    }

    if (Found && (BootInfo.CsvDir != NULL)) {
      FoundIndex = (INT32)Index;
    }
  }

  if (FoundIndex < 0) {
    goto Done;
  }

  DEBUG ((DEBUG_INFO, "Found exactly 1 set of CSVs (in the same dir) at index %d\n", FoundIndex));

  Status = ProcessCsv (BootInfo.ArchCsv, BootInfo.CsvDir, BootInfo.BootLoader, Handles[FoundIndex]);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_INFO, "Arch CSV failed so trying boot.csv\n"));
    Status = ProcessCsv (BootInfo.BootCsv, BootInfo.CsvDir, BootInfo.BootLoader, Handles[FoundIndex]);
  }

  DEBUG ((DEBUG_INFO, "ProcessCsv returned with status: %r\n", Status));

Done:
  if (Handles != NULL) {
    FreePool (Handles);
  }

  if (BootInfo.CsvDir != NULL) {
    BootInfo.CsvDir->Close (BootInfo.CsvDir);
  }

  if (BootInfo.BootCsv != NULL) {
    BootInfo.BootCsv->Close (BootInfo.BootCsv);
  }

  if (BootInfo.ArchCsv != NULL) {
    BootInfo.ArchCsv->Close (BootInfo.ArchCsv);
  }

  if (BootInfo.BootLoader != NULL) {
    BootInfo.BootLoader->Close (BootInfo.BootLoader);
  }

  if (BootInfo.EfiDir != NULL) {
    BootInfo.EfiDir->Close (BootInfo.EfiDir);
  }
}

//
// GCE: the fallback-emulation feature data, or NULL if the feature is not enabled. The image reads a
// GUID HOB with this GUID and returns its data via GET_GUID_HOB_DATA; only the HOB's presence matters,
// and no SEC/PEI module in the published firmware produces it. The image keeps this function at .text
// 0x1794e (right after EmulateFallbackShim) although nothing calls it, so it is retained through
// --gc-sections with used,retain (SHF_GNU_RETAIN), as PvUefiGoneVirtual is (G176).
//
VOID *
EFIAPI __attribute__ ((used, retain))
PvUefiQueryFallbackEmulation (
  VOID
  )
{
  STATIC BOOLEAN  mChecked = FALSE;
  STATIC VOID     *mData   = NULL;
  VOID            *Hob;

  if (mChecked) {
    return mData;
  }

  Hob      = GetFirstGuidHob (&mFallbackEmulationHobGuid);
  mData    = (Hob != NULL) ? GET_GUID_HOB_DATA (Hob) : NULL;
  mChecked = TRUE;
  return mData;
}
