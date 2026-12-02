#pragma once
// Exact binary-verified PICO OS 5.13.7 (PICO 4 Pro) ABI definitions for:
//   - libpxrinputmanager.so (inside com.pico.xr.openxr_runtime)
//   - libtrackingclient.pxr.so (HMD SLAM pose read)
//   - libvirtualinputclient.so (Home/Screenshot system key injection)
//
// All struct layouts and offsets were verified directly against the device's
// extracted 5.13.7 arm64 binaries.

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---- libpxrinputmanager.so structs ----

typedef struct {
    int32_t controller_id; // 0 = left, 1 = right
    int32_t status;        // 0 = disconnected, 1 = connected
} pxrConnectStatus;

typedef enum {
    PXR_ACTIVE_INPUT_UNKNOWN    = 0,
    PXR_ACTIVE_INPUT_CONTROLLER = 1,
    PXR_ACTIVE_INPUT_HAND       = 2,
} pxrActiveInputDeviceType;

// Verified size: 56 bytes (GetPhyControllerTrackingDataGripPose 0x265f0..0x26618)
typedef struct {
    double qx, qy, qz, qw;
    double px, py, pz;
} pxrPosef_;

// Verified single-pose block inside pxrTracking_ (160 bytes)
typedef struct {
    double  qx, qy, qz, qw;             // +0x00
    double  px, py, pz;                 // +0x20 (meters)
    double  ang_vel_x, ang_vel_y, ang_vel_z; // +0x38 (rad/s)
    double  lin_vel_x, lin_vel_y, lin_vel_z; // +0x50 (m/s)
    double  ang_acc_x, ang_acc_y, ang_acc_z; // +0x68
    double  lin_acc_x, lin_acc_y, lin_acc_z; // +0x80
    int64_t timestamp_ns;               // +0x98
} pxrTrackingPoseBlock;

// Verified size: 0x150 = 336 bytes
// Verified against PhyController::GetPhyControllerTrackingData (0x25c74..0x25de8)
// and libpxrruntime_service.so consumer (0x7c080..0x7c180).
typedef struct {
    uint32_t             status;   // +0x00 (1 = 6DoF valid)
    uint32_t             pad0;     // +0x04
    pxrTrackingPoseBlock local;    // +0x08 .. +0xa7 (timestamp at +0xa0)
    uint64_t             pad1;     // +0xa8
    pxrTrackingPoseBlock global;   // +0xb0 .. +0x14f (timestamp at +0x148)
} pxrTracking_;

// Verified size: 32 bytes (0x20)
// Verified against get_CV3controller_key_callback (0x248b4..0x25688),
// PhyController::GetPhyControllerInputData (0x26c14: stp q0, q1, [x19]),
// and libpxrruntime_service.so LEFT (0x79cac..0x79e64) & RIGHT (0x7a47c..0x7a630).
#pragma pack(push, 1)
typedef struct {
    uint32_t buttons;             // +0x00: bits 0..7 LEFT, bits 16..23 RIGHT
    uint32_t touches;             // +0x04: bits 0..4 LEFT, bits 16..20 RIGHT
    uint8_t  left_trigger;        // +0x08: 0..255
    uint8_t  left_grip;           // +0x09: 0..255
    uint8_t  left_stick_x;        // +0x0a: 0..255 (center 128)
    uint8_t  left_stick_y;        // +0x0b: 0..255 (center 128)
    uint8_t  left_pad_x;          // +0x0c: 0..255 (center 128)
    uint8_t  left_pad_y;          // +0x0d: 0..255 (center 128)
    uint8_t  left_battery;        // +0x0e: 1..5
    uint8_t  left_reserved[4];    // +0x0f..+0x12
    uint8_t  right_trigger;       // +0x13: 0..255
    uint8_t  right_grip;          // +0x14: 0..255
    uint8_t  right_stick_x;       // +0x15: 0..255 (center 128)
    uint8_t  right_stick_y;       // +0x16: 0..255 (center 128)
    uint8_t  right_pad_x;         // +0x17: 0..255 (center 128)
    uint8_t  right_pad_y;         // +0x18: 0..255 (center 128)
    uint8_t  right_battery;       // +0x19: 1..5
    uint8_t  right_reserved[6];   // +0x1a..+0x1f
} pxrControllerInputData_;
#pragma pack(pop)

