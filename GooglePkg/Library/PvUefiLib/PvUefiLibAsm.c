#line 1 "PvUefiLib.c"
/** @file
  PvUefiLib: guest side of GCE's paravirtual UEFI host-call interface (reconstructed from the
  published GCE TDX firmware; no vendor source). Two-instance build, 0xAD80 transport, request
  block, and the SOURCE-LINE MAP: see research/goog-edk2/tools/pvuefi-recon.md. Source layout is
  FITTED to the image's __LINE__ anchors -- load-bearing; do not reflow, renumber, or reorder.
**/
#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/MemEncryptSevLib.h>
#include <Library/MemEncryptTdxLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PcdLib.h>
#include <Library/PerformanceLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiRuntimeLib.h>
// PvUefi register block: I/O ports at 0xAD80 + 4*Reg (recon.md).
#define PVUEFI_IO_BASE     0xAD80
#define PVUEFI_MAGIC_PORT  0xAD90
#define PVUEFI_MAGIC       0x1C2198CB

// Host-call selector (PVUEFI_REQUEST_HEADER.Call).
typedef enum {
  PvUefiCallSetMode                = 0,
  PvUefiCallGetVariable            = 1,
  PvUefiCallGetNextVariableName    = 2,
  PvUefiCallSetVariable            = 3,
  PvUefiCallQueryVariableInfo      = 4,
  PvUefiCallLogModuleLoadEvent     = 5,
  PvUefiCallAuthenticodeVerify     = 6,
  PvUefiCallPkcs7GetSigners        = 7,
  PvUefiCallX509GetTbsCert         = 8,
  PvUefiCallLogBootInfo            = 0xb,
  PvUefiCallRegisterLockedVariable = 0xc
} PVUEFI_CALL;

// Request block shared with the host. Exactly 0x145b0 bytes.
typedef struct {
  UINT32    Version;
  UINT32    Call;
  UINT64    RequestSize;   // request size in; EFI_STATUS back from the host
} PVUEFI_REQUEST_HEADER;

typedef struct {
  PVUEFI_REQUEST_HEADER    Header;
  union {
    struct {
      CHAR16      VariableName[0x80];
      EFI_GUID    VendorGuid;
      UINT32      Attributes;
      UINTN       DataSize;
      UINT8       Data[0x14480];
    } GetVariable;
    struct {
      UINTN       NameSize;
      CHAR16      VariableName[0x80];
      EFI_GUID    VendorGuid;
    } GetNextVariableName;
    struct {
      UINT32      Attributes;
      UINT64      MaximumVariableStorageSize;
      UINT64      RemainingVariableStorageSize;
      UINT64      MaximumVariableSize;
    } QueryVariableInfo;
    struct {
      UINT64      Mode;
    } SetMode;
    // Secure Boot crypto arms: buffer fields are PAs the host reads (staged to shared pages); sizes UINTN.
    struct {
      VOID        *AuthData;      // +0x10
      UINTN       DataSize;       // +0x18
      VOID        *TrustedCert;   // +0x20
      UINTN       CertSize;       // +0x28
      VOID        *ImageHash;     // +0x30
      UINTN       HashSize;       // +0x38
      EFI_TIME    Time;           // +0x40 (16 bytes, guest clock for cert validity)
    } AuthenticodeVerify;
    struct {
      VOID        *P7Data;        // +0x10
      UINTN       P7Length;       // +0x18
      VOID        *CertStack;     // +0x20
      UINTN       BufferSize;     // +0x28 (in: caller buffer size; back: host-written size)
      VOID        *TrustedCert;   // +0x30
      UINTN       CertSize;       // +0x38
    } Pkcs7GetSigners;
    struct {
      VOID        *Cert;          // +0x10
      UINTN       CertSize;       // +0x18
      VOID        *TbsCert;       // +0x20 (host-returned pointer within the shared Cert buffer)
      UINTN       TbsCertSize;    // +0x28
    } X509GetTbsCert;
    struct {
      UINT64      Code;           // +0x10 boot-info event code
      UINT64      Value;          // +0x18 associated value
    } LogBootInfo;
    struct {
      CHAR8       Name[0x200];    // +0x10 module name (AsciiStrnCpyS, 0x1ff max)
      UINT64      Address;        // +0x210 loaded image base
    } LogModuleLoad;
    UINT8    Raw[0x145a0];
  };
} PVUEFI_REQUEST_V1;

// Module state. mRequest is bracketed by a 4 KiB guard page each side (image .data layout, +0x2000;
// purpose inferred: isolates mRequest's page-rounded range when it is exposed to the host). One
// struct so the guards survive -gc-sections; mRequest is the middle member. See recon.md.
struct {
  UINT8                GuardBefore[SIZE_4KB];
  PVUEFI_REQUEST_V1    mRequestStruct;
  UINT8                GuardAfter[SIZE_4KB];
} mRequestWrapper;
#define  mRequest  (mRequestWrapper.mRequestStruct)
UINT64             mRequestPa = 0;         // in-place request PA (defaults to &mRequest)
UINT64             mRequestSharedPA = 0;   // fixed shared-region PA (PcdOvmfPvUefiSharedMemBase)
VOID               *mRequestSharedVA;  // fixed shared-region VA
UINT32             mFeatures;          // negotiated feature word (reg 3)
extern BOOLEAN  EFIAPI  PvUefiTdxEnabled (VOID); // def+caches moved to PvUefiTdxProbeLib (B50)

// TRUE after SetVirtualAddressMap (then runtime streams via PvUefiPortIOCall); set by the DXE runtime SVAM handler. recon.md.
BOOLEAN            mPvUefiGoneVirtual;

// Firmware-info cache (lazy); struct so Tcg2Dxe reads VersionPresent at Info+0x80 (image bss layout). recon.md.
typedef struct { CHAR16 Info[0x40]; BOOLEAN VersionPresent; BOOLEAN Reserved81; BOOLEAN Initialized; } PVUEFI_FIRMWARE_INFO;
PVUEFI_FIRMWARE_INFO  mFirmwareInfo;  // Info +0x00; VersionPresent +0x80; Initialized +0x82; returns &Info
// Vendor GUID of the host-provided "FirmwareVersion" UEFI variable (UINT32 version word); value in
// GooglePkg.dec, listed in [Guids] of the modules that reach it (Tcg2Dxe/Tcg2Pei) so AutoGen emits
// it in their GUID cluster (B97 per-module GUID-order override). Other consumers gc the reference,
extern EFI_GUID  gPvUefiFirmwareVersionGuid;  // so this stays line-neutral for every consumer.

// Forward decl: PvUefiPortIOCall is the runtime confidential transport (see PvUefiCall's gate; recon.md).
VOID  PvUefiPortIOCall (VOID);

//
// --- Transport primitives (reg block) ---
VOID
PvUefiWrite (
  UINT32  Reg,
  UINT64  Data
  )
{
  DEBUG ((DEBUG_VARIABLE, "PvUefi: %a Ln%d - data=0x%Lx\n", __func__, __LINE__, Data));
  IoWrite32 (((UINTN)Reg << 2) + PVUEFI_IO_BASE, (UINT32)Data);
}

