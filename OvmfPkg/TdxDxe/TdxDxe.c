/** @file

  TDX Dxe driver. This driver is dispatched early in DXE, due to being list
  in APRIORI.

  This module is responsible for:
    - Sets max logical cpus based on TDINFO
    - Sets PCI PCDs based on resource hobs
    - Alter MATD table to record address of Mailbox

  Copyright (c) 2020 - 2021, Intel Corporation. All rights reserved.<BR>

  SPDX-License-Identifier: BSD-2-Clause-Patent

**/

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/DxeServicesTableLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PcdLib.h>
#include <Library/UefiLib.h>
#include <Library/HobLib.h>
#include <Protocol/Cpu.h>
#include <Protocol/MpInitLibDepProtocols.h>
#include <Protocol/MemoryAccept.h>
#include <Library/UefiBootServicesTableLib.h>
#include <ConfidentialComputingGuestAttr.h>
#include <IndustryStandard/Tdx.h>
#include <Library/PlatformInitLib.h>
#include <Library/TdxLib.h>
#include <TdxAcpiTable.h>
#include <Library/MemEncryptTdxLib.h>

#define ALIGNED_2MB_MASK  0x1fffff
EFI_HANDLE  mTdxDxeHandle = NULL;

EFI_STATUS
EFIAPI
TdxMemoryAccept (
  IN EDKII_MEMORY_ACCEPT_PROTOCOL  *This,
  IN EFI_PHYSICAL_ADDRESS          StartAddress,
  IN UINTN                         Size
  )
{
  EFI_STATUS  Status;
  UINT32      AcceptPageSize;
  UINT64      StartAddress1;
  UINT64      StartAddress2;
  UINT64      StartAddress3;
  UINT64      Length1;
  UINT64      Length2;
  UINT64      Length3;
  UINT64      Pages;

  AcceptPageSize = FixedPcdGet32 (PcdTdxAcceptPageSize);
  StartAddress1  = 0;
  StartAddress2  = 0;
  StartAddress3  = 0;
  Length1        = 0;
  Length2        = 0;
  Length3        = 0;

  if (Size == 0) {
    return EFI_SUCCESS;
  }

  if (ALIGN_VALUE (StartAddress, SIZE_2MB) != StartAddress) {
    StartAddress1 = StartAddress;
    Length1       = ALIGN_VALUE (StartAddress, SIZE_2MB) - StartAddress;
    if (Length1 >= Size) {
      Length1 = Size;
    }

    StartAddress += Length1;
    Size         -= Length1;
  }

  if (Size > SIZE_2MB) {
    StartAddress2 = StartAddress;
    Length2       = Size & ~(UINT64)ALIGNED_2MB_MASK;
    StartAddress += Length2;
    Size         -= Length2;
  }

  if (Size) {
    StartAddress3 = StartAddress;
    Length3       = Size;
  }

  Status = EFI_SUCCESS;
  if (Length1 > 0) {
    Pages  = Length1 / SIZE_4KB;
    Status = TdAcceptPages (StartAddress1, Pages, SIZE_4KB);
    if (EFI_ERROR (Status)) {
      return Status;
    }
  }

  if (Length2 > 0) {
    Pages  = Length2 / AcceptPageSize;
    Status = TdAcceptPages (StartAddress2, Pages, AcceptPageSize);
    if (EFI_ERROR (Status)) {
      return Status;
    }
  }

  if (Length3 > 0) {
    Pages  = Length3 / SIZE_4KB;
    Status = TdAcceptPages (StartAddress3, Pages, SIZE_4KB);
    ASSERT (!EFI_ERROR (Status));
    if (EFI_ERROR (Status)) {
      return Status;
    }
  }

  return Status;
}

EDKII_MEMORY_ACCEPT_PROTOCOL  mMemoryAcceptProtocol = {
  TdxMemoryAccept
};

