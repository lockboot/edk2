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
// GCE PvUefi runtime protocol {81D1675C-...}: a revision plus one method.
//
typedef struct {
  UINT64    Revision;
  EFI_STATUS
  (EFIAPI *Commit)(
    VOID
    );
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
STATIC UINT32      mStateB8;
STATIC UINT32      mStateBc;
STATIC UINT32      mStateC0;
STATIC UINT32      mStateC4;
STATIC UINT32      mStateC8;
STATIC BOOLEAN     mGoneVirtual;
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
EFI_STATUS
EFIAPI
PvUefiRuntimeCommit (
  VOID
  )
{
  if (mRegisteredGetVariable == NULL) {
    return EFI_NOT_READY;
  }

  if (mStateC8 != 0) {
    return EFI_ALREADY_STARTED;
  }

  return EFI_WRITE_PROTECTED;
}

STATIC PVUEFI_VARIABLE_LOCK_PROTOCOL  mVariableLock = {
  PvUefiVariableLockRegister
};

STATIC PVUEFI_RUNTIME_PROTOCOL  mRuntimeProtocol = {
  0x00010000,
  PvUefiRuntimeCommit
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

STATIC
EFI_STATUS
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

STATIC
EFI_STATUS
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
    mStateB8               = 0;
    mStateBc               = 0;
    mStateC0               = 0;
    mStateC4               = 0;
    mStateC8               = 0;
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
  EFI_PHYSICAL_ADDRESS  SharedBase;

  Status = gBS->CreateEventEx (
                  EVT_NOTIFY_SIGNAL,
                  TPL_NOTIFY,
                  PvUefiReadyToBootHandler,
                  NULL,
                  &gEfiEventReadyToBootGuid,
                  &mReadyToBootEvent
                  );
  ASSERT_EFI_ERROR (Status);

  Status = gBS->CreateEventEx (
                  EVT_NOTIFY_SIGNAL,
                  TPL_NOTIFY,
                  PvUefiExitBootServicesHandler,
                  NULL,
                  &gEfiEventExitBootServicesGuid,
                  &mExitBootServicesEvent
                  );
  ASSERT_EFI_ERROR (Status);

  gRT->GetVariable         = PvUefiGetVariable;
  gRT->GetNextVariableName = PvUefiGetNextVariableName;
  gRT->SetVariable         = PvUefiSetVariable;
  gRT->QueryVariableInfo   = PvUefiQueryVariableInfo;

  Status = gBS->InstallMultipleProtocolInterfaces (
                  &mHandle,
                  &gPvUefiVariableLockProtocolGuid,
                  &mVariableLock,
                  NULL
                  );
  ASSERT_EFI_ERROR (Status);

  Status = gBS->InstallProtocolInterface (
                  &mHandle,
                  &gEfiVariableArchProtocolGuid,
                  EFI_NATIVE_INTERFACE,
                  NULL
                  );
  ASSERT_EFI_ERROR (Status);

  Status = gBS->InstallProtocolInterface (
                  &mHandle,
                  &gEfiVariableWriteArchProtocolGuid,
                  EFI_NATIVE_INTERFACE,
                  NULL
                  );
  ASSERT_EFI_ERROR (Status);

  Status = PvUefiRuntimeRegister (PvUefiGetVariable);
  ASSERT_EFI_ERROR (Status);

  Status = gBS->CreateEventEx (
                  EVT_NOTIFY_SIGNAL,
                  TPL_NOTIFY,
                  PvUefiKernelPageTablesChangeHandler,
                  NULL,
                  &gEfiEventVirtualAddressChangeGuid,
                  &mKernelPageTablesEvent
                  );
  ASSERT_EFI_ERROR (Status);

  //
  // Map the PvUefi host-call shared page (one 4 KiB MMIO window at PcdOvmfPvUefiSharedMemBase)
  // into the GCD as a runtime region so it stays addressable after SetVirtualAddressMap. Mirrors
  // the image: gDS->AddMemorySpace + gDS->SetMemorySpaceAttributes, EFI_MEMORY_RUNTIME | UC.
  //
  SharedBase = (EFI_PHYSICAL_ADDRESS)PcdGet64 (PcdOvmfPvUefiSharedMemBase);
  if (SharedBase != 0) {
    Status = gDS->AddMemorySpace (
                    EfiGcdMemoryTypeMemoryMappedIo,
                    SharedBase,
                    SIZE_4KB,
                    EFI_MEMORY_RUNTIME | EFI_MEMORY_UC
                    );
    ASSERT_EFI_ERROR (Status);

    Status = gDS->SetMemorySpaceAttributes (
                    SharedBase,
                    SIZE_4KB,
                    EFI_MEMORY_RUNTIME | EFI_MEMORY_UC
                    );
    ASSERT_EFI_ERROR (Status);
  }

  Status = gBS->InstallMultipleProtocolInterfaces (
                  &mHandle,
                  &gPvUefiRuntimeProtocolGuid,
                  &mRuntimeProtocol,
                  NULL
                  );
  ASSERT_EFI_ERROR (Status);

  return Status;
}
