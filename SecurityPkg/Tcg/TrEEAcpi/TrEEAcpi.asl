/** @file
  TPM2 SSDT definition block for GCE TrEEAcpi.

  Byte-exact reconstruction of the SSDT compiled into the published GCE TDX
  firmware (recovered with `iasl -d` of the image's RAW .aml section and verified
  to recompile byte-for-byte with iasl 20250807, the pinned toolchain). The names,
  comments and formatting here are ours; the ACPI objects, their order and every
  value are the target's.

  The table backs a fixed TPM 2.0 CRB MMIO window (TPMR at 0xFED40000, length
  0x5000) rather than a runtime-patched NVS region, and carries the TCG Physical
  Presence Interface (TPPI), Hardware Information (HINF) and Memory Clear
  Interface (TMCI) methods dispatched from _DSM. OEM Table Id "Tpm2Tabl" and OEM
  Revision 0x1000 are checked by the driver.

  Copyright (c) 2024, Google LLC. All rights reserved.<BR>
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

DefinitionBlock (
  "TrEEAcpi.aml",
  "SSDT",
  2,
  "GOOGLE",
  "Tpm2Tabl",
  0x00001000
  )
{
  Scope (\_SB)
  {
    Device (TPM)
    {
      Name (_HID, "MSFT0101")
      Name (_STR, Unicode ("TPM 2.0 Device"))
      Name (_CRS, ResourceTemplate ()
      {
        Memory32Fixed (ReadOnly,
          0xFED40000,         // Address Base
          0x00005000,         // Address Length
          )
      })

      //
      // Fixed TPM 2.0 CRB register window. ACC0 is the first byte of the
      // interface; PPRP/PPRQ/LPPR at offset 0xC0 carry the Physical Presence
      // response/request/last-request values.
      //
      OperationRegion (TPMR, SystemMemory, 0xFED40000, 0x5000)
      Field (TPMR, AnyAcc, NoLock, Preserve)
      {
        ACC0, 8,
        Offset (0xC0),
        PPRP, 32,
        PPRQ, 32,
        LPPR, 32
      }

      Method (_STA, 0, NotSerialized)
      {
        If ((ACC0 == 0xFF))
        {
          Return (Zero)
        }

        Return (0x0F)
      }

      //
      // TCG Hardware Information (_DSM UUID cf8e16a5-...).
      //
      Method (HINF, 3, Serialized)
      {
        Switch (ToInteger (Arg1))
        {
          Case (Zero)
          {
            Return (Buffer (One)
            {
              0x03
            })
          }
          Case (One)
          {
            Name (TPMV, Package (0x02)
            {
              One,
              Package (0x02)
              {
                0x02,
                Zero
              }
            })
            If ((_STA () == Zero))
            {
              Return (Package (0x01)
              {
                Zero
              })
            }

            Return (TPMV)
          }
          Default
          {
            BreakPoint
          }

        }

        Return (Buffer (One)
        {
          0x00
        })
      }

      Name (TPM2, Package (0x02)
      {
        Zero,
        Zero
      })
      Name (TPM3, Package (0x03)
      {
        Zero,
        Zero,
        Zero
      })

      //
      // TCG Physical Presence Interface (_DSM UUID 3dddfaa6-...).
      //
      Method (TPPI, 3, Serialized)
      {
        Switch (ToInteger (Arg1))
        {
          Case (Zero)
          {
            Return (Buffer (0x02)
            {
              0xFF, 0x01
            })
          }
          Case (One)
          {
            Return ("1.2")
          }
          Case (0x02)
          {
            PPRQ = DerefOf (Arg2 [Zero])
            Return (Zero)
          }
          Case (0x03)
          {
            TPM2 [One] = PPRQ
            Return (TPM2)
          }
          Case (0x04)
          {
            Return (0x02)
          }
          Case (0x05)
          {
            TPM3 [One] = LPPR
            TPM3 [0x02] = PPRP
            Return (TPM3)
          }
          Case (0x06)
          {
            Return (0x03)
          }
          Case (0x07)
          {
            PPRQ = DerefOf (Arg2 [Zero])
            Return (Zero)
          }
          Case (0x08)
          {
            Switch (ToInteger (DerefOf (Arg2 [Zero])))
            {
              Case (Zero)
              {
                Return (0x04)
              }
              Case (0x05)
              {
                Return (0x04)
              }
              Case (0x0E)
              {
                Return (0x04)
              }
              Case (0x15)
              {
                Return (0x04)
              }
              Case (0x16)
              {
                Return (0x04)
              }

            }

            Return (Zero)
          }
          Default
          {
            BreakPoint
          }

        }

        Return (One)
      }

      //
      // TCG Memory Clear Interface (_DSM UUID 376054ed-...).
      //
      Method (TMCI, 3, Serialized)
      {
        Switch (ToInteger (Arg1))
        {
          Case (Zero)
          {
            Return (Buffer (One)
            {
              0x03
            })
          }
          Case (One)
          {
            Return (Zero)
          }
          Default
          {
            BreakPoint
          }

        }

        Return (One)
      }

      Method (_DSM, 4, Serialized)
      {
        If ((Arg0 == ToUUID ("cf8e16a5-c1e8-4e25-b712-4f54a96702c8")))
        {
          Return (HINF (Arg1, Arg2, Arg3))
        }

        If ((Arg0 == ToUUID ("3dddfaa6-361b-4eb4-a424-8d10089d1653")))
        {
          Return (TPPI (Arg1, Arg2, Arg3))
        }

        If ((Arg0 == ToUUID ("376054ed-cc13-4675-901c-4756d7f2d45d")))
        {
          Return (TMCI (Arg1, Arg2, Arg3))
        }

        Return (Buffer (One)
        {
          0x00
        })
      }
    }
  }
}