VOID
SetPcdSettings (
  EFI_HOB_PLATFORM_INFO  *PlatformInfoHob
  )
{
  RETURN_STATUS  PcdStatus;

  PcdStatus = PcdSet64S (PcdConfidentialComputingGuestAttr, PlatformInfoHob->PcdConfidentialComputingGuestAttr);
  ASSERT_RETURN_ERROR (PcdStatus);
  PcdStatus = PcdSetBoolS (PcdSetNxForStack, PlatformInfoHob->PcdSetNxForStack);
  ASSERT_RETURN_ERROR (PcdStatus);

  DEBUG ((
    DEBUG_INFO,
    "HostBridgeDevId=0x%x, CCAttr=0x%x, SetNxForStack=%x\n",
    PlatformInfoHob->HostBridgeDevId,
    PlatformInfoHob->PcdConfidentialComputingGuestAttr,
    PlatformInfoHob->PcdSetNxForStack
    ));

  PcdStatus = PcdSet32S (PcdCpuBootLogicalProcessorNumber, PlatformInfoHob->PcdCpuBootLogicalProcessorNumber);
  ASSERT_RETURN_ERROR (PcdStatus);
  PcdStatus = PcdSet32S (PcdCpuMaxLogicalProcessorNumber, PlatformInfoHob->PcdCpuMaxLogicalProcessorNumber);
  ASSERT_RETURN_ERROR (PcdStatus);

  DEBUG ((
    DEBUG_INFO,
    "MaxCpuCount=0x%x, BootCpuCount=0x%x\n",
    PlatformInfoHob->PcdCpuMaxLogicalProcessorNumber,
    PlatformInfoHob->PcdCpuBootLogicalProcessorNumber
    ));

  PcdSet64S (PcdEmuVariableNvStoreReserved, PlatformInfoHob->PcdEmuVariableNvStoreReserved);

  if (TdIsEnabled ()) {
    PcdStatus = PcdSet64S (PcdTdxSharedBitMask, TdSharedPageMask ());
    ASSERT_RETURN_ERROR (PcdStatus);
    DEBUG ((DEBUG_INFO, "TdxSharedBitMask=0x%llx\n", PcdGet64 (PcdTdxSharedBitMask)));
  }

  PcdStatus = PcdSet64S (PcdPciMmio64Base, PlatformInfoHob->PcdPciMmio64Base);
  ASSERT_RETURN_ERROR (PcdStatus);
  PcdStatus = PcdSet64S (PcdPciMmio64Size, PlatformInfoHob->PcdPciMmio64Size);
  ASSERT_RETURN_ERROR (PcdStatus);
  PcdStatus = PcdSet64S (PcdPciMmio32Base, PlatformInfoHob->PcdPciMmio32Base);
  ASSERT_RETURN_ERROR (PcdStatus);
  PcdStatus = PcdSet64S (PcdPciMmio32Size, PlatformInfoHob->PcdPciMmio32Size);
  ASSERT_RETURN_ERROR (PcdStatus);
  PcdStatus = PcdSet64S (PcdPciIoBase, PlatformInfoHob->PcdPciIoBase);
  ASSERT_RETURN_ERROR (PcdStatus);
  PcdStatus = PcdSet64S (PcdPciIoSize, PlatformInfoHob->PcdPciIoSize);
  ASSERT_RETURN_ERROR (PcdStatus);
}

/**
  Location of resource hob matching type and starting address

  @param[in]  Type             The type of resource hob to locate.

  @param[in]  Start            The resource hob must at least begin at address.

  @retval pointer to resource  Return pointer to a resource hob that matches or NULL.
**/
STATIC
EFI_HOB_RESOURCE_DESCRIPTOR *
GetResourceDescriptor (
  EFI_RESOURCE_TYPE     Type,
  EFI_PHYSICAL_ADDRESS  Start,
  EFI_PHYSICAL_ADDRESS  End
  )
{
  EFI_PEI_HOB_POINTERS         Hob;
  EFI_HOB_RESOURCE_DESCRIPTOR  *ResourceDescriptor = NULL;

  Hob.Raw = GetFirstHob (EFI_HOB_TYPE_RESOURCE_DESCRIPTOR);
  while (Hob.Raw != NULL) {
    DEBUG ((
      DEBUG_INFO,
      "%a:%d: resource type 0x%x %llx %llx\n",
      __func__,
      __LINE__,
      Hob.ResourceDescriptor->ResourceType,
      Hob.ResourceDescriptor->PhysicalStart,
      Hob.ResourceDescriptor->ResourceLength
      ));

    if ((Hob.ResourceDescriptor->ResourceType == Type) &&
        (Hob.ResourceDescriptor->PhysicalStart >= Start) &&
        ((Hob.ResourceDescriptor->PhysicalStart + Hob.ResourceDescriptor->ResourceLength) < End))
    {
      ResourceDescriptor = Hob.ResourceDescriptor;
      break;
    }

    Hob.Raw = GET_NEXT_HOB (Hob);
    Hob.Raw = GetNextHob (EFI_HOB_TYPE_RESOURCE_DESCRIPTOR, Hob.Raw);
  }

  return ResourceDescriptor;
}

