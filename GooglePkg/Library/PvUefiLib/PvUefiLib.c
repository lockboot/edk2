/** @file
  PvUefiLib: guest side of GCE's paravirtual UEFI host-call interface.

  Reconstructed from the published GCE TDX firmware (no vendor source). See
  research/goog-edk2/tools/pvuefi-recon.md for the per-function decode log and the
  byte-match method. PvUefiLib is the guest end of a host-call channel GCE's
  confidential-VM firmware uses in place of an in-guest variable store: UEFI variable
  reads/writes, mode transitions, locked-variable registration and Authenticode
  checks are marshalled into a shared request block and serviced by the hypervisor.

  Two instances, one file
  -----------------------
  This single translation unit builds as two library instances. In the image PvUefiGoneVirtual
  and the request-placement/doorbell path are byte-identical across module types, so they are
  shared verbatim; the only variation is the Secure Boot crypto block, wrapped in #ifdef
  PVUEFI_INSTANCE_CRYPT (set via that INF's [BuildOptions] -D; __LINE__ stays put because #ifdef
  does not renumber physical lines, and it stays one object per instance as in the image):
    - default (PvUefiLib.inf, BASE): crypto out, no MemEncryptTdxLib. Every consumer uses it
      (PEI, DXE_CORE, DXE driver/runtime, app), including PvUefiRuntimeDxe.
    - CRYPT (PvUefiCryptLib.inf): adds host-delegated Authenticode/PKCS7/X509 (MemEncryptTdxLib); SecurityStubDxe only.

  Transport
  ---------
  A register block of 32-bit I/O ports at PVUEFI_IO_BASE (0xAD80), 0xAD80 + 4*Reg:
  Reg 0 = doorbell/status (write request PA to kick; read low 2 bits, 2 = busy),
  Reg 3 = feature word (BIT16/BIT17 select payload and request-block size), Reg 4
  (0xAD90) = presence magic (0x1C2198CB) / PortIO channel. Under TDX the IoLib routes
  each access through #VE so the host observes every doorbell and poll.

  Request block / layout note
  ---------------------------
  PVUEFI_REQUEST_V1 (exactly 0x145b0 bytes) is a fixed shared global (0x10-byte header
  + per-call union); on SEV/TDX it is copied to PcdOvmfPvUefiSharedMemBase and back.
  Functions are reconstructed body-first to be instruction-exact; the source-line
  layout is then tuned so each DEBUG/ASSERT __LINE__ immediate matches the image (clang
  emits __LINE__ as a literal .text operand). Comment blocks and spacing are therefore
  load-bearing -- do not reflow or renumber (incl. #ifdef additions) without re-diffing.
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
#include <Library/PrintLib.h>

//
// PvUefi register block: 32-bit I/O ports at 0xAD80 + 4*Reg. Reg 0 = doorbell/status,
// Reg 3 = feature word, Reg 4 (port 0xAD90) = presence magic / PortIO channel.
//
#define PVUEFI_IO_BASE     0xAD80
#define PVUEFI_MAGIC_PORT  0xAD90
#define PVUEFI_MAGIC       0x1C2198CB

//
// Host-call selector (PVUEFI_REQUEST_HEADER.Call). Values confirmed from the callers.
//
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

//
// Request block shared with the host. Exactly 0x145b0 bytes.
//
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
    //
    // Secure Boot crypto arms. Buffer fields hold physical addresses the host reads directly
    // (staged into shared pages on a confidential guest). Sizes are UINTN.
    //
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
  } u;
} PVUEFI_REQUEST_V1;

//
// Module state.
//
PVUEFI_REQUEST_V1  mRequest;
UINT64             mRequestPa;         // in-place request PA (defaults to &mRequest)
UINT64             mRequestSharedPA;   // fixed shared-region PA (PcdOvmfPvUefiSharedMemBase)
VOID               *mRequestSharedVA;  // fixed shared-region VA
UINT32             mFeatures;          // negotiated feature word (reg 3)
BOOLEAN            mPvUefiTdxChecked;
BOOLEAN            mPvUefiTdxEnabled;

// Set TRUE once the firmware has gone virtual (post-SetVirtualAddressMap). After that the
// boot-services doorbell/shared-alloc path is unusable, so a confidential guest streams the
// request through PvUefiPortIOCall instead. In the image this is UefiRuntimeLib's EfiGoneVirtual()
// flag; kept PvUefiLib-internal here so the library stays portable across PEI/DXE/runtime/app module
// types (UefiRuntimeLib is DXE_RUNTIME-only). The DXE runtime consumer sets it from its SVAM handler.
BOOLEAN            mPvUefiGoneVirtual;

//
// Firmware-info cache: the "GCE Virtual Firmware v%u" string Tcg2 measures (filled lazily). One
// struct so Tcg2Dxe's host-call policy gate (ShouldProcessHashExtendEvent) can read VersionPresent
// at Info+0x80 off PvUefiGetFirmwareInfo()'s return, matching the image's bss layout:
// Reserved81 (+0x81) is the byte the image keeps between VersionPresent and Initialized.
typedef struct { CHAR16 Info[0x40]; BOOLEAN VersionPresent; BOOLEAN Reserved81; BOOLEAN Initialized; } PVUEFI_FIRMWARE_INFO;
PVUEFI_FIRMWARE_INFO  mFirmwareInfo;  // Info +0x00; VersionPresent +0x80; Initialized +0x82; returns &Info

// Vendor GUID of the host-provided "FirmwareVersion" UEFI variable (UINT32 version word).
STATIC CONST EFI_GUID  mPvUefiFirmwareVersionGuid = {
  0xA2858E46, 0xA37F, 0x456A, { 0x8C, 0x79, 0x0C, 0x1F, 0xE4, 0x8B, 0xEA, 0xAE }
};

//
// Forward declarations.
//
// The runtime confidential transport: on a SEV/TDX guest, once the firmware has gone virtual
// (post-SetVirtualAddressMap) the boot-services doorbell path is unavailable, so PvUefiCall streams
// the request through the PortIO/magic channel instead. See PvUefiCall's EfiGoneVirtual() gate.
VOID
PvUefiPortIOCall (
  VOID
  );

//
// --- Transport primitives (reg block) ---
//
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

//
// --- Presence + feature negotiation (reg 3 features, port 0xAD90 magic) ---
//
UINT32
PvUefiReadMagic (
  VOID
  )
{
  return IoRead32 (PVUEFI_MAGIC_PORT);
}

VOID
PvUefiWriteMagic (
  UINT32  Value
  )
{
  IoWrite32 (PVUEFI_MAGIC_PORT, Value);
}

BOOLEAN
PvUefiIsPresent (
  VOID
  )
{
  return (BOOLEAN)(PvUefiReadMagic () == PVUEFI_MAGIC);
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

//
// Feature bit 21 of the negotiated reg 3 word. Reconstructed from its only consumer in the
// image, MpInitLib's CanUseSevSnpCreateAP() (CpuMpPei, CpuDxe): the host offering it is what
// lets an SEV-SNP guest start its APs with AP Create from the GhcbApicIds HOB at first boot.
// The function name is ours; the image does not say what the bit is called.
//
BOOLEAN
EFIAPI
PvUefiSnpKnownApicIdsSupported (
  VOID
  )
{
  PvUefiNegotiateFeatures ();
  return (BOOLEAN)((mFeatures & BIT21) != 0);
}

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

//
// --- Confidentiality (selects request placement) ---
//
BOOLEAN
EFIAPI
PvUefiTdxEnabled (
  VOID
  )
{
  if (!mPvUefiTdxChecked) {
    mPvUefiTdxEnabled = TdIsEnabled ();
    mPvUefiTdxChecked = TRUE;
  }

  return mPvUefiTdxEnabled;
}

// TRUE after SetVirtualAddressMap. In the image this is UefiRuntimeLib's EfiGoneVirtual(), which only
// the DXE-runtime PvUefiLib instance can link; kept internal here for portability (see mPvUefiGoneVirtual).
// noinline: the image calls the predicate out-of-line; without it clang inlines this trivial body into
// PvUefiRequestInPlace / PvUefiCall and the branch structure no longer matches.
BOOLEAN
PvUefiGoneVirtual (
  VOID
  ) __attribute__ ((noinline));

BOOLEAN
PvUefiGoneVirtual (
  VOID
  )
{
  return mPvUefiGoneVirtual;
}

BOOLEAN
EFIAPI
PvUefiIsConfidential (
  VOID
  )
{
  return (BOOLEAN)(MemEncryptSevIsEnabled () || PvUefiTdxEnabled ());
}

// noinline: the image keeps this a separate call (sub_89cf0c); without it clang inlines the body
// and CSEs PvUefiIsConfidential with the gate, collapsing PvUefiCall's control flow.
STATIC
BOOLEAN
PvUefiRequestInPlace (
  VOID
  ) __attribute__ ((noinline));

STATIC
BOOLEAN
PvUefiRequestInPlace (
  VOID
  )
{
  return (BOOLEAN)(!PvUefiIsConfidential () || PvUefiGoneVirtual ());
}

//
// --- PortIO transport (the confidential runtime channel; see PvUefiCall's gate) ---
//
// TDG.VP.VMCALL confidential-I/O doorbell (sub_402211 in the image). The RCX register
// mask 0xFFFFFFCC exposes the full XMM file (xmm0..15) plus the control GPRs to the VMM,
// so one <=256-byte chunk of the request/response is moved through the guest register
// file rather than through shared or host-visible RAM. r11 carries the channel selector
// (0x1E), r12 the valid byte count, r13 the direction (1 = guest->host, 0 = host->guest),
// r14 the channel port (0xAD90). On the OUT path the caller has already loaded xmm0..15;
// on the IN path the VMM fills xmm0..15 which the caller then stores. NOTE (G33): the
// inline asm below is a FAITHFUL reconstruction of the GHCI streaming; its exact
// instruction encoding/framing is not yet byte-identical to the image (deferred to a G33
// byte-exact rev). The surrounding PvUefiPortIOCall control flow is byte-exact.

//
// Stream one chunk (ByteCount <= 0x100) of the request OUT to the host: load xmm0..15
// from Chunk, then TDCALL. Chunk must address at least 0x100 readable bytes.
//
STATIC
VOID
PvUefiStreamChunkOut (
  IN  CONST VOID  *Chunk,
  IN  UINT64      ByteCount
  )
{
  __asm__ __volatile__ (
    "movdqu  0x00(%0), %%xmm0  \n\t" "movdqu  0x10(%0), %%xmm1  \n\t"
    "movdqu  0x20(%0), %%xmm2  \n\t" "movdqu  0x30(%0), %%xmm3  \n\t"
    "movdqu  0x40(%0), %%xmm4  \n\t" "movdqu  0x50(%0), %%xmm5  \n\t"
    "movdqu  0x60(%0), %%xmm6  \n\t" "movdqu  0x70(%0), %%xmm7  \n\t"
    "movdqu  0x80(%0), %%xmm8  \n\t" "movdqu  0x90(%0), %%xmm9  \n\t"
    "movdqu  0xa0(%0), %%xmm10 \n\t" "movdqu  0xb0(%0), %%xmm11 \n\t"
    "movdqu  0xc0(%0), %%xmm12 \n\t" "movdqu  0xd0(%0), %%xmm13 \n\t"
    "movdqu  0xe0(%0), %%xmm14 \n\t" "movdqu  0xf0(%0), %%xmm15 \n\t"
    "xorl    %%eax, %%eax      \n\t" "movl    $0xFFFFFFCC, %%ecx \n\t"
    "movl    $0x1E, %%r11d     \n\t" "movq    %1, %%r12         \n\t"
    "movl    $1, %%r13d        \n\t" "movl    $0xAD90, %%r14d   \n\t"
    ".byte 0x66,0x0f,0x01,0xcc \n\t"   /* tdcall */
    :
    : "r" (Chunk), "r" (ByteCount)
    : "rax", "rcx", "rdx", "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15",
      "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7",
      "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15",
      "cc", "memory"
    );
}

