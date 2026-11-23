#include "vendor_abi.h"

extern "C" void fixture_callback(int*) asm(PIB_STOCK_CALLBACK);
extern "C" int fixture_get(void*, int, int*) asm(PIB_STOCK_GET_RING);

// Separate TU: do not inline the definitions into the simulated stock caller.
extern "C" PIB_TRACKING_EXPORT int pib_fixture_internal(int* self) {
    int reply = -1;
    fixture_callback(self);
    return fixture_get(self, 3, &reply) == 0 ? reply : -1;
}
