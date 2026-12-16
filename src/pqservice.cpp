// Copyright (c) 2026 The OrganicLife Coin developers
// Distributed under the MIT software license, see the accompanying file COPYING.
#include <pqservice.h>
#include <chainparams.h>
#include <pqtransaction.h>
#include <streams.h>
#include <set>

namespace pqservice {
std::vector<unsigned char> Encode(const Carrier& carrier)
{
    if (carrier.heartbeats.size() > MAX_HEARTBEATS ||
        carrier.certificate.size() > pqquorum::MAX_CERTIFICATE_SIZE ||
        (!carrier.evidence.empty() && carrier.evidence.size() != EVIDENCE_SIZE) ||
        (carrier.heartbeats.empty() && carrier.certificate.empty() && carrier.evidence.empty())) return {};
    CDataStream bytes(SER_NETWORK, 0);
    bytes << uint8_t(carrier.evidence.empty() ? 1 : 2) << carrier.certificate << uint8_t(carrier.heartbeats.size());
    for (const auto& heartbeat : carrier.heartbeats) bytes << heartbeat;
    if (!carrier.evidence.empty()) bytes.write(reinterpret_cast<const char*>(carrier.evidence.data()), EVIDENCE_SIZE);
    if (bytes.size() > MAX_CARRIER_SIZE) return {};
    return {bytes.begin(), bytes.end()};
}

bool Decode(Span<const unsigned char> bytes, Carrier& carrier)
{
    carrier = {};
    if (bytes.size() > MAX_CARRIER_SIZE) return false;
    try {
        CDataStream stream(std::vector<unsigned char>(bytes.begin(), bytes.end()), SER_NETWORK, 0);
        uint8_t version, count;
        stream >> version;
        if (version != 1 && version != 2) return false;
        const auto size = ReadCompactSize(stream);
        if (size > pqquorum::MAX_CERTIFICATE_SIZE || size > stream.size()) return false;
        Carrier decoded;
        decoded.certificate.resize(size);
        if (size) stream.read(reinterpret_cast<char*>(decoded.certificate.data()), size);
        stream >> count;
        const size_t proofSize = version == 2 ? EVIDENCE_SIZE : 0;
        if (count > MAX_HEARTBEATS || stream.size() != count * HEARTBEAT_SIZE + proofSize ||
            (!size && !count && !proofSize)) return false;
        std::set<uint256> seen;
        for (unsigned int i = 0; i < count; ++i) {
            Heartbeat heartbeat;
            stream >> heartbeat;
            if (heartbeat.registration.IsNull() || !seen.insert(heartbeat.registration).second) return false;
            decoded.heartbeats.push_back(heartbeat);
        }
        if (proofSize) {
            decoded.evidence.resize(proofSize);
            stream.read(reinterpret_cast<char*>(decoded.evidence.data()), proofSize);
        }
        if (size) {
            std::vector<pqquorum::Certificate> certificates;
            if (!pqquorum::DecodeBundle(decoded.certificate, certificates)) return false;
        }
        carrier = std::move(decoded);
        return true;
    } catch (const std::exception&) { return false; }
}

bool VerifyConflict(Span<const unsigned char> evidence, const pqquorum::Statement& context,
                    const std::vector<pqquorum::Member>& committee, pqquorum::Member& offender, std::string& reason)
{
    offender = {};
    reason = "bad-pq-equivocation";
    pqquorum::Certificate a, b;
    if (evidence.size() != EVIDENCE_SIZE || !evidence.data() ||
        !pqquorum::Decode({evidence.data(), VOTE_SIZE}, a) ||
        !pqquorum::Decode({evidence.data()+VOTE_SIZE, VOTE_SIZE}, b)) return false;
    const auto& x = a.statement;
    const auto& y = b.statement;
    const auto member = a.signatures.front().member;
    if (member >= committee.size() || member != b.signatures.front().member ||
        (x.purpose != pqquorum::Purpose::PREVOTE && x.purpose != pqquorum::Purpose::PRECOMMIT) ||
        x.purpose != y.purpose || x.round != y.round || x.value == y.value ||
        x.genesis != context.genesis || y.genesis != context.genesis ||
        x.height != context.height || y.height != context.height ||
        x.anchor != context.anchor || y.anchor != context.anchor ||
        x.committee != context.committee || y.committee != context.committee ||
        x.committee != pqquorum::Commitment(committee)) return false;
    if (!pqquorum::VerifySignature(x, member, a.signatures.front().bytes, committee, reason) ||
        !pqquorum::VerifySignature(y, member, b.signatures.front().bytes, committee, reason)) return false;
    offender = committee[member];
    reason.clear();
    return true;
}

Span<const unsigned char> Context()
{
    static const unsigned char context[] = "OLC/PQ/ML-DSA-44/service/v1";
    return {context, sizeof(context) - 1};
}

std::vector<unsigned char> Message(const Heartbeat& heartbeat, const uint256& genesis,
                                   const mldsa44::PublicKey& key)
{
    CDataStream bytes(SER_NETWORK, 0);
    bytes << uint8_t{1} << genesis << heartbeat.registration << key << heartbeat.sequence
          << heartbeat.height << heartbeat.blockHash;
    return {bytes.begin(), bytes.end()};
}

bool Active(const CChainParams& params, int height)
{
    return pq::MasternodesActive(params, height) &&
        params.GetConsensus().NetworkUpgradeActive(height, Consensus::UPGRADE_PQ_SERVICE);
}

}