/**
  Location of resource hob matching type and highest address below end

  @param[in]  Type             The type of resource hob to locate.

  @param[in]  End              The resource hob return is the closest to the End address

  @retval pointer to resource  Return pointer to a resource hob that matches or NULL.
**/
STATIC
EFI_HOB_RESOURCE_DESCRIPTOR *
GetHighestResourceDescriptor (
  EFI_RESOURCE_TYPE     Type,
  EFI_PHYSICAL_ADDRESS  End
  )
{
  EFI_PEI_HOB_POINTERS         Hob;
  EFI_HOB_RESOURCE_DESCRIPTOR  *ResourceDescriptor = NULL;

  Hob.Raw = GetFirstHob (EFI_HOB_TYPE_RESOURCE_DESCRIPTOR);
  while (Hob.Raw != NULL) {
    if ((Hob.ResourceDescriptor->ResourceType == Type) &&
        (Hob.ResourceDescriptor->PhysicalStart < End))
    {
      if (!ResourceDescriptor ||
          (ResourceDescriptor->PhysicalStart < Hob.ResourceDescriptor->PhysicalStart))
      {
        ResourceDescriptor = Hob.ResourceDescriptor;
      }
    }

    Hob.Raw = GET_NEXT_HOB (Hob);
    Hob.Raw = GetNextHob (EFI_HOB_TYPE_RESOURCE_DESCRIPTOR, Hob.Raw);
  }

  return ResourceDescriptor;
}

/**
  Set the shared bit for mmio region in Tdx guest.

  In Tdx guest there are 2 ways to access mmio, TdVmcall or direct access.
  For direct access, the shared bit of the PageTableEntry should be set.
  The mmio region information is retrieved from hob list.

  @retval EFI_SUCCESS                 The shared bit is set successfully.
  @retval EFI_UNSUPPORTED             Setting the shared bit of memory region
                                      is not supported
**/
EFI_STATUS
SetMmioSharedBit (
  VOID
  )
{
  EFI_PEI_HOB_POINTERS  Hob;

  Hob.Raw = (UINT8 *)GetHobList ();

  //
  // Parse the HOB list until end of list or matching type is found.
  //
  while (!END_OF_HOB_LIST (Hob)) {
    if (  (Hob.Header->HobType == EFI_HOB_TYPE_RESOURCE_DESCRIPTOR)
       && (Hob.ResourceDescriptor->ResourceType == EFI_RESOURCE_MEMORY_MAPPED_IO))
    {
      MemEncryptTdxSetPageSharedBit (
        0,
        Hob.ResourceDescriptor->PhysicalStart,
        EFI_SIZE_TO_PAGES (Hob.ResourceDescriptor->ResourceLength)
        );
    }

    Hob.Raw = GET_NEXT_HOB (Hob);
  }

  return EFI_SUCCESS;
}

//
// GCE additions: at boot a TD guest requests a remote-attestation quote from
// the (untrusted) host VMM and enables the reduced-#VE and topology-enumeration
// capabilities the platform advertises. These were reconstructed semantically
// from the shipped image (exact debug strings and control flow); the TDCALL /
// TDVMCALL leaf numbers, TD metadata field identifiers and control-bit values
// below are taken from the image.
//
#define TDVMCALL_GETQUOTE  0x10002
#define TDCALL_TDG_SYS_RD  0x0b
#define TDCALL_TDG_VM_RD   0x07
#define TDCALL_TDG_VM_WR   0x08

