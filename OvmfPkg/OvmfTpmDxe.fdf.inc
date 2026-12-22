##
#    SPDX-License-Identifier: BSD-2-Clause-Patent
##

!if $(TPM2_ENABLE) == TRUE
!if $(TPM1_ENABLE) == TRUE
INF  SecurityPkg/Tcg/TcgDxe/TcgDxe.inf
!endif
INF  SecurityPkg/Tcg/Tcg2Dxe/Tcg2Dxe.inf
!if $(GCE_BLOBS) == TRUE
INF  SecurityPkg/Tcg/TrEEAcpi/TrEEAcpi.inf
!endif
INF  SecurityPkg/Tcg/Tcg2PlatformDxe/Tcg2PlatformDxe.inf
!endif