// Compile-time ABI sanity assertions
typedef char pib_check_tracking_size[(sizeof(pxrTracking_) == 0x150) ? 1 : -1];
typedef char pib_check_tracking_global[(offsetof(pxrTracking_, global) == 0xb0) ? 1 : -1];
typedef char pib_check_tracking_ts1[(offsetof(pxrTracking_, local) + offsetof(pxrTrackingPoseBlock, timestamp_ns) == 0xa0) ? 1 : -1];
typedef char pib_check_tracking_ts2[(offsetof(pxrTracking_, global) + offsetof(pxrTrackingPoseBlock, timestamp_ns) == 0x148) ? 1 : -1];
typedef char pib_check_input_size[(sizeof(pxrControllerInputData_) == 32) ? 1 : -1];
typedef char pib_check_input_rtrig[(offsetof(pxrControllerInputData_, right_trigger) == 0x13) ? 1 : -1];
typedef char pib_check_input_rbat[(offsetof(pxrControllerInputData_, right_battery) == 0x19) ? 1 : -1];
typedef char pib_check_posef_size[(sizeof(pxrPosef_) == 56) ? 1 : -1];

// ---- libtrackingclient.pxr.so six_dof (size 0x70 = 112 bytes) ----
// DWARF- and device-verified on PICO 4 Pro (PICO OS 5.13.7):
// GetHeadTrackingData(client, 0, &out, 0) returns +Y-up HMD SLAM pose in METERS
// with PICO's getResetPos recenter offset already applied (same space as controllers).
typedef struct {
    int64_t timestamp;       // +0x00
    double  x, y, z;         // +0x08..+0x1f (METERS!)
    double  rw, rx, ry, rz;  // +0x20..+0x3f (w, x, y, z order)
    uint8_t type;            // +0x40
    uint8_t confidence;      // +0x41 (non-zero = valid 6DoF)
    uint8_t padding[2];      // +0x42..+0x43
    int32_t error;           // +0x44 (0 = OK)
    double  plane_height;    // +0x48
    uint8_t plane_status;    // +0x50
    uint8_t reloc_status;    // +0x51
    uint8_t reserved[24];    // +0x52..+0x69 (+6 tail pad -> 0x70)
} PibSixDof;

typedef char pib_check_sixdof_size[(sizeof(PibSixDof) == 0x70) ? 1 : -1];
typedef char pib_check_sixdof_rw[(offsetof(PibSixDof, rw) == 0x20) ? 1 : -1];
typedef char pib_check_sixdof_err[(offsetof(PibSixDof, error) == 0x44) ? 1 : -1];

// ---- libtrackingclient.pxr.so algo_result_t (size 0x170 = 368 bytes) ----
// Verified against live pvrtrackingservice ashmem type=3 ring buffer (inode=38006),
// libpico_controller_tracking.client.so (alg_get_controller_data_new / predict_motion_new),
// and libpxrruntime.so (0xad0ec).
typedef struct {
    int64_t  timestamp_ns;     // +0x00: QTimer ns inside ring buffer; mono ns on output
    double   x, y, z;          // +0x08..+0x1f: millimeters (pre-+90deg-Z frame in ring buffer)
    double   rw, rx, ry, rz;   // +0x20..+0x3f: w, x, y, z (pre-+90deg-Z frame in ring buffer)
    uint8_t  type;             // +0x40: 1 = 6DoF valid, 0 = disconnected/invalid
    uint8_t  confidence;       // +0x41: 1 = tracked, 0 = untracked
    uint8_t  pad42[2];         // +0x42..+0x43
    int32_t  error;            // +0x44: 0 = OK
    double   model_type;       // +0x48: 1.0 = PICO 4 / Phoenix controller
    uint8_t  is_6dof_hw;       // +0x50: MUST be 1 on both hands to enter 6DoF alg_get_controller_data_new
    uint8_t  pad51;            // +0x51
    uint8_t  track_state;      // +0x52: 1 = active 6DoF, 2 = offline
    uint8_t  pad53[5];         // +0x53..+0x57
    uint8_t  pose_type;        // +0x58: overwritten by TrackingClient::GetControllerData with pose_type arg
    uint8_t  reserved59[0x87]; // +0x59..+0xdf
    double   lin_vel[3];       // +0xe0..+0xf7: mm/s
    double   lin_acc[3];       // +0xf8..+0x10f: mm/s^2
    double   ang_vel[3];       // +0x110..+0x127: rad/s (body frame in ring buffer; world frame on output)
    double   ang_acc[3];       // +0x128..+0x13f: rad/s^2
    uint8_t  tail140[0x30];    // +0x140..+0x16f
} PibAlgoResult;

