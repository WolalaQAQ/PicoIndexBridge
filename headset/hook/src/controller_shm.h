#pragma once
// Shared-memory ring-buffer encoder & lock-free publisher for PICO OS 5.13.7
// mControllerTrackingDataBuffer (AlgorithmManager::getSharedMemory(type=3)).
//
// Compiled into BOTH libpib_hook.so (Android ARM64) and pib_tests.exe (PC host tests).

#include <stddef.h>
#include <stdint.h>
#include "../../../protocol/pib_protocol.h"
#include "pico_abi.h"

namespace pib {

constexpr uint64_t kControllerShmMotionMaxAgeMs = 80;
inline constexpr char kPublicControllerAshmemName[] = "pib_public_controller";

// Validate a mapped mControllerTrackingDataBuffer header and backing size.
bool ValidateControllerRingHeader(const void* ring_base, size_t ring_bytes);

// Encode a single controller hand from PICO Global OpenXR space (meters, right-handed,
// wire quaternion qx,qy,qz,qw) into the exact pre-transform PibAlgoResult expected inside
// the type=3 ashmem ring buffer so that:
//   libtrackingclient.pxr.so::GetControllerData1 -> alg_get_controller_data_new
// outputs the exact global pose and applies PICO's native pose_offset + origin_offset
// for the local pose. Fresh frames include bounded motion for native consumers.
//
// `hand`: 0 = left, 1 = right.
// `qtimer_ns`: current ARM CNTVCT_EL0 time in nanoseconds (matching TrackingUtils::getQtimerNs).
// `frame_age_ms`: elapsed BOOTTIME since the last accepted frame. At 80 ms the pose
// is still published with the fresh QTimer timestamp, but all motion fields are zero.
void EncodeControllerAlgoResult(int hand,
                                const PibControllerHand& src,
                                int64_t qtimer_ns,
                                uint64_t frame_age_ms,
                                PibAlgoResult* out);

struct PibLivePoseShm;
void EncodeLivePoseControllerSample(int hand, const PibLivePoseShm& pose, PibAlgoResult* out);

// Publish selected hand(s) into the next ring-buffer slot with release ordering.
// For any hand with `write_hand[h] == false`, preserves the existing bytes from the
// current slot. The caller must have ownership of the entire ring.
// Returns false if header validation fails or neither hand is selected.
bool PublishControllerRingSlot(void* ring_base,
                               size_t ring_bytes,
                               const bool write_hand[2],
                               const PibAlgoResult hands[2]);

} // namespace pib
