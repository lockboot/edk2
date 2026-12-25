/** @file
  This is BaseCrypto router support function.

Copyright (c) 2013 - 2016, Intel Corporation. All rights reserved. <BR>
SPDX-License-Identifier: BSD-2-Clause-Patent

**/

#include <PiPei.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/Tpm2CommandLib.h>
#include <Library/DebugLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/HashLib.h>
#include <Library/PvUefiLib.h>
#include <Protocol/Tcg2Protocol.h>
#include <IndustryStandard/UefiTcgPlatform.h>

typedef struct {
  EFI_GUID    Guid;
  UINT32      Mask;
} TPM2_HASH_MASK;

TPM2_HASH_MASK  mTpm2HashMask[] = {
  { HASH_ALGORITHM_SHA1_GUID,    HASH_ALG_SHA1    },
  { HASH_ALGORITHM_SHA256_GUID,  HASH_ALG_SHA256  },
  { HASH_ALGORITHM_SHA384_GUID,  HASH_ALG_SHA384  },
  { HASH_ALGORITHM_SHA512_GUID,  HASH_ALG_SHA512  },
  { HASH_ALGORITHM_SM3_256_GUID, HASH_ALG_SM3_256 },
};

/**
  The function get hash mask info from algorithm.

  @param HashGuid Hash Guid

  @return HashMask
**/
UINT32
EFIAPI
Tpm2GetHashMaskFromAlgo (
  IN EFI_GUID  *HashGuid
  )
{
  UINTN  Index;

  for (Index = 0; Index < sizeof (mTpm2HashMask)/sizeof (mTpm2HashMask[0]); Index++) {
    if (CompareGuid (HashGuid, &mTpm2HashMask[Index].Guid)) {
      return mTpm2HashMask[Index].Mask;
    }
  }

  return 0;
}

/**
  The function set digest to digest list.

  @param DigestList digest list
  @param Digest     digest data
**/
VOID
EFIAPI
Tpm2SetHashToDigestList (
  IN OUT TPML_DIGEST_VALUES  *DigestList,
  IN TPML_DIGEST_VALUES      *Digest
  )
{
  CopyMem (
    &DigestList->digests[DigestList->count],
    &Digest->digests[0],
    sizeof (Digest->digests[0])
    );
  DigestList->count++;
}

/**
  Decide whether a hash/extend event should be processed, per GCE firmware measurement policy.

  @param[in] PcrIndex   The PCR index of the event.
  @param[in] EventType  The TCG event type.

  @retval TRUE   The event should be hashed, extended and logged.
  @retval FALSE  The event should be skipped.
**/
BOOLEAN
EFIAPI
ShouldProcessHashExtendEvent (
  IN UINT32  PcrIndex,
  IN UINT32  EventType
  )
{
  BOOLEAN  CrtmOnPcr0;
  BOOLEAN  Result;

  DEBUG ((DEBUG_INFO, "ShouldProcessHashExtendEvent called with PcrIndex %x, EventType %x\n", PcrIndex, EventType));

  if (*((UINT8 *)PvUefiGetFirmwareInfo () + 0x80) == 0) {
    CrtmOnPcr0 = (BOOLEAN)((EventType == EV_S_CRTM_VERSION) && (PcrIndex == 0)); __asm__ ("" : "+r" (CrtmOnPcr0));
    Result     = TRUE;
    if ((PcrIndex <= 6) && !CrtmOnPcr0 && (EventType != EV_EFI_GPT_EVENT)) {
      Result = (BOOLEAN)((EventType == EV_EFI_BOOT_SERVICES_APPLICATION) && (PcrIndex == 4));
    }
  } else {
    Result = (BOOLEAN)((PcrIndex != 0) || ((EventType != EV_EFI_PLATFORM_FIRMWARE_BLOB) && (EventType != EV_POST_CODE)));
  }

  return Result;
}
