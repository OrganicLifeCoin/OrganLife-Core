// Copyright (c) 2026 The PIVX Core developers
// Copyright (c) 2026 The OrganicLife Coin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "evo/governancevoteindex.h"

#include "budget/budgetmanager_bridge.h"
#include "budget/budgetmanager.h"
#include "chain.h"
#include "chainparams.h"
#include "consensus/params.h"
#include "consensus/validation.h"
#include "evo/governancevotetx.h"
#include "primitives/block.h"
#include "script/standard.h"

#include <algorithm>
#include <limits>
#include <map>

std::unique_ptr<CGovernanceVoteIndex> governanceVoteIndex;

namespace {
struct CGovVoteTallyRecord
{
    int64_t coinYeas{0};
    int64_t coinNays{0};

    SERIALIZE_METHODS(CGovVoteTallyRecord, obj)
    {
        READWRITE(obj.coinYeas, obj.coinNays);
    }
};

int64_t SaturatingAdd(int64_t current, int64_t delta)
{
    if (delta <= 0) {
        return current;
    }
    if (current > std::numeric_limits<int64_t>::max() - delta) {
        return std::numeric_limits<int64_t>::max();
    }
    return current + delta;
}

int64_t SubFloorZero(int64_t current, int64_t delta)
{
    if (delta <= 0) {
        return current;
    }
    if (delta >= current) {
        return 0;
    }
    return current - delta;
}

bool FindLockOutputIndex(const CTransaction& tx, const CGovVoteLockTx& payload, uint32_t& outputIndexRet)
{
    const CScript ownerScript = pq::GetScript(payload.ownerKeyId);
    for (uint32_t i = 0; i < tx.vout.size(); ++i) {
        const CTxOut& out = tx.vout[i];
        if (out.nValue == payload.lockAmount && out.scriptPubKey == ownerScript) {
            outputIndexRet = i;
            return true;
        }
    }
    return false;
}

bool GetIndexedLockOutpoint(const CTransaction& tx, const CGovVoteLockTx& payload, COutPoint& outLockRef)
{
    uint32_t outputIndex = 0;
    if (!FindLockOutputIndex(tx, payload, outputIndex)) {
        return false;
    }
    outLockRef = COutPoint(tx.GetHash(), outputIndex);
    return true;
}

bool IsLockRecordScopeConsistent(const CGovVoteLockRecord& lockRecord)
{
    if (lockRecord.proposalHash.IsNull()) {
        return false;
    }
    return std::all_of(lockRecord.proposalVoteDirections.cbegin(),
                       lockRecord.proposalVoteDirections.cend(),
                       [&lockRecord](const std::pair<const uint256, uint8_t>& entry) {
                           return entry.first == lockRecord.proposalHash;
                       });
}

int64_t ToVoteWeightCoins(CAmount amount)
{
    if (amount <= 0) {
        return 0;
    }
    return amount / COIN;
}

CGovVoteLockRecord BuildLockRecord(const CGovVoteLockTx& payload, uint32_t blockHeight)
{
    CGovVoteLockRecord record;
    record.proposalHash = payload.proposalHash;
    record.lockAmount = payload.lockAmount;
    record.ownerKeyId = payload.ownerKeyId;
    record.unlockHeight = payload.unlockHeight;
    record.createdHeight = blockHeight;
    return record;
}

bool CheckAndStageCast(const CGovVoteCastTx& castPayload,
                        const std::map<COutPoint, CGovVoteLockRecord>& incomingChanges,
                        std::map<COutPoint, CGovVoteLockRecord>& outgoingChanges,
                        uint32_t blockHeight,
                        CEvoDB& evoDb,
                        CValidationState& state)
{
    CBudgetProposal proposal;
    if (!evoDb.Read(std::make_pair(EVODB_GOV_PROPOSAL, castPayload.proposalHash), proposal))
        return state.DoS(100, false, REJECT_INVALID, "bad-govtx-proposal-unknown");
    if (static_cast<int>(blockHeight) >= proposal.GetBlockStart() - (Params().PQHardeningActive(blockHeight) ? 6 : 0))
        return state.DoS(100, false, REJECT_INVALID, "bad-govtx-voting-closed");

    pq::KeyID ownerKeyId;
    bool ownerSet = false;
    for (const auto& lockRef : castPayload.lockRefs) {
        CGovVoteLockRecord lockRecord;

        const auto itOutgoing = outgoingChanges.find(lockRef);
        if (itOutgoing != outgoingChanges.end()) {
            lockRecord = itOutgoing->second;
        } else {
            const auto itIncoming = incomingChanges.find(lockRef);
            if (itIncoming != incomingChanges.end()) {
                lockRecord = itIncoming->second;
            } else if (!evoDb.Read(std::make_pair(EVODB_GOV_LOCK, lockRef), lockRecord)) {
                return state.DoS(100, false, REJECT_INVALID, "bad-govtx-lock-ref");
            }
        }

        if (!IsLockRecordScopeConsistent(lockRecord)) {
            return state.DoS(100, false, REJECT_INVALID, "bad-govtx-lock-scope");
        }
        if (lockRecord.proposalHash != castPayload.proposalHash) {
            return state.DoS(100, false, REJECT_INVALID, "bad-govtx-proposal-mismatch");
        }
        if (lockRecord.unlockHeight <= blockHeight) {
            return state.DoS(100, false, REJECT_INVALID, "bad-govtx-lock-expired");
        }
        if (!ownerSet) {
            ownerKeyId = lockRecord.ownerKeyId;
            ownerSet = true;
        } else if (ownerKeyId != lockRecord.ownerKeyId) {
            return state.DoS(100, false, REJECT_INVALID, "bad-govtx-lock-owner-mismatch");
        }
        if (lockRecord.HasVotedForProposal(castPayload.proposalHash)) {
            return state.DoS(100, false, REJECT_INVALID, "bad-govtx-lock-already-used");
        }

        lockRecord.proposalVoteDirections[castPayload.proposalHash] = castPayload.voteDirection;
        outgoingChanges[lockRef] = std::move(lockRecord);
    }
    return true;
}
} // namespace

