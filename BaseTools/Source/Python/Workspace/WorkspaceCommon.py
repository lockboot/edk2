## @file
# Common routines used by workspace
#
# Copyright (c) 2012 - 2020, Intel Corporation. All rights reserved.<BR>
# SPDX-License-Identifier: BSD-2-Clause-Patent
#

from __future__ import absolute_import
from collections import OrderedDict, defaultdict
from Common.DataType import SUP_MODULE_USER_DEFINED
from Common.DataType import SUP_MODULE_HOST_APPLICATION
from .BuildClassObject import LibraryClassObject
import Common.GlobalData as GlobalData
from Workspace.BuildClassObject import StructurePcd
from Common.BuildToolError import RESOURCE_NOT_AVAILABLE
from Common.BuildToolError import OPTION_MISSING
from Common.BuildToolError import BUILD_ERROR
import Common.EdkLogger as EdkLogger

class OrderedListDict(OrderedDict):
    def __init__(self, *args, **kwargs):
        super(OrderedListDict, self).__init__(*args, **kwargs)
        self.default_factory = list

    def __missing__(self, key):
        self[key] = Value = self.default_factory()
        return Value

## Get all packages from platform for specified arch, target and toolchain
#
#  @param Platform: DscBuildData instance
#  @param BuildDatabase: The database saves all data for all metafiles
#  @param Arch: Current arch
#  @param Target: Current target
#  @param Toolchain: Current toolchain
#  @retval: List of packages which are DecBuildData instances
#
def GetPackageList(Platform, BuildDatabase, Arch, Target, Toolchain):
    PkgSet = set()
    if Platform.Packages:
        PkgSet.update(Platform.Packages)
    for ModuleFile in Platform.Modules:
        Data = BuildDatabase[ModuleFile, Arch, Target, Toolchain]
        PkgSet.update(Data.Packages)
        for Lib in GetLiabraryInstances(Data, Platform, BuildDatabase, Arch, Target, Toolchain):
            PkgSet.update(Lib.Packages)
    return list(PkgSet)

## Get all declared PCD from platform for specified arch, target and toolchain
#
#  @param Platform: DscBuildData instance
#  @param BuildDatabase: The database saves all data for all metafiles
#  @param Arch: Current arch
#  @param Target: Current target
#  @param Toolchain: Current toolchain
#  @retval: A dictionary contains instances of PcdClassObject with key (PcdCName, TokenSpaceGuid)
#  @retval: A dictionary contains real GUIDs of TokenSpaceGuid
#
def GetDeclaredPcd(Platform, BuildDatabase, Arch, Target, Toolchain, additionalPkgs):
    PkgList = GetPackageList(Platform, BuildDatabase, Arch, Target, Toolchain)
    PkgList = set(PkgList)
    PkgList |= additionalPkgs
    DecPcds = {}
    GuidDict = {}
    for Pkg in PkgList:
        Guids = Pkg.Guids
        GuidDict.update(Guids)
        for Pcd in Pkg.Pcds:
            PcdCName = Pcd[0]
            PcdTokenName = Pcd[1]
            if GlobalData.MixedPcd:
                for PcdItem in GlobalData.MixedPcd:
                    if (PcdCName, PcdTokenName) in GlobalData.MixedPcd[PcdItem]:
                        PcdCName = PcdItem[0]
                        break
            if (PcdCName, PcdTokenName) not in DecPcds:
                DecPcds[PcdCName, PcdTokenName] = Pkg.Pcds[Pcd]
    return DecPcds, GuidDict

## Get all dependent libraries for a module
#
#  @param Module: InfBuildData instance
#  @param Platform: DscBuildData instance
#  @param BuildDatabase: The database saves all data for all metafiles
#  @param Arch: Current arch
#  @param Target: Current target
#  @param Toolchain: Current toolchain
#  @retval: List of dependent libraries which are InfBuildData instances
#
def GetLiabraryInstances(Module, Platform, BuildDatabase, Arch, Target, Toolchain):
    return GetModuleLibInstances(Module, Platform, BuildDatabase, Arch, Target, Toolchain,Platform.MetaFile,EdkLogger)

