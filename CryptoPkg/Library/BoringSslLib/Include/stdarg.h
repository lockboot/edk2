/** @file
  stdarg.h for BoringSSL (C++, System V calling convention) in UEFI (PATCHES.md B10).

  CrtLibSupport.h maps va_* to edk2's VA_* (MS ABI), which is wrong in BoringSSL's SysV
  functions; use the compiler builtins instead. Only BoringSSL's printf helpers use varargs and
  they are discarded by --gc-sections; vsnprintf is declared, never defined.
**/

#pragma once

#include <CrtLibSupport.h>

#undef va_list
#undef va_start
#undef va_arg
#undef va_end
#define va_list                 __builtin_va_list
#define va_start(Ap, Last)      __builtin_va_start (Ap, Last)
#define va_arg(Ap, Type)        __builtin_va_arg (Ap, Type)
#define va_end(Ap)              __builtin_va_end (Ap)
#define va_copy(Dest, Src)      __builtin_va_copy (Dest, Src)

#ifdef __cplusplus
extern "C" {
#endif
int
vsnprintf (
  char        *Buffer,
  size_t      Size,
  const char  *Format,
  va_list     Args
  );

#ifdef __cplusplus
}
#endif
