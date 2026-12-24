// Split from PvUefiLib.c for link placement (ours, PATCHES B46).
#include <Uefi.h>
#include <Library/MemEncryptSevLib.h>

#ifndef PVUEFI_INSTANCE_CRYPT
extern BOOLEAN  EFIAPI    PvUefiTdxEnabled (VOID);
BOOLEAN  PVUEFI_GV_ABI     PvUefiGoneVirtual (VOID);

BOOLEAN
PVUEFI_CONF_ABI
PvUefiIsConfidential (
  VOID
  )
{
  return (BOOLEAN)(MemEncryptSevIsEnabled () || PvUefiTdxEnabled ());
}

BOOLEAN
PvUefiRequestInPlace (
  VOID
  )
{
  return (BOOLEAN)(!PvUefiIsConfidential () || PvUefiGoneVirtual ());
}
#endif
