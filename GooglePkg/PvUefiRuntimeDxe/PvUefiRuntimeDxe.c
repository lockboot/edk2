/** @file
  PvUefiRuntimeDxe: GCE's host-backed UEFI variable provider.

  Reconstructed from the published GCE TDX firmware (replaces the F4 binary stand-in).
  Overrides the gRT variable services with the PvUefiLib host-call implementations,
  installs the Variable + VariableWrite architectural protocols, publishes two GCE PvUefi
  protocols, and converts its runtime pointers on SetVirtualAddressMap.
  See research/goog-edk2/tools/pvuefi-recon.md.
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Library/DxeServicesTableLib.h>
#include <Library/PcdLib.h>
#include <Library/PvUefiLib.h>
#include <Guid/EventGroup.h>

//
// GCE PvUefi variable-lock protocol {CD3D0A05-...}: one method, forwards to the host.
//
typedef struct _PVUEFI_VARIABLE_LOCK_PROTOCOL PVUEFI_VARIABLE_LOCK_PROTOCOL;
struct _PVUEFI_VARIABLE_LOCK_PROTOCOL {
  EFI_STATUS
  (EFIAPI *RegisterLockedVariable)(
    IN PVUEFI_VARIABLE_LOCK_PROTOCOL  *This,
    IN CHAR16                         *VariableName,
    IN EFI_GUID                       *VendorGuid
    );
};

//
// Lock-entry record passed to the runtime protocol's register method (names and
// layout ours, derived from the image's field accesses).
//
typedef struct {
  UINT16      Reserved0;
  UINT16      Reserved2;
  UINT16      Reserved4;
  UINT16      NameOffset;
  EFI_GUID    VendorGuid;
  UINT8       Reserved18[0x10];
  UINT8       Kind;
} PVUEFI_RUNTIME_LOCK_ENTRY;

//
// GCE PvUefi runtime protocol {81D1675C-...}: a revision and five methods (names ours).
//
typedef struct {
  UINT64    Revision;
  EFI_STATUS (EFIAPI *Commit)(VOID);
  EFI_STATUS (EFIAPI *Query)(OUT BOOLEAN *Ready);
  EFI_STATUS (EFIAPI *RegisterEntry)(IN PVUEFI_RUNTIME_LOCK_ENTRY *Entry);
  EFI_STATUS (EFIAPI *Export)(OUT VOID *Buffer, IN OUT UINT32 *Size);
  EFI_STATUS (EFIAPI *Begin)(VOID);
} PVUEFI_RUNTIME_PROTOCOL;

extern EFI_GUID  gPvUefiVariableLockProtocolGuid;
extern EFI_GUID  gPvUefiRuntimeProtocolGuid;

//
// Module state. mRegisteredGetVariable + the state block are converted on virtual
// address change; the events/handle are DXE-time only.
//
STATIC EFI_HANDLE  mHandle = NULL;
STATIC VOID        *mRegisteredGetVariable = NULL;
STATIC VOID        *mStatePtr = NULL;
STATIC BOOLEAN     mStateB8;
UINT32             mStateBc;
UINT32             mStateC0;
UINT32             mStateC4;
STATIC BOOLEAN     mStateC8;
BOOLEAN            mGoneVirtual;
STATIC EFI_EVENT   mSvamEvent;
STATIC EFI_EVENT   mReadyToBootEvent;
STATIC EFI_EVENT   mExitBootServicesEvent;
STATIC EFI_EVENT   mKernelPageTablesEvent;

STATIC
EFI_STATUS
EFIAPI
PvUefiVariableLockRegister (
  IN PVUEFI_VARIABLE_LOCK_PROTOCOL  *This,
  IN CHAR16                         *VariableName,
  IN EFI_GUID                       *VendorGuid
  )
{
  return PvUefiRegisterLockedVariable (VariableName, VendorGuid);
}

STATIC
BOOLEAN
EFIAPI
__attribute__ ((noinline))
PvUefiRuntimeRegistered (
  VOID
  )
{
  return (BOOLEAN)(mRegisteredGetVariable != NULL);
}

STATIC
BOOLEAN
EFIAPI
__attribute__ ((noinline))
PvUefiRuntimeLocked (
  VOID
  )
{
  return (BOOLEAN)((mRegisteredGetVariable != NULL) && mStateB8);
}


BOOLEAN
EFIAPI
__attribute__ ((noinline))
PvUefiRuntimeReady (
  VOID
  );


EFI_STATUS
EFIAPI
PvUefiRuntimeCommit (
  VOID
  )
{
  if (mRegisteredGetVariable == NULL) {
    return EFI_NOT_READY;
  }

  if (mStateC8) {
    return EFI_ALREADY_STARTED;
  }

  if (mStateB8) {
    return EFI_WRITE_PROTECTED;
  }

  if (!PcdGetBool (PcdOvmfPvUefiRuntimeCommitEnable)) {
    return EFI_WRITE_PROTECTED;
  }

  mStateC8 = TRUE;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
PvUefiRuntimeQuery (
  OUT BOOLEAN  *Ready
  )
{
  *Ready = PvUefiRuntimeReady ();
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
PvUefiRuntimeRegisterEntry (
  IN PVUEFI_RUNTIME_LOCK_ENTRY  *Entry
  )
{
  if ((Entry->Kind != 1) && (Entry->Kind != 2)) {
    return EFI_UNSUPPORTED;
  }

  if (!PvUefiRuntimeRegistered ()) {
    return EFI_NOT_READY;
  }

  if (PvUefiRuntimeLocked ()) {
    return EFI_WRITE_PROTECTED;
  }

  return PvUefiRegisterLockedVariable (
           (CHAR16 *)((UINT8 *)Entry + Entry->NameOffset),
           &Entry->VendorGuid
           );
}


EFI_STATUS
EFIAPI
PvUefiRuntimeExport (
  OUT    VOID    *Buffer,
  IN OUT UINT32  *Size
  )
{
  if (mRegisteredGetVariable == NULL) {
    return EFI_NOT_READY;
  }

  if (Size == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  if ((*Size != 0) && (Buffer == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  if (*Size >= mStateBc) {
    CopyMem (Buffer, mStatePtr, mStateBc);
    *Size = mStateBc;
    return EFI_SUCCESS;
  }

  *Size = mStateBc;
  return EFI_BUFFER_TOO_SMALL;
}


BOOLEAN
EFIAPI
__attribute__ ((noinline))
PvUefiRuntimeReady (
  VOID
  )
{
  return (BOOLEAN)((mRegisteredGetVariable != NULL) && !mStateC8);
}


EFI_STATUS
EFIAPI
PvUefiRuntimeBegin (
  VOID
  )
{
  if (mRegisteredGetVariable == NULL) {
    return EFI_NOT_READY;
  }

  if (mStateB8) {
    return EFI_WRITE_PROTECTED;
  }

  mStateB8 = TRUE;
  return EFI_SUCCESS;
}

STATIC PVUEFI_VARIABLE_LOCK_PROTOCOL  mVariableLock = {
  PvUefiVariableLockRegister
};

STATIC PVUEFI_RUNTIME_PROTOCOL  mRuntimeProtocol = {
  0x00010000,
  PvUefiRuntimeCommit,
  PvUefiRuntimeQuery,
  PvUefiRuntimeRegisterEntry,
  PvUefiRuntimeExport,
  PvUefiRuntimeBegin
};

//
// Event-group handlers: set the host mode at ReadyToBoot (3) and ExitBootServices (5).
//
STATIC
VOID
EFIAPI
PvUefiReadyToBootHandler (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  PvUefiSetMode (3);
}

STATIC
VOID
EFIAPI
PvUefiExitBootServicesHandler (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  PvUefiSetMode (5);
}

//
// SetVirtualAddressMap: convert the pointers we use at runtime.
//
STATIC
VOID
EFIAPI
PvUefiVirtualAddressChangeHandler (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  gRT->ConvertPointer (0, (VOID **)&mStatePtr);
  gRT->ConvertPointer (0, (VOID **)&mRegisteredGetVariable);
  mGoneVirtual = TRUE;
}

STATIC
VOID
EFIAPI
PvUefiKernelPageTablesChangeHandler (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  PvUefiKernelPageTablesEnabled ();
}

EFI_STATUS
// SysV (no EFIAPI): the image's PvUefiRuntimeRegister calls this as SysV.
PvUefiRuntimeCreateVirtualEvent (
  VOID
  )
{
  return gBS->CreateEventEx (
                EVT_NOTIFY_SIGNAL,
                TPL_NOTIFY,
                PvUefiVirtualAddressChangeHandler,
                NULL,
                &gEfiEventVirtualAddressChangeGuid,
                &mSvamEvent
                );
}

EFI_STATUS
EFIAPI
PvUefiRuntimeRegister (
  IN VOID  *GetVariable
  )
{
  EFI_STATUS  Status;

  if (mRegisteredGetVariable != NULL) {
    return EFI_ALREADY_STARTED;
  }

  Status = PvUefiRuntimeCreateVirtualEvent ();
  if (!EFI_ERROR (Status)) {
    mRegisteredGetVariable = GetVariable;
    mStatePtr              = NULL;
    mStateC0               = 0;
    mStateB8               = 0;
    mStateBc               = 0;
    mStateC8               = 0;
    mStateC4               = 0;
  }

  return Status;
}

EFI_STATUS
EFIAPI
PvUefiRuntimeDxeInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS            Status;
  UINT32                SharedBase;

  Status = gBS->CreateEventEx (
                  EVT_NOTIFY_SIGNAL,
                  TPL_NOTIFY,
                  PvUefiReadyToBootHandler,
                  NULL,
                  &gEfiEventReadyToBootGuid,
                  &mReadyToBootEvent
                  );
//
// The image lays this function out higher in its PvUefiRuntimeDxe.c than ours,
// with wider spacing between the event/protocol blocks, so the DebugAssert
// __LINE__ immediates differ. Realign each ASSERT to the image's source line
// with a number-only #line (keeps __FILE__); this function is last in the file
// so nothing below is affected. (#line realignment, ours.)
//
#line 133
  ASSERT_EFI_ERROR (Status);

  Status = gBS->CreateEventEx (
                  EVT_NOTIFY_SIGNAL,
                  TPL_NOTIFY,
                  PvUefiExitBootServicesHandler,
                  NULL,
                  &gEfiEventExitBootServicesGuid,
                  &mExitBootServicesEvent
                  );
#line 144
  ASSERT_EFI_ERROR (Status);

  SystemTable->RuntimeServices->GetVariable         = PvUefiGetVariable;
  SystemTable->RuntimeServices->GetNextVariableName = PvUefiGetNextVariableName;
  SystemTable->RuntimeServices->SetVariable         = PvUefiSetVariable;
  SystemTable->RuntimeServices->QueryVariableInfo   = PvUefiQueryVariableInfo;

  Status = gBS->InstallMultipleProtocolInterfaces (
                  &mHandle,
                  &gPvUefiVariableLockProtocolGuid,
                  &mVariableLock,
                  NULL
                  );
#line 161
  ASSERT_EFI_ERROR (Status);

  Status = gBS->InstallProtocolInterface (
                  &mHandle,
                  &gEfiVariableArchProtocolGuid,
                  EFI_NATIVE_INTERFACE,
                  NULL
                  );
#line 173
  ASSERT_EFI_ERROR (Status);

  Status = gBS->InstallProtocolInterface (
                  &mHandle,
                  &gEfiVariableWriteArchProtocolGuid,
                  EFI_NATIVE_INTERFACE,
                  NULL
                  );
#line 185
  ASSERT_EFI_ERROR (Status);

  Status = gBS->CreateEventEx (
                  EVT_NOTIFY_SIGNAL,
                  TPL_NOTIFY,
                  PvUefiKernelPageTablesChangeHandler,
                  NULL,
                  &gEfiEventVirtualAddressChangeGuid,
                  &mKernelPageTablesEvent
                  );
#line 198
  ASSERT_EFI_ERROR (Status);

  SharedBase = (UINT32)PcdGet64 (PcdOvmfPvUefiSharedMemBase);
  if (SharedBase != 0) {
    Status = gDS->AddMemorySpace (
                    EfiGcdMemoryTypeMemoryMappedIo,
                    SharedBase,
                    SIZE_4KB,
                    EFI_MEMORY_RUNTIME | EFI_MEMORY_UC
                    );
#line 211
    ASSERT_EFI_ERROR (Status);

    Status = gDS->SetMemorySpaceAttributes (
                    SharedBase,
                    SIZE_4KB,
                    EFI_MEMORY_RUNTIME | EFI_MEMORY_UC
                    );
#line 214
    ASSERT_EFI_ERROR (Status);
  }

  Status = PvUefiRuntimeRegister (PvUefiGetVariable);
#line 218
  ASSERT_EFI_ERROR (Status);

  Status = gBS->InstallMultipleProtocolInterfaces (
                  &mHandle,
                  &gPvUefiRuntimeProtocolGuid,
                  &mRuntimeProtocol,
                  NULL
                  );
#line 226
  ASSERT_EFI_ERROR (Status);

  return Status;
}
