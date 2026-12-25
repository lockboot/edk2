#pragma GCC diagnostic ignored "-Wunused-function"
#line 1 "QemuFwCfgAcpi.c"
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
  UINTN    Index;
  UINT8    MaxBusNumber;
  INT32    IoIndex;
  INT32    Mmio32Index;
  INT32    Mmio64Index;
  INT32    BusIndex;
  UINT64   MaxMmio64Base;
  UINT32   MaxMmio32Base;
  UINT16   MaxIoBase;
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
    if (BusInfo[Index].Window16Base > MaxIoBase) { IoIndex = (INT32)Index; MaxIoBase = BusInfo[Index].Window16Base; }
    Mmio32Index   = (BusInfo[Index].Window32Base > MaxMmio32Base) ? (INT32)Index : Mmio32Index;
    MaxMmio32Base = (BusInfo[Index].Window32Base > MaxMmio32Base) ? BusInfo[Index].Window32Base : MaxMmio32Base;
    Mmio64Index   = (BusInfo[Index].Window64Base > MaxMmio64Base) ? (INT32)Index : Mmio64Index;
    MaxMmio64Base = (BusInfo[Index].Window64Base > MaxMmio64Base) ? BusInfo[Index].Window64Base : MaxMmio64Base;
    MaxBusNumber = (BusInfo[Index].BusNumber >= MaxBusNumber) ? BusInfo[Index].BusNumber : MaxBusNumber;
    BusIndex     = (BusInfo[Index].BusNumber >= MaxBusNumber) ? (INT32)Index : BusIndex;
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
__attribute__((used)) GetPciInfo (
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
__attribute__((naked)) EFI_STATUS
EFIAPI
InstallQemuFwCfgTables (
  IN   EFI_ACPI_TABLE_PROTOCOL  *AcpiProtocol
  )
{
  __asm__ volatile (
    "pushq	%r15\n\t"
    "pushq	%r14\n\t"
    "pushq	%r13\n\t"
    "pushq	%r12\n\t"
    "pushq	%rsi\n\t"
    "pushq	%rdi\n\t"
    "pushq	%rbp\n\t"
    "pushq	%rbx\n\t"
    "subq	$0x168, %rsp\n\t"
    "movq	%rcx, %rbp\n\t"
    "leaq	.Lqs_6(%rip), %rcx\n\t"
    "leaq	0xc8(%rsp), %rdx\n\t"
    "leaq	0xa8(%rsp), %r8\n\t"
    "callq QemuFwCfgFindFile\n\t"
    "testq	%rax, %rax\n\t"
    "js .L6907\n\t"
    "testb	$0x7f, 0xa8(%rsp)\n\t"
    "je .L6921\n\t"
    "movabsq	$-0x7fffffffffffffe8, %r15\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L690a\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L690a\n\t"
    "movq	0xa8(%rsp), %r9\n\t"
    "leaq	.Lqs_7(%rip), %rdx\n\t"
    "leaq	.L__FUNCTION__.InstallQemuFwCfgTables(%rip), %r8\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "callq DebugPrint\n\t"
    "jmp .L690a\n\t"
    ".L6907:\n\t"
    "movq	%rax, %r15\n\t"
    ".L690a:\n\t"
    "movq	%r15, %rax\n\t"
    "addq	$0x168, %rsp\n\t"
    "popq	%rbx\n\t"
    "popq	%rbp\n\t"
    "popq	%rdi\n\t"
    "popq	%rsi\n\t"
    "popq	%r12\n\t"
    "popq	%r13\n\t"
    "popq	%r14\n\t"
    "popq	%r15\n\t"
    "retq\n\t"
    ".L6921:\n\t"
    "movabsq	$-0x7fffffffffffffe8, %r15\n\t"
    "leaq	0xbc(%rsp), %rcx\n\t"
    "callq GetPciInfo\n\t"
    "testq	%rax, %rax\n\t"
    "je .L6ad5\n\t"
    "movq	%rax, %r12\n\t"
    "movq	0xa8(%rsp), %rcx\n\t"
    "callq AllocatePool\n\t"
    "testq	%rax, %rax\n\t"
    "je .L6b0e\n\t"
    "leaq	0x160(%rsp), %rbx\n\t"
    "leaq	0x158(%rsp), %r14\n\t"
    "movq	%rbx, %rdi\n\t"
    "movq	%r14, %rsi\n\t"
    "movq	%rax, %r13\n\t"
    "callq EnablePciDecoding\n\t"
    "movl	0xc8(%rsp), %ecx\n\t"
    "callq QemuFwCfgSelectItem\n\t"
    "movq	0xa8(%rsp), %rcx\n\t"
    "movq	%r13, %rdx\n\t"
    "callq QemuFwCfgReadBytes\n\t"
    "movq	(%rbx), %rdi\n\t"
    "movq	(%r14), %rsi\n\t"
    "callq RestorePciDecoding\n\t"
    "movq	0xa8(%rsp), %rax\n\t"
    "movq	%rax, 0x28(%rsp)\n\t"
    "movq	%r13, 0x20(%rsp)\n\t"
    "leaq	.Lqs_9(%rip), %r8\n\t"
    "pushq	$0x1\n\t"
    "popq	%rcx\n\t"
    "pushq	$0xa\n\t"
    "popq	%rdx\n\t"
    "pushq	$0x9\n\t"
    "popq	%r9\n\t"
    "callq TpmMeasureAndLogData\n\t"
    "movq	0xa8(%rsp), %rsi\n\t"
    "leaq	AsciiStringCompare(%rip), %rcx\n\t"
    "movq	%rcx, %rdx\n\t"
    "callq OrderedCollectionInit\n\t"
    "movq	%rax, 0xc0(%rsp)\n\t"
    "testq	%rax, %rax\n\t"
    "movq	%r13, 0x58(%rsp)\n\t"
    "je .L7c8a\n\t"
    "movq	%rbp, 0x50(%rsp)\n\t"
    "movq	%r12, 0x98(%rsp)\n\t"
    "movq	%rsi, %rbp\n\t"
    "andq	$-0x80, %rbp\n\t"
    "addq	%r13, %rbp\n\t"
    "movabsq	$-0x7fffffffffffffec, %rdi\n\t"
    "movabsq	$-0x7ffffffffffffff7, %rbx\n\t"
    "leaq	.Lqs_18(%rip), %r12\n\t"
    "movq	%r13, %r14\n\t"
    ".L6a29:\n\t"
    "cmpq	%rbp, %r14\n\t"
    "jae .L6b19\n\t"
    "cmpl	$0x2, (%r14)\n\t"
    "jne .L6acc\n\t"
    "cmpb	$0x7, 0x78(%r14)\n\t"
    "ja .L6acc\n\t"
    "cmpb	$0x0, 0x73(%r14)\n\t"
    "jne .L7c9e\n\t"
    "leaq	0x3c(%r14), %r13\n\t"
    "movq	0xc0(%rsp), %rcx\n\t"
    "xorl	%edx, %edx\n\t"
    "movq	%r13, %r8\n\t"
    "callq OrderedCollectionInsert\n\t"
    "cmpq	%rdi, %rax\n\t"
    "je .L6acc\n\t"
    "testq	%rax, %rax\n\t"
    "je .L6a9a\n\t"
    "cmpq	%rbx, %rax\n\t"
    "je .L804a\n\t"
    "callq DebugAssertEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L6acc\n\t"
    "movl	$0x1d2, %edx\n\t"
    "leaq	.Lqs_14(%rip), %rcx\n\t"
    "movq	%r12, %r8\n\t"
    "callq DebugAssert\n\t"
    "jmp .L6acc\n\t"
    ".L6a9a:\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L6acc\n\t"
    "movl	$0x400000, %ecx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L6acc\n\t"
    "movl	$0x400000, %ecx\n\t"
    "leaq	.Lqs_17(%rip), %rdx\n\t"
    "leaq	.L__FUNCTION__.CollectAllocationsRestrictedTo32Bit(%rip), %r8\n\t"
    "movq	%r13, %r9\n\t"
    "callq DebugPrint\n\t"
    ".L6acc:\n\t"
    "subq	$-0x80, %r14\n\t"
    "jmp .L6a29\n\t"
    ".L6ad5:\n\t"
    "callq DebugPrintEnabled\n\t"
    "addq	$-0xf, %r15\n\t"
    "testb	%al, %al\n\t"
    "je .L690a\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L690a\n\t"
    "leaq	.Lqs_8(%rip), %rdx\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "callq DebugPrint\n\t"
    "jmp .L690a\n\t"
    ".L6b0e:\n\t"
    "addq	$-0xf, %r15\n\t"
    "xorl	%ebx, %ebx\n\t"
    "jmp .L87d6\n\t"
    ".L6b19:\n\t"
    "andq	$0x0, 0xb0(%rsp)\n\t"
    "callq QemuFwCfgS3Enabled\n\t"
    "testb	%al, %al\n\t"
    "je .L6b45\n\t"
    "sarq	$0x7, %rsi\n\t"
    "leaq	0xb0(%rsp), %rdi\n\t"
    "callq AllocateS3Context\n\t"
    "testq	%rax, %rax\n\t"
    "js .L7ce2\n\t"
    ".L6b45:\n\t"
    "leaq	BlobCompare(%rip), %rcx\n\t"
    "leaq	BlobKeyCompare(%rip), %rdx\n\t"
    "callq OrderedCollectionInit\n\t"
    "testq	%rax, %rax\n\t"
    "je .L7c93\n\t"
    "movq	%rax, %r13\n\t"
    "movq	0x58(%rsp), %r12\n\t"
    "movq	%r12, %r14\n\t"
    "movq	%rax, 0x60(%rsp)\n\t"
    ".L6b71:\n\t"
    "cmpq	%rbp, %r12\n\t"
    "jae .L7cf4\n\t"
    "movl	(%r12), %eax\n\t"
    "leal	0x7fffffff(%rax), %ecx\n\t"
    "cmpl	$0x4, %ecx\n\t"
    "ja .L6d04\n\t"
    "leaq	.Lqtbl0(%rip), %rdx\n\t"
    "movslq	(%rdx,%rcx,4), %rax\n\t"
    "addq	%rdx, %rax\n\t"
    "jmpq	*%rax\n\t"
    ".L6b9d:\n\t"
    "cmpb	$0x0, 0x3b(%r12)\n\t"
    "jne .L82d3\n\t"
    "leaq	0x4(%r12), %rsi\n\t"
    "movq	%r13, %rcx\n\t"
    "movq	%rsi, %rdx\n\t"
    "callq OrderedCollectionFind\n\t"
    "testq	%rax, %rax\n\t"
    "je .L83cf\n\t"
    "movq	%rax, %rcx\n\t"
    "callq OrderedCollectionUserStruct\n\t"
    "movq	%rax, %rdi\n\t"
    "movq	0x38(%rax), %rax\n\t"
    "movl	0x3c(%r12), %edx\n\t"
    "cmpq	%rdx, %rax\n\t"
    "jb .L8069\n\t"
    "leaq	-0x4(%rax), %rcx\n\t"
    "cmpq	%rdx, %rcx\n\t"
    "jb .L8069\n\t"
    "movl	0x40(%r12), %edx\n\t"
    "cmpq	%rdx, %rax\n\t"
    "jb .L8069\n\t"
    "cmpq	%rdx, %rcx\n\t"
    "jb .L8069\n\t"
    "movl	0x44(%r12), %ecx\n\t"
    "cmpq	%rcx, %rax\n\t"
    "jb .L8069\n\t"
    "leaq	-0x1(%rax), %rdx\n\t"
    "cmpq	%rcx, %rdx\n\t"
    "jb .L8069\n\t"
    "movl	0x48(%r12), %edx\n\t"
    "cmpq	%rdx, %rax\n\t"
    "jb .L8069\n\t"
    "leaq	-0x8(%rax), %rcx\n\t"
    "cmpq	%rdx, %rcx\n\t"
    "jb .L8069\n\t"
    "movl	0x4c(%r12), %edx\n\t"
    "cmpq	%rdx, %rax\n\t"
    "jb .L8069\n\t"
    "cmpq	%rdx, %rcx\n\t"
    "jb .L8069\n\t"
    "cmpq	$0x21, %rax\n\t"
    "jb .L8069\n\t"
    "movl	0x50(%r12), %edx\n\t"
    "cmpq	%rdx, %rax\n\t"
    "jb .L8069\n\t"
    "cmpq	%rdx, %rcx\n\t"
    "jb .L8069\n\t"
    "leaq	0xd0(%rsp), %rcx\n\t"
    "callq PopulatePciCrsFirmwareData\n\t"
    "movl	0xd0(%rsp), %eax\n\t"
    "movq	0x40(%rdi), %rcx\n\t"
    "movl	0x3c(%r12), %edx\n\t"
    "movl	%eax, (%rcx,%rdx)\n\t"
    "movl	0xd8(%rsp), %eax\n\t"
    "movq	0x40(%rdi), %rcx\n\t"
    "movl	0x40(%r12), %edx\n\t"
    "movl	%eax, (%rcx,%rdx)\n\t"
    "cmpq	$0x0, 0xe8(%rsp)\n\t"
    "movq	0x40(%rdi), %rax\n\t"
    "movl	0x44(%r12), %ecx\n\t"
    "je .L74f6\n\t"
    "movb	$0x1, (%rax,%rcx)\n\t"
    "movq	0xe8(%rsp), %rax\n\t"
    "movq	0x40(%rdi), %rcx\n\t"
    "movl	0x48(%r12), %edx\n\t"
    "movq	%rax, (%rcx,%rdx)\n\t"
    "movq	0xf0(%rsp), %rax\n\t"
    "movq	0x40(%rdi), %rcx\n\t"
    "movl	0x4c(%r12), %edx\n\t"
    "movq	%rax, (%rcx,%rdx)\n\t"
    "movq	0xf8(%rsp), %rax\n\t"
    "movq	0x40(%rdi), %rcx\n\t"
    "movl	0x50(%r12), %edx\n\t"
    "movq	%rax, (%rcx,%rdx)\n\t"
    "jmp .L7573\n\t"
    ".L6d04:\n\t"
    "decl	%eax\n\t"
    "cmpl	$0x3, %eax\n\t"
    "ja .L73d6\n\t"
    "leaq	.Lqtbl1(%rip), %rcx\n\t"
    "movslq	(%rcx,%rax,4), %rax\n\t"
    "addq	%rcx, %rax\n\t"
    "jmpq	*%rax\n\t"
    ".L6d1f:\n\t"
    "cmpb	$0x0, 0x3b(%r12)\n\t"
    "je .L749a\n\t"
    "callq DebugPrintEnabled\n\t"
    "movq	%r15, %rdi\n\t"
    "testb	%al, %al\n\t"
    "je .L72e0\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "movq	%r15, %rdi\n\t"
    "testb	%al, %al\n\t"
    "je .L72e0\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "leaq	.Lqs_16(%rip), %rdx\n\t"
    "leaq	.L__FUNCTION__.ProcessCmdAllocate(%rip), %r8\n\t"
    "jmp .L72d8\n\t"
    ".L6d68:\n\t"
    "cmpb	$0x0, 0x3b(%r12)\n\t"
    "je .L7424\n\t"
    "callq DebugPrintEnabled\n\t"
    "movq	%r15, %rdi\n\t"
    "testb	%al, %al\n\t"
    "je .L72e0\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "movq	%r15, %rdi\n\t"
    "testb	%al, %al\n\t"
    "je .L72e0\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "leaq	.Lqs_16(%rip), %rdx\n\t"
    "leaq	.L__FUNCTION__.ProcessCmdDumpBytes(%rip), %r8\n\t"
    "jmp .L72d8\n\t"
    ".L6db1:\n\t"
    "cmpb	$0x0, 0x3b(%r12)\n\t"
    "jne .L8305\n\t"
    "leaq	0x4(%r12), %rsi\n\t"
    "movq	%r13, %rcx\n\t"
    "movq	%rsi, %rdx\n\t"
    "callq OrderedCollectionFind\n\t"
    "testq	%rax, %rax\n\t"
    "je .L83a0\n\t"
    "movq	%rax, %rcx\n\t"
    "callq OrderedCollectionUserStruct\n\t"
    "movq	%rax, %rdi\n\t"
    "movq	0x38(%rax), %rax\n\t"
    "movl	0x3c(%r12), %ecx\n\t"
    "cmpq	%rcx, %rax\n\t"
    "jbe .L80eb\n\t"
    "movl	0x44(%r12), %edx\n\t"
    "subq	%rdx, %rax\n\t"
    "jb .L80eb\n\t"
    "movl	0x40(%r12), %ecx\n\t"
    "cmpq	%rcx, %rax\n\t"
    "jb .L80eb\n\t"
    "addq	0x40(%rdi), %rcx\n\t"
    "callq CalculateCheckSum8\n\t"
    "movq	0x40(%rdi), %rcx\n\t"
    "movl	0x3c(%r12), %edx\n\t"
    "movb	%al, (%rcx,%rdx)\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L7573\n\t"
    "movl	$0x400000, %ecx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L7573\n\t"
    "movl	0x3c(%r12), %eax\n\t"
    "movl	0x40(%r12), %ecx\n\t"
    "movl	0x44(%r12), %edx\n\t"
    "movl	%edx, 0x30(%rsp)\n\t"
    "movl	%ecx, 0x28(%rsp)\n\t"
    "movl	%eax, 0x20(%rsp)\n\t"
    "movl	$0x400000, %ecx\n\t"
    "leaq	.Lqs_31(%rip), %rdx\n\t"
    "leaq	.L__FUNCTION__.ProcessCmdAddChecksum(%rip), %r8\n\t"
    "movq	%rsi, %r9\n\t"
    "callq DebugPrint\n\t"
    "jmp .L7573\n\t"
    ".L6e7e:\n\t"
    "cmpb	$0x0, 0x3b(%r12)\n\t"
    "jne .L826f\n\t"
    "leaq	0x4(%r12), %rsi\n\t"
    "movl	0xbc(%rsp), %ebx\n\t"
    "movq	%r13, %rcx\n\t"
    "movq	%rsi, %rdx\n\t"
    "callq OrderedCollectionFind\n\t"
    "testq	%rax, %rax\n\t"
    "je .L8375\n\t"
    "movq	%rax, %rdi\n\t"
    "movzbl	0x7c(%r12), %ecx\n\t"
    "movq	0x98(%rsp), %rdx\n\t"
    "movl	%ebx, %r8d\n\t"
    "callq FindPciBusInfo\n\t"
    "testq	%rax, %rax\n\t"
    "je .L84a3\n\t"
    "testb	$0x1, 0x20(%rax)\n\t"
    "jne .L84d1\n\t"
    "movq	%rax, 0x70(%rsp)\n\t"
    "movq	%rdi, %rcx\n\t"
    "callq OrderedCollectionUserStruct\n\t"
    "movq	%rax, %r13\n\t"
    "movq	0x38(%rax), %rax\n\t"
    "movl	0x3c(%r12), %edx\n\t"
    "cmpq	%rdx, %rax\n\t"
    "jb .L809b\n\t"
    "leaq	-0x4(%rax), %rcx\n\t"
    "cmpq	%rdx, %rcx\n\t"
    "jb .L809b\n\t"
    "movl	0x40(%r12), %edx\n\t"
    "cmpq	%rdx, %rax\n\t"
    "jb .L809b\n\t"
    "cmpq	%rdx, %rcx\n\t"
    "jb .L809b\n\t"
    "movl	0x44(%r12), %ecx\n\t"
    "cmpq	%rcx, %rax\n\t"
    "jb .L809b\n\t"
    "leaq	-0x1(%rax), %rdx\n\t"
    "cmpq	%rcx, %rdx\n\t"
    "jb .L809b\n\t"
    "movl	0x48(%r12), %edx\n\t"
    "cmpq	%rdx, %rax\n\t"
    "jb .L809b\n\t"
    "leaq	-0x8(%rax), %rcx\n\t"
    "cmpq	%rdx, %rcx\n\t"
    "jb .L809b\n\t"
    "movl	0x4c(%r12), %edx\n\t"
    "cmpq	%rdx, %rax\n\t"
    "jb .L809b\n\t"
    "cmpq	%rdx, %rcx\n\t"
    "jb .L809b\n\t"
    "cmpq	$0x21, %rax\n\t"
    "jb .L809b\n\t"
    "movl	0x50(%r12), %edx\n\t"
    "cmpq	%rdx, %rax\n\t"
    "jb .L809b\n\t"
    "cmpq	%rdx, %rcx\n\t"
    "jb .L809b\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L6fe8\n\t"
    "pushq	$0x40\n\t"
    "popq	%rcx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L6fe8\n\t"
    "movzbl	0x7c(%r12), %r8d\n\t"
    "movq	0x70(%rsp), %r11\n\t"
    "movzwl	0x1a(%r11), %r9d\n\t"
    "movzwl	0x1c(%r11), %eax\n\t"
    "movl	(%r11), %ecx\n\t"
    "movl	0x4(%r11), %edx\n\t"
    "movq	0x8(%r11), %r10\n\t"
    "movq	0x10(%r11), %r11\n\t"
    "movq	%r11, 0x40(%rsp)\n\t"
    "movq	%r10, 0x38(%rsp)\n\t"
    "movl	%edx, 0x30(%rsp)\n\t"
    "movl	%ecx, 0x28(%rsp)\n\t"
    "movl	%eax, 0x20(%rsp)\n\t"
    "pushq	$0x40\n\t"
    "popq	%rcx\n\t"
    "leaq	.Lqs_49(%rip), %rdx\n\t"
    "callq DebugPrint\n\t"
    ".L6fe8:\n\t"
    "movl	0x54(%r12), %ecx\n\t"
    "addq	0x40(%r13), %rcx\n\t"
    "movq	0x70(%rsp), %rbx\n\t"
    "leaq	0x1a(%rbx), %rdx\n\t"
    "pushq	$0x2\n\t"
    "popq	%rsi\n\t"
    "movq	%rsi, %r8\n\t"
    "callq CopyMem\n\t"
    "movl	0x58(%r12), %ecx\n\t"
    "addq	0x40(%r13), %rcx\n\t"
    "leaq	0x1c(%rbx), %rdx\n\t"
    "movq	%rsi, %r8\n\t"
    "callq CopyMem\n\t"
    "movl	0x3c(%r12), %ecx\n\t"
    "addq	0x40(%r13), %rcx\n\t"
    "movq	%rbx, %rdx\n\t"
    "pushq	$0x4\n\t"
    "popq	%rsi\n\t"
    "movq	%rsi, %r8\n\t"
    "callq CopyMem\n\t"
    "movl	0x40(%r12), %ecx\n\t"
    "addq	0x40(%r13), %rcx\n\t"
    "leaq	0x4(%rbx), %rdx\n\t"
    "movq	%rsi, %r8\n\t"
    "callq CopyMem\n\t"
    "cmpq	$0x0, 0x8(%rbx)\n\t"
    "movq	0x40(%r13), %rax\n\t"
    "movl	0x44(%r12), %ecx\n\t"
    "je .L74fc\n\t"
    "leaq	0x8(%rbx), %rdx\n\t"
    "movb	$0x1, (%rax,%rcx)\n\t"
    "movl	0x48(%r12), %ecx\n\t"
    "addq	0x40(%r13), %rcx\n\t"
    "pushq	$0x8\n\t"
    "popq	%rdi\n\t"
    "movq	%rdi, %r8\n\t"
    "callq CopyMem\n\t"
    "movl	0x4c(%r12), %ecx\n\t"
    "addq	0x40(%r13), %rcx\n\t"
    "movq	%rbx, %rdx\n\t"
    "addq	$0x10, %rdx\n\t"
    "movq	%rdi, %r8\n\t"
    "callq CopyMem\n\t"
    "movq	0x10(%rbx), %rax\n\t"
    "subq	0x8(%rbx), %rax\n\t"
    "incq	%rax\n\t"
    "movq	%rax, 0xd0(%rsp)\n\t"
    "movl	0x50(%r12), %ecx\n\t"
    "addq	0x40(%r13), %rcx\n\t"
    "leaq	0xd0(%rsp), %rsi\n\t"
    "movq	%rsi, %rdx\n\t"
    "movq	%rdi, %r8\n\t"
    "callq CopyMem\n\t"
    "jmp .L7508\n\t"
    ".L70c2:\n\t"
    "cmpb	$0x0, 0x3b(%r12)\n\t"
    "jne .L8244\n\t"
    "cmpb	$0x0, 0x73(%r12)\n\t"
    "jne .L8244\n\t"
    "leaq	0x4(%r12), %rcx\n\t"
    "movq	0xb0(%rsp), %rdi\n\t"
    "movq	%r13, %rbx\n\t"
    "leaq	0x3c(%r12), %r13\n\t"
    "movq	%rcx, 0x70(%rsp)\n\t"
    "leaq	0xa0(%rsp), %rdx\n\t"
    "leaq	0xd0(%rsp), %r8\n\t"
    "callq QemuFwCfgFindFile\n\t"
    "movq	%rax, %rsi\n\t"
    "movq	%rbx, %rcx\n\t"
    "movq	%r13, %rdx\n\t"
    "callq OrderedCollectionFind\n\t"
    "testq	%rsi, %rsi\n\t"
    "js .L8460\n\t"
    "testq	%rax, %rax\n\t"
    "je .L8460\n\t"
    "movzbl	0x7c(%r12), %ecx\n\t"
    "leal	-0x1(%rcx), %edx\n\t"
    "movl	%ecx, %r8d\n\t"
    "xorb	%dl, %r8b\n\t"
    "cmpb	%dl, %r8b\n\t"
    "jbe .L8116\n\t"
    "movl	%ecx, %edx\n\t"
    "andb	$0xf, %dl\n\t"
    "je .L8116\n\t"
    "movq	0xd0(%rsp), %rdx\n\t"
    "subq	%rcx, %rdx\n\t"
    "jb .L8116\n\t"
    "movl	0x74(%r12), %ecx\n\t"
    "cmpq	%rcx, %rdx\n\t"
    "jb .L8116\n\t"
    "movq	%r14, 0x68(%rsp)\n\t"
    "movq	%rax, %rcx\n\t"
    "callq OrderedCollectionUserStruct\n\t"
    "movl	0x78(%r12), %ebx\n\t"
    "cmpq	%rbx, 0x38(%rax)\n\t"
    "jbe .L853a\n\t"
    "movq	%rax, %r14\n\t"
    "callq DebugAssertEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L71b5\n\t"
    "movq	0x38(%r14), %rax\n\t"
    "addq	0x40(%r14), %rax\n\t"
    "jae .L71b5\n\t"
    "movl	$0x5d3, %edx\n\t"
    "leaq	.Lqs_14(%rip), %rcx\n\t"
    "leaq	.Lqs_34(%rip), %r8\n\t"
    "callq DebugAssert\n\t"
    ".L71b5:\n\t"
    "addq	0x40(%r14), %rbx\n\t"
    "movq	%rbx, 0x78(%rsp)\n\t"
    "movzbl	0x7c(%r12), %edx\n\t"
    "cmpq	$0x7, %rdx\n\t"
    "ja .L71de\n\t"
    "shll	$0x3, %edx\n\t"
    "movq	%rbx, %rcx\n\t"
    "callq RShiftU64\n\t"
    "testq	%rax, %rax\n\t"
    "jne .L8582\n\t"
    ".L71de:\n\t"
    "testq	%rdi, %rdi\n\t"
    "je .L7207\n\t"
    "movzwl	0xa0(%rsp), %esi\n\t"
    "movzbl	0x7c(%r12), %edx\n\t"
    "movl	0x74(%r12), %ecx\n\t"
    "movq	%rbx, %r8\n\t"
    "callq SaveCondensedWritePointerToS3Context\n\t"
    "testq	%rax, %rax\n\t"
    "js .L857d\n\t"
    ".L7207:\n\t"
    "movl	0xa0(%rsp), %ecx\n\t"
    "callq QemuFwCfgSelectItem\n\t"
    "movl	0x74(%r12), %ecx\n\t"
    "callq QemuFwCfgSkipBytes\n\t"
    "movzbl	0x7c(%r12), %ecx\n\t"
    "leaq	0x78(%rsp), %rdx\n\t"
    "callq QemuFwCfgWriteBytes\n\t"
    "movb	$0x0, 0x48(%r14)\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L7287\n\t"
    "movl	$0x400000, %ecx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L7287\n\t"
    "movl	0x74(%r12), %eax\n\t"
    "movl	0x78(%r12), %ecx\n\t"
    "movzbl	0x7c(%r12), %edx\n\t"
    "movl	%edx, 0x38(%rsp)\n\t"
    "movl	%ecx, 0x30(%rsp)\n\t"
    "movl	%eax, 0x28(%rsp)\n\t"
    "movq	%r13, 0x20(%rsp)\n\t"
    "movl	$0x400000, %ecx\n\t"
    "leaq	.Lqs_36(%rip), %rdx\n\t"
    "leaq	.L__FUNCTION__.ProcessCmdWritePointer(%rip), %r8\n\t"
    "leaq	0x4(%r12), %r9\n\t"
    "callq DebugPrint\n\t"
    ".L7287:\n\t"
    "leaq	0x80(%r12), %r14\n\t"
    "jmp .L756e\n\t"
    ".L7294:\n\t"
    "cmpb	$0x0, 0x3b(%r12)\n\t"
    "jne .L72a8\n\t"
    "cmpb	$0x0, 0x73(%r12)\n\t"
    "je .L76ee\n\t"
    ".L72a8:\n\t"
    "callq DebugPrintEnabled\n\t"
    "movq	%r15, %rdi\n\t"
    "testb	%al, %al\n\t"
    "je .L72e0\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "movq	%r15, %rdi\n\t"
    "testb	%al, %al\n\t"
    "je .L72e0\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "leaq	.Lqs_16(%rip), %rdx\n\t"
    "leaq	.L__FUNCTION__.ProcessCmdAddPointer(%rip), %r8\n\t"
    ".L72d8:\n\t"
    "callq DebugPrint\n\t"
    ".L72dd:\n\t"
    "movq	%r15, %rdi\n\t"
    ".L72e0:\n\t"
    "testq	%rdi, %rdi\n\t"
    "movq	0x58(%rsp), %rax\n\t"
    "jns .L7573\n\t"
    "jmp .L80db\n\t"
    ".L72f3:\n\t"
    "cmpb	$0x0, 0x3b(%r12)\n\t"
    "jne .L82a1\n\t"
    "movl	0xbc(%rsp), %ebx\n\t"
    "leaq	0x4(%r12), %rsi\n\t"
    "movq	%r13, %rcx\n\t"
    "movq	%rsi, %rdx\n\t"
    "callq OrderedCollectionFind\n\t"
    "testq	%rax, %rax\n\t"
    "je .L83fa\n\t"
    "movq	%rax, %rdi\n\t"
    "movzbl	0x74(%r12), %ecx\n\t"
    "movq	0x98(%rsp), %rdx\n\t"
    "movl	%ebx, %r8d\n\t"
    "callq FindPciBusInfo\n\t"
    "testq	%rax, %rax\n\t"
    "je .L8439\n\t"
    "movq	%rax, %rbx\n\t"
    "testb	$0x2, 0x20(%rax)\n\t"
    "jne .L84ff\n\t"
    "movq	%r14, 0x68(%rsp)\n\t"
    "movq	%rdi, %rcx\n\t"
    "callq OrderedCollectionUserStruct\n\t"
    "movq	%rax, %r14\n\t"
    "leaq	0xd0(%rsp), %rcx\n\t"
    "callq PopulatePciCrsFirmwareData\n\t"
    "leaq	0x100(%rsp), %rdi\n\t"
    "movq	%rbx, %rsi\n\t"
    "callq FilterPciCrsWhitelist\n\t"
    "leaq	0x124(%rsp), %rsi\n\t"
    "pushq	$0x8\n\t"
    "popq	%rdi\n\t"
    ".L7386:\n\t"
    "cmpq	$0xf, %rdi\n\t"
    "je .L7416\n\t"
    "movl	-0x4(%r12,%rdi,8), %ecx\n\t"
    "addq	0x40(%r14), %rcx\n\t"
    "leaq	-0x4(%rsi), %rdx\n\t"
    "pushq	$0x4\n\t"
    "popq	%r13\n\t"
    "movq	%r13, %r8\n\t"
    "callq CopyMem\n\t"
    "movl	(%r12,%rdi,8), %ecx\n\t"
    "addq	0x40(%r14), %rcx\n\t"
    "movq	%rsi, %rdx\n\t"
    "movq	%r13, %r8\n\t"
    "callq CopyMem\n\t"
    "incq	%rdi\n\t"
    "addq	$0x8, %rsi\n\t"
    "jmp .L7386\n\t"
    ".L73c5:\n\t"
    "testb	$0x2, 0x8(%r12)\n\t"
    "je .L7573\n\t"
    "jmp .L8337\n\t"
    ".L73d6:\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L7573\n\t"
    "movl	$0x400000, %ecx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L7573\n\t"
    "movl	(%r12), %r9d\n\t"
    "movl	$0x400000, %ecx\n\t"
    "leaq	.Lqs_11(%rip), %rdx\n\t"
    "leaq	.L__FUNCTION__.InstallQemuFwCfgTables(%rip), %r8\n\t"
    "callq DebugPrint\n\t"
    "jmp .L7573\n\t"
    ".L7416:\n\t"
    "orb	$0x2, 0x20(%rbx)\n\t"
    "movq	0x68(%rsp), %r14\n\t"
    "jmp .L756e\n\t"
    ".L7424:\n\t"
    "leaq	0x4(%r12), %rsi\n\t"
    "movq	%r13, %rcx\n\t"
    "movq	%rsi, %rdx\n\t"
    "callq OrderedCollectionFind\n\t"
    "testq	%rax, %rax\n\t"
    "je .L76ae\n\t"
    "movq	%rax, %rcx\n\t"
    "callq OrderedCollectionUserStruct\n\t"
    "movq	%rax, %rdi\n\t"
    "movq	0x38(%rax), %rax\n\t"
    "movl	0x40(%r12), %ecx\n\t"
    "subq	%rcx, %rax\n\t"
    "jb .L7464\n\t"
    "movl	0x3c(%r12), %edx\n\t"
    "cmpq	%rdx, %rax\n\t"
    "jae .L7843\n\t"
    ".L7464:\n\t"
    "callq DebugPrintEnabled\n\t"
    "movq	%r15, %rdi\n\t"
    "testb	%al, %al\n\t"
    "je .L72e0\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "movq	%r15, %rdi\n\t"
    "testb	%al, %al\n\t"
    "je .L72e0\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "leaq	.Lqs_30(%rip), %rdx\n\t"
    "jmp .L76df\n\t"
    ".L749a:\n\t"
    "cmpl	$0x1001, 0x3c(%r12)\n\t"
    "jb .L757c\n\t"
    "callq DebugPrintEnabled\n\t"
    "leaq	-0x15(%r15), %rdi\n\t"
    "testb	%al, %al\n\t"
    "je .L72e0\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "leaq	-0x15(%r15), %rdi\n\t"
    "testb	%al, %al\n\t"
    "je .L72e0\n\t"
    "movl	0x3c(%r12), %r9d\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "leaq	.Lqs_19(%rip), %rdx\n\t"
    "leaq	.L__FUNCTION__.ProcessCmdAllocate(%rip), %r8\n\t"
    "callq DebugPrint\n\t"
    "leaq	-0x15(%r15), %rdi\n\t"
    "jmp .L72e0\n\t"
    ".L74f6:\n\t"
    "movb	$0x0, (%rax,%rcx)\n\t"
    "jmp .L7573\n\t"
    ".L74fc:\n\t"
    "movb	$0x0, (%rax,%rcx)\n\t"
    "leaq	0xd0(%rsp), %rsi\n\t"
    ".L7508:\n\t"
    "movq	%rsi, %rcx\n\t"
    "callq PopulatePciCrsFirmwareData\n\t"
    "leaq	0x100(%rsp), %rdi\n\t"
    "movq	%rbx, %rsi\n\t"
    "callq FilterPciCrsWhitelist\n\t"
    "leaq	0x104(%rsp), %rsi\n\t"
    "pushq	$0xc\n\t"
    "popq	%rdi\n\t"
    ".L752b:\n\t"
    "cmpq	$0x10, %rdi\n\t"
    "je .L7565\n\t"
    "movl	-0x4(%r12,%rdi,8), %ecx\n\t"
    "addq	0x40(%r13), %rcx\n\t"
    "leaq	-0x4(%rsi), %rdx\n\t"
    "pushq	$0x4\n\t"
    "popq	%rbx\n\t"
    "movq	%rbx, %r8\n\t"
    "callq CopyMem\n\t"
    "movl	(%r12,%rdi,8), %ecx\n\t"
    "addq	0x40(%r13), %rcx\n\t"
    "movq	%rsi, %rdx\n\t"
    "movq	%rbx, %r8\n\t"
    "callq CopyMem\n\t"
    "incq	%rdi\n\t"
    "addq	$0x8, %rsi\n\t"
    "jmp .L752b\n\t"
    ".L7565:\n\t"
    "movq	0x70(%rsp), %rax\n\t"
    "orb	$0x1, 0x20(%rax)\n\t"
    ".L756e:\n\t"
    "movq	0x60(%rsp), %r13\n\t"
    ".L7573:\n\t"
    "subq	$-0x80, %r12\n\t"
    "jmp .L6b71\n\t"
    ".L757c:\n\t"
    "leaq	0x4(%r12), %rsi\n\t"
    "movq	%rsi, %rcx\n\t"
    "leaq	0xa0(%rsp), %rdx\n\t"
    "leaq	0xd0(%rsp), %r8\n\t"
    "callq QemuFwCfgFindFile\n\t"
    "testq	%rax, %rax\n\t"
    "js .L77fc\n\t"
    "movq	0xd0(%rsp), %rax\n\t"
    "movq	%rax, %rbx\n\t"
    "shrq	$0xc, %rbx\n\t"
    "andl	$0xfff, %eax\n\t"
    "cmpq	$0x1, %rax\n\t"
    "sbbq	$-0x1, %rbx\n\t"
    "orq	$-0x1, 0x78(%rsp)\n\t"
    "movq	0xc0(%rsp), %rcx\n\t"
    "movq	%rsi, %rdx\n\t"
    "callq OrderedCollectionFind\n\t"
    "testq	%rax, %rax\n\t"
    "je .L75e9\n\t"
    "movl	$0x80000000, %eax\n\t"
    "addq	$0x7fffffff, %rax\n\t"
    "movq	%rax, 0x78(%rsp)\n\t"
    ".L75e9:\n\t"
    "movq	gBS(%rip), %rax\n\t"
    "pushq	$0x1\n\t"
    "popq	%rcx\n\t"
    "pushq	$0xa\n\t"
    "popq	%rdx\n\t"
    "movq	%rbx, %r8\n\t"
    "leaq	0x78(%rsp), %r9\n\t"
    "callq	*0x28(%rax)\n\t"
    "testq	%rax, %rax\n\t"
    "js .L7a17\n\t"
    "pushq	$0x50\n\t"
    "popq	%rcx\n\t"
    "callq AllocatePool\n\t"
    "testq	%rax, %rax\n\t"
    "je .L7a1f\n\t"
    "movq	%rax, %r13\n\t"
    "movq	%rax, %rcx\n\t"
    "movq	%rsi, %rdx\n\t"
    "pushq	$0x38\n\t"
    "popq	%r8\n\t"
    "callq CopyMem\n\t"
    "movq	0xd0(%rsp), %rax\n\t"
    "movq	%rax, 0x38(%r13)\n\t"
    "movq	0x78(%rsp), %rax\n\t"
    "movq	%rax, 0x40(%r13)\n\t"
    "movb	$0x1, 0x48(%r13)\n\t"
    "movq	0x60(%rsp), %rcx\n\t"
    "xorl	%edx, %edx\n\t"
    "movq	%r13, %r8\n\t"
    "callq OrderedCollectionInsert\n\t"
    "movq	%rax, %rdi\n\t"
    "leaq	-0x4(%r15), %rax\n\t"
    "cmpq	%rax, %rdi\n\t"
    "jne .L7a28\n\t"
    "callq DebugPrintEnabled\n\t"
    "movq	%r15, %rdi\n\t"
    "testb	%al, %al\n\t"
    "je .L7aeb\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "movq	%r15, %rdi\n\t"
    "testb	%al, %al\n\t"
    "je .L7aeb\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "leaq	.Lqs_21(%rip), %rdx\n\t"
    "leaq	.L__FUNCTION__.ProcessCmdAllocate(%rip), %r8\n\t"
    "movq	%rsi, %r9\n\t"
    "callq DebugPrint\n\t"
    "movq	%r15, %rdi\n\t"
    "jmp .L7aeb\n\t"
    ".L76ae:\n\t"
    "callq DebugPrintEnabled\n\t"
    "movq	%r15, %rdi\n\t"
    "testb	%al, %al\n\t"
    "je .L72e0\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "movq	%r15, %rdi\n\t"
    "testb	%al, %al\n\t"
    "je .L72e0\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "leaq	.Lqs_29(%rip), %rdx\n\t"
    ".L76df:\n\t"
    "leaq	.L__FUNCTION__.ProcessCmdDumpBytes(%rip), %r8\n\t"
    "movq	%rsi, %r9\n\t"
    "jmp .L77f2\n\t"
    ".L76ee:\n\t"
    "movq	%r14, %rsi\n\t"
    "leaq	0x4(%r12), %rdx\n\t"
    "leaq	0x3c(%r12), %rbx\n\t"
    "movq	%r13, %rcx\n\t"
    "callq OrderedCollectionFind\n\t"
    "movq	%rax, %rdi\n\t"
    "movq	%r13, %rcx\n\t"
    "movq	%rbx, %rdx\n\t"
    "callq OrderedCollectionFind\n\t"
    "testq	%rdi, %rdi\n\t"
    "je .L77ad\n\t"
    "movq	%rax, %r14\n\t"
    "testq	%rax, %rax\n\t"
    "je .L77ad\n\t"
    "movq	%rdi, %rcx\n\t"
    "callq OrderedCollectionUserStruct\n\t"
    "movq	%rax, %r13\n\t"
    "movq	%r14, %rcx\n\t"
    "callq OrderedCollectionUserStruct\n\t"
    "movzbl	0x78(%r12), %r8d\n\t"
    "leal	-0x1(%r8), %ecx\n\t"
    "movl	%r8d, %edx\n\t"
    "xorb	%cl, %dl\n\t"
    "cmpb	%cl, %dl\n\t"
    "setbe	%cl\n\t"
    "movq	%rax, %r14\n\t"
    "testb	$0xf, %r8b\n\t"
    "sete	%al\n\t"
    "orb	%cl, %al\n\t"
    "jne .L7772\n\t"
    "movq	0x38(%r13), %rax\n\t"
    "subq	%r8, %rax\n\t"
    "jb .L7772\n\t"
    "movl	0x74(%r12), %edi\n\t"
    "cmpq	%rdi, %rax\n\t"
    "jae .L7b0f\n\t"
    ".L7772:\n\t"
    "callq DebugPrintEnabled\n\t"
    "movq	%r15, %rdi\n\t"
    "testb	%al, %al\n\t"
    "movq	0x60(%rsp), %r13\n\t"
    "movq	%rsi, %r14\n\t"
    "je .L72e0\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "movq	%r15, %rdi\n\t"
    "testb	%al, %al\n\t"
    "je .L72e0\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "leaq	.Lqs_24(%rip), %rdx\n\t"
    "jmp .L77e6\n\t"
    ".L77ad:\n\t"
    "callq DebugPrintEnabled\n\t"
    "movq	%r15, %rdi\n\t"
    "testb	%al, %al\n\t"
    "movq	%rsi, %r14\n\t"
    "je .L72e0\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "movq	%r15, %rdi\n\t"
    "testb	%al, %al\n\t"
    "je .L72e0\n\t"
    "movq	%rbx, 0x20(%rsp)\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "leaq	.Lqs_23(%rip), %rdx\n\t"
    ".L77e6:\n\t"
    "leaq	.L__FUNCTION__.ProcessCmdAddPointer(%rip), %r8\n\t"
    "leaq	0x4(%r12), %r9\n\t"
    ".L77f2:\n\t"
    "callq DebugPrint\n\t"
    "jmp .L72dd\n\t"
    ".L77fc:\n\t"
    "movq	%rax, %rdi\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L72e0\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L72e0\n\t"
    "movq	%rdi, 0x20(%rsp)\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "leaq	.Lqs_20(%rip), %rdx\n\t"
    "leaq	.L__FUNCTION__.ProcessCmdAllocate(%rip), %r8\n\t"
    "movq	%rsi, %r9\n\t"
    "callq DebugPrint\n\t"
    "jmp .L72e0\n\t"
    ".L7843:\n\t"
    "addq	0x40(%rdi), %rdx\n\t"
    "leaq	0xd0(%rsp), %rsi\n\t"
    "movq	%rsi, %rcx\n\t"
    "pushq	$0x4\n\t"
    "popq	%r8\n\t"
    "callq CopyMem\n\t"
    "movb	$0x0, 0xd4(%rsp)\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "pushq	$0x40\n\t"
    "popq	%r13\n\t"
    "je .L788e\n\t"
    "movq	%r13, %rcx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L788e\n\t"
    "movq	%r13, %rcx\n\t"
    "leaq	.Lqs_52(%rip), %rdx\n\t"
    "movq	%rsi, %r8\n\t"
    "callq DebugPrint\n\t"
    ".L788e:\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L78b2\n\t"
    "movq	%r13, %rcx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L78b2\n\t"
    "movq	%r13, %rcx\n\t"
    "leaq	.Lqs_53(%rip), %rdx\n\t"
    "callq DebugPrint\n\t"
    ".L78b2:\n\t"
    "movq	0x40(%rdi), %rsi\n\t"
    "movslq	0x3c(%r12), %rdi\n\t"
    "movl	0x40(%r12), %eax\n\t"
    "leal	(%rax,%rdi), %ecx\n\t"
    "movl	%ecx, 0x90(%rsp)\n\t"
    "leal	(%rax,%rdi), %ecx\n\t"
    "addl	$-0x7, %ecx\n\t"
    "movslq	%ecx, %rcx\n\t"
    "movq	%rcx, 0x70(%rsp)\n\t"
    "shll	$0x3, %eax\n\t"
    "pushq	$0x40\n\t"
    "popq	%rbx\n\t"
    "subl	%eax, %ebx\n\t"
    ".L78e0:\n\t"
    "cmpq	0x70(%rsp), %rdi\n\t"
    "jge .L796c\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L7960\n\t"
    "movq	%r13, %rcx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L7960\n\t"
    "movzbl	(%rsi,%rdi), %r8d\n\t"
    "movzbl	0x1(%rsi,%rdi), %r9d\n\t"
    "movzbl	0x2(%rsi,%rdi), %eax\n\t"
    "movzbl	0x3(%rsi,%rdi), %ecx\n\t"
    "movzbl	0x4(%rsi,%rdi), %edx\n\t"
    "movzbl	0x5(%rsi,%rdi), %r10d\n\t"
    "movzbl	0x6(%rsi,%rdi), %r11d\n\t"
    "movq	%r14, %r13\n\t"
    "movzbl	0x7(%rsi,%rdi), %r14d\n\t"
    "movl	%r14d, 0x48(%rsp)\n\t"
    "movq	%r13, %r14\n\t"
    "pushq	$0x40\n\t"
    "popq	%r13\n\t"
    "movl	%r11d, 0x40(%rsp)\n\t"
    "movl	%r10d, 0x38(%rsp)\n\t"
    "movl	%edx, 0x30(%rsp)\n\t"
    "movl	%ecx, 0x28(%rsp)\n\t"
    "movl	%eax, 0x20(%rsp)\n\t"
    "movq	%r13, %rcx\n\t"
    "leaq	.Lqs_54(%rip), %rdx\n\t"
    "callq DebugPrint\n\t"
    ".L7960:\n\t"
    "addq	$0x8, %rdi\n\t"
    "addl	$0x40, %ebx\n\t"
    "jmp .L78e0\n\t"
    ".L796c:\n\t"
    "cmpl	%edi, 0x90(%rsp)\n\t"
    "jle .L79e4\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L79e4\n\t"
    "movq	%r13, %rcx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L79e4\n\t"
    "movslq	%ebx, %rdx\n\t"
    "leaq	.Lqs_54(%rip), %rax\n\t"
    "addq	%rax, %rdx\n\t"
    "movzbl	(%rsi,%rdi), %r8d\n\t"
    "movzbl	0x1(%rsi,%rdi), %r9d\n\t"
    "movzbl	0x2(%rsi,%rdi), %eax\n\t"
    "movzbl	0x3(%rsi,%rdi), %ecx\n\t"
    "movzbl	0x4(%rsi,%rdi), %r10d\n\t"
    "movzbl	0x5(%rsi,%rdi), %r11d\n\t"
    "movzbl	0x6(%rsi,%rdi), %ebx\n\t"
    "movzbl	0x7(%rsi,%rdi), %esi\n\t"
    "movl	%esi, 0x48(%rsp)\n\t"
    "movl	%ebx, 0x40(%rsp)\n\t"
    "movl	%r11d, 0x38(%rsp)\n\t"
    "movl	%r10d, 0x30(%rsp)\n\t"
    "movl	%ecx, 0x28(%rsp)\n\t"
    "movl	%eax, 0x20(%rsp)\n\t"
    "movq	%r13, %rcx\n\t"
    "callq DebugPrint\n\t"
    ".L79e4:\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "movq	0x60(%rsp), %r13\n\t"
    "je .L7a10\n\t"
    "pushq	$0x40\n\t"
    "popq	%rsi\n\t"
    "movq	%rsi, %rcx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L7a10\n\t"
    "movq	%rsi, %rcx\n\t"
    "leaq	.Lqs_55(%rip), %rdx\n\t"
    "callq DebugPrint\n\t"
    ".L7a10:\n\t"
    "xorl	%edi, %edi\n\t"
    "jmp .L72e0\n\t"
    ".L7a17:\n\t"
    "movq	%rax, %rdi\n\t"
    "jmp .L7b05\n\t"
    ".L7a1f:\n\t"
    "leaq	-0xf(%r15), %rdi\n\t"
    "jmp .L7af3\n\t"
    ".L7a28:\n\t"
    "testq	%rdi, %rdi\n\t"
    "js .L7aeb\n\t"
    "movl	0xa0(%rsp), %ecx\n\t"
    "callq QemuFwCfgSelectItem\n\t"
    "movq	0xd0(%rsp), %rcx\n\t"
    "movq	0x40(%r13), %rdx\n\t"
    "callq QemuFwCfgReadBytes\n\t"
    "movq	0x38(%r13), %rax\n\t"
    "movq	0x40(%r13), %rcx\n\t"
    "addq	%rax, %rcx\n\t"
    "shlq	$0xc, %rbx\n\t"
    "subq	%rax, %rbx\n\t"
    "movq	%rbx, %rdx\n\t"
    "callq ZeroMem\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L7abf\n\t"
    "movl	$0x400000, %ecx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L7abf\n\t"
    "movl	0x3c(%r12), %eax\n\t"
    "movzbl	0x40(%r12), %ecx\n\t"
    "movq	0x38(%r13), %rdx\n\t"
    "movq	0x40(%r13), %r8\n\t"
    "movq	%r8, 0x38(%rsp)\n\t"
    "movq	%rdx, 0x30(%rsp)\n\t"
    "movl	%ecx, 0x28(%rsp)\n\t"
    "movl	%eax, 0x20(%rsp)\n\t"
    "movl	$0x400000, %ecx\n\t"
    "leaq	.Lqs_22(%rip), %rdx\n\t"
    "leaq	.L__FUNCTION__.ProcessCmdAllocate(%rip), %r8\n\t"
    "movq	%rsi, %r9\n\t"
    "callq DebugPrint\n\t"
    ".L7abf:\n\t"
    "movq	0x38(%r13), %rax\n\t"
    "movq	0x40(%r13), %rcx\n\t"
    "movq	%rax, 0x28(%rsp)\n\t"
    "movq	%rcx, 0x20(%rsp)\n\t"
    "pushq	$0x1\n\t"
    "popq	%rcx\n\t"
    "pushq	$0xa\n\t"
    "popq	%rdx\n\t"
    "leaq	.Lqs_9(%rip), %r8\n\t"
    "pushq	$0x9\n\t"
    "popq	%r9\n\t"
    "callq TpmMeasureAndLogData\n\t"
    "xorl	%edi, %edi\n\t"
    "jmp .L7b05\n\t"
    ".L7aeb:\n\t"
    "movq	%r13, %rcx\n\t"
    "callq FreePool\n\t"
    ".L7af3:\n\t"
    "movq	gBS(%rip), %rax\n\t"
    "movq	0x78(%rsp), %rcx\n\t"
    "movq	%rbx, %rdx\n\t"
    "callq	*0x30(%rax)\n\t"
    ".L7b05:\n\t"
    "movq	0x60(%rsp), %r13\n\t"
    "jmp .L72e0\n\t"
    ".L7b0f:\n\t"
    "addq	0x40(%r13), %rdi\n\t"
    "andq	$0x0, 0xd0(%rsp)\n\t"
    "leaq	0xd0(%rsp), %rcx\n\t"
    "movq	%rdi, %rdx\n\t"
    "callq CopyMem\n\t"
    "movq	0xd0(%rsp), %rax\n\t"
    "cmpq	0x38(%r14), %rax\n\t"
    "jae .L7bd8\n\t"
    "callq DebugAssertEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L7b69\n\t"
    "movq	0x38(%r14), %rax\n\t"
    "addq	0x40(%r14), %rax\n\t"
    "jae .L7b69\n\t"
    "movl	$0x2d8, %edx\n\t"
    "leaq	.Lqs_14(%rip), %rcx\n\t"
    "leaq	.Lqs_26(%rip), %r8\n\t"
    "callq DebugAssert\n\t"
    ".L7b69:\n\t"
    "movq	0xd0(%rsp), %rcx\n\t"
    "addq	0x40(%r14), %rcx\n\t"
    "movq	%rcx, 0xd0(%rsp)\n\t"
    "movzbl	0x78(%r12), %edx\n\t"
    "cmpq	$0x7, %rdx\n\t"
    "ja .L7c1b\n\t"
    "shll	$0x3, %edx\n\t"
    "callq RShiftU64\n\t"
    "testq	%rax, %rax\n\t"
    "je .L7c16\n\t"
    "callq DebugPrintEnabled\n\t"
    "movq	%r15, %rdi\n\t"
    "testb	%al, %al\n\t"
    "movq	0x60(%rsp), %r13\n\t"
    "movq	%rsi, %r14\n\t"
    "je .L72e0\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "movq	%r15, %rdi\n\t"
    "testb	%al, %al\n\t"
    "je .L72e0\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "leaq	.Lqs_27(%rip), %rdx\n\t"
    "jmp .L77e6\n\t"
    ".L7bd8:\n\t"
    "callq DebugPrintEnabled\n\t"
    "movq	%r15, %rdi\n\t"
    "testb	%al, %al\n\t"
    "movq	0x60(%rsp), %r13\n\t"
    "movq	%rsi, %r14\n\t"
    "je .L72e0\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "movq	%r15, %rdi\n\t"
    "testb	%al, %al\n\t"
    "je .L72e0\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "leaq	.Lqs_25(%rip), %rdx\n\t"
    "jmp .L77e6\n\t"
    ".L7c16:\n\t"
    "movb	0x78(%r12), %dl\n\t"
    ".L7c1b:\n\t"
    "movzbl	%dl, %r8d\n\t"
    "movq	%rdi, %rcx\n\t"
    "leaq	0xd0(%rsp), %rdx\n\t"
    "callq CopyMem\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L7c7b\n\t"
    "movl	$0x400000, %ecx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L7c7b\n\t"
    "movl	0x74(%r12), %eax\n\t"
    "movzbl	0x78(%r12), %ecx\n\t"
    "movl	%ecx, 0x30(%rsp)\n\t"
    "movl	%eax, 0x28(%rsp)\n\t"
    "movq	%rbx, 0x20(%rsp)\n\t"
    "movl	$0x400000, %ecx\n\t"
    "leaq	.Lqs_28(%rip), %rdx\n\t"
    "leaq	.L__FUNCTION__.ProcessCmdAddPointer(%rip), %r8\n\t"
    "leaq	0x4(%r12), %r9\n\t"
    "callq DebugPrint\n\t"
    ".L7c7b:\n\t"
    "xorl	%edi, %edi\n\t"
    "movq	0x60(%rsp), %r13\n\t"
    "movq	%rsi, %r14\n\t"
    "jmp .L72e0\n\t"
    ".L7c8a:\n\t"
    "addq	$-0xf, %r15\n\t"
    "jmp .L8062\n\t"
    ".L7c93:\n\t"
    "addq	$-0xf, %r15\n\t"
    "xorl	%ebx, %ebx\n\t"
    "jmp .L87a5\n\t"
    ".L7c9e:\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L804d\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "movq	0x98(%rsp), %r12\n\t"
    "je .L8055\n\t"
    "leaq	.Lqs_16(%rip), %rdx\n\t"
    "leaq	.L__FUNCTION__.CollectAllocationsRestrictedTo32Bit(%rip), %r8\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "callq DebugPrint\n\t"
    "jmp .L8055\n\t"
    ".L7ce2:\n\t"
    "xorl	%ebx, %ebx\n\t"
    "movq	%rax, %r15\n\t"
    "movq	0x98(%rsp), %r12\n\t"
    "jmp .L87bf\n\t"
    ".L7cf4:\n\t"
    "movl	$0x400, %ecx\n\t"
    "callq AllocatePool\n\t"
    "movq	%rax, 0x80(%rsp)\n\t"
    "testq	%rax, %rax\n\t"
    "je .L80d2\n\t"
    "leaq	PointerCompare(%rip), %rcx\n\t"
    "movq	%rcx, %rdx\n\t"
    "callq OrderedCollectionInit\n\t"
    "testq	%rax, %rax\n\t"
    "je .L8157\n\t"
    "movq	%rax, 0x90(%rsp)\n\t"
    "xorl	%ebx, %ebx\n\t"
    "leaq	-0x16(%r15), %rax\n\t"
    "movq	%rax, 0x88(%rsp)\n\t"
    "movq	0x58(%rsp), %rdi\n\t"
    "movq	%r14, 0x68(%rsp)\n\t"
    ".L7d47:\n\t"
    "movl	%ebx, %r12d\n\t"
    "cmpq	%rbp, %rdi\n\t"
    "jae .L8182\n\t"
    "cmpl	$0x2, (%rdi)\n\t"
    "jne .L8041\n\t"
    "movq	%rbx, 0x70(%rsp)\n\t"
    "cmpl	$0x80, %ebx\n\t"
    "ja .L8822\n\t"
    "leaq	0x4(%rdi), %rdx\n\t"
    "movq	%r13, %rcx\n\t"
    "callq OrderedCollectionFind\n\t"
    "movq	%rax, %rsi\n\t"
    "leaq	0x3c(%rdi), %rbx\n\t"
    "movq	%r13, %rcx\n\t"
    "movq	%rbx, %rdx\n\t"
    "callq OrderedCollectionFind\n\t"
    "movq	%rax, %r14\n\t"
    "movq	%rsi, %rcx\n\t"
    "callq OrderedCollectionUserStruct\n\t"
    "movq	%rax, %r13\n\t"
    "movq	%r14, %rcx\n\t"
    "callq OrderedCollectionUserStruct\n\t"
    "movq	%rax, %rsi\n\t"
    "movl	0x74(%rdi), %edx\n\t"
    "addq	0x40(%r13), %rdx\n\t"
    "andq	$0x0, 0x78(%rsp)\n\t"
    "movzbl	0x78(%rdi), %r8d\n\t"
    "leaq	0x78(%rsp), %rcx\n\t"
    "callq CopyMem\n\t"
    "movq	0x40(%rsi), %r14\n\t"
    "callq DebugAssertEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L7dec\n\t"
    "cmpq	%r14, 0x78(%rsp)\n\t"
    "jae .L7dec\n\t"
    "movl	$0x6a4, %edx\n\t"
    "leaq	.Lqs_14(%rip), %rcx\n\t"
    "leaq	.Lqs_56(%rip), %r8\n\t"
    "callq DebugAssert\n\t"
    ".L7dec:\n\t"
    "addq	0x38(%rsi), %r14\n\t"
    "callq DebugAssertEnabled\n\t"
    "movq	0x78(%rsp), %r8\n\t"
    "testb	%al, %al\n\t"
    "je .L7e27\n\t"
    "cmpq	%r14, %r8\n\t"
    "movq	0x60(%rsp), %r13\n\t"
    "jb .L7e2c\n\t"
    "movl	$0x6a6, %edx\n\t"
    "leaq	.Lqs_14(%rip), %rcx\n\t"
    "leaq	.Lqs_57(%rip), %r8\n\t"
    "callq DebugAssert\n\t"
    "movq	0x78(%rsp), %r8\n\t"
    "jmp .L7e2c\n\t"
    ".L7e27:\n\t"
    "movq	0x60(%rsp), %r13\n\t"
    ".L7e2c:\n\t"
    "movq	0x90(%rsp), %rcx\n\t"
    "leaq	0xd0(%rsp), %rdx\n\t"
    "callq OrderedCollectionInsert\n\t"
    "testq	%rax, %rax\n\t"
    "js .L7fef\n\t"
    "subq	0x78(%rsp), %r14\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L7e90\n\t"
    "movl	$0x400000, %ecx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L7e90\n\t"
    "movq	0x78(%rsp), %rax\n\t"
    "movq	%r14, 0x28(%rsp)\n\t"
    "movq	%rax, 0x20(%rsp)\n\t"
    "movl	$0x400000, %ecx\n\t"
    "leaq	.Lqs_59(%rip), %rdx\n\t"
    "leaq	.L__FUNCTION__.Process2ndPassCmdAddPointer(%rip), %r8\n\t"
    "movq	%rbx, %r9\n\t"
    "callq DebugPrint\n\t"
    ".L7e90:\n\t"
    "cmpq	$0x40, %r14\n\t"
    "jb .L7eec\n\t"
    "movq	0x78(%rsp), %rbx\n\t"
    "movl	0x4(%rbx), %eax\n\t"
    "cmpq	$0x40, %rax\n\t"
    "jb .L7eec\n\t"
    "movl	$0x0, %r8d\n\t"
    "cmpq	%rax, %r14\n\t"
    "jb .L7eef\n\t"
    "cmpl	$0x53434146, (%rbx)\n\t"
    "jne .L7eec\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L7ee6\n\t"
    "movl	$0x400000, %ecx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L7ee6\n\t"
    "movl	0x4(%rbx), %r9d\n\t"
    "movl	$0x400000, %ecx\n\t"
    "leaq	.Lqs_60(%rip), %rdx\n\t"
    "movq	%rbx, %r8\n\t"
    "callq DebugPrint\n\t"
    ".L7ee6:\n\t"
    "movl	0x4(%rbx), %r8d\n\t"
    "jmp .L7eef\n\t"
    ".L7eec:\n\t"
    "xorl	%r8d, %r8d\n\t"
    ".L7eef:\n\t"
    "testq	%r8, %r8\n\t"
    "jne .L7f79\n\t"
    "cmpq	$0x24, %r14\n\t"
    "jb .L7f79\n\t"
    "movq	0x78(%rsp), %rbx\n\t"
    "movl	0x4(%rbx), %edx\n\t"
    "cmpq	$0x24, %rdx\n\t"
    "jb .L7fbc\n\t"
    "cmpq	%rdx, %r14\n\t"
    "jb .L7fbc\n\t"
    "movq	%rbx, %rcx\n\t"
    "callq CalculateSum8\n\t"
    "testb	%al, %al\n\t"
    "jne .L7fbc\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L7f58\n\t"
    "movl	$0x400000, %ecx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L7f58\n\t"
    "movl	0x4(%rbx), %r9d\n\t"
    "movl	$0x400000, %ecx\n\t"
    "leaq	.Lqs_60(%rip), %rdx\n\t"
    "movq	%rbx, %r8\n\t"
    "callq DebugPrint\n\t"
    ".L7f58:\n\t"
    "movl	(%rbx), %eax\n\t"
    "cmpl	$0x54445352, %eax\n\t"
    "movq	0x68(%rsp), %r14\n\t"
    "je .L803c\n\t"
    "cmpl	$0x54445358, %eax\n\t"
    "je .L803c\n\t"
    "movl	0x4(%rbx), %r8d\n\t"
    ".L7f79:\n\t"
    "testq	%r8, %r8\n\t"
    "je .L7fbc\n\t"
    "movq	0x70(%rsp), %rbx\n\t"
    "cmpl	$0x80, %ebx\n\t"
    "je .L88db\n\t"
    "movq	0x78(%rsp), %rdx\n\t"
    "movq	0x80(%rsp), %rax\n\t"
    "leaq	(%rax,%r12,8), %r9\n\t"
    "movq	0x50(%rsp), %rcx\n\t"
    "callq	*(%rcx)\n\t"
    "testq	%rax, %rax\n\t"
    "movq	0x68(%rsp), %r14\n\t"
    "js .L8916\n\t"
    "incl	%ebx\n\t"
    "jmp .L8041\n\t"
    ".L7fbc:\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L7fe4\n\t"
    "movl	$0x400000, %ecx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L7fe4\n\t"
    "movl	$0x400000, %ecx\n\t"
    "leaq	.Lqs_61(%rip), %rdx\n\t"
    "callq DebugPrint\n\t"
    ".L7fe4:\n\t"
    "movb	$0x0, 0x48(%rsi)\n\t"
    "movq	0x68(%rsp), %r14\n\t"
    "jmp .L803c\n\t"
    ".L7fef:\n\t"
    "leaq	-0x4(%r15), %rcx\n\t"
    "cmpq	%rcx, %rax\n\t"
    "jne .L8815\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "movq	0x68(%rsp), %r14\n\t"
    "je .L803c\n\t"
    "movl	$0x400000, %ecx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "movq	0x70(%rsp), %rbx\n\t"
    "je .L8041\n\t"
    "movq	0x78(%rsp), %r9\n\t"
    "movl	$0x400000, %ecx\n\t"
    "leaq	.Lqs_58(%rip), %rdx\n\t"
    "leaq	.L__FUNCTION__.Process2ndPassCmdAddPointer(%rip), %r8\n\t"
    "callq DebugPrint\n\t"
    "jmp .L8041\n\t"
    ".L803c:\n\t"
    "movq	0x70(%rsp), %rbx\n\t"
    ".L8041:\n\t"
    "subq	$-0x80, %rdi\n\t"
    "jmp .L7d47\n\t"
    ".L804a:\n\t"
    "movq	%rax, %r15\n\t"
    ".L804d:\n\t"
    "movq	0x98(%rsp), %r12\n\t"
    ".L8055:\n\t"
    "movq	0xc0(%rsp), %rdi\n\t"
    "callq ReleaseAllocationsRestrictedTo32Bit\n\t"
    ".L8062:\n\t"
    "xorl	%ebx, %ebx\n\t"
    "jmp .L87cc\n\t"
    ".L8069:\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L85c0\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L85c0\n\t"
    "leaq	.Lqs_37(%rip), %rdx\n\t"
    ".L808f:\n\t"
    "leaq	.L__FUNCTION__.ProcessCmdAddPciHoles(%rip), %r8\n\t"
    "jmp .L8427\n\t"
    ".L809b:\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L816b\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "movq	0x60(%rsp), %r13\n\t"
    "je .L85c0\n\t"
    "leaq	.Lqs_37(%rip), %rdx\n\t"
    ".L80c6:\n\t"
    "leaq	.L__FUNCTION__.ProcessCmdAddPciRootStage1(%rip), %r8\n\t"
    "jmp .L8427\n\t"
    ".L80d2:\n\t"
    "addq	$-0xf, %r15\n\t"
    "jmp .L85c0\n\t"
    ".L80db:\n\t"
    "movl	$0x0, 0x50(%rsp)\n\t"
    "movq	%rdi, %r15\n\t"
    "jmp .L85cd\n\t"
    ".L80eb:\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L85c0\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L85c0\n\t"
    "leaq	.Lqs_30(%rip), %rdx\n\t"
    "jmp .L83c6\n\t"
    ".L8116:\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L8499\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "movq	0x60(%rsp), %r13\n\t"
    "je .L85c0\n\t"
    "leaq	.Lqs_24(%rip), %rdx\n\t"
    "leaq	.L__FUNCTION__.ProcessCmdWritePointer(%rip), %r8\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "movq	0x70(%rsp), %r9\n\t"
    "jmp .L842f\n\t"
    ".L8157:\n\t"
    "addq	$-0xf, %r15\n\t"
    "movq	%r15, %r12\n\t"
    "movq	0x80(%rsp), %rbp\n\t"
    "jmp .L888f\n\t"
    ".L816b:\n\t"
    "movl	$0x0, 0x50(%rsp)\n\t"
    "movq	0x58(%rsp), %rax\n\t"
    "movq	0x60(%rsp), %r13\n\t"
    "jmp .L85cd\n\t"
    ".L8182:\n\t"
    "movq	%rbx, 0x70(%rsp)\n\t"
    "leaq	0xa0(%rsp), %rcx\n\t"
    "andq	$0x0, (%rcx)\n\t"
    "movq	gBS(%rip), %rax\n\t"
    "leaq	gQemuAcpiTableNotifyProtocolGuid(%rip), %rdx\n\t"
    "xorl	%r8d, %r8d\n\t"
    "xorl	%r9d, %r9d\n\t"
    "callq	*0x80(%rax)\n\t"
    "movq	%rax, 0x88(%rsp)\n\t"
    "testq	%rax, %rax\n\t"
    "js .L8822\n\t"
    "movq	0xb0(%rsp), %rdi\n\t"
    "testq	%rdi, %rdi\n\t"
    "movq	0x50(%rsp), %rbx\n\t"
    "movq	0x80(%rsp), %rbp\n\t"
    "je .L81f7\n\t"
    "callq TransferS3ContextToBootScript\n\t"
    "movq	%rax, 0x88(%rsp)\n\t"
    "testq	%rax, %rax\n\t"
    "js .L88b7\n\t"
    "andq	$0x0, 0xb0(%rsp)\n\t"
    ".L81f7:\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L8846\n\t"
    "pushq	$0x40\n\t"
    "popq	%rcx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "movq	0x90(%rsp), %rbx\n\t"
    "movq	0x88(%rsp), %r12\n\t"
    "je .L8856\n\t"
    "leaq	.Lqs_12(%rip), %rdx\n\t"
    "leaq	.L__FUNCTION__.InstallQemuFwCfgTables(%rip), %r8\n\t"
    "pushq	$0x40\n\t"
    "popq	%rcx\n\t"
    "movq	0x70(%rsp), %r9\n\t"
    "callq DebugPrint\n\t"
    "jmp .L8856\n\t"
    ".L8244:\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L85c0\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L85c0\n\t"
    "leaq	.Lqs_16(%rip), %rdx\n\t"
    "jmp .L8562\n\t"
    ".L826f:\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L85c0\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L85c0\n\t"
    "leaq	.Lqs_16(%rip), %rdx\n\t"
    "leaq	.L__FUNCTION__.ProcessCmdAddPciRootStage1(%rip), %r8\n\t"
    "jmp .L8569\n\t"
    ".L82a1:\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L85c0\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L85c0\n\t"
    "leaq	.Lqs_16(%rip), %rdx\n\t"
    "leaq	.L__FUNCTION__.ProcessCmdAddPciRootStage2(%rip), %r8\n\t"
    "jmp .L8569\n\t"
    ".L82d3:\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L85c0\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L85c0\n\t"
    "leaq	.Lqs_16(%rip), %rdx\n\t"
    "leaq	.L__FUNCTION__.ProcessCmdAddPciHoles(%rip), %r8\n\t"
    "jmp .L8569\n\t"
    ".L8305:\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L85c0\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L85c0\n\t"
    "leaq	.Lqs_16(%rip), %rdx\n\t"
    "leaq	.L__FUNCTION__.ProcessCmdAddChecksum(%rip), %r8\n\t"
    "jmp .L8569\n\t"
    ".L8337:\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L8575\n\t"
    "pushq	$0x40\n\t"
    "popq	%rcx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L8575\n\t"
    "movb	$0x1, %al\n\t"
    "movl	%eax, 0x50(%rsp)\n\t"
    "leaq	.Lqs_10(%rip), %rdx\n\t"
    "leaq	.L__FUNCTION__.InstallQemuFwCfgTables(%rip), %r8\n\t"
    "pushq	$0x40\n\t"
    "popq	%rcx\n\t"
    "callq DebugPrint\n\t"
    "jmp .L85c8\n\t"
    ".L8375:\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L85c0\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L85c0\n\t"
    "leaq	.Lqs_29(%rip), %rdx\n\t"
    "jmp .L80c6\n\t"
    ".L83a0:\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L85c0\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L85c0\n\t"
    "leaq	.Lqs_29(%rip), %rdx\n\t"
    ".L83c6:\n\t"
    "leaq	.L__FUNCTION__.ProcessCmdAddChecksum(%rip), %r8\n\t"
    "jmp .L8427\n\t"
    ".L83cf:\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L85c0\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L85c0\n\t"
    "leaq	.Lqs_29(%rip), %rdx\n\t"
    "jmp .L808f\n\t"
    ".L83fa:\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L85c0\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L85c0\n\t"
    "leaq	.Lqs_29(%rip), %rdx\n\t"
    "leaq	.L__FUNCTION__.ProcessCmdAddPciRootStage2(%rip), %r8\n\t"
    ".L8427:\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "movq	%rsi, %r9\n\t"
    ".L842f:\n\t"
    "callq DebugPrint\n\t"
    "jmp .L85c0\n\t"
    ".L8439:\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L85c0\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L85c0\n\t"
    "movzbl	0x74(%r12), %r8d\n\t"
    "jmp .L84c8\n\t"
    ".L8460:\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L8499\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L8499\n\t"
    "movq	%r13, 0x20(%rsp)\n\t"
    "leaq	.Lqs_32(%rip), %rdx\n\t"
    "leaq	.L__FUNCTION__.ProcessCmdWritePointer(%rip), %r8\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "movq	0x70(%rsp), %r9\n\t"
    "callq DebugPrint\n\t"
    ".L8499:\n\t"
    "movq	0x60(%rsp), %r13\n\t"
    "jmp .L85c0\n\t"
    ".L84a3:\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L85c0\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L85c0\n\t"
    "movzbl	0x7c(%r12), %r8d\n\t"
    ".L84c8:\n\t"
    "leaq	.Lqs_47(%rip), %rdx\n\t"
    "jmp .L852b\n\t"
    ".L84d1:\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L85c0\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L85c0\n\t"
    "movzbl	0x7c(%r12), %r8d\n\t"
    "leaq	.Lqs_48(%rip), %rdx\n\t"
    "jmp .L852b\n\t"
    ".L84ff:\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L85c0\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L85c0\n\t"
    "movzbl	0x74(%r12), %r8d\n\t"
    "leaq	.Lqs_51(%rip), %rdx\n\t"
    ".L852b:\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "callq DebugPrint\n\t"
    "jmp .L85c0\n\t"
    ".L853a:\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L85b6\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "movq	0x60(%rsp), %r13\n\t"
    "movq	0x68(%rsp), %r14\n\t"
    "je .L85c0\n\t"
    "leaq	.Lqs_33(%rip), %rdx\n\t"
    ".L8562:\n\t"
    "leaq	.L__FUNCTION__.ProcessCmdWritePointer(%rip), %r8\n\t"
    ".L8569:\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "callq DebugPrint\n\t"
    "jmp .L85c0\n\t"
    ".L8575:\n\t"
    "movb	$0x1, %al\n\t"
    "movl	%eax, 0x50(%rsp)\n\t"
    "jmp .L85c8\n\t"
    ".L857d:\n\t"
    "movq	%rax, %r15\n\t"
    "jmp .L85b6\n\t"
    ".L8582:\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L85b6\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L85b6\n\t"
    "leaq	.Lqs_35(%rip), %rdx\n\t"
    "leaq	.L__FUNCTION__.ProcessCmdWritePointer(%rip), %r8\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "movq	0x70(%rsp), %r9\n\t"
    "callq DebugPrint\n\t"
    ".L85b6:\n\t"
    "movq	0x60(%rsp), %r13\n\t"
    "movq	0x68(%rsp), %r14\n\t"
    ".L85c0:\n\t"
    "movl	$0x0, 0x50(%rsp)\n\t"
    ".L85c8:\n\t"
    "movq	0x58(%rsp), %rax\n\t"
    ".L85cd:\n\t"
    "leaq	0xcc(%rsp), %rsi\n\t"
    "leaq	0xd0(%rsp), %rdi\n\t"
    "leaq	0x78(%rsp), %rbp\n\t"
    ".L85e2:\n\t"
    "cmpq	%rax, %r14\n\t"
    "jbe .L86da\n\t"
    "movq	%r14, %rbx\n\t"
    "addq	$-0x80, %r14\n\t"
    "cmpl	$0x4, -0x80(%rbx)\n\t"
    "jne .L85e2\n\t"
    "movq	%r14, %r12\n\t"
    "leaq	-0x7c(%rbx), %r13\n\t"
    "movq	%r13, %rcx\n\t"
    "movq	%rsi, %rdx\n\t"
    "movq	%rdi, %r8\n\t"
    "callq QemuFwCfgFindFile\n\t"
    "movq	%rax, %r14\n\t"
    "callq DebugAssertEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L8661\n\t"
    "testq	%r14, %r14\n\t"
    "jns .L8661\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L8649\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L8649\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "leaq	.Lqs_64(%rip), %rdx\n\t"
    "movq	%r14, %r8\n\t"
    "callq DebugPrint\n\t"
    ".L8649:\n\t"
    "movl	$0x628, %edx\n\t"
    "leaq	.Lqs_14(%rip), %rcx\n\t"
    "leaq	.Lqs_65(%rip), %r8\n\t"
    "callq DebugAssert\n\t"
    ".L8661:\n\t"
    "andq	$0x0, 0x78(%rsp)\n\t"
    "movl	0xcc(%rsp), %ecx\n\t"
    "callq QemuFwCfgSelectItem\n\t"
    "movl	-0xc(%rbx), %ecx\n\t"
    "callq QemuFwCfgSkipBytes\n\t"
    "movzbl	-0x4(%rbx), %ecx\n\t"
    "movq	%rbp, %rdx\n\t"
    "callq QemuFwCfgWriteBytes\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L86c8\n\t"
    "movl	$0x400000, %ecx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L86c8\n\t"
    "movl	-0xc(%rbx), %eax\n\t"
    "movzbl	-0x4(%rbx), %ecx\n\t"
    "movl	%ecx, 0x28(%rsp)\n\t"
    "movl	%eax, 0x20(%rsp)\n\t"
    "movl	$0x400000, %ecx\n\t"
    "leaq	.Lqs_66(%rip), %rdx\n\t"
    "leaq	.L__FUNCTION__.UndoCmdWritePointer(%rip), %r8\n\t"
    "movq	%r13, %r9\n\t"
    "callq DebugPrint\n\t"
    ".L86c8:\n\t"
    "movq	0x58(%rsp), %rax\n\t"
    "movq	0x60(%rsp), %r13\n\t"
    "movq	%r12, %r14\n\t"
    "jmp .L85e2\n\t"
    ".L86da:\n\t"
    "movb	$0x1, %bpl\n\t"
    ".L86dd:\n\t"
    "movq	%r13, %rcx\n\t"
    "callq OrderedCollectionMin\n\t"
    "movq	%rax, %r12\n\t"
    "leaq	0xd0(%rsp), %rsi\n\t"
    "leaq	.Lqs_13(%rip), %rdi\n\t"
    "leaq	.L__FUNCTION__.InstallQemuFwCfgTables(%rip), %rbx\n\t"
    ".L86fe:\n\t"
    "testq	%r12, %r12\n\t"
    "je .L8799\n\t"
    "movq	%r12, %rcx\n\t"
    "callq OrderedCollectionNext\n\t"
    "movq	%rax, %r14\n\t"
    "movq	%r13, %rcx\n\t"
    "movq	%r12, %rdx\n\t"
    "movq	%rsi, %r8\n\t"
    "callq OrderedCollectionDelete\n\t"
    "movq	0xd0(%rsp), %r12\n\t"
    "testb	%bpl, %bpl\n\t"
    "jne .L8735\n\t"
    "cmpb	$0x0, 0x48(%r12)\n\t"
    "je .L8789\n\t"
    ".L8735:\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L875f\n\t"
    "movl	$0x400000, %ecx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L875f\n\t"
    "movl	$0x400000, %ecx\n\t"
    "movq	%rdi, %rdx\n\t"
    "movq	%rbx, %r8\n\t"
    "movq	%r12, %r9\n\t"
    "callq DebugPrint\n\t"
    ".L875f:\n\t"
    "movq	gBS(%rip), %rax\n\t"
    "movq	0x38(%r12), %r8\n\t"
    "movq	0x40(%r12), %rcx\n\t"
    "movq	%r8, %rdx\n\t"
    "shrq	$0xc, %rdx\n\t"
    "andl	$0xfff, %r8d\n\t"
    "cmpq	$0x1, %r8\n\t"
    "sbbq	$-0x1, %rdx\n\t"
    "callq	*0x30(%rax)\n\t"
    ".L8789:\n\t"
    "movq	%r12, %rcx\n\t"
    "callq FreePool\n\t"
    "movq	%r14, %r12\n\t"
    "jmp .L86fe\n\t"
    ".L8799:\n\t"
    "movq	%r13, %rcx\n\t"
    "callq OrderedCollectionUninit\n\t"
    "movl	0x50(%rsp), %ebx\n\t"
    ".L87a5:\n\t"
    "movq	0xb0(%rsp), %rdi\n\t"
    "testq	%rdi, %rdi\n\t"
    "movq	0x98(%rsp), %r12\n\t"
    "je .L87bf\n\t"
    "callq ReleaseS3Context\n\t"
    ".L87bf:\n\t"
    "movq	0xc0(%rsp), %rdi\n\t"
    "callq ReleaseAllocationsRestrictedTo32Bit\n\t"
    ".L87cc:\n\t"
    "movq	0x58(%rsp), %rcx\n\t"
    "callq FreePool\n\t"
    ".L87d6:\n\t"
    "movq	%r12, %rcx\n\t"
    "callq FreePool\n\t"
    "callq DebugAssertEnabled\n\t"
    "testb	%al, %al\n\t"
    "sete	%al\n\t"
    "testq	%r15, %r15\n\t"
    "setns	%cl\n\t"
    "orb	%bl, %cl\n\t"
    "orb	%al, %cl\n\t"
    "jne .L690a\n\t"
    "leaq	.Lqs_14(%rip), %rcx\n\t"
    "leaq	.Lqs_15(%rip), %r8\n\t"
    "movl	$0x9e7, %edx\n\t"
    "callq DebugAssert\n\t"
    "jmp .L690a\n\t"
    ".L8815:\n\t"
    "movq	%rax, 0x88(%rsp)\n\t"
    "movq	0x68(%rsp), %r14\n\t"
    ".L8822:\n\t"
    "movq	0x50(%rsp), %rbx\n\t"
    "movq	0x80(%rsp), %rbp\n\t"
    ".L882f:\n\t"
    "cmpl	$0x0, 0x70(%rsp)\n\t"
    "jle .L8846\n\t"
    ".L8836:\n\t"
    "movq	-0x8(%rbp,%r12,8), %rdx\n\t"
    "movq	%rbx, %rcx\n\t"
    "callq	*0x8(%rbx)\n\t"
    "decq	%r12\n\t"
    "jne .L8836\n\t"
    ".L8846:\n\t"
    "movq	0x90(%rsp), %rbx\n\t"
    "movq	0x88(%rsp), %r12\n\t"
    ".L8856:\n\t"
    "movq	%rbx, %rcx\n\t"
    "callq OrderedCollectionMin\n\t"
    "movq	%rax, %rsi\n\t"
    ".L8861:\n\t"
    "testq	%rsi, %rsi\n\t"
    "je .L8884\n\t"
    "movq	%rsi, %rcx\n\t"
    "callq OrderedCollectionNext\n\t"
    "movq	%rax, %rdi\n\t"
    "movq	%rbx, %rcx\n\t"
    "movq	%rsi, %rdx\n\t"
    "xorl	%r8d, %r8d\n\t"
    "callq OrderedCollectionDelete\n\t"
    "movq	%rdi, %rsi\n\t"
    "jmp .L8861\n\t"
    ".L8884:\n\t"
    "movq	%rbx, %rcx\n\t"
    "callq OrderedCollectionUninit\n\t"
    "movq	%r12, %r15\n\t"
    ".L888f:\n\t"
    "movq	%rbp, %rcx\n\t"
    "callq FreePool\n\t"
    "movl	$0x0, 0x50(%rsp)\n\t"
    "movl	$0x0, %ebp\n\t"
    "testq	%r12, %r12\n\t"
    "movq	0x58(%rsp), %rax\n\t"
    "js .L85cd\n\t"
    "jmp .L86dd\n\t"
    ".L88b7:\n\t"
    "movq	gBS(%rip), %rax\n\t"
    "movq	0xa0(%rsp), %rcx\n\t"
    "leaq	gQemuAcpiTableNotifyProtocolGuid(%rip), %rdx\n\t"
    "xorl	%r8d, %r8d\n\t"
    "callq	*0x90(%rax)\n\t"
    "jmp .L882f\n\t"
    ".L88db:\n\t"
    "callq DebugPrintEnabled\n\t"
    "addq	$-0xf, %r15\n\t"
    "testb	%al, %al\n\t"
    "je .L894e\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L894e\n\t"
    "leaq	.Lqs_62(%rip), %rdx\n\t"
    "leaq	.L__FUNCTION__.Process2ndPassCmdAddPointer(%rip), %r8\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "movl	$0x80, %r9d\n\t"
    "callq DebugPrint\n\t"
    "jmp .L894e\n\t"
    ".L8916:\n\t"
    "movq	%rax, %rsi\n\t"
    "callq DebugPrintEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L894b\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "callq DebugPrintLevelEnabled\n\t"
    "testb	%al, %al\n\t"
    "je .L894b\n\t"
    "leaq	.Lqs_63(%rip), %rdx\n\t"
    "leaq	.L__FUNCTION__.Process2ndPassCmdAddPointer(%rip), %r8\n\t"
    "movl	$0x80000000, %ecx\n\t"
    "movq	%rsi, %r9\n\t"
    "callq DebugPrint\n\t"
    ".L894b:\n\t"
    "movq	%rsi, %r15\n\t"
    ".L894e:\n\t"
    "movq	0x60(%rsp), %r13\n\t"
    "movq	0x68(%rsp), %r14\n\t"
    "movq	0x50(%rsp), %rbx\n\t"
    "movq	0x80(%rsp), %rbp\n\t"
    "movq	0xd0(%rsp), %rdx\n\t"
    "movq	0x90(%rsp), %rcx\n\t"
    "xorl	%r8d, %r8d\n\t"
    "callq OrderedCollectionDelete\n\t"
    "movq	%r15, 0x88(%rsp)\n\t"
    "jmp .L882f\n\t"
    ".section .rodata.InstallQemuFwCfgTables,\"a\",@progbits\n\t"
    ".p2align 2, 0x0\n\t"
    ".Lqtbl0:\n\t"
    ".long .L6b9d-.Lqtbl0\n\t"
    ".long .L73c5-.Lqtbl0\n\t"
    ".long .L6e7e-.Lqtbl0\n\t"
    ".long .L72f3-.Lqtbl0\n\t"
    ".long .L6d68-.Lqtbl0\n\t"
    ".Lqtbl1:\n\t"
    ".long .L6d1f-.Lqtbl1\n\t"
    ".long .L7294-.Lqtbl1\n\t"
    ".long .L6db1-.Lqtbl1\n\t"
    ".long .L70c2-.Lqtbl1\n\t"
    ".section .rodata.str1.1,\"aMS\",@progbits,1\n\t"
    ".Lqs_64:\n\t"
    ".byte 0x0a, 0x41, 0x53, 0x53, 0x45, 0x52, 0x54, 0x5f, 0x52, 0x45, 0x54, 0x55, 0x52, 0x4e, 0x5f, 0x45, 0x52, 0x52, 0x4f, 0x52, 0x20, 0x28, 0x53, 0x74, 0x61, 0x74, 0x75, 0x73, 0x20, 0x3d, 0x20, 0x25, 0x72, 0x29, 0x0a, 0x00\n\t"
    ".Lqs_65:\n\t"
    ".byte 0x21, 0x28, 0x28, 0x28, 0x49, 0x4e, 0x54, 0x4e, 0x29, 0x28, 0x52, 0x45, 0x54, 0x55, 0x52, 0x4e, 0x5f, 0x53, 0x54, 0x41, 0x54, 0x55, 0x53, 0x29, 0x28, 0x53, 0x74, 0x61, 0x74, 0x75, 0x73, 0x29, 0x29, 0x20, 0x3c, 0x20, 0x30, 0x29, 0x00\n\t"
    ".Lqs_15:\n\t"
    ".byte 0x21, 0x28, 0x28, 0x28, 0x49, 0x4e, 0x54, 0x4e, 0x29, 0x28, 0x52, 0x45, 0x54, 0x55, 0x52, 0x4e, 0x5f, 0x53, 0x54, 0x41, 0x54, 0x55, 0x53, 0x29, 0x28, 0x53, 0x74, 0x61, 0x74, 0x75, 0x73, 0x29, 0x29, 0x20, 0x3c, 0x20, 0x30, 0x29, 0x20, 0x7c, 0x7c, 0x20, 0x43, 0x6f, 0x6d, 0x70, 0x61, 0x72, 0x65, 0x4f, 0x6e, 0x6c, 0x79, 0x00\n\t"
    ".Lqs_7:\n\t"
    ".byte 0x25, 0x61, 0x3a, 0x20, 0x22, 0x65, 0x74, 0x63, 0x2f, 0x74, 0x61, 0x62, 0x6c, 0x65, 0x2d, 0x6c, 0x6f, 0x61, 0x64, 0x65, 0x72, 0x22, 0x20, 0x68, 0x61, 0x73, 0x20, 0x69, 0x6e, 0x76, 0x61, 0x6c, 0x69, 0x64, 0x20, 0x73, 0x69, 0x7a, 0x65, 0x20, 0x30, 0x78, 0x25, 0x4c, 0x78, 0x0a, 0x00\n\t"
    ".Lqs_10:\n\t"
    ".byte 0x25, 0x61, 0x3a, 0x20, 0x41, 0x63, 0x70, 0x69, 0x20, 0x43, 0x6f, 0x6d, 0x70, 0x61, 0x72, 0x65, 0x20, 0x4f, 0x6e, 0x6c, 0x79, 0x0a, 0x00\n\t"
    ".Lqs_22:\n\t"
    ".byte 0x25, 0x61, 0x3a, 0x20, 0x46, 0x69, 0x6c, 0x65, 0x3d, 0x22, 0x25, 0x61, 0x22, 0x20, 0x41, 0x6c, 0x69, 0x67, 0x6e, 0x6d, 0x65, 0x6e, 0x74, 0x3d, 0x30, 0x78, 0x25, 0x78, 0x20, 0x5a, 0x6f, 0x6e, 0x65, 0x3d, 0x25, 0x64, 0x20, 0x53, 0x69, 0x7a, 0x65, 0x3d, 0x30, 0x78, 0x25, 0x4c, 0x78, 0x20, 0x41, 0x64, 0x64, 0x72, 0x65, 0x73, 0x73, 0x3d, 0x30, 0x78, 0x25, 0x4c, 0x78, 0x0a, 0x00\n\t"
    ".Lqs_31:\n\t"
    ".byte 0x25, 0x61, 0x3a, 0x20, 0x46, 0x69, 0x6c, 0x65, 0x3d, 0x22, 0x25, 0x61, 0x22, 0x20, 0x52, 0x65, 0x73, 0x75, 0x6c, 0x74, 0x4f, 0x66, 0x66, 0x73, 0x65, 0x74, 0x3d, 0x30, 0x78, 0x25, 0x78, 0x20, 0x53, 0x74, 0x61, 0x72, 0x74, 0x3d, 0x30, 0x78, 0x25, 0x78, 0x20, 0x4c, 0x65, 0x6e, 0x67, 0x74, 0x68, 0x3d, 0x30, 0x78, 0x25, 0x78, 0x0a, 0x00\n\t"
    ".Lqs_63:\n\t"
    ".byte 0x25, 0x61, 0x3a, 0x20, 0x49, 0x6e, 0x73, 0x74, 0x61, 0x6c, 0x6c, 0x41, 0x63, 0x70, 0x69, 0x54, 0x61, 0x62, 0x6c, 0x65, 0x28, 0x29, 0x3a, 0x20, 0x25, 0x72, 0x0a, 0x00\n\t"
    ".Lqs_36:\n\t"
    ".byte 0x25, 0x61, 0x3a, 0x20, 0x50, 0x6f, 0x69, 0x6e, 0x74, 0x65, 0x72, 0x46, 0x69, 0x6c, 0x65, 0x3d, 0x22, 0x25, 0x61, 0x22, 0x20, 0x50, 0x6f, 0x69, 0x6e, 0x74, 0x65, 0x65, 0x46, 0x69, 0x6c, 0x65, 0x3d, 0x22, 0x25, 0x61, 0x22, 0x20, 0x50, 0x6f, 0x69, 0x6e, 0x74, 0x65, 0x72, 0x4f, 0x66, 0x66, 0x73, 0x65, 0x74, 0x3d, 0x30, 0x78, 0x25, 0x78, 0x20, 0x50, 0x6f, 0x69, 0x6e, 0x74, 0x65, 0x65, 0x4f, 0x66, 0x66, 0x73, 0x65, 0x74, 0x3d, 0x30, 0x78, 0x25, 0x78, 0x20, 0x50, 0x6f, 0x69, 0x6e, 0x74, 0x65, 0x72, 0x53, 0x69, 0x7a, 0x65, 0x3d, 0x25, 0x64, 0x0a, 0x00\n\t"
    ".Lqs_28:\n\t"
    ".byte 0x25, 0x61, 0x3a, 0x20, 0x50, 0x6f, 0x69, 0x6e, 0x74, 0x65, 0x72, 0x46, 0x69, 0x6c, 0x65, 0x3d, 0x22, 0x25, 0x61, 0x22, 0x20, 0x50, 0x6f, 0x69, 0x6e, 0x74, 0x65, 0x65, 0x46, 0x69, 0x6c, 0x65, 0x3d, 0x22, 0x25, 0x61, 0x22, 0x20, 0x50, 0x6f, 0x69, 0x6e, 0x74, 0x65, 0x72, 0x4f, 0x66, 0x66, 0x73, 0x65, 0x74, 0x3d, 0x30, 0x78, 0x25, 0x78, 0x20, 0x50, 0x6f, 0x69, 0x6e, 0x74, 0x65, 0x72, 0x53, 0x69, 0x7a, 0x65, 0x3d, 0x25, 0x64, 0x0a, 0x00\n\t"
    ".Lqs_66:\n\t"
    ".byte 0x25, 0x61, 0x3a, 0x20, 0x50, 0x6f, 0x69, 0x6e, 0x74, 0x65, 0x72, 0x46, 0x69, 0x6c, 0x65, 0x3d, 0x22, 0x25, 0x61, 0x22, 0x20, 0x50, 0x6f, 0x69, 0x6e, 0x74, 0x65, 0x72, 0x4f, 0x66, 0x66, 0x73, 0x65, 0x74, 0x3d, 0x30, 0x78, 0x25, 0x78, 0x20, 0x50, 0x6f, 0x69, 0x6e, 0x74, 0x65, 0x72, 0x53, 0x69, 0x7a, 0x65, 0x3d, 0x25, 0x64, 0x0a, 0x00\n\t"
    ".Lqs_58:\n\t"
    ".byte 0x25, 0x61, 0x3a, 0x20, 0x50, 0x6f, 0x69, 0x6e, 0x74, 0x65, 0x72, 0x56, 0x61, 0x6c, 0x75, 0x65, 0x3d, 0x30, 0x78, 0x25, 0x4c, 0x78, 0x20, 0x61, 0x6c, 0x72, 0x65, 0x61, 0x64, 0x79, 0x20, 0x70, 0x72, 0x6f, 0x63, 0x65, 0x73, 0x73, 0x65, 0x64, 0x2c, 0x20, 0x73, 0x6b, 0x69, 0x70, 0x70, 0x69, 0x6e, 0x67, 0x2e, 0x0a, 0x00\n\t"
    ".Lqs_20:\n\t"
    ".byte 0x25, 0x61, 0x3a, 0x20, 0x51, 0x65, 0x6d, 0x75, 0x46, 0x77, 0x43, 0x66, 0x67, 0x46, 0x69, 0x6e, 0x64, 0x46, 0x69, 0x6c, 0x65, 0x28, 0x22, 0x25, 0x61, 0x22, 0x29, 0x3a, 0x20, 0x25, 0x72, 0x0a, 0x00\n\t"
    ".Lqs_62:\n\t"
    ".byte 0x25, 0x61, 0x3a, 0x20, 0x63, 0x61, 0x6e, 0x27, 0x74, 0x20, 0x69, 0x6e, 0x73, 0x74, 0x61, 0x6c, 0x6c, 0x20, 0x6d, 0x6f, 0x72, 0x65, 0x20, 0x74, 0x68, 0x61, 0x6e, 0x20, 0x25, 0x64, 0x20, 0x74, 0x61, 0x62, 0x6c, 0x65, 0x73, 0x0a, 0x00\n\t"
    ".Lqs_59:\n\t"
    ".byte 0x25, 0x61, 0x3a, 0x20, 0x63, 0x68, 0x65, 0x63, 0x6b, 0x69, 0x6e, 0x67, 0x20, 0x66, 0x6f, 0x72, 0x20, 0x41, 0x43, 0x50, 0x49, 0x20, 0x68, 0x65, 0x61, 0x64, 0x65, 0x72, 0x20, 0x69, 0x6e, 0x20, 0x22, 0x25, 0x61, 0x22, 0x20, 0x61, 0x74, 0x20, 0x30, 0x78, 0x25, 0x4c, 0x78, 0x20, 0x28, 0x72, 0x65, 0x6d, 0x61, 0x69, 0x6e, 0x69, 0x6e, 0x67, 0x3a, 0x20, 0x30, 0x78, 0x25, 0x4c, 0x78, 0x29, 0x3a, 0x20, 0x00\n\t"
    ".Lqs_21:\n\t"
    ".byte 0x25, 0x61, 0x3a, 0x20, 0x64, 0x75, 0x70, 0x6c, 0x69, 0x63, 0x61, 0x74, 0x65, 0x64, 0x20, 0x66, 0x69, 0x6c, 0x65, 0x20, 0x22, 0x25, 0x61, 0x22, 0x0a, 0x00\n\t"
    ".Lqs_13:\n\t"
    ".byte 0x25, 0x61, 0x3a, 0x20, 0x66, 0x72, 0x65, 0x65, 0x69, 0x6e, 0x67, 0x20, 0x22, 0x25, 0x61, 0x22, 0x0a, 0x00\n\t"
    ".Lqs_12:\n\t"
    ".byte 0x25, 0x61, 0x3a, 0x20, 0x69, 0x6e, 0x73, 0x74, 0x61, 0x6c, 0x6c, 0x65, 0x64, 0x20, 0x25, 0x64, 0x20, 0x74, 0x61, 0x62, 0x6c, 0x65, 0x73, 0x0a, 0x00\n\t"
    ".Lqs_33:\n\t"
    ".byte 0x25, 0x61, 0x3a, 0x20, 0x69, 0x6e, 0x76, 0x61, 0x6c, 0x69, 0x64, 0x20, 0x50, 0x6f, 0x69, 0x6e, 0x74, 0x65, 0x65, 0x4f, 0x66, 0x66, 0x73, 0x65, 0x74, 0x0a, 0x00\n\t"
    ".Lqs_29:\n\t"
    ".byte 0x25, 0x61, 0x3a, 0x20, 0x69, 0x6e, 0x76, 0x61, 0x6c, 0x69, 0x64, 0x20, 0x62, 0x6c, 0x6f, 0x62, 0x20, 0x72, 0x65, 0x66, 0x65, 0x72, 0x65, 0x6e, 0x63, 0x65, 0x20, 0x22, 0x25, 0x61, 0x22, 0x0a, 0x00\n\t"
    ".Lqs_23:\n\t"
    ".byte 0x25, 0x61, 0x3a, 0x20, 0x69, 0x6e, 0x76, 0x61, 0x6c, 0x69, 0x64, 0x20, 0x62, 0x6c, 0x6f, 0x62, 0x20, 0x72, 0x65, 0x66, 0x65, 0x72, 0x65, 0x6e, 0x63, 0x65, 0x28, 0x73, 0x29, 0x20, 0x22, 0x25, 0x61, 0x22, 0x20, 0x2f, 0x20, 0x22, 0x25, 0x61, 0x22, 0x0a, 0x00\n\t"
    ".Lqs_30:\n\t"
    ".byte 0x25, 0x61, 0x3a, 0x20, 0x69, 0x6e, 0x76, 0x61, 0x6c, 0x69, 0x64, 0x20, 0x63, 0x68, 0x65, 0x63, 0x6b, 0x73, 0x75, 0x6d, 0x20, 0x72, 0x61, 0x6e, 0x67, 0x65, 0x20, 0x69, 0x6e, 0x20, 0x22, 0x25, 0x61, 0x22, 0x0a, 0x00\n\t"
    ".Lqs_32:\n\t"
    ".byte 0x25, 0x61, 0x3a, 0x20, 0x69, 0x6e, 0x76, 0x61, 0x6c, 0x69, 0x64, 0x20, 0x66, 0x77, 0x5f, 0x63, 0x66, 0x67, 0x20, 0x66, 0x69, 0x6c, 0x65, 0x20, 0x6f, 0x72, 0x20, 0x62, 0x6c, 0x6f, 0x62, 0x20, 0x72, 0x65, 0x66, 0x65, 0x72, 0x65, 0x6e, 0x63, 0x65, 0x20, 0x22, 0x25, 0x61, 0x22, 0x20, 0x2f, 0x20, 0x22, 0x25, 0x61, 0x22, 0x0a, 0x00\n\t"
    ".Lqs_37:\n\t"
    ".byte 0x25, 0x61, 0x3a, 0x20, 0x69, 0x6e, 0x76, 0x61, 0x6c, 0x69, 0x64, 0x20, 0x6f, 0x66, 0x66, 0x73, 0x65, 0x74, 0x73, 0x20, 0x69, 0x6e, 0x20, 0x22, 0x25, 0x61, 0x22, 0x0a, 0x00\n\t"
    ".Lqs_24:\n\t"
    ".byte 0x25, 0x61, 0x3a, 0x20, 0x69, 0x6e, 0x76, 0x61, 0x6c, 0x69, 0x64, 0x20, 0x70, 0x6f, 0x69, 0x6e, 0x74, 0x65, 0x72, 0x20, 0x6c, 0x6f, 0x63, 0x61, 0x74, 0x69, 0x6f, 0x6e, 0x20, 0x6f, 0x72, 0x20, 0x73, 0x69, 0x7a, 0x65, 0x20, 0x69, 0x6e, 0x20, 0x22, 0x25, 0x61, 0x22, 0x0a, 0x00\n\t"
    ".Lqs_25:\n\t"
    ".byte 0x25, 0x61, 0x3a, 0x20, 0x69, 0x6e, 0x76, 0x61, 0x6c, 0x69, 0x64, 0x20, 0x70, 0x6f, 0x69, 0x6e, 0x74, 0x65, 0x72, 0x20, 0x76, 0x61, 0x6c, 0x75, 0x65, 0x20, 0x69, 0x6e, 0x20, 0x22, 0x25, 0x61, 0x22, 0x0a, 0x00\n\t"
    ".Lqs_16:\n\t"
    ".byte 0x25, 0x61, 0x3a, 0x20, 0x6d, 0x61, 0x6c, 0x66, 0x6f, 0x72, 0x6d, 0x65, 0x64, 0x20, 0x66, 0x69, 0x6c, 0x65, 0x20, 0x6e, 0x61, 0x6d, 0x65, 0x0a, 0x00\n\t"
    ".Lqs_35:\n\t"
    ".byte 0x25, 0x61, 0x3a, 0x20, 0x70, 0x6f, 0x69, 0x6e, 0x74, 0x65, 0x72, 0x20, 0x76, 0x61, 0x6c, 0x75, 0x65, 0x20, 0x75, 0x6e, 0x72, 0x65, 0x70, 0x72, 0x65, 0x73, 0x65, 0x6e, 0x74, 0x61, 0x62, 0x6c, 0x65, 0x20, 0x69, 0x6e, 0x20, 0x22, 0x25, 0x61, 0x22, 0x0a, 0x00\n\t"
    ".Lqs_27:\n\t"
    ".byte 0x25, 0x61, 0x3a, 0x20, 0x72, 0x65, 0x6c, 0x6f, 0x63, 0x61, 0x74, 0x65, 0x64, 0x20, 0x70, 0x6f, 0x69, 0x6e, 0x74, 0x65, 0x72, 0x20, 0x76, 0x61, 0x6c, 0x75, 0x65, 0x20, 0x75, 0x6e, 0x72, 0x65, 0x70, 0x72, 0x65, 0x73, 0x65, 0x6e, 0x74, 0x61, 0x62, 0x6c, 0x65, 0x20, 0x69, 0x6e, 0x20, 0x22, 0x25, 0x61, 0x22, 0x0a, 0x00\n\t"
    ".Lqs_17:\n\t"
    ".byte 0x25, 0x61, 0x3a, 0x20, 0x72, 0x65, 0x73, 0x74, 0x72, 0x69, 0x63, 0x74, 0x69, 0x6e, 0x67, 0x20, 0x62, 0x6c, 0x6f, 0x62, 0x20, 0x22, 0x25, 0x61, 0x22, 0x20, 0x66, 0x72, 0x6f, 0x6d, 0x20, 0x36, 0x34, 0x2d, 0x62, 0x69, 0x74, 0x20, 0x61, 0x6c, 0x6c, 0x6f, 0x63, 0x61, 0x74, 0x69, 0x6f, 0x6e, 0x0a, 0x00\n\t"
    ".Lqs_11:\n\t"
    ".byte 0x25, 0x61, 0x3a, 0x20, 0x75, 0x6e, 0x6b, 0x6e, 0x6f, 0x77, 0x6e, 0x20, 0x6c, 0x6f, 0x61, 0x64, 0x65, 0x72, 0x20, 0x63, 0x6f, 0x6d, 0x6d, 0x61, 0x6e, 0x64, 0x3a, 0x20, 0x30, 0x78, 0x25, 0x78, 0x0a, 0x00\n\t"
    ".Lqs_19:\n\t"
    ".byte 0x25, 0x61, 0x3a, 0x20, 0x75, 0x6e, 0x73, 0x75, 0x70, 0x70, 0x6f, 0x72, 0x74, 0x65, 0x64, 0x20, 0x61, 0x6c, 0x69, 0x67, 0x6e, 0x6d, 0x65, 0x6e, 0x74, 0x20, 0x30, 0x78, 0x25, 0x78, 0x0a, 0x00\n\t"
    ".Lqs_18:\n\t"
    ".byte 0x28, 0x28, 0x42, 0x4f, 0x4f, 0x4c, 0x45, 0x41, 0x4e, 0x29, 0x28, 0x30, 0x3d, 0x3d, 0x31, 0x29, 0x29, 0x00\n\t"
    ".Lqs_26:\n\t"
    ".byte 0x28, 0x55, 0x49, 0x4e, 0x54, 0x4e, 0x29, 0x42, 0x6c, 0x6f, 0x62, 0x32, 0x2d, 0x3e, 0x42, 0x61, 0x73, 0x65, 0x20, 0x3c, 0x3d, 0x20, 0x30, 0x78, 0x46, 0x46, 0x46, 0x46, 0x46, 0x46, 0x46, 0x46, 0x46, 0x46, 0x46, 0x46, 0x46, 0x46, 0x46, 0x46, 0x55, 0x4c, 0x4c, 0x20, 0x2d, 0x20, 0x42, 0x6c, 0x6f, 0x62, 0x32, 0x2d, 0x3e, 0x53, 0x69, 0x7a, 0x65, 0x00\n\t"
    ".Lqs_34:\n\t"
    ".byte 0x28, 0x55, 0x49, 0x4e, 0x54, 0x4e, 0x29, 0x50, 0x6f, 0x69, 0x6e, 0x74, 0x65, 0x65, 0x42, 0x6c, 0x6f, 0x62, 0x2d, 0x3e, 0x42, 0x61, 0x73, 0x65, 0x20, 0x3c, 0x3d, 0x20, 0x30, 0x78, 0x46, 0x46, 0x46, 0x46, 0x46, 0x46, 0x46, 0x46, 0x46, 0x46, 0x46, 0x46, 0x46, 0x46, 0x46, 0x46, 0x55, 0x4c, 0x4c, 0x20, 0x2d, 0x20, 0x50, 0x6f, 0x69, 0x6e, 0x74, 0x65, 0x65, 0x42, 0x6c, 0x6f, 0x62, 0x2d, 0x3e, 0x53, 0x69, 0x7a, 0x65, 0x00\n\t"
    ".Lqs_54:\n\t"
    ".byte 0x30, 0x78, 0x25, 0x30, 0x32, 0x78, 0x2c, 0x20, 0x30, 0x78, 0x25, 0x30, 0x32, 0x78, 0x2c, 0x20, 0x30, 0x78, 0x25, 0x30, 0x32, 0x78, 0x2c, 0x20, 0x30, 0x78, 0x25, 0x30, 0x32, 0x78, 0x2c, 0x20, 0x30, 0x78, 0x25, 0x30, 0x32, 0x78, 0x2c, 0x20, 0x30, 0x78, 0x25, 0x30, 0x32, 0x78, 0x2c, 0x20, 0x30, 0x78, 0x25, 0x30, 0x32, 0x78, 0x2c, 0x20, 0x30, 0x78, 0x25, 0x30, 0x32, 0x78, 0x2c, 0x0a, 0x00\n\t"
    ".Lqs_9:\n\t"
    ".byte 0x41, 0x43, 0x50, 0x49, 0x20, 0x44, 0x41, 0x54, 0x41, 0x00\n\t"
    ".Lqs_52:\n\t"
    ".byte 0x41, 0x43, 0x50, 0x49, 0x3a, 0x20, 0x44, 0x75, 0x6d, 0x70, 0x69, 0x6e, 0x67, 0x20, 0x25, 0x61, 0x0a, 0x00\n\t"
    ".Lqs_53:\n\t"
    ".byte 0x42, 0x65, 0x67, 0x69, 0x6e, 0x20, 0x44, 0x75, 0x6d, 0x70, 0x20, 0x42, 0x79, 0x74, 0x65, 0x73, 0x0a, 0x00\n\t"
    ".L__FUNCTION__.CollectAllocationsRestrictedTo32Bit:\n\t"
    ".byte 0x43, 0x6f, 0x6c, 0x6c, 0x65, 0x63, 0x74, 0x41, 0x6c, 0x6c, 0x6f, 0x63, 0x61, 0x74, 0x69, 0x6f, 0x6e, 0x73, 0x52, 0x65, 0x73, 0x74, 0x72, 0x69, 0x63, 0x74, 0x65, 0x64, 0x54, 0x6f, 0x33, 0x32, 0x42, 0x69, 0x74, 0x00\n\t"
    ".Lqs_48:\n\t"
    ".byte 0x44, 0x75, 0x70, 0x6c, 0x69, 0x63, 0x61, 0x74, 0x65, 0x20, 0x73, 0x74, 0x61, 0x67, 0x65, 0x20, 0x31, 0x20, 0x66, 0x6f, 0x72, 0x20, 0x62, 0x75, 0x73, 0x20, 0x25, 0x64, 0x0a, 0x00\n\t"
    ".Lqs_51:\n\t"
    ".byte 0x44, 0x75, 0x70, 0x6c, 0x69, 0x63, 0x61, 0x74, 0x65, 0x20, 0x73, 0x74, 0x61, 0x67, 0x65, 0x20, 0x32, 0x20, 0x66, 0x6f, 0x72, 0x20, 0x62, 0x75, 0x73, 0x20, 0x25, 0x64, 0x0a, 0x00\n\t"
    ".Lqs_55:\n\t"
    ".byte 0x45, 0x6e, 0x64, 0x20, 0x44, 0x75, 0x6d, 0x70, 0x20, 0x42, 0x79, 0x74, 0x65, 0x73, 0x0a, 0x00\n\t"
    ".L__FUNCTION__.InstallQemuFwCfgTables:\n\t"
    ".byte 0x49, 0x6e, 0x73, 0x74, 0x61, 0x6c, 0x6c, 0x51, 0x65, 0x6d, 0x75, 0x46, 0x77, 0x43, 0x66, 0x67, 0x54, 0x61, 0x62, 0x6c, 0x65, 0x73, 0x00\n\t"
    ".Lqs_57:\n\t"
    ".byte 0x50, 0x6f, 0x69, 0x6e, 0x74, 0x65, 0x72, 0x56, 0x61, 0x6c, 0x75, 0x65, 0x20, 0x3c, 0x20, 0x42, 0x6c, 0x6f, 0x62, 0x32, 0x52, 0x65, 0x6d, 0x61, 0x69, 0x6e, 0x69, 0x6e, 0x67, 0x00\n\t"
    ".Lqs_56:\n\t"
    ".byte 0x50, 0x6f, 0x69, 0x6e, 0x74, 0x65, 0x72, 0x56, 0x61, 0x6c, 0x75, 0x65, 0x20, 0x3e, 0x3d, 0x20, 0x42, 0x6c, 0x6f, 0x62, 0x32, 0x52, 0x65, 0x6d, 0x61, 0x69, 0x6e, 0x69, 0x6e, 0x67, 0x00\n\t"
    ".L__FUNCTION__.Process2ndPassCmdAddPointer:\n\t"
    ".byte 0x50, 0x72, 0x6f, 0x63, 0x65, 0x73, 0x73, 0x32, 0x6e, 0x64, 0x50, 0x61, 0x73, 0x73, 0x43, 0x6d, 0x64, 0x41, 0x64, 0x64, 0x50, 0x6f, 0x69, 0x6e, 0x74, 0x65, 0x72, 0x00\n\t"
    ".L__FUNCTION__.ProcessCmdAddChecksum:\n\t"
    ".byte 0x50, 0x72, 0x6f, 0x63, 0x65, 0x73, 0x73, 0x43, 0x6d, 0x64, 0x41, 0x64, 0x64, 0x43, 0x68, 0x65, 0x63, 0x6b, 0x73, 0x75, 0x6d, 0x00\n\t"
    ".L__FUNCTION__.ProcessCmdAddPciHoles:\n\t"
    ".byte 0x50, 0x72, 0x6f, 0x63, 0x65, 0x73, 0x73, 0x43, 0x6d, 0x64, 0x41, 0x64, 0x64, 0x50, 0x63, 0x69, 0x48, 0x6f, 0x6c, 0x65, 0x73, 0x00\n\t"
    ".L__FUNCTION__.ProcessCmdAddPciRootStage1:\n\t"
    ".byte 0x50, 0x72, 0x6f, 0x63, 0x65, 0x73, 0x73, 0x43, 0x6d, 0x64, 0x41, 0x64, 0x64, 0x50, 0x63, 0x69, 0x52, 0x6f, 0x6f, 0x74, 0x53, 0x74, 0x61, 0x67, 0x65, 0x31, 0x00\n\t"
    ".L__FUNCTION__.ProcessCmdAddPciRootStage2:\n\t"
    ".byte 0x50, 0x72, 0x6f, 0x63, 0x65, 0x73, 0x73, 0x43, 0x6d, 0x64, 0x41, 0x64, 0x64, 0x50, 0x63, 0x69, 0x52, 0x6f, 0x6f, 0x74, 0x53, 0x74, 0x61, 0x67, 0x65, 0x32, 0x00\n\t"
    ".L__FUNCTION__.ProcessCmdAddPointer:\n\t"
    ".byte 0x50, 0x72, 0x6f, 0x63, 0x65, 0x73, 0x73, 0x43, 0x6d, 0x64, 0x41, 0x64, 0x64, 0x50, 0x6f, 0x69, 0x6e, 0x74, 0x65, 0x72, 0x00\n\t"
    ".L__FUNCTION__.ProcessCmdAllocate:\n\t"
    ".byte 0x50, 0x72, 0x6f, 0x63, 0x65, 0x73, 0x73, 0x43, 0x6d, 0x64, 0x41, 0x6c, 0x6c, 0x6f, 0x63, 0x61, 0x74, 0x65, 0x00\n\t"
    ".L__FUNCTION__.ProcessCmdDumpBytes:\n\t"
    ".byte 0x50, 0x72, 0x6f, 0x63, 0x65, 0x73, 0x73, 0x43, 0x6d, 0x64, 0x44, 0x75, 0x6d, 0x70, 0x42, 0x79, 0x74, 0x65, 0x73, 0x00\n\t"
    ".L__FUNCTION__.ProcessCmdWritePointer:\n\t"
    ".byte 0x50, 0x72, 0x6f, 0x63, 0x65, 0x73, 0x73, 0x43, 0x6d, 0x64, 0x57, 0x72, 0x69, 0x74, 0x65, 0x50, 0x6f, 0x69, 0x6e, 0x74, 0x65, 0x72, 0x00\n\t"
    ".Lqs_14:\n\t"
    ".byte 0x51, 0x65, 0x6d, 0x75, 0x46, 0x77, 0x43, 0x66, 0x67, 0x41, 0x63, 0x70, 0x69, 0x2e, 0x63, 0x00\n\t"
    ".Lqs_47:\n\t"
    ".byte 0x55, 0x6e, 0x61, 0x62, 0x6c, 0x65, 0x20, 0x74, 0x6f, 0x20, 0x66, 0x69, 0x6e, 0x64, 0x20, 0x62, 0x75, 0x73, 0x20, 0x25, 0x64, 0x0a, 0x00\n\t"
    ".Lqs_8:\n\t"
    ".byte 0x55, 0x6e, 0x61, 0x62, 0x6c, 0x65, 0x20, 0x74, 0x6f, 0x20, 0x67, 0x65, 0x74, 0x20, 0x50, 0x43, 0x49, 0x20, 0x49, 0x4e, 0x46, 0x4f, 0x0a, 0x00\n\t"
    ".L__FUNCTION__.UndoCmdWritePointer:\n\t"
    ".byte 0x55, 0x6e, 0x64, 0x6f, 0x43, 0x6d, 0x64, 0x57, 0x72, 0x69, 0x74, 0x65, 0x50, 0x6f, 0x69, 0x6e, 0x74, 0x65, 0x72, 0x00\n\t"
    ".Lqs_49:\n\t"
    ".byte 0x57, 0x72, 0x69, 0x74, 0x69, 0x6e, 0x67, 0x20, 0x44, 0x53, 0x44, 0x54, 0x20, 0x66, 0x6f, 0x72, 0x20, 0x62, 0x75, 0x73, 0x20, 0x25, 0x78, 0x2e, 0x20, 0x50, 0x63, 0x69, 0x42, 0x61, 0x73, 0x65, 0x31, 0x36, 0x3a, 0x20, 0x25, 0x78, 0x2c, 0x20, 0x50, 0x63, 0x69, 0x45, 0x6e, 0x64, 0x31, 0x36, 0x3a, 0x20, 0x25, 0x78, 0x20, 0x50, 0x63, 0x69, 0x42, 0x61, 0x73, 0x65, 0x33, 0x32, 0x3a, 0x20, 0x25, 0x78, 0x2c, 0x20, 0x50, 0x63, 0x69, 0x45, 0x6e, 0x64, 0x33, 0x32, 0x3a, 0x20, 0x25, 0x78, 0x20, 0x50, 0x63, 0x69, 0x42, 0x61, 0x73, 0x65, 0x36, 0x34, 0x3a, 0x20, 0x25, 0x4c, 0x78, 0x2c, 0x20, 0x50, 0x63, 0x69, 0x45, 0x6e, 0x64, 0x36, 0x34, 0x3a, 0x20, 0x25, 0x4c, 0x78, 0x0a, 0x00\n\t"
    ".Lqs_6:\n\t"
    ".byte 0x65, 0x74, 0x63, 0x2f, 0x74, 0x61, 0x62, 0x6c, 0x65, 0x2d, 0x6c, 0x6f, 0x61, 0x64, 0x65, 0x72, 0x00\n\t"
    ".Lqs_60:\n\t"
    ".byte 0x66, 0x6f, 0x75, 0x6e, 0x64, 0x20, 0x22, 0x25, 0x2d, 0x34, 0x2e, 0x34, 0x61, 0x22, 0x20, 0x73, 0x69, 0x7a, 0x65, 0x20, 0x30, 0x78, 0x25, 0x78, 0x0a, 0x00\n\t"
    ".Lqs_61:\n\t"
    ".byte 0x6e, 0x6f, 0x74, 0x20, 0x66, 0x6f, 0x75, 0x6e, 0x64, 0x3b, 0x20, 0x6d, 0x61, 0x72, 0x6b, 0x69, 0x6e, 0x67, 0x20, 0x66, 0x77, 0x5f, 0x63, 0x66, 0x67, 0x20, 0x62, 0x6c, 0x6f, 0x62, 0x20, 0x61, 0x73, 0x20, 0x6f, 0x70, 0x61, 0x71, 0x75, 0x65, 0x0a, 0x00\n\t"
    ".text\n\t"
  );
}


// (ours) emission-order anchor. These 8 static helpers are referenced only by
// InstallQemuFwCfgTables' naked asm body, which clang cannot see; without a visible
// reference they would be dropped, and with __attribute__((used)) at their definitions
// they would be created (and emitted) before Install. Referencing them here, after Install,
// defers their IR creation to end-of-TU so they emit AFTER Install in this table's order,
// matching the image. The table is llvm.used (kept in the object) but -fdata-sections puts it
// in its own section that nothing references, so --gc-sections drops it (no image bytes).
STATIC VOID *CONST mQfwAsmHelperRefs[] __attribute__ ((used)) = {
  (VOID *)BlobCompare, (VOID *)BlobKeyCompare, (VOID *)PointerCompare,
  (VOID *)ReleaseAllocationsRestrictedTo32Bit, (VOID *)AsciiStringCompare,
  (VOID *)PopulatePciCrsFirmwareData, (VOID *)FindPciBusInfo, (VOID *)FilterPciCrsWhitelist
};