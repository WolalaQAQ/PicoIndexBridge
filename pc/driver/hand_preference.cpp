#include "hand_preference.hpp"
#include <cstring>

namespace pib {
namespace {
bool Matches(const vr::PropertyRead_t& item, const char* text) {
    const auto bytes = std::strlen(text) + 1;
    return item.eError == vr::TrackedProp_Success && item.unTag == vr::k_unStringPropertyTag &&
        item.unRequiredBufferSize == bytes && bytes <= item.unBufferSize && !std::memcmp(item.pvBuffer, text, bytes);
}
int VirtualDesktopHand(vr::IVRProperties& p, vr::PropertyContainerHandle_t c) {
    int32_t device_class = 0;
    char system[32]{}, kind[32]{}, serial[16]{};
    vr::PropertyRead_t batch[]{
        {vr::Prop_DeviceClass_Int32, &device_class, sizeof(device_class)},
        {vr::Prop_ActualTrackingSystemName_String, system, sizeof(system)},
        {vr::Prop_ControllerType_String, kind, sizeof(kind)},
        {vr::Prop_SerialNumber_String, serial, sizeof(serial)}
    };
    if (p.ReadPropertyBatch(c, batch, 4) != vr::TrackedProp_Success || batch[0].eError ||
        batch[0].unTag != vr::k_unInt32PropertyTag || batch[0].unRequiredBufferSize != sizeof(device_class) ||
        device_class != vr::TrackedDeviceClass_Controller || !Matches(batch[1], "VirtualDesktop") ||
        !Matches(batch[2], "vd_hand_controller")) return 0;
    if (Matches(batch[3], "HANDL")) return 1;
    if (Matches(batch[3], "HANDR")) return 2;
    return 0;
}
constexpr auto priority = vr::Prop_ControllerHandSelectionPriority_Int32;
vr::ETrackedPropertyError ReadPriority(vr::IVRProperties& p, uint64_t c, int32_t& value) {
    vr::PropertyRead_t read{priority, &value, sizeof(value)};
    auto error = p.ReadPropertyBatch(c, &read, 1);
    if (error) return error;
    if (read.eError) return read.eError;
    return read.unTag == vr::k_unInt32PropertyTag && read.unRequiredBufferSize == sizeof(value)
        ? vr::TrackedProp_Success : vr::TrackedProp_WrongDataType;
}
bool WritePriority(vr::IVRProperties& p, uint64_t c, int32_t value, bool erase = false) {
    vr::PropertyWrite_t item{};
    item.prop = priority;
    item.writeType = erase ? vr::PropertyWrite_Erase : vr::PropertyWrite_Set;
    item.pvBuffer = &value;
    item.unBufferSize = sizeof(value);
    item.unTag = vr::k_unInt32PropertyTag;
    return p.WritePropertyBatch(c, &item, 1) == vr::TrackedProp_Success && item.eError == vr::TrackedProp_Success;
}
}
void HandPreference::Update(vr::IVRProperties& properties, bool enabled) {
    for (unsigned i = 0; i < vr::k_unMaxTrackedDeviceCount; ++i) {
        auto& saved = saved_[i];
        if (!enabled && !saved.container) continue;
        const auto c = properties.TrackedDeviceToPropertyContainer(i);
        if (!c) continue;
        const int side = VirtualDesktopHand(properties, c);
        if (!side) continue;
        if (saved.container != c || saved.side != side) saved = {};
        if (!enabled && !saved.container) continue;
        if (enabled && saved.container) continue;
        int32_t current = 0;
        const auto error = ReadPriority(properties, c, current);
        if (error != vr::TrackedProp_Success && error != vr::TrackedProp_UnknownProperty) continue;
        if (enabled) {
            if (current != 100 && WritePriority(properties, c, 100))
                saved = {c, side, current, error == vr::TrackedProp_UnknownProperty};
        } else {
            // Another driver may have changed the value after our write.
            if (current == 100 && !WritePriority(properties, c, saved.baseline, saved.absent)) continue;
            saved = {};
        }
    }
}
}
