// Split from PvUefiLib.c for link placement (ours, PATCHES B46).
#include <Uefi.h>
#include <Library/MemEncryptSevLib.h>

#ifndef PVUEFI_INSTANCE_CRYPT
extern BOOLEAN  EFIAPI    PvUefiTdxEnabled (VOID);
extern BOOLEAN  mPvUefiGoneVirtual;
extern BOOLEAN  mGoneVirtual;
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

BOOLEAN  PVUEFI_GV_ABI __attribute__ ((noinline))
PvUefiGoneVirtual (
  VOID
  )
{
  return (BOOLEAN)(PVUEFI_GONE_VIRTUAL);
}
#endif
