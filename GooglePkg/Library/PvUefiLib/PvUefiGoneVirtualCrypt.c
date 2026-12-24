/** @file
  Crypt-instance PvUefiGoneVirtual: a constant-FALSE, out-of-line stub in its OWN translation
  unit, reproducing the GCE image (an out-of-line `xor eax,eax; ret` with ~9 callers). Compiled
  ONLY into PvUefiCryptLib (the Secure Boot crypto instance); PvUefiLib.c excludes its own
  PvUefiGoneVirtual from the crypt instance (#ifndef PVUEFI_INSTANCE_CRYPT).

  Keeping the stub in a separate object (there is no LTO in this build) makes it opaque to the
  PvUefiLib.c callers: they cannot see it is a compile-time constant, so the confidential-doorbell
  branches they guard with `if (... && PvUefiGoneVirtual ())` survive dead-code elimination exactly
  as in the image -- while the function body is the image's constant-FALSE form. The base and
  runtime instances keep PvUefiGoneVirtual in PvUefiLib.c reading the module global.

  PVUEFI_GV_ABI matches G138's per-instance convention (EFIAPI in the crypt instance). noinline so
  the stub is emitted out-of-line as the image has it.
**/
#include <Uefi.h>

BOOLEAN
PVUEFI_GV_ABI __attribute__ ((noinline))
PvUefiGoneVirtual (
  VOID
  )
{
  return (BOOLEAN)(0);
}
