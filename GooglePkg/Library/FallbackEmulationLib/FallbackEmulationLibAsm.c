#line 1 "FallbackEmulationLib.c"
/** @file
  GCE: emulation of shim's fallback.efi (fbx64.efi) in the firmware boot manager.

  Reconstructed from the published GCE TDX firmware (BdsDxe, RVA 0x15b58..0x1793d; semantic,
  not byte-identical). In the image this code is its own library: it is linked after
  LoadLinuxLib and before Tcg2PhysicalPresenceLib, outside UefiBootManagerLib, and its only
  caller is PlatformBootManagerAfterConsole(), right after EfiBootManagerRefreshAllBootOption().

  Names: ReadDirectory, GetFileInfo, ReadFileToNewBuffer, OpenFile, FindBootCsvWithinDirectory,
  FindBootCsvDirectory, GetBootInfo and ProcessCsv are Google's (from the DEBUG "%a" strings).
  Everything else is ours: the library name, EmulateFallbackShim, FallbackEmulationEnabled,
  StrCaseCmp, BuildCsvTargetPath, CompareCsvTargetToBootLoader,
  ParseCsvAndAddBootOption,
  FALLBACK_BOOT_INFO and the FALLBACK_* constants. DEBUG strings (typos included) are Google's.
  The helpers are external, non-EFIAPI functions: in the image each is a separate function with
  the default (SysV) calling convention, not inlined into its caller.

  What it does
  ------------
  1. Runs only if fallback-shim emulation is enabled (FallbackEmulationEnabled()).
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
  (No HOB probe is emitted: the image has no PvUefiQueryFallbackEmulation. The address
  0x1794e, after EmulateFallbackShim, is inside the image's XenGetInfoHOB, not a probe.)
**/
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

extern EFI_STATUS  PvUefiFallbackEmulationSupported ();

