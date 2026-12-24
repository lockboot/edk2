/** @file

  Secure Encrypted Virtualization (SEV) library helper function

  Copyright (c) 2017 - 2020, AMD Incorporated. All rights reserved.<BR>

  SPDX-License-Identifier: BSD-2-Clause-Patent

**/

#include <Library/BaseLib.h>
#include <Library/DebugLib.h>

#define KVM_FEATURE_MIGRATION_CONTROL  17

/**
  Figures out if we are running inside KVM HVM and if the KVM HVM supports
  the SEV Live Migration feature.

  @retval TRUE           SEV Live Migration is supported.
  @retval FALSE          SEV Live Migration is not supported.
**/
BOOLEAN
EFIAPI
KvmDetectSevLiveMigrationFeature (
  VOID
  )
{
  CHAR8   Signature[13];
  UINT32  mKvmLeaf;
  UINT32  RegEax;
  UINT32  RegEbx;
  UINT32  RegEcx;
  UINT32  RegEdx;

  Signature[12] = '\0';
  for (mKvmLeaf = 0x40000000; mKvmLeaf < 0x40010000; mKvmLeaf += 0x100) {
    AsmCpuid (
      mKvmLeaf,
      NULL,
      (UINT32 *)&Signature[0],
      (UINT32 *)&Signature[4],
      (UINT32 *)&Signature[8]
      );

    if (AsciiStrCmp (Signature, "KVMKVMKVM") == 0) {
      DEBUG ((
        DEBUG_INFO,
        "%a: KVM Detected, signature = %a\n",
        __func__,
        Signature
        ));

      RegEax = mKvmLeaf + 1;
      RegEcx = 0;
      AsmCpuid (mKvmLeaf + 1, &RegEax, &RegEbx, &RegEcx, &RegEdx);
      if ((RegEax & (1 << KVM_FEATURE_MIGRATION_CONTROL)) != 0) {
        DEBUG ((
          DEBUG_INFO,
          "%a: SEV Live Migration feature supported\n",
          __func__
          ));

        return TRUE;
      }
    }
  }

  return FALSE;
}
