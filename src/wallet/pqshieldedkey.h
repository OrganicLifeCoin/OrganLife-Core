// Copyright (c) 2026 The OrganicLife Coin developers
// Distributed under the MIT software license, see the accompanying file COPYING.

#ifndef ORGANICLIFE_WALLET_PQSHIELDEDKEY_H
#define ORGANICLIFE_WALLET_PQSHIELDEDKEY_H

#include <wallet/pqkey.h>
#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
#include <primitives/transaction.h>
#include <pqshieldedstate.h>
#endif

namespace pqshwallet {
constexpr size_t SECRET_SIZE = 104;
constexpr size_t RECIPIENT_SIZE = 1224;
using Recipient = std::array<unsigned char, RECIPIENT_SIZE>;
using Secret = pqwallet::SecureBytes;

struct PlainSecret {
    Secret bytes;
    template <typename Stream> void Serialize(Stream& stream) const {
        if (bytes.size() != SECRET_SIZE) throw std::ios_base::failure("invalid shielded receiver secret size");
        stream.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    }
    template <typename Stream> void Unserialize(Stream& stream) {
        bytes.resize(SECRET_SIZE);
        stream.read(reinterpret_cast<char*>(bytes.data()), bytes.size());
    }
};

// Internal experimental custody record, not a receiving address or key export.
// Fixed lengths bound deserialization; encrypted records never serialize secrets.
struct Record {
    uint8_t version{255};
    Recipient recipient{};
    PlainSecret plaintext;
    std::array<unsigned char, 24> nonce{};
    std::array<unsigned char, SECRET_SIZE + 16> ciphertext{};
    SERIALIZE_METHODS(Record, obj) {
        READWRITE(obj.version);
        if (obj.version > 1) throw std::ios_base::failure("unsupported shielded receiver record");
        READWRITE(obj.recipient);
        if (obj.version == 0) READWRITE(obj.plaintext);
        else READWRITE(obj.nonce, obj.ciphertext);
    }
};

#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
// Ephemeral fully-unlocked snapshot; only encrypted envelopes persist in CWalletTx.
struct Note {
    COutPoint outpoint;
    Recipient recipient{};
    Secret plaintext;
    CAmount value{0};
    pqshielded::Digest commitment{}, nullifier{};
    Optional<uint32_t> position;
    bool spent{false}, pending_spend{false};
};
struct Spend {
    Note note;
    Secret secret;
    pqshielded::MembershipWitness witness;
};
uint256 ID(const Recipient& recipient, const uint256& genesis);
bool Generate(Secret& secret, Recipient& recipient);
bool Store(const Secret& secret, const Secret& master, const uint256& genesis, bool encrypt, Record& record);
bool Read(const Record& record, const Secret& master, const uint256& genesis, Secret& secret);
#endif
} // namespace pqshwallet
#endif