//
// PvUefiRead / PvUefiWrite are the only functions that touch the port block directly;
// everything else in this file is expressed in terms of them. The register index is
// scaled by 4 and added to PVUEFI_IO_BASE (Reg 0 -> 0xAD80, Reg 3 -> 0xAD8C), matching
// the host-side decode. Both emit a DEBUG_VARIABLE trace keyed on __func__ and __LINE__.
//
// Under TDX the IoLib implementation routes each access through the #VE / TDVMCALL path,
// so the hypervisor observes every doorbell kick and every status poll. The Data argument
// to PvUefiWrite is widened to 64 bits by callers (it carries a request physical address
// on the Reg 0 doorbell) but only the low 32 bits are latched into the port; the feature
// word written to Reg 3 likewise uses just the low half.
//
// PvUefiRead returns the raw 32-bit port value; callers mask the bits they need (the low
// two status bits on Reg 0, the high half of the feature word on Reg 3).
//
UINT32
PvUefiRead (
  UINT32  Reg
  )
{
  DEBUG ((DEBUG_VARIABLE, "PvUefi: %a Ln%d\n", __func__, __LINE__));
  return IoRead32 (((UINTN)Reg << 2) + PVUEFI_IO_BASE);
}
UINT32
PvUefiReadFeatures (
  VOID
  )
{
  return PvUefiRead (3) & 0xFFFF0000;
}
VOID
PvUefiWriteFeatures (
  VOID
  )
{
  PvUefiWrite (3, mFeatures);
}
UINT32
PvUefiReadMagic (
  VOID
  )
{
  return IoRead32 (PVUEFI_MAGIC_PORT);
}
BOOLEAN
PvUefiIsPresent (
  VOID
  )
{
  return (BOOLEAN)(PvUefiReadMagic () == PVUEFI_MAGIC);
}
VOID
PvUefiWriteMagic (
  UINT32  Value
  )
{
  IoWrite32 (PVUEFI_MAGIC_PORT, Value);
}
#ifdef PVUEFI_FEATURE_EARLY
VOID
PvUefiNegotiateFeatures (
  VOID
  )
{
  UINT32  Caps;
  Caps = PvUefiReadFeatures () & 0x3F0000;
  if (Caps != mFeatures) {
    mFeatures = Caps;
    PvUefiWriteFeatures ();
  }
}
BOOLEAN
EFIAPI
PvUefiSnpKnownApicIdsSupported (
  VOID
  )
{
  PvUefiNegotiateFeatures ();
  return (BOOLEAN)((mFeatures & BIT21) != 0);
}
#endif
#line 246
// PvUefiTdxEnabled definition + its mPvUefiTdxChecked/mPvUefiTdxEnabled caches moved to
// PvUefiTdxProbeLib (B50). Blank lines below keep PvUefiLib.c line-neutral (every later __LINE__).











extern BOOLEAN  mGoneVirtual;
// Confidential predicates split for link placement (ours, PATCHES B46).




BOOLEAN  PVUEFI_GV_ABI    PvUefiGoneVirtual (VOID);
#ifndef PVUEFI_INSTANCE_CRYPT
BOOLEAN  PVUEFI_CONF_ABI  PvUefiIsConfidential (VOID);
BOOLEAN                   PvUefiRequestInPlace (VOID);
#endif

#line 267
#ifdef PVUEFI_INSTANCE_CRYPT
BOOLEAN  PVUEFI_CONF_ABI  PvUefiIsConfidential (VOID); STATIC BOOLEAN PvUefiIsConfidentialDeferred (VOID) { return PvUefiIsConfidential (); }
STATIC BOOLEAN PvUefiRequestInPlace (VOID) __attribute__ ((noinline));
STATIC BOOLEAN PvUefiRequestInPlace (VOID) { return (BOOLEAN)(!PvUefiIsConfidential () || PvUefiGoneVirtual ()); }
#endif

















VOID
PvUefiStreamOut (
  IN  CONST UINT32  *Buffer,
  IN  UINT32        Count
  )
{
  UINT32  Index;
  UINT32  ByteCount;
  UINT32  Total;
  UINT8   Staging[0x100];

  Total     = (UINT32)Count;
  ByteCount = Total * sizeof (UINT32);
  for (Index = 0; Index + 0x40 <= Total; Index += 0x40) {
    __asm__ __volatile__ (
      "movdqu (%0), %%xmm0 \n\t"  "movdqu 0x10(%0), %%xmm1 \n\t"  "movdqu 0x20(%0), %%xmm2 \n\t"  "movdqu 0x30(%0), %%xmm3 \n\t"
      "movdqu 0x40(%0), %%xmm4 \n\t"  "movdqu 0x50(%0), %%xmm5 \n\t"  "movdqu 0x60(%0), %%xmm6 \n\t"  "movdqu 0x70(%0), %%xmm7 \n\t"
      "movdqu 0x80(%0), %%xmm8 \n\t"  "movdqu 0x90(%0), %%xmm9 \n\t"  "movdqu 0xa0(%0), %%xmm10 \n\t"  "movdqu 0xb0(%0), %%xmm11 \n\t"
      "movdqu 0xc0(%0), %%xmm12 \n\t"  "movdqu 0xd0(%0), %%xmm13 \n\t"  "movdqu 0xe0(%0), %%xmm14 \n\t"  "movdqu 0xf0(%0), %%xmm15 \n\t"
      :
      : "r" (Buffer + Index)
      : "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15", "memory"
      );
    TdVmCallGce (0x1E, 0x100, 1, 0xAD90, 0, NULL);
    ByteCount -= 0x100;
  }
  if (Index < Total) {
    CopyMem (Staging, Buffer + Index, ByteCount);
    __asm__ __volatile__ (
      "movdqu (%0), %%xmm0 \n\t"  "movdqu 0x10(%0), %%xmm1 \n\t"  "movdqu 0x20(%0), %%xmm2 \n\t"  "movdqu 0x30(%0), %%xmm3 \n\t"
      "movdqu 0x40(%0), %%xmm4 \n\t"  "movdqu 0x50(%0), %%xmm5 \n\t"  "movdqu 0x60(%0), %%xmm6 \n\t"  "movdqu 0x70(%0), %%xmm7 \n\t"
      "movdqu 0x80(%0), %%xmm8 \n\t"  "movdqu 0x90(%0), %%xmm9 \n\t"  "movdqu 0xa0(%0), %%xmm10 \n\t"  "movdqu 0xb0(%0), %%xmm11 \n\t"
      "movdqu 0xc0(%0), %%xmm12 \n\t"  "movdqu 0xd0(%0), %%xmm13 \n\t"  "movdqu 0xe0(%0), %%xmm14 \n\t"  "movdqu 0xf0(%0), %%xmm15 \n\t"
      :
      : "r" (Staging)
      : "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15", "memory"
      );
    TdVmCallGce (0x1E, ByteCount, 1, 0xAD90, 0, NULL);
  }
}
VOID
PvUefiStreamIn (
  OUT UINT32  *Buffer,
  IN  UINT32  Count
  )
{
  UINT32  Index;
  UINT32  ByteCount;
  UINT32  Total;
  UINT32  Status;
  UINT8   Staging[0x100];

  Total     = (UINT32)Count;
  ByteCount = Total * sizeof (UINT32);
  for (Index = 0; Index + 0x40 <= Total; Index += 0x40) {
    TdVmCallGce (0x1E, 0x100, 0, 0xAD90, 0, &Status);
    __asm__ __volatile__ (
      "movdqu %%xmm0, (%0) \n\t"  "movdqu %%xmm1, 0x10(%0) \n\t"  "movdqu %%xmm2, 0x20(%0) \n\t"  "movdqu %%xmm3, 0x30(%0) \n\t"
      "movdqu %%xmm4, 0x40(%0) \n\t"  "movdqu %%xmm5, 0x50(%0) \n\t"  "movdqu %%xmm6, 0x60(%0) \n\t"  "movdqu %%xmm7, 0x70(%0) \n\t"
      "movdqu %%xmm8, 0x80(%0) \n\t"  "movdqu %%xmm9, 0x90(%0) \n\t"  "movdqu %%xmm10, 0xa0(%0) \n\t"  "movdqu %%xmm11, 0xb0(%0) \n\t"
      "movdqu %%xmm12, 0xc0(%0) \n\t"  "movdqu %%xmm13, 0xd0(%0) \n\t"  "movdqu %%xmm14, 0xe0(%0) \n\t"  "movdqu %%xmm15, 0xf0(%0) \n\t"
      :
      : "r" (Buffer + Index)
      : "memory"
      );
    ByteCount -= 0x100;
  }
  if (Index < Total) {
    TdVmCallGce (0x1E, ByteCount, 0, 0xAD90, 0, &Status);
    __asm__ __volatile__ (
      "movdqu %%xmm0, (%0) \n\t"  "movdqu %%xmm1, 0x10(%0) \n\t"  "movdqu %%xmm2, 0x20(%0) \n\t"  "movdqu %%xmm3, 0x30(%0) \n\t"
      "movdqu %%xmm4, 0x40(%0) \n\t"  "movdqu %%xmm5, 0x50(%0) \n\t"  "movdqu %%xmm6, 0x60(%0) \n\t"  "movdqu %%xmm7, 0x70(%0) \n\t"
      "movdqu %%xmm8, 0x80(%0) \n\t"  "movdqu %%xmm9, 0x90(%0) \n\t"  "movdqu %%xmm10, 0xa0(%0) \n\t"  "movdqu %%xmm11, 0xb0(%0) \n\t"
      "movdqu %%xmm12, 0xc0(%0) \n\t"  "movdqu %%xmm13, 0xd0(%0) \n\t"  "movdqu %%xmm14, 0xe0(%0) \n\t"  "movdqu %%xmm15, 0xf0(%0) \n\t"
      :
      : "r" (Staging)
      : "memory"
      );
    CopyMem (Buffer + Index, Staging, ByteCount);
  }
}
//
// (placeholder, ours) -- image-proven line-count fit for the PvUefiPortIOCall
// and later __LINE__ anchors; no code.
//
//
//
//
//

