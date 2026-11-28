#pragma once
#include <openvr_driver.h>

namespace pib {
class HandPreference {
public:
    void Update(vr::IVRProperties& properties, bool enabled);
private:
    struct Saved {
        vr::PropertyContainerHandle_t container = 0;
        int side = 0;
        int32_t baseline = 0;
        bool absent = false;
    };
    Saved saved_[vr::k_unMaxTrackedDeviceCount]{};
};
}
