#include "focus_tracker.h"
#include "pib_protocol.h"
#include <charconv>
#include <cstring>

namespace pib {
bool SystemFocusTracker::IsSystemUiPackage(const char* pkg) {
    return pkg && (std::strcmp(pkg, "com.picoxr.xrshell") == 0 ||
                   std::strcmp(pkg, "com.pvr.vrshell") == 0 ||
                   std::strcmp(pkg, "com.pvr.seethrough.setting") == 0 ||
                   std::strcmp(pkg, "com.pico.guardian") == 0 ||
                   std::strcmp(pkg, "com.picovr.settings") == 0);
}

bool SystemFocusTracker::ObserveAppStateChange(const char* action, const char* pkg, const char* text) {
    if (!text || !*text) return false;
    if (*text == '+') {
        ++text;
        if (*text < '0' || *text > '9') return false;
    }
    int state;
    const char* end = text + std::strlen(text);
    const auto parsed = std::from_chars(text, end, state);
    return parsed.ec == std::errc{} && parsed.ptr == end && ObserveAppStateChange(action, pkg, state);
}

bool SystemFocusTracker::ObserveAppStateChange(const char* action, const char* pkg, int state) {
    if (!action || std::strcmp(action, "pxr.action.appstate_change") || !pkg || !*pkg) return false;
    const bool same_owner = std::strcmp(pkg, focused_pkg_) == 0;
    if (state & 2) {
        if (same_owner) return false;
        const size_t length = std::strlen(pkg);
        if (length < sizeof(focused_pkg_)) {
            std::memcpy(focused_pkg_, pkg, length + 1);
            focus_known_ = true;
            system_ui_focused_ = IsSystemUiPackage(pkg);
            return true;
        }
        // A truncated owner could alias another package on a later loss.
    } else if (!same_owner) {
        return false;
    }
    const bool changed = focus_known_;
    focused_pkg_[0] = '\0';
    focus_known_ = system_ui_focused_ = false;
    return changed;
}

uint32_t SystemFocusTracker::StatusFlags() const {
    return (focus_known_ ? PIB_STATUS_FOCUS_KNOWN : 0) |
           (system_ui_focused_ ? PIB_STATUS_SYSTEM_UI_FOCUSED : 0);
}
}
