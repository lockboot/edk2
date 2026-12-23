/** @file
  GCE (PATCHES.md G5): set PcdNetworkSupport from the QEMU fw_cfg boolean
  "etc/networking" before VirtioNetDxe's entry point runs. Reconstructed from
  the GCE TDX image; comments ours.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Base.h>
#include <Library/DebugLib.h>
#include <Library/PcdLib.h>
#include <Library/QemuFwCfgSimpleParserLib.h>

RETURN_STATUS
EFIAPI
SetNetworkingSupportPcds (
  VOID
  )
{
  RETURN_STATUS  Status;
  BOOLEAN        Enabled;

  DEBUG ((DEBUG_INFO, "[network] %a\n", __func__));

  Status = QemuFwCfgParseBool ("etc/networking", &Enabled);
  if (RETURN_ERROR (Status)) {
    DEBUG ((DEBUG_INFO, "[network] QemuFwCfgParseBool('etc/networking') failed, will return SUCCESS and continue without overriding PcdNetworkSupport.\n"));
    return RETURN_SUCCESS;
  }

  DEBUG ((DEBUG_INFO, "[network] etc/networking = %d\n", Enabled));

  Status = PcdSetBoolS (PcdNetworkSupport, Enabled);
  if (RETURN_ERROR (Status)) {
    return Status;
  }

  DEBUG ((DEBUG_INFO, "[network] PcdNetworkSupport was set to %d\n", Enabled));
  return RETURN_SUCCESS;
}
