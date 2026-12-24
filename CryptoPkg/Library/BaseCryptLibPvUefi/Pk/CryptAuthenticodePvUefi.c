/** @file
  Authenticode Portable Executable Signature Verification, delegated to the hypervisor via PvUefiLib.

  GCE's confidential-VM firmware does not run Authenticode verification in-guest; it marshals the
  signature, trusted cert and image hash to the host (with the guest clock) and trusts the host's
  verdict. Reconstructed from the published GCE TDX firmware (SecurityStubDxe HLIL). See
  research/goog-edk2/tools/pvuefi-recon.md.

SPDX-License-Identifier: BSD-2-Clause-Patent

**/

#include "InternalCryptLib.h"
#include <Library/DebugLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Library/PvUefiLib.h>

/**
  Verifies the validity of a PE/COFF Authenticode Signature by delegating to the host.

  @param[in]  AuthData     Pointer to the Authenticode Signature retrieved from signed
                           PE/COFF image to be verified.
  @param[in]  DataSize     Size of the Authenticode Signature in bytes.
  @param[in]  TrustedCert  Pointer to a trusted/root certificate encoded in DER, which
                           is used for certificate chain verification.
  @param[in]  CertSize     Size of the trusted certificate in bytes.
  @param[in]  ImageHash    Pointer to the original image file hash value.
  @param[in]  HashSize     Size of Image hash value in bytes.

  @retval TRUE   The specified Authenticode Signature is valid.
  @retval FALSE  Invalid Authenticode Signature.

**/
BOOLEAN
EFIAPI
AuthenticodeVerify (
  IN  CONST UINT8  *AuthData,
  IN  UINTN        DataSize,
  IN  CONST UINT8  *TrustedCert,
  IN  UINTN        CertSize,
  IN  CONST UINT8  *ImageHash,
  IN  UINTN        HashSize
  )
{
  EFI_STATUS  Status;
  EFI_TIME    Time;

  //
  // The host checks certificate validity against the guest clock, so sample it here.
  //
  gRT->GetTime (&Time, NULL);

  Status = PvUefiAuthenticodeVerify (
             AuthData,
             DataSize,
             TrustedCert,
             CertSize,
             ImageHash,
             HashSize,
             &Time
             );
  if (Status == EFI_SUCCESS) {
    return TRUE;
  }

  DEBUG ((DEBUG_ERROR, "AuthenticodeVerify failed, Status = %r\n", Status));
  return FALSE;
}