VOID
PvUefiPortIOCall (
  VOID
  )
{
  UINT32  *Request;
  UINT32  data;
  UINT32  portio_size;
  UINTN   Index;

  DEBUG ((DEBUG_VARIABLE, "PvUefi: %a Ln%d\n", __func__, __LINE__));

  data = PvUefiReadMagic ();
  ASSERT (data == (1));

  // (comment layout here is ours, padded to the image's source-line count; recon anchors)
  // Announce the payload on the 0xAD90 channel: the presence magic, a version-1 marker (1),
  // then the feature-negotiated dword count the host should expect.
  PvUefiWriteMagic (PVUEFI_MAGIC);
  PvUefiWriteMagic (1);

  // Size is gated by the negotiated feature bits: BIT17 -> 0x516C dwords, else
  // BIT16 -> 0x116C, else the base request of 0xC84.
  portio_size = (mFeatures & BIT17) ? 0x516C : (mFeatures & BIT16) ? 0x116C : 0xC84;
  PvUefiWriteMagic (portio_size);

  // Stream the request out. On SEV the dwords cross the port in the clear; on TDX
  // they move through the XMM file via TDCALL, leaving nothing in guest RAM.
  Request = (UINT32 *)&mRequest;
  if (PvUefiTdxEnabled ()) {
    PvUefiStreamOut (Request, portio_size);
  } else {
    for (Index = 0; Index < portio_size; Index++) {
      PvUefiWriteMagic (Request[Index]);
    }
  }

  // The host re-arms the channel between the request and response halves; spin on
  // the presence magic until it reappears.
  while (!PvUefiIsPresent ()) {
    CpuPause ();
  }

  data = PvUefiReadMagic ();
  ASSERT (data == 1);
  data = PvUefiReadMagic ();
  ASSERT (data == portio_size);

  if (PvUefiTdxEnabled ()) {
    PvUefiStreamIn (Request, portio_size);
    return;
  }

  for (Index = 0; Index < portio_size; Index++) {
    Request[Index] = PvUefiReadMagic ();
  }
}

#ifdef PVUEFI_INSTANCE_CRYPT
// (placeholder, ours: image shared-page staging comment; code-free padding below)



















STATIC
EFI_STATUS
MakePagesShared (
  IN VOID   *Buffer,
  IN UINTN  Pages
  )
{
  EFI_STATUS  Status;

  Status = EFI_SUCCESS;
  if (MemEncryptSevIsEnabled ()) {
    DEBUG ((DEBUG_VARIABLE, "PvUefi: %a Ln%d\n", __func__, __LINE__));
    Status = MemEncryptSevClearPageEncMask (
               0,
               (PHYSICAL_ADDRESS)(UINTN)Buffer,
               Pages
               );
  }

  if (PvUefiTdxEnabled ()) {
    DEBUG ((DEBUG_VARIABLE, "PvUefi: %a Ln%d\n", __func__, __LINE__));
    Status = MemEncryptTdxSetPageSharedBit (
               0,
               (PHYSICAL_ADDRESS)(UINTN)Buffer,
               Pages
               );
  }



  ASSERT_EFI_ERROR (Status);
  return Status;
}
#endif
STATIC
UINT64 *
PvUefiPlaceRequest (
  VOID
  )
{
  if (PvUefiRequestInPlace ()) {
    return &mRequestPa;
  }
  if (mRequestSharedPA == 0) {
    mRequestSharedPA = PcdGet64 (PcdOvmfPvUefiSharedMemBase);
    ASSERT (mRequestSharedPA != 0);
    ASSERT (sizeof (PVUEFI_REQUEST_V1) <= PcdGet64 (PcdOvmfPvUefiSharedMemSize));
    mRequestSharedVA = (VOID *)(UINTN)mRequestSharedPA;
  }
  CopyMem (mRequestSharedVA, &mRequest, sizeof (PVUEFI_REQUEST_V1));
  return &mRequestSharedPA;
}

STATIC
VOID
PvUefiRetrieveRequest (
  VOID
  )
{
  if (PvUefiRequestInPlace ()) {
    return;
  }




  ASSERT (mRequestSharedVA != NULL);
  CopyMem (&mRequest, mRequestSharedVA, sizeof (PVUEFI_REQUEST_V1));
}



VOID
PvUefiCall (
  VOID
  )
{
  UINT64  *RequestPaPtr;
  UINT64  RequestPa;

  if (PvUefiIsConfidentialDeferred () && PvUefiGoneVirtual ()) {
    DEBUG ((DEBUG_VARIABLE, "PvUefi: %a Ln%d\n", __func__, __LINE__));
    PvUefiPortIOCall ();
    return;
  }

  RequestPaPtr = PvUefiPlaceRequest ();
  RequestPa    = *RequestPaPtr;



  DEBUG ((DEBUG_VARIABLE, "PvUefi: %a Ln%d - RequestPA=0x%Lx\n", __func__, __LINE__, RequestPa));
  PvUefiWrite (0, RequestPa);
  while ((PvUefiRead (0) & 3) == 2) {
    CpuPause ();
  }
  PvUefiRetrieveRequest ();
}

#ifdef PVUEFI_INSTANCE_CRYPT
// (placeholder, ours: shared-page staging section comment; code-free padding)








