CGovernanceVoteIndex::CGovernanceVoteIndex(CEvoDB& _evoDb) : evoDb(_evoDb)
{
}

std::vector<uint256> CGovernanceVoteIndex::ProposalHashes() const
{
    // Include both unflushed layers, including erasures during disconnect.
    LOCK(evoDb.cs);
    auto it = evoDb.GetCurTransaction().NewIteratorUniquePtr();
    CDataStream prefix(SER_DISK, 0);
    prefix << EVODB_GOV_PROPOSAL;
    std::vector<uint256> result;
    for (it->Seek(std::make_pair(EVODB_GOV_PROPOSAL, uint256{})); it->Valid(); it->Next()) {
        auto key = it->GetKey();
        if (key.size() < prefix.size() || !std::equal(prefix.begin(), prefix.end(), key.begin())) break;
        key.ignore(prefix.size());
        uint256 hash;
        key >> hash;
        if (!key.empty()) throw std::runtime_error("Invalid governance key in EvoDB");
        result.push_back(hash);
    }
    return result;
}

void CGovernanceVoteIndex::LoadProposals()
{
    g_budgetman.Clear();
    for (const auto& hash : ProposalHashes()) {
        CBudgetProposal proposal;
        if (!Params().IsTestChain() && !evoDb.Exists(std::make_pair(EVODB_GOV_HEIGHT, hash)))
            throw std::runtime_error("Missing mainnet governance confirmation height. Restart with -reindex.");
        if (!ReadProposal(hash, proposal) || !g_budgetman.AddPQProposal(proposal, -1, proposal.nTime))
            throw std::runtime_error("Invalid governance proposal in EvoDB");
    }
}

bool CGovernanceVoteIndex::HasProposal(const uint256& hash) const
{
    return evoDb.Exists(std::make_pair(EVODB_GOV_PROPOSAL, hash));
}

bool CGovernanceVoteIndex::Established(const uint256& hash, int start) const
{
    uint32_t height;
    return evoDb.Read(std::make_pair(EVODB_GOV_HEIGHT, hash), height) &&
           Params().PQHardeningActive(height) &&
           int64_t(height) + Params().GetConsensus().nBudgetCycleBlocks / 2 <= start;
}