//
// Stream one chunk (ByteCount <= 0x100) of the response IN from the host: TDCALL, then
// store xmm0..15 to Chunk. Chunk must address at least 0x100 writable bytes.
//
STATIC
VOID
PvUefiStreamChunkIn (
  OUT VOID    *Chunk,
  IN  UINT64  ByteCount
  )
{
  __asm__ __volatile__ (
    "xorl    %%eax, %%eax      \n\t" "movl    $0xFFFFFFCC, %%ecx \n\t"
    "movl    $0x1E, %%r11d     \n\t" "movq    %1, %%r12         \n\t"
    "xorl    %%r13d, %%r13d    \n\t" "movl    $0xAD90, %%r14d   \n\t"
    ".byte 0x66,0x0f,0x01,0xcc \n\t"   /* tdcall */
    "movdqu  %%xmm0,  0x00(%0) \n\t" "movdqu  %%xmm1,  0x10(%0) \n\t"
    "movdqu  %%xmm2,  0x20(%0) \n\t" "movdqu  %%xmm3,  0x30(%0) \n\t"
    "movdqu  %%xmm4,  0x40(%0) \n\t" "movdqu  %%xmm5,  0x50(%0) \n\t"
    "movdqu  %%xmm6,  0x60(%0) \n\t" "movdqu  %%xmm7,  0x70(%0) \n\t"
    "movdqu  %%xmm8,  0x80(%0) \n\t" "movdqu  %%xmm9,  0x90(%0) \n\t"
    "movdqu  %%xmm10, 0xa0(%0) \n\t" "movdqu  %%xmm11, 0xb0(%0) \n\t"
    "movdqu  %%xmm12, 0xc0(%0) \n\t" "movdqu  %%xmm13, 0xd0(%0) \n\t"
    "movdqu  %%xmm14, 0xe0(%0) \n\t" "movdqu  %%xmm15, 0xf0(%0) \n\t"
    :
    : "r" (Chunk), "r" (ByteCount)
    : "rax", "rcx", "rdx", "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15",
      "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7",
      "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15",
      "cc", "memory"
    );
}

