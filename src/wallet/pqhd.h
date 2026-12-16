// Copyright (c) 2026 The OrganicLife Coin developers
// Distributed under the MIT software license, see the accompanying file COPYING.
#ifndef ORGANICLIFE_WALLET_PQHD_H
#define ORGANICLIFE_WALLET_PQHD_H
#include <wallet/pqkey.h>
#include <array>

namespace pqhd {
using Bytes = pqwallet::SecureBytes;
enum Branch : uint8_t { RECEIVE, CHANGE, OPERATOR, SHIELDED, BRANCHES };
using Counters = std::array<uint32_t, BRANCHES>;
struct State {
    uint8_t version{0};
    uint256 genesis;
    Counters next{};
    std::array<unsigned char, 24> nonce{};
    std::array<unsigned char, 48> encrypted{};
    SERIALIZE_METHODS(State, obj) {
        READWRITE(obj.version, obj.genesis, obj.next, obj.nonce, obj.encrypted);
    }
};
bool Decode(const SecureString& phrase, Bytes& entropy);
bool Encode(const Bytes& entropy, SecureString& phrase);
bool PhraseFile(const fs::path& path, bool restore, Bytes& entropy);
bool Seal(const Bytes& entropy, const Bytes& master, State& state);
bool Open(const State& state, const Bytes& master, Bytes& entropy);
Bytes Derive(const Bytes& entropy, const uint256& genesis, Branch branch, uint32_t index);
}
#endif
