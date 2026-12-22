// The SDK's Zig Linux shared-library link can omit the crtbeginS finalizer.
// libc++ still registers destructors (e.g. the locale used by stream parsing).
// Run this library's callbacks while its code is mapped, not at host exit after
// dlclose. The Itanium ABI makes repeated finalization of the same DSO safe.
#if defined(__linux__)
#include <features.h>
#if defined(__GLIBC__)
extern "C" {
extern void* __dso_handle;
void __cxa_finalize(void*);
}

__attribute__((destructor)) static void finishPluginRuntime()
{
    __cxa_finalize(&__dso_handle);
}
#endif
#endif
