#include "vendor_abi.h"

extern "C" PIB_TRACKING_EXPORT void fixture_ctor(int*) asm(PIB_STOCK_CTOR);
extern "C" void fixture_ctor(int* self) { *self = 31; }

PIB_TRACKING_EXPORT pib::SpAbiResult fixture_interface(const void*) asm(PIB_STOCK_INTERFACE);
pib::SpAbiResult fixture_interface(const void* binder) {
    return {const_cast<void*>(binder)};
}

extern "C" PIB_TRACKING_EXPORT void fixture_callback(int*) asm(PIB_STOCK_CALLBACK);
extern "C" void fixture_callback(int* self) { ++*self; }

extern "C" PIB_TRACKING_EXPORT int fixture_get(void*, int, int*) asm(PIB_STOCK_GET_RING);
extern "C" int fixture_get(void* self, int type, int* reply) {
    *reply = *static_cast<int*>(self) + type;
    return 0;
}
