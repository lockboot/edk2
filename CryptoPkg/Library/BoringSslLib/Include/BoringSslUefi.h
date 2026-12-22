/** @file
  Forced include for every BoringSslLib translation unit (PATCHES.md B10).

  GCE's BoringSSL code has no BSSL_CHECK call sites (e.g. sha256_final_impl has no
  md_len <= 32 check and nothing calls abort()), although BSSL_CHECK is unconditional in every
  BoringSSL revision since 2023. So GCE compiles BSSL_CHECK out; the mechanism is not known.
  This header reproduces the effect without patching BoringSSL.
**/

#pragma once

#include <openssl/base.h>

#undef BSSL_CHECK
#define BSSL_CHECK(condition)
