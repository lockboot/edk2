// Base/runtime PvUefiGoneVirtual: constant-FALSE out-of-line stub in its own object (ours, PATCHES G149).
#include <Uefi.h>

#ifndef PVUEFI_INSTANCE_CRYPT
BOOLEAN
PVUEFI_GV_ABI __attribute__ ((noinline))
PvUefiGoneVirtual (
  VOID
  )
{
  return (BOOLEAN)(0);
}
#endif
