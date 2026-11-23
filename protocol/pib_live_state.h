#pragma once
// Shared mmap live-state file published by libpib_hook.so (com.pico.xr.openxr_runtime)
// and read-only mapped by libpib_xrshell.so (com.picoxr.xrshell) and libpib_settings.so
// (com.picovr.settings). All three processes run as uid=1000 (u:r:system_app:s0).

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PIB_LIVE_STATE_MAGIC   0x534C4250u /* "PBLS" */
#define PIB_LIVE_STATE_VERSION 1u
#define PIB_LIVE_STATE_PATH    "/data/user_de/0/com.pico.xr.openxr_runtime/pib/live_state.bin"
#define PIB_LIVE_INPUT_EXT_VERSION 1u
#define PIB_LIVE_INPUT_MAX_AGE_MS 100u

typedef struct {
    uint16_t buttons;             /* Per-hand PIB_BTN_* before system input routing (no << 16). */
    uint8_t  trigger;             /* 0..255; released = 0 */
    uint8_t  grip;                /* 0..255; released = 0 */
    uint8_t  stick_x;             /* 0..255; neutral = 128 */
    uint8_t  stick_y;             /* 0..255; neutral = 128 */
} PibLiveHandInput;

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t seq;                 /* seqlock: odd during write, even when stable */
    uint32_t active_mask;         /* bit 0: left virtual Knuckles online, bit 1: right virtual Knuckles online */
    uint64_t updated_boottime_ms; /* CLOCK_BOOTTIME ms of last publish */
    uint32_t lease_ms;            /* active lease ms (typically 2000) */
    uint8_t  battery_level[2];    /* 1..5 per hand (0=left, 1=right) */
    uint8_t  battery_pct[2];      /* 0..100 exact % per hand */
    uint8_t  charging[2];         /* 0/1 charging per hand */
    uint8_t  phys_connected[2];   /* 0/1 physical PICO controller connected per hand */
    uint8_t  main_hand_right;     /* 0/1 */
    uint8_t  input_ext_version;   /* 0 = legacy writer, 1 = this extension */
    uint8_t  input_valid_mask;    /* bit 0 = left, bit 1 = right; check RX age too */
    uint8_t  input_reserved;      /* zero */
    uint64_t input_rx_boottime_ms;/* Last accepted controller frame; not the publish heartbeat */
    uint32_t input_frame_seq;     /* Low 32 bits of last accepted wire seq; may reset on PC restart */
    PibLiveHandInput input[2];    /* 0 = left, 1 = right */
} PibLiveState;

#ifdef __cplusplus
}
#define PIB_LIVE_ASSERT(cond) static_assert(cond, #cond)
#else
#define PIB_LIVE_ASSERT(cond) _Static_assert(cond, #cond)
#endif
PIB_LIVE_ASSERT(sizeof(PibLiveState) == 64 && PIB_LIVE_STATE_VERSION == 1u);
PIB_LIVE_ASSERT(offsetof(PibLiveState, magic) == 0 && offsetof(PibLiveState, version) == 4);
PIB_LIVE_ASSERT(offsetof(PibLiveState, seq) == 8 && offsetof(PibLiveState, active_mask) == 12);
PIB_LIVE_ASSERT(offsetof(PibLiveState, updated_boottime_ms) == 16 && offsetof(PibLiveState, lease_ms) == 24);
PIB_LIVE_ASSERT(offsetof(PibLiveState, battery_level) == 28 && offsetof(PibLiveState, battery_pct) == 30);
PIB_LIVE_ASSERT(offsetof(PibLiveState, charging) == 32 && offsetof(PibLiveState, phys_connected) == 34);
PIB_LIVE_ASSERT(offsetof(PibLiveState, main_hand_right) == 36 && offsetof(PibLiveState, input_ext_version) == 37);
PIB_LIVE_ASSERT(offsetof(PibLiveState, input_valid_mask) == 38 && offsetof(PibLiveState, input_reserved) == 39);
PIB_LIVE_ASSERT(offsetof(PibLiveState, input_rx_boottime_ms) == 40 && offsetof(PibLiveState, input_frame_seq) == 48);
PIB_LIVE_ASSERT(offsetof(PibLiveState, input) == 52 && sizeof(PibLiveHandInput) == 6);
PIB_LIVE_ASSERT(offsetof(PibLiveHandInput, buttons) == 0 && offsetof(PibLiveHandInput, trigger) == 2);
PIB_LIVE_ASSERT(offsetof(PibLiveHandInput, grip) == 3 && offsetof(PibLiveHandInput, stick_x) == 4);
PIB_LIVE_ASSERT(offsetof(PibLiveHandInput, stick_y) == 5);
#undef PIB_LIVE_ASSERT