def GetModuleLibInstances(Module, Platform, BuildDatabase, Arch, Target, Toolchain, FileName = '', EdkLogger = None):
    if Module.LibInstances:
        return Module.LibInstances
    ModuleType = Module.ModuleType

    # add forced library instances (specified under LibraryClasses sections)
    #
    # If a module has a MODULE_TYPE of USER_DEFINED,
    # do not link in NULL library class instances from the global [LibraryClasses.*] sections.
    #
    if Module.ModuleType != SUP_MODULE_USER_DEFINED:
        for LibraryClass in Platform.LibraryClasses.GetKeys():
            if LibraryClass.startswith("NULL") and Platform.LibraryClasses[LibraryClass, Module.ModuleType]:
                Module.LibraryClasses[LibraryClass] = Platform.LibraryClasses[LibraryClass, Module.ModuleType]

    # add forced library instances (specified in module overrides)
    for LibraryClass in Platform.Modules[str(Module)].LibraryClasses:
        if LibraryClass.startswith("NULL"):
            Module.LibraryClasses[LibraryClass] = Platform.Modules[str(Module)].LibraryClasses[LibraryClass]

    # EdkII module
    LibraryConsumerList = [Module]
    Constructor = []
    ConsumedByList = OrderedListDict()
    LibraryInstance = OrderedDict()

    if not Module.LibraryClass:
        EdkLogger.verbose("")
        EdkLogger.verbose("Library instances of module [%s] [%s]:" % (str(Module), Arch))

    while len(LibraryConsumerList) > 0:
        M = LibraryConsumerList.pop()
        for LibraryClassName in M.LibraryClasses:
            if LibraryClassName not in LibraryInstance:
                # override library instance for this module
                LibraryPath = Platform.Modules[str(Module)].LibraryClasses.get(LibraryClassName,Platform.LibraryClasses[LibraryClassName, ModuleType])
                if LibraryPath is None:
                    LibraryPath = M.LibraryClasses.get(LibraryClassName)
                    if LibraryPath is None:
                        if not Module.LibraryClass:
                            EdkLogger.error("build", RESOURCE_NOT_AVAILABLE,
                                            "Instance of library class [%s] is not found" % LibraryClassName,
                                            File=FileName,
                                            ExtraData="in [%s] [%s]\n\tconsumed by module [%s]" % (str(M), Arch, str(Module)))
                        else:
                            return []

                LibraryModule = BuildDatabase[LibraryPath, Arch, Target, Toolchain]
                # for those forced library instance (NULL library), add a fake library class
                if LibraryClassName.startswith("NULL"):
                    LibraryModule.LibraryClass.append(LibraryClassObject(LibraryClassName, [ModuleType]))
                elif LibraryModule.LibraryClass is None \
                     or len(LibraryModule.LibraryClass) == 0 \
                     or (ModuleType != SUP_MODULE_USER_DEFINED and ModuleType != SUP_MODULE_HOST_APPLICATION
                         and ModuleType not in LibraryModule.LibraryClass[0].SupModList):
                    # only USER_DEFINED can link against any library instance despite of its SupModList
                    if not Module.LibraryClass:
                        EdkLogger.error("build", OPTION_MISSING,
                                        "Module type [%s] is not supported by library instance [%s]" \
                                        % (ModuleType, LibraryPath), File=FileName,
                                        ExtraData="consumed by library instance [%s] which is consumed by module [%s]" \
                                        % (str(M), str(Module))
                                        )
                    else:
                        return []

                LibraryInstance[LibraryClassName] = LibraryModule
                LibraryConsumerList.append(LibraryModule)
                if not Module.LibraryClass:
                    EdkLogger.verbose("\t" + str(LibraryClassName) + " : " + str(LibraryModule))
            else:
                LibraryModule = LibraryInstance[LibraryClassName]

            if LibraryModule is None:
                continue

            if LibraryModule.ConstructorList != [] and LibraryModule not in Constructor:
                Constructor.append(LibraryModule)

            # don't add current module itself to consumer list
            if M != Module:
                if M in ConsumedByList[LibraryModule]:
                    continue
                ConsumedByList[LibraryModule].append(M)
    #
    # Initialize the sorted output list to the empty set
    #
    SortedLibraryList = []
    #
    # Q <- Set of all nodes with no incoming edges
    #
    LibraryList = [] #LibraryInstance.values()
    Q = []
    for LibraryClassName in LibraryInstance:
        M = LibraryInstance[LibraryClassName]
        LibraryList.append(M)
        if not ConsumedByList[M]:
            Q.append(M)

    #
    # start the  DAG algorithm
    #
    while True:
        EdgeRemoved = True
        while Q == [] and EdgeRemoved:
            EdgeRemoved = False
            # for each node Item with a Constructor
            for Item in LibraryList:
                if Item not in Constructor:
                    continue
                # for each Node without a constructor with an edge e from Item to Node
                for Node in ConsumedByList[Item]:
                    if Node in Constructor:
                        continue
                    # remove edge e from the graph if Node has no constructor
                    ConsumedByList[Item].remove(Node)
                    EdgeRemoved = True
                    if not ConsumedByList[Item]:
                        # insert Item into Q
                        Q.insert(0, Item)
                        break
                if Q != []:
                    break
        # DAG is done if there's no more incoming edge for all nodes
        if Q == []:
            break

        # remove node from Q
        Node = Q.pop()
        # output Node
        SortedLibraryList.append(Node)

        # for each node Item with an edge e from Node to Item do
        for Item in LibraryList:
            if Node not in ConsumedByList[Item]:
                continue
            # remove edge e from the graph
            ConsumedByList[Item].remove(Node)

            if ConsumedByList[Item]:
                continue
            # insert Item into Q, if Item has no other incoming edges
            Q.insert(0, Item)

    #
    # if any remaining node Item in the graph has a constructor and an incoming edge, then the graph has a cycle
    #
    for Item in LibraryList:
        if ConsumedByList[Item] and Item in Constructor and len(Constructor) > 1:
            if not Module.LibraryClass:
                ErrorMessage = "\tconsumed by " + "\n\tconsumed by ".join(str(L) for L in ConsumedByList[Item])
                EdkLogger.error("build", BUILD_ERROR, 'Library [%s] with constructors has a cycle' % str(Item),
                                ExtraData=ErrorMessage, File=FileName)
            else:
                return []
        if Item not in SortedLibraryList:
            SortedLibraryList.append(Item)

    #
    # Build the list of constructor and destructor names
    # The DAG Topo sort produces the destructor order, so the list of constructors must generated in the reverse order
    #
    SortedLibraryList.reverse()
    #
    # PATCHES B1: match Google's image link order for the TDX I/O backend. In a handful of
    # modules BaseTools' reverse-topo sort + Q LIFO pushes TdxLib -- the no-constructor
    # backend that BaseIoLibIntrinsicSev's TDX path calls -- to the very FRONT of the link
    # list (slot 1), far from its consumer. Google's Blaze link instead keeps it next to
    # that consumer. Only when TdxLib has landed at the front do we re-seat it immediately
    # after BaseIoLibIntrinsicSev. Modules where the sort already placed TdxLib near IoLib
    # (not at the front) are left untouched, so their byte-identical layout is preserved.
    #
    _names = [getattr(l, "BaseName", None) for l in SortedLibraryList]
    if _names[:1] == ["TdxLib"] and "BaseIoLibIntrinsicSev" in _names:
        _tdx = SortedLibraryList.pop(0)
        _names = [getattr(l, "BaseName", None) for l in SortedLibraryList]
        SortedLibraryList.insert(_names.index("BaseIoLibIntrinsicSev") + 1, _tdx)
    #
    # PATCHES B16: per-copy link-order overrides. A base name can map to several FFS files
    # built from the SAME .inf with different <LibraryClasses> (OvmfPkgX64.dsc builds CpuMpPei
    # twice: the MP copy links PeiMpInitLib, the UP copy MpInitLibUp). The DSC FILE_GUID
    # override does NOT change Module.Guid -- both copies report the .inf's own FILE_GUID --
    # so the copies are told apart by a distinguishing library instance, not the GUID. Each op
    # moves one library instance to immediately after an anchor instance; applied in order.
    #
    _names = [getattr(l, "BaseName", None) for l in SortedLibraryList]
    _b16 = []
    if Module.BaseName == "CpuMpPei" and "PeiMpInitLib" in _names:
        # B16: MP copy (image FFS EDADEB9D): 447/447 functions byte-exact, whole diff is .text
        # order. Image order: TdxLib after BaseIoLibIntrinsicSev; PvUefiLib after
        # BaseSynchronizationLib (i.e. before MicrocodeLib). UP copy (MpInitLibUp) unchanged.
        _b16 = [("TdxLib", "BaseIoLibIntrinsicSev"), ("PvUefiCpuLib", "BaseSynchronizationLib")]
    elif Module.BaseName == "CpuDxe" and "DxeMpInitLib" in _names:
        # B18: MP CpuDxe copy (image FFS 1A1E4886; discriminated by DxeMpInitLib, as the UP copy
        # links MpInitLibUp). With B17's ctor-list __LINE__ fix all 502 functions are byte-exact;
        # the residual is .text order of two library instances. Image order: PvUefiLib after
        # BasePeCoffGetEntryPointLib (before MicrocodeLib), DebugAgentLibNull after MicrocodeLib.
        _b16 = [("PvUefiCpuLib", "BasePeCoffGetEntryPointLib"), ("DebugAgentLibNull", "MicrocodeLib")]
    elif Module.BaseName == "PeiCore":
        # B19: the image links the two constructor-less NULL libs in the opposite order to our
        # sort tiebreak -- PeCoffExtraActionLibNull before BasePerformanceLibNull (our sort emits
        # Performance first). Single copy, so BaseName alone keys it. Re-seat ExtraActionLibNull
        # right after BaseAcpiTimerLib (the instance just before the pair). B19 rev: the image
        # also links OemHookStatusCodeLibNull (two ret-0 stubs) BEFORE PeCoffExtraActionLibNull,
        # so the tiny-function order is OemHook, ExtraAction, BasePerformanceLibNull (these are
        # <5-insn stubs invisible to targetorder; pinned via fnbound callgraph). Re-seat both
        # after BaseAcpiTimerLib in that order (insert-after puts the later op first).
        _b16 = [("PeCoffExtraActionLibNull", "BaseAcpiTimerLib"),
                ("OemHookStatusCodeLibNull", "BaseAcpiTimerLib")]
    elif Module.BaseName == "GSetup":
        # B20: all 107 functions byte-exact; the whole diff is library link order. The image
        # orders BaseLib before BaseMemoryLibRepStr, BasePrintLib before BaseIoLibIntrinsicSev,
        # and UefiFileHandleLib, UefiLib before UefiApplicationEntryPoint. Single copy, keyed by
        # BaseName. Re-seat to reproduce the image's object order.
        # B42: the image also links BaseDebugPrintErrorLevelLib (its sole 7-byte function
        # GetDebugPrintErrorLevel) right before BasePrintLib, after BaseMemoryLibRepStr's
        # InternalMemCopyMem; our sort emits it after BasePrintLib (between SPrintLength and
        # BaseIoLibIntrinsicSev's IoRead8). That tiny no-ctor lib is invisible to targetorder
        # (<5 insns), so it read 100% in order while the 7-byte misplacement shifted the whole
        # BasePrintLib cluster and showed up as a cascade of misaligned rip-displacements.
        # Re-seat it before BasePrintLib; ctor-safe (no constructor).
        _b16 = [("BaseMemoryLibRepStr", "BaseLib"),
                ("BasePrintLib", "BaseMemoryLibRepStr"),
                ("UefiFileHandleLib", "UefiRuntimeServicesTableLib"),
                ("UefiLib", "UefiFileHandleLib"),
                ("BaseDebugPrintErrorLevelLib", "BasePrintLib", "before")]
    elif Module.BaseName == "DxeCore":
        # B24: order portion of a (c) module. The image links BaseIoLibIntrinsicSev (no ctor)
        # FIRST, before BaseXApicX2ApicLib; our sort emits it ~5th. 16-function mover. The
        # non-exact code functions land (lane4). B(lane3): the image also links DxeCcProbeLib (its
        # DxeCcProbeLibConstructor) right after PlatformDebugLibIoPort and before BasePciCf8Lib; our
        # sort emits it later (after BaseAcpiTimerLib). Re-seat it before BasePciCf8Lib. DxeCcProbeLib
        # has a ctor, so this also moves it in ProcessLibraryConstructorList -- verified not to
        # regress the ctor list or any consumer. PvUefiLib ReadFeatures/IsPresent movers fixed by
        # G116; NegotiateFeatures/IsConfidential need the PvUefiPei-only instance (tracked).
        # B48 (lane4): the image links RegisterFilterLibNull's no-ctor filter stubs (FilterBefore*=
        # mov al,1;ret, FilterAfter*=ret) FIRST in .text, before BaseIoLibIntrinsicSev; the B24 op
        # above seated BaseIoLibIntrinsicSev first, overshooting FilterLibNull (default sort already
        # puts it first in identical modules). Re-seat FilterLibNull before BaseIoLibIntrinsicSev.
        # <5-insn stubs invisible to targetorder; no ctor, ctor-safe.
        _b16 = [("BaseIoLibIntrinsicSev", "BaseXApicX2ApicLib", "before"),
                ("DxeCcProbeLib", "BasePciCf8Lib", "before"),
                ("FilterLibNull", "BaseIoLibIntrinsicSev", "before")]
    elif Module.BaseName == "PlatformPei":
        # B25: order portion of a (c) module. The image links MemEncryptTdxLib (no ctor) right
        # after BasePerformanceLibNull (before PeiResourcePublicationLib); our sort emits it a few
        # slots later. The PvUefiLib x5 movers are the LCS artifact (left untouched). Flips once
        # PlatformPei's non-exact code functions land (lane4).
        _b16 = [("MemEncryptTdxLib", "BasePerformanceLibNull"),
                # B91: PvUefiTdxProbeLib's PvUefiTdxEnabled is emitted before BasePerformanceLibNull's
                # LogPerformanceMeasurement/LogPerformanceMeasurementEnabled; the image links it after
                # them (same sub-5-insn reseat as B60/B61/B62). No ctor.
                ("PvUefiTdxProbeLib", "BasePerformanceLibNull")]
    elif Module.BaseName == "PvUefiPei":
        # B26: 110/110 function-exact; the diff is library link order (and the resulting +128 of
        # alignment padding). Image head order: PeiMemEncryptSevLib, BaseLib,
        # PeiServicesTablePointerLibIdt, PeiServicesLib, BaseIoLibIntrinsicSev, BaseMemoryLibRepStr
        # (ours emits PeiServicesTablePointerLibIdt + BaseIoLibIntrinsicSev first). All six are
        # no-constructor, so reordering is ctor-safe; built left-to-right into the image order.
        # B40 (rev): gapwalk showed the image also links FilterLibNull's six no-ctor stubs
        # (RegisterFilterLibNull: FilterBefore*=mov al,1;ret, FilterAfter*=ret) FIRST in .text
        # (0x899580), before PeiMemEncryptSevLib; our sort emits them mid-module (after CopyMem,
        # ~0x149c). These are <5-insn stubs invisible to targetorder; pinned via gapwalk. Re-seat
        # FilterLibNull to the very front (before PeiMemEncryptSevLib, now the head). No ctor.
        _b16 = [("PeiMemEncryptSevLib", "PeiServicesTablePointerLibIdt", "before"),
                ("BaseLib", "PeiMemEncryptSevLib"),
                ("PeiServicesTablePointerLibIdt", "BaseLib"),
                ("PeiServicesLib", "PeiServicesTablePointerLibIdt"),
                ("BaseIoLibIntrinsicSev", "PeiServicesLib"),
                ("BaseMemoryLibRepStr", "BaseIoLibIntrinsicSev"),
                ("FilterLibNull", "PeiMemEncryptSevLib", "before"),
                # B51: after G149, the one remaining .text order item is PvUefiTdxProbeLib's
                # PvUefiTdxEnabled emitted BEFORE BasePerformanceLibNull's LogPerformanceMeasurement/
                # LogPerformanceMeasurementEnabled; the image links it AFTER them. All no-ctor.
                ("PvUefiTdxProbeLib", "BasePerformanceLibNull")]
    elif Module.BaseName == "UiApp":
        # B23 rev: order portion. The real library-order mover is the no-ctor DxeMemEncryptSevLib:
        # the image links it right after TdxLib (order BaseIoLibIntrinsicSev, TdxLib,
        # DxeMemEncryptSevLib), while our sort emits DxeMemEncryptSevLib before TdxLib. (The first
        # B23 anchored on BaseIoLibIntrinsicSev, landing it before TdxLib - fixed here to anchor on
        # TdxLib.) The "PvUefiLib x5" movers are the LCS artifact (correctly placed, has a ctor -
        # untouched). With G123 UiApp is 558/558 function-exact, so this should flip it.
        _b16 = [("DxeMemEncryptSevLib", "TdxLib")]
    elif Module.BaseName == "TdTcg2Dxe":
        # B21: all functions byte-exact; the diff is library link order. Image order (vs ours):
        # BaseIoLibIntrinsicSev first (before DxePcdLib), TdxLib after DxePcdLib,
        # UefiMemoryAllocationLib after BaseLib. Rev (lane3, gapwalk): the image links
        # BasePerformanceLibNull right after DxeAcpiTimerLib and before BoringSslLib -- its three
        # no-ctor stubs (StartPerformanceMeasurementEx/EndPerformanceMeasurementEx = xor;ret,
        # PerformanceMeasurementEnabled = 9B) sit between AcpiTimerLibConstructor and SHA384_Init in
        # the image, but our sort emits them ~0x76c0 (the ~0x3000 cascade gapwalk pinned). No
        # constructor, so ctor-safe. Single copy, keyed by BaseName.
        # Rev 2 (lane3, gapwalk): the image puts FilterLibNull (RegisterFilterLibNull's 6 no-ctor
        # stubs: FilterBefore*=mov al,1;ret, FilterAfter*=ret) FIRST in .text (0x240), before
        # BaseIoLibIntrinsicSev; our sort emitted them at ~0xb7e. Same bodies (return TRUE, upstream),
        # pure placement. No constructor, ctor-safe. Re-seat FilterLibNull before BaseIoLibIntrinsicSev.
        _b16 = [("BaseIoLibIntrinsicSev", "DxePcdLib", "before"),
                ("FilterLibNull", "BaseIoLibIntrinsicSev", "before"),
                ("TdxLib", "DxePcdLib"),
                ("UefiMemoryAllocationLib", "BaseLib"),
                ("DxeAcpiTimerLib", "DxeHobLib"),
                ("BasePerformanceLibNull", "DxeAcpiTimerLib"),
                ("BoringSslLib", "BasePerformanceLibNull")]
    elif Module.BaseName == "Tcg2Dxe":
        # B30: the diff is library link order at the module head (code functions byte-exact bar
        # the 4-instruction extend-rule residual). Image head order: BaseIoLibIntrinsicSev,
        # AmdSvsmLib, TdxLib, DxePcdLib, DxeMemEncryptSevLib; our sort emits DxeMemEncryptSevLib,
        # AmdSvsmLib, DxePcdLib before BaseIoLibIntrinsicSev/TdxLib. All five are no-constructor,
        # so the reorder is ctor-safe (ProcessLibraryConstructorList unchanged). Single copy,
        # keyed by BaseName. Build the image order left-to-right.
        # B93: the only MemEncryptTdxLib/MemoryEncryption.obj function linked into Tcg2Dxe is
        # MemEncryptTdxIsEnabled (external; the rest gc'd). The image seats it at 0x49b2, right
        # after UefiHiiServicesLibConstructor (UefiHiiServicesLib.obj, 0x4803..0x49b2) and before
        # BasePerformanceLibNull's LogPerformanceMeasurement stubs; our sort emits it ~0xe50 later
        # (at 0x584c, after DxeReportStatusCodeLib's ReportStatusCode, before BoringSslLib's
        # SHA1_Init), driving the crypto-region shift. Image head order here is
        # UefiHiiServicesLib -> MemEncryptTdxLib -> BasePerformanceLibNull; MemEncryptTdxLib has no
        # ctor, so the reseat is ctor-safe. A seat change hits every MemEncryptTdxLib consumer, so
        # gate PlatformPei/IoMmuDxe/TdxDxe/SecurityStubDxe too.
        _b16 = [("BaseIoLibIntrinsicSev", "DxeMemEncryptSevLib", "before"),
                ("AmdSvsmLib", "BaseIoLibIntrinsicSev"),
                ("TdxLib", "AmdSvsmLib"),
                ("DxePcdLib", "TdxLib"),
                ("MemEncryptTdxLib", "UefiHiiServicesLib")]
    elif Module.BaseName == "Tcg2Pei":
        # B31: library link order at the module head and middle (code residual is the
        # ShouldProcessHashExtendEvent scheduler tie-break, like Tcg2Dxe). Image order (vs ours):
        # PeiMemEncryptSevLib right after AmdSvsmLib (before TdxLib); BasePerformanceLibNull right
        # after BaseAcpiTimerLib (before Tpm2DeviceLibDTpmSvsm); the whole PvUefiLib block right
        # after BoringSslLib, which sits right after Tpm2DeviceLibDTpmSvsm. Our sort emits
        # PeiMemEncryptSevLib after BaseIoLibIntrinsicSev, BasePerformanceLibNull after
        # Tpm2CommandLib, and PvUefiLib near the end (after PeiReportStatusCodeLib). All three
        # movers are no-constructor, so the reorder is ctor-safe. Single copy, keyed by BaseName.
        # B95 (lane5): gapwalk shows the image links RegisterFilterLibNull's no-constructor
        # filter stubs (FilterBefore*/After* Io/MmIo/Msr) between TdxLib (TdSharedPageMask) and
        # BaseIoLibIntrinsicSev (IoOr8); our sort emits them late, after IoWriteFifo8. Re-seat
        # FilterLibNull before BaseIoLibIntrinsicSev. No ctor, ctor-safe (same item as B40/B48).
        # B98: the image links PvUefiTdxProbeLib's PvUefiTdxEnabled right BEFORE
        # BasePerformanceLibNull's stubs (target cluster order: PvUefiTdxEnabled, then the five perf
        # stubs, then TisPcPresenceCheck); our sort emits the perf stubs first, PvUefiTdxEnabled
        # after. Re-seat PvUefiTdxProbeLib before BasePerformanceLibNull. No ctor, ctor-safe. (Note:
        # opposite direction from PlatformPei's B91, where the image has it AFTER -- per-module.)
        _b16 = [("PeiMemEncryptSevLib", "AmdSvsmLib"),
                ("BasePerformanceLibNull", "BaseAcpiTimerLib"),
                ("PvUefiLib", "BoringSslLib"),
                ("FilterLibNull", "BaseIoLibIntrinsicSev", "before"),
                ("PvUefiTdxProbeLib", "BasePerformanceLibNull", "before")]
    elif Module.BaseName == "SecurityStubDxe":
        # B49 (lane4): library head order (SecurityStubDxe's own functions are lane2's). The image
        # links BaseIoLibIntrinsicSev FIRST (IoRead8 at .text 0x240), then AmdSvsmLib, CcExitLib,
        # TdxLib; our sort emits AmdSvsmLib (AmdSvsmSnpGetCaa) first, pushing BaseIoLibIntrinsicSev
        # later. targetorder confirms the target head run order. Re-seat BaseIoLibIntrinsicSev before
        # AmdSvsmLib. No constructor, so ProcessLibraryConstructorList is unchanged.
        # B101 (lane6): the image links BasePerformanceLibNull's stubs (LogPerformanceMeasurement,
        # LogPerformanceMeasurementEnabled) right after DxeAcpiTimerLib's AcpiTimerLibConstructor;
        # our sort emits them ~2883 bytes later (after PvUefiTdxProbeLib/MemEncryptTdx). Re-seat
        # BasePerformanceLibNull right after DxeAcpiTimerLib. No constructor, so ctor-safe.
        _b16 = [("BaseIoLibIntrinsicSev", "AmdSvsmLib", "before"),
                ("BasePerformanceLibNull", "DxeAcpiTimerLib")]
    elif Module.BaseName == "AmdSevDxe":
        # B32: the image runs DxeCcProbeLib's constructor right after PlatformDebugLibIoPort's
        # (slot 2); our topological sort emits DxeCcProbeLib late, so ProcessLibraryConstructorList
        # differs. Re-seat DxeCcProbeLib right after PlatformDebugLibIoPort -- the same move G117
        # made byte-exact for DxeCore. DxeCcProbeLib has a constructor, so this moves it in the
        # ctor list too. Residual (lane2): the image runs UefiRuntimeServicesTableLib's constructor
        # before UefiDevicePathLib's (ours emits DevicePath first); re-seat
        # UefiDevicePathLibDevicePathProtocol after UefiRuntimeServicesTableLib.
        # B45: with the module function-exact, the remaining diff is .text link order. The image
        # links BaseIoLibIntrinsicSev FIRST (before AmdSvsmLib/CcExitLib/BaseCpuLib/
        # BaseCacheMaintenanceLib); our sort emits those four before it (same head pattern as
        # DxeCore B24). No-constructor libs, ctor-safe. Re-seat BaseIoLibIntrinsicSev before AmdSvsmLib.
        # B48 (lane4): the image links RegisterFilterLibNull's no-ctor filter stubs FIRST in .text,
        # before BaseIoLibIntrinsicSev; the B45 op above seated BaseIoLibIntrinsicSev first,
        # overshooting FilterLibNull (16 bytes of Io/Msr stubs the image has before IoRead8).
        # Re-seat FilterLibNull before BaseIoLibIntrinsicSev. No ctor, ctor-safe.
        _b16 = [("DxeCcProbeLib", "PlatformDebugLibIoPort"),
                ("UefiDevicePathLibDevicePathProtocol", "UefiRuntimeServicesTableLib"),
                ("BaseIoLibIntrinsicSev", "AmdSvsmLib", "before"),
                ("FilterLibNull", "BaseIoLibIntrinsicSev", "before"),
                # B62: PvUefiTdxProbeLib's PvUefiTdxEnabled is emitted before
                # BasePerformanceLibNull's LogPerformanceMeasurement/LogPerformanceMeasurementEnabled;
                # the image links PvUefiTdxProbeLib after them (same sub-5-insn item as B60/B61).
                # No ctor, ctor-safe.
                ("PvUefiTdxProbeLib", "BasePerformanceLibNull")]
    elif Module.BaseName == "PlatformDxe":
        # B33: DxeCcProbeLib right after PlatformDebugLibIoPort, as the image (see B32/G117).
        # B41 (lane4): library head order. Image: BaseIoLibIntrinsicSev, TdxLib,
        # DxeMemEncryptSevLib; our sort emits DxeMemEncryptSevLib, TdxLib, BaseIoLibIntrinsicSev.
        # Re-seat BaseIoLibIntrinsicSev to the front (before DxeMemEncryptSevLib) and TdxLib right
        # after it. All three are no-constructor, so ctor-safe (ProcessLibraryConstructorList
        # unchanged by these; the DxeCcProbeLib op above is the only ctor move).
        # B47: library TAIL order. Image: UefiHiiServicesLib, BasePerformanceLibNull, UefiHiiLib,
        # PvUefiLib; our sort emits BasePerformanceLibNull, UefiHiiServicesLib, PvUefiLib, UefiHiiLib.
        # Re-seat BasePerformanceLibNull after UefiHiiServicesLib, and the PvUefiLib object cluster
        # (PvUefiLib.obj + PvUefiConfidential.obj) after UefiHiiLib. Both movers are no-constructor
        # (UefiHiiServicesLib keeps its ctor slot; moving a no-ctor lib past it leaves the ctor list
        # unchanged), so ctor-safe.
        # B48 (lane4): the image links RegisterFilterLibNull's no-ctor filter stubs FIRST in .text,
        # before BaseIoLibIntrinsicSev; the B41 head op above overshot FilterLibNull. Re-seat
        # FilterLibNull before BaseIoLibIntrinsicSev. No ctor, ctor-safe.
        _b16 = [("DxeCcProbeLib", "PlatformDebugLibIoPort"),
                ("BaseIoLibIntrinsicSev", "DxeMemEncryptSevLib", "before"),
                ("TdxLib", "BaseIoLibIntrinsicSev"),
                ("FilterLibNull", "BaseIoLibIntrinsicSev", "before"),
                ("BasePerformanceLibNull", "UefiHiiServicesLib"),
                ("PvUefiLib", "UefiHiiLib"),
                # B61: PvUefiTdxProbeLib's PvUefiTdxEnabled is emitted before UefiHiiServicesLib's
                # constructor and BasePerformanceLibNull's LogPerformanceMeasurement/
                # LogPerformanceMeasurementEnabled; the image links PvUefiTdxProbeLib after them
                # (the same sub-5-insn order item as B60 in PvUefiPei). No ctor, ctor-safe.
                ("PvUefiTdxProbeLib", "BasePerformanceLibNull")]
    elif Module.BaseName == "PvUefiRuntimeDxe":
        # B34: DxeCcProbeLib right after PlatformDebugLibIoPort, as the image (see B32/G117). Residual
        # (lane2): the image runs DxeHobLib's constructor before DxePciLibI440FxQ35's
        # (InitializeConfigAccessMethod); ours emits Config first. Re-seat DxePciLibI440FxQ35 after
        # DxeHobLib.
        # B80 (lane3): library head order. The image links BaseIoLibIntrinsicSev FIRST, then TdxLib;
        # our sort emits TdxLib (GetTdInfo) at the front (the generic re-seat above does not fire for
        # this module). Re-seat TdxLib right after BaseIoLibIntrinsicSev. The image also links
        # RegisterFilterLibNull's no-ctor filter stubs (FilterBefore*=mov al,1;ret, FilterAfter*=ret)
        # FIRST in .text, before BaseIoLibIntrinsicSev; re-seat FilterLibNull before it. Both no-ctor,
        # ctor-safe; <5-insn stubs invisible to targetorder.
        # B70 (lane4): the image links UefiLib.obj (EfiGetSystemConfigurationTable) right after
        # UefiRuntimeServicesTableLib, before BasePciExpressLib; our sort puts it after
        # BasePciCf8Lib (targetorder: the sole out-of-place object, LCS 104/105). Re-seat it.
        # B72 (lane4): PvUefiTdxProbeLib's PvUefiTdxEnabled is emitted before BasePerformanceLibNull's
        # LogPerformanceMeasurement/LogPerformanceMeasurementEnabled stubs; the image links it AFTER
        # them (image cluster: DxeAcpiTimerLib, BasePerformanceLibNull, PvUefiTdxEnabled @0x4111,
        # UefiRuntimeLib). Same sub-5-insn reseat as PlatformPei B91 / PvUefiPei B51. No ctor, ctor-safe.
        _b16 = [("DxeCcProbeLib", "PlatformDebugLibIoPort"),
                ("DxePciLibI440FxQ35", "DxeHobLib"),
                ("TdxLib", "BaseIoLibIntrinsicSev"),
                ("FilterLibNull", "BaseIoLibIntrinsicSev", "before"),
                ("UefiLib", "BasePciExpressLib", "before"),
                ("PvUefiTdxProbeLib", "BasePerformanceLibNull")]
    for _op in _b16:
        _lib, _anchor = _op[0], _op[1]
        _before = len(_op) > 2 and _op[2] == "before"
        _names = [getattr(l, "BaseName", None) for l in SortedLibraryList]
        if _lib in _names and _anchor in _names:
            _inst = SortedLibraryList.pop(_names.index(_lib))
            _names = [getattr(l, "BaseName", None) for l in SortedLibraryList]
            SortedLibraryList.insert(_names.index(_anchor) + (0 if _before else 1), _inst)
    Module.LibInstances = SortedLibraryList
    SortedLibraryList = [lib.SetReferenceModule(Module) for lib in SortedLibraryList]
    return SortedLibraryList
