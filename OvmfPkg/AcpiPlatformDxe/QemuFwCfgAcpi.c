/** @file
  OVMF ACPI support using QEMU's fw-cfg interface

  Copyright (c) 2008 - 2014, Intel Corporation. All rights reserved.<BR>
  Copyright (C) 2012-2014, Red Hat, Inc.

  SPDX-License-Identifier: BSD-2-Clause-Patent

**/

#include <IndustryStandard/Acpi.h>            // EFI_ACPI_DESCRIPTION_HEADER
#include <IndustryStandard/QemuLoader.h>      // QEMU_LOADER_FNAME_SIZE
#include <IndustryStandard/UefiTcgPlatform.h>
#include <Library/BaseLib.h>                  // AsciiStrCmp()
#include <Library/BaseMemoryLib.h>            // CopyMem()
#include <Library/DebugLib.h>                 // DEBUG()
#include <Library/MemoryAllocationLib.h>      // AllocatePool()
#include <Library/OrderedCollectionLib.h>     // OrderedCollectionMin()
#include <Library/PcdLib.h>                   // PcdGet64()
#include <Library/QemuFwCfgLib.h>             // QemuFwCfgFindFile()
#include <Library/QemuFwCfgS3Lib.h>           // QemuFwCfgS3Enabled()
#include <Library/UefiBootServicesTableLib.h> // gBS
#include <Library/TpmMeasurementLib.h>
#include <Protocol/PciRootBridgeIo.h>         // EFI_PCI_ROOT_BRIDGE_IO_PROTOCOL

#include "AcpiPlatform.h"

//
// The user structure for the ordered collection that will track the fw_cfg
// blobs under processing.
//
typedef struct {
  UINT8      File[QEMU_LOADER_FNAME_SIZE]; // NUL-terminated name of the fw_cfg
                                           // blob. This is the ordering / search
                                           // key.
  UINTN      Size;                         // The number of bytes in this blob.
  UINT8      *Base;                        // Pointer to the blob data.
  BOOLEAN    HostsOnlyTableData;           // TRUE iff the blob has been found to
                                           // only contain data that is directly
                                           // part of ACPI tables.
} BLOB;

//
// GCE extends the QEMU loader command set with vendor-specific commands (high
// bit set so they never collide with upstream QEMU_LOADER_COMMAND_TYPE values).
// They are carried in the same 128-byte QEMU_LOADER_ENTRY; each command body
// overlays the Command union. Reconstructed (semantic) from the shipped image.
//
#define QEMU_LOADER_CMD_GCE_ADD_PCI_HOLES        0x80000001
#define QEMU_LOADER_CMD_GCE_COMPARE_ONLY         0x80000002
#define QEMU_LOADER_CMD_GCE_ADD_PCI_ROOT_STAGE1  0x80000003
#define QEMU_LOADER_CMD_GCE_ADD_PCI_ROOT_STAGE2  0x80000004
#define QEMU_LOADER_CMD_GCE_DUMP_BYTES           0x80000005

//
// Maximum number of host PCI _CRS whitelist entries ("etc/pci-crs-whitelist").
//
#define PCI_CRS_WHITELIST_MAX_ENTRIES  11

#pragma pack (1)
//
// QEMU_LOADER_CMD_GCE_DUMP_BYTES: hex-dump Length bytes starting at Offset in
// the blob named File to the debug log. Diagnostic only; it does not modify any
// blob or ACPI table.
//
typedef struct {
  UINT8     File[QEMU_LOADER_FNAME_SIZE]; // NUL-terminated
  UINT32    Offset;
  UINT32    Length;
} GCE_LOADER_DUMP_BYTES;

//
// QEMU_LOADER_CMD_GCE_ADD_PCI_HOLES: patch the PCI MMIO window values (from the
// firmware's PCI _CRS data) into the blob named File, at the host-provided byte
// offsets below. The 32-bit base/end are written as UINT32; the 64-bit window is
// written only when present: a UINT8 flag at Window64PresentOffset records
// presence, and when present the base/end/length are written as UINT64.
//
typedef struct {
  UINT8     File[QEMU_LOADER_FNAME_SIZE]; // NUL-terminated
  UINT32    Window32BaseOffset;
  UINT32    Window32EndOffset;
  UINT32    Window64PresentOffset;
  UINT32    Window64BaseOffset;
  UINT32    Window64EndOffset;
  UINT32    Window64LengthOffset;
} GCE_LOADER_ADD_PCI_HOLES;

//
// A pair of byte offsets into the target blob, for one host PCI _CRS allowlist
// entry: where its base and (inclusive) end are to be written.
//
typedef struct {
  UINT32    StartOffset;
  UINT32    EndOffset;
} GCE_LOADER_ALLOWLIST_OFFSET;

#define GCE_PCI_ROOT_STAGE1_ALLOWLIST_COUNT  4
#define GCE_PCI_ROOT_STAGE2_ALLOWLIST_COUNT \
  (PCI_CRS_WHITELIST_MAX_ENTRIES - GCE_PCI_ROOT_STAGE1_ALLOWLIST_COUNT)

//
// QEMU_LOADER_CMD_GCE_ADD_PCI_ROOT_STAGE1: for the PCI root bridge numbered
// BusIndex, patch that bus's 16/32/64-bit window base/end values and the first
// GCE_PCI_ROOT_STAGE1_ALLOWLIST_COUNT CRS allowlist entries into the named blob
// at the host-provided offsets.
//
typedef struct {
  UINT8                          File[QEMU_LOADER_FNAME_SIZE]; // NUL-terminated
  UINT32                         Window32BaseOffset;
  UINT32                         Window32EndOffset;
  UINT32                         Window64PresentOffset;
  UINT32                         Window64BaseOffset;
  UINT32                         Window64EndOffset;
  UINT32                         Window64LengthOffset;
  UINT32                         Window16BaseOffset;
  UINT32                         Window16EndOffset;
  GCE_LOADER_ALLOWLIST_OFFSET    AllowlistOffsets[GCE_PCI_ROOT_STAGE1_ALLOWLIST_COUNT];
  UINT8                          BusIndex;
  UINT8                          Reserved[3];
} GCE_LOADER_ADD_PCI_ROOT_STAGE1;

//
// QEMU_LOADER_CMD_GCE_ADD_PCI_ROOT_STAGE2: patch the remaining CRS allowlist
// entries for bus BusIndex into the named blob.
//
typedef struct {
  UINT8                          File[QEMU_LOADER_FNAME_SIZE]; // NUL-terminated
  GCE_LOADER_ALLOWLIST_OFFSET    AllowlistOffsets[GCE_PCI_ROOT_STAGE2_ALLOWLIST_COUNT];
  UINT8                          BusIndex;
  UINT8                          Padding[11];
} GCE_LOADER_ADD_PCI_ROOT_STAGE2;

//
// QEMU_LOADER_CMD_GCE_COMPARE_ONLY: with bit GCE_COMPARE_ONLY_ENABLE of Flags
// set, ends this loader run at that command without installing any table.
//
#define GCE_COMPARE_ONLY_ENABLE  BIT1
typedef struct {
  UINT32    Reserved;
  UINT8     Flags;
} GCE_LOADER_COMPARE_ONLY;
#pragma pack ()

//
// Per-PCI-root-bridge window information, collected from the
// EFI_PCI_ROOT_BRIDGE_IO_PROTOCOL instances. All *End values are inclusive.
//
#define GCE_PCI_FLAG_MMIO32  0x1
#define GCE_PCI_FLAG_MMIO64  0x2
#define GCE_PCI_FLAG_IO      0x4
#define GCE_PCI_FLAG_BUS     0x8
#define GCE_PCI_STAGE1_DONE  0x1
#define GCE_PCI_STAGE2_DONE  0x2
typedef struct {
  UINT32     Window32Base;
  UINT32     Window32End;
  UINT64     Window64Base;
  UINT64     Window64End;
  UINT8      BusNumber;
  UINT8      BusEnd;
  UINT16     Window16Base;
  UINT16     Window16End;
  UINT8      PcdFlags;
  UINT8      SeenFlags;
  UINT8      StageFlags;
} GCE_PCI_BUS_INFO;

//
// One host-whitelisted PCI resource window, as an inclusive range.
//
typedef struct {
  UINT32    Base;
  UINT32    End;   // Base + Length - 1
} PCI_CRS_WHITELIST_ENTRY;

//
// PCI _CRS firmware data: the platform MMIO windows plus the host whitelist.
//
typedef struct {
  UINT64                     PciWindow32Base;
  UINT64                     PciWindow32End;
  UINT64                     PciWindow32Length;
  UINT64                     PciWindow64Base;
  UINT64                     PciWindow64End;
  UINT64                     PciWindow64Length;
  PCI_CRS_WHITELIST_ENTRY    PciWhitelist[PCI_CRS_WHITELIST_MAX_ENTRIES];
} PCI_CRS_FIRMWARE_DATA;

/**
  Compare a standalone key against a user structure containing an embedded key.

  @param[in] StandaloneKey  Pointer to the bare key.

  @param[in] UserStruct     Pointer to the user structure with the embedded
                            key.

  @retval <0  If StandaloneKey compares less than UserStruct's key.

  @retval  0  If StandaloneKey compares equal to UserStruct's key.

  @retval >0  If StandaloneKey compares greater than UserStruct's key.
**/
STATIC
INTN
EFIAPI
BlobKeyCompare (
  IN CONST VOID  *StandaloneKey,
  IN CONST VOID  *UserStruct
  )
{
  CONST BLOB  *Blob;

  Blob = UserStruct;
  return AsciiStrCmp (StandaloneKey, (CONST CHAR8 *)Blob->File);
}

/**
  Comparator function for two user structures.

  @param[in] UserStruct1  Pointer to the first user structure.

  @param[in] UserStruct2  Pointer to the second user structure.

  @retval <0  If UserStruct1 compares less than UserStruct2.

  @retval  0  If UserStruct1 compares equal to UserStruct2.

  @retval >0  If UserStruct1 compares greater than UserStruct2.
**/
STATIC
INTN
EFIAPI
BlobCompare (
  IN CONST VOID  *UserStruct1,
  IN CONST VOID  *UserStruct2
  )
{
  CONST BLOB  *Blob1;

  Blob1 = UserStruct1;
  return BlobKeyCompare (Blob1->File, UserStruct2);
}

/**
  Comparator function for two opaque pointers, ordering on (unsigned) pointer
  value itself.
  Can be used as both Key and UserStruct comparator.

  @param[in] Pointer1  First pointer.

  @param[in] Pointer2  Second pointer.

  @retval <0  If Pointer1 compares less than Pointer2.

  @retval  0  If Pointer1 compares equal to Pointer2.

  @retval >0  If Pointer1 compares greater than Pointer2.
**/
STATIC
INTN
EFIAPI
PointerCompare (
  IN CONST VOID  *Pointer1,
  IN CONST VOID  *Pointer2
  )
{
  if (Pointer1 == Pointer2) {
    return 0;
  }

  if ((UINTN)Pointer1 < (UINTN)Pointer2) {
    return -1;
  }

  return 1;
}

/**
  Comparator function for two ASCII strings. Can be used as both Key and
  UserStruct comparator.

  This function exists solely so we can avoid casting &AsciiStrCmp to
  ORDERED_COLLECTION_USER_COMPARE and ORDERED_COLLECTION_KEY_COMPARE.

  @param[in] AsciiString1  Pointer to the first ASCII string.

  @param[in] AsciiString2  Pointer to the second ASCII string.

  @return  The return value of AsciiStrCmp (AsciiString1, AsciiString2).
**/
STATIC
INTN
EFIAPI
AsciiStringCompare (
  IN CONST VOID  *AsciiString1,
  IN CONST VOID  *AsciiString2
  )
{
  return AsciiStrCmp (AsciiString1, AsciiString2);
}