typedef char pib_check_algo_size[(sizeof(PibAlgoResult) == 0x170) ? 1 : -1];
typedef char pib_check_algo_rw[(offsetof(PibAlgoResult, rw) == 0x20) ? 1 : -1];
typedef char pib_check_algo_conf[(offsetof(PibAlgoResult, confidence) == 0x41) ? 1 : -1];
typedef char pib_check_algo_model[(offsetof(PibAlgoResult, model_type) == 0x48) ? 1 : -1];
typedef char pib_check_algo_6dof[(offsetof(PibAlgoResult, is_6dof_hw) == 0x50) ? 1 : -1];
typedef char pib_check_algo_pose_type[(offsetof(PibAlgoResult, pose_type) == 0x58) ? 1 : -1];
typedef char pib_check_algo_lv[(offsetof(PibAlgoResult, lin_vel) == 0xe0) ? 1 : -1];
typedef char pib_check_algo_av[(offsetof(PibAlgoResult, ang_vel) == 0x110) ? 1 : -1];

// ---- pvrtrackingservice ashmem type=3 ring buffer header (size 0x28 = 40 bytes) ----
// Total live buffer size: 0x28 + 50 * 0x2e0 = 0x8fe8 (36,840 bytes).
typedef struct {
    uint32_t version;      // +0x00: 1
    uint32_t elem_size;    // +0x04: 0x2e0 = 2 * sizeof(PibAlgoResult)
    uint32_t capacity;     // +0x08: 50
    int32_t  write_index;  // +0x0c: latest valid slot [0..capacity-1], or -1 if empty
    uint32_t data_offset;  // +0x10: 0x28
    uint32_t count;        // +0x14: number of filled slots [0..capacity]
    uint32_t reserved[4];  // +0x18..+0x27
} PibControllerRingHeader;

typedef char pib_check_ring_hdr_size[(sizeof(PibControllerRingHeader) == 0x28) ? 1 : -1];
typedef char pib_check_ring_widx[(offsetof(PibControllerRingHeader, write_index) == 0x0c) ? 1 : -1];
typedef char pib_check_ring_doff[(offsetof(PibControllerRingHeader, data_offset) == 0x10) ? 1 : -1];

// ---- C function pointer typedefs ----
typedef int  (*FnGetPhyControllerConnectState)(int controller_id);
typedef int  (*FnGetPhyControllerInputData)(pxrControllerInputData_* out);
typedef int  (*FnGetPhyControllerTrackingData)(int hand, int64_t predict_ns, pxrTracking_* out, float* head_sensor);
typedef int  (*FnGetPhyControllerTrackingDataGripPose)(int hand, pxrPosef_* in_raw, pxrPosef_* out_grip);
typedef int  (*FnGetPhyControllerMainInputHandle)(int* out_hand);
typedef int  (*FnGetActiveInputDeviceType)(pxrActiveInputDeviceType* out_type);
typedef int  (*FnSetPhyControllerVibrate)(int hand, float strength, int duration_ms);
typedef int  (*FnSetPhyControllerVibrateEvent)(int hand, float strength, int duration_ms, int frequency);
typedef void (*FnConnectCallback)(const pxrConnectStatus* status);
typedef void (*FnActiveInputCallback)(const pxrActiveInputDeviceType* type);
typedef int  (*FnRegisterInputDeviceConnectCallback)(FnConnectCallback cb);
typedef int  (*FnRegisterHandTrackingInputDeviceChangeCallback)(FnActiveInputCallback cb);

// libvirtualinputclient.so
typedef void* (*FnPvrVirtualInputCreate)(void);
typedef int   (*FnPvrVirtualInputSendkey)(void* client, int keycode, int is_down);
typedef void  (*FnPvrVirtualInputDestroy)(void* client);

// libtrackingclient.pxr.so
typedef void* (*FnTrackingCreateClient)(void);
typedef int   (*FnGetHeadTrackingData)(void* client, int64_t predict_ns, PibSixDof* out, int flags);
typedef int   (*FnGetControllerTrackingDataBuffer)(void* client, int* out_fd, int* out_size);
typedef int   (*FnGetHandTrackingEnabled)(void* client, int* out_enabled);

// PICO 5.13.7 InputDeviceManager internal layout (guarded at runtime via dladdr!)
#define PXR_IDM_OFF_PHY_CONTROLLER   0x10
#define PXR_IDM_OFF_VIRTUAL_HAND     0x18
#define PXR_PHY_OFF_CONNECT_CB       0x1b0
#define PXR_VHAND_OFF_ACTIVE_CB      0xd38

// PICO virtual keycodes (verified in get_CV3controller_key_callback)
#define PXR_VKEY_HOME                0x003
#define PXR_VKEY_LEFT_HOME           0x385 /* 901 when persist.pico.diffhomekey=true */
#define PXR_VKEY_RIGHT_HOME          0x386 /* 902 when persist.pico.diffhomekey=true */
#define PXR_VKEY_RIGHT_SCREENSHOT    0x388 /* 904 */

#ifdef __cplusplus
}
#endif
