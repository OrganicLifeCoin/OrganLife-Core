// Copyright (c) 2026 The OrganicLife Coin developers
// Distributed under the MIT software license, see the accompanying file COPYING.

#ifndef ORGANICLIFE_WALLET_PQSHIELDEDKEY_H
#define ORGANICLIFE_WALLET_PQSHIELDEDKEY_H

#include <wallet/pqkey.h>
#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
#include <primitives/transaction.h>
#include <pqshieldedstate.h>
#include <pqshielded.h>
#include <future>
#include <memory>
struct OlcIncomingKey;
#include <atomic>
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
bool Available();
std::string EncodeAddress(const Recipient& receiver);
bool DecodeAddress(const std::string& address, Recipient& receiver);
// A fixed-size encrypted row hides the number of owned outputs. Each slot
// holds the output index, receiver ID, plaintext note and nullifier.
constexpr size_t NOTE_SLOT_SIZE = 1 + 32 + 88 + 40;
using NoteCacheRow = std::array<unsigned char, 24 + 16 + 1 + 2 * NOTE_SLOT_SIZE>;
// Never persist positions, spend flags or proof reservations in this cache.
struct Note {
    COutPoint outpoint;
    Recipient recipient{};
    Secret plaintext;
    CAmount value{0};
    pqshielded::Digest commitment{}, nullifier{};
    Optional<uint32_t> position;
    bool spent{false}, pending_spend{false}, proving{false};
};
struct Spend {
    Note note;
    Secret secret;
    pqshielded::MembershipWitness witness;
};
struct Output { Recipient recipient{}; CAmount value{0}; };
struct ProofJob {
    uint256 id;
    struct Reservation { COutPoint outpoint; pqshielded::Digest commitment{}, nullifier{}; uint32_t index{}; };
    CMutableTransaction transaction;
    std::vector<CTxOut> prevouts;
    std::vector<Reservation> reservations;
    uint256 genesis;
    pqshielded::PublicStatement expected; // Compare output count, not fresh commitment digests.
    std::atomic<bool> cancelled{false};
    std::future<pqshielded::Payload> future;
    Optional<pqshielded::Payload> ready;
};
bool MatchesRequest(const pqshielded::PublicStatement& expected, const pqshielded::PublicStatement& actual);
bool EncodeRequest(uint8_t action, const pqshielded::Digest& root, uint32_t occupied,
                   CAmount deposit, CAmount withdrawal, CAmount fee, const pqshielded::Bytes& effects,
                   const std::vector<Spend>& spends, const std::vector<Output>& outputs,
                   Secret& request, std::string& reason);
uint256 ID(const Recipient& recipient, const uint256& genesis);
bool Generate(Secret& secret, Recipient& recipient);
bool Store(const Secret& secret, const Secret& master, const uint256& genesis, bool encrypt, Record& record);
bool Read(const Record& record, const Secret& master, const uint256& genesis, Secret& secret);
#endif
} // namespace pqshwallet
#endif
