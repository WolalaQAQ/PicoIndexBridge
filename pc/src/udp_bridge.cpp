#include "pib/udp_bridge.hpp"

#include <cstring>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#endif

namespace pib {

namespace {
#ifdef _WIN32
struct WsaInit {
    WsaInit() {
        WSADATA wsa{};
        WSAStartup(MAKEWORD(2, 2), &wsa);
    }
};
void EnsureWsa() {
    static WsaInit init;
}
#endif
} // namespace

UdpBridge::UdpBridge() = default;

UdpBridge::~UdpBridge() {
    Close();
}

bool UdpBridge::Open(const std::string& token_hex,
                     const std::string& target_ip,
                     uint16_t target_port,
                     uint16_t local_port,
                     std::string* err) {
    Close();
    if (!pib_parse_hex_key(token_hex.c_str(), key_)) {
        if (err) *err = "invalid 64-hex token";
        return false;
    }
    key_valid_ = true;
    target_port_ = target_port ? target_port : PIB_DEFAULT_HEADSET_PORT;
    configured_ip_ = target_ip;
    peer_known_ = false;
    peer_ip_.clear();
    peer_addr_be_ = 0;
    peer_port_be_ = 0;
    tx_seq_ = 0;
    last_rx_hmd_seq_ = 0;
    last_rx_haptic_seq_ = 0;

#ifdef _WIN32
    EnsureWsa();
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) {
        if (err) *err = "socket() failed";
        return false;
    }
    u_long nonblock = 1;
    ioctlsocket(s, FIONBIO, &nonblock);
    BOOL bcast = TRUE;
    setsockopt(s, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&bcast), sizeof(bcast));
    BOOL reuse = TRUE;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));

    sockaddr_in bind_addr{};
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    bind_addr.sin_port = htons(local_port);
    if (bind(s, reinterpret_cast<const sockaddr*>(&bind_addr), sizeof(bind_addr)) != 0) {
        closesocket(s);
        if (err) *err = "bind() failed";
        return false;
    }
    sockaddr_in actual{};
    int alen = sizeof(actual);
    if (getsockname(s, reinterpret_cast<sockaddr*>(&actual), &alen) == 0) {
        local_port_ = ntohs(actual.sin_port);
    }

    if (!configured_ip_.empty()) {
        in_addr a{};
        if (inet_pton(AF_INET, configured_ip_.c_str(), &a) == 1) {
            peer_addr_be_ = a.s_addr;
            peer_port_be_ = htons(target_port_);
            peer_ip_ = configured_ip_;
            peer_known_ = true;
        }
    }

    sock_ = static_cast<uintptr_t>(s);
    return true;
#else
    if (err) *err = "Win32 only";
    return false;
#endif
}

void UdpBridge::Close() {
#ifdef _WIN32
    if (sock_ != ~0ull) {
        closesocket(static_cast<SOCKET>(sock_));
        sock_ = ~0ull;
    }
#endif
    local_port_ = 0;
    peer_known_ = false;
}

bool UdpBridge::SendRaw(const void* data, size_t len, bool allow_broadcast) {
#ifdef _WIN32
    if (sock_ == ~0ull) return false;
    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    if (peer_known_) {
        dst.sin_addr.s_addr = peer_addr_be_;
        dst.sin_port = peer_port_be_;
    } else if (allow_broadcast) {
        dst.sin_addr.s_addr = htonl(INADDR_BROADCAST);
        dst.sin_port = htons(target_port_);
    } else {
        return false;
    }
    int sent = sendto(static_cast<SOCKET>(sock_),
                      reinterpret_cast<const char*>(data),
                      static_cast<int>(len),
                      0,
                      reinterpret_cast<const sockaddr*>(&dst),
                      sizeof(dst));
    return sent == static_cast<int>(len);
#else
    (void)data; (void)len; (void)allow_broadcast;
    return false;
#endif
}

bool UdpBridge::SendBroadcastRaw(const void* data, size_t len) {
#ifdef _WIN32
    if (sock_ == ~0ull) return false;
    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_addr.s_addr = htonl(INADDR_BROADCAST);
    dst.sin_port = htons(target_port_);
    int sent = sendto(static_cast<SOCKET>(sock_),
                      reinterpret_cast<const char*>(data),
                      static_cast<int>(len),
                      0,
                      reinterpret_cast<const sockaddr*>(&dst),
                      sizeof(dst));
    return sent == static_cast<int>(len);
#else
    (void)data; (void)len;
    return false;
#endif
}

