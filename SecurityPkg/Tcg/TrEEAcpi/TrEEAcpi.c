/** @file
  GCE TrEEAcpi: publish the TPM2 ACPI tables for a (v)TPM2.0 DTPM instance.

  Reconstructed from the published GCE TDX firmware, which ships this module
  (FILE_GUID 162E53E0-...) only as a binary. The TrEE-era ancestor of
  SecurityPkg/Tcg/Tcg2Acpi: same "Tpm2Tabl" SSDT OEM Table Id and the
  AssignOpRegion('TNVS') / mTcgNvs pattern, without the later SMM/MM, physical-
  presence-version and _DSM patching. The function layout, out-of-line linkage
  and ASSERT __LINE__ positions are matched to the image; the names and comments
  here are ours.

  Copyright (c) 2024, Google LLC. All rights reserved.<BR>
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <PiDxe.h>

#include <IndustryStandard/Acpi.h>
#include <IndustryStandard/AcpiAml.h>
#include <IndustryStandard/Tpm2Acpi.h>
#include <IndustryStandard/UefiTcgPlatform.h>

#include <Guid/TpmInstance.h>

#include <Protocol/AcpiTable.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/DxeServicesLib.h>
#include <Library/PcdLib.h>
#include <Library/TpmMeasurementLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiDriverEntryPoint.h>

#pragma pack (1)
typedef struct {
  UINT8     SoftwareSmi;
  UINT32    Parameter;
  UINT32    Response;
  UINT32    Request;
  UINT32    LastRequest;
  UINT32    ReturnCode;
} PHYSICAL_PRESENCE_NVS;

typedef struct {
  UINT8     SoftwareSmi;
  UINT32    Parameter;
  UINT32    Request;
  UINT32    ReturnCode;
} MEMORY_CLEAR_NVS;

typedef struct {
  PHYSICAL_PRESENCE_NVS    PhysicalPresence;
  MEMORY_CLEAR_NVS         MemoryClear;
} TCG_NVS;

typedef struct {
  UINT8     OpRegionOp;
  UINT32    NameString;
  UINT8     RegionSpace;
  UINT8     DWordPrefix;
  UINT32    RegionOffset;
  UINT8     BytePrefix;
  UINT8     RegionLen;
} AML_OP_REGION_32_8;
#pragma pack ()

TCG_NVS  *mTcgNvs;

VOID *
AssignOpRegion (
  EFI_ACPI_DESCRIPTION_HEADER  *Table,
  UINT32                       Name,
  UINT16                       Size
  )
{
  EFI_STATUS            Status;
  AML_OP_REGION_32_8    *OpRegion;
  EFI_PHYSICAL_ADDRESS  MemoryAddress;

  MemoryAddress = SIZE_4GB - 1;

  for (OpRegion = (AML_OP_REGION_32_8 *)(Table + 1); OpRegion <= (AML_OP_REGION_32_8 *)((UINT8 *)Table + Table->Length); OpRegion = (AML_OP_REGION_32_8 *)((UINT8 *)OpRegion + 1)) {
    if ((OpRegion->OpRegionOp == AML_EXT_REGION_OP) && (OpRegion->NameString == Name) && (OpRegion->DWordPrefix == AML_DWORD_PREFIX) && (OpRegion->BytePrefix == AML_BYTE_PREFIX)) {
      Status = gBS->AllocatePages (AllocateMaxAddress, EfiACPIMemoryNVS, EFI_SIZE_TO_PAGES (Size), &MemoryAddress);
      ASSERT_EFI_ERROR (Status);
      ZeroMem ((VOID *)(UINTN)MemoryAddress, Size);
      OpRegion->RegionOffset = (UINT32)(UINTN)MemoryAddress;
      OpRegion->RegionLen    = (UINT8)Size;
      break;
    }
  }

  return (VOID *)(UINTN)MemoryAddress;
}

/**
  Load the TPM2 SSDT from this module's firmware volume (FILE_GUID =
  gEfiCallerIdGuid), measure it into the TPM/CC event log, patch the TNVS
  OperationRegion with a freshly allocated and zeroed ACPI NVS buffer, and
  install it through the ACPI table protocol.

  The SSDT is the "Tpm2Tabl" table authored in TrEEAcpi.asl; the placeholder
  address and length of its TNVS region are filled in here at runtime so that
  the firmware and the operating system share the same non-volatile scratch
  area.

  @retval EFI_SUCCESS  The SSDT was measured, patched and installed.
**/
EFI_STATUS
PublishAcpiTable (
  VOID
  )
{
  EFI_STATUS                   Status;
  EFI_ACPI_TABLE_PROTOCOL      *AcpiTable;
  EFI_ACPI_DESCRIPTION_HEADER  *Table;
  UINTN                        TableSize;
  UINTN                        TableKey;

  Status = GetSectionFromFv (&gEfiCallerIdGuid, EFI_SECTION_RAW, 0, (VOID **)&Table, &TableSize);
  ASSERT_EFI_ERROR (Status);

  //
  // Measure the SSDT before it is patched or consumed.
  //
  TpmMeasureAndLogData (
    0,
    EV_POST_CODE,
    EV_POSTCODE_INFO_ACPI_DATA,
    ACPI_DATA_LEN,
    Table,
    TableSize
    );

  ASSERT (Table->OemTableId == SIGNATURE_64 ('T', 'p', 'm', '2', 'T', 'a', 'b', 'l'));

  mTcgNvs = AssignOpRegion (Table, SIGNATURE_32 ('T', 'N', 'V', 'S'), (UINT16)sizeof (TCG_NVS));
  ASSERT (mTcgNvs != NULL);

  //
  // Locate the ACPI table protocol and install the measured, patched SSDT.
  //
  Status = gBS->LocateProtocol (&gEfiAcpiTableProtocolGuid, NULL, (VOID **)&AcpiTable);
  ASSERT_EFI_ERROR (Status);

  TableKey = 0;
  Status   = AcpiTable->InstallAcpiTable (AcpiTable, Table, TableSize, &TableKey);
  //
  // InstallAcpiTable copies the table into ACPI reclaim memory; the local SSDT
  // buffer is no longer needed, while the installed copy keeps the patched TNVS
  // address.
  //
  ASSERT_EFI_ERROR (Status);

  return Status;
}