/**
  Release the ORDERED_COLLECTION structure populated by
  CollectAllocationsRestrictedTo32Bit() (below).

  This function may be called by CollectAllocationsRestrictedTo32Bit() itself,
  on the error path.

  @param[in] AllocationsRestrictedTo32Bit  The ORDERED_COLLECTION structure to
                                           release.
**/
STATIC
VOID
ReleaseAllocationsRestrictedTo32Bit (
  IN ORDERED_COLLECTION  *AllocationsRestrictedTo32Bit
  )
{
  ORDERED_COLLECTION_ENTRY  *Entry, *Entry2;

  for (Entry = OrderedCollectionMin (AllocationsRestrictedTo32Bit);
       Entry != NULL;
       Entry = Entry2)
  {
    Entry2 = OrderedCollectionNext (Entry);
    OrderedCollectionDelete (AllocationsRestrictedTo32Bit, Entry, NULL);
  }

  OrderedCollectionUninit (AllocationsRestrictedTo32Bit);
}

/**
  Iterate over the linker/loader script, and collect the names of the fw_cfg
  blobs that are referenced by QEMU_LOADER_ADD_POINTER.PointeeFile fields, such
  that QEMU_LOADER_ADD_POINTER.PointerSize is less than 8. This means that the
  pointee blob's address will have to be patched into a narrower-than-8 byte
  pointer field, hence the pointee blob must not be allocated from 64-bit
  address space.

  @param[out] AllocationsRestrictedTo32Bit  The ORDERED_COLLECTION structure
                                            linking (not copying / owning) such
                                            QEMU_LOADER_ADD_POINTER.PointeeFile
                                            fields that name the blobs
                                            restricted from 64-bit allocation.

  @param[in] LoaderStart                    Points to the first entry in the
                                            linker/loader script.

  @param[in] LoaderEnd                      Points one past the last entry in
                                            the linker/loader script.

  @retval EFI_SUCCESS           AllocationsRestrictedTo32Bit has been
                                populated.

  @retval EFI_OUT_OF_RESOURCES  Memory allocation failed.

  @retval EFI_PROTOCOL_ERROR    Invalid linker/loader script contents.
**/
STATIC
EFI_STATUS
CollectAllocationsRestrictedTo32Bit (
  OUT ORDERED_COLLECTION      **AllocationsRestrictedTo32Bit,
  IN CONST QEMU_LOADER_ENTRY  *LoaderStart,
  IN CONST QEMU_LOADER_ENTRY  *LoaderEnd
  )
{
  ORDERED_COLLECTION       *Collection;
  CONST QEMU_LOADER_ENTRY  *LoaderEntry;
  EFI_STATUS               Status;

  Collection = OrderedCollectionInit (AsciiStringCompare, AsciiStringCompare);
  if (Collection == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  for (LoaderEntry = LoaderStart; LoaderEntry < LoaderEnd; ++LoaderEntry) {
    CONST QEMU_LOADER_ADD_POINTER  *AddPointer;

    if (LoaderEntry->Type != QemuLoaderCmdAddPointer) {
      continue;
    }

    AddPointer = &LoaderEntry->Command.AddPointer;

    if (AddPointer->PointerSize >= 8) {
      continue;
    }

    if (AddPointer->PointeeFile[QEMU_LOADER_FNAME_SIZE - 1] != '\0') {
      DEBUG ((DEBUG_ERROR, "%a: malformed file name\n", __FUNCTION__));
      Status = EFI_PROTOCOL_ERROR;
      goto RollBack;
    }

    Status = OrderedCollectionInsert (
               Collection,
               NULL,                           // Entry
               (VOID *)AddPointer->PointeeFile
               );
    switch (Status) {
      case EFI_SUCCESS:
        DEBUG ((
          DEBUG_VERBOSE,
          "%a: restricting blob \"%a\" from 64-bit allocation\n",
          __FUNCTION__,
          AddPointer->PointeeFile
          ));
        break;
      case EFI_ALREADY_STARTED:
        //
        // The restriction has been recorded already.
        //
        break;
      case EFI_OUT_OF_RESOURCES:
        goto RollBack;
      default:
        ASSERT (FALSE);
    }
  }

  *AllocationsRestrictedTo32Bit = Collection;
  return EFI_SUCCESS;

RollBack:
  ReleaseAllocationsRestrictedTo32Bit (Collection);
  return Status;
}

/**
  Process a QEMU_LOADER_ALLOCATE command.

  @param[in] Allocate                      The QEMU_LOADER_ALLOCATE command to
                                           process.

  @param[in,out] Tracker                   The ORDERED_COLLECTION tracking the
                                           BLOB user structures created thus
                                           far.

  @param[in] AllocationsRestrictedTo32Bit  The ORDERED_COLLECTION populated by
                                           the function
                                           CollectAllocationsRestrictedTo32Bit,
                                           naming the fw_cfg blobs that must
                                           not be allocated from 64-bit address
                                           space.

  @retval EFI_SUCCESS           An area of whole AcpiNVS pages has been
                                allocated for the blob contents, and the
                                contents have been saved. A BLOB object (user
                                structure) has been allocated from pool memory,
                                referencing the blob contents. The BLOB user
                                structure has been linked into Tracker.

  @retval EFI_PROTOCOL_ERROR    Malformed fw_cfg file name has been found in
                                Allocate, or the Allocate command references a
                                file that is already known by Tracker.

  @retval EFI_UNSUPPORTED       Unsupported alignment request has been found in
                                Allocate.

  @retval EFI_OUT_OF_RESOURCES  Pool allocation failed.

  @return                       Error codes from QemuFwCfgFindFile() and
                                gBS->AllocatePages().
**/
STATIC
EFI_STATUS
EFIAPI
ProcessCmdAllocate (
  IN CONST QEMU_LOADER_ALLOCATE  *Allocate,
  IN OUT ORDERED_COLLECTION      *Tracker,
  IN ORDERED_COLLECTION          *AllocationsRestrictedTo32Bit
  )
{
  FIRMWARE_CONFIG_ITEM  FwCfgItem;
  UINTN                 FwCfgSize;
  EFI_STATUS            Status;
  UINTN                 NumPages;
  EFI_PHYSICAL_ADDRESS  Address;
  BLOB                  *Blob;

  if (Allocate->File[QEMU_LOADER_FNAME_SIZE - 1] != '\0') {
    DEBUG ((DEBUG_ERROR, "%a: malformed file name\n", __FUNCTION__));
    return EFI_PROTOCOL_ERROR;
  }

  if (Allocate->Alignment > EFI_PAGE_SIZE) {
    DEBUG ((
      DEBUG_ERROR,
      "%a: unsupported alignment 0x%x\n",
      __FUNCTION__,
      Allocate->Alignment
      ));
    return EFI_UNSUPPORTED;
  }

  Status = QemuFwCfgFindFile ((CHAR8 *)Allocate->File, &FwCfgItem, &FwCfgSize);
  if (EFI_ERROR (Status)) {
    DEBUG ((
      DEBUG_ERROR,
      "%a: QemuFwCfgFindFile(\"%a\"): %r\n",
      __FUNCTION__,
      Allocate->File,
      Status
      ));
    return Status;
  }

  NumPages = EFI_SIZE_TO_PAGES (FwCfgSize);
  Address  = MAX_UINT64;
  if (OrderedCollectionFind (
        AllocationsRestrictedTo32Bit,
        Allocate->File
        ) != NULL)
  {
    Address = MAX_UINT32;
  }

  Status = gBS->AllocatePages (
                  AllocateMaxAddress,
                  EfiACPIMemoryNVS,
                  NumPages,
                  &Address
                  );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Blob = AllocatePool (sizeof *Blob);
  if (Blob == NULL) {
    Status = EFI_OUT_OF_RESOURCES;
    goto FreePages;
  }

  CopyMem (Blob->File, Allocate->File, QEMU_LOADER_FNAME_SIZE);
  Blob->Size               = FwCfgSize;
  Blob->Base               = (VOID *)(UINTN)Address;
  Blob->HostsOnlyTableData = TRUE;

  Status = OrderedCollectionInsert (Tracker, NULL, Blob);
  if (Status == RETURN_ALREADY_STARTED) {
    DEBUG ((
      DEBUG_ERROR,
      "%a: duplicated file \"%a\"\n",
      __FUNCTION__,
      Allocate->File
      ));
    Status = EFI_PROTOCOL_ERROR;
  }

  if (EFI_ERROR (Status)) {
    goto FreeBlob;
  }

  QemuFwCfgSelectItem (FwCfgItem);
  QemuFwCfgReadBytes (FwCfgSize, Blob->Base);
  ZeroMem (Blob->Base + Blob->Size, EFI_PAGES_TO_SIZE (NumPages) - Blob->Size);

  DEBUG ((
    DEBUG_VERBOSE,
    "%a: File=\"%a\" Alignment=0x%x Zone=%d Size=0x%Lx "
    "Address=0x%Lx\n",
    __FUNCTION__,
    Allocate->File,
    Allocate->Alignment,
    Allocate->Zone,
    (UINT64)Blob->Size,
    (UINT64)(UINTN)Blob->Base
    ));

  //
  // Measure the data which is downloaded from QEMU.
  // It has to be done before it is consumed. Because the data will
  // be updated in the following operations.
  //
  TpmMeasureAndLogData (
    1,
    EV_PLATFORM_CONFIG_FLAGS,
    EV_POSTCODE_INFO_ACPI_DATA,
    ACPI_DATA_LEN,
    (VOID *)(UINTN)Blob->Base,
    Blob->Size
    );

  return EFI_SUCCESS;

FreeBlob:
  FreePool (Blob);

FreePages:
  gBS->FreePages (Address, NumPages);

  return Status;
}

/**
  Process a QEMU_LOADER_ADD_POINTER command.

  @param[in] AddPointer  The QEMU_LOADER_ADD_POINTER command to process.

  @param[in] Tracker     The ORDERED_COLLECTION tracking the BLOB user
                         structures created thus far.

  @retval EFI_PROTOCOL_ERROR  Malformed fw_cfg file name(s) have been found in
                              AddPointer, or the AddPointer command references
                              a file unknown to Tracker, or the pointer to
                              relocate has invalid location, size, or value, or
                              the relocated pointer value is not representable
                              in the given pointer size.

  @retval EFI_SUCCESS         The pointer field inside the pointer blob has
                              been relocated.
**/
STATIC
EFI_STATUS
EFIAPI
ProcessCmdAddPointer (
  IN CONST QEMU_LOADER_ADD_POINTER  *AddPointer,
  IN CONST ORDERED_COLLECTION       *Tracker
  )
{
  ORDERED_COLLECTION_ENTRY  *TrackerEntry, *TrackerEntry2;
  BLOB                      *Blob, *Blob2;
  UINT8                     *PointerField;
  UINT64                    PointerValue;

  if ((AddPointer->PointerFile[QEMU_LOADER_FNAME_SIZE - 1] != '\0') ||
      (AddPointer->PointeeFile[QEMU_LOADER_FNAME_SIZE - 1] != '\0'))
  {
    DEBUG ((DEBUG_ERROR, "%a: malformed file name\n", __FUNCTION__));
    return EFI_PROTOCOL_ERROR;
  }

  TrackerEntry  = OrderedCollectionFind (Tracker, AddPointer->PointerFile);
  TrackerEntry2 = OrderedCollectionFind (Tracker, AddPointer->PointeeFile);
  if ((TrackerEntry == NULL) || (TrackerEntry2 == NULL)) {
    DEBUG ((
      DEBUG_ERROR,
      "%a: invalid blob reference(s) \"%a\" / \"%a\"\n",
      __FUNCTION__,
      AddPointer->PointerFile,
      AddPointer->PointeeFile
      ));
    return EFI_PROTOCOL_ERROR;
  }

  Blob  = OrderedCollectionUserStruct (TrackerEntry);
  Blob2 = OrderedCollectionUserStruct (TrackerEntry2);
  if (((AddPointer->PointerSize != 1) && (AddPointer->PointerSize != 2) &&
       (AddPointer->PointerSize != 4) && (AddPointer->PointerSize != 8)) ||
      (Blob->Size < AddPointer->PointerSize) ||
      (Blob->Size - AddPointer->PointerSize < AddPointer->PointerOffset))
  {
    DEBUG ((
      DEBUG_ERROR,
      "%a: invalid pointer location or size in \"%a\"\n",
      __FUNCTION__,
      AddPointer->PointerFile
      ));
    return EFI_PROTOCOL_ERROR;
  }

  PointerField = Blob->Base + AddPointer->PointerOffset;
  PointerValue = 0;
  CopyMem (&PointerValue, PointerField, AddPointer->PointerSize);
  if (PointerValue >= Blob2->Size) {
    DEBUG ((
      DEBUG_ERROR,
      "%a: invalid pointer value in \"%a\"\n",
      __FUNCTION__,
      AddPointer->PointerFile
      ));
    return EFI_PROTOCOL_ERROR;
  }

  //
  // The memory allocation system ensures that the address of the byte past the
  // last byte of any allocated object is expressible (no wraparound).
  //
  ASSERT ((UINTN)Blob2->Base <= MAX_ADDRESS - Blob2->Size);

  PointerValue += (UINT64)(UINTN)Blob2->Base;
  if ((AddPointer->PointerSize < 8) &&
      (RShiftU64 (PointerValue, AddPointer->PointerSize * 8) != 0))
  {
    DEBUG ((
      DEBUG_ERROR,
      "%a: relocated pointer value unrepresentable in "
      "\"%a\"\n",
      __FUNCTION__,
      AddPointer->PointerFile
      ));
    return EFI_PROTOCOL_ERROR;
  }

  CopyMem (PointerField, &PointerValue, AddPointer->PointerSize);

  DEBUG ((
    DEBUG_VERBOSE,
    "%a: PointerFile=\"%a\" PointeeFile=\"%a\" "
    "PointerOffset=0x%x PointerSize=%d\n",
    __FUNCTION__,
    AddPointer->PointerFile,
    AddPointer->PointeeFile,
    AddPointer->PointerOffset,
    AddPointer->PointerSize
    ));
  return EFI_SUCCESS;
}

/**
  Process a QEMU_LOADER_ADD_CHECKSUM command.

  @param[in] AddChecksum  The QEMU_LOADER_ADD_CHECKSUM command to process.

  @param[in] Tracker      The ORDERED_COLLECTION tracking the BLOB user
                          structures created thus far.

  @retval EFI_PROTOCOL_ERROR  Malformed fw_cfg file name has been found in
                              AddChecksum, or the AddChecksum command
                              references a file unknown to Tracker, or the
                              range to checksum is invalid.

  @retval EFI_SUCCESS         The requested range has been checksummed.
**/
STATIC
EFI_STATUS
EFIAPI
ProcessCmdAddChecksum (
  IN CONST QEMU_LOADER_ADD_CHECKSUM  *AddChecksum,
  IN CONST ORDERED_COLLECTION        *Tracker
  )
{
  ORDERED_COLLECTION_ENTRY  *TrackerEntry;
  BLOB                      *Blob;

  if (AddChecksum->File[QEMU_LOADER_FNAME_SIZE - 1] != '\0') {
    DEBUG ((DEBUG_ERROR, "%a: malformed file name\n", __FUNCTION__));
    return EFI_PROTOCOL_ERROR;
  }

  TrackerEntry = OrderedCollectionFind (Tracker, AddChecksum->File);
  if (TrackerEntry == NULL) {
    DEBUG ((
      DEBUG_ERROR,
      "%a: invalid blob reference \"%a\"\n",
      __FUNCTION__,
      AddChecksum->File
      ));
    return EFI_PROTOCOL_ERROR;
  }

  Blob = OrderedCollectionUserStruct (TrackerEntry);
  if ((Blob->Size <= AddChecksum->ResultOffset) ||
      (Blob->Size < AddChecksum->Length) ||
      (Blob->Size - AddChecksum->Length < AddChecksum->Start))
  {
    DEBUG ((
      DEBUG_ERROR,
      "%a: invalid checksum range in \"%a\"\n",
      __FUNCTION__,
      AddChecksum->File
      ));
    return EFI_PROTOCOL_ERROR;
  }

  Blob->Base[AddChecksum->ResultOffset] = CalculateCheckSum8 (
                                            Blob->Base + AddChecksum->Start,
                                            AddChecksum->Length
                                            );
  DEBUG ((
    DEBUG_VERBOSE,
    "%a: File=\"%a\" ResultOffset=0x%x Start=0x%x "
    "Length=0x%x\n",
    __FUNCTION__,
    AddChecksum->File,
    AddChecksum->ResultOffset,
    AddChecksum->Start,
    AddChecksum->Length
    ));
  return EFI_SUCCESS;
}

/**
  Process a QEMU_LOADER_WRITE_POINTER command.

  @param[in] WritePointer   The QEMU_LOADER_WRITE_POINTER command to process.

  @param[in] Tracker        The ORDERED_COLLECTION tracking the BLOB user
                            structures created thus far.

  @param[in,out] S3Context  The S3_CONTEXT object capturing the fw_cfg actions
                            of successfully processed QEMU_LOADER_WRITE_POINTER
                            commands, to be replayed at S3 resume. S3Context
                            may be NULL if S3 is disabled.

  @retval EFI_PROTOCOL_ERROR  Malformed fw_cfg file name(s) have been found in
                              WritePointer. Or, the WritePointer command
                              references a file unknown to Tracker or the
                              fw_cfg directory. Or, the pointer object to
                              rewrite has invalid location, size, or initial
                              relative value. Or, the pointer value to store
                              does not fit in the given pointer size.

  @retval EFI_SUCCESS         The pointer object inside the writeable fw_cfg
                              file has been written. If S3Context is not NULL,
                              then WritePointer has been condensed into
                              S3Context.

  @return                     Error codes propagated from
                              SaveCondensedWritePointerToS3Context(). The
                              pointer object inside the writeable fw_cfg file
                              has not been written.
**/
STATIC
EFI_STATUS
ProcessCmdWritePointer (
  IN     CONST QEMU_LOADER_WRITE_POINTER  *WritePointer,
  IN     CONST ORDERED_COLLECTION         *Tracker,
  IN OUT       S3_CONTEXT                 *S3Context OPTIONAL
  )
{
  RETURN_STATUS             Status;
  FIRMWARE_CONFIG_ITEM      PointerItem;
  UINTN                     PointerItemSize;
  ORDERED_COLLECTION_ENTRY  *PointeeEntry;
  BLOB                      *PointeeBlob;
  UINT64                    PointerValue;

  if ((WritePointer->PointerFile[QEMU_LOADER_FNAME_SIZE - 1] != '\0') ||
      (WritePointer->PointeeFile[QEMU_LOADER_FNAME_SIZE - 1] != '\0'))
  {
    DEBUG ((DEBUG_ERROR, "%a: malformed file name\n", __FUNCTION__));
    return EFI_PROTOCOL_ERROR;
  }

  Status = QemuFwCfgFindFile (
             (CONST CHAR8 *)WritePointer->PointerFile,
             &PointerItem,
             &PointerItemSize
             );
  PointeeEntry = OrderedCollectionFind (Tracker, WritePointer->PointeeFile);
  if (RETURN_ERROR (Status) || (PointeeEntry == NULL)) {
    DEBUG ((
      DEBUG_ERROR,
      "%a: invalid fw_cfg file or blob reference \"%a\" / \"%a\"\n",
      __FUNCTION__,
      WritePointer->PointerFile,
      WritePointer->PointeeFile
      ));
    return EFI_PROTOCOL_ERROR;
  }

  if (((WritePointer->PointerSize != 1) && (WritePointer->PointerSize != 2) &&
       (WritePointer->PointerSize != 4) && (WritePointer->PointerSize != 8)) ||
      (PointerItemSize < WritePointer->PointerSize) ||
      (PointerItemSize - WritePointer->PointerSize <
       WritePointer->PointerOffset))
  {
    DEBUG ((
      DEBUG_ERROR,
      "%a: invalid pointer location or size in \"%a\"\n",
      __FUNCTION__,
      WritePointer->PointerFile
      ));
    return EFI_PROTOCOL_ERROR;
  }

  PointeeBlob  = OrderedCollectionUserStruct (PointeeEntry);
  PointerValue = WritePointer->PointeeOffset;
  if (PointerValue >= PointeeBlob->Size) {
    DEBUG ((DEBUG_ERROR, "%a: invalid PointeeOffset\n", __FUNCTION__));
    return EFI_PROTOCOL_ERROR;
  }

  //
  // The memory allocation system ensures that the address of the byte past the
  // last byte of any allocated object is expressible (no wraparound).
  //
  ASSERT ((UINTN)PointeeBlob->Base <= MAX_ADDRESS - PointeeBlob->Size);

  PointerValue += (UINT64)(UINTN)PointeeBlob->Base;
  if ((WritePointer->PointerSize < 8) &&
      (RShiftU64 (PointerValue, WritePointer->PointerSize * 8) != 0))
  {
    DEBUG ((
      DEBUG_ERROR,
      "%a: pointer value unrepresentable in \"%a\"\n",
      __FUNCTION__,
      WritePointer->PointerFile
      ));
    return EFI_PROTOCOL_ERROR;
  }

  //
  // If S3 is enabled, we have to capture the below fw_cfg actions in condensed
  // form, to be replayed during S3 resume.
  //
  if (S3Context != NULL) {
    EFI_STATUS  SaveStatus;

    SaveStatus = SaveCondensedWritePointerToS3Context (
                   S3Context,
                   (UINT16)PointerItem,
                   WritePointer->PointerSize,
                   WritePointer->PointerOffset,
                   PointerValue
                   );
    if (EFI_ERROR (SaveStatus)) {
      return SaveStatus;
    }
  }

  QemuFwCfgSelectItem (PointerItem);
  QemuFwCfgSkipBytes (WritePointer->PointerOffset);
  QemuFwCfgWriteBytes (WritePointer->PointerSize, &PointerValue);

  //
  // Because QEMU has now learned PointeeBlob->Base, we must mark PointeeBlob
  // as unreleasable, for the case when the whole linker/loader script is
  // handled successfully.
  //
  PointeeBlob->HostsOnlyTableData = FALSE;

  DEBUG ((
    DEBUG_VERBOSE,
    "%a: PointerFile=\"%a\" PointeeFile=\"%a\" "
    "PointerOffset=0x%x PointeeOffset=0x%x PointerSize=%d\n",
    __FUNCTION__,
    WritePointer->PointerFile,
    WritePointer->PointeeFile,
    WritePointer->PointerOffset,
    WritePointer->PointeeOffset,
    WritePointer->PointerSize
    ));
  return EFI_SUCCESS;
}

/**
  Undo a QEMU_LOADER_WRITE_POINTER command.

  This function revokes (zeroes out) a guest memory reference communicated to
  QEMU earlier. The caller is responsible for invoking this function only on
  such QEMU_LOADER_WRITE_POINTER commands that have been successfully processed
  by ProcessCmdWritePointer().

  @param[in] WritePointer  The QEMU_LOADER_WRITE_POINTER command to undo.
**/
STATIC
VOID
UndoCmdWritePointer (
  IN CONST QEMU_LOADER_WRITE_POINTER  *WritePointer
  )
{
  RETURN_STATUS         Status;
  FIRMWARE_CONFIG_ITEM  PointerItem;
  UINTN                 PointerItemSize;
  UINT64                PointerValue;

  Status = QemuFwCfgFindFile (
             (CONST CHAR8 *)WritePointer->PointerFile,
             &PointerItem,
             &PointerItemSize
             );
  ASSERT_RETURN_ERROR (Status);

  PointerValue = 0;
  QemuFwCfgSelectItem (PointerItem);
  QemuFwCfgSkipBytes (WritePointer->PointerOffset);
  QemuFwCfgWriteBytes (WritePointer->PointerSize, &PointerValue);

  DEBUG ((
    DEBUG_VERBOSE,
    "%a: PointerFile=\"%a\" PointerOffset=0x%x PointerSize=%d\n",
    __FUNCTION__,
    WritePointer->PointerFile,
    WritePointer->PointerOffset,
    WritePointer->PointerSize
    ));
}

//
// We'll be saving the keys of installed tables so that we can roll them back
// in case of failure. 128 tables should be enough for anyone (TM).
//
#define INSTALLED_TABLES_MAX  128

/**
  Process a QEMU_LOADER_ADD_POINTER command in order to see if its target byte
  array is an ACPI table, and if so, install it.

  This function assumes that the entire QEMU linker/loader command file has
  been processed successfully in a prior first pass.

  @param[in] AddPointer        The QEMU_LOADER_ADD_POINTER command to process.

  @param[in] Tracker           The ORDERED_COLLECTION tracking the BLOB user
                               structures.

  @param[in] AcpiProtocol      The ACPI table protocol used to install tables.

  @param[in,out] InstalledKey  On input, an array of INSTALLED_TABLES_MAX UINTN
                               elements, allocated by the caller. On output,
                               the function will have stored (appended) the
                               AcpiProtocol-internal key of the ACPI table that
                               the function has installed, if the AddPointer
                               command identified an ACPI table that is
                               different from RSDT and XSDT.

  @param[in,out] NumInstalled  On input, the number of entries already used in
                               InstalledKey; it must be in [0,
                               INSTALLED_TABLES_MAX] inclusive. On output, the
                               parameter is incremented if the AddPointer
                               command identified an ACPI table that is
                               different from RSDT and XSDT.

  @param[in,out] SeenPointers  The ORDERED_COLLECTION tracking the absolute
                               target addresses that have been pointed-to by
                               QEMU_LOADER_ADD_POINTER commands thus far. If a
                               target address is encountered for the first
                               time, and it identifies an ACPI table that is
                               different from RDST and XSDT, the table is
                               installed. If a target address is seen for the
                               second or later times, it is skipped without
                               taking any action.

  @retval EFI_INVALID_PARAMETER  NumInstalled was outside the allowed range on
                                 input.

  @retval EFI_OUT_OF_RESOURCES   The AddPointer command identified an ACPI
                                 table different from RSDT and XSDT, but there
                                 was no more room in InstalledKey.

  @retval EFI_SUCCESS            AddPointer has been processed. Either its
                                 absolute target address has been encountered
                                 before, or an ACPI table different from RSDT
                                 and XSDT has been installed (reflected by
                                 InstalledKey and NumInstalled), or RSDT or
                                 XSDT has been identified but not installed, or
                                 the fw_cfg blob pointed-into by AddPointer has
                                 been marked as hosting something else than
                                 just direct ACPI table contents.

  @return                        Error codes returned by
                                 AcpiProtocol->InstallAcpiTable().
**/
STATIC
EFI_STATUS
EFIAPI
Process2ndPassCmdAddPointer (
  IN     CONST QEMU_LOADER_ADD_POINTER  *AddPointer,
  IN     CONST ORDERED_COLLECTION       *Tracker,
  IN     EFI_ACPI_TABLE_PROTOCOL        *AcpiProtocol,
  IN OUT UINTN                          InstalledKey[INSTALLED_TABLES_MAX],
  IN OUT INT32                          *NumInstalled,
  IN OUT ORDERED_COLLECTION             *SeenPointers
  )
{
  CONST ORDERED_COLLECTION_ENTRY                      *TrackerEntry;
  CONST ORDERED_COLLECTION_ENTRY                      *TrackerEntry2;
  ORDERED_COLLECTION_ENTRY                            *SeenPointerEntry;
  CONST BLOB                                          *Blob;
  BLOB                                                *Blob2;
  CONST UINT8                                         *PointerField;
  UINT64                                              PointerValue;
  UINTN                                               Blob2Remaining;
  UINTN                                               TableSize;
  CONST EFI_ACPI_1_0_FIRMWARE_ACPI_CONTROL_STRUCTURE  *Facs;
  CONST EFI_ACPI_DESCRIPTION_HEADER                   *Header;
  EFI_STATUS                                          Status;

  if ((*NumInstalled < 0) || (*NumInstalled > INSTALLED_TABLES_MAX)) {
    return EFI_INVALID_PARAMETER;
  }

  TrackerEntry  = OrderedCollectionFind (Tracker, AddPointer->PointerFile);
  TrackerEntry2 = OrderedCollectionFind (Tracker, AddPointer->PointeeFile);
  Blob          = OrderedCollectionUserStruct (TrackerEntry);
  Blob2         = OrderedCollectionUserStruct (TrackerEntry2);
  PointerField  = Blob->Base + AddPointer->PointerOffset;
  PointerValue  = 0;
  CopyMem (&PointerValue, PointerField, AddPointer->PointerSize);

  //
  // We assert that PointerValue falls inside Blob2's contents. This is ensured
  // by the Blob2->Size check and later checks in ProcessCmdAddPointer().
  //
  Blob2Remaining = (UINTN)Blob2->Base;
  ASSERT (PointerValue >= Blob2Remaining);
  Blob2Remaining += Blob2->Size;
  ASSERT (PointerValue < Blob2Remaining);

  Status = OrderedCollectionInsert (
             SeenPointers,
             &SeenPointerEntry, // for reverting insertion in error case
             (VOID *)(UINTN)PointerValue
             );
  if (EFI_ERROR (Status)) {
    if (Status == RETURN_ALREADY_STARTED) {
      //
      // Already seen this pointer, don't try to process it again.
      //
      DEBUG ((
        DEBUG_VERBOSE,
        "%a: PointerValue=0x%Lx already processed, skipping.\n",
        __FUNCTION__,
        PointerValue
        ));
      Status = EFI_SUCCESS;
    }

    return Status;
  }

  Blob2Remaining -= (UINTN)PointerValue;
  DEBUG ((
    DEBUG_VERBOSE,
    "%a: checking for ACPI header in \"%a\" at 0x%Lx "
    "(remaining: 0x%Lx): ",
    __FUNCTION__,
    AddPointer->PointeeFile,
    PointerValue,
    (UINT64)Blob2Remaining
    ));

  TableSize = 0;

  //
  // To make our job simple, the FACS has a custom header. Sigh.
  //
  if (sizeof *Facs <= Blob2Remaining) {
    Facs = (EFI_ACPI_1_0_FIRMWARE_ACPI_CONTROL_STRUCTURE *)(UINTN)PointerValue;

    if ((Facs->Length >= sizeof *Facs) &&
        (Facs->Length <= Blob2Remaining) &&
        (Facs->Signature ==
         EFI_ACPI_1_0_FIRMWARE_ACPI_CONTROL_STRUCTURE_SIGNATURE))
    {
      DEBUG ((
        DEBUG_VERBOSE,
        "found \"%-4.4a\" size 0x%x\n",
        (CONST CHAR8 *)&Facs->Signature,
        Facs->Length
        ));
      TableSize = Facs->Length;
    }
  }

  //
  // check for the uniform tables
  //
  if ((TableSize == 0) && (sizeof *Header <= Blob2Remaining)) {
    Header = (EFI_ACPI_DESCRIPTION_HEADER *)(UINTN)PointerValue;

    if ((Header->Length >= sizeof *Header) &&
        (Header->Length <= Blob2Remaining) &&
        (CalculateSum8 ((CONST UINT8 *)Header, Header->Length) == 0))
    {
      //
      // This looks very much like an ACPI table from QEMU:
      // - Length field consistent with both ACPI and containing blob size
      // - checksum is correct
      //
      DEBUG ((
        DEBUG_VERBOSE,
        "found \"%-4.4a\" size 0x%x\n",
        (CONST CHAR8 *)&Header->Signature,
        Header->Length
        ));
      TableSize = Header->Length;

      //
      // Skip RSDT and XSDT because those are handled by
      // EFI_ACPI_TABLE_PROTOCOL automatically.
      if ((Header->Signature ==
           EFI_ACPI_1_0_ROOT_SYSTEM_DESCRIPTION_TABLE_SIGNATURE) ||
          (Header->Signature ==
           EFI_ACPI_2_0_EXTENDED_SYSTEM_DESCRIPTION_TABLE_SIGNATURE))
      {
        return EFI_SUCCESS;
      }
    }
  }

  if (TableSize == 0) {
    DEBUG ((DEBUG_VERBOSE, "not found; marking fw_cfg blob as opaque\n"));
    Blob2->HostsOnlyTableData = FALSE;
    return EFI_SUCCESS;
  }

  if (*NumInstalled == INSTALLED_TABLES_MAX) {
    DEBUG ((
      DEBUG_ERROR,
      "%a: can't install more than %d tables\n",
      __FUNCTION__,
      INSTALLED_TABLES_MAX
      ));
    Status = EFI_OUT_OF_RESOURCES;
    goto RollbackSeenPointer;
  }

  Status = AcpiProtocol->InstallAcpiTable (
                           AcpiProtocol,
                           (VOID *)(UINTN)PointerValue,
                           TableSize,
                           &InstalledKey[*NumInstalled]
                           );
  if (EFI_ERROR (Status)) {
    DEBUG ((
      DEBUG_ERROR,
      "%a: InstallAcpiTable(): %r\n",
      __FUNCTION__,
      Status
      ));
    goto RollbackSeenPointer;
  }

  ++*NumInstalled;
  return EFI_SUCCESS;

RollbackSeenPointer:
  OrderedCollectionDelete (SeenPointers, SeenPointerEntry, NULL);
  return Status;
}

/**
  Process a QEMU_LOADER_CMD_GCE_DUMP_BYTES command (GCE extension).

  Hex-dumps Length bytes starting at Offset in the blob named by DumpBytes->File
  to the debug log, eight bytes per line. This is a diagnostic aid only; it
  modifies nothing. A malformed file name, a reference to an unknown blob or a
  range that falls outside the blob is an error.

  @param[in] DumpBytes  The command to process.
  @param[in] Tracker    The ordered collection of blobs under processing.

  @retval EFI_SUCCESS         The command was processed.
  @retval EFI_PROTOCOL_ERROR  The command was malformed.
**/
STATIC
EFI_STATUS
ProcessCmdDumpBytes (
  IN CONST GCE_LOADER_DUMP_BYTES  *DumpBytes,
  IN CONST ORDERED_COLLECTION     *Tracker
  )
{
  ORDERED_COLLECTION_ENTRY  *TrackerEntry;
  BLOB                      *Blob;
  CHAR8                     Signature[5];
  UINT8                     *Data;
  INT32                     Index;
  INT32                     End;

  if (DumpBytes->File[QEMU_LOADER_FNAME_SIZE - 1] != '\0') {
    DEBUG ((DEBUG_ERROR, "%a: malformed file name\n", __FUNCTION__));
    return EFI_PROTOCOL_ERROR;
  }

  TrackerEntry = OrderedCollectionFind (Tracker, DumpBytes->File);
  if (TrackerEntry == NULL) {
    DEBUG ((
      DEBUG_ERROR,
      "%a: invalid blob reference \"%a\"\n",
      __FUNCTION__,
      DumpBytes->File
      ));
    return EFI_PROTOCOL_ERROR;
  }

  Blob = OrderedCollectionUserStruct (TrackerEntry);

  if ((DumpBytes->Length > Blob->Size) ||
      (Blob->Size - DumpBytes->Length < DumpBytes->Offset))
  {
    DEBUG ((
      DEBUG_ERROR,
      "%a: invalid checksum range in \"%a\"\n",
      __FUNCTION__,
      DumpBytes->File
      ));
    return EFI_PROTOCOL_ERROR;
  }

  CopyMem (Signature, Blob->Base + DumpBytes->Offset, sizeof (UINT32));
  Signature[sizeof (UINT32)] = '\0';

  DEBUG ((DEBUG_INFO, "ACPI: Dumping %a\n", Signature));
  DEBUG ((DEBUG_INFO, "Begin Dump Bytes\n"));
  Data  = Blob->Base;
  Index = DumpBytes->Offset;
  End   = DumpBytes->Offset + DumpBytes->Length;
  for ( ; Index < End - 7; Index += 8) {
    DEBUG ((
      DEBUG_INFO,
      "0x%02x, 0x%02x, 0x%02x, 0x%02x, 0x%02x, 0x%02x, 0x%02x, 0x%02x,\n",
      Data[Index],
      Data[Index + 1],
      Data[Index + 2],
      Data[Index + 3],
      Data[Index + 4],
      Data[Index + 5],
      Data[Index + 6],
      Data[Index + 7]
      ));
  }

  if (Index < End) {
    DEBUG ((
      DEBUG_INFO,
      &"0x%02x, 0x%02x, 0x%02x, 0x%02x, 0x%02x, 0x%02x, 0x%02x, 0x%02x,\n"[(8 - (End - Index)) * 8],
      Data[Index],
      Data[Index + 1],
      Data[Index + 2],
      Data[Index + 3],
      Data[Index + 4],
      Data[Index + 5],
      Data[Index + 6],
      Data[Index + 7]
      ));
  }

  DEBUG ((DEBUG_INFO, "End Dump Bytes\n"));
  return EFI_SUCCESS;
}

/**
  Populate the PCI _CRS firmware data (GCE).

  Fills the 32-bit and 64-bit MMIO window fields from the platform PCDs (the
  64-bit window only when PcdPciMmio64Base is set and PcdPciMmio64GoogFlag is
  TRUE, i.e. the host-bridge driver made a 64-bit allocation), then zeroes the
  whitelist and, if the fw_cfg file "etc/pci-crs-whitelist" is present and
  well-formed (a multiple of 8 bytes, at most PCI_CRS_WHITELIST_MAX_ENTRIES
  {UINT32 base, UINT32 length} pairs), converts each pair into an inclusive
  {Base, End} entry. Malformed or absent input leaves the whitelist zeroed.

  @param[out]  Data  The firmware data structure to populate.
**/
STATIC
VOID
EFIAPI
PopulatePciCrsFirmwareData (
  OUT PCI_CRS_FIRMWARE_DATA  *Data
  )
{
  UINT64                Mmio32Base;
  UINT64                Mmio32Size;
  UINT64                Mmio32End;
  UINT64                Mmio32Length;
  UINT64                Mmio64Base;
  UINT64                Mmio64Size;
  BOOLEAN               Mmio64AllocationMade;
  RETURN_STATUS         Status;
  FIRMWARE_CONFIG_ITEM  FwCfgItem;
  UINTN                 FwCfgSize;
  INT32                 NumEntries;
  INT32                 Index;
  UINT32                Entries[PCI_CRS_WHITELIST_MAX_ENTRIES * 2];

  Mmio32Base              = PcdGet64 (PcdPciMmio32Base);
  Mmio32Size              = PcdGet64 (PcdPciMmio32Size);
  Mmio32End               = (Mmio32Base != 0) ? (Mmio32Base + Mmio32Size - 1) : 0;
  Mmio32Length            = (Mmio32Base != 0) ? Mmio32Size : 0;
  Data->PciWindow32Base   = Mmio32Base;
  Data->PciWindow32End    = Mmio32End;
  Data->PciWindow32Length = Mmio32Length;

  Mmio64Base           = PcdGet64 (PcdPciMmio64Base);
  Mmio64AllocationMade = PcdGetBool (PcdPciMmio64GoogFlag);
  DEBUG ((DEBUG_INFO, "ACPI Pci64BitAllocationMade %d\n", Mmio64AllocationMade));

  if (Mmio64AllocationMade && (Mmio64Base != 0)) {
    Mmio64Size              = PcdGet64 (PcdPciMmio64Size);
    Data->PciWindow64Base   = Mmio64Base;
    Data->PciWindow64End    = Mmio64Base + Mmio64Size - 1;
    Data->PciWindow64Length = Mmio64Size;
  } else {
    Data->PciWindow64Base   = 0;
    Data->PciWindow64End    = 0;
    Data->PciWindow64Length = 0;
  }

  DEBUG ((
    DEBUG_INFO,
    "ACPI PciWindow32: Base=0x%08lx End=0x%08lx Length=0x%08lx\n",
    Data->PciWindow32Base,
    Data->PciWindow32End,
    Data->PciWindow32Length
    ));
  DEBUG ((
    DEBUG_INFO,
    "ACPI PciWindow64: Base=0x%08lx End=0x%08lx Length=0x%08lx\n",
    Data->PciWindow64Base,
    Data->PciWindow64End,
    Data->PciWindow64Length
    ));

  ZeroMem (Data->PciWhitelist, sizeof (Data->PciWhitelist));

  Status = QemuFwCfgFindFile ("etc/pci-crs-whitelist", &FwCfgItem, &FwCfgSize);
  if (!RETURN_ERROR (Status)) {
    DEBUG ((DEBUG_INFO, "%a: etc/pci-crs-whitelist provided, populating PCI CRS data.\n", __FUNCTION__));

    if ((FwCfgSize % sizeof (UINT64)) == 0) {
      NumEntries = (INT32)(FwCfgSize / sizeof (UINT64));

      if (NumEntries > PCI_CRS_WHITELIST_MAX_ENTRIES) {
        DEBUG ((
          DEBUG_ERROR,
          " %a: \"etc/pci-crs-whitelist\" has invalid number of entries: 0x%x, max entries: 0x%x, defaulting to ignore etc/pci-crs-whitelist behavior.\n",
          __FUNCTION__,
          NumEntries,
          PCI_CRS_WHITELIST_MAX_ENTRIES
          ));
      } else {
        QemuFwCfgSelectItem (FwCfgItem);
        QemuFwCfgReadBytes (FwCfgSize, Entries);

        for (Index = 0; Index < NumEntries; Index++) {
          UINT32  Base;
          UINT32  Length;

          Base   = Entries[Index * 2];
          Length = Entries[Index * 2 + 1];

          Data->PciWhitelist[Index].Base = Base;
          Data->PciWhitelist[Index].End  = Base + Length - 1;
        }
      }
    } else {
      DEBUG ((
        DEBUG_ERROR,
        " %a: \"etc/pci-crs-whitelist\" has invalid size 0x%Lx, defaulting to ignore etc/pci-crs-whitelist behavior.\n",
        __FUNCTION__,
        (UINT64)FwCfgSize
        ));
    }
  } else {
    DEBUG ((DEBUG_INFO, "%a: etc/pci-crs-whitelist not provided by QEMU.\n", __FUNCTION__));
  }

  for (Index = 0; Index < PCI_CRS_WHITELIST_MAX_ENTRIES; Index++) {
    DEBUG ((
      DEBUG_INFO,
      "ACPI PciWhitelist %d: Base=0x%08x End=0x%08x\n",
      Index,
      Data->PciWhitelist[Index].Base,
      Data->PciWhitelist[Index].End
      ));
  }
}

/**
  Process a QEMU_LOADER_CMD_GCE_ADD_PCI_HOLES command (GCE extension).

  Patches the firmware's PCI MMIO window values into the blob named File, at the
  host-provided byte offsets. All target ranges are bounds-checked against the
  blob size before any write.

  @param[in] AddPciHoles  The command to process.
  @param[in] Tracker      The ordered collection of blobs under processing.

  @retval EFI_SUCCESS         The command was processed.
  @retval EFI_PROTOCOL_ERROR  The command was malformed or its offsets are out
                              of bounds.
**/
STATIC
EFI_STATUS
ProcessCmdAddPciHoles (
  IN CONST GCE_LOADER_ADD_PCI_HOLES  *AddPciHoles,
  IN CONST ORDERED_COLLECTION        *Tracker
  )
{
  ORDERED_COLLECTION_ENTRY  *TrackerEntry;
  BLOB                      *Blob;
  PCI_CRS_FIRMWARE_DATA     Data;

  if (AddPciHoles->File[QEMU_LOADER_FNAME_SIZE - 1] != '\0') {
    DEBUG ((DEBUG_ERROR, "%a: malformed file name\n", __FUNCTION__));
    return EFI_PROTOCOL_ERROR;
  }

  TrackerEntry = OrderedCollectionFind (Tracker, AddPciHoles->File);
  if (TrackerEntry == NULL) {
    DEBUG ((
      DEBUG_ERROR,
      "%a: invalid blob reference \"%a\"\n",
      __FUNCTION__,
      AddPciHoles->File
      ));
    return EFI_PROTOCOL_ERROR;
  }

  Blob = OrderedCollectionUserStruct (TrackerEntry);

  if ((Blob->Size < AddPciHoles->Window32BaseOffset) ||
      (Blob->Size - sizeof (UINT32) < AddPciHoles->Window32BaseOffset) ||
      (Blob->Size < AddPciHoles->Window32EndOffset) ||
      (Blob->Size - sizeof (UINT32) < AddPciHoles->Window32EndOffset) ||
      (Blob->Size < AddPciHoles->Window64PresentOffset) ||
      (Blob->Size - sizeof (UINT8) < AddPciHoles->Window64PresentOffset) ||
      (Blob->Size < AddPciHoles->Window64BaseOffset) ||
      (Blob->Size - sizeof (UINT64) < AddPciHoles->Window64BaseOffset) ||
      (Blob->Size < AddPciHoles->Window64EndOffset) ||
      (Blob->Size - sizeof (UINT64) < AddPciHoles->Window64EndOffset) ||
      (Blob->Size < 0x21) ||
      (Blob->Size < AddPciHoles->Window64LengthOffset) ||
      (Blob->Size - sizeof (UINT64) < AddPciHoles->Window64LengthOffset))
  {
    DEBUG ((DEBUG_ERROR, "%a: invalid offsets in \"%a\"\n", __FUNCTION__, AddPciHoles->File));
    return EFI_PROTOCOL_ERROR;
  }

  PopulatePciCrsFirmwareData (&Data);

  *(UINT32 *)(Blob->Base + AddPciHoles->Window32BaseOffset) = (UINT32)Data.PciWindow32Base;
  *(UINT32 *)(Blob->Base + AddPciHoles->Window32EndOffset)  = (UINT32)Data.PciWindow32End;

  if (Data.PciWindow64Base == 0) {
    Blob->Base[AddPciHoles->Window64PresentOffset] = 0;
  } else {
    Blob->Base[AddPciHoles->Window64PresentOffset] = 1;
    *(UINT64 *)(Blob->Base + AddPciHoles->Window64BaseOffset)   = Data.PciWindow64Base;
    *(UINT64 *)(Blob->Base + AddPciHoles->Window64EndOffset)    = Data.PciWindow64End;
    *(UINT64 *)(Blob->Base + AddPciHoles->Window64LengthOffset) = Data.PciWindow64Length;
  }

  return EFI_SUCCESS;
}

EFI_STATUS
GetRootBridgeConfiguration (
  IN  EFI_HANDLE                       Handle,
  OUT EFI_PCI_ROOT_BRIDGE_IO_PROTOCOL  **RootBridgeIo,
  OUT VOID                             **Descriptors
  )
{
  EFI_STATUS  Status;

  Status = gBS->HandleProtocol (
                  Handle,
                  &gEfiPciRootBridgeIoProtocolGuid,
                  (VOID **)RootBridgeIo
                  );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  return (*RootBridgeIo)->Configuration (*RootBridgeIo, Descriptors);
}

/**
  Collect per-PCI-root-bridge window information (GCE).

  Enumerates the EFI_PCI_ROOT_BRIDGE_IO_PROTOCOL instances and, from each root
  bridge's Configuration() address-space descriptors, records the I/O (16-bit),
  32-bit MMIO and 64-bit MMIO window base/end (inclusive) and the bus number.
  The returned array (caller frees with FreePool) is used by the AddPciRoot
  stage commands.

  @param[out]  Count  Number of entries returned.

  @return  Allocated array of GCE_PCI_BUS_INFO, or NULL on failure.
**/
EFI_STATUS
EFIAPI
ParseBridgeDescriptor (
  IN  CONST EFI_ACPI_ADDRESS_SPACE_DESCRIPTOR  *Descriptor,
  OUT GCE_PCI_BUS_INFO                         *Bus
  )
{
  switch (Descriptor->ResType) {
    case ACPI_ADDRESS_SPACE_TYPE_MEM:
      if (Descriptor->AddrSpaceGranularity == 32) {
        if ((Bus->SeenFlags & GCE_PCI_FLAG_MMIO32) != 0) {
          return EFI_INVALID_PARAMETER;
        }

        Bus->SeenFlags    |= GCE_PCI_FLAG_MMIO32;
        Bus->Window32Base  = (UINT32)Descriptor->AddrRangeMin;
        Bus->Window32End   = (UINT32)Descriptor->AddrRangeMax;
      } else if (Descriptor->AddrSpaceGranularity == 64) {
        if ((Bus->SeenFlags & GCE_PCI_FLAG_MMIO64) != 0) {
          return EFI_INVALID_PARAMETER;
        }

        Bus->SeenFlags    |= GCE_PCI_FLAG_MMIO64;
        Bus->Window64Base  = Descriptor->AddrRangeMin;
        Bus->Window64End   = Descriptor->AddrRangeMax;
      } else {
        return EFI_INVALID_PARAMETER;
      }

      break;

    case ACPI_ADDRESS_SPACE_TYPE_IO:
      if ((Bus->SeenFlags & GCE_PCI_FLAG_IO) != 0) {
        return EFI_INVALID_PARAMETER;
      }

      Bus->SeenFlags    |= GCE_PCI_FLAG_IO;
      Bus->Window16Base  = (UINT16)Descriptor->AddrRangeMin;
      Bus->Window16End   = (UINT16)Descriptor->AddrRangeMax;
      break;

    case ACPI_ADDRESS_SPACE_TYPE_BUS:
      if ((Bus->SeenFlags & GCE_PCI_FLAG_BUS) != 0) {
        return EFI_INVALID_PARAMETER;
      }

      Bus->SeenFlags |= GCE_PCI_FLAG_BUS;
      Bus->BusNumber  = (UINT8)Descriptor->AddrRangeMin;
      Bus->BusEnd     = (UINT8)Descriptor->AddrRangeMax;
      break;

    default:
      DEBUG ((DEBUG_ERROR, "Unregonized PCI descriptor type %x\n", (UINT32)Descriptor->ResType));

      return EFI_INVALID_PARAMETER;
  }

  return EFI_SUCCESS;
}

VOID
EFIAPI
ApplyPcdWindowOverrides (
  IN OUT GCE_PCI_BUS_INFO  *BusInfo,
  IN     UINTN             Count
  )
{
  register UINTN Index __asm__ ("r11"); // (ours) with MaxIoBase pinned, the image's index register lands
  INT32    IoIndex;
  INT32    Mmio32Index;
  INT32    Mmio64Index;
  INT32    BusIndex;
  register UINT16 MaxIoBase __asm__ ("rcx"); // (ours) color the Io running-max to the image's register
  register UINT64 MaxMmio64Base __asm__ ("r9");  // (ours) color the Mmio64 running-max to the image's register
  register UINT32 MaxMmio32Base __asm__ ("r10"); // (ours) color the Mmio32 running-max to the image's register
  UINT8    MaxBusNumber;
  UINT64   Size;
  BOOLEAN  Below4G;

  IoIndex       = -1;
  Mmio32Index   = -1;
  Mmio64Index   = -1;
  BusIndex      = -1;
  MaxIoBase     = 0;
  MaxMmio32Base = 0;
  MaxMmio64Base = 0;
  MaxBusNumber  = 0;

  for (Index = 0; Index < Count; Index++) {
    IoIndex   = (BusInfo[Index].Window16Base > MaxIoBase) ? (INT32)Index : IoIndex;
    MaxIoBase = (BusInfo[Index].Window16Base > MaxIoBase) ? BusInfo[Index].Window16Base : MaxIoBase; __asm__ ("" : "+r" (MaxIoBase)); // (ours) pin the Io running-max so it colors to the image's register (cx), freeing Index to r11

    Mmio32Index   = (BusInfo[Index].Window32Base > MaxMmio32Base) ? (INT32)Index : Mmio32Index;
    MaxMmio32Base = (BusInfo[Index].Window32Base > MaxMmio32Base) ? BusInfo[Index].Window32Base : MaxMmio32Base; __asm__ ("" : "+r" (MaxMmio32Base)); // (ours) pin Mmio32 running-max to r10

    Mmio64Index   = (BusInfo[Index].Window64Base > MaxMmio64Base) ? (INT32)Index : Mmio64Index;
    MaxMmio64Base = (BusInfo[Index].Window64Base > MaxMmio64Base) ? BusInfo[Index].Window64Base : MaxMmio64Base; __asm__ ("" : "+r" (MaxMmio64Base)); // (ours) pin Mmio64 running-max to r9

    BusIndex     = (BusInfo[Index].BusNumber >= MaxBusNumber) ? (INT32)Index : BusIndex;
    MaxBusNumber = (BusInfo[Index].BusNumber >= MaxBusNumber) ? BusInfo[Index].BusNumber : MaxBusNumber;
  }

  Size = PcdGet64 (PcdPciIoSize);
  if ((IoIndex != -1) && (Size != 0)) {
    BusInfo[IoIndex].PcdFlags    |= GCE_PCI_FLAG_IO;
    BusInfo[IoIndex].Window16End  = (UINT16)(PcdGet64 (PcdPciIoBase) + Size - 1);
  }

  Size = PcdGet64 (PcdPciMmio32Size);
  if ((Mmio32Index != -1) && (Size != 0)) {
    BusInfo[Mmio32Index].PcdFlags    |= GCE_PCI_FLAG_MMIO32;
    BusInfo[Mmio32Index].Window32End  = (UINT32)(PcdGet64 (PcdPciMmio32Base) + Size - 1);
  }
  Below4G = (Mmio64Index == -1) || ((BusInfo[Mmio64Index].Window64End >> 32) == 0);
  Size    = PcdGet64 (PcdPciMmio64Size);
  if (Below4G || (Size == 0)) {
  } else {
    BusInfo[Mmio64Index].PcdFlags    |= GCE_PCI_FLAG_MMIO64;
    BusInfo[Mmio64Index].Window64End  = PcdGet64 (PcdPciMmio64Base) + Size - 1;
  }

  if (BusIndex != -1) {
    BusInfo[BusIndex].PcdFlags |= GCE_PCI_FLAG_BUS;
  }

  DEBUG ((
    DEBUG_INFO,
    "ACPI PCI PCD Vals: PcdPciIoBase: %Lx, PcdPciIoSize: %Lx PcdPciMmio32Base: %Lx, PcdPciMmio32Size: %Lx PcdPciMmio64Base: %Lx, PcdPciMmio64Size: %Lx\n",
    PcdGet64 (PcdPciIoBase),
    PcdGet64 (PcdPciIoSize),
    PcdGet64 (PcdPciMmio32Base),
    PcdGet64 (PcdPciMmio32Size),
    PcdGet64 (PcdPciMmio64Base),
    PcdGet64 (PcdPciMmio64Size)
    ));
}

GCE_PCI_BUS_INFO *
EFIAPI
GetPciInfo (
  OUT INT32  *Count
  )
{
  EFI_STATUS                         Status;
  UINTN                              BufferSize;
  EFI_HANDLE                         *Handles;
  UINTN                              HandleCount;
  GCE_PCI_BUS_INFO                   *BusInfo;
  UINTN                              Index;
  EFI_PCI_ROOT_BRIDGE_IO_PROTOCOL    *RootBridgeIo;
  EFI_ACPI_ADDRESS_SPACE_DESCRIPTOR  *Descriptor;

  BufferSize = sizeof (EFI_HANDLE);
  Handles    = AllocateZeroPool (BufferSize);
  if (Handles == NULL) {
    *Count = 0;
    return NULL;
  }

  Status = gBS->LocateHandle (
                  ByProtocol,
                  &gEfiPciRootBridgeIoProtocolGuid,
                  NULL,
                  &BufferSize,
                  Handles
                  );
  if (Status == EFI_BUFFER_TOO_SMALL) {
    DEBUG ((DEBUG_INFO, "PCI: Buffer too small\n"));
    Handles = ReallocatePool (sizeof (EFI_HANDLE), BufferSize, Handles);
    if (Handles == NULL) {
      *Count = 0;
      return NULL;
    }

    Status = gBS->LocateHandle (
                    ByProtocol,
                    &gEfiPciRootBridgeIoProtocolGuid,
                    NULL,
                    &BufferSize,
                    Handles
                    );
  }

  HandleCount = 0;
  BusInfo     = NULL;
  if (EFI_ERROR (Status)) {
    goto Done;
  }

  HandleCount = BufferSize / sizeof (EFI_HANDLE);
  if (HandleCount == 0) {
    goto Done;
  }

  BusInfo = AllocateZeroPool (HandleCount * sizeof (GCE_PCI_BUS_INFO));
  DEBUG ((DEBUG_INFO, "PCI: Buffer handle count %x\n", HandleCount));

  for (Index = 0; Index < HandleCount; Index++) {
    DEBUG ((DEBUG_INFO, "PCI: Starting Handle %x\n", Index));

    Status = GetRootBridgeConfiguration (Handles[Index], &RootBridgeIo, (VOID **)&Descriptor);
    if (EFI_ERROR (Status)) {
      goto Fail;
    }

    while (Descriptor->Desc != ACPI_END_TAG_DESCRIPTOR) {
      DEBUG ((
        DEBUG_INFO,
        "ACPI PCI: AddrMin: %Lx, AddrMax: %Lx, AddrLen %Lx ResType: %Lx, AddrSpaceGran: %Lx\n",
        Descriptor->AddrRangeMin,
        Descriptor->AddrRangeMax,
        Descriptor->AddrLen,
        (UINT64)Descriptor->ResType,
        Descriptor->AddrSpaceGranularity
        ));

      Status = ParseBridgeDescriptor (Descriptor, &BusInfo[Index]);
      if (EFI_ERROR (Status)) {
        goto Fail;
      }

      Descriptor = (EFI_ACPI_ADDRESS_SPACE_DESCRIPTOR *)
                   ((UINT8 *)Descriptor + sizeof (EFI_ACPI_ADDRESS_SPACE_DESCRIPTOR));
    }
  }

  ApplyPcdWindowOverrides (BusInfo, HandleCount);
  goto Done;

Fail:
  HandleCount = 0;
  if (BusInfo != NULL) {
    FreePool (BusInfo);
  }

Done:
  *Count = (INT32)HandleCount;
  FreePool (Handles);
  return BusInfo;
}

/**
  Find the GCE_PCI_BUS_INFO for a given bus number.

  @param[in] BusInfo    The array returned by GetPciInfo.
  @param[in] Count      The number of entries in BusInfo.
  @param[in] BusNumber  The PCI bus number to find.

  @return  Pointer to the matching entry, or NULL.
**/
STATIC
GCE_PCI_BUS_INFO *
EFIAPI
FindPciBusInfo (
  IN UINT16            BusNumber,
  IN GCE_PCI_BUS_INFO  *BusInfo,
  IN INT32             Count
  )
{
  INT32  Index;

  for (Index = 0; Index < Count; Index++) {
    if (BusInfo[Index].BusNumber == BusNumber) {
      return &BusInfo[Index];
    }
  }

  return NULL;
}

/**
  Clamp the host PCI _CRS allowlist to a bridge's 32-bit window (GCE).

  Each entry is intersected with the bridge's inclusive 32-bit window
  [Limit->Window32Base, Limit->Window32End]: the base is raised to the window
  base, the end is lowered to the window end, and an entry left empty
  (base >= end) is zeroed (base and end). Mirrors the image's "Filtered
  whitelist" pass. Name/comment ours.

  @param[in,out] Whitelist  The PCI_CRS_WHITELIST_MAX_ENTRIES-entry allowlist.
  @param[in]     Limit      The bridge record whose 32-bit window is the limit.
**/
STATIC
VOID
FilterPciCrsWhitelist (
  IN OUT PCI_CRS_WHITELIST_ENTRY  *Whitelist,
  IN     CONST GCE_PCI_BUS_INFO   *Limit
  )
{
  UINTN   Index;
  UINT32  Base;
  UINT32  End;

  for (Index = 0; Index < PCI_CRS_WHITELIST_MAX_ENTRIES; Index++) {
    Base = Whitelist[Index].Base;
    if (Limit->Window32Base > Base) {
      Base = Limit->Window32Base;
    }

    Whitelist[Index].Base = Base;

    End = Whitelist[Index].End;
    if (Limit->Window32End < End) {
      End = Limit->Window32End;
    }

    Whitelist[Index].End = End;

    if (Base >= End) {
      Whitelist[Index].Base = 0;
      Whitelist[Index].End  = 0;
    }

    DEBUG ((DEBUG_INFO, "Filtered whitelist %x, %x\n", Whitelist[Index].Base, Whitelist[Index].End));
  }
}

/**
  Process a QEMU_LOADER_CMD_GCE_ADD_PCI_ROOT_STAGE1 command (GCE extension).

  For the PCI root bridge identified by BusIndex, patch that bus's 16/32/64-bit
  window base/end values and the first GCE_PCI_ROOT_STAGE1_ALLOWLIST_COUNT CRS
  allowlist entries into the named blob at the host-provided offsets. Only the
  32/64-bit window offsets are checked against the blob size.
**/
STATIC
EFI_STATUS
ProcessCmdAddPciRootStage1 (
  IN CONST GCE_LOADER_ADD_PCI_ROOT_STAGE1  *Cmd,
  IN CONST ORDERED_COLLECTION              *Tracker,
  IN GCE_PCI_BUS_INFO                      *BusInfo,
  IN INT32                                 BusCount
  )
{
  ORDERED_COLLECTION_ENTRY  *TrackerEntry;
  BLOB                      *Blob;
  GCE_PCI_BUS_INFO          *Bus;
  PCI_CRS_FIRMWARE_DATA     Data;
  UINT64                    Length;
  UINTN                     Index;

  if (Cmd->File[QEMU_LOADER_FNAME_SIZE - 1] != '\0') {
    DEBUG ((DEBUG_ERROR, "%a: malformed file name\n", __FUNCTION__));
    return EFI_PROTOCOL_ERROR;
  }

  TrackerEntry = OrderedCollectionFind (Tracker, Cmd->File);
  if (TrackerEntry == NULL) {
    DEBUG ((DEBUG_ERROR, "%a: invalid blob reference \"%a\"\n", __FUNCTION__, Cmd->File));
    return EFI_PROTOCOL_ERROR;
  }

  Blob = OrderedCollectionUserStruct (TrackerEntry);

  Bus = FindPciBusInfo (Cmd->BusIndex, BusInfo, BusCount);
  if (Bus == NULL) {
    DEBUG ((DEBUG_ERROR, "Unable to find bus %d\n", Cmd->BusIndex));
    return EFI_PROTOCOL_ERROR;
  }

  if ((Bus->StageFlags & GCE_PCI_STAGE1_DONE) != 0) {
    DEBUG ((DEBUG_ERROR, "Duplicate stage 1 for bus %d\n", Cmd->BusIndex));
    return EFI_PROTOCOL_ERROR;
  }

  if ((Blob->Size < Cmd->Window32BaseOffset) ||
      (Blob->Size - sizeof (UINT32) < Cmd->Window32BaseOffset) ||
      (Blob->Size < Cmd->Window32EndOffset) ||
      (Blob->Size - sizeof (UINT32) < Cmd->Window32EndOffset) ||
      (Blob->Size < Cmd->Window64PresentOffset) ||
      (Blob->Size - sizeof (UINT8) < Cmd->Window64PresentOffset) ||
      (Blob->Size < Cmd->Window64BaseOffset) ||
      (Blob->Size - sizeof (UINT64) < Cmd->Window64BaseOffset) ||
      (Blob->Size < Cmd->Window64EndOffset) ||
      (Blob->Size - sizeof (UINT64) < Cmd->Window64EndOffset) ||
      (Blob->Size < 0x21) ||
      (Blob->Size < Cmd->Window64LengthOffset) ||
      (Blob->Size - sizeof (UINT64) < Cmd->Window64LengthOffset))
  {
    DEBUG ((DEBUG_ERROR, "%a: invalid offsets in \"%a\"\n", __FUNCTION__, Cmd->File));
    return EFI_PROTOCOL_ERROR;
  }

  DEBUG ((
    DEBUG_INFO,
    "Writing DSDT for bus %x. PciBase16: %x, PciEnd16: %x PciBase32: %x, PciEnd32: %x PciBase64: %Lx, PciEnd64: %Lx\n",
    Cmd->BusIndex,
    Bus->Window16Base,
    Bus->Window16End,
    Bus->Window32Base,
    Bus->Window32End,
    Bus->Window64Base,
    Bus->Window64End
    ));

  CopyMem (Blob->Base + Cmd->Window16BaseOffset, &Bus->Window16Base, sizeof (UINT16));
  CopyMem (Blob->Base + Cmd->Window16EndOffset, &Bus->Window16End, sizeof (UINT16));
  CopyMem (Blob->Base + Cmd->Window32BaseOffset, &Bus->Window32Base, sizeof (UINT32));
  CopyMem (Blob->Base + Cmd->Window32EndOffset, &Bus->Window32End, sizeof (UINT32));

  if (Bus->Window64Base == 0) {
    Blob->Base[Cmd->Window64PresentOffset] = 0;
  } else {
    Blob->Base[Cmd->Window64PresentOffset] = 1;
    CopyMem (Blob->Base + Cmd->Window64BaseOffset, &Bus->Window64Base, sizeof (UINT64));
    CopyMem (Blob->Base + Cmd->Window64EndOffset, &Bus->Window64End, sizeof (UINT64));
    Length = Bus->Window64End - Bus->Window64Base + 1;
    CopyMem (Blob->Base + Cmd->Window64LengthOffset, &Length, sizeof (UINT64));
  }

  PopulatePciCrsFirmwareData (&Data);
  FilterPciCrsWhitelist (Data.PciWhitelist, Bus);

  for (Index = 0; Index < GCE_PCI_ROOT_STAGE1_ALLOWLIST_COUNT; Index++) {
    CopyMem (Blob->Base + Cmd->AllowlistOffsets[Index].StartOffset, &Data.PciWhitelist[Index].Base, sizeof (UINT32));
    CopyMem (Blob->Base + Cmd->AllowlistOffsets[Index].EndOffset, &Data.PciWhitelist[Index].End, sizeof (UINT32));
  }

  Bus->StageFlags |= GCE_PCI_STAGE1_DONE;
  return EFI_SUCCESS;
}

/**
  Process a QEMU_LOADER_CMD_GCE_ADD_PCI_ROOT_STAGE2 command (GCE extension).

  Patch the remaining CRS allowlist entries (those after the ones handled by
  stage 1) for bus BusIndex into the named blob.
**/
STATIC
EFI_STATUS
ProcessCmdAddPciRootStage2 (
  IN CONST GCE_LOADER_ADD_PCI_ROOT_STAGE2  *Cmd,
  IN CONST ORDERED_COLLECTION              *Tracker,
  IN GCE_PCI_BUS_INFO                      *BusInfo,
  IN INT32                                 BusCount
  )
{
  ORDERED_COLLECTION_ENTRY  *TrackerEntry;
  BLOB                      *Blob;
  GCE_PCI_BUS_INFO          *Bus;
  PCI_CRS_FIRMWARE_DATA     Data;
  UINTN                     Index;

  if (Cmd->File[QEMU_LOADER_FNAME_SIZE - 1] != '\0') {
    DEBUG ((DEBUG_ERROR, "%a: malformed file name\n", __FUNCTION__));
    return EFI_PROTOCOL_ERROR;
  }

  TrackerEntry = OrderedCollectionFind (Tracker, Cmd->File);
  if (TrackerEntry == NULL) {
    DEBUG ((DEBUG_ERROR, "%a: invalid blob reference \"%a\"\n", __FUNCTION__, Cmd->File));
    return EFI_PROTOCOL_ERROR;
  }

  Blob = OrderedCollectionUserStruct (TrackerEntry);

  Bus = FindPciBusInfo (Cmd->BusIndex, BusInfo, BusCount);
  if (Bus == NULL) {
    DEBUG ((DEBUG_ERROR, "Unable to find bus %d\n", Cmd->BusIndex));
    return EFI_PROTOCOL_ERROR;
  }

  if ((Bus->StageFlags & GCE_PCI_STAGE2_DONE) != 0) {
    DEBUG ((DEBUG_ERROR, "Duplicate stage 2 for bus %d\n", Cmd->BusIndex));
    return EFI_PROTOCOL_ERROR;
  }

  PopulatePciCrsFirmwareData (&Data);
  FilterPciCrsWhitelist (Data.PciWhitelist, Bus);

  for (Index = 0; Index < GCE_PCI_ROOT_STAGE2_ALLOWLIST_COUNT; Index++) {
    CopyMem (
      Blob->Base + Cmd->AllowlistOffsets[Index].StartOffset,
      &Data.PciWhitelist[GCE_PCI_ROOT_STAGE1_ALLOWLIST_COUNT + Index].Base,
      sizeof (UINT32)
      );
    CopyMem (
      Blob->Base + Cmd->AllowlistOffsets[Index].EndOffset,
      &Data.PciWhitelist[GCE_PCI_ROOT_STAGE1_ALLOWLIST_COUNT + Index].End,
      sizeof (UINT32)
      );
  }

  Bus->StageFlags |= GCE_PCI_STAGE2_DONE;
  return EFI_SUCCESS;
}

/**
  Download, process, and install ACPI table data from the QEMU loader
  interface.

  @param[in] AcpiProtocol  The ACPI table protocol used to install tables.

  @retval  EFI_UNSUPPORTED       Firmware configuration is unavailable, or QEMU
                                 loader command with unsupported parameters
                                 has been found.

  @retval  EFI_NOT_FOUND         The host doesn't export the required fw_cfg
                                 files.

  @retval  EFI_OUT_OF_RESOURCES  Memory allocation failed, or more than
                                 INSTALLED_TABLES_MAX tables found.

  @retval  EFI_PROTOCOL_ERROR    Found invalid fw_cfg contents.

  @return                        Status codes returned by
                                 AcpiProtocol->InstallAcpiTable().

**/
EFI_STATUS
EFIAPI
InstallQemuFwCfgTables (
  IN   EFI_ACPI_TABLE_PROTOCOL  *AcpiProtocol
  )
{
  EFI_STATUS                Status;
  FIRMWARE_CONFIG_ITEM      FwCfgItem;
  UINTN                     FwCfgSize;
  QEMU_LOADER_ENTRY         *LoaderStart;
  CONST QEMU_LOADER_ENTRY   *LoaderEntry, *LoaderEnd;
  CONST QEMU_LOADER_ENTRY   *WritePointerSubsetEnd;
  ORIGINAL_ATTRIBUTES       *OriginalPciAttributes;
  UINTN                     OriginalPciAttributesCount;
  ORDERED_COLLECTION        *AllocationsRestrictedTo32Bit;
  S3_CONTEXT                *S3Context;
  ORDERED_COLLECTION        *Tracker;
  UINTN                     *InstalledKey;
  INT32                     Installed;
  ORDERED_COLLECTION_ENTRY  *TrackerEntry, *TrackerEntry2;
  ORDERED_COLLECTION        *SeenPointers;
  ORDERED_COLLECTION_ENTRY  *SeenPointerEntry, *SeenPointerEntry2;
  EFI_HANDLE                QemuAcpiHandle;
  GCE_PCI_BUS_INFO          *PciBusInfo;
  INT32                     PciBusCount;
  BOOLEAN                   CompareOnly;

  CompareOnly = FALSE;

  Status = QemuFwCfgFindFile ("etc/table-loader", &FwCfgItem, &FwCfgSize);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if (FwCfgSize % sizeof *LoaderEntry != 0) {
    DEBUG ((
      DEBUG_ERROR,
      "%a: \"etc/table-loader\" has invalid size 0x%Lx\n",
      __FUNCTION__,
      (UINT64)FwCfgSize
      ));
    return EFI_PROTOCOL_ERROR;
  }

  PciBusInfo = GetPciInfo (&PciBusCount);
  if (PciBusInfo == NULL) {
    DEBUG ((DEBUG_ERROR, "Unable to get PCI INFO\n"));
    return EFI_OUT_OF_RESOURCES;
  }

  LoaderStart = AllocatePool (FwCfgSize);
  if (LoaderStart == NULL) {
    Status = EFI_OUT_OF_RESOURCES;
    goto FreePciBusInfo;
  }

  EnablePciDecoding (&OriginalPciAttributes, &OriginalPciAttributesCount);
  QemuFwCfgSelectItem (FwCfgItem);
  QemuFwCfgReadBytes (FwCfgSize, LoaderStart);
  RestorePciDecoding (OriginalPciAttributes, OriginalPciAttributesCount);

  //
  // Measure the "etc/table-loader" which is downloaded from QEMU.
  // It has to be done before it is consumed. Because it would be
  // updated in the following operations.
  //
  TpmMeasureAndLogData (
    1,
    EV_PLATFORM_CONFIG_FLAGS,
    EV_POSTCODE_INFO_ACPI_DATA,
    ACPI_DATA_LEN,
    (VOID *)(UINTN)LoaderStart,
    FwCfgSize
    );

  LoaderEnd = LoaderStart + FwCfgSize / sizeof *LoaderEntry;

  AllocationsRestrictedTo32Bit = NULL;
  Status                       = CollectAllocationsRestrictedTo32Bit (
                                   &AllocationsRestrictedTo32Bit,
                                   LoaderStart,
                                   LoaderEnd
                                   );
  if (EFI_ERROR (Status)) {
    goto FreeLoader;
  }

  S3Context = NULL;
  if (QemuFwCfgS3Enabled ()) {
    //
    // Size the allocation pessimistically, assuming that all commands in the
    // script are QEMU_LOADER_WRITE_POINTER commands.
    //
    Status = AllocateS3Context (&S3Context, LoaderEnd - LoaderStart);
    if (EFI_ERROR (Status)) {
      goto FreeAllocationsRestrictedTo32Bit;
    }
  }

  Tracker = OrderedCollectionInit (BlobCompare, BlobKeyCompare);
  if (Tracker == NULL) {
    Status = EFI_OUT_OF_RESOURCES;
    goto FreeS3Context;
  }

  //
  // first pass: process the commands
  //
  // "WritePointerSubsetEnd" points one past the last successful
  // QEMU_LOADER_WRITE_POINTER command. Now when we're about to start the first
  // pass, no such command has been encountered yet.
  //
  WritePointerSubsetEnd = LoaderStart;
  for (LoaderEntry = LoaderStart; LoaderEntry < LoaderEnd; ++LoaderEntry) {
    switch (LoaderEntry->Type) {
      case QemuLoaderCmdAllocate:
        Status = ProcessCmdAllocate (
                   &LoaderEntry->Command.Allocate,
                   Tracker,
                   AllocationsRestrictedTo32Bit
                   );
        break;

      case QemuLoaderCmdAddPointer:
        Status = ProcessCmdAddPointer (
                   &LoaderEntry->Command.AddPointer,
                   Tracker
                   );
        break;

      case QemuLoaderCmdAddChecksum:
        Status = ProcessCmdAddChecksum (
                   &LoaderEntry->Command.AddChecksum,
                   Tracker
                   );
        break;

      case QemuLoaderCmdWritePointer:
        Status = ProcessCmdWritePointer (
                   &LoaderEntry->Command.WritePointer,
                   Tracker,
                   S3Context
                   );
        if (!EFI_ERROR (Status)) {
          WritePointerSubsetEnd = LoaderEntry + 1;
        }

        break;

      case QEMU_LOADER_CMD_GCE_ADD_PCI_HOLES:
        Status = ProcessCmdAddPciHoles (
                   (CONST GCE_LOADER_ADD_PCI_HOLES *)&LoaderEntry->Command,
                   Tracker
                   );
        break;

      case QEMU_LOADER_CMD_GCE_ADD_PCI_ROOT_STAGE1:
        Status = ProcessCmdAddPciRootStage1 (
                   (CONST GCE_LOADER_ADD_PCI_ROOT_STAGE1 *)&LoaderEntry->Command,
                   Tracker,
                   PciBusInfo,
                   PciBusCount
                   );
        break;

      case QEMU_LOADER_CMD_GCE_ADD_PCI_ROOT_STAGE2:
        Status = ProcessCmdAddPciRootStage2 (
                   (CONST GCE_LOADER_ADD_PCI_ROOT_STAGE2 *)&LoaderEntry->Command,
                   Tracker,
                   PciBusInfo,
                   PciBusCount
                   );
        break;

      case QEMU_LOADER_CMD_GCE_COMPARE_ONLY:
        if ((((CONST GCE_LOADER_COMPARE_ONLY *)&LoaderEntry->Command)->Flags &
             GCE_COMPARE_ONLY_ENABLE) != 0)
        {
          CompareOnly = TRUE;
          DEBUG ((DEBUG_INFO, "%a: Acpi Compare Only\n", __FUNCTION__));
          Status = EFI_PROTOCOL_ERROR;
          goto RollbackWritePointersAndFreeTracker;
        }

        Status = EFI_SUCCESS;
        break;

      case QEMU_LOADER_CMD_GCE_DUMP_BYTES:
        Status = ProcessCmdDumpBytes (
                   (CONST GCE_LOADER_DUMP_BYTES *)&LoaderEntry->Command,
                   Tracker
                   );
        break;

      default:
        DEBUG ((
          DEBUG_VERBOSE,
          "%a: unknown loader command: 0x%x\n",
          __FUNCTION__,
          LoaderEntry->Type
          ));
        break;
    }

    if (EFI_ERROR (Status)) {
      goto RollbackWritePointersAndFreeTracker;
    }
  }

  InstalledKey = AllocatePool (INSTALLED_TABLES_MAX * sizeof *InstalledKey);
  if (InstalledKey == NULL) {
    Status = EFI_OUT_OF_RESOURCES;
    goto RollbackWritePointersAndFreeTracker;
  }

  SeenPointers = OrderedCollectionInit (PointerCompare, PointerCompare);
  if (SeenPointers == NULL) {
    Status = EFI_OUT_OF_RESOURCES;
    goto FreeKeys;
  }

  //
  // second pass: identify and install ACPI tables
  //
  Installed = 0;
  for (LoaderEntry = LoaderStart; LoaderEntry < LoaderEnd; ++LoaderEntry) {
    if (LoaderEntry->Type == QemuLoaderCmdAddPointer) {
      Status = Process2ndPassCmdAddPointer (
                 &LoaderEntry->Command.AddPointer,
                 Tracker,
                 AcpiProtocol,
                 InstalledKey,
                 &Installed,
                 SeenPointers
                 );
      if (EFI_ERROR (Status)) {
        goto UninstallAcpiTables;
      }
    }
  }

  //
  // Install a protocol to notify that the ACPI table provided by Qemu is
  // ready.
  //
  QemuAcpiHandle = NULL;
  Status         = gBS->InstallProtocolInterface (
                          &QemuAcpiHandle,
                          &gQemuAcpiTableNotifyProtocolGuid,
                          EFI_NATIVE_INTERFACE,
                          NULL
                          );
  if (EFI_ERROR (Status)) {
    goto UninstallAcpiTables;
  }

  //
  // Translating the condensed QEMU_LOADER_WRITE_POINTER commands to ACPI S3
  // Boot Script opcodes has to be the last operation in this function, because
  // if it succeeds, it cannot be undone.
  //
  if (S3Context != NULL) {
    Status = TransferS3ContextToBootScript (S3Context);
    if (EFI_ERROR (Status)) {
      goto UninstallQemuAcpiTableNotifyProtocol;
    }

    //
    // Ownership of S3Context has been transferred.
    //
    S3Context = NULL;
  }

  DEBUG ((DEBUG_INFO, "%a: installed %d tables\n", __FUNCTION__, Installed));

UninstallQemuAcpiTableNotifyProtocol:
  if (EFI_ERROR (Status)) {
    gBS->UninstallProtocolInterface (
           QemuAcpiHandle,
           &gQemuAcpiTableNotifyProtocolGuid,
           NULL
           );
  }

UninstallAcpiTables:
  if (EFI_ERROR (Status)) {
    //
    // roll back partial installation
    //
    while (Installed > 0) {
      --Installed;
      AcpiProtocol->UninstallAcpiTable (AcpiProtocol, InstalledKey[Installed]);
    }
  }

  for (SeenPointerEntry = OrderedCollectionMin (SeenPointers);
       SeenPointerEntry != NULL;
       SeenPointerEntry = SeenPointerEntry2)
  {
    SeenPointerEntry2 = OrderedCollectionNext (SeenPointerEntry);
    OrderedCollectionDelete (SeenPointers, SeenPointerEntry, NULL);
  }

  OrderedCollectionUninit (SeenPointers);

FreeKeys:
  FreePool (InstalledKey);

RollbackWritePointersAndFreeTracker:
  //
  // In case of failure, revoke any allocation addresses that were communicated
  // to QEMU previously, before we release all the blobs.
  //
  if (EFI_ERROR (Status)) {
    LoaderEntry = WritePointerSubsetEnd;
    while (LoaderEntry > LoaderStart) {
      --LoaderEntry;
      if (LoaderEntry->Type == QemuLoaderCmdWritePointer) {
        UndoCmdWritePointer (&LoaderEntry->Command.WritePointer);
      }
    }
  }

  //
  // Tear down the tracker infrastructure. Each fw_cfg blob will be left in
  // place only if we're exiting with success and the blob hosts data that is
  // not directly part of some ACPI table.
  //
  for (TrackerEntry = OrderedCollectionMin (Tracker); TrackerEntry != NULL;
       TrackerEntry = TrackerEntry2)
  {
    VOID  *UserStruct;
    BLOB  *Blob;

    TrackerEntry2 = OrderedCollectionNext (TrackerEntry);
    OrderedCollectionDelete (Tracker, TrackerEntry, &UserStruct);
    Blob = UserStruct;

    if (EFI_ERROR (Status) || Blob->HostsOnlyTableData) {
      DEBUG ((
        DEBUG_VERBOSE,
        "%a: freeing \"%a\"\n",
        __FUNCTION__,
        Blob->File
        ));
      gBS->FreePages ((UINTN)Blob->Base, EFI_SIZE_TO_PAGES (Blob->Size));
    }

    FreePool (Blob);
  }

  OrderedCollectionUninit (Tracker);

FreeS3Context:
  if (S3Context != NULL) {
    ReleaseS3Context (S3Context);
  }

FreeAllocationsRestrictedTo32Bit:
  ReleaseAllocationsRestrictedTo32Bit (AllocationsRestrictedTo32Bit);

FreeLoader:
  FreePool (LoaderStart);

FreePciBusInfo:
  FreePool (PciBusInfo);

  ASSERT (!EFI_ERROR (Status) || CompareOnly);
  return Status;
}