//
// TD metadata field identifiers (operands of TDG.{SYS,VM}.{RD,WR}).
//
#define TD_FIELD_FEATURES0        0x0A00000300000008ULL
#define TD_FIELD_X2APIC_TOPOLOGY  0x9100000000000019ULL
#define TD_FIELD_TDCS_CTL         0x1110000300000017ULL

//
// features0 bits that gate the optional capabilities, and the final
// topology-ready bit checked after enabling it.
//
#define TD_FEATURES0_REDUCED_VE      BIT30
#define TD_FEATURES0_TOPOLOGY_ENUM   BIT20
#define TD_FEATURES0_TOPOLOGY_READY  BIT1

//
// TDCS control bits written (value == mask) to turn each capability on.
//
#define TDCS_CTL_REDUCED_VE     BIT3
#define TDCS_CTL_TOPOLOGY_ENUM  BIT1

//
// TD report / GetQuote request buffer geometry.
//
#define TD_REPORT_SIZE           0x400
#define TD_QUOTE_PAGES           2
#define TD_QUOTE_VERSION         1
#define TD_QUOTE_VERSION_OFFSET  0x00
#define TD_QUOTE_INLEN_OFFSET    0x10
#define TD_QUOTE_REPORT_OFFSET   0x18

/**
  Request a TD quote from the host VMM.

  Generates a TD report (TDG.MR.REPORT), stages a GetQuote request for it in a
  buffer that is temporarily shared with the host, issues the GetQuote TDVMCALL,
  then reclaims and frees the buffers. The quote itself is not retained by the
  firmware.
**/
STATIC
VOID
TdxDxeRequestTdQuote (
  VOID
  )
{
  EFI_STATUS  Status;
  UINTN       TdStatus;
  UINT8       *TdReport;
  UINT8       *TdQuote;

  TdReport = NULL;
  TdQuote  = NULL;

  TdReport = AllocateAlignedPages (1, TD_REPORT_SIZE);
  if (TdReport == NULL) {
    DEBUG ((DEBUG_WARN, "Failed to allocate sufficient memory for TdReport\n"));
    goto Failed;
  }

  SetMem64 (TdReport, TD_REPORT_SIZE, 0);

  TdQuote = AllocateAlignedPages (TD_QUOTE_PAGES, SIZE_4KB);
  if (TdQuote == NULL) {
    DEBUG ((DEBUG_WARN, "Failed to allocate sufficient memory for TdQuote\n"));
    goto Failed;
  }

  //
  // Share the GetQuote buffer with the host so the VMM can read the request and
  // write back the quote.
  //
  Status = MemEncryptTdxSetPageSharedBit (0, (PHYSICAL_ADDRESS)(UINTN)TdQuote, TD_QUOTE_PAGES);
  if (Status != EFI_SUCCESS) {
    DEBUG ((DEBUG_WARN, "Failed to set shared bit for TdReport. Failure code: %lx\n", Status));
    goto Failed;
  }

  TdStatus = TdCall (
               TDCALL_TDREPORT,
               (UINT64)(UINTN)TdReport,
               (UINT64)(UINTN)(TdReport + TD_REPORT_SIZE),
               0,
               NULL
               );
  if (TdStatus != 0) {
    DEBUG ((DEBUG_WARN, "Failed to get TD report. Failure code: %lx\n", TdStatus));
    goto Failed;
  }

  DEBUG ((DEBUG_INFO, "TD report successfully generated.\n"));

  //
  // Build the GetQuote request in the shared buffer: version, report length and
  // the report itself.
  //
  SetMem64 (TdQuote + TD_QUOTE_VERSION_OFFSET, sizeof (UINT64), TD_QUOTE_VERSION);
  SetMem32 (TdQuote + TD_QUOTE_INLEN_OFFSET, sizeof (UINT32), TD_REPORT_SIZE);
  CopyMem (TdQuote + TD_QUOTE_REPORT_OFFSET, TdReport, TD_REPORT_SIZE);

  DEBUG ((DEBUG_INFO, "Attempting to get TD quote from VMM.\n"));

  TdStatus = TdVmCall (
               TDVMCALL_GETQUOTE,
               ((UINT64)(UINTN)TdQuote) | TdSharedPageMask (),
               EFI_PAGES_TO_SIZE (TD_QUOTE_PAGES),
               0,
               0,
               NULL
               );
  if (TdStatus != 0) {
    DEBUG ((DEBUG_WARN, "Failed to complete TD GetQuote call. Failure code: %lx\n", TdStatus));
    goto Failed;
  }

  DEBUG ((DEBUG_INFO, "RequestTdQuote call completed successfully.\n"));
  goto Cleanup;

Failed:
  DEBUG ((DEBUG_WARN, "Failed to complete TD GetQuote.\n"));

Cleanup:
  if (TdReport != NULL) {
    FreeAlignedPages (TdReport, 1);
  }

  if (TdQuote != NULL) {
    //
    // Reclaim the quote buffer to private before freeing it.
    //
    Status = MemEncryptTdxClearPageSharedBit (0, (PHYSICAL_ADDRESS)(UINTN)TdQuote, TD_QUOTE_PAGES);
    if (Status != EFI_SUCCESS) {
      DEBUG ((DEBUG_WARN, "Failed to clear shared bit for TdQuoteBuffer. Failure code: %lx\n", Status));
    }

    FreeAlignedPages (TdQuote, TD_QUOTE_PAGES);
  }
}

