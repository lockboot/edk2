/** @file
  PvUefiLib: guest side of GCE's paravirtual UEFI host-call interface.

  Reconstructed from the published GCE TDX firmware (no vendor source); names in ASSERT/DEBUG strings
  are Google's, others are ours. The library marshals a PVUEFI_REQUEST_V1 into a request page and makes
  a call to the hypervisor over the PvUefi register block (I/O ports 0xAD80 + 4*Reg). It carries the
  services GCE keeps on the (untrusted, in a TD) host: UEFI variables, Secure Boot crypto
  (PKCS7/X509/Authenticode), firmware info, and telemetry. See research/goog-edk2/tools/pvuefi-recon.md
  and PVUEFI.md. WORK IN PROGRESS: prototypes derived from the binary; const/return types firm up as
  PvUefiLib.c is reconstructed.
**/

#ifndef PVUEFI_LIB_H_
#define PVUEFI_LIB_H_

#include <Uefi.h>

//
// Variable services (PvUefiRuntimeDxe installs the Variable/VariableWrite arch protocols and forwards
// gRT->GetVariable/SetVariable/GetNextVariableName/QueryVariableInfo to these).
//
EFI_STATUS
EFIAPI
PvUefiGetVariable (
  IN     CHAR16    *VariableName,
  IN     EFI_GUID  *VendorGuid,
  OUT    UINT32    *Attributes  OPTIONAL,
  IN OUT UINTN     *DataSize,
  OUT    VOID      *Data        OPTIONAL
  );

EFI_STATUS
EFIAPI
PvUefiSetVariable (
  IN  CHAR16    *VariableName,
  IN  EFI_GUID  *VendorGuid,
  IN  UINT32    Attributes,
  IN  UINTN     DataSize,
  IN  VOID      *Data
  );

EFI_STATUS
EFIAPI
PvUefiGetNextVariableName (
  IN OUT UINTN     *VariableNameSize,
  IN OUT CHAR16    *VariableName,
  IN OUT EFI_GUID  *VendorGuid
  );

EFI_STATUS
EFIAPI
PvUefiQueryVariableInfo (
  IN  UINT32  Attributes,
  OUT UINT64  *MaximumVariableStorageSize,
  OUT UINT64  *RemainingVariableStorageSize,
  OUT UINT64  *MaximumVariableSize
  );

//
// Host feature (negotiated reg 3 word, bit 21): AP Create with the hypervisor-provided APIC IDs
// may be used for SEV-SNP AP bring-up at first boot. Name ours.
//
BOOLEAN
EFIAPI
PvUefiSnpKnownApicIdsSupported (
  VOID
  );

//
// Mode control (CallCode 0): sets the PvUefi operating mode on the host.
//
EFI_STATUS
EFIAPI
PvUefiSetMode (
  IN  UINT32  Mode
  );

VOID
EFIAPI
PvUefiKernelPageTablesEnabled (
  VOID
  );

//
// Firmware info (measured boot): returns a cached "GCE Virtual Firmware v%u" CHAR16 string,
// built on first call from the host-provided "FirmwareVersion" variable. Tcg2 measures it.
//
CHAR16 *
PvUefiGetFirmwareInfo (
  );

//
// Variable locking (CallCode 0xc): registers a variable as host-locked. Takes name + GUID only.
//
EFI_STATUS
EFIAPI
PvUefiRegisterLockedVariable (
  IN  CHAR16    *VariableName,
  IN  EFI_GUID  *VendorGuid
  );

//
// Secure Boot crypto on the host (called from GCE's BaseCryptLib; peer's B13 delegation). Return type
// of the PvUefi* calls is EFI_STATUS; the BaseCryptLib wrappers map success->TRUE.
//
EFI_STATUS
EFIAPI
PvUefiPkcs7GetSigners (
  IN     CONST UINT8  *P7Data,
  IN     UINTN        P7Length,
  OUT    UINT8        *CertStack,
  IN OUT UINTN        *StackLength,
  OUT    UINT8        *TrustedCert,
  IN OUT UINTN        *CertLength
  );

EFI_STATUS
EFIAPI
PvUefiX509GetTbsCert (
  IN  CONST UINT8  *Cert,
  IN  UINTN        CertSize,
  OUT UINT8        **TBSCert,
  OUT UINTN        *TBSCertSize
  );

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
  );

//
// GCE boot-manager hook (name ours). PvUefiLogBootInfo reports boot events to the host over
// CallCode 0xb so the host can observe UEFI boot progress. The fallback-shim emulation query
// is not here: it lives in FallbackEmulationLib and gates on a GUID HOB, not a host feature bit.
//
EFI_STATUS
EFIAPI
PvUefiLogBootInfo (
  IN  UINT32      Event,
  IN  EFI_STATUS  Status
  );

//
// 0-arg out-of-line wrapper (name ours; Google's unknown) around PvUefiLogBootInfo (3, 0). GCE's
// AmdSevDxe AllowUnacceptedMemory calls this instead of PvUefiLogBootInfo directly; in the image it
// is defined immediately before PvUefiLogBootInfo in PvUefiLib.c and tail-calls it.
//
EFI_STATUS
EFIAPI
PvUefiLogBootInfoEvent3 (
  VOID
  );






//
// Module-load telemetry (CallCode 5): report a loaded module (name + image base) to the host.
// GCE's DxeCore calls this for every image it loads (measured-boot module provenance).
//
EFI_STATUS
EFIAPI
PvUefiLogModuleLoadEvent (
  IN  CONST CHAR8  *ModuleName,
  IN  UINT64       Address
  );

//
// TODO (derive from binary): PvUefiGetFirmwareInfo (asserts 1414/1418, DataSize==sizeof(FirmwareVersion)),
// PvUefiLogModuleLoadEvent, PvUefiSetMode, PvUefiKernelPageTablesEnabled,
// PvUefiGoneVirtual, and the low-level PvUefiRead/PvUefiWrite/PvUefiCall transport (likely internal
// to PvUefiLib.c, not exported here).
//

//
// GCE non-host-info record: CcType classifier (SNP/ES/SEV/TDX) + "GCE NonHostInfo" signature.
// BuildNonHostInfo lives in PvUefiLib; Tcg2Pei's MeasureNonHostInfo calls it cross-TU.
//
typedef struct {
  CHAR8    Signature[16];
  UINT8    CcType;
  UINT8    Reserved[15];
} GCE_NONHOST_INFO;

GCE_NONHOST_INFO *
BuildNonHostInfo (
  OUT GCE_NONHOST_INFO  *Info,
  ...
  );

#endif // PVUEFI_LIB_H_