STATIC
EFI_STATUS
MakePagesPrivate (
  IN VOID   *Buffer,
  IN UINTN  Pages
  )
{
  EFI_STATUS  Status;

  Status = EFI_SUCCESS;
  if (MemEncryptSevIsEnabled ()) {
    DEBUG ((DEBUG_VARIABLE, "PvUefi: %a Ln%d\n", __func__, __LINE__));
    Status = MemEncryptSevSetPageEncMask (
               0,
               (PHYSICAL_ADDRESS)(UINTN)Buffer,
               Pages
               );
  }

  if (PvUefiTdxEnabled ()) {
    DEBUG ((DEBUG_VARIABLE, "PvUefi: %a Ln%d\n", __func__, __LINE__));
    Status = MemEncryptTdxClearPageSharedBit (
               0,
               (PHYSICAL_ADDRESS)(UINTN)Buffer,
               Pages
               );
  }



  ASSERT_EFI_ERROR (Status);
  return Status;
}

// (placeholder, ours)
VOID *
AllocateSharedPages (
  IN UINTN  NumPages
  )
{
  VOID  *Pages;






  ASSERT (!PvUefiGoneVirtual ());
  DEBUG ((DEBUG_VARIABLE, "AllocateSharedPages: Pages: %lu\n", (UINT64)NumPages));
  Pages = AllocateRuntimePages (NumPages);


  ASSERT (Pages != NULL);
  MakePagesShared (Pages, NumPages);
  return Pages;
}


VOID *
AllocateAndCopyToSharedPages (
  IN VOID   *Ptr,
  IN UINTN  Size
  )
{
  VOID   *Shared;
  UINTN  Pages;

  if (!PvUefiIsConfidentialDeferred ()) {
    return Ptr;
  }

  if (Size == 0) {
    return NULL;
  }

  Pages = EFI_SIZE_TO_PAGES (Size);
  DEBUG ((
    DEBUG_VARIABLE, "AllocateAndCopyToSharedPages: Size: %lu Pages: %lu\n",
    (UINT64)Size, (UINT64)Pages
    ));

  Shared = AllocateSharedPages (Pages);
  CopyMem (Shared, Ptr, Size);
  return Shared;
}


VOID
CopyFromSharedPages (
  IN VOID   *Dst,
  IN UINTN  Size,
  IN VOID   *Shared
  )
{
  if ((Size != 0) & PvUefiIsConfidentialDeferred ()) {
    CopyMem (Dst, Shared, Size);
  }
}


VOID
FreeSharedPages (
  IN VOID   *Buffer,
  IN UINTN  Size
  )
{
  UINTN  Pages;

  if ((Size != 0) & PvUefiIsConfidentialDeferred ()) {
    Pages = EFI_SIZE_TO_PAGES (Size);
    MakePagesPrivate (Buffer, Pages);
    FreePages (Buffer, Pages);
  }
}



#endif
// (placeholder, ours: image comment gap before PvUefiInitRequest; code-free padding)
#ifndef PVUEFI_FEATURE_EARLY
VOID
PvUefiNegotiateFeatures (
  VOID
  )
{
  UINT32  Caps;
  Caps = PvUefiReadFeatures () & 0x3F0000;
  if (Caps != mFeatures) {
    mFeatures = Caps;
    PvUefiWriteFeatures ();
  }
}
BOOLEAN
EFIAPI
PvUefiSnpKnownApicIdsSupported (
  VOID
  )
{
  PvUefiNegotiateFeatures ();
  return (BOOLEAN)((mFeatures & BIT21) != 0);
}
#endif
UINT32
PvUefiMaxDataSize (
  VOID
  )
{
  UINT32  Features;
  UINT32  Size;

  Features = mFeatures;
  Size     = 0x447c;
  if ((Features & BIT16) == 0) {
    Size = 0x2f7c;
  }

  if ((Features & BIT17) == 0) {
    return Size;
  }

  return 0x1447c;
}
#line 718



















































































STATIC VOID PvUefiInitRequest (UINT32 Call);
EFI_STATUS  EFIAPI  PvUefiLogBootInfo (IN UINT32 Event, IN EFI_STATUS Status);
EFI_STATUS
EFIAPI
PvUefiLogBootInfoEvent3 (
  VOID
  )
{
  return PvUefiLogBootInfo (3, 0);
}
#line 1309
EFI_STATUS
EFIAPI
PvUefiLogBootInfo (
  IN  UINT32      Event,
  IN  EFI_STATUS  Status
  )
{
  UINT64  *Args;

  if (!PvUefiGoneVirtual ()) {
    PERF_FUNCTION_BEGIN ();
  }

  DEBUG ((DEBUG_VARIABLE, "PvUefi: %a Ln%d\n", __func__, __LINE__));

  PvUefiInitRequest (PvUefiCallLogBootInfo);

  Args    = (UINT64 *)mRequest.Raw;
  Args[0] = Event;
  Args[1] = (UINT64)Status;

  PvUefiCall ();

  if (!PvUefiGoneVirtual ()) {
    PERF_FUNCTION_END ();
  }

  return (EFI_STATUS)mRequest.Header.RequestSize;
}
#line 804
STATIC VOID
PvUefiInitRequest (
  UINT32  Call
  )
{
  UINT32  Features;
  UINTN   RequestSize;

  DEBUG ((DEBUG_VARIABLE, "PvUefi: %a Ln%d - PVUEFI_CALL=%d\n", "InitRequest", __LINE__, Call));
  PvUefiNegotiateFeatures ();

  if (mRequestPa == 0) {
    mRequestPa = (UINT64)(UINTN)&mRequest;
  }

  ZeroMem (&mRequest, sizeof (PVUEFI_REQUEST_V1));
  mRequest.Header.Version     = 1;
  mRequest.Header.Call        = Call;
  mRequest.Header.RequestSize = EFI_UNSUPPORTED;

  Features    = mFeatures;
  RequestSize = sizeof (PVUEFI_REQUEST_V1);
  if ((Features & BIT17) != 0) {
    mRequest.Header.RequestSize = RequestSize;
  } else {
    RequestSize = 0x45b0;
    if ((Features & BIT16) != 0) {
      mRequest.Header.RequestSize = RequestSize;
    }
  }
  DEBUG ((
    DEBUG_VARIABLE,
    "PvUefi: %a Ln%d - mRequest.Header.RequestSize=0x%Lx\n",
    "InitRequest",
    __LINE__,
    mRequest.Header.RequestSize
    ));
}
VOID
EFIAPI
PvUefiKernelPageTablesEnabled (
  VOID
  )
{
  DEBUG ((DEBUG_VARIABLE, "PvUefi: %a Ln%d\n", __func__, __LINE__));
}






















EFI_STATUS
EFIAPI
PvUefiSetMode (
  IN  UINT32  Mode
  )
{
  DEBUG ((DEBUG_VARIABLE, "PvUefi: %a Ln%d\n", __func__, __LINE__));
  if (!PvUefiGoneVirtual ()) {
    PERF_FUNCTION_BEGIN ();
  }

  DEBUG ((DEBUG_VARIABLE, "PvUefi: SetMode(%d)\n", Mode));

  PvUefiInitRequest (PvUefiCallSetMode);

  mRequest.SetMode.Mode = Mode;

  PvUefiCall ();

  if (!PvUefiGoneVirtual ()) {
    PERF_FUNCTION_END ();
  }

  return (EFI_STATUS)mRequest.Header.RequestSize;
}