bool CGovernanceVoteIndex::ReadProposal(const uint256& hash, CBudgetProposal& proposal) const
{
    if (!evoDb.Read(std::make_pair(EVODB_GOV_PROPOSAL, hash), proposal)) return false;
    int64_t yeas, nays;
    GetProposalTally(hash, yeas, nays);
    proposal.SetCoinVoteTotals(yeas, nays);
    return proposal.GetHash() == hash;
}

// Only the tip commit path publishes changes. VerifyDB, template validation
// and failed connects can freely roll their EvoDB transaction back.
void CGovernanceVoteIndex::SyncCommittedBlock(const CBlock& block)
{
    std::set<uint256> changed;
    for (const auto& tx : block.vtx) {
        pq::Payload data;
        if (!pq::DecodePayload(*tx, data)) continue;
        CGovProposalTx p;
        CGovVoteCastTx vote;
        if (data.mode == pq::GOVERNANCE_PROPOSAL && DecodeGovernanceData(data, p)) {
            changed.insert(CBudgetProposal(p.name, p.url, p.paymentCount, pq::GetScript(p.recipient),
                                           p.amount, p.blockStart, tx->GetHash()).GetHash());
        } else if (data.mode == pq::GOVERNANCE_CAST && DecodeGovernanceData(data, vote)) {
            changed.insert(vote.proposalHash);
        }
    }
    for (const auto& hash : changed) {
        CBudgetProposal proposal;
        g_budgetman.RemovePQProposal(hash);
        if (ReadProposal(hash, proposal) && !g_budgetman.AddPQProposal(proposal, -1, proposal.nTime))
            throw std::runtime_error("Invalid committed governance proposal");
    }
}

bool CGovernanceVoteIndex::ApplyProposalTx(const CTransaction& tx, uint32_t blockHeight,
                                            int64_t blockTime, CValidationState& state)
{
    pq::Payload pqPayload;
    if (!pq::DecodePayload(tx, pqPayload) || pqPayload.mode != pq::GOVERNANCE_PROPOSAL) return true;

    CGovProposalTx payload;
    if (!DecodeGovernanceData(pqPayload, payload) || !payload.IsTriviallyValid(state))
        return state.DoS(100, false, REJECT_INVALID, "bad-govtx-proposal-payload");
    CBudgetProposal proposal(payload.name, payload.url, payload.paymentCount,
                             pq::GetScript(payload.recipient), payload.amount,
                             payload.blockStart, tx.GetHash());
    if (Params().PQHardeningActive(blockHeight) &&
        (payload.paymentCount != 1 || int64_t(payload.blockStart) < int64_t(blockHeight) + Params().GetConsensus().nBudgetCycleBlocks / 2))
        return state.DoS(100, false, REJECT_INVALID, "bad-govtx-establishment");
    proposal.nTime = blockTime;
    if (HasProposal(proposal.GetHash()) || proposal.GetBlockStart() <= int(blockHeight) ||
        !proposal.IsWellFormed(g_budgetman.GetTotalBudget(proposal.GetBlockStart())) ||
        !proposal.UpdateValid(blockHeight, 0, CBudgetProposal::HYBRID_SCORE_SCALE))
        return state.DoS(100, false, REJECT_DUPLICATE, "bad-govtx-proposal-duplicate");
    evoDb.Write(std::make_pair(EVODB_GOV_PROPOSAL, proposal.GetHash()), proposal);
    evoDb.Write(std::make_pair(EVODB_GOV_HEIGHT, proposal.GetHash()), blockHeight);
    return true;
}

bool CGovernanceVoteIndex::GetProposalTally(const uint256& proposalHash, int64_t& coinYeas, int64_t& coinNays) const
{
    coinYeas = 0;
    coinNays = 0;

    CGovVoteTallyRecord tallyRecord;
    if (!evoDb.Read(std::make_pair(EVODB_GOV_TALLY, proposalHash), tallyRecord)) {
        return false;
    }

    coinYeas = std::max<int64_t>(0, tallyRecord.coinYeas);
    coinNays = std::max<int64_t>(0, tallyRecord.coinNays);
    return true;
}

