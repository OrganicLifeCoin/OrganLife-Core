// Copyright (c) 2026 The OrganicLife Coin developers
// Distributed under the MIT software license, see the accompanying file COPYING.
#include <pqshielded.h>
#include <crypto/pqverifycache.h>
#include <chainparams.h>
#include <streams.h>
#include <algorithm>
#include <set>

extern "C" int32_t olc_pqsh_verify_experiment(const uint8_t*, size_t, const uint8_t*, size_t);

namespace pqshielded {
namespace {
bool Fail(std::string& reason, const char* message) { reason = message; return false; }
bool ReadBounded(CDataStream& s, std::vector<unsigned char>& bytes, size_t maximum)
{
    const auto size = ReadCompactSize(s);
    if (size == 0 || size > maximum || size > s.size()) return false;
    bytes.resize(size);
    s.read(reinterpret_cast<char*>(bytes.data()), size);
    return true;
}
struct PublicFields {
    PublicStatement statement;
    size_t prefix_size{};
    std::vector<unsigned char> envelopes;
};
bool ReadStatement(const std::vector<unsigned char>& bytes, PublicFields& fields)
{
    if (bytes.size() < 119 || bytes.size() > MAX_STATEMENT) return false;
    auto& p = fields.statement;
    CDataStream s(bytes, SER_NETWORK, 0);
    std::array<unsigned char, 8> magic;
    std::array<char, 32> id;
    uint32_t version;
    uint8_t inputs, outputs;
    s >> magic;
    s.read(id.data(), id.size());
    s >> version >> p.action >> inputs >> outputs;
    const std::array<unsigned char, 8> expected{{'O','L','C','S','H','L','D','0'}};
    if (magic != expected || std::string(id.data(), id.size()) != "OLC-PQSH-offline-experiment-0000" ||
        version != 0 || inputs > 2 || outputs > 2 ||
        !((p.action == 0 && inputs == 0 && outputs >= 1) ||
          (p.action == 1 && inputs >= 1 && outputs >= 1) ||
          (p.action == 2 && inputs >= 1))) return false;
    auto digest = [&s]() {
        std::array<uint64_t, 5> words;
        for (auto& word : words) {
            s >> word;
            if (word >= UINT64_C(0xffffffff00000001)) throw std::ios_base::failure("noncanonical digest");
        }
        return words;
    };
    p.root = digest();
    s >> p.occupied;
    uint64_t deposit, withdrawal, fee;
    s >> deposit >> withdrawal >> fee;
    if (deposit > uint64_t(MAX_AMOUNT) || withdrawal > uint64_t(MAX_AMOUNT) || fee > uint64_t(MAX_AMOUNT) ||
        (p.action == 0) != (deposit > 0) || (p.action == 2) != (withdrawal > 0) ||
        fee > uint64_t(MAX_AMOUNT) - withdrawal) return false;
    p.deposit = deposit; p.withdrawal = withdrawal; p.fee = fee;
    p.nullifiers.resize(inputs); p.commitments.resize(outputs);
    for (auto* digests : {&p.nullifiers, &p.commitments}) {
        std::set<Digest> seen;
        for (auto& value : *digests) {
            value = digest();
            if (!seen.insert(value).second) return false;
        }
    }
    fields.prefix_size = bytes.size() - s.size();
    uint32_t effects_size, base_size, records;
    s >> effects_size;
    if (effects_size > 4096 || effects_size != s.size() || effects_size < 8) return false;
    s >> base_size;
    if (base_size > s.size() - 4) return false;
    s.ignore(base_size);
    s >> records;
    if (records != outputs || s.size() != records * ENVELOPE_SIZE) return false;
    fields.envelopes.assign(s.begin(), s.end());
    return true;
}
bool Sum(const std::vector<CTxOut>& outputs, CAmount& total)
{
    total = 0;
    for (const auto& out : outputs) {
        pq::KeyID id;
        if (out.nValue < 0 || out.nValue > MAX_AMOUNT - total || !pq::ExtractID(out.scriptPubKey, id)) return false;
        total += out.nValue;
    }
    return true;
}
} // namespace

bool DecodePublicStatement(const Bytes& bytes, PublicStatement& statement)
{
    statement = {};
    try {
        PublicFields fields;
        if (!ReadStatement(bytes, fields)) return false;
        statement = std::move(fields.statement);
        return true;
    } catch (const std::exception&) { return false; }
}
std::vector<unsigned char> EncodePayload(const Payload& payload)
{
    if (payload.authorizations.size() > 2 || payload.statement.empty() || payload.statement.size() > MAX_STATEMENT ||
        payload.proof.empty() || payload.proof.size() > MAX_PROOF) return {};
    CDataStream s(SER_NETWORK, 0);
    s << uint8_t{1} << MODE << uint8_t(payload.authorizations.size());
    for (const auto& auth : payload.authorizations) s << auth.public_key << auth.signature;
    s << payload.statement << payload.proof;
    return {s.begin(), s.end()};
}
bool DecodePayload(const CTransaction& tx, Payload& payload)
{
    payload = {};
    if (tx.nVersion != 3 || tx.nType != CTransaction::PQ || tx.sapData || !tx.extraPayload ||
        tx.extraPayload->size() < 3 || tx.extraPayload->size() > MAX_CARRIER) return false;
    try {
        CDataStream s(*tx.extraPayload, SER_NETWORK, 0);
        uint8_t version, mode, count;
        s >> version >> mode >> count;
        if (version != 1 || mode != MODE || count > 2) return false;
        Payload decoded;
        decoded.authorizations.resize(count);
        for (auto& auth : decoded.authorizations) s >> auth.public_key >> auth.signature;
        if (!ReadBounded(s, decoded.statement, MAX_STATEMENT) || !ReadBounded(s, decoded.proof, MAX_PROOF) || !s.empty()) return false;
        payload = std::move(decoded);
        return true;
    } catch (const std::exception&) { return false; }
}
bool IsExperiment(const CTransaction& tx)
{
    return tx.nType == CTransaction::PQ && tx.extraPayload && tx.extraPayload->size() >= 2 &&
           (*tx.extraPayload)[1] == MODE;
}
bool Active(const CChainParams& params, int height, int64_t parent_mtp)
{
    if (height <= 0 || !pq::PaymentsActive(params, height)) return false;
    if (params.IsTestnet()) return parent_mtp >= TESTNET_MTP;
    return params.IsRegTestNet() && height >= ACTIVATION_HEIGHT;
}
bool CheckStructure(const CTransaction& tx, const CChainParams& params, std::string& reason)
{
    reason.clear();
    if (!params.SupportsPQ()) return Fail(reason, "bad-shielded-network");
    Payload payload;
    PublicStatement p;
    if (tx.IsCoinBase() || tx.IsCoinStake() || tx.vin.size() > 2 || tx.vout.size() > 2 ||
        tx.GetTotalSize() > MAX_TX_SIZE || !DecodePayload(tx, payload) ||
        payload.authorizations.size() != tx.vin.size() || !DecodePublicStatement(payload.statement, p))
        return Fail(reason, "bad-shielded-experiment-transaction");
    if ((p.action == 0 && tx.vin.empty()) || (p.action != 0 && !tx.vin.empty()) ||
        (p.action == 1 && !tx.vout.empty()) || (p.action == 2 && tx.vout.empty()))
        return Fail(reason, "bad-shielded-experiment-funding");
    CAmount output_value;
    if (!Sum(tx.vout, output_value) || (p.action == 2 && p.withdrawal != output_value))
        return Fail(reason, "bad-shielded-experiment-amount");
    std::set<COutPoint> seen;
    for (const auto& input : tx.vin)
        if (input.prevout.IsNull() || !input.scriptSig.empty() || !seen.insert(input.prevout).second)
            return Fail(reason, "bad-shielded-experiment-input");
    return true;
}
CAmount ValueBalance(const CTransaction& tx)
{
    Payload payload;
    PublicStatement p;
    if (!DecodePayload(tx, payload) || !DecodePublicStatement(payload.statement, p))
        throw std::runtime_error("invalid experimental shielded value balance");
    return p.withdrawal + p.fee - p.deposit;
}
bool BaseEffects(const CTransaction& tx, const std::vector<CTxOut>& prevouts, const CChainParams& params,
                 uint8_t action, Bytes& effects, CAmount& deposit, CAmount& withdrawal, std::string& reason)
{
    effects.clear(); deposit = 0; withdrawal = 0; reason.clear();
    if (!params.SupportsPQ()) return Fail(reason, "bad-shielded-network");
    if (action > 2 || tx.nVersion != 3 || tx.nType != CTransaction::PQ || tx.sapData || tx.IsCoinBase() || tx.IsCoinStake() ||
        tx.vin.size() > 2 || tx.vout.size() > 2 || prevouts.size() != tx.vin.size() ||
        tx.GetTotalSize() > MAX_CARRIER + 1024) return Fail(reason, "bad-shielded-experiment-transaction");
    CAmount input_value, output_value;
    if (!Sum(prevouts, input_value) || !Sum(tx.vout, output_value)) return Fail(reason, "bad-shielded-experiment-amount");
    if ((action == 0 && (tx.vin.empty() || input_value <= output_value)) ||
        (action != 0 && !tx.vin.empty()) || (action == 1 && !tx.vout.empty()))
        return Fail(reason, "bad-shielded-experiment-funding");
    std::set<COutPoint> seen;
    CDataStream base(SER_NETWORK, 0);
    base << params.GetConsensus().hashGenesisBlock << tx.nVersion << tx.nType << uint8_t{1} << MODE << action;
    WriteCompactSize(base, tx.vin.size());
    for (size_t i = 0; i < tx.vin.size(); ++i) {
        if (tx.vin[i].prevout.IsNull() || !tx.vin[i].scriptSig.empty() || !seen.insert(tx.vin[i].prevout).second)
            return Fail(reason, "bad-shielded-experiment-input");
        base << tx.vin[i].prevout << tx.vin[i].nSequence << prevouts[i];
    }
    base << tx.vout << tx.nLockTime;
    if (base.size() > 4096 - 8) return Fail(reason, "bad-shielded-experiment-effects-size");
    effects.assign(base.begin(), base.end());
    deposit = action == 0 ? input_value - output_value : 0;
    withdrawal = action == 2 ? output_value : 0;
    return true;
}
bool BindStatement(const CTransaction& tx, const std::vector<CTxOut>& prevouts, const CChainParams& params,
                   const std::vector<unsigned char>& statement, std::vector<unsigned char>& bound,
                   CAmount& value_balance, std::string& reason)
{
    bound.clear(); value_balance = 0; reason.clear();
    try {
        PublicFields fields;
        if (!ReadStatement(statement, fields)) return Fail(reason, "bad-shielded-experiment-statement");
        const auto& p = fields.statement;
        Bytes base;
        CAmount deposit, withdrawal;
        if (!BaseEffects(tx, prevouts, params, p.action, base, deposit, withdrawal, reason)) return false;
        if (p.deposit != deposit || p.withdrawal != withdrawal)
            return Fail(reason, "bad-shielded-experiment-funding");
        CDataStream effects(SER_NETWORK, 0);
        effects << uint32_t(base.size());
        effects.write(reinterpret_cast<const char*>(base.data()), base.size());
        effects << uint32_t(p.commitments.size());
        if (!fields.envelopes.empty()) effects.write(reinterpret_cast<const char*>(fields.envelopes.data()), fields.envelopes.size());
        if (effects.size() > 4096) return Fail(reason, "bad-shielded-experiment-effects-size");
        CDataStream result(SER_NETWORK, 0);
        result.write(reinterpret_cast<const char*>(statement.data()), fields.prefix_size);
        result << uint32_t(effects.size());
        result.write(effects.data(), effects.size());
        bound.assign(result.begin(), result.end());
        value_balance = p.withdrawal + p.fee - p.deposit;
        return true;
    } catch (const std::exception&) { return Fail(reason, "bad-shielded-experiment-statement"); }
}
std::vector<unsigned char> SignatureMessage(const std::vector<unsigned char>& statement, const Payload& payload, uint32_t input)
{
    if (statement.empty() || statement.size() > MAX_STATEMENT || payload.proof.empty() || payload.proof.size() > MAX_PROOF ||
        payload.authorizations.size() > 2 || input >= payload.authorizations.size()) return {};
    CDataStream s(SER_NETWORK, 0);
    s << statement << payload.proof << uint8_t(payload.authorizations.size());
    for (const auto& auth : payload.authorizations) s << auth.public_key;
    s << input;
    return {s.begin(), s.end()};
}
Span<const unsigned char> SignatureContext(const CChainParams& params)
{
    static const unsigned char main[] = "OLC/PQ/ML-DSA-44/main/shielded/v1";
    static const unsigned char test[] = "OLC/PQ/ML-DSA-44/test/shielded/v1";
    if (params.NetworkIDString() == "main") return {main, sizeof(main) - 1};
    if (params.NetworkIDString() == "test") return {test, sizeof(test) - 1};
    static const unsigned char context[] = "OLC/PQ/ML-DSA-44/regtest/shielded-experiment/v0";
    return {context, sizeof(context) - 1};
}
bool CheckFunding(const CTransaction& tx, const std::vector<CTxOut>& prevouts, const CChainParams& params,
                  Payload& payload, CAmount& value_balance, std::string& reason)
{
    payload = {}; value_balance = 0; reason.clear();
    Payload decoded;
    if (!DecodePayload(tx, decoded) || decoded.authorizations.size() != tx.vin.size()) return Fail(reason, "bad-shielded-experiment-carrier");
    std::vector<unsigned char> bound;
    CAmount balance;
    if (!BindStatement(tx, prevouts, params, decoded.statement, bound, balance, reason)) return false;
    if (bound != decoded.statement) return Fail(reason, "bad-shielded-experiment-effects");
    for (size_t i = 0; i < prevouts.size(); ++i) {
        pq::KeyID id;
        const auto& auth = decoded.authorizations[i];
        const auto expected = pq::GetID(auth.public_key, params.NetworkIDString());
        if (!expected || !pq::ExtractID(prevouts[i].scriptPubKey, id) || *expected != id)
            return Fail(reason, "bad-shielded-experiment-key");
        const auto message = SignatureMessage(bound, decoded, i);
        if (message.empty() || !mldsa44::Verify(auth.public_key, message, SignatureContext(params), auth.signature))
            return Fail(reason, "bad-shielded-experiment-signature");
    }
    payload = std::move(decoded); value_balance = balance;
    return true;
}
bool VerifyExperiment(const CTransaction& tx, const std::vector<CTxOut>& prevouts, const CChainParams& params,
                      CAmount& value_balance, std::string& reason)
{
    value_balance = 0;
    Payload payload;
    CAmount balance;
    if (!CheckFunding(tx, prevouts, params, payload, balance, reason)) return false;
    static PQVerifyCache<1024> proofs;
    if (!proofs.Check({payload.statement, payload.proof}, [&] {
        return olc_pqsh_verify_experiment(payload.statement.data(), payload.statement.size(),
                                                   payload.proof.data(), payload.proof.size()) == 1;
    }))
        return Fail(reason, "bad-shielded-experiment-proof");
    value_balance = balance;
    return true;
}
} // namespace pqshielded