#define PVUEFI_CALL_LOG_BOOT_INFO          0xb    // host-call selector (ours: name)
#define PVUEFI_FEATURE_FALLBACK_EMULATION  BIT18  // host-offered feature bit in reg 3 (ours: name)
//
// Public PvUefiLib API (name ours; Google's unknown): negotiate the host feature word, then report
// EFI_SUCCESS if the fallback-emulation feature (BIT18) was offered, else EFI_UNSUPPORTED. Distinct
// from FallbackEmulationLib's PvUefiQueryFallbackEmulation (which reads a GUID HOB). FallbackEmulation-
// Enabled calls this, which keeps it emitted in BdsDxe between PvUefiSetMode and PvUefiIsConfidential
// (external, non-EFIAPI, no shadow frame; gc-sections drops it where nothing calls it). Line count
// held neutral by the #line below so no PvUefiLib consumer's __LINE__ / ctor list moves.
//
EFI_STATUS
PvUefiFallbackEmulationSupported (
  VOID
  )
{
  PvUefiNegotiateFeatures ();
  return (mFeatures & PVUEFI_FEATURE_FALLBACK_EMULATION) ? EFI_SUCCESS : EFI_UNSUPPORTED;
}
#line 900
EFI_STATUS
EFIAPI
PvUefiGetVariable (
  IN     CHAR16    *VariableName,
  IN     EFI_GUID  *VendorGuid,
  OUT    UINT32    *Attributes OPTIONAL,
  IN OUT UINTN     *DataSize,
  OUT    VOID      *Data OPTIONAL
  )
{
  EFI_STATUS  Status;
  UINTN       Size;
  INT32       MaxSize;
  UINTN       OutSize;
  BOOLEAN     TooSmall;

  Status = EFI_INVALID_PARAMETER;
  if ((VariableName != NULL) && (DataSize != NULL) && (VendorGuid != NULL)) {
    Size = *DataSize;
    if (!PvUefiGoneVirtual ()) {
      PERF_FUNCTION_BEGIN ();
    }

    DEBUG ((DEBUG_VARIABLE, "PvUefi: GetVariable(%s, %g, %d)\n", VariableName, VendorGuid, *DataSize));

    PvUefiInitRequest (PvUefiCallGetVariable);

    MaxSize = PvUefiMaxDataSize ();
    if (*DataSize > MaxSize) {
      DEBUG ((DEBUG_VARIABLE, "PvUefi: Changing data size to maximun size: %d\n", MaxSize));
      Size = MaxSize;
    }

    StrnCpyS (mRequest.GetVariable.VariableName, 0x80, VariableName, 0x7f);
    mRequest.GetVariable.VendorGuid = *VendorGuid;
    if (Data != NULL) {
      mRequest.GetVariable.DataSize = Size;
    }

    PvUefiCall ();

    Status = (EFI_STATUS)mRequest.Header.RequestSize;
    if (!EFI_ERROR (Status)) {
      OutSize   = mRequest.GetVariable.DataSize;
      Status    = EFI_BUFFER_TOO_SMALL;
      TooSmall  = (BOOLEAN)(*DataSize < OutSize);
      *DataSize = OutSize;
      if (!TooSmall) {
        Status = EFI_INVALID_PARAMETER;
      }

      if (!(TooSmall || (Data == NULL))) {
        CopyMem (Data, mRequest.GetVariable.Data, OutSize);
        if (Attributes != NULL) {
          *Attributes = mRequest.GetVariable.Attributes;
        }

        if (!PvUefiGoneVirtual ()) {
          PERF_FUNCTION_END ();
        }

        return (EFI_STATUS)mRequest.Header.RequestSize;
      }
    }
  }

  return Status;
}

EFI_STATUS
EFIAPI
PvUefiGetNextVariableName (
  IN OUT UINTN     *VariableNameSize,
  IN OUT CHAR16    *VariableName,
  IN OUT EFI_GUID  *VendorGuid
  )
{
  EFI_STATUS  Status;
  UINTN       Need;

  if (!PvUefiGoneVirtual ()) {
    PERF_FUNCTION_BEGIN ();
  }

  Status = EFI_INVALID_PARAMETER;
  if ((VariableNameSize != NULL) && (VariableName != NULL) && (VendorGuid != NULL)) {
    DEBUG ((
      DEBUG_VARIABLE,
      "PvUefi: GetNextVariableName(%d, %s, %g)\n",
      *VariableNameSize,
      VariableName,
      VendorGuid
      ));

    PvUefiInitRequest (PvUefiCallGetNextVariableName);

    mRequest.GetNextVariableName.NameSize = *VariableNameSize;
    StrnCpyS (mRequest.GetNextVariableName.VariableName, 0x80, VariableName, 0x7f);
    mRequest.GetNextVariableName.VendorGuid = *VendorGuid;

    PvUefiCall ();

    Status = (EFI_STATUS)mRequest.Header.RequestSize;
    if (!EFI_ERROR (Status)) {
      Need = (StrLen (mRequest.GetNextVariableName.VariableName) << 1) + 2;
      if (*VariableNameSize < Need) {
        *VariableNameSize = Need;
        Status            = EFI_BUFFER_TOO_SMALL;
      } else {
        *VendorGuid = mRequest.GetNextVariableName.VendorGuid;
        StrnCpyS (
          VariableName,
          *VariableNameSize >> 1,
          mRequest.GetNextVariableName.VariableName,
          (*VariableNameSize >> 1) - 1
          );
        if (!PvUefiGoneVirtual ()) {
          PERF_FUNCTION_END ();
        }

        Status = EFI_SUCCESS;
      }
    }
  }

  return Status;
}

EFI_STATUS
EFIAPI
PvUefiSetVariable (
  IN  CHAR16    *VariableName,
  IN  EFI_GUID  *VendorGuid,
  IN  UINT32    Attributes,
  IN  UINTN     DataSize,
  IN  VOID      *Data
  )
{
  if (!PvUefiGoneVirtual ()) {
    PERF_FUNCTION_BEGIN ();
  }

  DEBUG ((
    DEBUG_VARIABLE,
    "PvUefi: SetVariable(%s, %g, %x, %d)\n",
    VariableName,
    VendorGuid,
    Attributes,
    DataSize
    ));

  PvUefiInitRequest (PvUefiCallSetVariable);

  if (DataSize >= PvUefiMaxDataSize ()) {
    return EFI_INVALID_PARAMETER;
  }

  StrnCpyS (mRequest.GetVariable.VariableName, 0x80, VariableName, 0x7f);
  mRequest.GetVariable.VendorGuid = *VendorGuid;
  mRequest.GetVariable.Attributes = Attributes;
  mRequest.GetVariable.DataSize   = DataSize;
  CopyMem (mRequest.GetVariable.Data, Data, DataSize);

  PvUefiCall ();

  if (!PvUefiGoneVirtual ()) {
    PERF_FUNCTION_END ();
  }

  return (EFI_STATUS)mRequest.Header.RequestSize;
}

