/** @file

  Secure Encrypted Virtualization (SEV) library helper function

  Copyright (c) 2017 - 2020, AMD Incorporated. All rights reserved.<BR>

  SPDX-License-Identifier: BSD-2-Clause-Patent

**/

#include <Library/BaseLib.h>
#include <Library/DebugLib.h>
#include <Library/MemEncryptSevLib.h>
#include <Library/PcdLib.h>
#include <Register/Amd/Cpuid.h>
#include <Register/Amd/Msr.h>
#include <Register/Cpuid.h>
#include <Uefi/UefiBaseType.h>
#include <ConfidentialComputingGuestAttr.h>

extern BOOLEAN          mCurrentAttrRead;
extern volatile UINT64  mCurrentAttr;
STATIC UINT64   mSevEncryptionMask      = 0;
STATIC BOOLEAN  mSevEncryptionMaskSaved = FALSE;

/**
  The function check if the specified Attr is set.

  @param[in]  CurrentAttr   The current attribute.
  @param[in]  Attr          The attribute to check.

  @retval  TRUE      The specified Attr is set.
  @retval  FALSE     The specified Attr is not set.

**/
STATIC
BOOLEAN
AmdMemEncryptionAttrCheck (
  IN  UINT64                             CurrentAttr,
  IN  CONFIDENTIAL_COMPUTING_GUEST_ATTR  Attr
  )
{
  switch (Attr) {
    case CCAttrAmdSev:
      //
      // SEV is automatically enabled if SEV-ES or SEV-SNP is active.
      //
      return CurrentAttr >= CCAttrAmdSev;
    case CCAttrAmdSevEs:
      //
      // SEV-ES is automatically enabled if SEV-SNP is active.
      //
      return CurrentAttr >= CCAttrAmdSevEs;
    case CCAttrAmdSevSnp:
      return CurrentAttr == CCAttrAmdSevSnp;
    default:
      return FALSE;
  }
}

/**
  Check if the specified confidential computing attribute is active.

  @param[in]  Attr          The attribute to check.

  @retval TRUE   The specified Attr is active.
  @retval FALSE  The specified Attr is not active.

**/
STATIC
BOOLEAN
EFIAPI
ConfidentialComputingGuestHas (
  IN  CONFIDENTIAL_COMPUTING_GUEST_ATTR  Attr
  )
{
  //
  // Get the current CC attribute.
  //
  // We avoid reading the PCD on every check because this routine could be indirectly
  // called during the virtual pointer conversion. And its not safe to access the
  // PCDs during the virtual pointer conversion.
  //
  if (!mCurrentAttrRead) {
    UINT32                            RegEax;
    CPUID_MEMORY_ENCRYPTION_INFO_EAX  Eax;
    MSR_SEV_STATUS_REGISTER           Msr;

    AsmCpuid (CPUID_EXTENDED_FUNCTION, &RegEax, NULL, NULL, NULL);
    if (RegEax < CPUID_MEMORY_ENCRYPTION_INFO) {
      mCurrentAttr = CCAttrNotEncrypted;
    } else {
      AsmCpuid (CPUID_MEMORY_ENCRYPTION_INFO, &Eax.Uint32, NULL, NULL, NULL);
      if (!Eax.Bits.SevBit) {
        mCurrentAttr = CCAttrNotEncrypted;
      } else {
        Msr.Uint32 = AsmReadMsr32 (MSR_SEV_STATUS);
        if ((Msr.Uint32 & (BIT0 | BIT1 | BIT2)) != 0) {
          mCurrentAttr = Msr.Bits.SevSnpBit ? CCAttrAmdSevSnp : (Msr.Bits.SevEsBit ? CCAttrAmdSevEs : CCAttrAmdSev);
        }
      }
    }

    mCurrentAttrRead = TRUE;
  }

  //
  // If attr is for the AMD group then call AMD specific checks.
  //
  if (((RShiftU64 (mCurrentAttr, 8)) & 0xff) == 1) {
    return AmdMemEncryptionAttrCheck (mCurrentAttr, Attr);
  }

  return (mCurrentAttr == Attr);
}

/**
  Returns a boolean to indicate whether SEV-SNP is enabled.

  @retval TRUE           SEV-SNP is enabled
  @retval FALSE          SEV-SNP is not enabled
**/
BOOLEAN
EFIAPI
MemEncryptSevSnpIsEnabled (
  VOID
  )
{
  return ConfidentialComputingGuestHas (CCAttrAmdSevSnp);
}

STATIC BOOLEAN  mSevLiveMigrationStatus        = FALSE;
STATIC BOOLEAN  mSevLiveMigrationStatusChecked = FALSE;

BOOLEAN
EFIAPI
KvmDetectSevLiveMigrationFeature (
  VOID
  );

/**
  Returns a boolean to indicate whether SEV live migration is enabled.

  @retval TRUE           SEV live migration is enabled.
  @retval FALSE          SEV live migration is not enabled.
**/
BOOLEAN
EFIAPI
MemEncryptSevLiveMigrationIsEnabled (
  VOID
  )
{
  if (!mSevLiveMigrationStatusChecked) {
    if (KvmDetectSevLiveMigrationFeature ()) {
      mSevLiveMigrationStatus = TRUE;
    }

    mSevLiveMigrationStatusChecked = TRUE;
  }

  return mSevLiveMigrationStatus;
}

/**
  Returns a boolean to indicate whether SEV-ES is enabled.

  @retval TRUE           SEV-ES is enabled
  @retval FALSE          SEV-ES is not enabled
**/
BOOLEAN
EFIAPI
MemEncryptSevEsIsEnabled (
  VOID
  )
{
  return ConfidentialComputingGuestHas (CCAttrAmdSevEs);
}

/**
  Returns a boolean to indicate whether SEV is enabled.

  @retval TRUE           SEV is enabled
  @retval FALSE          SEV is not enabled
**/
BOOLEAN
EFIAPI
MemEncryptSevIsEnabled (
  VOID
  )
{
  return ConfidentialComputingGuestHas (CCAttrAmdSev);
}

/**
  Returns the SEV encryption mask.

  @return  The SEV pagtable encryption mask
**/
UINT64
EFIAPI
MemEncryptSevGetEncryptionMask (
  VOID
  )
{
  if (!mSevEncryptionMaskSaved) {
    UINT32  Ebx;

    AsmCpuid (0x8000001F, NULL, &Ebx, NULL, NULL);
    mSevEncryptionMask      = LShiftU64 (1, Ebx & 0x3F);
    mSevEncryptionMaskSaved = TRUE;
  }

  return mSevEncryptionMask;
}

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