// Stream Count dwords of the request buffer OUT, 0x40 dwords (0x100 bytes = 16 xmm) per
// TDCALL; the final partial chunk is staged through a stack buffer so the xmm load always
// reads a full 0x100 bytes (matching the image).
VOID
PvUefiStreamOut (
  IN  CONST UINT32  *Buffer,
  IN  UINTN         Count
  )
{
  UINTN  Index;
  UINTN  Remaining;
  UINT8  Chunk[0x100];

  for (Index = 0; Index + 0x40 <= Count; Index += 0x40) {
    PvUefiStreamChunkOut (Buffer + Index, 0x100);
  }

  Remaining = (Count - Index) * sizeof (UINT32);
  if (Remaining != 0) {
    CopyMem (Chunk, Buffer + Index, Remaining);
    PvUefiStreamChunkOut (Chunk, Remaining);
  }
}

// Stream Count dwords of the response IN, mirroring PvUefiStreamOut.
VOID
PvUefiStreamIn (
  OUT UINT32  *Buffer,
  IN  UINTN   Count
  )
{
  UINTN  Index;
  UINTN  Remaining;
  UINT8  Chunk[0x100];

  for (Index = 0; Index + 0x40 <= Count; Index += 0x40) {
    PvUefiStreamChunkIn (Buffer + Index, 0x100);
  }

  Remaining = (Count - Index) * sizeof (UINT32);
  if (Remaining != 0) {
    PvUefiStreamChunkIn (Chunk, Remaining);
    CopyMem (Buffer + Index, Chunk, Remaining);
  }
}

