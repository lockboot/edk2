/** @file
  GCE TrEEAcpi: publishes the TPM2 ACPI tables for a (v)TPM2.0 DTPM instance.

  Reconstructed (semantic) from the published GCE TDX firmware, which ships this
  module (FILE_GUID 162E53E0-...) only as a binary. It is the TrEE-era ancestor
  of SecurityPkg/Tcg/Tcg2Acpi (same "Tpm2Tabl" SSDT OEM Table Id, same
  AssignOpRegion('TNVS') / mTcgNvs pattern, same "No TPM2 DTPM instance
  required!" / "TPM2 ACPI tables successfully published." messages) but without
  the later SMM/MM-communication, physical-presence-version and _DSM patching.
  Names and comments here are ours; the image exposes only strings and layout.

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

//
// TrEE-era TCG non-volatile scratch area (34 bytes): physical-presence and
// memory-clear sub-blocks, laid out to match the SSDT's TNVS Field.
//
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

//
// The AML encoding of an OperationRegion with a DWord address and a Byte
// length, as emitted for the SSDT's TNVS region and patched by AssignOpRegion.
//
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

//
// The fixed TPM2 ACPI table (52 bytes); installed as-is.
//
EFI_TPM2_ACPI_TABLE  mTpm2AcpiTemplate = {
  {
    EFI_ACPI_5_0_TRUSTED_COMPUTING_PLATFORM_2_TABLE_SIGNATURE,
    sizeof (mTpm2AcpiTemplate),
    EFI_TPM2_ACPI_TABLE_REVISION_3,
    //
    // Compiler initializes the remaining header bytes to 0.
    //
  },
  0,                                    // Flags
  0,                                    // AddressOfControlArea
  EFI_TPM2_ACPI_TABLE_START_METHOD_TIS, // StartMethod
};

TCG_NVS  *mTcgNvs;

/**
  Patch the SSDT: find the named OperationRegion and back it with a freshly
  allocated, zeroed ACPI NVS buffer.

  @param[in] Table  The SSDT to patch.
  @param[in] Name   The OperationRegion name (e.g. SIGNATURE_32('T','N','V','S')).
  @param[in] Size   The size of the region in bytes.

  @return  Pointer to the allocated NVS buffer, or (VOID *)(SIZE_4GB - 1) if the
           region was not found.
**/
STATIC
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

  for (OpRegion  = (AML_OP_REGION_32_8 *)(Table + 1);
       OpRegion <= (AML_OP_REGION_32_8 *)((UINT8 *)Table + Table->Length);
       OpRegion  = (AML_OP_REGION_32_8 *)((UINT8 *)OpRegion + 1))
  {
    if ((OpRegion->OpRegionOp  == AML_EXT_REGION_OP) &&
        (OpRegion->NameString  == Name) &&
        (OpRegion->DWordPrefix == AML_DWORD_PREFIX) &&
        (OpRegion->BytePrefix  == AML_BYTE_PREFIX))
    {
      Status = gBS->AllocatePages (
                      AllocateMaxAddress,
                      EfiACPIMemoryNVS,
                      EFI_SIZE_TO_PAGES (Size),
                      &MemoryAddress
                      );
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
  Load the TPM2 SSDT from this module's firmware volume, patch its TNVS region,
  and install it.

  @retval EFI_SUCCESS  The SSDT was installed.
**/
STATIC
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

  Status = GetSectionFromFv (
             &gEfiCallerIdGuid,
             EFI_SECTION_RAW,
             0,
             (VOID **)&Table,
             &TableSize
             );
  ASSERT_EFI_ERROR (Status);

  //
  // Measure the SSDT before it is patched/consumed.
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

  Status = gBS->LocateProtocol (&gEfiAcpiTableProtocolGuid, NULL, (VOID **)&AcpiTable);
  ASSERT_EFI_ERROR (Status);

  TableKey = 0;
  Status   = AcpiTable->InstallAcpiTable (AcpiTable, Table, TableSize, &TableKey);
  ASSERT_EFI_ERROR (Status);

  return Status;
}

/**
  Install the fixed TPM2 ACPI table.

  @retval EFI_SUCCESS  The TPM2 table was installed.
**/
STATIC
EFI_STATUS
PublishTpm2 (
  VOID
  )
{
  EFI_STATUS               Status;
  EFI_ACPI_TABLE_PROTOCOL  *AcpiTable;
  UINTN                    TableKey;

  //
  // Measure the TPM2 table before it is consumed.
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

  TableKey = 0;
  Status   = AcpiTable->InstallAcpiTable (
                          AcpiTable,
                          &mTpm2AcpiTemplate,
                          sizeof (mTpm2AcpiTemplate),
                          &TableKey
                          );
  ASSERT_EFI_ERROR (Status);

  return Status;
}

/**
  The entry point: publish the TPM2 ACPI tables when a TPM2.0 DTPM instance is
  configured.

  @param[in] ImageHandle  The image handle.
  @param[in] SystemTable  The system table.

  @retval EFI_SUCCESS      The tables were published.
  @retval EFI_UNSUPPORTED  No TPM2 DTPM instance is required.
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

  Status = PublishTpm2 ();
  ASSERT_EFI_ERROR (Status);

  DEBUG ((DEBUG_INFO, "TPM2 ACPI tables successfully published.\n"));
  return EFI_SUCCESS;
}