bool CGovernanceVoteIndex::GetLockRecord(const COutPoint& lockRef, CGovVoteLockRecord& outRecord) const
{
    return evoDb.Read(std::make_pair(EVODB_GOV_LOCK, lockRef), outRecord);
}

bool CGovernanceVoteIndex::IsLockUsedForProposal(const COutPoint& lockRef, const uint256& proposalHash) const
{
    CGovVoteLockRecord lockRecord;
    if (!GetLockRecord(lockRef, lockRecord)) {
        return false;
    }
    return lockRecord.HasVotedForProposal(proposalHash);
}

bool CGovernanceVoteIndex::ApplyLockTx(const CTransaction& tx, uint32_t blockHeight, CValidationState& state)
{
    pq::Payload pqPayload;
    if (!pq::DecodePayload(tx, pqPayload) || pqPayload.mode != pq::GOVERNANCE_LOCK) {
        return true;
    }

    CGovVoteLockTx payload;
    if (!DecodeGovernanceData(pqPayload, payload) || !payload.IsTriviallyValid(state)) {
        return state.DoS(100, false, REJECT_INVALID, "bad-govtx-lock-payload");
    }

    COutPoint lockRef;
    if (!GetIndexedLockOutpoint(tx, payload, lockRef)) {
        return state.DoS(100, false, REJECT_INVALID, "bad-govtx-lock-output");
    }
    if (evoDb.Exists(std::make_pair(EVODB_GOV_LOCK, lockRef))) {
        return state.DoS(100, false, REJECT_DUPLICATE, "bad-govtx-duplicate-lock");
    }

    evoDb.Write(std::make_pair(EVODB_GOV_LOCK, lockRef), BuildLockRecord(payload, blockHeight));
    return true;
}

bool CGovernanceVoteIndex::ApplyCastTx(const CTransaction& tx, uint32_t blockHeight, CValidationState& state)
{
    pq::Payload pqPayload;
    if (!pq::DecodePayload(tx, pqPayload) || pqPayload.mode != pq::GOVERNANCE_CAST) {
        return true;
    }

    CGovVoteCastTx payload;
    if (!DecodeGovernanceData(pqPayload, payload) || !payload.IsTriviallyValid(state)) {
        return state.DoS(100, false, REJECT_INVALID, "bad-govtx-cast-payload");
    }

    std::map<COutPoint, CGovVoteLockRecord> updates;
    if (!CheckAndStageCast(payload, {}, updates, blockHeight, evoDb, state)) {
        return false;
    }

    int64_t castWeightCoins = 0;
    for (const auto& [lockRef, lockRecord] : updates) {
        castWeightCoins = SaturatingAdd(castWeightCoins, ToVoteWeightCoins(lockRecord.lockAmount));
        evoDb.Write(std::make_pair(EVODB_GOV_LOCK, lockRef), lockRecord);
    }

    CGovVoteTallyRecord tallyRecord;
    evoDb.Read(std::make_pair(EVODB_GOV_TALLY, payload.proposalHash), tallyRecord);
    if (payload.voteDirection == CGovVoteCastTx::VOTE_YES) {
        tallyRecord.coinYeas = SaturatingAdd(tallyRecord.coinYeas, castWeightCoins);
    } else if (payload.voteDirection == CGovVoteCastTx::VOTE_NO) {
        tallyRecord.coinNays = SaturatingAdd(tallyRecord.coinNays, castWeightCoins);
    }
    evoDb.Write(std::make_pair(EVODB_GOV_TALLY, payload.proposalHash), tallyRecord);

    return true;
}

bool CGovernanceVoteIndex::UndoLockTx(const CTransaction& tx)
{
    pq::Payload pqPayload;
    if (!pq::DecodePayload(tx, pqPayload) || pqPayload.mode != pq::GOVERNANCE_LOCK) {
        return true;
    }

    CGovVoteLockTx payload;
    if (!DecodeGovernanceData(pqPayload, payload)) {
        return false;
    }

    COutPoint lockRef;
    if (!GetIndexedLockOutpoint(tx, payload, lockRef)) {
        return false;
    }

    evoDb.Erase(std::make_pair(EVODB_GOV_LOCK, lockRef));
    return true;
}

