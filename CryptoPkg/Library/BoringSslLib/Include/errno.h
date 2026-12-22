/** @file
  errno.h for BoringSSL in UEFI (PATCHES.md B10): CrtLibSupport.h plus ENOMEM.
**/

#pragma once

#include <CrtLibSupport.h>

#ifndef ENOMEM
#define ENOMEM  12
#endif
