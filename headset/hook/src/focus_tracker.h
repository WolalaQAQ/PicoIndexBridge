#pragma once
#include <stdint.h>

namespace pib {
class SystemFocusTracker {
public:
    bool ObserveAppStateChange(const char* action, const char* pkg, const char* state_str);
    bool ObserveAppStateChange(const char* action, const char* pkg, int state);
    static bool IsSystemUiPackage(const char* pkg);
    bool focus_known() const { return focus_known_; }
    bool system_ui_focused() const { return system_ui_focused_; }
    const char* focused_pkg() const { return focused_pkg_; }
    uint32_t StatusFlags() const;
private:
    char focused_pkg_[128]{};
    bool focus_known_ = false;
    bool system_ui_focused_ = false;
};
}