//
// The confidential runtime transport. Hand-shake the 0xAD90 channel (status word == 1),
// announce the payload (presence magic, a 1, and the feature-negotiated dword count), then
// stream the request out and the response back. On SEV the payload crosses the port in the
// clear; on TDX it is streamed through the XMM register file via TDCALL (PvUefiStreamOut/In)
// so nothing of it is left in guest RAM. The host re-arms the channel between the two
// halves; the guest spins on the presence magic and re-checks the status/echoed size.
//
VOID
PvUefiPortIOCall (
  VOID
  )
{
  UINT32  *Request;
  UINT32  Status;
  UINT32  Size;
  UINTN   Index;

  DEBUG ((DEBUG_VARIABLE, "PvUefi: %a Ln%d\n", __func__, __LINE__));

  Status = PvUefiReadMagic ();
  ASSERT (Status == 1);

  PvUefiWriteMagic (PVUEFI_MAGIC);
  PvUefiWriteMagic (1);

  Size = (mFeatures & BIT17) ? 0x516C : (mFeatures & BIT16) ? 0x116C : 0xC84;
  PvUefiWriteMagic (Size);

  Request = (UINT32 *)&mRequest;
  if (PvUefiTdxEnabled ()) {
    PvUefiStreamOut (Request, Size);
  } else {
    for (Index = 0; Index < Size; Index++) {
      PvUefiWriteMagic (Request[Index]);
    }
  }

  while (!PvUefiIsPresent ()) {
    CpuPause ();
  }

  Status = PvUefiReadMagic ();
  ASSERT (Status == 1);
  Status = PvUefiReadMagic ();
  ASSERT (Status == Size);

  if (PvUefiTdxEnabled ()) {
    PvUefiStreamIn (Request, Size);
    return;
  }

  for (Index = 0; Index < Size; Index++) {
    Request[Index] = PvUefiReadMagic ();
  }
}

//
// --- Request setup (every host call starts here) ---
//
VOID
PvUefiInitRequest (
  UINT32  Call
  )
{
  UINT32  Features;
  UINTN   RequestSize;

  DEBUG ((DEBUG_VARIABLE, "PvUefi: %a Ln%d - PVUEFI_CALL=%d\n", __func__, __LINE__, Call));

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
    __func__,
    __LINE__,
    mRequest.Header.RequestSize
    ));
}

//
// --- Core doorbell ---
//
VOID
PvUefiCall (
  VOID
  )
{
  UINT64  *RequestPaPtr;
  UINT64  RequestPa;

  if (PvUefiIsConfidential () && PvUefiGoneVirtual ()) {
    DEBUG ((DEBUG_VARIABLE, "PvUefi: %a Ln%d\n", __func__, __LINE__));
    PvUefiPortIOCall ();
    return;
  }

  if (PvUefiRequestInPlace ()) {
    RequestPaPtr = &mRequestPa;
  } else {
    if (mRequestSharedPA == 0) {
      mRequestSharedPA = PcdGet64 (PcdOvmfPvUefiSharedMemBase);
      ASSERT (mRequestSharedPA != 0);
      ASSERT (sizeof (PVUEFI_REQUEST_V1) <= PcdGet64 (PcdOvmfPvUefiSharedMemSize));
      mRequestSharedVA = (VOID *)(UINTN)mRequestSharedPA;
    }

    CopyMem (mRequestSharedVA, &mRequest, sizeof (PVUEFI_REQUEST_V1));
    RequestPaPtr = &mRequestSharedPA;
  }

  RequestPa = *RequestPaPtr;
  DEBUG ((DEBUG_VARIABLE, "PvUefi: %a Ln%d - RequestPA=0x%Lx\n", __func__, __LINE__, RequestPa));

  PvUefiWrite (0, RequestPa);
  while ((PvUefiRead (0) & 3) == 2) {
  }

  if (PvUefiRequestInPlace ()) {
    return;
  }

  ASSERT (mRequestSharedVA != NULL);
  CopyMem (&mRequest, mRequestSharedVA, sizeof (PVUEFI_REQUEST_V1));
}

