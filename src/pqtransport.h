// Copyright (c) 2026 The OrganicLife Coin developers
// Distributed under the MIT software license, see the accompanying file COPYING.
#ifndef ORGANICLIFE_PQTRANSPORT_H
#define ORGANICLIFE_PQTRANSPORT_H

#include <uint256.h>
#include <array>
#include <string>
#include <vector>

// Explicit opt-in. Handshake before VERSION, then one authenticated record per
// message. A connection has one receive thread. All writes and the transition
// to encrypted traffic are serialized by cs_vSend.
class PQTransport {
    using Bytes = std::vector<unsigned char>;
    std::array<unsigned char, 64> seed{};
    std::array<unsigned char, 32> sendKey{}, recvKey{};
    uint64_t sendSeq{0}, recvSeq{0};
    bool sendDead{false};
    Bytes offer;
    uint256 binding;
public:
    static constexpr size_t OVERHEAD = 12 + 16;
    static constexpr size_t OFFER = 1184;
    static constexpr size_t REPLY = 1088;
    bool required{false};
    PQTransport() = default;
    PQTransport(const PQTransport&) = delete;
    PQTransport& operator=(const PQTransport&) = delete;
    ~PQTransport();
    const uint256& Binding() const { return binding; }
    bool Active() const { return !binding.IsNull(); }
    bool Start(Bytes& out);
    bool Finish(bool inbound, const uint256& genesis, const Bytes& input, Bytes& reply);
    bool Seal(std::string& command, Bytes& data);
    void PoisonSend();
    bool Open(std::string& command, Bytes& data);
    void Reset();
};
#endif