/**
  Enable the reduced-#VE and topology-enumeration TD capabilities the platform
  advertises in its features0 metadata, after sanity-checking the VMM-provided
  x2APIC topology configuration.
**/
STATIC
VOID
TdxDxeEnableTdFeatures (
  TD_RETURN_DATA  *ReturnData
  )
{
  TD_RETURN_DATA  SysReturnData = { 0 };
  UINT64          Features0;
  UINTN           TdStatus;

  TdStatus = TdCall (TDCALL_TDG_SYS_RD, 0, TD_FIELD_FEATURES0, 0, &SysReturnData);
  if (TdStatus != 0) {
    DEBUG ((DEBUG_WARN, "Failed to read TD features0 bits\n"));
    DEBUG ((DEBUG_WARN, "Failed to enable TD guest topology enumeration support\n"));
    return;
  }

  Features0 = SysReturnData.Generic.Data[2];

  //
  // Reduced #VE: fewer virtualization exceptions delivered to the guest.
  //
  if ((Features0 & TD_FEATURES0_REDUCED_VE) != 0) {
    SetMem64 (ReturnData, sizeof (*ReturnData), 0);
    { UINT64 Sel = TD_FIELD_X2APIC_TOPOLOGY; __asm__ ("" : "+r" (Sel)); TdStatus = TdCallGce (TDCALL_TDG_VM_RD, 0, Sel, 0, 0, ReturnData); } // (ours) un-hoist the X2APIC selector per-site (image re-materialises it) so ConstantHoisting stops forcing the r14/r15 permutation
    if (TdStatus != 0) {
      DEBUG ((DEBUG_WARN, "VMM did not provide a valid topology configuration\n"));
    } else if (ReturnData->Generic.Data[2] == 0) {
      DEBUG ((DEBUG_WARN, "VMM did not configure X2APIC_IDs properly.\n"));
    } else {
      TdStatus = TdCallGce (TDCALL_TDG_VM_WR, 0, TD_FIELD_TDCS_CTL, TDCS_CTL_REDUCED_VE, TDCS_CTL_REDUCED_VE, NULL);
      if (TdStatus != 0) {
        DEBUG ((DEBUG_WARN, "Failed to enable TD guest reduced VE support\n"));
      } else {
        DEBUG ((DEBUG_INFO, "Reduced VE support enabled\n")); return; // (ours) image returns here on reduced-VE enable success (skips topology-enum), merging both "...enabled" DEBUG_INFO epilogues
      }
    }
  } else {
    DEBUG ((DEBUG_WARN, "TD guest reduced VE support is not enabled\n"));
  }

  //
  // TD guest topology enumeration.
  //
  if ((Features0 & TD_FEATURES0_TOPOLOGY_ENUM) != 0) {
    SetMem64 (ReturnData, sizeof (*ReturnData), 0);
    { UINT64 Sel = TD_FIELD_X2APIC_TOPOLOGY; __asm__ ("" : "+r" (Sel)); TdStatus = TdCallGce (TDCALL_TDG_VM_RD, 0, Sel, 0, 0, ReturnData); } // (ours) un-hoist the X2APIC selector per-site (image re-materialises it) so ConstantHoisting stops forcing the r14/r15 permutation
    if (TdStatus != 0) {
      DEBUG ((DEBUG_WARN, "VMM did not provide a valid topology configuration\n"));
    } else if (ReturnData->Generic.Data[2] == 0) {
      DEBUG ((DEBUG_WARN, "VMM did not configure X2APIC_IDs properly.\n"));
    } else {
      TdStatus = TdCallGce (TDCALL_TDG_VM_WR, 0, TD_FIELD_TDCS_CTL, TDCS_CTL_TOPOLOGY_ENUM, TDCS_CTL_TOPOLOGY_ENUM, NULL);
      if (TdStatus != 0) {
        DEBUG ((DEBUG_WARN, "Failed to enable TD guest enum topologysupport\n"));
      }
    }

    SetMem64 (ReturnData, sizeof (*ReturnData), 0);
    TdStatus = TdCallGce (TDCALL_TDG_VM_RD, 0, TD_FIELD_TDCS_CTL, 0, 0, ReturnData);
    if (TdStatus != 0) {
      DEBUG ((DEBUG_WARN, "Failed to read TDCS_FIELD_CTL bits\n"));
      DEBUG ((DEBUG_WARN, "Failed to enable TD guest topology enumeration support\n"));
    } else if ((SysReturnData.Generic.Data[2] & TD_FEATURES0_TOPOLOGY_READY) != 0) {
      DEBUG ((DEBUG_INFO, "TD guest topology enumeration support enabled\n"));
    }
  }
}

