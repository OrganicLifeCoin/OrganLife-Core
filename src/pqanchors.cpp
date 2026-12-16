// Copyright (c) 2026 The OrganicLife Coin developers
// Distributed under the MIT software license, see the accompanying file COPYING.
#include <consensus/consensus.h>
#include <pqservice.h>
#include <pqtransaction.h>
#include <pqanchors.h>
#include <chain.h>
#include <clientversion.h>
#include <hash.h>
#include <logging.h>
#include <netaddress.h>
#include <streams.h>
#include <util/system.h>
#include <utilstrencodings.h>
#include <validation.h>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <limits>

#include <boost/algorithm/string.hpp>

namespace pqanchor {
namespace {
constexpr char HEX_WIDTH = 8; // fixed-width height encoding; lexicographic = numeric

std::string HeightSuffix(uint32_t height)
{
    char buffer[16];
    snprintf(buffer, sizeof(buffer), "%08x", height);
    return std::string(buffer);
}

bool ParseHexKey(const std::string& suffix, uint32_t& height)
{
    if (suffix.size() != size_t(HEX_WIDTH)) return false;
    for (const char c : suffix)
        if (!isxdigit(static_cast<unsigned char>(c))) return false;
    height = static_cast<uint32_t>(strtoull(suffix.c_str(), nullptr, 16));
    return true;
}

bool ParseHexUint256(const std::string& hex, uint256& out)
{
    out = uint256S(hex);
    return out.GetHex() == ToLower(hex);
}

template <typename K, typename V>
bool ReadChecked(CEvoDB& db, const K& key, V& value)
{
    if (!db.Read(key, value)) return false;
    return true;
}

template <typename K, typename V>
V ReadDefault(CEvoDB& db, const K& key)
{
    V value;
    db.Read(key, value);
    return value;
}

bool Fail(std::string& reason, const char* message) { reason = message; return false; }

bool ParseMember(const std::string& regidHex, const std::string& keyHex, pqquorum::Member& member,
                 std::string& reason)
{
    if (regidHex.size() != sizeof(uint256) * 2 || keyHex.size() != mldsa44::PUBLIC_KEY_SIZE * 2) {
        reason = "pq-bootstrap-bad-member";
        return false;
    }
    if (!ParseHexUint256(regidHex, member.registration)) {
        reason = "pq-bootstrap-bad-member";
        return false;
    }
    const std::vector<unsigned char> key = ParseHex(keyHex);
    if (key.size() != mldsa44::PUBLIC_KEY_SIZE) {
        reason = "pq-bootstrap-bad-member";
        return false;
    }
    std::copy(key.begin(), key.end(), member.operator_key.begin());
    return true;
}

Bootstrap& BootstrapInstance()
{
    static Bootstrap bootstrap;
    return bootstrap;
}

Recovery& RecoveryInstance()
{
    static Recovery recovery;
    return recovery;
}
} // namespace

uint256 ID(uint32_t height, const uint256& blockHash, const uint256& committee)
{
    CHashWriter hash(SER_GETHASH, 0);
    hash << std::string("OLC/PQ/anchor/v1") << height << blockHash << committee;
    return hash.GetHash();
}

bool UsesAutomaticBootstrap(const CChainParams& params)
{
    return params.NetworkIDString() == CBaseChainParams::MAIN ||
           (params.NetworkIDString() == CBaseChainParams::TESTNET &&
            (!gArgs.IsArgSet("-pqbootstrap") || gArgs.GetArg("-pqbootstrap", "").empty())) ||
           (params.IsRegTestNet() && gArgs.GetBoolArg("-pqautobootstrap", false));
}

std::vector<pqquorum::Member> SelectCommittee(const pqmn::Index& index, uint32_t height, bool* belowMinimum)
{
    AssertLockHeld(cs_main);
    if (belowMinimum) *belowMinimum = false;
    std::vector<pqquorum::Member> members;
    const uint32_t confirmations = Params().GetConsensus().MasternodeCollateralMinConf();
    for (const auto& entry : index.List()) {
        const pqmn::Record& record = entry.second;
        if (record.revoked || record.service == CService()) continue;
        if (!record.MatureAt(height, confirmations)) continue;
        members.push_back({entry.first, record.operatorKey});
    }
    return BoundCommittee(std::move(members), height, belowMinimum);
}

std::vector<pqquorum::Member> BoundCommittee(std::vector<pqquorum::Member> members, uint32_t height, bool* belowMinimum)
{
    if (belowMinimum) *belowMinimum = false;
    std::sort(members.begin(), members.end(),
              [](const pqquorum::Member& a, const pqquorum::Member& b) { return a.registration < b.registration; });
    // Keep the historical decoder bound separate from the active signing
    // set. Even a unanimous committee and 16 heartbeats must fit the block.
    constexpr size_t activeLimit = 64;
    static_assert(pqquorum::HEADER_SIZE + activeLimit * pqquorum::SIGNATURE_RECORD_SIZE +
                  pqservice::MAX_HEARTBEATS * pqservice::HEARTBEAT_SIZE + 4096 <= MAX_TX_SIZE_AFTER_SAPLING);
    static_assert((activeLimit + pqservice::MAX_HEARTBEATS + 1) * pq::SIGOP_COST < MAX_BLOCK_SIGOPS_CURRENT);
    if (Params().PQHardeningActive(height)) {
        if (members.size() > activeLimit) members.resize(activeLimit);
    } else if (members.size() > pqquorum::MAX_MEMBERS) {
        return {}; // historical rule during pre-upgrade replay
    }
    if (members.size() < pqquorum::MIN_MEMBERS) {
        if (belowMinimum) *belowMinimum = true;
        return {};
    }
    if (pqquorum::Commitment(members).IsNull()) return {};
    return members;
}

std::pair<std::string, uint256> ChainState::Kind(char kind) const
{
    return {std::string("pqmn1") + kind, params.GetConsensus().hashGenesisBlock};
}

std::pair<std::string, uint256> ChainState::AtHeight(char kind, uint32_t height) const
{
    return {std::string("pqmn1") + kind + HeightSuffix(height), params.GetConsensus().hashGenesisBlock};
}

template <typename V>
bool ChainState::Read(const std::pair<std::string, uint256>& key, V& out) const
{
    return ReadChecked(db, key, out);
}

template <typename V>
void ChainState::Write(const std::pair<std::string, uint256>& key, const V& value)
{
    db.Write(key, value);
}

void ChainState::Erase(const std::pair<std::string, uint256>& key)
{
    db.Erase(key);
}

bool ChainState::CaptureCommittee(const pqmn::Index& index, uint32_t height, std::string& reason)
{
    AssertLockHeld(cs_main);
    reason.clear();
    bool belowMinimum = false;
    const std::vector<pqquorum::Member> members = SelectCommittee(index, height, &belowMinimum);
    uint256 commitment;
    if (!members.empty()) {
        commitment = pqquorum::Commitment(members);
        if (commitment.IsNull()) return Fail(reason, "bad-pq-committee-commitment");
    }
    return StoreCommittee(height, members, commitment, reason, belowMinimum);
}

bool ChainState::StoreCommittee(uint32_t height, const std::vector<pqquorum::Member>& members,
                                const uint256& commitment, std::string& reason, bool belowMinimum)
{
    uint32_t previous{0};
    const bool hasPrevious = Read(Kind('M'), previous);
    if (hasPrevious) {
        SnapshotEntry latest;
        if (!Read(AtHeight('m', previous), latest)) return Fail(reason, "bad-pq-snapshot-state");
        if (latest.commitment == commitment && latest.belowMinimum == belowMinimum) return true;
    } else if (members.empty()) {
        return true; // no committee now and none before: nothing to capture
    }
    SnapshotEntry entry;
    entry.members = members;
    entry.commitment = commitment;
    entry.belowMinimum = belowMinimum;
    entry.prevHeight = hasPrevious ? previous : 0;
    Write(AtHeight('m', height), entry);
    Write(Kind('M'), height);
    return true;
}

bool ChainState::RecordAnchor(uint32_t height, const uint256& blockHash, std::vector<uint256> signers,
                              std::string& reason, uint32_t carrierHeight)
{
    AssertLockHeld(cs_main);
    reason.clear();
    if (carrierHeight <= height) return Fail(reason, "bad-pq-anchor-carrier");
    uint32_t tip{0};
    const bool hasTip = Read(Kind('F'), tip);
    // Idempotent replay: re-applying the identical anchor (validation-only
    // reconnects, reindex) is a no-op; a conflicting value fails closed.
    if (hasTip && height == tip) {
        Record existing;
        uint32_t target{0};
        if (!Read(AtHeight('f', tip), existing) || existing.blockHash != blockHash ||
            !Read(AtHeight('s', carrierHeight), target) || target != height || existing.signers != signers)
            return Fail(reason, "bad-pq-anchor-conflict");
        reason.clear();
        return true;
    }
    if (hasTip && height != tip + 1) return Fail(reason, "bad-pq-anchor-order");
    uint32_t previousTarget{0};
    if (Read(AtHeight('s', carrierHeight), previousTarget)) {
        if (!params.PQHardeningActive(carrierHeight) || !hasTip || previousTarget != tip)
            return Fail(reason, "bad-pq-anchor-carrier");
        uint32_t first = previousTarget;
        Read(AtHeight('b', carrierHeight), first);
        if (height <= first || height - first >= pqquorum::MAX_BUNDLE) return Fail(reason, "bad-pq-anchor-bundle");
        Write(AtHeight('b', carrierHeight), first);
    }
    // The anchor governs the NEXT vote, so its committee comes from the
    // finalized height, not the old signers or a later certificate carrier.
    std::vector<pqquorum::Member> members;
    if (!CommitteeAt(height, members)) return Fail(reason, "bad-pq-anchor-committee");
    const uint256 commitment = pqquorum::Commitment(members);
    if (commitment.IsNull()) return Fail(reason, "bad-pq-anchor-committee");
    Record record;
    record.height = height;
    record.blockHash = blockHash;
    record.committee = commitment;
    record.signers = std::move(signers);
    record.prevHeight = hasTip ? tip : 0;
    Write(AtHeight('f', height), record);
    Write(AtHeight('s', carrierHeight), height);
    Write(Kind('F'), height);
    return true;
}

bool ChainState::UndoBlock(uint32_t blockHeight, std::optional<uint32_t> anchorHeight, std::string& reason)
{
    AssertLockHeld(cs_main);
    reason.clear();
    Record anchor;
    if (anchorHeight) {
        uint32_t tip{0};
        uint32_t target{0};
        if (!Read(Kind('F'), tip) || tip != *anchorHeight ||
            !Read(AtHeight('f', *anchorHeight), anchor) || anchor.height != *anchorHeight ||
            !Read(AtHeight('s', blockHeight), target) || target != *anchorHeight)
            return Fail(reason, "bad-pq-anchor-undo-target");
        uint32_t first = target;
        if (Read(AtHeight('b', blockHeight), first)) {
            if (first >= target || target - first >= pqquorum::MAX_BUNDLE)
                return Fail(reason, "bad-pq-anchor-bundle-undo");
            Erase(AtHeight('b', blockHeight));
        }
        while (target > first) {
            Erase(AtHeight('f', target));
            --target;
            if (anchor.prevHeight != target || !GetAnchor(target, anchor) || anchor.height != target)
                return Fail(reason, "bad-pq-anchor-bundle-undo");
        }
        Erase(AtHeight('f', first));
        Erase(AtHeight('s', blockHeight));
        if (anchor.prevHeight == 0) Erase(Kind('F'));
        else Write(Kind('F'), anchor.prevHeight);
    }
    SnapshotEntry snapshot;
    if (Read(AtHeight('m', blockHeight), snapshot)) {
        Erase(AtHeight('m', blockHeight));
        if (snapshot.prevHeight == 0) Erase(Kind('M'));
        else Write(Kind('M'), snapshot.prevHeight);
    }
    return true;
}

bool ChainState::RestoreRecovery(const Store& store, uint32_t height, const CBlockIndex* tip, std::string& reason)
{
    AssertLockHeld(cs_main);
    reason.clear();
    Record marker;
    if (!store.ReadRecoveryMarker(height, marker)) return true;
    if (!tip || height > uint32_t(tip->nHeight) || marker.height != height || !marker.signers.empty())
        return Fail(reason, "pq-recovery-mirror-context");
    const auto* ancestor = tip;
    while (ancestor && ancestor->nHeight > int(height)) ancestor = ancestor->pprev;
    std::vector<pqquorum::Member> members;
    if (!ancestor || ancestor->GetBlockHash() != marker.blockHash || !CommitteeAt(height, members) ||
        pqquorum::Commitment(members) != marker.committee)
        return Fail(reason, "pq-recovery-mirror-ancestry");
    uint32_t previous = TipHeight();
    Record existing;
    if (previous >= height) {
        if (!GetAnchor(height, existing) || existing.blockHash != marker.blockHash || existing.committee != marker.committee)
            return Fail(reason, "pq-recovery-mirror-conflict");
        return true;
    }
    if (Read(AtHeight('f', height), existing)) return Fail(reason, "pq-recovery-mirror-conflict");
    marker.prevHeight = previous;
    Write(AtHeight('f', height), marker);
    Write(Kind('F'), height);
    return true;
}

bool ChainState::GetAnchor(uint32_t height, Record& out) const
{
    AssertLockHeld(cs_main);
    return Read(AtHeight('f', height), out);
}

bool ChainState::SignersAtCarrier(uint32_t height, std::vector<uint256>& signers) const
{
    AssertLockHeld(cs_main);
    signers.clear();
    uint32_t target{0};
    if (!Read(AtHeight('s', height), target)) return false;
    Record anchor;
    if (target >= height || !GetAnchor(target, anchor) || anchor.height != target)
        throw std::runtime_error("Corrupt PQ certificate carrier index");
    signers = anchor.signers;
    uint32_t first = target;
    if (Read(AtHeight('b', height), first)) {
        if (first >= target || target - first >= pqquorum::MAX_BUNDLE)
            throw std::runtime_error("Corrupt PQ certificate bundle index");
        while (target > first) {
            if (!GetAnchor(--target, anchor) || anchor.height != target)
                throw std::runtime_error("Missing PQ certificate in bundle");
            signers.insert(signers.end(), anchor.signers.begin(), anchor.signers.end());
        }
    }
    return true;
}

// A crash can land after the coin/EvoDB commit but before publication to
// pqanchors. Only finish the last validated carrier, never invent a checkpoint.
bool ChainState::RecoverCarrier(Store& store, const CBlockIndex* tip, std::string& reason) const
{
    AssertLockHeld(cs_main);
    Record mirror;
    if (!TipAnchor(mirror) || mirror.height <= store.TipHeight()) return true;
    const auto* carrier = tip;
    uint32_t target{0};
    while (carrier && uint32_t(carrier->nHeight) > mirror.height &&
           !Read(AtHeight('s', carrier->nHeight), target)) carrier = carrier->pprev;
    CBlock block;
    std::vector<pqquorum::Certificate> bundle;
    if (!carrier || target != mirror.height || !ReadBlockFromDisk(block, carrier) || block.vtx.empty() ||
        !pq::DecodeFinalityBundle(*block.vtx.front(), bundle) || bundle.back().statement.height != target)
        return Fail(reason, "pq-recovery-missing-carrier");
    for (const auto& cert : bundle) {
        const auto h = cert.statement.height;
        if (h <= store.TipHeight()) continue;
        Record record;
        std::vector<pqquorum::Member> committee, next;
        const auto* ancestor = carrier->GetAncestor(h);
        if (!ancestor || !ancestor->pprev || !GetAnchor(h, record) || record.height != h ||
            record.blockHash != ancestor->GetBlockHash() || !CommitteeAt(h-1, committee) ||
            !CommitteeAt(h, next) || record.committee != pqquorum::Commitment(next) ||
            (record.prevHeight && record.prevHeight != store.TipHeight()))
            return Fail(reason, "pq-recovery-carrier-history");
        pqquorum::Statement expected;
        expected.purpose = pqquorum::Purpose::PRECOMMIT;
        expected.genesis = params.GetConsensus().hashGenesisBlock;
        expected.committee = pqquorum::Commitment(committee);
        expected.anchor = ID(h-1, ancestor->pprev->GetBlockHash(), expected.committee);
        expected.height = h;
        expected.round = cert.statement.round;
        expected.value = record.blockHash;
        if (!pqquorum::Verify(cert, expected, committee, reason) || !store.Write(record, cert, reason)) return false;
    }
    return true;
}

bool ChainState::TipAnchor(Record& out) const
{
    AssertLockHeld(cs_main);
    uint32_t tip{0};
    if (!Read(Kind('F'), tip)) return false;
    return Read(AtHeight('f', tip), out);
}

bool ChainState::CommitteeAt(uint32_t height, std::vector<pqquorum::Member>& members) const
{
    AssertLockHeld(cs_main);
    bool snapshotFound = false;
    return CommitteeAtStatus(height, members, snapshotFound);
}

bool ChainState::CommitteeAtStatus(uint32_t height, std::vector<pqquorum::Member>& members,
                                   bool& snapshotFound, bool* belowMinimum) const
{
    AssertLockHeld(cs_main);
    members.clear();
    snapshotFound = false;
    if (belowMinimum) *belowMinimum = false;
    uint32_t snapshotHeight{0};
    if (!Read(Kind('M'), snapshotHeight)) return false;
    // Snapshots only exist at or below the tip; walk back if the latest is above.
    while (snapshotHeight > height) {
        SnapshotEntry previous;
        if (!Read(AtHeight('m', snapshotHeight), previous) || previous.prevHeight == 0) return false;
        snapshotHeight = previous.prevHeight;
    }
    SnapshotEntry snapshot;
    if (!Read(AtHeight('m', snapshotHeight), snapshot)) return false;
    snapshotFound = true;
    if (belowMinimum) *belowMinimum = snapshot.belowMinimum;
    members = snapshot.members;
    return !members.empty();
}

uint32_t ChainState::TipHeight() const
{
    AssertLockHeld(cs_main);
    uint32_t tip{0};
    return Read(Kind('F'), tip) ? tip : 0;
}

bool ChainState::SetInitialCommittee(uint32_t height, const std::vector<pqquorum::Member>& members,
                                     std::string& reason)
{
    AssertLockHeld(cs_main);
    const uint256 commitment = pqquorum::Commitment(members);
    if (commitment.IsNull()) return Fail(reason, "bad-pq-committee-commitment");
    return StoreCommittee(height, members, commitment, reason);
}

bool InitBootstrap(const CChainParams& params, std::string& reason)
{
    BootstrapInstance() = {};
    Bootstrap bootstrap;
    if (!gArgs.IsArgSet("-pqbootstrap") || gArgs.GetArg("-pqbootstrap", "").empty()) {
        reason.clear();
        return true;
    }
    if (UsesAutomaticBootstrap(params)) return Fail(reason, "pq-bootstrap-automatic-network");
    if (!params.IsTestChain()) {
        reason = "pq-bootstrap-test-chain-only";
        return false;
    }
    // Format: height:blockhash:regid:pubkey[:regid:pubkey ...]
    std::vector<std::string> parts;
    boost::split(parts, gArgs.GetArg("-pqbootstrap", ""), boost::is_any_of(":"));
    if (parts.size() < 3 || (parts.size() - 2) % 2 != 0) {
        reason = "pq-bootstrap-format";
        return false;
    }
    uint32_t height = 0;
    if (!ParseUInt32(parts[0], &height) || height == 0 || height > uint32_t(std::numeric_limits<int>::max())) {
        reason = "pq-bootstrap-height";
        return false;
    }
    bootstrap.height = height;
    if (!ParseHexUint256(parts[1], bootstrap.blockHash) || bootstrap.blockHash.IsNull()) {
        reason = "pq-bootstrap-blockhash";
        return false;
    }
    bootstrap.members.clear();
    for (size_t i = 2; i + 1 < parts.size(); i += 2) {
        pqquorum::Member member;
        if (!ParseMember(parts[i], parts[i + 1], member, reason)) return false;
        bootstrap.members.push_back(member);
    }
    // Unique identities and unique keys are required up front.
    for (size_t i = 0; i < bootstrap.members.size(); ++i) {
        if (bootstrap.members[i].registration.IsNull()) {
            reason = "pq-bootstrap-null-identity";
            return false;
        }
        for (size_t j = 0; j < i; ++j) {
            if (bootstrap.members[i].registration == bootstrap.members[j].registration ||
                bootstrap.members[i].operator_key == bootstrap.members[j].operator_key) {
                reason = "pq-bootstrap-duplicate-member";
                return false;
            }
        }
    }
    if (bootstrap.members.size() != pqquorum::MIN_MEMBERS) {
        reason = "pq-bootstrap-members";
        return false;
    }
    std::sort(bootstrap.members.begin(), bootstrap.members.end(),
              [](const pqquorum::Member& a, const pqquorum::Member& b) { return a.registration < b.registration; });
    if (pqquorum::Commitment(bootstrap.members).IsNull()) return Fail(reason, "pq-bootstrap-bad-member");
    BootstrapInstance() = std::move(bootstrap);
    reason.clear();
    return true;
}

const Bootstrap* GetBootstrap()
{
    Bootstrap& bootstrap = BootstrapInstance();
    return bootstrap.Configured() ? &bootstrap : nullptr;
}

bool InitRecovery(const CChainParams& params, std::string& reason)
{
    RecoveryInstance() = {};
    Recovery recovery;
    const auto args = gArgs.GetArgs("-pqemergencycheckpoint");
    if (args.empty() || (args.size() == 1 && args.front().empty())) {
        reason.clear();
        return true;
    }
    if (args.size() != 1) return Fail(reason, "pq-recovery-duplicate");
    if (!params.IsTestChain()) {
        reason = "pq-recovery-test-chain-only";
        return false;
    }
    std::vector<std::string> parts;
    boost::split(parts, args.front(), boost::is_any_of(":"));
    if (parts.size() != 2) return Fail(reason, "pq-recovery-format");
    if (!ParseUInt32(parts[0], &recovery.height) || recovery.height == 0 ||
        recovery.height >= uint32_t(std::numeric_limits<int>::max()))
        return Fail(reason, "pq-recovery-height");
    if (!ParseHexUint256(parts[1], recovery.blockHash) || recovery.blockHash.IsNull())
        return Fail(reason, "pq-recovery-blockhash");
    RecoveryInstance() = recovery;
    reason.clear();
    return true;
}

const Recovery* GetRecovery()
{
    Recovery& recovery = RecoveryInstance();
    return recovery.Configured() ? &recovery : nullptr;
}

bool ValidateRecovery(const ChainState& state, const Store& store, const CBlockIndex* tip,
                      std::string& reason)
{
    AssertLockHeld(cs_main);
    reason.clear();
    const Recovery* recovery = GetRecovery();
    if (!recovery || !tip) return false;

    Record durable;
    if (!store.Tip(durable)) return Fail(reason, "pq-recovery-no-durable-anchor");
    const CBlockIndex* durableAncestor = tip->GetAncestor(int(durable.height));
    if (!durableAncestor || durableAncestor->GetBlockHash() != durable.blockHash)
        return Fail(reason, "pq-recovery-durable-ancestry");
    const CBlockIndex* checkpoint = tip->GetAncestor(int(recovery->height));
    if (!checkpoint || checkpoint->GetBlockHash() != recovery->blockHash)
        return Fail(reason, "pq-recovery-ancestry");
    if (tip->nHeight <= int(recovery->height))
        return Fail(reason, "pq-recovery-next-ancestry");

    Record marker;
    const bool marked = store.ReadRecoveryMarker(recovery->height, marker);
    if (recovery->height <= durable.height) {
        if (!marked || marker.blockHash != recovery->blockHash)
            return Fail(reason, "pq-recovery-stale");
    }

    // Existing exact recovery markers retain approval after finality advances.
    // New recovery is allowed only at the actual next-height dead end, not
    // merely because some later historical interval once had fewer voters.
    if (!marked) {
        std::vector<pqquorum::Member> historical;
        bool found = false, belowMinimum = false;
        state.CommitteeAtStatus(durable.height + 1, historical, found, &belowMinimum);
        if (!found || !historical.empty() || !belowMinimum) return Fail(reason, "pq-recovery-no-dead-end");
    }

    std::vector<pqquorum::Member> members;
    bool snapshotFound = false;
    state.CommitteeAtStatus(recovery->height, members, snapshotFound);
    if (!snapshotFound)
        return Fail(reason, "pq-recovery-committee-unavailable");
    if (members.size() < pqquorum::MIN_MEMBERS)
        return Fail(reason, "pq-recovery-committee-empty");
    std::vector<pqquorum::Member> nextMembers;
    snapshotFound = false;
    state.CommitteeAtStatus(recovery->height + 1, nextMembers, snapshotFound);
    if (!snapshotFound)
        return Fail(reason, "pq-recovery-next-committee-unavailable");
    if (nextMembers.size() < pqquorum::MIN_MEMBERS)
        return Fail(reason, "pq-recovery-committee-empty");
    if (marked && (marker.committee != pqquorum::Commitment(members) || marker.blockHash != recovery->blockHash))
        return Fail(reason, "pq-recovery-marker-conflict");
    return true;
}

bool ValidateBootstrap(const ChainState& state, const CBlockIndex* tip, std::string& reason)
{
    Bootstrap bootstrap;
    return state.ResolveBootstrap(tip, bootstrap, reason);
}

bool ChainState::ResolveBootstrap(const CBlockIndex* tip, Bootstrap& out, std::string& reason) const
{
    AssertLockHeld(cs_main);
    reason.clear();
    out = {};
    if (UsesAutomaticBootstrap(params)) {
        const auto& upgrades = params.GetConsensus().vUpgrades;
        const int registry = upgrades[Consensus::UPGRADE_PQ_MASTERNODES].nActivationHeight;
        const int service = upgrades[Consensus::UPGRADE_PQ_SERVICE].nActivationHeight;
        uint32_t cursor{0};
        if (!tip || tip->nHeight < 0 || registry < 0 || service < 0 || !Read(Kind('M'), cursor)) return false;
        const uint32_t first = std::max({1, registry, service});
        uint64_t end = uint64_t(tip->nHeight) + 1;
        Bootstrap result;
        // Reuse canonical history, not a second persisted index that could
        // become stale. Cost is linear in committee changes, not block count.
        while (cursor) {
            SnapshotEntry snapshot;
            if (!Read(AtHeight('m', cursor), snapshot) || snapshot.prevHeight >= cursor ||
                pqquorum::Commitment(snapshot.members) != snapshot.commitment ||
                (!snapshot.members.empty() && (snapshot.commitment.IsNull() || snapshot.belowMinimum)))
                return Fail(reason, "pq-bootstrap-candidate-state");
            if (cursor <= uint32_t(tip->nHeight)) {
                const uint32_t height = std::max(first, cursor);
                if (!snapshot.members.empty() && height < end) {
                    result.height = height;
                    result.members = std::move(snapshot.members);
                }
                end = cursor;
            }
            cursor = snapshot.prevHeight;
        }
        if (!result.Configured()) return false;
        const CBlockIndex* candidate = tip->GetAncestor(result.height);
        if (!candidate) return Fail(reason, "pq-bootstrap-candidate-state");
        out = std::move(result);
        out.blockHash = candidate->GetBlockHash();
        return true;
    }
    const Bootstrap* bootstrap = GetBootstrap();
    if (!bootstrap || !tip) return false;
    // The pinned block must be an ancestor of the active chain at the pinned
    // height; local validity was established by ordinary block validation.
    const CBlockIndex* pinned = tip->GetAncestor(bootstrap->height);
    if (!pinned || pinned->GetBlockHash() != bootstrap->blockHash) {
        reason = "pq-bootstrap-ancestry";
        return false;
    }
    // Block connection already captured maturity, revocation, service and keys
    // at this height. Current registry state is not historical evidence, and
    // configuration must never manufacture or replace a chain snapshot.
    std::vector<pqquorum::Member> historical;
    if (!CommitteeAt(bootstrap->height, historical))
        return Fail(reason, "pq-bootstrap-snapshot-unavailable");
    if (pqquorum::Commitment(historical) != pqquorum::Commitment(bootstrap->members))
        return Fail(reason, "pq-bootstrap-snapshot-mismatch");
    out = *bootstrap;
    return true;
}

bool ChainState::ResolveDelayedBootstrap(const CBlockIndex* tip, uint32_t height,
                                         Bootstrap& out, std::string& reason) const
{
    AssertLockHeld(cs_main);
    out = {};
    reason.clear();
    if (params.NetworkIDString() != CBaseChainParams::TESTNET || !UsesAutomaticBootstrap(params) ||
        !tip || tip->nHeight < 0 || height > uint32_t(tip->nHeight) ||
        height > uint32_t(std::numeric_limits<int>::max())) return false;

    Bootstrap base;
    if (!ResolveBootstrap(tip, base, reason) || height <= base.height) return false;

    const uint256 commitment = pqquorum::Commitment(base.members);
    uint32_t cursor{0};
    if (!Read(Kind('M'), cursor)) return Fail(reason, "pq-bootstrap-candidate-state");
    bool foundAtHeight = false;
    while (cursor) {
        SnapshotEntry snapshot;
        if (!Read(AtHeight('m', cursor), snapshot) || snapshot.prevHeight >= cursor ||
            pqquorum::Commitment(snapshot.members) != snapshot.commitment)
            return Fail(reason, "pq-bootstrap-candidate-state");
        if (cursor <= height) {
            foundAtHeight = true;
            if (cursor >= base.height &&
                (snapshot.belowMinimum || snapshot.members.empty() || snapshot.commitment != commitment))
                return false;
        }
        if (cursor < base.height) break;
        cursor = snapshot.prevHeight;
    }
    if (!foundAtHeight) return false;

    std::vector<pqquorum::Member> members;
    bool snapshotFound = false, belowMinimum = false;
    CommitteeAtStatus(height, members, snapshotFound, &belowMinimum);
    if (!snapshotFound || belowMinimum || members.empty() ||
        pqquorum::Commitment(members) != commitment) return false;

    const CBlockIndex* ancestor = tip->GetAncestor(int(height));
    if (!ancestor) return Fail(reason, "pq-bootstrap-candidate-state");
    out = std::move(base);
    out.height = height;
    out.blockHash = ancestor->GetBlockHash();
    return true;
}

std::unique_ptr<Store> Store::Open(const fs::path& datadir, std::string& reason)
{
    try {
        const fs::path path = datadir / "pqanchors";
        if (!fs::exists(path)) fs::create_directories(path);
        // fWipe is NEVER set: this store survives -reindex and -reindex-chainstate.
        return std::unique_ptr<Store>(new Store(std::unique_ptr<CDBWrapper>(new CDBWrapper(
            path, 4 << 20, false, false, CLIENT_VERSION | ADDRV2_FORMAT))));
    } catch (const std::exception&) {
        reason = "pq-anchor-store-unavailable";
        return nullptr;
    }
}

bool Store::Write(const Record& record, const pqquorum::Certificate& certificate, std::string& reason)
{
    reason.clear();
    if (record.height == 0 || record.blockHash.IsNull() || record.committee.IsNull()) {
        reason = "pq-anchor-store-invalid";
        return false;
    }
    // Idempotent replay: re-recording the identical finalized anchor (e.g. the
    // in-block certificate for a height this node already committed locally)
    // is a no-op. A different value at a recorded height is never accepted.
    if (record.height <= TipHeight()) {
        Record existing;
        if (Read(record.height, existing) && existing.height == record.height &&
            existing.blockHash == record.blockHash && existing.committee == record.committee)
            return true;
        reason = "pq-anchor-store-height";
        return false;
    }
    const auto key = std::make_pair(std::string(ANCHOR_PREFIX), HeightSuffix(record.height));
    const auto certKey = std::make_pair(std::string(CERT_PREFIX), HeightSuffix(record.height));
    try {
        const std::vector<unsigned char> encoded = pqquorum::Encode(certificate);
        CDBBatch batch(db->GetSerializationVersion());
        batch.Write(key, record);
        if (!encoded.empty()) batch.Write(certKey, encoded); // the pinned a0 has no certificate
        batch.Write(std::string(TIP_KEY), record.height);
        if (!db->WriteBatch(batch, true)) { // fsync before any caller may rely on it
            reason = "pq-anchor-store-write-failed";
            return false;
        }
        return true;
    } catch (const std::exception&) {
        reason = "pq-anchor-store-write-failed";
        return false;
    }
}

bool Store::WriteRecovery(const Record& record, std::string& reason)
{
    reason.clear();
    if (record.height == 0 || record.height >= uint32_t(std::numeric_limits<int>::max()) ||
        record.blockHash.IsNull() || record.committee.IsNull() || !record.signers.empty())
        return Fail(reason, "pq-anchor-store-invalid");
    Record marker;
    if (ReadRecoveryMarker(record.height, marker)) {
        Record anchor;
        if (marker.blockHash == record.blockHash && marker.committee == record.committee &&
            Read(record.height, anchor) && anchor.blockHash == marker.blockHash &&
            anchor.committee == marker.committee && TipHeight() >= record.height) return true;
        return Fail(reason, "pq-anchor-store-height");
    }
    Record previous;
    if (!Tip(previous) || record.height <= previous.height) return Fail(reason, "pq-anchor-store-height");
    const auto key = std::make_pair(std::string(ANCHOR_PREFIX), HeightSuffix(record.height));
    if (db->Exists(key) || db->Exists(std::make_pair(std::string(CERT_PREFIX), HeightSuffix(record.height))))
        return Fail(reason, "pq-anchor-store-height");
    const auto recoveryKey = std::make_pair(std::string(RECOVERY_PREFIX), HeightSuffix(record.height));
    try {
        CDBBatch batch(db->GetSerializationVersion());
        Record saved = record;
        saved.prevHeight = previous.height;
        batch.Write(key, saved);
        batch.Write(recoveryKey, saved);
        batch.Write(std::string(TIP_KEY), record.height);
        if (!db->WriteBatch(batch, true)) return Fail(reason, "pq-anchor-store-write-failed");
        return true;
    } catch (const std::exception&) {
        return Fail(reason, "pq-anchor-store-write-failed");
    }
}

bool Store::Read(uint32_t height, Record& out) const
{
    return db->Read(std::make_pair(std::string(ANCHOR_PREFIX), HeightSuffix(height)), out);
}

bool Store::ReadRecoveryMarker(uint32_t height, Record& out) const
{
    const auto key = std::make_pair(std::string(RECOVERY_PREFIX), HeightSuffix(height));
    if (db->Read(key, out)) return true;
    if (db->Exists(key)) throw std::runtime_error("Corrupt PQ recovery marker");
    return false;
}

bool Store::ReadCertificate(uint32_t height, pqquorum::Certificate& out) const
{
    std::vector<unsigned char> encoded;
    if (!db->Read(std::make_pair(std::string(CERT_PREFIX), HeightSuffix(height)), encoded)) return false;
    return pqquorum::Decode(encoded, out);
}

bool Store::Tip(Record& out) const
{
    uint32_t tip{0};
    if (!db->Read(std::string(TIP_KEY), tip)) return false;
    return Read(tip, out);
}

uint32_t Store::TipHeight() const
{
    uint32_t tip{0};
    return db->Read(std::string(TIP_KEY), tip) ? tip : 0;
}
bool SignersInWindow(CEvoDB& db, const CChainParams& params, uint32_t upToHeight, uint32_t window,
                     std::map<uint256, uint32_t>& lastCarrier, bool& anyCert)
{
    AssertLockHeld(cs_main);
    lastCarrier.clear();
    anyCert = false;
    if (window == 0) return true;
    const auto low = upToHeight >= window ? upToHeight - window + 1 : 1;
    ChainState state(db, params);
    for (uint64_t height = low; height <= upToHeight; ++height) {
        std::vector<uint256> signers;
        if (!state.SignersAtCarrier(uint32_t(height), signers)) continue;
        anyCert = true;
        for (const auto& signer : signers) lastCarrier[signer] = uint32_t(height);
    }
    return true;
}

} // namespace pqanchor