EFI_STATUS
EFIAPI
PvUefiQueryVariableInfo (
  IN  UINT32  Attributes,
  OUT UINT64  *MaximumVariableStorageSize,
  OUT UINT64  *RemainingVariableStorageSize,
  OUT UINT64  *MaximumVariableSize
  )
{
  UINT64  MaxVariableSize;
  UINTN   MaxDataSize;

  if (!PvUefiGoneVirtual ()) {
    PERF_FUNCTION_BEGIN ();
  }
  DEBUG ((DEBUG_VARIABLE, "PvUefi: QueryVariableInfo()\n"));
  PvUefiInitRequest (PvUefiCallQueryVariableInfo);
  mRequest.QueryVariableInfo.Attributes = Attributes;
  PvUefiCall ();
  *MaximumVariableStorageSize   = mRequest.QueryVariableInfo.MaximumVariableStorageSize;
  *RemainingVariableStorageSize = mRequest.QueryVariableInfo.RemainingVariableStorageSize;
  MaxVariableSize               = mRequest.QueryVariableInfo.MaximumVariableSize;
  *MaximumVariableSize = MaxVariableSize;
  MaxDataSize = PvUefiMaxDataSize ();
  if (MaxVariableSize > MaxDataSize) {
    MaxVariableSize = MaxDataSize;
  }
  *MaximumVariableSize = MaxVariableSize;
  if (!PvUefiGoneVirtual ()) {
    PERF_FUNCTION_END ();
  }
  return EFI_SUCCESS;
}
EFI_STATUS
EFIAPI
PvUefiLogModuleLoadEvent (
  IN  CONST CHAR8  *ModuleName,
  IN  UINT64       Address
  )
{
  if (!PvUefiGoneVirtual ()) {
    PERF_FUNCTION_BEGIN ();
  }

  DEBUG ((DEBUG_VARIABLE, "PvUefi: %a Ln%d\n", __func__, __LINE__));

  PvUefiInitRequest (PvUefiCallLogModuleLoadEvent);

  AsciiStrnCpyS (
    mRequest.LogModuleLoad.Name,
    sizeof (mRequest.LogModuleLoad.Name),
    ModuleName,
    sizeof (mRequest.LogModuleLoad.Name) - 1
    );
  mRequest.LogModuleLoad.Address = Address;

  PvUefiCall ();

  if (!PvUefiGoneVirtual ()) {
    PERF_FUNCTION_END ();
  }

  return (EFI_STATUS)mRequest.Header.RequestSize;
}


#ifdef PVUEFI_INSTANCE_CRYPT
EFI_STATUS
EFIAPI
PvUefiAuthenticodeVerify (
  IN  CONST UINT8     *AuthData,
  IN  UINTN           DataSize,
  IN  CONST UINT8     *TrustedCert,
  IN  UINTN           CertSize,
  IN  CONST UINT8     *ImageHash,
  IN  UINTN           HashSize,
  IN  CONST EFI_TIME  *Time
  )
{
  VOID  *AuthShared;
  VOID  *CertShared;
  VOID  *HashShared;

  if (!PvUefiGoneVirtual ()) {
    PERF_FUNCTION_BEGIN ();
  }

  DEBUG ((DEBUG_VARIABLE, "PvUefi: AuthenticodeVerify()\n"));

  AuthShared = AllocateAndCopyToSharedPages ((VOID *)AuthData, DataSize);
  CertShared = AllocateAndCopyToSharedPages ((VOID *)TrustedCert, CertSize);
  HashShared = AllocateAndCopyToSharedPages ((VOID *)ImageHash, HashSize);

  PvUefiInitRequest (PvUefiCallAuthenticodeVerify);

  mRequest.AuthenticodeVerify.AuthData    = AuthShared;
  mRequest.AuthenticodeVerify.DataSize    = DataSize;
  mRequest.AuthenticodeVerify.TrustedCert = CertShared;
  mRequest.AuthenticodeVerify.CertSize    = CertSize;
  mRequest.AuthenticodeVerify.ImageHash   = HashShared;
  mRequest.AuthenticodeVerify.HashSize    = HashSize;
  mRequest.AuthenticodeVerify.Time        = *Time;

  PvUefiCall ();

  FreeSharedPages (AuthShared, DataSize);
  FreeSharedPages (CertShared, CertSize);
  FreeSharedPages (HashShared, HashSize);

  if (!PvUefiGoneVirtual ()) {
    PERF_FUNCTION_END ();
  }

  return (EFI_STATUS)mRequest.Header.RequestSize;
}

