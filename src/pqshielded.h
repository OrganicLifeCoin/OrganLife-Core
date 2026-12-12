// Copyright (c) 2026 The OrganicLife Coin developers
// Distributed under the MIT software license, see the accompanying file COPYING.
#ifndef ORGANICLIFE_PQSHIELDED_H
#define ORGANICLIFE_PQSHIELDED_H

#include <pqtransaction.h>
#include <pqshieldedstate.h>

// Public activation uses the median time of the candidate block’s parent.
namespace pqshielded {
constexpr uint8_t MODE = 9;
constexpr size_t MAX_STATEMENT = 4375;
constexpr size_t MAX_PROOF = 1024 * 1024;
constexpr size_t MAX_CARRIER = MAX_STATEMENT + MAX_PROOF + 2 * pq::AUTH_SIZE + 21;
constexpr size_t MAX_TX_SIZE = MAX_CARRIER + 1024;
constexpr int ACTIVATION_HEIGHT = 200; // regtest
constexpr int64_t TESTNET_MTP = 1797638400; // 2026-12-19 00:00 UTC
constexpr int64_t MAINNET_MTP = 1799452800; // 2027-01-09 00:00 UTC
constexpr size_t ENVELOPE_SIZE = 1204;
constexpr CAmount MAX_AMOUNT = 77777777700000000;
struct Payload {
    std::vector<pq::Authorization> authorizations;
    std::vector<unsigned char> statement;
    std::vector<unsigned char> proof;
};
struct PublicStatement {
    uint8_t action{};
    Digest root{};
    uint32_t occupied{};
    CAmount deposit{}, withdrawal{}, fee{};
    std::vector<Digest> nullifiers, commitments;
};
bool DecodePublicStatement(const Bytes& bytes, PublicStatement& statement);
bool IsExperiment(const CTransaction& tx);
bool Active(const CChainParams& params, int height, int64_t parent_mtp = 0);
bool CheckStructure(const CTransaction& tx, const CChainParams& params, std::string& reason);
CAmount ValueBalance(const CTransaction& tx);
// Trusted chainstate inputs only. No signature/proof check or mutation here.
bool FundingCoins(const CCoinsViewCache& view, const CTransaction& tx,
                  const CChainParams& params, int spend_height,
                  std::vector<CTxOut>& prevouts, std::string& reason);

std::vector<unsigned char> EncodePayload(const Payload& payload);
bool DecodePayload(const CTransaction& tx, Payload& payload);
// Shared public-effects encoding for private preparation and final binding.
bool BaseEffects(const CTransaction& tx, const std::vector<CTxOut>& prevouts,
                 const CChainParams& params, uint8_t action, Bytes& effects,
                 CAmount& deposit, CAmount& withdrawal, std::string& reason);
// prevouts must come from the trusted UTXO view, in complete input order.
// Replaces the statement's base effects with actual transaction effects.
bool BindStatement(const CTransaction& tx, const std::vector<CTxOut>& prevouts,
                   const CChainParams& params, const std::vector<unsigned char>& statement,
                   std::vector<unsigned char>& bound, CAmount& value_balance, std::string& reason);
// Create the proof before signing; signatures bind its exact bounded bytes.
std::vector<unsigned char> SignatureMessage(const std::vector<unsigned char>& statement,
                                          const Payload& payload, uint32_t input);
Span<const unsigned char> SignatureContext(const CChainParams& params);
bool CheckFunding(const CTransaction& tx, const std::vector<CTxOut>& prevouts,
                  const CChainParams& params, Payload& payload, CAmount& value_balance,
                  std::string& reason);
// Checks binding, funding signatures and proof ONLY, not pool state or admission.
bool VerifyExperiment(const CTransaction& tx, const std::vector<CTxOut>& prevouts,
                      const CChainParams& params, CAmount& value_balance, std::string& reason);
} // namespace pqshielded
#endif