//
// --- Variable services (public API; EFIAPI) ---
//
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
  UINTN       MaxSize;
  UINTN       OutSize;
  BOOLEAN     TooSmall;

  Status = EFI_INVALID_PARAMETER;
  if ((VendorGuid != NULL) && (VariableName != NULL) && (DataSize != NULL)) {
    Size = *DataSize;
    DEBUG ((DEBUG_VARIABLE, "PvUefi: GetVariable(%s, %g, %d)\n", VariableName, VendorGuid, *DataSize));

    PvUefiInitRequest (PvUefiCallGetVariable);

    MaxSize = PvUefiMaxDataSize ();
    if (*DataSize > MaxSize) {
      DEBUG ((DEBUG_VARIABLE, "PvUefi: Changing data size to maximun size: %d\n", MaxSize));
      Size = MaxSize;
    }

    StrnCpyS (mRequest.u.GetVariable.VariableName, 0x80, VariableName, 0x7f);
    mRequest.u.GetVariable.VendorGuid = *VendorGuid;
    if (Data != NULL) {
      mRequest.u.GetVariable.DataSize = Size;
    }

    PvUefiCall ();

    Status = (EFI_STATUS)mRequest.Header.RequestSize;
    if (!EFI_ERROR (Status)) {
      OutSize   = mRequest.u.GetVariable.DataSize;
      Status    = EFI_BUFFER_TOO_SMALL;
      TooSmall  = (BOOLEAN)(*DataSize < OutSize);
      *DataSize = OutSize;
      if (!TooSmall) {
        Status = EFI_INVALID_PARAMETER;
      }

      if (!(TooSmall || (Data == NULL))) {
        CopyMem (Data, mRequest.u.GetVariable.Data, OutSize);
        if (Attributes != NULL) {
          *Attributes = mRequest.u.GetVariable.Attributes;
        }

        return (EFI_STATUS)mRequest.Header.RequestSize;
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

  StrnCpyS (mRequest.u.GetVariable.VariableName, 0x80, VariableName, 0x7f);
  mRequest.u.GetVariable.VendorGuid = *VendorGuid;
  mRequest.u.GetVariable.Attributes = Attributes;
  mRequest.u.GetVariable.DataSize   = DataSize;
  CopyMem (mRequest.u.GetVariable.Data, Data, DataSize);

  PvUefiCall ();

  return (EFI_STATUS)mRequest.Header.RequestSize;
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

  if ((VendorGuid == NULL) || (VariableName == NULL) || (VariableNameSize == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  DEBUG ((
    DEBUG_VARIABLE,
    "PvUefi: GetNextVariableName(%d, %s, %g)\n",
    *VariableNameSize,
    VariableName,
    VendorGuid
    ));

  PvUefiInitRequest (PvUefiCallGetNextVariableName);

  mRequest.u.GetNextVariableName.NameSize = *VariableNameSize;
  StrnCpyS (mRequest.u.GetNextVariableName.VariableName, 0x80, VariableName, 0x7f);
  mRequest.u.GetNextVariableName.VendorGuid = *VendorGuid;

  PvUefiCall ();

  Status = (EFI_STATUS)mRequest.Header.RequestSize;
  if (!EFI_ERROR (Status)) {
    Need = (StrLen (mRequest.u.GetNextVariableName.VariableName) << 1) + 2;
    if (*VariableNameSize < Need) {
      *VariableNameSize = Need;
      return EFI_BUFFER_TOO_SMALL;
    }

    *VendorGuid = mRequest.u.GetNextVariableName.VendorGuid;
    StrnCpyS (
      VariableName,
      *VariableNameSize >> 1,
      mRequest.u.GetNextVariableName.VariableName,
      (*VariableNameSize >> 1) - 1
      );
    return EFI_SUCCESS;
  }

  return Status;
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

  DEBUG ((DEBUG_VARIABLE, "PvUefi: QueryVariableInfo()\n"));

  PvUefiInitRequest (PvUefiCallQueryVariableInfo);

  mRequest.u.QueryVariableInfo.Attributes = Attributes;

  PvUefiCall ();

  *MaximumVariableStorageSize   = mRequest.u.QueryVariableInfo.MaximumVariableStorageSize;
  *RemainingVariableStorageSize = mRequest.u.QueryVariableInfo.RemainingVariableStorageSize;
  MaxVariableSize               = mRequest.u.QueryVariableInfo.MaximumVariableSize;

  MaxDataSize = PvUefiMaxDataSize ();
  if (MaxVariableSize > MaxDataSize) {
    MaxVariableSize = MaxDataSize;
  }

  *MaximumVariableSize = MaxVariableSize;

  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
PvUefiRegisterLockedVariable (
  IN  CHAR16    *VariableName,
  IN  EFI_GUID  *VendorGuid
  )
{
  PvUefiInitRequest (PvUefiCallRegisterLockedVariable);

  StrnCpyS (mRequest.u.GetVariable.VariableName, 0x80, VariableName, 0x7f);
  mRequest.u.GetVariable.VendorGuid = *VendorGuid;

  PvUefiCall ();

  return (EFI_STATUS)mRequest.Header.RequestSize;
}

EFI_STATUS
EFIAPI
PvUefiSetMode (
  IN  UINT32  Mode
  )
{
  DEBUG ((DEBUG_VARIABLE, "PvUefi: %a Ln%d\n", __func__, __LINE__));
  DEBUG ((DEBUG_VARIABLE, "PvUefi: SetMode(%d)\n", Mode));

  PvUefiInitRequest (PvUefiCallSetMode);

  mRequest.u.SetMode.Mode = Mode;

  PvUefiCall ();

  return (EFI_STATUS)mRequest.Header.RequestSize;
}

//
// --- Firmware info (measured boot) ---
//
// Returns a cached CHAR16 string describing the guest firmware. On first call it reads the
// host-provided "FirmwareVersion" UEFI variable (a UINT32 version word) and formats
// "GCE Virtual Firmware v%u"; an absent variable yields an empty string. Tcg2 reads this
// string and extends it into a PCR, so the exact text is part of the measured-boot record.
//
CHAR16 *
EFIAPI
PvUefiGetFirmwareInfo (
  VOID
  )
{
  EFI_STATUS  Status;
  UINTN       DataSize;
  UINT32      Version;

  DEBUG ((DEBUG_VARIABLE, "PvUefi: %a Ln%d\n", __func__, __LINE__));

  if (!mFirmwareInfo.Initialized) {
    DataSize = sizeof (Version);
    Status   = PvUefiGetVariable (
                 L"FirmwareVersion",
                 (EFI_GUID *)&mPvUefiFirmwareVersionGuid,
                 NULL,
                 &DataSize,
                 &Version
                 );
    if (EFI_ERROR (Status)) {
      if (Status != EFI_NOT_FOUND) {
        ASSERT_EFI_ERROR (Status);
      }

      Version = 0;
    }

    ASSERT (DataSize == sizeof (Version));

    mFirmwareInfo.VersionPresent = (BOOLEAN)(Version != 0);
    if (Version == 0) {
      UnicodeSPrint (mFirmwareInfo.Info, sizeof (mFirmwareInfo.Info), L"", Version);
    } else {
      UnicodeSPrint (mFirmwareInfo.Info, sizeof (mFirmwareInfo.Info), L"GCE Virtual Firmware v%u", Version);
    }

    mFirmwareInfo.Initialized = TRUE;
  }

  return mFirmwareInfo.Info;
}

//
// --- Shared-page staging (confidential guests) ---
//
// On a confidential guest (SEV/TDX) the host cannot read the guest's private memory, so a buffer
// handed to a host call is copied into pages converted to shared/unencrypted; on a non-confidential
// guest the caller's buffer is used in place. The Secure Boot crypto calls below stage through these.
//
#ifdef PVUEFI_INSTANCE_CRYPT
// Flip Pages at Buffer to host-visible: clear the SEV C-bit and/or set the TDX shared GPA bit.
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
    Status = MemEncryptSevClearPageEncMask (0, (PHYSICAL_ADDRESS)(UINTN)Buffer, Pages);
  }

  if (PvUefiTdxEnabled ()) {
    DEBUG ((DEBUG_VARIABLE, "PvUefi: %a Ln%d\n", __func__, __LINE__));
    Status = MemEncryptTdxSetPageSharedBit (0, (PHYSICAL_ADDRESS)(UINTN)Buffer, Pages);
  }

  return Status;
}

// Inverse of MakePagesShared: restore Pages at Buffer to private/encrypted.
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
    Status = MemEncryptSevSetPageEncMask (0, (PHYSICAL_ADDRESS)(UINTN)Buffer, Pages);
  }

  if (PvUefiTdxEnabled ()) {
    DEBUG ((DEBUG_VARIABLE, "PvUefi: %a Ln%d\n", __func__, __LINE__));
    Status = MemEncryptTdxClearPageSharedBit (0, (PHYSICAL_ADDRESS)(UINTN)Buffer, Pages);
  }

  return Status;
}

// Allocate Pages and convert them to host-visible shared memory.
STATIC
VOID *
AllocateSharedPages (
  IN UINTN  Pages
  )
{
  VOID        *Buffer;
  EFI_STATUS  Status;

  DEBUG ((DEBUG_VARIABLE, "PvUefi: AllocateSharedPages: Pages: %lu\n", (UINT64)Pages));

  Buffer = AllocatePages (Pages);
  ASSERT (Buffer != NULL);

  Status = MakePagesShared (Buffer, Pages);
  ASSERT_EFI_ERROR (Status);

  return Buffer;
}

// Stage Size bytes at Ptr into shared memory and return the shared copy. On a non-confidential guest
// the host reads Ptr directly, so Ptr is returned unchanged.
STATIC
VOID *
AllocateAndCopyToSharedPages (
  IN UINTN  Size,
  IN VOID   *Ptr
  )
{
  VOID  *Shared;

  if (!PvUefiIsConfidential ()) {
    return Ptr;
  }

  if (Size == 0) {
    return NULL;
  }

  DEBUG ((
    DEBUG_VARIABLE,
    "PvUefi: AllocateAndCopyToSharedPages: Size: %lu Pages: %lu\n",
    (UINT64)Size,
    (UINT64)EFI_SIZE_TO_PAGES (Size)
    ));

  Shared = AllocateSharedPages (EFI_SIZE_TO_PAGES (Size));
  CopyMem (Shared, Ptr, Size);
  return Shared;
}

// Copy Size bytes of host-written response from a shared buffer back to the caller's buffer. A no-op
// on a non-confidential guest (the host wrote the caller's buffer in place) or when Size is 0.
STATIC
VOID
CopyFromSharedPages (
  IN VOID   *Dst,
  IN VOID   *Shared,
  IN UINTN  Size
  )
{
  if ((Size != 0) && PvUefiIsConfidential ()) {
    CopyMem (Dst, Shared, Size);
  }
}

// Free a buffer from AllocateAndCopyToSharedPages: restore it to private and release it. A no-op on a
// non-confidential guest (nothing was allocated) or when Size is 0.
STATIC
VOID
FreeSharedPages (
  IN UINTN  Size,
  IN VOID   *Buffer
  )
{
  UINTN  Pages;

  if ((Size == 0) || !PvUefiIsConfidential ()) {
    return;
  }

  Pages = EFI_SIZE_TO_PAGES (Size);
  MakePagesPrivate (Buffer, Pages);
  FreePages (Buffer, Pages);
}

//
// --- Secure Boot crypto (delegated to the host; CallCodes 6/7/8) ---
//
// GCE routes BaseCryptLib's Authenticode / PKCS7 / X509 operations to the hypervisor instead of
// running them in-guest: each stages its input buffers into shared memory, marshals pointers+sizes
// into the request, invokes the host, and reads results back. SECURITY-RELEVANT -- the host is
// trusted to perform Secure Boot signature verification on the guest's behalf.
//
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

  DEBUG ((DEBUG_VARIABLE, "PvUefi: AuthenticodeVerify()\n"));

  AuthShared = AllocateAndCopyToSharedPages (DataSize, (VOID *)AuthData);
  CertShared = AllocateAndCopyToSharedPages (CertSize, (VOID *)TrustedCert);
  HashShared = AllocateAndCopyToSharedPages (HashSize, (VOID *)ImageHash);

  PvUefiInitRequest (PvUefiCallAuthenticodeVerify);

  mRequest.u.AuthenticodeVerify.AuthData    = AuthShared;
  mRequest.u.AuthenticodeVerify.DataSize    = DataSize;
  mRequest.u.AuthenticodeVerify.TrustedCert = CertShared;
  mRequest.u.AuthenticodeVerify.CertSize    = CertSize;
  mRequest.u.AuthenticodeVerify.ImageHash   = HashShared;
  mRequest.u.AuthenticodeVerify.HashSize    = HashSize;
  mRequest.u.AuthenticodeVerify.Time        = *Time;

  PvUefiCall ();

  FreeSharedPages (DataSize, AuthShared);
  FreeSharedPages (CertSize, CertShared);
  FreeSharedPages (HashSize, HashShared);

  return (EFI_STATUS)mRequest.Header.RequestSize;
}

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
  VOID   *P7Shared;
  VOID   *StackShared;
  VOID   *CertShared;
  UINTN  StackIn;
  UINTN  CertIn;

  DEBUG ((DEBUG_VARIABLE, "PvUefi: Pkcs7GetSigners()\n"));

  StackIn = *StackLength;
  CertIn  = *CertLength;

  if ((CertStack == NULL) != (TrustedCert == NULL)) {
    DEBUG ((
      DEBUG_ERROR,
      "PvUefi: Pkcs7GetSigners error: CertBuffer and TrustedCert must both be NULL or set.\n"
      ));
    ASSERT (FALSE);
  }

  PvUefiInitRequest (PvUefiCallPkcs7GetSigners);

  P7Shared = AllocateAndCopyToSharedPages (P7Length, (VOID *)P7Data);

  if ((CertStack != NULL) || (TrustedCert != NULL)) {
    StackShared = AllocateAndCopyToSharedPages (StackIn, (VOID *)CertStack);
    CertShared  = AllocateAndCopyToSharedPages (CertIn, (VOID *)TrustedCert);

    mRequest.u.Pkcs7GetSigners.P7Data      = P7Shared;
    mRequest.u.Pkcs7GetSigners.P7Length    = P7Length;
    mRequest.u.Pkcs7GetSigners.CertStack   = StackShared;
    mRequest.u.Pkcs7GetSigners.BufferSize  = *StackLength;
    mRequest.u.Pkcs7GetSigners.TrustedCert = CertShared;
    mRequest.u.Pkcs7GetSigners.CertSize    = *CertLength;

    PvUefiCall ();

    if (mRequest.Header.RequestSize == 0) {
      ASSERT (StackIn == mRequest.u.Pkcs7GetSigners.BufferSize);
      ASSERT (CertIn == mRequest.u.Pkcs7GetSigners.CertSize);
      CopyFromSharedPages (CertStack, StackShared, *StackLength);
      CopyFromSharedPages (TrustedCert, CertShared, *CertLength);
    }

    FreeSharedPages (StackIn, StackShared);
    FreeSharedPages (CertIn, CertShared);
  }

  FreeSharedPages (P7Length, P7Shared);

  return (EFI_STATUS)mRequest.Header.RequestSize;
}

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

  DEBUG ((DEBUG_VARIABLE, "PvUefi: X509GetTbsCert()\n"));

  CertShared = AllocateAndCopyToSharedPages (CertSize, (VOID *)Cert);

  PvUefiInitRequest (PvUefiCallX509GetTbsCert);

  mRequest.u.X509GetTbsCert.Cert     = CertShared;
  mRequest.u.X509GetTbsCert.CertSize = CertSize;

  PvUefiCall ();

  if (mRequest.Header.RequestSize == 0) {
    //
    // The host returns a pointer into the shared Cert copy; translate it to the matching offset in
    // the caller's Cert buffer.
    //
    *TBSCert = (UINT8 *)Cert +
               ((UINTN)mRequest.u.X509GetTbsCert.TbsCert - (UINTN)CertShared);
    *TBSCertSize = mRequest.u.X509GetTbsCert.TbsCertSize;
  }

  FreeSharedPages (CertSize, CertShared);

  return (EFI_STATUS)mRequest.Header.RequestSize;
}
#endif
//
// --- GCE boot-flow calls used by UefiBootManagerLib / FallbackEmulationLib (names ours) ---
//
// Appended at the end of the file on purpose: the __LINE__ layout above is load-bearing for
// byte-identity of the other functions (see the file header). In the image PvUefiLogBootInfo sits
// before PvUefiInitRequest and the feature query after PvUefiSetMode; their own __LINE__ values
// therefore differ from the image (semantic reconstruction).
//
#define PVUEFI_CALL_LOG_BOOT_INFO          0xb    // host-call selector (ours: name)
#define PVUEFI_FEATURE_FALLBACK_EMULATION  BIT18  // host-offered feature bit in reg 3 (ours: name)

