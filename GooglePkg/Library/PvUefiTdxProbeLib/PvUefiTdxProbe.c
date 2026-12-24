/** @file
  PvUefiTdxEnabled: lazy, cached TDX-guest probe, in its OWN translation unit / library so the
  linker places its function section OUTSIDE the PvUefiLib object run.

  In the GCE image PvUefiTdxEnabled sits apart from the PvUefiLib .text cluster (early, near the
  module entry, in UiApp/PvUefiPei; elsewhere its position varies per module). With
  -ffunction-sections a function keeps its object's relative position, so reaching that slot
  requires PvUefiTdxEnabled to come from a distinct object/library whose link position the
  BaseTools library-order override seats per module. This library holds only PvUefiTdxEnabled and
  its two cache globals; it has no constructor and no [Guids], so adding it as a dependency does not
  add a ProcessLibraryConstructorList entry or shift any consumer's AutoGen __LINE__ offsets.
**/
#include <Base.h>

extern BOOLEAN  EFIAPI  TdIsEnabled (VOID);

BOOLEAN  mPvUefiTdxChecked;
BOOLEAN  mPvUefiTdxEnabled;

BOOLEAN
EFIAPI
PvUefiTdxEnabled (
  VOID
  )
{
  if (!mPvUefiTdxChecked) {
    mPvUefiTdxEnabled = TdIsEnabled ();
    mPvUefiTdxChecked = TRUE;
  }

  return mPvUefiTdxEnabled;
}
