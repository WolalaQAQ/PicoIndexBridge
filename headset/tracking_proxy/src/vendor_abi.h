#pragma once

#define PIB_STOCK_CTOR "_ZN3pvr15TrackingServiceC1Ev"
#define PIB_STOCK_INTERFACE "_ZN3pvr24ITrackingServiceListener11asInterfaceERKN7android2spINS1_7IBinderEEE"
#define PIB_STOCK_CALLBACK "_ZN3pvr16AlgorithmManager25onControllerDataAvailableEv"
#define PIB_STOCK_GET_RING "_ZN3pvr16AlgorithmManager15getSharedMemoryEiPNS_20DataBufferParcelableE"
#define PIB_TRACKING_EXPORT __attribute__((visibility("default")))

namespace pib {

// android::sp<T> has a non-trivial destructor. Its one pointer is returned
// through AArch64's indirect-result register (x8), not in x0.
struct SpAbiResult {
    void* pointer;
    ~SpAbiResult() {}
};

} // namespace pib
