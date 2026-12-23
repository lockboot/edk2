/** @file
  Initialize Intel TDX support.

  Copyright (c) 2021, Intel Corporation. All rights reserved.<BR>

  SPDX-License-Identifier: BSD-2-Clause-Patent

**/

#include <Base.h>
#include <PiPei.h>
#include <Library/BaseLib.h>
#include <Library/DebugLib.h>
#include <Library/HobLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/MemoryAllocationLib.h>
#include <IndustryStandard/Tdx.h>
#include <IndustryStandard/IntelTdx.h>
#include <Library/PeiServicesLib.h>
#include <Pi/PrePiHob.h>
#include <WorkArea.h>
#include <ConfidentialComputingGuestAttr.h>

//
// (placeholder, ours) Google's OvmfPkg/Library/PlatformInitLib/IntelTdx.c carries 32
// more lines at this point than upstream edk2-stable202302, so this file's one ASSERT,
// in BuildResourceDescriptorHobForUnacceptedMemory below, sits at image line 75 where
// ours is at line 43 (tools/linemap.py: single assert, built 43 -> target 75, +32; the
// DebugAssert line immediate is push $0x4b = 75). Upstream's assert is at line 43 too, so
// this is a Google insertion, not a post-202302 revision.
//
// The inserted lines compile to nothing: a DEBUG build preserves ASSERT __FILE__/__LINE__
// but not code-free lines, so their exact content is not recoverable from the firmware
// image. This block only recreates the image's __LINE__ offset so the one ASSERT below
// matches byte-for-byte. The count (32) is image-proven from that immediate and confirmed
// by linemap, which groups by owning object (OvmfPkg/PlatformPei/IntelTdx.c is a different
// file of the same basename; its asserts already match and are not affected by this count).
//
// The two functions after the ASSERT -- TransferTdxHobList and PlatformTdxPublishRamRegions
// -- carry no ASSERT, and DEBUG() does not embed __LINE__, so no other line-dependent byte
// in the linked image depends on this placeholder; it shifts only the single ResourceType
// assert to its image line. Keeping the block above the first function keeps every function
// in the file shifted uniformly, matching how the image lays this file out.
//
// Reviewers may replace this block with Google's real source if their IntelTdx.c is ever
// published, provided the 32-line count is preserved so the ASSERT stays byte-exact. See
// research/goog-edk2/PATCHES.md (G54) for the 2 TiB lazy-accept behaviour this file carries
// and the analysis of this layout.
//
//
//
//
//
//
//
#define GCE_RESOURCE_ATTRIBUTE_SEC_ACCEPT  BIT28

/**
 * Build ResourceDescriptorHob for the unaccepted memory region.
 * This memory region may be splitted into 2 parts because of lazy accept.
 *
 * @param Hob     Point to the EFI_HOB_RESOURCE_DESCRIPTOR
 * @return VOID
 */
VOID
BuildResourceDescriptorHobForUnacceptedMemory (
  IN EFI_HOB_RESOURCE_DESCRIPTOR  *Hob
  )
{
  EFI_PHYSICAL_ADDRESS         PhysicalStart;
  UINT64                       ResourceLength;
  EFI_RESOURCE_ATTRIBUTE_TYPE  ResourceAttribute;
  UINT64                       AcceptedLength;

  ASSERT (Hob->ResourceType == BZ3937_EFI_RESOURCE_MEMORY_UNACCEPTED);

  ResourceAttribute = Hob->ResourceAttribute;
  PhysicalStart     = Hob->PhysicalStart;
  ResourceLength    = Hob->ResourceLength;

  //
  // The host flags the unaccepted memory it has pre-accepted below 2 TiB with
  // GCE_RESOURCE_ATTRIBUTE_SEC_ACCEPT (SEC accepts it, up to 2 TiB). Report that
  // part as accepted system memory with the flag cleared, and the remainder above
  // 2 TiB, if any, as unaccepted. Regions without the flag stay fully unaccepted.
  //
  if ((PhysicalStart < BASE_2TB) && ((ResourceAttribute & GCE_RESOURCE_ATTRIBUTE_SEC_ACCEPT) != 0)) {
    AcceptedLength = MIN (PhysicalStart + ResourceLength, BASE_2TB) - PhysicalStart;
    BuildResourceDescriptorHob (
      EFI_RESOURCE_SYSTEM_MEMORY,
      (ResourceAttribute & ~(EFI_RESOURCE_ATTRIBUTE_TYPE)(GCE_RESOURCE_ATTRIBUTE_SEC_ACCEPT | EFI_RESOURCE_ATTRIBUTE_PRESENT | EFI_RESOURCE_ATTRIBUTE_INITIALIZED | EFI_RESOURCE_ATTRIBUTE_TESTED)) | (EFI_RESOURCE_ATTRIBUTE_PRESENT | EFI_RESOURCE_ATTRIBUTE_INITIALIZED | EFI_RESOURCE_ATTRIBUTE_TESTED),
      PhysicalStart,
      AcceptedLength
      );
    PhysicalStart  += AcceptedLength;
    ResourceLength -= AcceptedLength;
  }

  if (ResourceLength != 0) {
    BuildResourceDescriptorHob (
      BZ3937_EFI_RESOURCE_MEMORY_UNACCEPTED,
      ResourceAttribute,
      PhysicalStart,
      ResourceLength
      );
  }
}

