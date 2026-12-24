// Runtime-instance PvUefiGoneVirtual: a retained thunk to UefiRuntimeLib's EfiGoneVirtual (),
// matching the image's uncalled-but-kept 5-byte `jmp EfiGoneVirtual` in the runtime instance.
// used+retain (SHF_GNU_RETAIN) keeps it through lld --gc-sections with no reference, as the image
// does. Runtime instance only (PvUefiRuntimeLib.inf); base/crypt keep the constant-FALSE stub.
// Ours, PATCHES G176.
#include <Uefi.h>
#include <Library/UefiRuntimeLib.h>

#undef PvUefiGoneVirtual

BOOLEAN
EFIAPI __attribute__ ((used, retain))
PvUefiGoneVirtual (
  VOID
  )
{
  return EfiGoneVirtual ();
}