// (placeholder, ours: GCE's TdxDxe.c carries ~50 more lines before this
// function; these code-free lines realign TdxDxeEntryPoint's ASSERT
// __LINE__ values to the image. See PATCHES.md G16.)
//
//
//
//
//
//
//
//
//
//
//
//
//
//
//
//
//
//
//
//
//
//
//
//
//
//
//
//
//
//
//
//
//
//
//
//
//
//
//
//
//
//
//
//
//
//
//
EFI_STATUS
EFIAPI
TdxDxeEntryPoint (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS                   Status;
  RETURN_STATUS                PcdStatus;
  EFI_HOB_RESOURCE_DESCRIPTOR  *Res          = NULL;
  EFI_HOB_RESOURCE_DESCRIPTOR  *MemRes       = NULL;
  EFI_HOB_PLATFORM_INFO        *PlatformInfo = NULL;
  EFI_HOB_GUID_TYPE            *GuidHob;
  UINT32                       CpuMaxLogicalProcessorNumber;
  TD_RETURN_DATA               TdReturnData;
  EFI_EVENT                    QemuAcpiTableEvent;
  void                         *Registration;

  GuidHob = GetFirstGuidHob (&gUefiOvmfPkgPlatformInfoGuid);

  if (GuidHob == NULL) {
    return EFI_UNSUPPORTED;
  }

  //
  // Both Td and Non-Td guest have PlatformInfoHob which contains the HostBridgePciDevId
  //
  PlatformInfo = (EFI_HOB_PLATFORM_INFO *)GET_GUID_HOB_DATA (GuidHob);
  ASSERT (PlatformInfo->HostBridgeDevId != 0);
  PcdStatus = PcdSet16S (PcdOvmfHostBridgePciDevId, PlatformInfo->HostBridgeDevId);
  ASSERT_RETURN_ERROR (PcdStatus);

 #ifdef TDX_PEI_LESS_BOOT
  //
  // For Pei-less boot, PlatformInfo contains more information and
  // need to set PCDs based on these information.
  //
  SetPcdSettings (PlatformInfo);
 #endif

  if (!TdIsEnabled ()) {
    //
    // If it is Non-Td guest, we install gEfiMpInitLibMpDepProtocolGuid so that
    // MpInitLib will be used in CpuDxe driver.
    //
    gBS->InstallProtocolInterface (
           &ImageHandle,
           &gEfiMpInitLibMpDepProtocolGuid,
           EFI_NATIVE_INTERFACE,
           NULL
           );

    return EFI_SUCCESS;
  }
  TdxDxeRequestTdQuote ();
  TdxDxeEnableTdFeatures (&TdReturnData);

  SetMmioSharedBit ();

  //
  // It is Td guest, we install gEfiMpInitLibUpDepProtocolGuid so that
  // MpInitLibUp will be used in CpuDxe driver.
  //
  gBS->InstallProtocolInterface (
         &ImageHandle,
         &gEfiMpInitLibUpDepProtocolGuid,
         EFI_NATIVE_INTERFACE,
         NULL
         );

  //
  // Install MemoryAccept protocol for TDX
  //
  Status = gBS->InstallProtocolInterface (
                  &mTdxDxeHandle,
                  &gEdkiiMemoryAcceptProtocolGuid,
                  EFI_NATIVE_INTERFACE,
                  &mMemoryAcceptProtocol
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Install EdkiiMemoryAcceptProtocol failed.\n"));
  }

  //
  // Call TDINFO to get actual number of cpus in domain
  //
  Status = TdCall (TDCALL_TDINFO, 0, 0, 0, &TdReturnData);
  ASSERT (Status == EFI_SUCCESS);

  CpuMaxLogicalProcessorNumber = PcdGet32 (PcdCpuMaxLogicalProcessorNumber);

  //
  // Adjust PcdCpuMaxLogicalProcessorNumber, if needed. If firmware is configured for
  // more than number of reported cpus, update.
  //
  if (CpuMaxLogicalProcessorNumber > TdReturnData.TdInfo.NumVcpus) {
    PcdStatus = PcdSet32S (PcdCpuMaxLogicalProcessorNumber, TdReturnData.TdInfo.NumVcpus);
    ASSERT_RETURN_ERROR (PcdStatus);
  }

  //
  // Register for protocol notifications to call the AlterAcpiTable(),
  // the protocol will be installed in AcpiPlatformDxe when the ACPI
  // table provided by Qemu is ready.
  register UINTN Mmio64Limit __asm__ ("r15") = 0x100000000; __asm__ ("" : "+r" (Mmio64Limit)); // (ours) pin 4GiB MMIO const to r15 before the gBS calls, as the image hoists the r15 materialization above CreateEvent/RegisterProtocolNotify
  Status = gBS->CreateEvent (
                  EVT_NOTIFY_SIGNAL,
                  TPL_CALLBACK,
                  AlterAcpiTable,
                  NULL,
                  &QemuAcpiTableEvent
                  );

  Status = gBS->RegisterProtocolNotify (
                  &gQemuAcpiTableNotifyProtocolGuid,
                  QemuAcpiTableEvent,
                  &Registration
                  );

  #define INIT_PCDSET(NAME, RES)  do {\
  PcdStatus = PcdSet64S (NAME##Base, (RES)->PhysicalStart); \
  ASSERT_RETURN_ERROR (PcdStatus); \
  PcdStatus = PcdSet64S (NAME##Size, (RES)->ResourceLength); \
  ASSERT_RETURN_ERROR (PcdStatus); \
} while(0)

  if (PlatformInfo) { (void)Mmio64Limit; // (ours) Mmio64Limit declared+pinned above (before the gBS calls) to match the image's early r15 materialization
    PcdSet16S (PcdOvmfHostBridgePciDevId, PlatformInfo->HostBridgeDevId);

    if ((Res = GetResourceDescriptor (EFI_RESOURCE_MEMORY_MAPPED_IO, (EFI_PHYSICAL_ADDRESS)Mmio64Limit, (EFI_PHYSICAL_ADDRESS)-1)) != NULL) {
      INIT_PCDSET (PcdPciMmio64, Res);
    }

    if ((Res = GetResourceDescriptor (EFI_RESOURCE_IO, 0, 0x10001)) != NULL) {
      INIT_PCDSET (PcdPciIo, Res);
    }

    //
    // To find low mmio, first find top of low memory, and then search for io space.
    //
    if ((MemRes = GetHighestResourceDescriptor (EFI_RESOURCE_SYSTEM_MEMORY, 0xffc00000)) != NULL) {
      if ((Res = GetResourceDescriptor (EFI_RESOURCE_MEMORY_MAPPED_IO, MemRes->PhysicalStart, Mmio64Limit)) != NULL) {
        INIT_PCDSET (PcdPciMmio32, Res);
      }
    }
  }

  return EFI_SUCCESS;
}