bool UdpBridge::SendDiscover(bool also_broadcast) {
    if (!key_valid_) return false;
    PibDiscoverPacket pkt{};
    pkt.hdr.magic = PIB_MAGIC;
    pkt.hdr.version = PIB_VERSION;
    pkt.hdr.type = PIB_MSG_DISCOVER;
    pkt.hdr.payload_len = static_cast<uint16_t>(sizeof(pkt) - sizeof(PibHeader));
    pkt.hdr.seq = ++tx_seq_;
    pkt.pc_port = local_port_;
    pkt.flags = 0;
    pib_sign_packet(&pkt, sizeof(pkt), key_);
    const bool primary = SendRaw(&pkt, sizeof(pkt), true);
    if (also_broadcast && peer_known_) {
        const bool bcast = SendBroadcastRaw(&pkt, sizeof(pkt));
        return primary || bcast;
    }
    return primary;
}

bool UdpBridge::SendControllerFrame(PibControllerFramePacket& pkt) {
    if (!key_valid_ || !peer_known_) return false;
    pkt.hdr.magic = PIB_MAGIC;
    pkt.hdr.version = PIB_VERSION;
    pkt.hdr.type = PIB_MSG_CONTROLLER_FRAME;
    pkt.hdr.payload_len = static_cast<uint16_t>(sizeof(pkt) - sizeof(PibHeader));
    pkt.hdr.seq = ++tx_seq_;
    pib_sign_packet(&pkt, sizeof(pkt), key_);
    return SendRaw(&pkt, sizeof(pkt), false);
}

void UdpBridge::PollIncoming(uint64_t now_ms,
                             ReceivedHmdState& hmd_out,
                             std::vector<ReceivedHapticEvent>& haptics_out) {
#ifdef _WIN32
    if (sock_ == ~0ull || !key_valid_) return;
    uint8_t buf[1024];
    for (int i = 0; i < 32; ++i) {
        sockaddr_in src{};
        int slen = sizeof(src);
        int n = recvfrom(static_cast<SOCKET>(sock_),
                         reinterpret_cast<char*>(buf),
                         static_cast<int>(sizeof(buf)),
                         0,
                         reinterpret_cast<sockaddr*>(&src),
                         &slen);
        if (n <= 0) break;
        if (!pib_verify_packet(buf, static_cast<size_t>(n), key_)) continue;

        PibHeader hdr{};
        std::memcpy(&hdr, buf, sizeof(hdr));

        // Learn headset IP/port from verified response
        peer_addr_be_ = src.sin_addr.s_addr;
        peer_port_be_ = src.sin_port;
        char ip_str[INET_ADDRSTRLEN]{};
        if (inet_ntop(AF_INET, &src.sin_addr, ip_str, sizeof(ip_str))) {
            peer_ip_ = ip_str;
        }
        peer_known_ = true;

        if (hdr.type == PIB_MSG_HMD_POSE && static_cast<size_t>(n) == sizeof(PibHmdPosePacket)) {
            const bool stream_active = hmd_out.valid && (now_ms >= hmd_out.rx_time_ms) &&
                                       (now_ms - hmd_out.rx_time_ms < 2500ull);
            if (stream_active && hdr.seq <= last_rx_hmd_seq_) continue;
            if (!stream_active && hdr.seq < last_rx_hmd_seq_) {
                last_rx_haptic_seq_ = 0;
            }
            last_rx_hmd_seq_ = hdr.seq;
            PibHmdPosePacket pkt{};
            std::memcpy(&pkt, buf, sizeof(pkt));
            hmd_out.valid = true;
            hmd_out.seq = pkt.hdr.seq;
            hmd_out.rx_time_ms = now_ms;
            hmd_out.headset_time_ns = pkt.headset_time_ns;
            hmd_out.hmd_pose_valid = pkt.hmd_valid != 0;
            hmd_out.phys_left_connected = pkt.phys_left_connected != 0;
            hmd_out.phys_right_connected = pkt.phys_right_connected != 0;
            hmd_out.virtual_active = pkt.virtual_active != 0;
            hmd_out.status_flags = pkt.status_flags;
            std::memcpy(hmd_out.hmd_q, pkt.hmd_q, sizeof(pkt.hmd_q));
            std::memcpy(hmd_out.hmd_p, pkt.hmd_p, sizeof(pkt.hmd_p));
        } else if (hdr.type == PIB_MSG_HAPTIC && static_cast<size_t>(n) == sizeof(PibHapticPacket)) {
            if (hdr.seq <= last_rx_haptic_seq_ && hdr.seq > 1) continue;
            last_rx_haptic_seq_ = hdr.seq;
            PibHapticPacket pkt{};
            std::memcpy(&pkt, buf, sizeof(pkt));
            haptics_out.push_back({pkt.hand, pkt.amplitude, pkt.frequency, pkt.duration_ms});
        }
    }
#else
    (void)now_ms; (void)hmd_out; (void)haptics_out;
#endif
}

} // namespace pib
