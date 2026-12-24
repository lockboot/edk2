/** @file

  Secure Encrypted Virtualization (SEV) library helper function.

  Copyright (c) 2017 - 2020, AMD Incorporated. All rights reserved.<BR>

  SPDX-License-Identifier: BSD-2-Clause-Patent

**/

#include <Base.h>

BOOLEAN          mCurrentAttrRead = FALSE;
volatile UINT64  mCurrentAttr     = 0;
