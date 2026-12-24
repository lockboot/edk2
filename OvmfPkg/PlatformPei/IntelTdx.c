/** @file
  Initialize Intel TDX support.

  Copyright (c) 2021, Intel Corporation. All rights reserved.<BR>

  SPDX-License-Identifier: BSD-2-Clause-Patent

**/

#include <PiPei.h>
#include <Library/BaseLib.h>
#include <Library/DebugLib.h>
#include <Library/HobLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/MemoryAllocationLib.h>
#include <IndustryStandard/Tdx.h>
#include <IndustryStandard/QemuFwCfg.h>
#include <Library/QemuFwCfgLib.h>
#include <Library/PeiServicesLib.h>
#include <Library/TdxLib.h>
#include <Library/TdxHelperLib.h>
#include <Library/MemEncryptTdxLib.h>
#include <Library/PcdLib.h>
#include <Library/PlatformInitLib.h>
#include <WorkArea.h>
#include <ConfidentialComputingGuestAttr.h>
#include "Platform.h"

/**
  This Function checks if TDX is available, if present then it sets
  the dynamic PCDs for Tdx guest.
  **/
VOID
IntelTdxInitialize (
  VOID
  )
{
 #ifdef MDE_CPU_X64
  RETURN_STATUS  PcdStatus, Status;

  if (!TdIsEnabled ()) {
    return;
  }

  TdxHelperBuildGuidHobForTdxMeasurement ();

  // (placeholder, ours) two code-free lines the image carries here before the PCD
  // stores; the count is proven by the +2 __LINE__ of the asserts below.
  PcdStatus = PcdSet64S (PcdConfidentialComputingGuestAttr, CCAttrIntelTdx);
  ASSERT_RETURN_ERROR (PcdStatus);

  PcdStatus = PcdSet64S (PcdTdxSharedBitMask, TdSharedPageMask ());
  ASSERT_RETURN_ERROR (PcdStatus);

  PcdStatus = PcdSetBoolS (PcdSetNxForStack, TRUE);
  ASSERT_RETURN_ERROR (PcdStatus);

  //
  // GCE: publish the PvUefi request buffer, convert it to host-shared (TDX MapGPA), reserve it.
  // (placeholder, ours: image has two constant-true asserts here; condition undetermined -> ASSERT (TRUE).)
  ASSERT (TRUE);
  ASSERT (TRUE);
  PcdStatus = PcdSet64S (PcdPvUefiRequestBase, FixedPcdGet64 (PcdOvmfPvUefiSharedMemBase));
  ASSERT_RETURN_ERROR (PcdStatus);

  PcdStatus = PcdSet64S (PcdPvUefiRequestSize, FixedPcdGet64 (PcdOvmfPvUefiSharedMemSize));
  ASSERT_RETURN_ERROR (PcdStatus);

  Status = MemEncryptTdxSetPageSharedBit (
             0,
             FixedPcdGet64 (PcdOvmfPvUefiSharedMemBase),
             EFI_SIZE_TO_PAGES (FixedPcdGet64 (PcdOvmfPvUefiSharedMemSize))
             );
  ASSERT_RETURN_ERROR (Status);

  BuildMemoryAllocationHob (
    FixedPcdGet64 (PcdOvmfPvUefiSharedMemBase),
    FixedPcdGet64 (PcdOvmfPvUefiSharedMemSize),
    EfiReservedMemoryType
    );
 #endif
}