bool CGovernanceVoteIndex::UndoProposalTx(const CTransaction& tx)
{
    pq::Payload pqPayload;
    if (!pq::DecodePayload(tx, pqPayload) || pqPayload.mode != pq::GOVERNANCE_PROPOSAL) return true;
    CGovProposalTx payload;
    if (!DecodeGovernanceData(pqPayload, payload)) return false;
    const CBudgetProposal proposal(payload.name, payload.url, payload.paymentCount,
                                   pq::GetScript(payload.recipient), payload.amount,
                                   payload.blockStart, tx.GetHash());
    evoDb.Erase(std::make_pair(EVODB_GOV_PROPOSAL, proposal.GetHash()));
    evoDb.Erase(std::make_pair(EVODB_GOV_HEIGHT, proposal.GetHash()));
    return true;
}

bool CGovernanceVoteIndex::UndoCastTx(const CTransaction& tx)
{
    pq::Payload pqPayload;
    if (!pq::DecodePayload(tx, pqPayload) || pqPayload.mode != pq::GOVERNANCE_CAST) {
        return true;
    }

    CGovVoteCastTx payload;
    if (!DecodeGovernanceData(pqPayload, payload)) {
        return false;
    }

    int64_t castWeightCoins = 0;
    for (const auto& lockRef : payload.lockRefs) {
        CGovVoteLockRecord lockRecord;
        if (!evoDb.Read(std::make_pair(EVODB_GOV_LOCK, lockRef), lockRecord)) {
            return false;
        }
        castWeightCoins = SaturatingAdd(castWeightCoins, ToVoteWeightCoins(lockRecord.lockAmount));
        lockRecord.proposalVoteDirections.erase(payload.proposalHash);
        evoDb.Write(std::make_pair(EVODB_GOV_LOCK, lockRef), lockRecord);
    }

    CGovVoteTallyRecord tallyRecord;
    if (evoDb.Read(std::make_pair(EVODB_GOV_TALLY, payload.proposalHash), tallyRecord)) {
        if (payload.voteDirection == CGovVoteCastTx::VOTE_YES) {
            tallyRecord.coinYeas = SubFloorZero(tallyRecord.coinYeas, castWeightCoins);
        } else if (payload.voteDirection == CGovVoteCastTx::VOTE_NO) {
            tallyRecord.coinNays = SubFloorZero(tallyRecord.coinNays, castWeightCoins);
        }

        if (tallyRecord.coinYeas == 0 && tallyRecord.coinNays == 0) {
            evoDb.Erase(std::make_pair(EVODB_GOV_TALLY, payload.proposalHash));
        } else {
            evoDb.Write(std::make_pair(EVODB_GOV_TALLY, payload.proposalHash), tallyRecord);
        }
    }


    return true;
}