/**
  Report a boot-manager event to the host (CallCode 0xb). EfiBootManagerBoot() calls it with
  (1, LoadImage status) after LoadImage() and with (2, 0) just before StartImage().
**/
EFI_STATUS
EFIAPI
PvUefiLogBootInfo (
  IN  UINT32      Event,
  IN  EFI_STATUS  Status
  )
{
  UINT64  *Args;

  DEBUG ((DEBUG_VARIABLE, "PvUefi: %a Ln%d\n", __func__, __LINE__));

  PvUefiInitRequest (PVUEFI_CALL_LOG_BOOT_INFO);

  Args    = (UINT64 *)mRequest.u.Raw;
  Args[0] = Event;
  Args[1] = (UINT64)Status;

  PvUefiCall ();

  return (EFI_STATUS)mRequest.Header.RequestSize;
}

/**
  EFI_SUCCESS if the host offers the fallback-shim emulation feature (feature word BIT18, read
  from the host and negotiated on every call), EFI_UNSUPPORTED otherwise.
**/
EFI_STATUS
EFIAPI
PvUefiQueryFallbackEmulation (
  VOID
  )
{
  PvUefiNegotiateFeatures ();
  if ((mFeatures & PVUEFI_FEATURE_FALLBACK_EMULATION) != 0) {
    return EFI_SUCCESS;
  }

  return EFI_UNSUPPORTED;
}

//
// Report a loaded module (name + image base) to the hypervisor (CallCode 5). GCE's DxeCore calls this
// for every image it loads, giving the host a measured-boot record of firmware module provenance.
//
EFI_STATUS
EFIAPI
PvUefiLogModuleLoadEvent (
  IN  CONST CHAR8  *ModuleName,
  IN  UINT64       Address
  )
{
  DEBUG ((DEBUG_VARIABLE, "PvUefi: %a Ln%d\n", __func__, __LINE__));

  PvUefiInitRequest (PvUefiCallLogModuleLoadEvent);

  AsciiStrnCpyS (
    mRequest.u.LogModuleLoad.Name,
    sizeof (mRequest.u.LogModuleLoad.Name),
    ModuleName,
    sizeof (mRequest.u.LogModuleLoad.Name) - 1
    );
  mRequest.u.LogModuleLoad.Address = Address;

  PvUefiCall ();

  return (EFI_STATUS)mRequest.Header.RequestSize;
}
