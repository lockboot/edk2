/** @file
  GCE PvUefi feature/telemetry predicates.

  These are constant-returning predicates (disabled features in this build) that PvUefiLib.c
  references but does NOT define: in the published image they live in a SEPARATE object, so the
  compiler cannot constant-fold them and the dead branches they guard (the PortIO path in
  PvUefiCall, the 0x30/0x31 telemetry blocks in the variable functions) survive byte-for-byte.
  Keeping them in their own translation unit here reproduces that (EDK2 does not LTO). This is a
  stand-in for GCE's separate feature/telemetry library; the real library's name/shape is TBD.
  See research/goog-edk2/tools/pvuefi-recon.md ("dead code behind opaque externals").
**/

#include <Uefi.h>

BOOLEAN
EFIAPI
PvUefiUsePortIoCall (
  VOID
  )
{
  return FALSE;
}