bool CGovernanceVoteIndex::ProcessBlock(const CBlock& block, const CBlockIndex* pindex, CValidationState& state, bool fJustCheck)
{
    if (!Params().GetConsensus().NetworkUpgradeActive(pindex->nHeight, Consensus::UPGRADE_V6_1_GOV)) {
        return true;
    }

    if (!fJustCheck) {
        for (const CTransactionRef& tx : block.vtx) {
            if (!ApplyProposalTx(*tx, pindex->nHeight, pindex->GetBlockTime(), state)) {
                return false;
            }
            if (!ApplyLockTx(*tx, pindex->nHeight, state)) {
                return false;
            }
            if (!ApplyCastTx(*tx, pindex->nHeight, state)) {
                return false;
            }
        }
        return true;
    }

    std::map<COutPoint, CGovVoteLockRecord> lockAdds;
    std::map<COutPoint, CGovVoteLockRecord> lockUpdates;
    std::set<uint256> proposalAdds;

    for (const CTransactionRef& tx : block.vtx) {
        pq::Payload pqPayload;
        if (!pq::DecodePayload(*tx, pqPayload)) continue;
        if (pqPayload.mode == pq::GOVERNANCE_PROPOSAL) {
            CGovProposalTx proposalPayload;
            if (!DecodeGovernanceData(pqPayload, proposalPayload) || !proposalPayload.IsTriviallyValid(state))
                return state.DoS(100, false, REJECT_INVALID, "bad-govtx-proposal-payload");
            CBudgetProposal proposal(proposalPayload.name, proposalPayload.url,
                                     proposalPayload.paymentCount,
                                     pq::GetScript(proposalPayload.recipient),
                                     proposalPayload.amount, proposalPayload.blockStart,
                                     tx->GetHash());
            if (Params().PQHardeningActive(pindex->nHeight) &&
                (proposalPayload.paymentCount != 1 ||
                 int64_t(proposalPayload.blockStart) < int64_t(pindex->nHeight) + Params().GetConsensus().nBudgetCycleBlocks / 2))
                return state.DoS(100, false, REJECT_INVALID, "bad-govtx-establishment");
            proposal.nTime = pindex->GetBlockTime();
            if (!proposal.IsWellFormed(g_budgetman.GetTotalBudget(proposal.GetBlockStart())) ||
                proposal.GetBlockStart() <= pindex->nHeight ||
                !proposal.UpdateValid(pindex->nHeight, 0, CBudgetProposal::HYBRID_SCORE_SCALE) ||
                HasProposal(proposal.GetHash()) ||
                !proposalAdds.emplace(proposal.GetHash()).second)
                return state.DoS(100, false, REJECT_DUPLICATE, "bad-govtx-proposal-duplicate");
            continue;
        }
        if (pqPayload.mode == pq::GOVERNANCE_LOCK) {
            CGovVoteLockTx lockPayload;
            if (!DecodeGovernanceData(pqPayload, lockPayload) || !lockPayload.IsTriviallyValid(state)) {
                return state.DoS(100, false, REJECT_INVALID, "bad-govtx-lock-payload");
            }

            COutPoint lockRef;
            if (!GetIndexedLockOutpoint(*tx, lockPayload, lockRef)) {
                return state.DoS(100, false, REJECT_INVALID, "bad-govtx-lock-output");
            }
            if (lockAdds.count(lockRef) != 0 || evoDb.Exists(std::make_pair(EVODB_GOV_LOCK, lockRef))) {
                return state.DoS(100, false, REJECT_DUPLICATE, "bad-govtx-duplicate-lock");
            }
            lockAdds.emplace(lockRef, BuildLockRecord(lockPayload, pindex->nHeight));
            continue;
        }

        if (pqPayload.mode == pq::GOVERNANCE_CAST) {
            CGovVoteCastTx castPayload;
            if (!DecodeGovernanceData(pqPayload, castPayload) || !castPayload.IsTriviallyValid(state)) {
                return state.DoS(100, false, REJECT_INVALID, "bad-govtx-cast-payload");
            }

            if (!CheckAndStageCast(castPayload, lockAdds, lockUpdates, pindex->nHeight, evoDb, state)) {
                return false;
            }
        }
    }

    return true;
}

bool CGovernanceVoteIndex::UndoBlock(const CBlock& block, const CBlockIndex* pindex)
{
    if (!Params().GetConsensus().NetworkUpgradeActive(pindex->nHeight, Consensus::UPGRADE_V6_1_GOV)) {
        return true;
    }

    for (auto it = block.vtx.rbegin(); it != block.vtx.rend(); ++it) {
        const CTransaction& tx = **it;
        pq::Payload pqPayload;
        if (!pq::DecodePayload(tx, pqPayload)) continue;
        if (pqPayload.mode == pq::GOVERNANCE_CAST) {
            if (!UndoCastTx(tx)) {
                return false;
            }
            continue;
        }
        if (pqPayload.mode == pq::GOVERNANCE_LOCK) {
            if (!UndoLockTx(tx)) {
                return false;
            }
            continue;
        }
        if (pqPayload.mode == pq::GOVERNANCE_PROPOSAL) {
            if (!UndoProposalTx(tx)) return false;
        }
    }

    return true;
}