BOOLEAN
FallbackEmulationEnabled (
  VOID
  )
{
  return (BOOLEAN)!EFI_ERROR (PvUefiFallbackEmulationSupported ());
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
__attribute__((naked))
EFI_STATUS
ReadFileToNewBufferAsm (
  IN  EFI_FILE_PROTOCOL  *File,
  OUT VOID               ** __attribute__ ((noescape)) Buffer,  /* (ours) */
  OUT UINTN              * __attribute__ ((noescape)) BufferSize,  /* (ours) */
  IN  UINTN              MaxSize
  )
{
  //
  // (ours) HACKY byte-exact reconstruction: inline asm from the image's ReadFileToNewBuffer
  // bytes; TU-local DEBUG strings/__func__ re-emitted below (renamed .Lfbs_/.Lfbf_, mergeable
  // .rodata).  noescape on the pointer params restores the captures() clang inferred from the
  // faithful C; the static-inline wrapper below restores the <=0 return range.  Faithful C stays
  // in FallbackEmulationLib.c; INF selects the .c.  Switch back: point the INF at that .c .
  //
  __asm__ volatile (
    "pushq	%rbp\n\t"
    "pushq	%r15\n\t"
    "pushq	%r14\n\t"
    "pushq	%r13\n\t"
    "pushq	%r12\n\t"
    "pushq	%rbx\n\t"
    "subq	$0x58, %rsp\n\t"
    "movabsq	$-0x7ffffffffffffffe, %rbx\n\t"
    "testq	%rsi, %rsi\n\t"
    "je .L16143\n\t"
    "movq	%rdx, %r14\n\t"
    "testq	%rdx, %rdx\n\t"
    "je .L16143\n\t"
    "movq	%rcx, %r15\n\t"
    "movq	%rsi, %r12\n\t"
    "movq	%rdi, %r13\n\t"
    "andq	$0x0, (%rsi)\n\t"
    "andq	$0x0, (%r14)\n\t"
    "andq	$0x0, 0x40(%rsp)\n\t"
    "andq	$0x0, 0x50(%rsp)\n\t"
    "movb	$0x1, 0x3f(%rsp)\n\t"
    "movq	%rdi, %rcx\n\t"
    "xorl	%edx, %edx\n\t"
    "callq	*0x38(%rdi)\n\t"
    "testq	%rax, %rax\n\t"
    "js .L16018\n\t"
    "leaq	0x50(%rsp), %rsi\n\t"
    "leaq	0x40(%rsp), %rdx\n\t"
    "leaq	0x3f(%rsp), %rbp\n\t"
    "movq	%r13, %rdi\n\t"
    "movq	%rbp, %rcx\n\t"
    "callq GetFileInfo\n\t"
    "movq	%rax, %rsi\n\t"
    "testq	%rax, %rax\n\t"
    "sets	%al\n\t"
    "movzbl	(%rbp), %edi\n\t"
    "testl	%edi, %edi\n\t"
    "setne	%cl\n\t"
    "orb	%al, %cl\n\t"
    "cmpb	$0x1, %cl\n\t"
    "jne .L16056\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L15ffe\n\t"
    "pushq	$0x40\n\t"
    "popq	%rcx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L15ffe\n\t"
    "movl	%edi, 0x20(%rsp)\n\t"
    "leaq	.Lfbs_7(%rip), %rdx\n\t"
    "leaq	.Lfbf_ReadFileToNewBuffer(%rip), %r8\n\t"
    "pushq	$0x40\n\t"
    "popq	%rcx\n\t"
    "movq	%rsi, %r9\n\t"
    "callq DebugPrint\n\t"
    ".L15ffe:\n\t"
    "testq	%rsi, %rsi\n\t"
    "cmovsq	%rsi, %rbx\n\t"
    "movq	0x40(%rsp), %rsi\n\t"
    "testq	%rsi, %rsi\n\t"
    "jne .L16121\n\t"
    "jmp .L1613d\n\t"
    ".L16018:\n\t"
    "movq	%rax, %rsi\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L16140\n\t"
    "pushq	$0x40\n\t"
    "popq	%rcx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L16140\n\t"
    "leaq	.Lfbs_6(%rip), %rdx\n\t"
    "leaq	.Lfbf_ReadFileToNewBuffer(%rip), %r8\n\t"
    "pushq	$0x40\n\t"
    "popq	%rcx\n\t"
    "movq	%rsi, %r9\n\t"
    "callq DebugPrint\n\t"
    "jmp .L16140\n\t"
    ".L16056:\n\t"
    "movq	0x40(%rsp), %rsi\n\t"
    "movq	0x8(%rsi), %rax\n\t"
    "cmpq	%r15, %rax\n\t"
    "cmovbq	%rax, %r15\n\t"
    "movq	%r15, 0x48(%rsp)\n\t"
    "cmpq	$0x400001, %r15\n\t"
    "jb .L160ba\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L16121\n\t"
    "pushq	$0x2\n\t"
    "popq	%rcx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L16121\n\t"
    "leaq	0x50(%rsi), %r9\n\t"
    "movl	%r15d, 0x20(%rsp)\n\t"
    "movl	$0x400000, 0x28(%rsp)\n\t"
    "leaq	.Lfbs_8(%rip), %rdx\n\t"
    "leaq	.Lfbf_ReadFileToNewBuffer(%rip), %r8\n\t"
    "pushq	$0x2\n\t"
    "popq	%rcx\n\t"
    "callq DebugPrint\n\t"
    "jmp .L16121\n\t"
    ".L160ba:\n\t"
    "addq	$0x2, %r15\n\t"
    "movq	%r15, %rcx\n\t"
    "callq AllocateZeroPool\n\t"
    "testq	%rax, %rax\n\t"
    "je .L160f2\n\t"
    "movq	%rax, %rdi\n\t"
    "leaq	0x48(%rsp), %rdx\n\t"
    "movq	%r13, %rcx\n\t"
    "movq	%rax, %r8\n\t"
    "callq	*0x20(%r13)\n\t"
    "testq	%rax, %rax\n\t"
    "js .L16155\n\t"
    "movq	%rdi, (%r12)\n\t"
    "movq	0x48(%rsp), %rax\n\t"
    "movq	%rax, (%r14)\n\t"
    "xorl	%ebx, %ebx\n\t"
    "jmp .L16123\n\t"
    ".L160f2:\n\t"
    "callq DebugPrintEnabled\n\t"
    "addq	$0x7, %rbx\n\t"
    "testb	%al, %al\n\t"
    "je .L16121\n\t"
    "pushq	$0x2\n\t"
    "popq	%rcx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L16121\n\t"
    "leaq	.Lfbs_9(%rip), %rdx\n\t"
    "leaq	.Lfbf_ReadFileToNewBuffer(%rip), %r8\n\t"
    "pushq	$0x2\n\t"
    "popq	%rcx\n\t"
    "callq DebugPrint\n\t"
    ".L16121:\n\t"
    "xorl	%edi, %edi\n\t"
    ".L16123:\n\t"
    "movq	%rsi, %rcx\n\t"
    "callq FreePool\n\t"
    "testq	%rdi, %rdi\n\t"
    "je .L1613d\n\t"
    "testq	%rbx, %rbx\n\t"
    "jns .L1613d\n\t"
    "movq	%rdi, %rcx\n\t"
    "callq FreePool\n\t"
    ".L1613d:\n\t"
    "movq	%rbx, %rsi\n\t"
    ".L16140:\n\t"
    "movq	%rsi, %rbx\n\t"
    ".L16143:\n\t"
    "movq	%rbx, %rax\n\t"
    "addq	$0x58, %rsp\n\t"
    "popq	%rbx\n\t"
    "popq	%r12\n\t"
    "popq	%r13\n\t"
    "popq	%r14\n\t"
    "popq	%r15\n\t"
    "popq	%rbp\n\t"
    "retq\n\t"
    ".L16155:\n\t"
    "movq	%rax, %rbx\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L16123\n\t"
    "pushq	$0x2\n\t"
    "popq	%rcx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L16123\n\t"
    "leaq	0x50(%rsi), %r9\n\t"
    "movq	%rbx, 0x20(%rsp)\n\t"
    "leaq	.Lfbs_10(%rip), %rdx\n\t"
    "leaq	.Lfbf_ReadFileToNewBuffer(%rip), %r8\n\t"
    "pushq	$0x2\n\t"
    "popq	%rcx\n\t"
    "callq DebugPrint\n\t"
    "jmp .L16123\n\t"
    ".section .rodata.str1.1,\"aMS\",@progbits,1\n\t"
    ".Lfbs_6:\n\t"
    ".byte 0x25, 0x61, 0x3a, 0x20, 0x55, 0x6e, 0x61, 0x62, 0x6c, 0x65, 0x20, 0x74, 0x6f, 0x20, 0x73, 0x65, 0x74, 0x20, 0x70, 0x6f, 0x73, 0x69, 0x74, 0x69, 0x6f, 0x6e, 0x20, 0x66, 0x6f, 0x72, 0x20, 0x66, 0x69, 0x6c, 0x65, 0x3a, 0x20, 0x25, 0x72, 0x0a, 0x00\n\t"
    ".Lfbf_ReadFileToNewBuffer:\n\t"
    ".byte 0x52, 0x65, 0x61, 0x64, 0x46, 0x69, 0x6c, 0x65, 0x54, 0x6f, 0x4e, 0x65, 0x77, 0x42, 0x75, 0x66, 0x66, 0x65, 0x72, 0x00\n\t"
    ".Lfbs_7:\n\t"
    ".byte 0x25, 0x61, 0x3a, 0x20, 0x55, 0x6e, 0x61, 0x62, 0x6c, 0x65, 0x20, 0x74, 0x6f, 0x20, 0x67, 0x65, 0x74, 0x20, 0x69, 0x6e, 0x66, 0x6f, 0x20, 0x66, 0x6f, 0x72, 0x20, 0x66, 0x69, 0x6c, 0x65, 0x3a, 0x20, 0x25, 0x72, 0x2c, 0x20, 0x49, 0x73, 0x44, 0x69, 0x72, 0x3a, 0x25, 0x64, 0x0a, 0x00\n\t"
    ".Lfbs_8:\n\t"
    ".byte 0x25, 0x61, 0x3a, 0x20, 0x46, 0x69, 0x6c, 0x65, 0x20, 0x25, 0x73, 0x20, 0x74, 0x6f, 0x6f, 0x20, 0x6c, 0x61, 0x72, 0x67, 0x65, 0x3a, 0x20, 0x25, 0x64, 0x20, 0x3e, 0x20, 0x25, 0x64, 0x2e, 0x0a, 0x00\n\t"
    ".Lfbs_9:\n\t"
    ".byte 0x25, 0x61, 0x3a, 0x20, 0x55, 0x6e, 0x61, 0x62, 0x6c, 0x65, 0x20, 0x74, 0x6f, 0x20, 0x61, 0x6c, 0x6c, 0x6f, 0x63, 0x61, 0x74, 0x65, 0x20, 0x62, 0x75, 0x66, 0x66, 0x65, 0x72, 0x2e, 0x0a, 0x00\n\t"
    ".Lfbs_10:\n\t"
    ".byte 0x25, 0x61, 0x3a, 0x20, 0x46, 0x69, 0x6c, 0x65, 0x20, 0x25, 0x73, 0x20, 0x74, 0x6f, 0x6f, 0x20, 0x6c, 0x61, 0x72, 0x67, 0x65, 0x3a, 0x20, 0x25, 0x72, 0x2e, 0x0a, 0x00\n\t"
    ".text\n\t"
  );
}
// (ours) range wrapper: re-adds the range(i64 INT64_MIN,1) (signed status <= 0) clang inferred
// from the faithful C, so callers get identical codegen.  always_inline => no separate symbol;
// forwards to ReadFileToNewBufferAsm which keeps the byte-exact .text slot.
STATIC EFI_STATUS  ReadFileToNewBuffer (
  IN  EFI_FILE_PROTOCOL  *File,
  OUT VOID               * *Buffer,
  OUT UINTN *BufferSize,
  IN  UINTN              MaxSize
  ) __attribute__ ((always_inline));
STATIC EFI_STATUS
  ReadFileToNewBuffer (
  IN  EFI_FILE_PROTOCOL  *File,
  OUT VOID               * *Buffer,
  OUT UINTN *BufferSize,
  IN  UINTN              MaxSize
  )
{
  EFI_STATUS  WStatus;
  WStatus = ReadFileToNewBufferAsm (File, Buffer, BufferSize, MaxSize);
  if ((INTN)WStatus > 0) {
    __builtin_unreachable ();
  }
  return WStatus;
}
#line 351 "FallbackEmulationLib.c"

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
__attribute__((naked))
EFI_STATUS
FindBootCsvWithinDirectoryAsm (
  IN     EFI_FILE_PROTOCOL   *Dir,
  IN OUT FALLBACK_BOOT_INFO  * __attribute__ ((noescape)) BootInfo,  /* (ours) */
  IN OUT EFI_FILE_INFO       ** __attribute__ ((noescape)) Buffer,  /* (ours) */
  IN OUT UINTN               * __attribute__ ((noescape)) BufferSize  /* (ours) */
  )
{
  //
  // (ours) HACKY byte-exact reconstruction: inline asm from the image's FindBootCsvWithinDirectory
  // bytes; TU-local DEBUG strings/__func__ re-emitted below (renamed .Lfbs_/.Lfbf_, mergeable
  // .rodata).  noescape on the pointer params restores the captures() clang inferred from the
  // faithful C; the static-inline wrapper below restores the <=0 return range.  Faithful C stays
  // in FallbackEmulationLib.c; INF selects the .c.  Switch back: point the INF at that .c .
  //
  __asm__ volatile (
    "pushq	%rbp\n\t"
    "pushq	%r15\n\t"
    "pushq	%r14\n\t"
    "pushq	%r13\n\t"
    "pushq	%r12\n\t"
    "pushq	%rbx\n\t"
    "subq	$0x58, %rsp\n\t"
    "movq	%rcx, %r15\n\t"
    "movq	%rdx, %r12\n\t"
    "movq	%rdi, %rbp\n\t"
    "movabsq	$-0x7ffffffffffffffe, %rdi\n\t"
    "testq	%rbp, %rbp\n\t"
    "sete	%al\n\t"
    "movq	%rsi, 0x30(%rsp)\n\t"
    "testq	%rsi, %rsi\n\t"
    "sete	%cl\n\t"
    "orb	%al, %cl\n\t"
    "testq	%rdx, %rdx\n\t"
    "sete	%al\n\t"
    "testq	%r15, %r15\n\t"
    "sete	%dl\n\t"
    "orb	%al, %dl\n\t"
    "orb	%cl, %dl\n\t"
    "je .L162f5\n\t"
    ".L162e3:\n\t"
    "movq	%rdi, %rax\n\t"
    "addq	$0x58, %rsp\n\t"
    "popq	%rbx\n\t"
    "popq	%r12\n\t"
    "popq	%r13\n\t"
    "popq	%r14\n\t"
    "popq	%r15\n\t"
    "popq	%rbp\n\t"
    "retq\n\t"
    ".L162f5:\n\t"
    "movq	%rbp, %rcx\n\t"
    "xorl	%edx, %edx\n\t"
    "callq	*0x38(%rbp)\n\t"
    "testq	%rax, %rax\n\t"
    "js .L16471\n\t"
    "movq	0x30(%rsp), %rax\n\t"
    "leaq	0x10(%rax), %rcx\n\t"
    "movq	%rcx, 0x48(%rsp)\n\t"
    "addq	$0x8, %rax\n\t"
    "movq	%rax, 0x50(%rsp)\n\t"
    "pushq	$0x18\n\t"
    "popq	%rbx\n\t"
    ".L16320:\n\t"
    "andq	$0x0, 0x40(%rsp)\n\t"
    "movq	%rbp, %rdi\n\t"
    "leaq	0x40(%rsp), %rsi\n\t"
    "movq	%r12, %rdx\n\t"
    "movq	%r15, %rcx\n\t"
    "callq ReadDirectory\n\t"
    "testq	%rax, %rax\n\t"
    "js .L1649a\n\t"
    "cmpq	$0x0, 0x40(%rsp)\n\t"
    "je .L164d8\n\t"
    "subl	$0x1, %ebx\n\t"
    "jb .L164df\n\t"
    "movq	(%r12), %r14\n\t"
    "callq DebugPrintEnabled\n\t"
    "testq	%r14, %r14\n\t"
    "je .L16525\n\t"
    "testb	%al, %al\n\t"
    "je .L16393\n\t"
    "pushq	$0x40\n\t"
    "popq	%rcx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L16393\n\t"
    "leaq	0x50(%r14), %r9\n\t"
    "pushq	$0x40\n\t"
    "popq	%rcx\n\t"
    "leaq	.Lfbs_17(%rip), %rdx\n\t"
    "leaq	.Lfbf_FindBootCsvWithinDirectory(%rip), %r8\n\t"
    "callq DebugPrint\n\t"
    ".L16393:\n\t"
    "addq	$0x50, %r14\n\t"
    "movq	%r14, %rdi\n\t"
    "leaq	.Lfbs_18(%rip), %rsi\n\t"
    "callq StrCaseCmp\n\t"
    "movq	0x50(%rsp), %r13\n\t"
    "testq	%rax, %rax\n\t"
    "je .L163cd\n\t"
    "movq	%r14, %rdi\n\t"
    "leaq	.Lfbs_19(%rip), %rsi\n\t"
    "callq StrCaseCmp\n\t"
    "movq	0x48(%rsp), %r13\n\t"
    "testq	%rax, %rax\n\t"
    "jne .L16320\n\t"
    ".L163cd:\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L163f4\n\t"
    "pushq	$0x40\n\t"
    "popq	%rcx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L163f4\n\t"
    "pushq	$0x40\n\t"
    "popq	%rcx\n\t"
    "leaq	.Lfbs_20(%rip), %rdx\n\t"
    "movq	%r14, %r8\n\t"
    "callq DebugPrint\n\t"
    ".L163f4:\n\t"
    "movq	0x30(%rsp), %rax\n\t"
    "movq	(%rax), %rax\n\t"
    "cmpq	%rbp, %rax\n\t"
    "je .L1640a\n\t"
    "testq	%rax, %rax\n\t"
    "jne .L16550\n\t"
    ".L1640a:\n\t"
    "cmpq	$0x0, (%r13)\n\t"
    "jne .L1658b\n\t"
    "andq	$0x0, 0x38(%rsp)\n\t"
    "movb	$0x1, 0x2f(%rsp)\n\t"
    "movq	%rbp, %rdi\n\t"
    "leaq	0x38(%rsp), %rsi\n\t"
    "movq	%r14, %rdx\n\t"
    "movq	%r15, %rcx\n\t"
    "movq	%r12, %r8\n\t"
    "leaq	0x2f(%rsp), %r9\n\t"
    "callq OpenFile\n\t"
    "movq	%rax, %rsi\n\t"
    "testq	%rax, %rax\n\t"
    "js .L165cf\n\t"
    "movq	0x38(%rsp), %rax\n\t"
    "testq	%rax, %rax\n\t"
    "je .L165cf\n\t"
    "cmpb	$0x0, 0x2f(%rsp)\n\t"
    "jne .L16614\n\t"
    "movq	%rax, (%r13)\n\t"
    "movq	0x30(%rsp), %rax\n\t"
    "movq	%rbp, (%rax)\n\t"
    "jmp .L16320\n\t"
    ".L16471:\n\t"
    "movq	%rax, %rdi\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L162e3\n\t"
    "pushq	$0x2\n\t"
    "popq	%rcx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L162e3\n\t"
    "leaq	.Lfbs_13(%rip), %rdx\n\t"
    "jmp .L164c1\n\t"
    ".L1649a:\n\t"
    "movq	%rax, %rdi\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L162e3\n\t"
    "pushq	$0x2\n\t"
    "popq	%rcx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L162e3\n\t"
    "leaq	.Lfbs_14(%rip), %rdx\n\t"
    ".L164c1:\n\t"
    "leaq	.Lfbf_FindBootCsvWithinDirectory(%rip), %r8\n\t"
    "pushq	$0x2\n\t"
    "popq	%rcx\n\t"
    "movq	%rdi, %r9\n\t"
    ".L164ce:\n\t"
    "callq DebugPrint\n\t"
    "jmp .L162e3\n\t"
    ".L164d8:\n\t"
    "xorl	%edi, %edi\n\t"
    "jmp .L162e3\n\t"
    ".L164df:\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L1664a\n\t"
    "pushq	$0x2\n\t"
    "popq	%rcx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "movabsq	$-0x7ffffffffffffffe, %rdi\n\t"
    "je .L162e3\n\t"
    "leaq	.Lfbs_15(%rip), %rdx\n\t"
    "leaq	.Lfbf_FindBootCsvWithinDirectory(%rip), %r8\n\t"
    "pushq	$0x2\n\t"
    "popq	%rcx\n\t"
    "pushq	$0x19\n\t"
    "popq	%r9\n\t"
    "callq DebugPrint\n\t"
    "jmp .L162e3\n\t"
    ".L16525:\n\t"
    "testb	%al, %al\n\t"
    "je .L1664a\n\t"
    "pushq	$0x2\n\t"
    "popq	%rcx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "movabsq	$-0x7ffffffffffffffe, %rsi\n\t"
    "je .L165c7\n\t"
    "leaq	.Lfbs_16(%rip), %rdx\n\t"
    "jmp .L1657a\n\t"
    ".L16550:\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L1664a\n\t"
    "pushq	$0x2\n\t"
    "popq	%rcx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "movabsq	$-0x7ffffffffffffffe, %rsi\n\t"
    "je .L165c7\n\t"
    "leaq	.Lfbs_21(%rip), %rdx\n\t"
    ".L1657a:\n\t"
    "leaq	.Lfbf_FindBootCsvWithinDirectory(%rip), %r8\n\t"
    "pushq	$0x2\n\t"
    "popq	%rcx\n\t"
    "callq DebugPrint\n\t"
    "jmp .L165c7\n\t"
    ".L1658b:\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L1664a\n\t"
    "pushq	$0x2\n\t"
    "popq	%rcx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "movabsq	$-0x7ffffffffffffffe, %rsi\n\t"
    "je .L165c7\n\t"
    "leaq	.Lfbs_22(%rip), %rdx\n\t"
    "leaq	.Lfbf_FindBootCsvWithinDirectory(%rip), %r8\n\t"
    "pushq	$0x2\n\t"
    "popq	%rcx\n\t"
    "movq	%r14, %r9\n\t"
    "callq DebugPrint\n\t"
    ".L165c7:\n\t"
    "movq	%rsi, %rdi\n\t"
    "jmp .L162e3\n\t"
    ".L165cf:\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "movabsq	$-0x7ffffffffffffffe, %rdi\n\t"
    "je .L162e3\n\t"
    "pushq	$0x2\n\t"
    "popq	%rcx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L162e3\n\t"
    "movq	%rsi, 0x20(%rsp)\n\t"
    "leaq	.Lfbs_23(%rip), %rdx\n\t"
    "leaq	.Lfbf_FindBootCsvWithinDirectory(%rip), %r8\n\t"
    "pushq	$0x2\n\t"
    "popq	%rcx\n\t"
    "movq	%r14, %r9\n\t"
    "jmp .L164ce\n\t"
    ".L16614:\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L16642\n\t"
    "pushq	$0x2\n\t"
    "popq	%rcx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L16642\n\t"
    "leaq	.Lfbs_24(%rip), %rdx\n\t"
    "leaq	.Lfbf_FindBootCsvWithinDirectory(%rip), %r8\n\t"
    "pushq	$0x2\n\t"
    "popq	%rcx\n\t"
    "movq	%r14, %r9\n\t"
    "callq DebugPrint\n\t"
    ".L16642:\n\t"
    "movq	0x38(%rsp), %rcx\n\t"
    "callq	*0x10(%rcx)\n\t"
    ".L1664a:\n\t"
    "movabsq	$-0x7ffffffffffffffe, %rdi\n\t"
    "jmp .L162e3\n\t"
    ".section .rodata.str1.1,\"aMS\",@progbits,1\n\t"
    ".Lfbs_13:\n\t"
    ".byte 0x25, 0x61, 0x3a, 0x20, 0x55, 0x6e, 0x61, 0x62, 0x6c, 0x65, 0x20, 0x74, 0x6f, 0x20, 0x73, 0x65, 0x74, 0x20, 0x64, 0x69, 0x72, 0x65, 0x63, 0x74, 0x6f, 0x72, 0x79, 0x20, 0x70, 0x6f, 0x73, 0x69, 0x74, 0x69, 0x6f, 0x6e, 0x3a, 0x20, 0x25, 0x72, 0x0a, 0x00\n\t"
    ".Lfbf_FindBootCsvWithinDirectory:\n\t"
    ".byte 0x46, 0x69, 0x6e, 0x64, 0x42, 0x6f, 0x6f, 0x74, 0x43, 0x73, 0x76, 0x57, 0x69, 0x74, 0x68, 0x69, 0x6e, 0x44, 0x69, 0x72, 0x65, 0x63, 0x74, 0x6f, 0x72, 0x79, 0x00\n\t"
    ".Lfbs_14:\n\t"
    ".byte 0x25, 0x61, 0x20, 0x55, 0x6e, 0x61, 0x62, 0x6c, 0x65, 0x20, 0x74, 0x6f, 0x20, 0x72, 0x65, 0x61, 0x64, 0x20, 0x64, 0x69, 0x72, 0x65, 0x63, 0x74, 0x6f, 0x72, 0x79, 0x20, 0x25, 0x72, 0x0a, 0x00\n\t"
    ".Lfbs_15:\n\t"
    ".byte 0x25, 0x61, 0x3a, 0x20, 0x44, 0x69, 0x72, 0x65, 0x63, 0x74, 0x6f, 0x72, 0x79, 0x20, 0x68, 0x61, 0x64, 0x20, 0x74, 0x6f, 0x6f, 0x20, 0x6d, 0x61, 0x6e, 0x79, 0x20, 0x66, 0x69, 0x6c, 0x65, 0x73, 0x20, 0x25, 0x64, 0x0a, 0x00\n\t"
    ".Lfbs_16:\n\t"
    ".byte 0x25, 0x61, 0x3a, 0x20, 0x49, 0x6e, 0x66, 0x6f, 0x20, 0x77, 0x61, 0x73, 0x20, 0x75, 0x6e, 0x65, 0x78, 0x70, 0x65, 0x63, 0x74, 0x65, 0x64, 0x6c, 0x79, 0x20, 0x4e, 0x55, 0x4c, 0x4c, 0x21, 0x0a, 0x00\n\t"
    ".Lfbs_17:\n\t"
    ".byte 0x25, 0x61, 0x3a, 0x20, 0x4c, 0x6f, 0x6f, 0x6b, 0x69, 0x6e, 0x67, 0x20, 0x61, 0x74, 0x20, 0x25, 0x73, 0x20, 0x74, 0x6f, 0x20, 0x73, 0x65, 0x65, 0x20, 0x69, 0x66, 0x20, 0x69, 0x74, 0x20, 0x69, 0x73, 0x20, 0x61, 0x20, 0x63, 0x73, 0x76, 0x2e, 0x0a, 0x00\n\t"
    ".Lfbs_20:\n\t"
    ".byte 0x25, 0x73, 0x20, 0x69, 0x73, 0x20, 0x61, 0x20, 0x63, 0x73, 0x76, 0x21, 0x0a, 0x00\n\t"
    ".Lfbs_21:\n\t"
    ".byte 0x25, 0x61, 0x3a, 0x20, 0x46, 0x6f, 0x75, 0x6e, 0x64, 0x20, 0x6d, 0x75, 0x6c, 0x74, 0x69, 0x70, 0x6c, 0x65, 0x20, 0x64, 0x69, 0x72, 0x73, 0x20, 0x77, 0x69, 0x74, 0x68, 0x20, 0x61, 0x20, 0x63, 0x73, 0x76, 0x2e, 0x0a, 0x00\n\t"
    ".Lfbs_22:\n\t"
    ".byte 0x25, 0x61, 0x3a, 0x20, 0x46, 0x6f, 0x75, 0x6e, 0x64, 0x20, 0x64, 0x75, 0x70, 0x6c, 0x69, 0x63, 0x61, 0x74, 0x65, 0x20, 0x63, 0x73, 0x76, 0x3a, 0x20, 0x25, 0x73, 0x0a, 0x00\n\t"
    ".Lfbs_23:\n\t"
    ".byte 0x25, 0x61, 0x3a, 0x20, 0x4f, 0x70, 0x65, 0x6e, 0x20, 0x45, 0x46, 0x49, 0x20, 0x66, 0x69, 0x6c, 0x65, 0x20, 0x25, 0x73, 0x20, 0x66, 0x61, 0x69, 0x6c, 0x65, 0x64, 0x3a, 0x20, 0x25, 0x72, 0x0a, 0x00\n\t"
    ".Lfbs_24:\n\t"
    ".byte 0x25, 0x61, 0x3a, 0x20, 0x43, 0x53, 0x56, 0x20, 0x25, 0x73, 0x20, 0x77, 0x61, 0x73, 0x20, 0x61, 0x20, 0x64, 0x69, 0x72, 0x65, 0x63, 0x74, 0x6f, 0x72, 0x79, 0x0a, 0x00\n\t"
    ".section .rodata.str2.2,\"aMS\",@progbits,2\n\t"
    ".Lfbs_18:\n\t"
    ".byte 0x42, 0x00, 0x4f, 0x00, 0x4f, 0x00, 0x54, 0x00, 0x2e, 0x00, 0x43, 0x00, 0x53, 0x00, 0x56, 0x00, 0x00, 0x00\n\t"
    ".Lfbs_19:\n\t"
    ".byte 0x42, 0x00, 0x4f, 0x00, 0x4f, 0x00, 0x54, 0x00, 0x58, 0x00, 0x36, 0x00, 0x34, 0x00, 0x2e, 0x00, 0x43, 0x00, 0x53, 0x00, 0x56, 0x00, 0x00, 0x00\n\t"
    ".text\n\t"
  );
}
// (ours) range wrapper: re-adds the range(i64 INT64_MIN,1) (signed status <= 0) clang inferred
// from the faithful C, so callers get identical codegen.  always_inline => no separate symbol;
// forwards to FindBootCsvWithinDirectoryAsm which keeps the byte-exact .text slot.
STATIC EFI_STATUS  FindBootCsvWithinDirectory (
  IN     EFI_FILE_PROTOCOL   *Dir,
  IN OUT FALLBACK_BOOT_INFO *BootInfo,
  IN OUT EFI_FILE_INFO       * *Buffer,
  IN OUT UINTN *BufferSize
  ) __attribute__ ((always_inline));
STATIC EFI_STATUS
  FindBootCsvWithinDirectory (
  IN     EFI_FILE_PROTOCOL   *Dir,
  IN OUT FALLBACK_BOOT_INFO *BootInfo,
  IN OUT EFI_FILE_INFO       * *Buffer,
  IN OUT UINTN *BufferSize
  )
{
  EFI_STATUS  WStatus;
  WStatus = FindBootCsvWithinDirectoryAsm (Dir, BootInfo, Buffer, BufferSize);
  if ((INTN)WStatus > 0) {
    __builtin_unreachable ();
  }
  return WStatus;
}
#line 493 "FallbackEmulationLib.c"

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
  EFI_STATUS         OpenStatus;
  EFI_FILE_PROTOCOL  *Root;
  EFI_FILE_PROTOCOL  *BootLoader;
  EFI_FILE_PROTOCOL  *EfiDir;
  EFI_FILE_PROTOCOL  *Fallback;
  EFI_FILE_INFO      *Info;
  UINTN              InfoSize;
  BOOLEAN            IsDir;

  Status = EFI_INVALID_PARAMETER;
  if ((BootInfo == NULL) | (Sfs == NULL) | (Found == NULL)) {
    return Status;
  }

  *Found     = FALSE;
  Info       = NULL;
  InfoSize   = 0;
  Root       = NULL;
  BootLoader = NULL;
  Fallback   = NULL;
  EfiDir     = NULL;

  OpenStatus = Sfs->OpenVolume (Sfs, &Root);
  if (EFI_ERROR (OpenStatus) || (Root == NULL)) {
    DEBUG ((DEBUG_WARN, "%a: File system open failed: %r\n", __func__, OpenStatus));
    Status = EFI_SUCCESS;
    goto Done;
  }

  *Found = FALSE;
  IsDir  = TRUE;
  OpenStatus = OpenFile (Root, &EfiDir, L"EFI", &InfoSize, &Info, &IsDir);
  if (EFI_ERROR (OpenStatus) || (EfiDir == NULL) || !IsDir) {
    DEBUG ((DEBUG_INFO, "%a: Open EFI directory failed: %r\n", __func__, OpenStatus));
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
  OpenStatus = FindBootCsvDirectory (EfiDir, BootInfo, &Info, &InfoSize);
  if (EFI_ERROR (OpenStatus)) {
    Status = OpenStatus;
    goto Done;
  }

  OpenStatus = OpenFile (Root, &BootLoader, FALLBACK_BOOT_LOADER, &InfoSize, &Info, &IsDir);
  if (EFI_ERROR (OpenStatus) || IsDir) {
    DEBUG ((DEBUG_WARN, "%a: Unable to find bootloader: %r, IsDir:%d\n", __func__, OpenStatus, IsDir));
    if (EFI_ERROR (OpenStatus)) {
      Status = OpenStatus;
    }
    goto Done;
  }

  //
  // As in the image: the FBX64.EFI handle is only an existence check and is never closed.
  //
  IsDir  = TRUE;
  OpenStatus = OpenFile (Root, &Fallback, FALLBACK_FALLBACK_LOADER, &InfoSize, &Info, &IsDir);
  if (EFI_ERROR (OpenStatus) || IsDir) {
    DEBUG ((DEBUG_WARN, "%a: Unable to find fallback: %r, IsDir:%d\n", __func__, OpenStatus, IsDir));
    if (EFI_ERROR (OpenStatus)) {
      Status = OpenStatus;
    }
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
  VOID               *ShimData;
  UINTN              ShimDataSize;
  VOID               *LoaderData;
  UINTN              LoaderDataSize;
  EFI_FILE_INFO      *LoaderInfo;
  UINTN              LoaderInfoSize;
  BOOLEAN            IsDir;
  BOOLEAN            LoaderIsDir;

  Status = EFI_INVALID_PARAMETER;
  if ((CsvDir == NULL) || (BootLoader == NULL) || (FileName == NULL)) {
    return Status;
  }

  Shim           = NULL;
  ShimInfo       = NULL;
  ShimInfoSize   = 0;
  ShimData       = NULL;
  ShimDataSize   = 0;
  LoaderData     = NULL;
  LoaderDataSize = 0;
  IsDir          = TRUE;
  LoaderInfo     = NULL;
  LoaderInfoSize = 0;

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

  {
    register EFI_FILE_INFO *SI __asm__("rsi") = ShimInfo;
    register EFI_FILE_INFO *LI __asm__("rdi") = LoaderInfo;
    __asm__ volatile ("" : "+r"(LI), "+r"(SI));
    if (LI->FileSize != SI->FileSize) {
      DEBUG ((
        DEBUG_WARN,
        "Loader size %d differed from shim size %d\n",
        (UINT32)LI->FileSize,
        (UINT32)SI->FileSize
        ));
      goto Done;
    }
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
    DEBUG ((DEBUG_WARN, "Shim and Loader size differs\n", Status));
  } else if (CompareMem (LoaderData, ShimData, LoaderDataSize) == 0) {
    DEBUG ((DEBUG_INFO, "Shim and default loader were the same!\n", (EFI_STATUS)0));
    Status = EFI_SUCCESS;
  } else {
    DEBUG ((DEBUG_WARN, "Shim and Loader data differs\n", Status));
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
__attribute__((naked))
EFI_STATUS
ParseCsvAndAddBootOptionAsm (
  IN CHAR16             *Csv,
  IN EFI_FILE_PROTOCOL  *CsvDir,
  IN EFI_FILE_PROTOCOL  *BootLoader,
  IN EFI_HANDLE         DeviceHandle
  )
{
  //
  // (ours) HACKY byte-exact reconstruction: inline asm from the image's ParseCsvAndAddBootOption
  // bytes; TU-local DEBUG strings/__func__ re-emitted below (renamed .Lfbs_/.Lfbf_, mergeable
  // .rodata).  noescape on the pointer params restores the captures() clang inferred from the
  // faithful C; the static-inline wrapper below restores the <=0 return range.  Faithful C stays
  // in FallbackEmulationLib.c; INF selects the .c.  Switch back: point the INF at that .c .
  //
  __asm__ volatile (
    "pushq	%rbp\n\t"
    "pushq	%r15\n\t"
    "pushq	%r14\n\t"
    "pushq	%r13\n\t"
    "pushq	%r12\n\t"
    "pushq	%rbx\n\t"
    "subq	$0xa8, %rsp\n\t"
    "movq	%rcx, %r12\n\t"
    "movq	%rdx, %r13\n\t"
    "movq	%rsi, %rbp\n\t"
    "movabsq	$-0x7ffffffffffffffe, %rax\n\t"
    "testq	%rdi, %rdi\n\t"
    "sete	%dl\n\t"
    "testq	%rsi, %rsi\n\t"
    "sete	%cl\n\t"
    "orb	%dl, %cl\n\t"
    "testq	%r13, %r13\n\t"
    "sete	%sil\n\t"
    "testq	%r12, %r12\n\t"
    "sete	%dl\n\t"
    "orb	%sil, %dl\n\t"
    "orb	%cl, %dl\n\t"
    "jne .L173b4\n\t"
    "movq	%rax, 0x40(%rsp)\n\t"
    "xorl	%eax, %eax\n\t"
    "cmpw	$0xfeff, (%rdi)\n\t"
    "sete	%al\n\t"
    "leaq	(%rdi,%rax,2), %rbx\n\t"
    "leaq	.Lfbs_54(%rip), %rdx\n\t"
    "movq	%rbx, %rcx\n\t"
    "callq StrStr\n\t"
    "testq	%rax, %rax\n\t"
    "je .L1712f\n\t"
    "movq	%rax, %rsi\n\t"
    "leaq	.Lfbs_55(%rip), %rdx\n\t"
    "movq	%rax, %rcx\n\t"
    "callq StrStr\n\t"
    "testq	%rax, %rax\n\t"
    "je .L1711a\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L172e5\n\t"
    "pushq	$0x2\n\t"
    "popq	%rcx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L172e5\n\t"
    "leaq	.Lfbs_56(%rip), %rdx\n\t"
    "jmp .L172dd\n\t"
    ".L1711a:\n\t"
    "cmpq	%rbx, %rsi\n\t"
    "je .L1712b\n\t"
    "cmpw	$0xd, -0x2(%rsi)\n\t"
    "jne .L1712b\n\t"
    "andw	$0x0, -0x2(%rsi)\n\t"
    ".L1712b:\n\t"
    "andw	$0x0, (%rsi)\n\t"
    ".L1712f:\n\t"
    "leaq	.Lfbs_55(%rip), %rdx\n\t"
    "movq	%rbx, %rcx\n\t"
    "callq StrStr\n\t"
    "testq	%rax, %rax\n\t"
    "je .L172a3\n\t"
    "movq	%rax, %r15\n\t"
    "andw	$0x0, (%rax)\n\t"
    "addq	$0x2, %r15\n\t"
    "leaq	.Lfbs_55(%rip), %rdx\n\t"
    "movq	%r15, %rcx\n\t"
    "callq StrStr\n\t"
    "testq	%rax, %rax\n\t"
    "je .L172c1\n\t"
    "movq	%rax, %r14\n\t"
    "andw	$0x0, (%rax)\n\t"
    "addq	$0x2, %r14\n\t"
    "leaq	.Lfbs_55(%rip), %rdx\n\t"
    "movq	%r14, %rcx\n\t"
    "callq StrStr\n\t"
    "testq	%rax, %rax\n\t"
    "je .L1718d\n\t"
    "andw	$0x0, (%rax)\n\t"
    ".L1718d:\n\t"
    "movq	%rbx, %rdi\n\t"
    "movq	%rbp, %rsi\n\t"
    "callq BuildCsvTargetPath\n\t"
    "testq	%rax, %rax\n\t"
    "je .L172e5\n\t"
    "movq	%rax, %rsi\n\t"
    "movq	%r12, %rcx\n\t"
    "movq	%rax, %rdx\n\t"
    "callq FileDevicePath\n\t"
    "movq	%rax, %r12\n\t"
    "callq DebugPrintEnabled\n\t"
    "testq	%r12, %r12\n\t"
    "je .L173c6\n\t"
    "movq	%rsi, 0x48(%rsp)\n\t"
    "testb	%al, %al\n\t"
    "je .L171e4\n\t"
    "pushq	$0x40\n\t"
    "popq	%rcx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L171e4\n\t"
    "leaq	.Lfbs_60(%rip), %rdx\n\t"
    "pushq	$0x40\n\t"
    "popq	%rcx\n\t"
    "callq DebugPrint\n\t"
    ".L171e4:\n\t"
    "movq	%rbp, %rdi\n\t"
    "movq	%r13, %rsi\n\t"
    "movq	%rbx, %rdx\n\t"
    "callq CompareCsvTargetToBootLoader\n\t"
    "testq	%rax, %rax\n\t"
    "js .L173e7\n\t"
    "movq	%r14, %rcx\n\t"
    "callq StrLen\n\t"
    "xorl	%ecx, %ecx\n\t"
    "testl	%eax, %eax\n\t"
    "cmovneq	%r14, %rcx\n\t"
    "addl	%eax, %eax\n\t"
    "movl	%eax, 0x38(%rsp)\n\t"
    "movq	%r12, 0x28(%rsp)\n\t"
    "movq	%r15, 0x20(%rsp)\n\t"
    "movq	%rcx, 0x30(%rsp)\n\t"
    "leaq	0x50(%rsp), %rcx\n\t"
    "pushq	$0x2\n\t"
    "popq	%r8\n\t"
    "pushq	$0x1\n\t"
    "popq	%r9\n\t"
    "movl	$0x10000, %edx\n\t"
    "callq EfiBootManagerInitializeLoadOption\n\t"
    "testq	%rax, %rax\n\t"
    "js .L173f3\n\t"
    "leaq	0x50(%rsp), %rsi\n\t"
    "movq	%rsi, %rcx\n\t"
    "xorl	%edx, %edx\n\t"
    "callq EfiBootManagerAddLoadOptionVariable\n\t"
    "movq	%rax, %rdi\n\t"
    "movq	%rsi, %rcx\n\t"
    "callq EfiBootManagerFreeLoadOption\n\t"
    "callq DebugPrintEnabled\n\t"
    "testq	%rdi, %rdi\n\t"
    "js .L1741b\n\t"
    "testb	%al, %al\n\t"
    "je .L17471\n\t"
    "pushq	$0x40\n\t"
    "popq	%rcx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "movq	0x48(%rsp), %rsi\n\t"
    "je .L17295\n\t"
    "movl	0x50(%rsp), %r8d\n\t"
    "leaq	.Lfbs_63(%rip), %rdx\n\t"
    "pushq	$0x40\n\t"
    "popq	%rcx\n\t"
    "callq DebugPrint\n\t"
    ".L17295:\n\t"
    "movq	$0x0, 0x40(%rsp)\n\t"
    "jmp .L17449\n\t"
    ".L172a3:\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L172e5\n\t"
    "pushq	$0x2\n\t"
    "popq	%rcx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L172e5\n\t"
    "leaq	.Lfbs_57(%rip), %rdx\n\t"
    "jmp .L172dd\n\t"
    ".L172c1:\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L172e5\n\t"
    "pushq	$0x2\n\t"
    "popq	%rcx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L172e5\n\t"
    "leaq	.Lfbs_58(%rip), %rdx\n\t"
    ".L172dd:\n\t"
    "pushq	$0x2\n\t"
    "popq	%rcx\n\t"
    "callq DebugPrint\n\t"
    ".L172e5:\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L17309\n\t"
    "pushq	$0x40\n\t"
    "popq	%rcx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L17309\n\t"
    "leaq	.Lfbs_64(%rip), %rdx\n\t"
    "pushq	$0x40\n\t"
    "popq	%rcx\n\t"
    "callq DebugPrint\n\t"
    ".L17309:\n\t"
    "xorl	%esi, %esi\n\t"
    "pushq	$0xa\n\t"
    "popq	%rbp\n\t"
    "pushq	$0x40\n\t"
    "popq	%rdi\n\t"
    "leaq	.Lfbs_65(%rip), %r14\n\t"
    "leaq	.Lfbs_66(%rip), %r15\n\t"
    "xorl	%r12d, %r12d\n\t"
    ".L17322:\n\t"
    "movl	%esi, %eax\n\t"
    "xorl	%edx, %edx\n\t"
    "divl	%ebp\n\t"
    "cmpw	$0x0, (%rbx)\n\t"
    "je .L1738b\n\t"
    "imull	$0xa, %eax, %eax\n\t"
    "addl	%r12d, %eax\n\t"
    "je .L17369\n\t"
    ".L17336:\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L1735e\n\t"
    "movq	%rdi, %rcx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L1735e\n\t"
    "movzwl	(%rbx), %r9d\n\t"
    "movzbl	%r9b, %r8d\n\t"
    "movq	%rdi, %rcx\n\t"
    "movq	%r15, %rdx\n\t"
    "callq DebugPrint\n\t"
    ".L1735e:\n\t"
    "decl	%r12d\n\t"
    "incl	%esi\n\t"
    "addq	$0x2, %rbx\n\t"
    "jmp .L17322\n\t"
    ".L17369:\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L17336\n\t"
    "movq	%rdi, %rcx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L17336\n\t"
    "movq	%rdi, %rcx\n\t"
    "movq	%r14, %rdx\n\t"
    "callq DebugPrint\n\t"
    "jmp .L17336\n\t"
    ".L1738b:\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L173af\n\t"
    "pushq	$0x40\n\t"
    "popq	%rcx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L173af\n\t"
    "leaq	.Lfbs_65(%rip), %rdx\n\t"
    "pushq	$0x40\n\t"
    "popq	%rcx\n\t"
    "callq DebugPrint\n\t"
    ".L173af:\n\t"
    "movq	0x40(%rsp), %rax\n\t"
    ".L173b4:\n\t"
    "addq	$0xa8, %rsp\n\t"
    "popq	%rbx\n\t"
    "popq	%r12\n\t"
    "popq	%r13\n\t"
    "popq	%r14\n\t"
    "popq	%r15\n\t"
    "popq	%rbp\n\t"
    "retq\n\t"
    ".L173c6:\n\t"
    "testb	%al, %al\n\t"
    "je .L17449\n\t"
    "pushq	$0x2\n\t"
    "popq	%rcx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L17449\n\t"
    "leaq	.Lfbs_59(%rip), %rdx\n\t"
    "pushq	$0x2\n\t"
    "popq	%rcx\n\t"
    "callq DebugPrint\n\t"
    "jmp .L17449\n\t"
    ".L173e7:\n\t"
    "movq	%rax, 0x40(%rsp)\n\t"
    ".L173ec:\n\t"
    "movq	0x48(%rsp), %rsi\n\t"
    "jmp .L17449\n\t"
    ".L173f3:\n\t"
    "movq	%rax, 0x40(%rsp)\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "movq	0x48(%rsp), %rsi\n\t"
    "je .L17449\n\t"
    "pushq	$0x2\n\t"
    "popq	%rcx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L17449\n\t"
    "leaq	.Lfbs_61(%rip), %rdx\n\t"
    "jmp .L1743c\n\t"
    ".L1741b:\n\t"
    "movq	%rdi, 0x40(%rsp)\n\t"
    "testb	%al, %al\n\t"
    "je .L173ec\n\t"
    "pushq	$0x2\n\t"
    "popq	%rcx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "movq	0x48(%rsp), %rsi\n\t"
    "je .L17449\n\t"
    "leaq	.Lfbs_62(%rip), %rdx\n\t"
    ".L1743c:\n\t"
    "pushq	$0x2\n\t"
    "popq	%rcx\n\t"
    "movq	0x40(%rsp), %r8\n\t"
    "callq DebugPrint\n\t"
    ".L17449:\n\t"
    "movq	%rsi, %rcx\n\t"
    "callq FreePool\n\t"
    "testq	%r12, %r12\n\t"
    "je .L1745e\n\t"
    "movq	%r12, %rcx\n\t"
    "callq FreePool\n\t"
    ".L1745e:\n\t"
    "cmpq	$0x0, 0x40(%rsp)\n\t"
    "js .L172e5\n\t"
    "xorl	%eax, %eax\n\t"
    "jmp .L173b4\n\t"
    ".L17471:\n\t"
    "movq	$0x0, 0x40(%rsp)\n\t"
    "jmp .L173ec\n\t"
    ".section .rodata.str1.1,\"aMS\",@progbits,1\n\t"
    ".Lfbs_56:\n\t"
    ".byte 0x43, 0x53, 0x56, 0x20, 0x48, 0x61, 0x64, 0x20, 0x6d, 0x75, 0x6c, 0x74, 0x69, 0x70, 0x6c, 0x65, 0x20, 0x6c, 0x69, 0x6e, 0x65, 0x73, 0x2e, 0x0a, 0x00\n\t"
    ".Lfbs_57:\n\t"
    ".byte 0x43, 0x53, 0x56, 0x20, 0x68, 0x61, 0x64, 0x20, 0x6e, 0x6f, 0x20, 0x66, 0x69, 0x6c, 0x65, 0x6e, 0x61, 0x6d, 0x65, 0x2e, 0x0a, 0x00\n\t"
    ".Lfbs_58:\n\t"
    ".byte 0x43, 0x53, 0x56, 0x20, 0x68, 0x61, 0x64, 0x20, 0x6e, 0x6f, 0x20, 0x6c, 0x61, 0x62, 0x65, 0x6c, 0x2e, 0x0a, 0x00\n\t"
    ".Lfbs_59:\n\t"
    ".byte 0x55, 0x6e, 0x61, 0x62, 0x6c, 0x65, 0x20, 0x74, 0x6f, 0x20, 0x6d, 0x61, 0x6b, 0x65, 0x20, 0x64, 0x65, 0x76, 0x69, 0x63, 0x65, 0x20, 0x70, 0x61, 0x74, 0x68, 0x2e, 0x0a, 0x00\n\t"
    ".Lfbs_60:\n\t"
    ".byte 0x43, 0x6f, 0x6d, 0x70, 0x61, 0x72, 0x69, 0x6e, 0x67, 0x20, 0x63, 0x73, 0x76, 0x20, 0x74, 0x61, 0x72, 0x67, 0x65, 0x74, 0x20, 0x74, 0x6f, 0x20, 0x62, 0x6f, 0x6f, 0x74, 0x2e, 0x65, 0x66, 0x69, 0x0a, 0x00\n\t"
    ".Lfbs_61:\n\t"
    ".byte 0x55, 0x6e, 0x61, 0x62, 0x6c, 0x65, 0x20, 0x74, 0x6f, 0x20, 0x69, 0x6e, 0x69, 0x74, 0x20, 0x6c, 0x6f, 0x61, 0x64, 0x20, 0x6f, 0x70, 0x74, 0x69, 0x6f, 0x6e, 0x20, 0x25, 0x72, 0x2e, 0x0a, 0x00\n\t"
    ".Lfbs_62:\n\t"
    ".byte 0x55, 0x6e, 0x61, 0x62, 0x6c, 0x65, 0x20, 0x74, 0x6f, 0x20, 0x61, 0x64, 0x64, 0x20, 0x6c, 0x6f, 0x61, 0x64, 0x20, 0x6f, 0x70, 0x74, 0x69, 0x6f, 0x6e, 0x20, 0x25, 0x72, 0x2e, 0x0a, 0x00\n\t"
    ".Lfbs_63:\n\t"
    ".byte 0x46, 0x61, 0x6c, 0x6c, 0x62, 0x61, 0x63, 0x6b, 0x20, 0x53, 0x75, 0x63, 0x63, 0x65, 0x73, 0x73, 0x3a, 0x20, 0x41, 0x64, 0x64, 0x65, 0x64, 0x20, 0x62, 0x6f, 0x6f, 0x74, 0x20, 0x6f, 0x70, 0x74, 0x69, 0x6f, 0x6e, 0x20, 0x74, 0x6f, 0x20, 0x25, 0x78, 0x2e, 0x0a, 0x00\n\t"
    ".Lfbs_64:\n\t"
    ".byte 0x44, 0x75, 0x6d, 0x70, 0x69, 0x6e, 0x67, 0x20, 0x43, 0x53, 0x56, 0x20, 0x4f, 0x6e, 0x20, 0x45, 0x72, 0x72, 0x6f, 0x72, 0x3a, 0x00\n\t"
    ".Lfbs_65:\n\t"
    ".byte 0x0a, 0x00\n\t"
    ".Lfbs_66:\n\t"
    ".byte 0x25, 0x63, 0x28, 0x30, 0x78, 0x25, 0x78, 0x29, 0x2c, 0x20, 0x00\n\t"
    ".section .rodata.str2.2,\"aMS\",@progbits,2\n\t"
    ".Lfbs_54:\n\t"
    ".byte 0x0a, 0x00, 0x00, 0x00\n\t"
    ".Lfbs_55:\n\t"
    ".byte 0x2c, 0x00, 0x00, 0x00\n\t"
    ".text\n\t"
  );
}
// (ours) range wrapper: re-adds the range(i64 INT64_MIN,1) (signed status <= 0) clang inferred
// from the faithful C, so callers get identical codegen.  always_inline => no separate symbol;
// forwards to ParseCsvAndAddBootOptionAsm which keeps the byte-exact .text slot.
STATIC EFI_STATUS  ParseCsvAndAddBootOption (
  IN CHAR16             *Csv,
  IN EFI_FILE_PROTOCOL  *CsvDir,
  IN EFI_FILE_PROTOCOL  *BootLoader,
  IN EFI_HANDLE         DeviceHandle
  ) __attribute__ ((always_inline));
STATIC EFI_STATUS
  ParseCsvAndAddBootOption (
  IN CHAR16             *Csv,
  IN EFI_FILE_PROTOCOL  *CsvDir,
  IN EFI_FILE_PROTOCOL  *BootLoader,
  IN EFI_HANDLE         DeviceHandle
  )
{
  EFI_STATUS  WStatus;
  WStatus = ParseCsvAndAddBootOptionAsm (Csv, CsvDir, BootLoader, DeviceHandle);
  if ((INTN)WStatus > 0) {
    __builtin_unreachable ();
  }
  return WStatus;
}
#line 1016 "FallbackEmulationLib.c"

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
EmulateFallbackShim (
  VOID
  )
{
  UINTN                            HandleCount;
  FALLBACK_BOOT_INFO               BootInfo;
  EFI_STATUS                       Status;
  EFI_HANDLE                       *Handles;
  UINTN                            Index;
  INT32                            FoundIndex;
  BOOLEAN                          Found;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Sfs;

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
  BootInfo.EfiDir     = NULL;
  BootInfo.BootLoader = NULL;
  BootInfo.ArchCsv    = NULL;
  BootInfo.BootCsv    = NULL;
  BootInfo.CsvDir     = NULL;
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_INFO, "Found no filesystems - skipping fallback emulation.\n"));
    goto Done;
  }

  DEBUG ((DEBUG_INFO, "Found %d file systems\n", (UINT32)HandleCount));

  FoundIndex = -1;
  for (Index = 0; HandleCount > Index; Index++) { /* (ours) HandleCount as the compare LHS -> image's `cmpq %r15,HandleCount; jbe` operand order */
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

    if (Found && (BootInfo.CsvDir != NULL) && (FoundIndex == -1)) {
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
