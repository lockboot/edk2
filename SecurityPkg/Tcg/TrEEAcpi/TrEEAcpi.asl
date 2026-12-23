/** @file
  TPM2 SSDT definition block for GCE TrEEAcpi.

  Reconstructed (semantic) from the published GCE firmware. The TNVS
  OperationRegion is patched at runtime by TrEEAcpi.c (AssignOpRegion), which
  locates it by name and backs it with an allocated ACPI NVS buffer; its
  placeholder address/length encode as a DWord/Byte so the patcher can find it.
  The OEM Table Id "Tpm2Tabl" is checked by the driver.

  Copyright (c) 2024, Google LLC. All rights reserved.<BR>
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

DefinitionBlock (
  "TrEEAcpi.aml",
  "SSDT",
  2,
  "GOOGLE",
  "Tpm2Tabl",
  0x1
  )
{
  Scope (\_SB)
  {
    Device (TPM)
    {
      Name (_HID, "MSFT0101")
      Name (_CID, "MSFT0101")
      Name (_STR, Unicode ("TPM 2.0 Device"))
      Name (_UID, 1)

      //
      // Non-volatile scratch area shared with the firmware. The address and
      // length below are placeholders patched by AssignOpRegion('TNVS').
      //
      OperationRegion (TNVS, SystemMemory, 0xFFFF0000, 0x22)
      Field (TNVS, AnyAcc, NoLock, Preserve)
      {
        PPIN, 8,   // Physical Presence: software SMI
        PPIP, 32,  // Physical Presence: parameter
        PPRP, 32,  // Physical Presence: response
        PPRQ, 32,  // Physical Presence: request
        PPRL, 32,  // Physical Presence: last request
        PPRC, 32,  // Physical Presence: return code
        MCIN, 8,   // Memory Clear: software SMI
        MCIP, 32,  // Memory Clear: parameter
        MCRQ, 32,  // Memory Clear: request
        MCRC, 32   // Memory Clear: return code
      }

      Method (_STA, 0, NotSerialized)
      {
        Return (0x0F)
      }
    }
  }
}
