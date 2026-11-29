#pragma once
// Authenticated WinSock2 LAN UDP bridge between PC daemon and headset hook.

#include <cstdint>
#include <string>
#include <vector>
#include "pib_protocol.h"

namespace pib {

struct ReceivedHmdState {
    bool     valid = false;
    uint64_t seq = 0;
    uint64_t rx_time_ms = 0;
    uint64_t headset_time_ns = 0;
    bool     hmd_pose_valid = false;
    bool     phys_left_connected = false;
    bool     phys_right_connected = false;
    bool     virtual_active = false;
    uint32_t status_flags = 0;
    float    hmd_q[4] = {0, 0, 0, 1}; // x, y, z, w
    float    hmd_p[3] = {0, 0, 0};
};

struct ReceivedHapticEvent {
    uint8_t  hand = 0;
    float    amplitude = 0.0f;
    float    frequency_hz = 0.0f;
    uint32_t duration_ms = 0;
};

class UdpBridge {
public:
    UdpBridge();
    ~UdpBridge();

    // local_port = 0 lets OS choose an ephemeral port (or pass explicit port for tests).
    bool Open(const std::string& token_hex,
              const std::string& target_ip,
              uint16_t target_port,
              uint16_t local_port = 0,
              std::string* err = nullptr);
    void Close();

    bool IsOpen() const { return sock_ != ~0ull; }
    uint16_t LocalPort() const { return local_port_; }
    std::string PeerIp() const { return peer_ip_; }
    bool HasPeer() const { return peer_known_; }

    // Send discovery probe (unicast to target_ip if configured, else broadcast 255.255.255.255).
    // When also_broadcast is true and a unicast peer is set, also sends a LAN broadcast fallback.
    bool SendDiscover(bool also_broadcast = false);

    // Send controller frame to learned/configured headset peer.
    bool SendControllerFrame(PibControllerFramePacket& pkt);

    // Non-blocking drain of incoming headset packets (PIB_MSG_HMD_POSE and PIB_MSG_HAPTIC).
    void PollIncoming(uint64_t now_ms,
                      ReceivedHmdState& hmd_out,
                      std::vector<ReceivedHapticEvent>& haptics_out);

private:
    bool SendRaw(const void* data, size_t len, bool allow_broadcast);
    bool SendBroadcastRaw(const void* data, size_t len);

    uintptr_t sock_ = ~0ull;
    uint8_t   key_[32]{};
    bool      key_valid_ = false;
    uint16_t  local_port_ = 0;
    uint16_t  target_port_ = PIB_DEFAULT_HEADSET_PORT;
    std::string configured_ip_;
    std::string peer_ip_;
    uint32_t  peer_addr_be_ = 0;
    uint16_t  peer_port_be_ = 0;
    bool      peer_known_ = false;
    uint64_t  tx_seq_ = 0;
    uint64_t  last_rx_hmd_seq_ = 0;
    uint64_t  last_rx_haptic_seq_ = 0;
};

} // namespace pib