__attribute__((naked))
EFI_STATUS
EFIAPI
PvUefiPkcs7GetSigners (
  IN     CONST UINT8  *P7Data,
  IN     UINTN        P7Length,
  OUT    UINT8        *CertStack,
  IN OUT UINTN        *StackLength,
  OUT    UINT8        *TrustedCert,
  IN OUT UINTN        *CertLength
  )
{
  //
  // (ours) HACKY byte-exact reconstruction (inline asm), twin of IsCert's.
  // Body = image PvUefiPkcs7GetSigners bytes transcribed with symbolic refs; the
  // TU-local DEBUG/ASSERT strings and __FUNCTION__ are redefined here in a
  // mergeable .rodata.str1.1 block (identical bytes -> LLD merges with shared copies).
  // The file is #line-bracketed so __FILE__/__LINE__ in the other functions'
  // ASSERT/DEBUG records stay identical.  Faithful C stays in sibling PvUefiLib.c;
  // INF PvUefiCryptLib.inf selects this file.  Switch back: point
  // PvUefiCryptLib.inf [Sources] at PvUefiLib.c .
  //
  __asm__ volatile (
    "pushq %r15\n\t"
    "pushq %r14\n\t"
    "pushq %r13\n\t"
    "pushq %r12\n\t"
    "pushq %rsi\n\t"
    "pushq %rdi\n\t"
    "pushq %rbp\n\t"
    "pushq %rbx\n\t"
    "subq $0x48, %rsp\n\t"
    "movq %r9, %r14\n\t"
    "movq %r8, %r15\n\t"
    "movq %rdx, %rbx\n\t"
    "movq %rcx, %r12\n\t"
    "callq PvUefiGoneVirtual\n\t"
    "testb %al, %al\n\t"
    "jne 10f\n\t"
    "pushq $0x40\n\t"
    "popq %rcx\n\t"
    "callq LogPerformanceMeasurementEnabled\n\t"
    "testb %al, %al\n\t"
    "je 10f\n\t"
    "movl $0x30, 0x20(%rsp)\n\t"
    "leaq gEfiCallerIdGuid(%rip), %rcx\n\t"
    "leaq .LpkFUNC(%rip), %r8\n\t"
    "xorl %edx, %edx\n\t"
    "xorl %r9d, %r9d\n\t"
    "callq LogPerformanceMeasurement\n\t"
    "10:\n\t"
    "movq 0xb8(%rsp), %rbp\n\t"
    "movq 0xb0(%rsp), %r13\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb %al, %al\n\t"
    "je 11f\n\t"
    "movl $0x100, %ecx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb %al, %al\n\t"
    "je 11f\n\t"
    "leaq .Lstr18(%rip), %rdx\n\t"
    "movl $0x100, %ecx\n\t"
    "callq DebugPrint\n\t"
    "11:\n\t"
    "movq (%r14), %rdi\n\t"
    "movq (%rbp), %rsi\n\t"
    "testq %r15, %r15\n\t"
    "sete %al\n\t"
    "testq %r13, %r13\n\t"
    "sete %cl\n\t"
    "cmpb %cl, %al\n\t"
    "je 12f\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb %al, %al\n\t"
    "je 13f\n\t"
    "movl $0x80000000, %ecx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb %al, %al\n\t"
    "je 13f\n\t"
    "leaq .Lstr19(%rip), %rdx\n\t"
    "movl $0x80000000, %ecx\n\t"
    "callq DebugPrint\n\t"
    "13:\n\t"
    "callq DebugAssertEnabled\n\t"
    "testb %al, %al\n\t"
    "je 12f\n\t"
    "leaq .Lstr2(%rip), %rcx\n\t"
    "leaq .Lstr20(%rip), %r8\n\t"
    "movl $0x4bd, %edx\n\t"
    "callq DebugAssert\n\t"
    "12:\n\t"
    "movq %rdi, 0x30(%rsp)\n\t"
    "movq %rsi, 0x28(%rsp)\n\t"
    "pushq $0x7\n\t"
    "popq %rdi\n\t"
    "callq PvUefiInitRequest\n\t"
    "movq %r12, %rdi\n\t"
    "movq %rbx, %rsi\n\t"
    "callq AllocateAndCopyToSharedPages\n\t"
    "movq %rax, %r12\n\t"
    "movq %r15, %rax\n\t"
    "orq %r13, %rax\n\t"
    "jne 20f\n\t"
    "movq %r12, mRequestWrapper+0x1010(%rip)\n\t"
    "movq %rbx, mRequestWrapper+0x1018(%rip)\n\t"
    "andq $0x0, mRequestWrapper+0x1020(%rip)\n\t"
    "andq $0x0, mRequestWrapper+0x1028(%rip)\n\t"
    "andq $0x0, mRequestWrapper+0x1030(%rip)\n\t"
    "andq $0x0, mRequestWrapper+0x1038(%rip)\n\t"
    "callq PvUefiCall\n\t"
    "xorl %eax, %eax\n\t"
    "cmpq %rax, mRequestWrapper+0x1008(%rip)\n\t"
    "jne 99f\n\t"
    "movq mRequestWrapper+0x1028(%rip), %rax\n\t"
    "movq %rax, (%r14)\n\t"
    "movq mRequestWrapper+0x1038(%rip), %rax\n\t"
    "movq %rax, (%rbp)\n\t"
    "jmp 99f\n\t"
    "20:\n\t"
    "movq %r15, %rdi\n\t"
    "movq 0x30(%rsp), %rsi\n\t"
    "callq AllocateAndCopyToSharedPages\n\t"
    "movq %r15, 0x38(%rsp)\n\t"
    "movq %rax, %rbp\n\t"
    "movq %r13, %rdi\n\t"
    "movq 0x28(%rsp), %r13\n\t"
    "movq %r13, %rsi\n\t"
    "callq AllocateAndCopyToSharedPages\n\t"
    "movq %rax, %r15\n\t"
    "movq %r12, mRequestWrapper+0x1010(%rip)\n\t"
    "movq %rbx, mRequestWrapper+0x1018(%rip)\n\t"
    "movq %rbp, mRequestWrapper+0x1020(%rip)\n\t"
    "movq %r14, 0x40(%rsp)\n\t"
    "movq (%r14), %rax\n\t"
    "movq %rax, mRequestWrapper+0x1028(%rip)\n\t"
    "movq %r15, mRequestWrapper+0x1030(%rip)\n\t"
    "movq 0xb8(%rsp), %rax\n\t"
    "movq (%rax), %rax\n\t"
    "movq %rax, mRequestWrapper+0x1038(%rip)\n\t"
    "callq PvUefiCall\n\t"
    "cmpq $0x0, mRequestWrapper+0x1008(%rip)\n\t"
    "jne 30f\n\t"
    "movq 0x38(%rsp), %rdi\n\t"
    "movq %rbp, %r14\n\t"
    "movq 0x40(%rsp), %rsi\n\t"
    "callq DebugAssertEnabled\n\t"
    "testb %al, %al\n\t"
    "movq 0x30(%rsp), %rbp\n\t"
    "je 21f\n\t"
    "cmpq mRequestWrapper+0x1028(%rip), %rbp\n\t"
    "je 21f\n\t"
    "leaq .Lstr2(%rip), %rcx\n\t"
    "leaq .Lstr21(%rip), %r8\n\t"
    "movl $0x4eb, %edx\n\t"
    "callq DebugAssert\n\t"
    "21:\n\t"
    "callq DebugAssertEnabled\n\t"
    "testb %al, %al\n\t"
    "movq %r14, %rbp\n\t"
    "je 22f\n\t"
    "movq 0x28(%rsp), %rax\n\t"
    "cmpq mRequestWrapper+0x1038(%rip), %rax\n\t"
    "je 22f\n\t"
    "leaq .Lstr2(%rip), %rcx\n\t"
    "leaq .Lstr22(%rip), %r8\n\t"
    "movl $0x4ec, %edx\n\t"
    "callq DebugAssert\n\t"
    "22:\n\t"
    "movq (%rsi), %rsi\n\t"
    "movq %rbp, %rdx\n\t"
    "callq CopyFromSharedPages\n\t"
    "movq 0xb8(%rsp), %rax\n\t"
    "movq (%rax), %rsi\n\t"
    "movq 0xb0(%rsp), %rdi\n\t"
    "movq %r15, %rdx\n\t"
    "callq CopyFromSharedPages\n\t"
    "movq 0x28(%rsp), %r13\n\t"
    "30:\n\t"
    "movq %r12, %rdi\n\t"
    "movq %rbx, %rsi\n\t"
    "callq FreeSharedPages\n\t"
    "movq %rbp, %rdi\n\t"
    "movq 0x30(%rsp), %rsi\n\t"
    "callq FreeSharedPages\n\t"
    "movq %r15, %rdi\n\t"
    "movq %r13, %rsi\n\t"
    "callq FreeSharedPages\n\t"
    "callq PvUefiGoneVirtual\n\t"
    "testb %al, %al\n\t"
    "jne 99f\n\t"
    "pushq $0x40\n\t"
    "popq %rcx\n\t"
    "callq LogPerformanceMeasurementEnabled\n\t"
    "testb %al, %al\n\t"
    "je 99f\n\t"
    "movl $0x31, 0x20(%rsp)\n\t"
    "leaq gEfiCallerIdGuid(%rip), %rcx\n\t"
    "leaq .LpkFUNC(%rip), %r8\n\t"
    "xorl %edx, %edx\n\t"
    "xorl %r9d, %r9d\n\t"
    "callq LogPerformanceMeasurement\n\t"
    "99:\n\t"
    "movq mRequestWrapper+0x1008(%rip), %rax\n\t"
    "addq $0x48, %rsp\n\t"
    "popq %rbx\n\t"
    "popq %rbp\n\t"
    "popq %rdi\n\t"
    "popq %rsi\n\t"
    "popq %r12\n\t"
    "popq %r13\n\t"
    "popq %r14\n\t"
    "popq %r15\n\t"
    "retq\n\t"
    ".section .rodata.str1.1,\"aMS\",@progbits,1\n\t"
    ".LpkFUNC:\n\t"
    ".asciz \"PvUefiPkcs7GetSigners\"\n\t"
    ".Lstr18:\n\t"
    ".ascii \"PvUefi: Pkcs7GetSigners()\"\n\t"
    ".byte 0x0a, 0x00\n\t"
    ".Lstr19:\n\t"
    ".ascii \"PvUefi: Pkcs7GetSigners error: CertBuffer and TrustedCert must both be NULL or set.\"\n\t"
    ".byte 0x0a, 0x00\n\t"
    ".Lstr2:\n\t"
    ".asciz \"PvUefiLib.c\"\n\t"
    ".Lstr20:\n\t"
    ".asciz \"((BOOLEAN)(0==1))\"\n\t"
    ".Lstr21:\n\t"
    ".asciz \"InitialBufferSize == mRequestWrapper.mRequestStruct.Pkcs7GetSigners.BufferSize\"\n\t"
    ".Lstr22:\n\t"
    ".asciz \"InitialCertSize == mRequestWrapper.mRequestStruct.Pkcs7GetSigners.CertSize\"\n\t"
  );
}
#line 1280 "PvUefiLib.c"

