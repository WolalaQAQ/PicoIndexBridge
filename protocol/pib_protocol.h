#pragma once
// PicoIndexBridge Wire Protocol v1
// Shared between PC daemon (Windows x64) and PICO 4 Pro headset hook (Android ARM64).

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "pib_crypto.h"

#ifdef __cplusplus
extern "C" {
#endif

#define PIB_MAGIC               0x31424950u /* "PIB1" little-endian */
#define PIB_VERSION             1u
#define PIB_DEFAULT_HEADSET_PORT 29755u
#define PIB_COMPANION_PORT      29756u
#define PIB_MIN_LEASE_MS        500u
#define PIB_DEFAULT_LEASE_MS    2000u
#define PIB_MAX_LEASE_MS        3000u

/* Packet types */
#define PIB_MSG_CONTROLLER_FRAME 0x01u /* PC -> Headset */
#define PIB_MSG_HMD_POSE         0x02u /* Headset -> PC */
#define PIB_MSG_HAPTIC           0x03u /* Headset -> PC */
#define PIB_MSG_DISCOVER         0x04u /* PC -> Headset */

/* Controller frame flags */
#define PIB_FLAG_ACTIVE            (1u << 0) /* Inject virtual controllers into PICO OS */
#define PIB_FLAG_SUPPRESS_HAND     (1u << 1) /* Ask root companion to pause PICO hand tracking */
#define PIB_FLAG_USE_EXPLICIT_GRIP (1u << 2) /* Return grip_q/grip_p directly in GetPhyControllerTrackingDataGripPose */
#define PIB_FLAG_MAIN_HAND_RIGHT   (1u << 3) /* Main laser pointer hand: 1=right, 0=left */
#define PIB_FLAG_PREFER_VIRTUAL    (1u << 4) /* Virtual Knuckles own input even while physical PICO controllers are online */
#define PIB_FLAG_SYSTEM_UI_ONLY    (1u << 5) /* Expose virtual controllers only while PICO system UI has focus */
#define PIB_FLAG_HOME_KEY          (1u << 6) /* Deliver system_button Home virtual keys without connecting controllers */

/* Exact PICO OS 5.13.7 pxrControllerInputData_ button bits (per hand; right shifted << 16) */
#define PIB_BTN_AX         (1u << 0) /* Left: X, Right: A */
#define PIB_BTN_BY         (1u << 1) /* Left: Y, Right: B */
#define PIB_BTN_HOME       (1u << 2) /* Home bit (if HomeKeyIsEnable==1) */
#define PIB_BTN_APP        (1u << 3) /* Left: Menu, Right: Screenshot/App */
#define PIB_BTN_GRIP       (1u << 4) /* Grip click */
#define PIB_BTN_THUMBSTICK (1u << 5) /* Rocker/thumbstick click */
#define PIB_BTN_TRIGGER    (1u << 6) /* Trigger click */
#define PIB_BTN_TOUCHPAD   (1u << 7) /* Legacy touchpad click */

/* Wire-only request from the right hand to set the PICO left Menu bit. */
#define PIB_BTN_LEFT_MENU_REQUEST   (1u << 8)

/* Exact PICO OS 5.13.7 pxrControllerInputData_ touch bits (per hand; right shifted << 16) */
#define PIB_TOUCH_AX         (1u << 0)
#define PIB_TOUCH_BY         (1u << 1)
#define PIB_TOUCH_THUMBSTICK (1u << 2)
#define PIB_TOUCH_TRIGGER    (1u << 3)
#define PIB_TOUCH_THUMBREST  (1u << 4)

/* Headset status flags reported in PIB_MSG_HMD_POSE */
#define PIB_STATUS_HOOK_READY         (1u << 0)
#define PIB_STATUS_TRACKING_OK        (1u << 1)
#define PIB_STATUS_VIRTUAL_INPUT_OK   (1u << 2)
#define PIB_STATUS_CONNECT_CB_FOUND   (1u << 3)
#define PIB_STATUS_ACTIVE_CB_FOUND    (1u << 4)
#define PIB_STATUS_COMPANION_SUPPRESS (1u << 5)
#define PIB_STATUS_CTRL_SHM_OK        (1u << 6)
#define PIB_STATUS_PHYS_USER_ACTIVE  (1u << 7) /* Raw physical PICO button, trigger, grip or stick is active */
#define PIB_STATUS_SYSTEM_UI_FOCUSED (1u << 8) /* Focused XR client is PICO system UI */
#define PIB_STATUS_FOCUS_KNOWN       (1u << 9) /* Authoritative XR focus owner observed */
#define PIB_STATUS_HAND_TRACKING_KNOWN   (1u << 10) /* Headset queried system hand-tracking setting */
#define PIB_STATUS_HAND_TRACKING_ENABLED (1u << 11) /* PICO system hand tracking setting is enabled */
#define PIB_STATUS_CAP_HOME_KEY          (1u << 12) /* Headset supports PIB_FLAG_HOME_KEY without PIB_FLAG_ACTIVE */

#pragma pack(push, 1)

typedef struct {
    uint32_t magic;    /* PIB_MAGIC */
    uint8_t  version;  /* PIB_VERSION */
    uint8_t  type;     /* PIB_MSG_* */
    uint16_t payload_len;
    uint64_t seq;      /* Monotonic per-sender sequence */
    uint64_t hmac64;   /* Truncated HMAC-SHA256 over [magic..seq] + payload (hmac64 zeroed during compute) */
} PibHeader;

typedef struct {
    uint8_t  connected;       /* 0 or 1 */
    uint8_t  tracking_valid;  /* 0 or 1 (6DoF valid) */
    uint8_t  battery_level;   /* 1..5 */
    uint8_t  system_button;   /* 0 or 1 (drives pvrVirtualInputSendkey Home) */
    float    pose_q[4];       /* qx, qy, qz, qw in PICO SLAM space (aim/raw pose) */
    float    pose_p[3];       /* px, py, pz in meters in PICO SLAM space */
    float    grip_q[4];       /* qx, qy, qz, qw explicit OpenXR grip pose */
    float    grip_p[3];       /* px, py, pz in meters */
    float    lin_vel[3];      /* m/s in PICO SLAM space */
    float    ang_vel[3];      /* rad/s in PICO SLAM space */
    uint16_t buttons;         /* PIB_BTN_* */
    uint16_t touches;         /* PIB_TOUCH_* */
    uint8_t  trigger;         /* 0..255 */
    uint8_t  grip;            /* 0..255 */
    uint8_t  stick_x;         /* 0..255, center 128 (-1..+1) */
    uint8_t  stick_y;         /* 0..255, center 128 (-1..+1) */
    uint8_t  pad_x;           /* 0..255, center 128 */
    uint8_t  pad_y;           /* 0..255, center 128 */
    uint8_t  app_virtual_key;    /* Reserved (legacy screenshot field); send 0 */
    uint8_t  battery_pct_flags;  /* bit 7: charging (0/1), bits 0..6: battery % (0..100, 127=unknown) */
} PibControllerHand;

typedef struct {
    PibHeader         hdr;
    uint64_t          host_time_ns;
    uint32_t          lease_ms;
    uint32_t          flags;
    PibControllerHand hands[2]; /* 0 = left, 1 = right */
} PibControllerFramePacket;

typedef struct {
    PibHeader hdr;
    uint64_t  headset_time_ns;
    uint8_t   hmd_valid;
    uint8_t   phys_left_connected;
    uint8_t   phys_right_connected;
    uint8_t   virtual_active;
    float     hmd_q[4]; /* qx, qy, qz, qw in PICO SLAM space */
    float     hmd_p[3]; /* px, py, pz in meters in PICO SLAM space */
    uint32_t  status_flags;
} PibHmdPosePacket;

typedef struct {
    PibHeader hdr;
    uint8_t   hand;        /* 0 = left, 1 = right */
    uint8_t   reserved[3];
    float     amplitude;   /* 0..1 */
    float     frequency;   /* Hz, 0 = default */
    uint32_t  duration_ms;
} PibHapticPacket;

typedef struct {
    PibHeader hdr;
    uint16_t  pc_port;
    uint16_t  flags;
} PibDiscoverPacket;

#pragma pack(pop)

/* Sign a packet in-place using a 32-byte key. packet_len must equal sizeof(PibHeader) + hdr.payload_len. */
static inline void pib_sign_packet(void* pkt, size_t packet_len, const uint8_t key[32]) {
    PibHeader* h = (PibHeader*)pkt;
    h->hmac64 = 0;
    h->hmac64 = pib_hmac_tag64(key, pkt, packet_len);
}

/* Verify header magic/version/length and HMAC-SHA256 tag. Returns 1 if valid, 0 otherwise. */
static inline int pib_verify_packet(const void* pkt, size_t packet_len, const uint8_t key[32]) {
    if (!pkt || packet_len < sizeof(PibHeader) || packet_len > 1024) return 0;
    PibHeader h;
    memcpy(&h, pkt, sizeof(h));
    if (h.magic != PIB_MAGIC || h.version != PIB_VERSION) return 0;
    if ((size_t)h.payload_len + sizeof(PibHeader) != packet_len) return 0;

    uint8_t copy[1024];
    memcpy(copy, pkt, packet_len);
    ((PibHeader*)copy)->hmac64 = 0;
    uint64_t expected = pib_hmac_tag64(key, copy, packet_len);
    return pib_consttime_eq64(h.hmac64, expected);
}

/* Helper to encode [-1, 1] axis into PICO uint8_t [0..255] with 128 center. */
static inline uint8_t pib_encode_axis(float v) {
    if (v <= -1.0f) return 0;
    if (v >= 1.0f) return 255;
    int scaled = (int)(v * 128.0f + (v >= 0.0f ? 0.5f : -0.5f)) + 128;
    if (scaled < 0) scaled = 0;
    if (scaled > 255) scaled = 255;
    return (uint8_t)scaled;
}

/* Helper to encode [0, 1] analog into PICO uint8_t [0..255]. */
static inline uint8_t pib_encode_unit(float v) {
    if (v <= 0.0f) return 0;
    if (v >= 1.0f) return 255;
    int scaled = (int)(v * 255.0f + 0.5f);
    if (scaled < 0) scaled = 0;
    if (scaled > 255) scaled = 255;
    return (uint8_t)scaled;
}

/* Pack battery percent (0..100, or >100 -> 127 unknown) + charging flag into 1 byte. */
static inline uint8_t pib_pack_battery(int pct, int charging) {
    uint8_t p = (pct < 0 || pct > 100) ? 127u : (uint8_t)pct;
    return (uint8_t)((p & 0x7Fu) | (charging ? 0x80u : 0x00u));
}

/* Unpack battery percent (returns 0..100, or fallback from 1..5 level when unknown/0). */
static inline uint8_t pib_unpack_battery_pct(uint8_t packed, uint8_t fallback_level) {
    uint8_t p = (uint8_t)(packed & 0x7Fu);
    if (p <= 100u && (packed != 0u)) return p;
    if (fallback_level >= 1u && fallback_level <= 5u) return (uint8_t)(fallback_level * 20u);
    return 0u;
}

static inline uint8_t pib_unpack_battery_charging(uint8_t packed) {
    return (uint8_t)((packed & 0x80u) ? 1u : 0u);
}

#ifdef __cplusplus
}
#endif
