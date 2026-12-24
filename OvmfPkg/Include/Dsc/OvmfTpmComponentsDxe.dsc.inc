##
#    SPDX-License-Identifier: BSD-2-Clause-Patent
##

!if $(TPM2_ENABLE) == TRUE
  SecurityPkg/Tcg/Tcg2Dxe/Tcg2Dxe.inf {
    <LibraryClasses>
      Tpm2DeviceLib|SecurityPkg/Library/Tpm2DeviceLibRouter/Tpm2DeviceLibRouterDxe.inf
      NULL|SecurityPkg/Library/Tpm2DeviceLibDTpm/Tpm2InstanceLibDTpmSvsm.inf
      HashLib|SecurityPkg/Library/HashLibBaseCryptoRouter/HashLibBaseCryptoRouterDxe.inf
      NULL|SecurityPkg/Library/HashInstanceLibSha1/HashInstanceLibSha1.inf
      NULL|SecurityPkg/Library/HashInstanceLibSha256/HashInstanceLibSha256.inf
      NULL|SecurityPkg/Library/HashInstanceLibSha384/HashInstanceLibSha384.inf
      NULL|SecurityPkg/Library/HashInstanceLibSha512/HashInstanceLibSha512.inf
    <PcdsFixedAtBuild>
      # GCE: the TCG event-log area minimum length is 256 KiB in the image (not the 64 KiB
      # SecurityPkg default), a per-module override on the measurement drivers that allocate the
      # log (Tcg2Dxe and TdTcg2Dxe); every other consumer keeps the 0x10000 default.
      gEfiSecurityPkgTokenSpaceGuid.PcdTcgLogAreaMinLen|0x40000
  }
  SecurityPkg/Tcg/Tcg2Config/Tcg2ConfigDxe.inf
!if $(GCE_BLOBS) == TRUE
  #
  # Reconstructed GCE TrEEAcpi (replaces the F4/G6 binary stand-in; publishes the
  # TPM2 ACPI tables). Built from source instead of injected as a binary.
  #
  SecurityPkg/Tcg/TrEEAcpi/TrEEAcpi.inf
!endif
!if $(TPM1_ENABLE) == TRUE
  SecurityPkg/Tcg/TcgDxe/TcgDxe.inf {
    <LibraryClasses>
      Tpm12DeviceLib|SecurityPkg/Library/Tpm12DeviceLibDTpm/Tpm12DeviceLibDTpm.inf
  }
!endif
  SecurityPkg/Tcg/Tcg2PlatformDxe/Tcg2PlatformDxe.inf {
    <LibraryClasses>
      TpmPlatformHierarchyLib|SecurityPkg/Library/PeiDxeTpmPlatformHierarchyLib/PeiDxeTpmPlatformHierarchyLib.inf
  }
!endif
