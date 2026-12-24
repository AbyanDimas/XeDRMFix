#include <mach/mach_types.h>

extern kern_return_t _start(kmod_info_t *ki, void *data);
extern kern_return_t _stop(kmod_info_t *ki, void *data);

__private_extern__ kern_return_t XeDRMFix_kern_start(kmod_info_t *ki, void *data);
__private_extern__ kern_return_t XeDRMFix_kern_stop(kmod_info_t *ki, void *data);

__attribute__((visibility("default")))
KMOD_EXPLICIT_DECL(com.hp14s.XeDRMFix, "1.1.2", _start, _stop)

__private_extern__ kmod_start_func_t *_realmain = XeDRMFix_kern_start;
__private_extern__ kmod_stop_func_t *_antimain = XeDRMFix_kern_stop;
__private_extern__ int _kext_apple_cc__ = __APPLE_CC__;