/**
  Transfer the incoming HobList for the TD to the final HobList for Dxe.
  The Hobs transferred in this function are ResourceDescriptor hob and
  MemoryAllocation hob.

  @param[in] VmmHobList    The Hoblist pass the firmware

**/
VOID
EFIAPI
TransferTdxHobList (
  VOID
  )
{
  EFI_PEI_HOB_POINTERS         Hob;
  EFI_RESOURCE_TYPE            ResourceType;
  EFI_RESOURCE_ATTRIBUTE_TYPE  ResourceAttribute;
  VOID                         *GuidedData;

  //
  // PcdOvmfSecGhcbBase is used as the TD_HOB in Tdx guest.
  //
  Hob.Raw = (UINT8 *)(UINTN)FixedPcdGet32 (PcdOvmfSecGhcbBase);
  while (!END_OF_HOB_LIST (Hob)) {
    switch (Hob.Header->HobType) {
      case EFI_HOB_TYPE_RESOURCE_DESCRIPTOR:
        ResourceType      = Hob.ResourceDescriptor->ResourceType;
        ResourceAttribute = Hob.ResourceDescriptor->ResourceAttribute;

        if (ResourceType == BZ3937_EFI_RESOURCE_MEMORY_UNACCEPTED) {
          BuildResourceDescriptorHobForUnacceptedMemory (Hob.ResourceDescriptor);
        } else {
          BuildResourceDescriptorHob (
            ResourceType,
            ResourceAttribute,
            Hob.ResourceDescriptor->PhysicalStart,
            Hob.ResourceDescriptor->ResourceLength
            );
        }

        break;
      case EFI_HOB_TYPE_MEMORY_ALLOCATION:
        BuildMemoryAllocationHob (
          Hob.MemoryAllocation->AllocDescriptor.MemoryBaseAddress,
          Hob.MemoryAllocation->AllocDescriptor.MemoryLength,
          Hob.MemoryAllocation->AllocDescriptor.MemoryType
          );
        break;
      case EFI_HOB_TYPE_GUID_EXTENSION:
        GuidedData = (VOID *)(&Hob.Guid->Name + 1);
        BuildGuidDataHob (&Hob.Guid->Name, GuidedData, Hob.Guid->Header.HobLength - sizeof (EFI_HOB_GUID_TYPE));
        break;
    }

    Hob.Raw = GET_NEXT_HOB (Hob);
  }
}

/**
  In Tdx guest, the system memory is passed in TdHob by host VMM. So
  the major task of PlatformTdxPublishRamRegions is to walk thru the
  TdHob list and transfer the ResourceDescriptorHob and MemoryAllocationHob
  to the hobs in DXE phase.

  MemoryAllocationHob should also be created for Mailbox and Ovmf work area.
**/
VOID
EFIAPI
PlatformTdxPublishRamRegions (
  VOID
  )
{
  if (!TdIsEnabled ()) {
    return;
  }

  TransferTdxHobList ();

  //
  // The memory region defined by PcdOvmfSecGhcbBackupBase is pre-allocated by
  // host VMM and used as the td mailbox at the beginning of system boot.
  //
  BuildMemoryAllocationHob (
    FixedPcdGet32 (PcdOvmfSecGhcbBackupBase),
    FixedPcdGet32 (PcdOvmfSecGhcbBackupSize),
    EfiACPIMemoryNVS
    );

  if (FixedPcdGet32 (PcdOvmfWorkAreaSize) != 0) {
    //
    // Reserve the work area.
    //
    // Since this memory range will be used by the Reset Vector on S3
    // resume, it must be reserved as ACPI NVS.
    //
    // If S3 is unsupported, then various drivers might still write to the
    // work area. We ought to prevent DXE from serving allocation requests
    // such that they would overlap the work area.
    //
    BuildMemoryAllocationHob (
      (EFI_PHYSICAL_ADDRESS)(UINTN)FixedPcdGet32 (PcdOvmfWorkAreaBase),
      (UINT64)(UINTN)FixedPcdGet32 (PcdOvmfWorkAreaSize),
      EfiBootServicesData
      );
  }
}