EFI_STATUS
EFIAPI
PvUefiX509GetTbsCert (
  IN  CONST UINT8  *Cert,
  IN  UINTN        CertSize,
  OUT UINT8        **TBSCert,
  OUT UINTN        *TBSCertSize
  )
{
  VOID  *CertShared;

  if (!PvUefiGoneVirtual ()) {
    PERF_FUNCTION_BEGIN ();
  }

  DEBUG ((DEBUG_VARIABLE, "PvUefi: X509GetTbsCert()\n"));

  CertShared = AllocateAndCopyToSharedPages ((VOID *)Cert, CertSize);
  PvUefiInitRequest (PvUefiCallX509GetTbsCert);
  mRequest.X509GetTbsCert.Cert     = CertShared;
  mRequest.X509GetTbsCert.CertSize = CertSize;
  PvUefiCall ();
  if (mRequest.Header.RequestSize == 0) {
    //
    // The host returns a pointer into the shared Cert copy; translate it to the matching offset in
    // the caller's Cert buffer.
    //
    *TBSCert = (UINT8 *)Cert +
               ((UINTN)mRequest.X509GetTbsCert.TbsCert - (UINTN)mRequest.X509GetTbsCert.Cert);
    *TBSCertSize = mRequest.X509GetTbsCert.TbsCertSize;
  }
  FreeSharedPages (CertShared, CertSize);

  if (!PvUefiGoneVirtual ()) {
    PERF_FUNCTION_END ();
  }

  return (EFI_STATUS)mRequest.Header.RequestSize;
}
#endif
//
// GCE's AmdSevDxe AllowUnacceptedMemory logs boot event 3 through this 0-arg out-of-line wrapper
// (name ours; Google's unknown), placed immediately before PvUefiLogBootInfo as in the image.
// External linkage keeps it out-of-line at -Oz, so AmdSevDxe emits a call and the wrapper tail-calls
// PvUefiLogBootInfo. A forward declaration is needed because the wrapper precedes the definition
// (PvUefiLib.c does not include its own header). The #line directive below restores
// PvUefiLogBootInfo's numbering so its embedded __LINE__, and every later __LINE__ in this file, is
// unchanged for every PvUefiLib consumer.
//
#line 1338

//
// (placeholder, ours) -- 13 source lines held here, line-for-line. Google's PvUefiLib.c keeps
// a function in this slot next to PvUefiLogBootInfo: lane4 found a 0-arg EFIAPI tail-call
// wrapper around PvUefiLogBootInfo (3, 0), called by AmdSevDxe AllowUnacceptedMemory, that can
// be dropped in here without shifting anything. PvUefiQueryFallbackEmulation used to live here;
// it moved to FallbackEmulationLib because the image keeps the fallback-emulation query local to
// the fallback code (it reads a GUID HOB, not the host feature word). Held line-count-neutral so
// every function below keeps its embedded __LINE__ and ProcessLibraryConstructorList stays
// byte-identical across all PvUefiLib consumers.
//




EFI_STATUS
EFIAPI
PvUefiRegisterLockedVariable (
  IN  CHAR16    *VariableName,
  IN  EFI_GUID  *VendorGuid
  )
{
  if (!PvUefiGoneVirtual ()) {
    PERF_FUNCTION_BEGIN ();
  }

  PvUefiInitRequest (PvUefiCallRegisterLockedVariable);

  StrnCpyS (mRequest.GetVariable.VariableName, 0x80, VariableName, 0x7f);
  mRequest.GetVariable.VendorGuid = *VendorGuid;

  PvUefiCall ();

  if (!PvUefiGoneVirtual ()) {
    PERF_FUNCTION_END ();
  }

  return (EFI_STATUS)mRequest.Header.RequestSize;
}
















STATIC
VOID
PvUefiInitFirmwareInfo (
  VOID
  )
{
  EFI_STATUS  Status;
  UINTN       DataSize;
  UINT32      FirmwareVersion;

  if (!mFirmwareInfo.Initialized) {
    DataSize = sizeof (FirmwareVersion);
    Status   = PvUefiGetVariable (
                 L"FirmwareVersion",
                 &gPvUefiFirmwareVersionGuid,
                 NULL,
                 &DataSize,
                 &FirmwareVersion
                 );
    if (Status != EFI_SUCCESS) {

      ASSERT (Status == EFI_NOT_FOUND);

      FirmwareVersion = 0;
    }
    ASSERT (DataSize == sizeof (FirmwareVersion));
    mFirmwareInfo.VersionPresent = (BOOLEAN)(FirmwareVersion != 0);
    if (FirmwareVersion == 0)
      UnicodeSPrint (mFirmwareInfo.Info, sizeof (mFirmwareInfo.Info), L"");
    else
      UnicodeSPrint (mFirmwareInfo.Info, sizeof (mFirmwareInfo.Info), L"GCE Virtual Firmware v%u", FirmwareVersion);
    mFirmwareInfo.Initialized = TRUE;
  }
}
CHAR16 *
PvUefiGetFirmwareInfo (VOID)
{
  DEBUG ((DEBUG_VARIABLE, "PvUefi: %a Ln%d\n", __func__, __LINE__));
  PvUefiInitFirmwareInfo ();
  return mFirmwareInfo.Info;
}

typedef struct {
  CHAR8    Signature[16];
  UINT8    CcType;
  UINT8    Reserved[15];
} GCE_NONHOST_INFO;

GCE_NONHOST_INFO *
BuildNonHostInfo (
  OUT GCE_NONHOST_INFO  *Info,
  ...
  )
{
  UINT8  CcType;

  if (MemEncryptSevSnpIsEnabled ()) {
    CcType = 4;
  } else if (MemEncryptSevEsIsEnabled ()) {
    CcType = 2;
  } else if (MemEncryptSevIsEnabled ()) {
    CcType = 1;
  } else {
    CcType = PvUefiTdxEnabled () ? 3 : 0;
  }

  ((UINT64 *)Info->Signature)[1] = 0x006f666e4974736fULL;
  ((UINT64 *)Info->Signature)[0] = 0x486e6f4e20454347ULL;
  Info->CcType      = CcType;
  Info->Reserved[0] = 0;
  { UINTN Index = 0; do { Info->Reserved[Index + 1] = 0; __asm__ ("" : "+r" (Index)); Index++; } while (Index != sizeof (Info->Reserved) - 1); }

  return Info;
}

#ifdef PVUEFI_INSTANCE_CRYPT
//
// (ours) PvUefiIsConfidential defined here, after PvUefiX509GetTbsCert, so its external
// .text slot lands at the image position (just before the deferred static
// PvUefiRequestInPlace). Its eager external callers (PvUefiCall / AllocateAndCopyToShared
// Pages / CopyFromSharedPages / FreeSharedPages) reach it through the static inlined
// PvUefiIsConfidentialDeferred above, so clang defers that reference (static bodies emit
// at end-of-TU) and does NOT pull this definition early. Same TU as the bitwise-& callers,
// so their return-range IPA is preserved (plain test al, no andb). Crypt-only; the faithful
// C and every other instance keep PvUefiLib.c. #line keeps __FILE__ correct (no __LINE__ use).
//
#line 1550 "PvUefiLib.c"
BOOLEAN  PVUEFI_CONF_ABI  PvUefiIsConfidential (VOID) { return (BOOLEAN)(MemEncryptSevIsEnabled () || PvUefiTdxEnabled ()); }
#endif