EFI_TPM2_ACPI_TABLE  mTpm2AcpiTemplate = {
  {
    EFI_ACPI_5_0_TRUSTED_COMPUTING_PLATFORM_2_TABLE_SIGNATURE,
    sizeof (mTpm2AcpiTemplate),
    EFI_TPM2_ACPI_TABLE_REVISION_4, 0, { 'G', 'O', 'O', 'G', 'L', 'E' }, 0, 1, SIGNATURE_32 ('G', 'O', 'O', 'G'), 1,
  },
  0,                                    // Flags
  0,                                    // AddressOfControlArea
  EFI_TPM2_ACPI_TABLE_START_METHOD_TIS, // StartMethod
};

EFI_STATUS
PublishTpm2 (
  VOID
  )
{
  EFI_STATUS               Status;
  EFI_ACPI_TABLE_PROTOCOL  *AcpiTable;
  UINTN                    TableKey;

  //
  // Measure the fixed TPM2 table before it is consumed.
  //
  TpmMeasureAndLogData (
    0,
    EV_POST_CODE,
    EV_POSTCODE_INFO_ACPI_DATA,
    ACPI_DATA_LEN,
    &mTpm2AcpiTemplate,
    sizeof (mTpm2AcpiTemplate)
    );
  Status = gBS->LocateProtocol (&gEfiAcpiTableProtocolGuid, NULL, (VOID **)&AcpiTable);
  ASSERT_EFI_ERROR (Status);

  // NB: unlike PublishAcpiTable, the image leaves TableKey uninitialized here.
  Status = AcpiTable->InstallAcpiTable (AcpiTable, &mTpm2AcpiTemplate, sizeof (mTpm2AcpiTemplate), &TableKey);
  //
  // The fixed template is installed as-is; the installed copy is owned by the
  // ACPI subsystem and needs no runtime patching.
  //
  ASSERT_EFI_ERROR (Status);

  return Status;
}

/**
  Entry point. Publish the TPM2 ACPI tables (the "Tpm2Tabl" SSDT and the fixed
  TPM2 table) when a TPM2.0 DTPM instance is the configured TPM device; when any
  other instance (or none) is configured, do nothing and report that the tables
  are not required.

  @param[in] ImageHandle  The firmware-allocated handle for this image.
  @param[in] SystemTable  A pointer to the EFI system table.

  @retval EFI_SUCCESS      The TPM2 ACPI tables were published.
  @retval EFI_UNSUPPORTED  No TPM2 DTPM instance is configured.
**/
EFI_STATUS
EFIAPI
InitializeTcgAcpi (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;

  if (!CompareGuid (PcdGetPtr (PcdTpmInstanceGuid), &gEfiTpmDeviceInstanceTpm20DtpmGuid)) {
    DEBUG ((DEBUG_ERROR, "No TPM2 DTPM instance required!\n"));
    return EFI_UNSUPPORTED;
  }

  Status = PublishAcpiTable ();
  ASSERT_EFI_ERROR (Status);

  //
  // Install the fixed TPM2 table next to the SSDT.
  //
  Status = PublishTpm2 ();
  ASSERT_EFI_ERROR (Status);

  DEBUG ((DEBUG_INFO, "TPM2 ACPI tables successfully published.\n"));
  return EFI_SUCCESS;
}
