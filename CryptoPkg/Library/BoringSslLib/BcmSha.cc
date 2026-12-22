// BoringSSL FIPS-module subset for UEFI: the SHA-1/SHA-2 digests only (PATCHES.md B10).
// bcm.cc #includes every fipsmodule/*.cc.inc; most of them need C++ standard headers that a
// UEFI build does not have. Whether GCE compiled bcm.cc whole or a subset like this one is
// still open (to settle from the order of the linked functions).
//
// Link order: this TU's code follows the boringssl/crypto/sha/*.cc wrappers in GCE's image, so
// it is listed last in BoringSslLib.inf [Sources] (edk2 archives objects in INF source order).

#include <openssl/digest.h>
#include <openssl/sha.h>

#include "boringssl/crypto/internal.h"
#include "boringssl/crypto/fipsmodule/bcm_interface.h"

// Order as in GCE's image: the BCM functions are laid out SHA-256, SHA-512, SHA-1 (at -O0 clang
// emits functions in definition order), unlike bcm.cc's alphabetical sha1, sha256, sha512.
#include "boringssl/crypto/fipsmodule/sha/sha256.cc.inc"
#include "boringssl/crypto/fipsmodule/sha/sha512.cc.inc"
#include "boringssl/crypto/fipsmodule/sha/sha1.cc.inc"
