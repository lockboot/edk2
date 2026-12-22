// BoringSSL FIPS-module subset for UEFI: the SHA-1/SHA-2 digests only (PATCHES.md B10).
// bcm.cc #includes every fipsmodule/*.cc.inc; most of them need C++ standard headers that a
// UEFI build does not have. Whether GCE compiled bcm.cc whole or a subset like this one is
// still open (to settle from the order of the linked functions).

#include <openssl/digest.h>
#include <openssl/sha.h>

#include "boringssl/crypto/internal.h"
#include "boringssl/crypto/fipsmodule/bcm_interface.h"

#include "boringssl/crypto/fipsmodule/sha/sha1.cc.inc"
#include "boringssl/crypto/fipsmodule/sha/sha256.cc.inc"
#include "boringssl/crypto/fipsmodule/sha/sha512.cc.inc"
