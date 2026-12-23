// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-2014 The Bitcoin developers
// Copyright (c) 2016-2021 The PIVX Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "txmempool.h"
#include <evo/pqmasternode.h>
#include <evo/governancevoteindex.h>
#include <evo/governancevotetx.h>
#include <budget/budgetproposal.h>
#include <budget/budgetmanager.h>

#include "clientversion.h"
#include "bls/bls_wrapper.h"
#include "evo/deterministicmns.h"
#include "evo/specialtx_validation.h"
#include "evo/providertx.h"
#include "policy/fees.h"
#include "policy/policy.h"
#include "pqtransaction.h"
#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
#include <pqshielded.h>
#endif
#include "reverse_iterate.h"
#include "streams.h"
#include "timedata.h"
#include "util/system.h"
#include "utilmoneystr.h"
#include "utiltime.h"
#include "version.h"
#include "validation.h"
#include "validationinterface.h"


CTxMemPoolEntry::CTxMemPoolEntry(const CTransactionRef& _tx, const CAmount& _nFee,
                                 int64_t _nTime, unsigned int _entryHeight,
                                 bool _spendsCoinbaseOrCoinstake, unsigned int _sigOps) :
     tx(MakeTransactionRef(_tx)), nFee(_nFee), nTime(_nTime), entryHeight(_entryHeight),
     spendsCoinbaseOrCoinstake(_spendsCoinbaseOrCoinstake), sigOpCount(_sigOps)
{
    nTxSize = ::GetSerializeSize(*_tx, PROTOCOL_VERSION);
    nUsageSize = _tx->DynamicMemoryUsage();
    m_isShielded = _tx->IsShieldedTx();

    nCountWithDescendants = 1;
    nSizeWithDescendants = nTxSize;
    nModFeesWithDescendants = nFee;

    feeDelta = 0;

    nCountWithAncestors = 1;
    nSizeWithAncestors = nTxSize;
    nModFeesWithAncestors = nFee;
    nSigOpCountWithAncestors = sigOpCount;
}

void CTxMemPoolEntry::UpdateFeeDelta(int64_t newFeeDelta)
{
    nModFeesWithDescendants += newFeeDelta - feeDelta;
    nModFeesWithAncestors += newFeeDelta - feeDelta;
    feeDelta = newFeeDelta;
}

// Update the given tx for any in-mempool descendants.
// Assumes that setMemPoolChildren is correct for the given tx and all
// descendants.
void CTxMemPool::UpdateForDescendants(txiter updateIt, cacheMap &cachedDescendants, const std::set<uint256> &setExclude)
{
    setEntries stageEntries, setAllDescendants;
    stageEntries = GetMemPoolChildren(updateIt);

    while (!stageEntries.empty()) {
        const txiter cit = *stageEntries.begin();
        setAllDescendants.insert(cit);
        stageEntries.erase(cit);
        const setEntries &setChildren = GetMemPoolChildren(cit);
        for (const txiter& childEntry : setChildren) {
            cacheMap::iterator cacheIt = cachedDescendants.find(childEntry);
            if (cacheIt != cachedDescendants.end()) {
                // We've already calculated this one, just add the entries for this set
                // but don't traverse again.
                for (const txiter& cacheEntry : cacheIt->second) {
                    setAllDescendants.insert(cacheEntry);
                }
            } else if (!setAllDescendants.count(childEntry)) {
                // Schedule for later processing
                stageEntries.insert(childEntry);
            }
        }
    }
    // setAllDescendants now contains all in-mempool descendants of updateIt.
    // Update and add to cached descendant map
    int64_t modifySize = 0;
    CAmount modifyFee = 0;
    int64_t modifyCount = 0;
    for (const txiter& cit : setAllDescendants) {
        if (!setExclude.count(cit->GetTx().GetHash())) {
            modifySize += cit->GetTxSize();
            modifyFee += cit->GetModifiedFee();
            modifyCount++;
            cachedDescendants[updateIt].insert(cit);
            // Update ancestor state for each descendant
            mapTx.modify(cit, update_ancestor_state(updateIt->GetTxSize(), updateIt->GetModifiedFee(), 1, updateIt->GetSigOpCount()));
        }
    }
    mapTx.modify(updateIt, update_descendant_state(modifySize, modifyFee, modifyCount));
}

// vHashesToUpdate is the set of transaction hashes from a disconnected block
// which has been re-added to the mempool.
// for each entry, look for descendants that are outside hashesToUpdate, and
// add fee/size information for such descendants to the parent.
// for each such descendant, also update the ancestor state to include the parent.
void CTxMemPool::UpdateTransactionsFromBlock(const std::vector<uint256> &vHashesToUpdate)
{
    LOCK(cs);
    // For each entry in vHashesToUpdate, store the set of in-mempool, but not
    // in-vHashesToUpdate transactions, so that we don't have to recalculate
    // descendants when we come across a previously seen entry.
    cacheMap mapMemPoolDescendantsToUpdate;

    // Use a set for lookups into vHashesToUpdate (these entries are already
    // accounted for in the state of their ancestors)
    std::set<uint256> setAlreadyIncluded(vHashesToUpdate.begin(), vHashesToUpdate.end());

    // Iterate in reverse, so that whenever we are looking at at a transaction
    // we are sure that all in-mempool descendants have already been processed.
    // This maximizes the benefit of the descendant cache and guarantees that
    // setMemPoolChildren will be updated, an assumption made in
    // UpdateForDescendants.
    for (const uint256 &hash : reverse_iterate(vHashesToUpdate)) {
        // we cache the in-mempool children to avoid duplicate updates
        setEntries setChildren;
        // calculate children from mapNextTx
        txiter it = mapTx.find(hash);
        if (it == mapTx.end()) {
            continue;
        }
        auto iter = mapNextTx.lower_bound(COutPoint(hash, 0));
        // First calculate the children, and update setMemPoolChildren to
        // include them, and update their setMemPoolParents to include this tx.
        for (; iter != mapNextTx.end() && iter->first->hash == hash; ++iter) {
            const uint256 &childHash = iter->second->GetHash();
            txiter childIter = mapTx.find(childHash);
            assert(childIter != mapTx.end());
            // We can skip updating entries we've encountered before or that
            // are in the block (which are already accounted for).
            if (setChildren.insert(childIter).second && !setAlreadyIncluded.count(childHash)) {
                UpdateChild(it, childIter, true);
                UpdateParent(childIter, it, true);
            }
        }
        UpdateForDescendants(it, mapMemPoolDescendantsToUpdate, setAlreadyIncluded);
    }
}

bool CTxMemPool::CalculateMemPoolAncestors(const CTxMemPoolEntry &entry, setEntries &setAncestors, uint64_t limitAncestorCount, uint64_t limitAncestorSize, uint64_t limitDescendantCount, uint64_t limitDescendantSize, std::string &errString, bool fSearchForParents /* = true */) const
{
    setEntries parentHashes;
    const auto &tx = entry.GetSharedTx();

    if (fSearchForParents) {
        // Get parents of this transaction that are in the mempool
        // GetMemPoolParents() is only valid for entries in the mempool, so we
        // iterate mapTx to find parents.
        for (unsigned int i = 0; i < tx->vin.size(); i++) {
            txiter piter = mapTx.find(tx->vin[i].prevout.hash);
            if (piter != mapTx.end()) {
                parentHashes.insert(piter);
                if (parentHashes.size() + 1 > limitAncestorCount) {
                    errString = strprintf("too many unconfirmed parents [limit: %u]", limitAncestorCount);
                    return false;
                }
            }
        }
    } else {
        // If we're not searching for parents, we require this to be an
        // entry in the mempool already.
        txiter it = mapTx.iterator_to(entry);
        parentHashes = GetMemPoolParents(it);
    }

    size_t totalSizeWithAncestors = entry.GetTxSize();

    while (!parentHashes.empty()) {
        txiter stageit = *parentHashes.begin();

        setAncestors.insert(stageit);
        parentHashes.erase(stageit);
        totalSizeWithAncestors += stageit->GetTxSize();

        if (stageit->GetSizeWithDescendants() + entry.GetTxSize() > limitDescendantSize) {
            errString = strprintf("exceeds descendant size limit for tx %s [limit: %u]", stageit->GetTx().GetHash().ToString(), limitDescendantSize);
            return false;
        } else if (stageit->GetCountWithDescendants() + 1 > limitDescendantCount) {
            errString = strprintf("too many descendants for tx %s [limit: %u]", stageit->GetTx().GetHash().ToString(), limitDescendantCount);
            return false;
        } else if (totalSizeWithAncestors > limitAncestorSize) {
            errString = strprintf("exceeds ancestor size limit [limit: %u]", limitAncestorSize);
            return false;
        }

        const setEntries & setMemPoolParents = GetMemPoolParents(stageit);
        for (const txiter& phash : setMemPoolParents) {
            // If this is a new ancestor, add it.
            if (setAncestors.count(phash) == 0) {
                parentHashes.insert(phash);
            }
            if (parentHashes.size() + setAncestors.size() + 1 > limitAncestorCount) {
                errString = strprintf("too many unconfirmed ancestors [limit: %u]", limitAncestorCount);
                return false;
            }
        }
    }

    return true;
}

void CTxMemPool::UpdateAncestorsOf(bool add, txiter it, setEntries &setAncestors)
{
    setEntries parentIters = GetMemPoolParents(it);
    // add or remove this tx as a child of each parent
    for (const txiter& piter : parentIters) {
        UpdateChild(piter, it, add);
    }
    const int64_t updateCount = (add ? 1 : -1);
    const int64_t updateSize = updateCount * it->GetTxSize();
    const CAmount updateFee = updateCount * it->GetModifiedFee();
    for (const txiter& ancestorIt : setAncestors) {
        mapTx.modify(ancestorIt, update_descendant_state(updateSize, updateFee, updateCount));
    }
}

void CTxMemPool::UpdateEntryForAncestors(txiter it, const setEntries &setAncestors)
{
    int64_t updateCount = setAncestors.size();
    int64_t updateSize = 0;
    CAmount updateFee = 0;
    int updateSigOps = 0;
    for (const txiter& ancestorIt : setAncestors) {
        updateSize += ancestorIt->GetTxSize();
        updateFee += ancestorIt->GetModifiedFee();
        updateSigOps += ancestorIt->GetSigOpCount();
    }
    mapTx.modify(it, update_ancestor_state(updateSize, updateFee, updateCount, updateSigOps));
}

void CTxMemPool::UpdateChildrenForRemoval(txiter it)
{
    const setEntries &setMemPoolChildren = GetMemPoolChildren(it);
    for (const txiter& updateIt : setMemPoolChildren) {
        UpdateParent(updateIt, it, false);
    }
}

void CTxMemPool::UpdateForRemoveFromMempool(const setEntries &entriesToRemove, bool updateDescendants)
{
    // For each entry, walk back all ancestors and decrement size associated with this
    // transaction
    const uint64_t nNoLimit = std::numeric_limits<uint64_t>::max();
    if (updateDescendants) {
        // updateDescendants should be true whenever we're not recursively
        // removing a tx and all its descendants, eg when a transaction is
        // confirmed in a block.
        // Here we only update statistics and not data in mapLinks (which
        // we need to preserve until we're finished with all operations that
        // need to traverse the mempool).
        for (const txiter& removeIt : entriesToRemove) {
            setEntries setDescendants;
            CalculateDescendants(removeIt, setDescendants);
            setDescendants.erase(removeIt); // don't update state for self
            int64_t modifySize = -((int64_t)removeIt->GetTxSize());
            CAmount modifyFee = -removeIt->GetModifiedFee();
            int modifySigOps = -removeIt->GetSigOpCount();
            for (const txiter& dit : setDescendants) {
                mapTx.modify(dit, update_ancestor_state(modifySize, modifyFee, -1, modifySigOps));
            }
        }
    }
    for (const txiter& removeIt : entriesToRemove) {
        setEntries setAncestors;
        const CTxMemPoolEntry &entry = *removeIt;
        std::string dummy;
        // Since this is a tx that is already in the mempool, we can call CMPA
        // with fSearchForParents = false.  If the mempool is in a consistent
        // state, then using true or false should both be correct, though false
        // should be a bit faster.
        // However, if we happen to be in the middle of processing a reorg, then
        // the mempool can be in an inconsistent state.  In this case, the set
        // of ancestors reachable via mapLinks will be the same as the set of
        // ancestors whose packages include this transaction, because when we
        // add a new transaction to the mempool in addUnchecked(), we assume it
        // has no children, and in the case of a reorg where that assumption is
        // false, the in-mempool children aren't linked to the in-block tx's
        // until UpdateTransactionsFromBlock() is called.
        // So if we're being called during a reorg, ie before
        // UpdateTransactionsFromBlock() has been called, then mapLinks[] will
        // differ from the set of mempool parents we'd calculate by searching,
        // and it's important that we use the mapLinks[] notion of ancestor
        // transactions as the set of things to update for removal.
        CalculateMemPoolAncestors(entry, setAncestors, nNoLimit, nNoLimit, nNoLimit, nNoLimit, dummy, false);
        // Note that UpdateAncestorsOf severs the child links that point to
        // removeIt in the entries for the parents of removeIt.
        UpdateAncestorsOf(false, removeIt, setAncestors);
    }
    // After updating all the ancestor sizes, we can now sever the link between each
    // transaction being removed and any mempool children (ie, update setMemPoolParents
    // for each direct child of a transaction being removed).
    for (const txiter& removeIt : entriesToRemove) {
        UpdateChildrenForRemoval(removeIt);
    }
}

void CTxMemPoolEntry::UpdateDescendantState(int64_t modifySize, CAmount modifyFee, int64_t modifyCount)
{
    nSizeWithDescendants += modifySize;
    assert(int64_t(nSizeWithDescendants) > 0);
    nModFeesWithDescendants += modifyFee;
    nCountWithDescendants += modifyCount;
    assert(int64_t(nCountWithDescendants) > 0);
}

void CTxMemPoolEntry::UpdateAncestorState(int64_t modifySize, CAmount modifyFee, int64_t modifyCount, int modifySigOps)
{
    nSizeWithAncestors += modifySize;
    assert(int64_t(nSizeWithAncestors) > 0);
    nModFeesWithAncestors += modifyFee;
    nCountWithAncestors += modifyCount;
    assert(int64_t(nCountWithAncestors) > 0);
    nSigOpCountWithAncestors += modifySigOps;
    assert(int(nSigOpCountWithAncestors) >= 0);
}

CTxMemPool::CTxMemPool(const CFeeRate& _minReasonableRelayFee) :
        nTransactionsUpdated(0)
{
    _clear();   // lock-free clear

    // Sanity checks off by default for performance, because otherwise
    // accepting transactions becomes O(N^2) where N is the number
    // of transactions in the pool
    nCheckFrequency = 0;

    minerPolicyEstimator = new CBlockPolicyEstimator(_minReasonableRelayFee);
    minReasonableRelayFee = _minReasonableRelayFee;
}

CTxMemPool::~CTxMemPool()
{
    delete minerPolicyEstimator;
}

bool CTxMemPool::isSpent(const COutPoint& outpoint)
{
    LOCK(cs);
    return mapNextTx.count(outpoint);
}

unsigned int CTxMemPool::GetTransactionsUpdated() const
{
    LOCK(cs);
    return nTransactionsUpdated;
}

void CTxMemPool::AddTransactionsUpdated(unsigned int n)
{
    LOCK(cs);
    nTransactionsUpdated += n;
}

bool CTxMemPool::IsPQMNCollateral(const COutPoint& outpoint) const
{
    LOCK(cs);
    return mapPQMNCollateral.count(outpoint) != 0;
}

bool CTxMemPool::GetPQMNClaims(const CTransaction& tx, const CCoinsViewCache& coins, int height,
                              PQMNClaims& claims, std::string& reason) const
{
    AssertLockHeld(cs_main);
    LOCK(cs);
    reason.clear(); claims = {};
    const auto fail = [&](const char* message) { reason = message; return false; };
    for (const auto& input : tx.vin) {
        const auto pending = mapPQMNCollateral.find(input.prevout);
        if (pending != mapPQMNCollateral.end() && pending->second != tx.GetHash())
            return fail("pqmn-collateral-pending");
    }
    if (!pq::IsMasternode(tx)) return true;
    if (!pq::MasternodesActive(Params(), height)) return fail("pq-masternode-inactive");
    if (!evoDb) throw std::runtime_error("PQ masternode registry is unavailable");
    pqmn::Record record;
    // Confirmed-state policy: no unconfirmed fee inputs, collateral or registration dependencies.
    if (!pqmn::Index(*evoDb, Params()).Check(tx, coins, height, record, reason)) return false;
    pq::Payload envelope; pqmn::Payload operation;
    if (!pq::DecodePayload(tx, envelope) || !pqmn::Decode(envelope.data, operation))
        return fail("bad-pqmn-payload");
    claims.registration = operation.action == pqmn::Action::REGISTER ? tx.GetHash() : operation.registration;
    claims.collateral = record.collateral;
    claims.keys = {*pq::GetID(record.owner, Params().NetworkIDString()),
                   *pq::GetID(record.operatorKey, Params().NetworkIDString()), record.collateralKey};
    claims.service = record.service;
    if (mapNextTx.count(claims.collateral)) return fail("pqmn-collateral-spent-in-mempool");
    // Scan compact pending claims, not transactions/signatures; add reverse
    // key/service indexes only if measured relay traffic warrants their lifecycle cost.
    for (const auto& item : mapPQMN) {
        if (item.first == tx.GetHash()) continue;
        const auto& other = item.second;
        if (claims.registration == other.registration || claims.collateral == other.collateral)
            return fail("pqmn-operation-pending");
        if (claims.service != CService() && claims.service == other.service)
            return fail("pqmn-service-pending");
        for (const auto& key : claims.keys)
            if (std::find(other.keys.begin(), other.keys.end(), key) != other.keys.end())
                return fail("pqmn-key-pending");
    }
    return true;
}

bool CTxMemPool::CheckPQMN(const CTransaction& tx, const CCoinsViewCache& coins, int height, std::string& reason) const
{
    PQMNClaims claims;
    try {
        return GetPQMNClaims(tx, coins, height, claims, reason);
    } catch (const std::exception& error) {
        LogPrintf("PQ masternode relay validation unavailable: %s\n", error.what());
        reason = "pqmn-registry-unavailable";
        return false;
    }
}

void CTxMemPool::removeInvalidPQMN(const CCoinsViewCache& coins, int height)
{
    AssertLockHeld(cs_main);
    AssertLockHeld(cs);
    std::vector<uint256> invalid;
    for (const auto& item : mapPQMN) {
        const auto tx = get(item.first); std::string reason;
        assert(tx);
        if (!CheckPQMN(*tx, coins, height, reason)) invalid.push_back(item.first);
    }
    for (const auto& id : invalid) {
        const auto tx = get(id);
        if (tx) removeRecursive(*tx, MemPoolRemovalReason::REORG);
    }
}

bool CTxMemPool::GetPQGovClaims(const CTransaction& tx, PQGovClaims& claims, std::string& reason) const
{
    claims = {}; reason.clear();
    pq::Payload payload;
    if (!pq::DecodePayload(tx, payload) || !pq::IsGovernanceMode(payload.mode)) return true;
    if (payload.mode == pq::GOVERNANCE_PROPOSAL) {
        CGovProposalTx proposalPayload;
        CValidationState state;
        if (!DecodeGovernanceData(payload, proposalPayload) || !proposalPayload.IsTriviallyValid(state)) {
            reason = "bad-govtx-proposal-payload";
            return false;
        }
        const CBudgetProposal proposal(proposalPayload.name, proposalPayload.url, proposalPayload.paymentCount,
                                       pq::GetScript(proposalPayload.recipient), proposalPayload.amount,
                                       proposalPayload.blockStart, tx.GetHash());
        claims.mode = payload.mode;
        claims.proposalHash = proposal.GetHash();
        return true;
    }
    if (payload.mode == pq::GOVERNANCE_LOCK) {
        CGovVoteLockTx lockPayload;
        if (!DecodeGovernanceData(payload, lockPayload)) {
            reason = "bad-govtx-lock-payload";
            return false;
        }
        claims.mode = payload.mode;
        claims.proposalHash = lockPayload.proposalHash;
        return true;
    }
    if (payload.mode == pq::GOVERNANCE_CAST) {
        CGovVoteCastTx castPayload;
        if (!DecodeGovernanceData(payload, castPayload)) {
            reason = "bad-govtx-cast-payload";
            return false;
        }
        claims.mode = payload.mode;
        claims.proposalHash = castPayload.proposalHash;
        claims.lockRefs = std::move(castPayload.lockRefs);
        return true;
    }
    return true;
}

bool CTxMemPool::ValidatePQGovernanceTx(const CTransaction& tx, const PQGovClaims& claims,
                                         int height, std::string& reason) const
{
    const auto fail = [&](const char* message) { reason = message; return false; };
    if (!claims.mode) return true;
    if (claims.mode == pq::GOVERNANCE_PROPOSAL) {
        pq::Payload payload;
        CGovProposalTx proposalPayload;
        if (!pq::DecodePayload(tx, payload) || !DecodeGovernanceData(payload, proposalPayload))
            return fail("bad-govtx-proposal-payload");
        if (governanceVoteIndex && governanceVoteIndex->HasProposal(claims.proposalHash))
            return fail("pqgov-proposal-exists");
        const auto pending = mapPQProposals.find(claims.proposalHash);
        if (pending != mapPQProposals.end() && pending->second != tx.GetHash())
            return fail("pqgov-proposal-pending");
        if (proposalPayload.blockStart <= uint32_t(height))
            return fail("bad-govtx-proposal-start");
        if (Params().PQHardeningActive(height) &&
            (proposalPayload.paymentCount != 1 ||
             int64_t(proposalPayload.blockStart) <
                 int64_t(height) + Params().GetConsensus().nBudgetCycleBlocks / 2))
            return fail("bad-govtx-establishment");
        return true;
    }

    auto loadProposal = [&](const uint256& hash, CBudgetProposal& proposal) {
        return governanceVoteIndex && governanceVoteIndex->ReadProposal(hash, proposal);
    };
    const int freeze = Params().PQHardeningActive(height) ? 6 : 0;
    if (claims.mode == pq::GOVERNANCE_LOCK) {
        pq::Payload payload;
        CGovVoteLockTx lock;
        if (!pq::DecodePayload(tx, payload) || !DecodeGovernanceData(payload, lock))
            return fail("bad-govtx-lock-payload");
        CBudgetProposal proposal;
        if (!loadProposal(claims.proposalHash, proposal))
            return fail("bad-govtx-proposal-unknown");
        if (height >= proposal.GetBlockStart() - freeze)
            return fail("bad-govtx-voting-closed");
        if (lock.proposalHash != claims.proposalHash ||
            lock.lockAmount < GOV_VOTE_LOCK_MIN_AMOUNT || lock.lockAmount > GOV_VOTE_LOCK_MAX_AMOUNT ||
            lock.lockAmount % COIN != 0 || lock.unlockHeight < GOV_VOTE_LOCK_MIN_UNLOCK_HEIGHT ||
            lock.ownerKeyId == pq::KeyID{})
            return fail("bad-govtx-lock-payload");
        const CScript ownerScript = pq::GetScript(lock.ownerKeyId);
        uint32_t firstMatch = UINT32_MAX;
        size_t matches = 0;
        for (uint32_t i = 0; i < tx.vout.size(); ++i) {
            if (tx.vout[i].nValue == lock.lockAmount && tx.vout[i].scriptPubKey == ownerScript) {
                if (!matches++) firstMatch = i;
            }
        }
        if (!matches) return fail("bad-govtx-lock-output");
        if (Params().PQHardeningActive(height) && matches != 1)
            return fail("bad-govtx-lock-output");
        (void)firstMatch;
        if (lock.unlockHeight <= static_cast<uint32_t>(proposal.GetBlockEnd()))
            return fail("bad-govtx-unlock-too-early");
        return true;
    }
    if (claims.mode == pq::GOVERNANCE_CAST) {
        pq::Payload payload;
        CGovVoteCastTx cast;
        if (!pq::DecodePayload(tx, payload) || !DecodeGovernanceData(payload, cast))
            return fail("bad-govtx-cast-payload");
        CBudgetProposal proposal;
        if (!loadProposal(claims.proposalHash, proposal))
            return fail("bad-govtx-proposal-unknown");
        if (height >= proposal.GetBlockStart() - freeze)
            return fail("bad-govtx-voting-closed");
        if (cast.proposalHash != claims.proposalHash)
            return fail("bad-govtx-cast-payload");
        const auto signer = pq::GetID(cast.ownerPublicKey, Params().NetworkIDString());
        if (!signer) return fail("bad-govtx-sig");
        pq::KeyID owner{};
        bool ownerSet = false;
        for (const auto& ref : cast.lockRefs) {
            const auto pendingCast = mapPQCasts.find(std::make_pair(claims.proposalHash, ref));
            if (pendingCast != mapPQCasts.end() && pendingCast->second != tx.GetHash())
                return fail("pqgov-cast-lock-pending");
            CGovVoteLockRecord record;
            if (governanceVoteIndex && governanceVoteIndex->GetLockRecord(ref, record)) {
                if (record.proposalHash != claims.proposalHash)
                    return fail("bad-govtx-proposal-mismatch");
                for (const auto& direction : record.proposalVoteDirections)
                    if (direction.first != record.proposalHash)
                        return fail("bad-govtx-lock-scope");
                if (record.HasVotedForProposal(claims.proposalHash))
                    return fail("pqgov-lock-already-used");
                if (record.unlockHeight <= static_cast<uint32_t>(height))
                    return fail("bad-govtx-lock-expired");
                if (!ownerSet) {
                    owner = record.ownerKeyId;
                    ownerSet = true;
                } else if (owner != record.ownerKeyId) {
                    return fail("bad-govtx-lock-owner-mismatch");
                }
                if (*signer != owner) return fail("bad-govtx-sig");
                continue;
            }
            const auto pendingLock = mapPQGov.find(ref.hash);
            const CTransactionRef lockTx = get(ref.hash);
            if (pendingLock == mapPQGov.end() || pendingLock->second.mode != pq::GOVERNANCE_LOCK || !lockTx)
                return fail("pqgov-lock-missing");
            pq::Payload lockEnvelope;
            CGovVoteLockTx lock;
            if (!pq::DecodePayload(*lockTx, lockEnvelope) || !DecodeGovernanceData(lockEnvelope, lock))
                return fail("bad-govtx-lock-payload");
            if (lock.proposalHash != claims.proposalHash)
                return fail("bad-govtx-proposal-mismatch");
            const CScript ownerScript = pq::GetScript(lock.ownerKeyId);
            uint32_t firstMatch = UINT32_MAX;
            size_t matches = 0;
            for (uint32_t i = 0; i < lockTx->vout.size(); ++i) {
                if (lockTx->vout[i].nValue == lock.lockAmount && lockTx->vout[i].scriptPubKey == ownerScript) {
                    if (!matches++) firstMatch = i;
                }
            }
            if (!matches || ref.n != firstMatch || ref.n >= lockTx->vout.size())
                return fail("bad-govtx-lock-ref");
            if (Params().PQHardeningActive(height) && matches != 1)
                return fail("bad-govtx-lock-output");
            if (lock.lockAmount < GOV_VOTE_LOCK_MIN_AMOUNT || lock.lockAmount > GOV_VOTE_LOCK_MAX_AMOUNT ||
                lock.lockAmount % COIN != 0 || lock.unlockHeight < GOV_VOTE_LOCK_MIN_UNLOCK_HEIGHT ||
                lock.ownerKeyId == pq::KeyID{})
                return fail("bad-govtx-lock-payload");
            if (lock.unlockHeight <= static_cast<uint32_t>(proposal.GetBlockEnd()))
                return fail("bad-govtx-unlock-too-early");
            if (lock.unlockHeight <= static_cast<uint32_t>(height))
                return fail("bad-govtx-lock-expired");
            if (!ownerSet) {
                owner = lock.ownerKeyId;
                ownerSet = true;
            } else if (owner != lock.ownerKeyId) {
                return fail("bad-govtx-lock-owner-mismatch");
            }
            if (*signer != owner) return fail("bad-govtx-sig");
        }
        if (cast.lockRefs.empty()) return fail("bad-govtx-lock-refs");
        return true;
    }
    return true;
}

bool CTxMemPool::CheckPQGovernance(const CTransaction& tx, int height, std::string& reason) const
{
    AssertLockHeld(cs_main);
    LOCK(cs);
    reason.clear();
    PQGovClaims claims;
    if (!GetPQGovClaims(tx, claims, reason)) return false;
    if (!claims.mode) return true;
    return ValidatePQGovernanceTx(tx, claims, height, reason);
}

void CTxMemPool::removeInvalidPQGovernance(const CCoinsViewCache& coins, int height)
{
    AssertLockHeld(cs_main);
    AssertLockHeld(cs);
    (void)coins;
    if (mapPQGov.empty()) return;
    std::vector<uint256> invalid;
    for (const auto& item : mapPQGov) {
        const auto tx = get(item.first);
        if (!tx) {
            invalid.push_back(item.first);
            continue;
        }
        std::string reason;
        if (!ValidatePQGovernanceTx(*tx, item.second, height, reason))
            invalid.push_back(item.first);
    }
    for (const auto& id : invalid) {
        const auto tx = get(id);
        if (tx) removeRecursive(*tx, MemPoolRemovalReason::REORG);
    }
}

void CTxMemPool::addUncheckedSpecialTx(const CTransaction& tx)
{
    if (!tx.IsSpecialTx()) return;

    if (pq::IsMasternode(tx)) {
        PQMNClaims claims; std::string reason;
        const bool valid = GetPQMNClaims(tx, *pcoinsTip, chainActive.Height() + 1, claims, reason);
        assert(valid); // Admission has already performed these checks under cs_main.
        mapPQMN.emplace(tx.GetHash(), claims);
        mapPQMNCollateral.emplace(claims.collateral, tx.GetHash());
        return;
    }
    {
        PQGovClaims claims; std::string reason;
        const bool valid = GetPQGovClaims(tx, claims, reason);
        assert(valid);
        if (claims.mode) {
            const uint256 txid = tx.GetHash();
            mapPQGov.emplace(txid, claims);
            if (claims.mode == pq::GOVERNANCE_PROPOSAL) {
                mapPQProposals.emplace(claims.proposalHash, txid);
            } else if (claims.mode == pq::GOVERNANCE_CAST) {
                for (const auto& lockRef : claims.lockRefs)
                    mapPQCasts.emplace(std::make_pair(claims.proposalHash, lockRef), txid);
            }
            return;
        }
    }

#ifndef OLC_PQ_DAEMON
    // Invalid special txes never get this far because transactions should be
    // fully checked by AcceptToMemoryPool() at this point, so we just assume that
    // everything is fine here.
    const uint256& txid = tx.GetHash();
    switch(tx.nType) {
        case CTransaction::TxType::PROREG: {
            ProRegPL pl;
            bool ok = GetTxPayload(tx, pl);
            assert(ok);
            if (!pl.collateralOutpoint.hash.IsNull()) {
                mapProTxRefs.emplace(txid, pl.collateralOutpoint.hash);
                mapProTxCollaterals.emplace(pl.collateralOutpoint, txid);
            }
            mapProTxAddresses.emplace(pl.addr, txid);
            mapProTxPubKeyIDs.emplace(pl.keyIDOwner, txid);
            mapProTxBlsPubKeyHashes.emplace(pl.pubKeyOperator.GetHash(), txid);
            break;
        }

        case CTransaction::TxType::PROUPSERV: {
            ProUpServPL pl;
            bool ok = GetTxPayload(tx, pl);
            assert(ok);
            mapProTxRefs.emplace(pl.proTxHash, txid);
            mapProTxAddresses.emplace(pl.addr, txid);
            break;
        }

        case CTransaction::TxType::PROUPREG: {
            ProUpRegPL pl;
            bool ok = GetTxPayload(tx, pl);
            assert(ok);
            mapProTxRefs.emplace(pl.proTxHash, txid);
            mapProTxBlsPubKeyHashes.emplace(pl.pubKeyOperator.GetHash(), txid);
            break;
        }

        case CTransaction::TxType::PROUPREV: {
            ProUpRevPL pl;
            bool ok = GetTxPayload(tx, pl);
            assert(ok);
            mapProTxRefs.emplace(pl.proTxHash, txid);
            break;
        }

    }
#endif
}

bool CTxMemPool::addUnchecked(const uint256& hash, const CTxMemPoolEntry &entry, setEntries &setAncestors, bool validFeeEstimate)
{
    // Add to memory pool without checking anything.
    // Used by AcceptToMemoryPool(), which DOES do all the appropriate checks.
    LOCK(cs);
    indexed_transaction_set::iterator newit = mapTx.insert(entry).first;
    mapLinks.insert(make_pair(newit, TxLinks()));

    // Update transaction for any feeDelta created by PrioritiseTransaction
    // TODO: refactor so that the fee delta is calculated before inserting
    // into mapTx.
    std::map<uint256, CAmount>::const_iterator pos = mapDeltas.find(hash);
    if (pos != mapDeltas.end()) {
        const CAmount &delta = pos->second;
        if (delta) {
            mapTx.modify(newit, update_fee_delta(delta));
        }
    }

    // Update cachedInnerUsage to include contained transaction's usage.
    // (When we update the entry for in-mempool parents, memory usage will be
    // further updated.)
    cachedInnerUsage += entry.DynamicMemoryUsage();

    const CTransaction& tx = newit->GetTx();
    std::set<uint256> setParentTransactions;
    for (unsigned int i = 0; i < tx.vin.size(); i++) {
        mapNextTx.insert(std::make_pair(&tx.vin[i].prevout, newit->GetSharedTx()));
        setParentTransactions.insert(tx.vin[i].prevout.hash);
    }
    // Don't bother worrying about child transactions of this one.
    // Normal case of a new transaction arriving is that there can't be any
    // children, because such children would be orphans.
    // An exception to that is if a transaction enters that used to be in a block.
    // In that case, our disconnect block logic will call UpdateTransactionsFromBlock
    // to clean up the mess we're leaving here.

    // Update ancestors with information about this tx
    for (const uint256& phash : setParentTransactions) {
        txiter pit = mapTx.find(phash);
        if (pit != mapTx.end()) {
            UpdateParent(newit, pit, true);
        }
    }
    UpdateAncestorsOf(true, newit, setAncestors);
    UpdateEntryForAncestors(newit, setAncestors);

#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
    if (pqshielded::IsExperiment(tx)) {
        pqShieldedPending.insert(tx.GetHash());
    }
#endif
    // Save spent nullifiers
    if (tx.IsShieldedTx()) {
        for (const SpendDescription& sd : tx.sapData->vShieldedSpend) {
            mapSaplingNullifiers[sd.nullifier] = newit->GetSharedTx();
        }
    }

    nTransactionsUpdated++;
    totalTxSize += entry.GetTxSize();
    minerPolicyEstimator->processTransaction(entry, validFeeEstimate);

    addUncheckedSpecialTx(tx);

    return true;
}

void CTxMemPool::removeUncheckedSpecialTx(const CTransaction& tx)
{
    if (!tx.IsSpecialTx()) return;

    auto pqmn = mapPQMN.find(tx.GetHash());
    if (pqmn != mapPQMN.end()) {
        mapPQMNCollateral.erase(pqmn->second.collateral);
        mapPQMN.erase(pqmn);
        return;
    }
    {
        const auto gov = mapPQGov.find(tx.GetHash());
        if (gov != mapPQGov.end()) {
            if (gov->second.mode == pq::GOVERNANCE_PROPOSAL) {
                const auto it = mapPQProposals.find(gov->second.proposalHash);
                if (it != mapPQProposals.end() && it->second == tx.GetHash()) mapPQProposals.erase(it);
            } else if (gov->second.mode == pq::GOVERNANCE_CAST) {
                for (const auto& lockRef : gov->second.lockRefs) {
                    const auto key = std::make_pair(gov->second.proposalHash, lockRef);
                    const auto it = mapPQCasts.find(key);
                    if (it != mapPQCasts.end() && it->second == tx.GetHash()) mapPQCasts.erase(it);
                }
            }
            mapPQGov.erase(gov);
            return;
        }
    }

#ifndef OLC_PQ_DAEMON
    auto eraseProTxRef = [&](const uint256& proTxHash, const uint256& txHash) {
        auto its = mapProTxRefs.equal_range(proTxHash);
        for (auto it = its.first; it != its.second;) {
            if (it->second == txHash) {
                it = mapProTxRefs.erase(it);
            } else {
                ++it;
            }
        }
    };

    const uint256& txid = tx.GetHash();
    switch(tx.nType) {
        case CTransaction::TxType::PROREG: {
            ProRegPL pl;
            bool ok = GetTxPayload(tx, pl);
            assert(ok);
            if (!pl.collateralOutpoint.IsNull()) {
                eraseProTxRef(txid, pl.collateralOutpoint.hash);
            }
            mapProTxCollaterals.erase(pl.collateralOutpoint);
            mapProTxAddresses.erase(pl.addr);
            mapProTxPubKeyIDs.erase(pl.keyIDOwner);
            mapProTxBlsPubKeyHashes.erase(pl.pubKeyOperator.GetHash());
            break;
        }

        case CTransaction::TxType::PROUPSERV: {
            ProUpServPL pl;
            bool ok = GetTxPayload(tx, pl);
            assert(ok);
            eraseProTxRef(pl.proTxHash, txid);
            mapProTxAddresses.erase(pl.addr);
            break;
        }

        case CTransaction::TxType::PROUPREG: {
            ProUpRegPL pl;
            bool ok = GetTxPayload(tx, pl);
            assert(ok);
            eraseProTxRef(pl.proTxHash, txid);
            mapProTxBlsPubKeyHashes.erase(pl.pubKeyOperator.GetHash());
            break;
        }

        case CTransaction::TxType::PROUPREV: {
            ProUpRevPL pl;
            bool ok = GetTxPayload(tx, pl);
            assert(ok);
            eraseProTxRef(pl.proTxHash, txid);
            break;
        }

    }
#endif
}

void CTxMemPool::removeUnchecked(txiter it, MemPoolRemovalReason reason)
{
    if (reason != MemPoolRemovalReason::BLOCK) {
        // Notify clients that a transaction has been removed from the mempool
        // for any reason except being included in a block. Clients interested
        // in transactions included in blocks can subscribe to the BlockConnected
        // notification.
        GetMainSignals().TransactionRemovedFromMempool(it->GetSharedTx(), reason);
    }

    AssertLockHeld(cs);
    const CTransaction& tx = it->GetTx();
    for (const CTxIn& txin : tx.vin)
        mapNextTx.erase(txin.prevout);
    // Remove spent nullifiers
    if (tx.IsShieldedTx()) {
        for (const SpendDescription& sd : tx.sapData->vShieldedSpend) {
            mapSaplingNullifiers.erase(sd.nullifier);
        }
    }

    removeUncheckedSpecialTx(tx);
#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
    if (pqshielded::IsExperiment(tx)) pqShieldedPending.erase(tx.GetHash());
#endif

    totalTxSize -= it->GetTxSize();
    cachedInnerUsage -= it->DynamicMemoryUsage();
    cachedInnerUsage -= memusage::DynamicUsage(mapLinks[it].parents) + memusage::DynamicUsage(mapLinks[it].children);
    mapLinks.erase(it);
    mapTx.erase(it);
    nTransactionsUpdated++;
    minerPolicyEstimator->removeTx(tx.GetHash());
}

// Calculates descendants of entry that are not already in setDescendants, and adds to
// setDescendants. Assumes entryit is already a tx in the mempool and setMemPoolChildren
// is correct for tx and all descendants.
// Also assumes that if an entry is in setDescendants already, then all
// in-mempool descendants of it are already in setDescendants as well, so that we
// can save time by not iterating over those entries.
void CTxMemPool::CalculateDescendants(txiter entryit, setEntries &setDescendants)
{
    setEntries stage;
    if (setDescendants.count(entryit) == 0) {
        stage.insert(entryit);
    }
    // Traverse down the children of entry, only adding children that are not
    // accounted for in setDescendants already (because those children have either
    // already been walked, or will be walked in this iteration).
    while (!stage.empty()) {
        txiter it = *stage.begin();
        setDescendants.insert(it);
        stage.erase(it);

        const setEntries &setChildren = GetMemPoolChildren(it);
        for (const txiter& childiter : setChildren) {
            if (!setDescendants.count(childiter)) {
                stage.insert(childiter);
            }
        }
    }
}

void CTxMemPool::removeRecursive(const CTransaction& origTx, MemPoolRemovalReason reason)
{
    // Remove transaction from memory pool
    {
        LOCK(cs);
        setEntries txToRemove;
        txiter origit = mapTx.find(origTx.GetHash());
        if (origit != mapTx.end()) {
            txToRemove.insert(origit);
        } else {
            // When recursively removing but origTx isn't in the mempool
            // be sure to remove any children that are in the pool. This can
            // happen during chain re-orgs if origTx isn't re-accepted into
            // the mempool for any reason.
            for (unsigned int i = 0; i < origTx.vout.size(); i++) {
                auto it = mapNextTx.find(COutPoint(origTx.GetHash(), i));
                if (it == mapNextTx.end())
                    continue;
                txiter nextit = mapTx.find(it->second->GetHash());
                assert(nextit != mapTx.end());
                txToRemove.insert(nextit);
            }
        }
        setEntries setAllRemoves;
        for (const txiter& it : txToRemove) {
            CalculateDescendants(it, setAllRemoves);
        }
        if (reason != MemPoolRemovalReason::BLOCK) {
            const std::set<uint256> removed{origTx.GetHash()};
            ExpandForGovernanceRemoval(removed, setAllRemoves);
        }

        RemoveStaged(setAllRemoves, false, reason);
    }
}

void CTxMemPool::removeForReorg(const CCoinsViewCache *pcoins, unsigned int nMemPoolHeight, int flags)
{
    AssertLockHeld(cs_main);
    // Remove transactions invalid at the new candidate height and their descendants.
    LOCK(cs);
    setEntries txToRemove;
    for (indexed_transaction_set::const_iterator it = mapTx.begin(); it != mapTx.end(); it++) {
        const CTransactionRef& tx = it->GetSharedTx();
        std::string pq_reason;
        bool fRemove = !CheckFinalTx(tx, flags) ||
                       !pq::CheckContext(*tx, Params(), nMemPoolHeight, pq_reason, ParentMedianTime(chainActive.Tip()));
        if (!fRemove && governanceVoteIndex) {
            for (const CTxIn& txin : tx->vin) {
                CGovVoteLockRecord lock;
                if (governanceVoteIndex->GetLockRecord(txin.prevout, lock) &&
                    static_cast<int64_t>(nMemPoolHeight) < static_cast<int64_t>(lock.unlockHeight)) {
                    fRemove = true;
                    break;
                }
            }
        }
        if (!fRemove && it->GetSpendsCoinbaseOrCoinstake()) {
            for (const CTxIn& txin : tx->vin) {
                indexed_transaction_set::const_iterator it2 = mapTx.find(txin.prevout.hash);
                if (it2 != mapTx.end())
                    continue;
                const Coin &coin = pcoins->AccessCoin(txin.prevout);
                if (nCheckFrequency != 0) assert(!coin.IsSpent());
                if (coin.IsSpent() || ((coin.IsCoinBase() || coin.IsCoinStake()) && ((signed long)nMemPoolHeight) - coin.nHeight < (signed long)Params().GetConsensus().nCoinbaseMaturity)) {
                    fRemove = true;
                    break;
                }
            }
        }
        if (fRemove) txToRemove.insert(it);
    }
    // A resurrected shielded experiment or governance lock may already have
    // in-mempool children linked by UpdateTransactionsFromBlock. Evict those
    // descendants while keeping the valid parent itself in the pool.
    for (indexed_transaction_set::const_iterator it = mapTx.begin(); it != mapTx.end(); ++it) {
        const CTransaction& tx = it->GetTx();
        bool fEvictDescendants = false;
#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
        if (pqshielded::IsExperiment(tx)) fEvictDescendants = true;
#endif
        if (!fEvictDescendants) {
            pq::Payload payload;
            if (pq::DecodePayload(tx, payload) && payload.mode == pq::GOVERNANCE_LOCK)
                fEvictDescendants = true;
        }
        if (!fEvictDescendants) continue;
        for (const txiter& child : GetMemPoolChildren(it)) txToRemove.insert(child);
    }
    setEntries setAllRemoves;
    for (txiter it : txToRemove) {
        CalculateDescendants(it, setAllRemoves);
    }
    RemoveStaged(setAllRemoves, false, MemPoolRemovalReason::REORG);
    removeInvalidPQMN(*pcoins, nMemPoolHeight);
    removeInvalidPQGovernance(*pcoins, nMemPoolHeight);
#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
    removeInvalidPQShielded(*pcoins, nMemPoolHeight);
#endif
}

void CTxMemPool::removeWithAnchor(const uint256& invalidRoot)
{

    // If a block is disconnected from the tip, and the root changed,
    // we must invalidate transactions from the mempool which spend
    // from that root -- almost as though they were spending coinbases
    // which are no longer valid to spend due to coinbase maturity.
    LOCK(cs);
    std::list<CTransaction> transactionsToRemove;
    for (indexed_transaction_set::const_iterator it = mapTx.begin(); it != mapTx.end(); it++) {
        const CTransaction& tx = it->GetTx();
        if (!tx.IsShieldedTx()) continue;
        for (const auto& sd : tx.sapData->vShieldedSpend) {
            if (sd.anchor == invalidRoot) {
                transactionsToRemove.emplace_back(tx);
                break;
            }
        }
    }
    for (const CTransaction& tx : transactionsToRemove) {
        removeRecursive(tx);
    }
}

void CTxMemPool::removeConflicts(const CTransaction& tx)
{
    // Remove transactions which depend on inputs of tx, recursively
    std::list<CTransaction> result;
    LOCK(cs);
    for (const CTxIn& txin : tx.vin) {
        auto it = mapNextTx.find(txin.prevout);
        if (it != mapNextTx.end()) {
            const CTransaction& txConflict = *it->second;
            if (txConflict != tx) {
                removeRecursive(txConflict, MemPoolRemovalReason::CONFLICT);
                ClearPrioritisation(txConflict.GetHash());
            }
        }
    }
    // Remove txes with conflicting nullifier
    if (tx.IsShieldedTx()) {
        for (const SpendDescription& sd : tx.sapData->vShieldedSpend) {
            const auto& it = mapSaplingNullifiers.find(sd.nullifier);
            if (it != mapSaplingNullifiers.end()) {
                const CTransaction& txConflict = *it->second;
                if (txConflict != tx) {
                    removeRecursive(txConflict, MemPoolRemovalReason::CONFLICT);
                    ClearPrioritisation(txConflict.GetHash());
                }
            }
        }
    }
}

void CTxMemPool::removeProTxPubKeyConflicts(const CTransaction& tx, const CKeyID& keyId)
{
    if (mapProTxPubKeyIDs.count(keyId)) {
        const uint256& conflictHash = mapProTxPubKeyIDs.at(keyId);
        if (conflictHash != tx.GetHash() && mapTx.count(conflictHash)) {
            removeRecursive(mapTx.find(conflictHash)->GetTx(), MemPoolRemovalReason::CONFLICT);
        }
    }
}

void CTxMemPool::removeProTxPubKeyConflicts(const CTransaction& tx, const CBLSPublicKey& pubKey)
{
    if (mapProTxBlsPubKeyHashes.count(pubKey.GetHash())) {
        const uint256& conflictHash = mapProTxBlsPubKeyHashes.at(pubKey.GetHash());
        if (conflictHash != tx.GetHash() && mapTx.count(conflictHash)) {
            removeRecursive(mapTx.find(conflictHash)->GetTx(), MemPoolRemovalReason::CONFLICT);
        }
    }
}

void CTxMemPool::removeProTxCollateralConflicts(const CTransaction &tx, const COutPoint &collateralOutpoint)
{
    if (mapProTxCollaterals.count(collateralOutpoint)) {
        const uint256& conflictHash = mapProTxCollaterals.at(collateralOutpoint);
        if (conflictHash != tx.GetHash() && mapTx.count(conflictHash)) {
            removeRecursive(mapTx.find(conflictHash)->GetTx(), MemPoolRemovalReason::CONFLICT);
        }
    }
}

void CTxMemPool::removeProTxReferences(const uint256& proTxHash, MemPoolRemovalReason reason)
{
    // Remove TXs that refer to a certain MN
    while (true) {
        auto it = mapProTxRefs.find(proTxHash);
        if (it == mapProTxRefs.end()) {
            break;
        }
        auto conflictIt = mapTx.find(it->second);
        if (conflictIt != mapTx.end()) {
            removeRecursive(conflictIt->GetTx(), reason);
        } else {
            // Should not happen as we track referencing TXs in addUnchecked/removeUnchecked.
            // But lets be on the safe side and not run into an endless loop...
            LogPrint(BCLog::MEMPOOL, "%s: ERROR: found invalid TX ref in mapProTxRefs, proTxHash=%s, txHash=%s\n", __func__, proTxHash.ToString(), it->second.ToString());
            mapProTxRefs.erase(it);
        }
    }
}

void CTxMemPool::removeProTxSpentCollateralConflicts(const CTransaction &tx)
{
    if (!deterministicMNManager) return;
    auto mnList = deterministicMNManager->GetListAtChainTip();
    for (const auto& in : tx.vin) {
        auto collateralIt = mapProTxCollaterals.find(in.prevout);
        if (collateralIt != mapProTxCollaterals.end()) {
            // These are not yet mined ProRegTxs
            removeProTxReferences(collateralIt->second, MemPoolRemovalReason::CONFLICT);
        }
        auto dmn = mnList.GetMNByCollateral(in.prevout);
        if (dmn) {
            // These are updates referring to a mined ProRegTx
            removeProTxReferences(dmn->proTxHash, MemPoolRemovalReason::CONFLICT);
        }
    }
}

void CTxMemPool::removeProTxConflicts(const CTransaction &tx)
{
#ifndef OLC_PQ_DAEMON
    removeProTxSpentCollateralConflicts(tx);

    if (!tx.IsSpecialTx()) return;

    const uint256& txid = tx.GetHash();
    switch(tx.nType) {
        case CTransaction::TxType::PROREG: {
            ProRegPL pl;
            if (!GetTxPayload(tx, pl)) {
                LogPrint(BCLog::MEMPOOL, "%s: ERROR: Invalid transaction payload, tx: %s\n", __func__, tx.ToString());
                return;
            }
            if (mapProTxAddresses.count(pl.addr)) {
                const uint256& conflictHash = mapProTxAddresses.at(pl.addr);
                if (conflictHash != txid && mapTx.count(conflictHash)) {
                    removeRecursive(mapTx.find(conflictHash)->GetTx(), MemPoolRemovalReason::CONFLICT);
                }
            }
            removeProTxPubKeyConflicts(tx, pl.keyIDOwner);
            removeProTxPubKeyConflicts(tx, pl.pubKeyOperator);
            if (!pl.collateralOutpoint.hash.IsNull()) {
                removeProTxCollateralConflicts(tx, pl.collateralOutpoint);
            }
            break;
        }

        case CTransaction::TxType::PROUPSERV: {
            ProUpServPL pl;
            if (!GetTxPayload(tx, pl)) {
                LogPrint(BCLog::MEMPOOL, "%s: ERROR: Invalid transaction payload, tx: %s\n", __func__, tx.ToString());
                return;
            }
            if (mapProTxAddresses.count(pl.addr)) {
                const uint256& conflictHash = mapProTxAddresses.at(pl.addr);
                if (conflictHash != txid && mapTx.count(conflictHash)) {
                    removeRecursive(mapTx.find(conflictHash)->GetTx(), MemPoolRemovalReason::CONFLICT);
                }
            }
            break;
        }

        case CTransaction::TxType::PROUPREG: {
            ProUpRegPL pl;
            if (!GetTxPayload(tx, pl)) {
                LogPrint(BCLog::MEMPOOL, "%s: ERROR: Invalid transaction payload, tx: %s\n", __func__, tx.ToString());
                return;
            }
            removeProTxPubKeyConflicts(tx, pl.pubKeyOperator);
            break;
        }

    }
#endif
}

/**
 * Called when a block is connected. Removes from mempool and updates the miner fee estimator.
 */
void CTxMemPool::removeForBlock(const std::vector<CTransactionRef>& vtx, unsigned int nBlockHeight)
{
    LOCK(cs);
    std::vector<const CTxMemPoolEntry*> entries;
    for (const auto& tx : vtx) {
        uint256 hash = tx->GetHash();
        indexed_transaction_set::iterator i = mapTx.find(hash);
        if (i != mapTx.end())
            entries.push_back(&*i);
    }
    // Before the txs in the new block have been removed from the mempool, update policy estimates
    minerPolicyEstimator->processBlock(nBlockHeight, entries);
    for (const auto& tx : vtx) {
        txiter it = mapTx.find(tx->GetHash());
        if (it != mapTx.end()) {
            setEntries stage;
            stage.insert(it);
            RemoveStaged(stage, true, MemPoolRemovalReason::BLOCK);
        }
        removeConflicts(*tx);
        ClearPrioritisation(tx->GetHash());
    }
    lastRollingFeeUpdate = GetTime();
    blockSinceLastRollingFeeBump = true;
    if (!mapPQMN.empty()) removeInvalidPQMN(*pcoinsTip, nBlockHeight + 1);
    if (!mapPQGov.empty()) removeInvalidPQGovernance(*pcoinsTip, nBlockHeight + 1);
#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
    removeInvalidPQShielded(*pcoinsTip, nBlockHeight + 1);
#endif
}


std::unique_ptr<CTxMemPoolEntry> CTxMemPool::GetEntry(const uint256& hash) const
{
    LOCK(cs);
    const auto it = mapTx.find(hash);
    if (it == mapTx.end()) return nullptr;
    return std::make_unique<CTxMemPoolEntry>(*it);
}

bool CTxMemPool::ReplacementFits(const CTransactionRef& victim, const CTxMemPoolEntry& entry, size_t limit) const
{
    LOCK(cs);
    const auto it = mapTx.find(victim->GetHash());
    if (it == mapTx.end()) return false;
    const size_t victimUsage = it->DynamicMemoryUsage();
    const size_t entryUsage = entry.DynamicMemoryUsage();
    const size_t current = DynamicMemoryUsage();
    size_t after;
    if (current >= victimUsage) {
        after = current - victimUsage;
        if (entryUsage > limit || after > limit - entryUsage) return false;
        after += entryUsage;
    } else {
        if (current > limit || entryUsage > limit - current) return false;
        after = current + entryUsage;
    }
    // mapNextTx grows with additional transparent inputs. Keep a conservative
    // per-input allowance so a replacement never needs the trim fallback.
    const size_t oldInputs = it->GetTx().vin.size();
    const size_t newInputs = entry.GetTx().vin.size();
    const size_t extraInputs = newInputs > oldInputs ? newInputs - oldInputs : 0;
    if (extraInputs > limit / 128) return false;
    return after <= limit - extraInputs * 128;
}

#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
bool CTxMemPool::CheckPQShielded(const CTransaction& tx, const CCoinsViewCache& coins,
                               int height, std::string& reason, CTransactionRef* replacement) const try
{
    LOCK(cs);
    if (replacement) replacement->reset();
    if (!pqshielded::IsExperiment(tx)) return true;
    if (!pqshielded::Active(Params(), height, ParentMedianTime(chainActive.Tip()))) { reason = "bad-shielded-experiment-not-active"; return false; }
    if (!HasNoInputsOf(tx)) { reason = "shielded-experiment-unconfirmed-funding"; return false; }
    std::vector<CTxOut> prevouts;
    if (!pqshielded::FundingCoins(coins, tx, Params(), height, prevouts, reason)) return false;
    if (pqshielded::Active(Params(), height - 1, PreviousMedianTime(chainActive.Tip()))) pqshielded::RequirePool(coins);
    pqshielded::Payload payload;
    pqshielded::RecordChanges changes;
    if (!pqshielded::DecodePayload(tx, payload)) { reason = "bad-shielded-experiment-carrier"; return false; }
    if (!pqshielded::PreparePoolTransition(coins, payload.statement, changes, reason)) return false;
    pqshielded::PublicStatement candidate;
    if (!pqshielded::DecodePublicStatement(payload.statement, candidate)) return false;
    auto overlaps = [](const auto& a, const auto& b) {
        return std::any_of(a.begin(), a.end(), [&](const auto& item) {
            return std::find(b.begin(), b.end(), item) != b.end();
        });
    };
    // Reserve a small bounded share of the operator's mempool for proofs.
    // The default 300 MB budget admits eight. Never evict descendants, a
    // transparent spend, or several transactions to fit a single proof.
    const size_t slots = std::clamp<int64_t>(gArgs.GetArg("-maxmempool", DEFAULT_MAX_MEMPOOL_SIZE) / 36, 1, 32);
    const bool full = pqShieldedPending.size() >= slots && !pqShieldedPending.count(tx.GetHash());
    const auto size = tx.GetTotalSize();
    const auto increment = std::max<CAmount>(1, RelayFloor(tx, size));
    // Compare rates without multiplying a full monetary amount by a size.
    const auto higherRate = [](CAmount a, int64_t n, CAmount b, int64_t m) {
        return a / n != b / m ? a / n > b / m : (a % n) * m > (b % m) * n;
    };
    const size_t maxMempoolSize = std::max<int64_t>(0, gArgs.GetArg("-maxmempool", DEFAULT_MAX_MEMPOOL_SIZE) * 1000000);
    const CAmount dynamicMinFee = GetMinFee(maxMempoolSize).GetFee(size);
    const auto beats = [&](const txiter& it) {
        return candidate.fee - it->GetFee() >= increment &&
               higherRate(candidate.fee, size, it->GetFee(), it->GetTxSize()) &&
               candidate.fee >= dynamicMinFee;
    };
    auto conflictVictim = mapTx.end();
    auto eligibleCheapest = mapTx.end();
    for (const auto& id : pqShieldedPending) {
        if (id == tx.GetHash()) continue;
        const auto it = mapTx.find(id);
        pqshielded::PublicStatement other;
        if (it == mapTx.end() || !pqshielded::DecodePayload(it->GetTx(), payload) ||
            !pqshielded::DecodePublicStatement(payload.statement, other)) {
            reason = "shielded-experiment-mempool-conflict";
            return false;
        }
        const bool sameFunding = std::any_of(tx.vin.begin(), tx.vin.end(), [&](const CTxIn& in) {
            const auto spent = mapNextTx.find(in.prevout);
            return spent != mapNextTx.end() && spent->second->GetHash() == id;
        });
        if (sameFunding || overlaps(candidate.nullifiers, other.nullifiers) ||
            overlaps(candidate.commitments, other.commitments)) {
            if (conflictVictim != mapTx.end() || it->GetCountWithDescendants() != 1) {
                reason = "shielded-experiment-mempool-conflict";
                return false;
            }
            conflictVictim = it;
        }
        if (it->GetCountWithDescendants() == 1 && beats(it) &&
            (eligibleCheapest == mapTx.end() || it->GetFee() < eligibleCheapest->GetFee() ||
             (it->GetFee() == eligibleCheapest->GetFee() && it->GetTxSize() > eligibleCheapest->GetTxSize()))) {
            eligibleCheapest = it;
        }
    }
    txiter victim;
    if (conflictVictim != mapTx.end()) {
        if (!beats(conflictVictim)) {
            reason = "shielded-experiment-mempool-conflict";
            return false;
        }
        victim = conflictVictim;
    } else if (full) {
        if (eligibleCheapest == mapTx.end()) {
            reason = "shielded-experiment-mempool-full";
            return false;
        }
        victim = eligibleCheapest;
    } else {
        return true;
    }
    if (replacement) *replacement = victim->GetSharedTx();
    return true;
} catch (const std::exception& e) {
    LogPrintf("Cannot read shielded chainstate: %s\n", e.what());
    reason = "shielded-chainstate-error";
    return false;
}

std::vector<CTransactionRef> CTxMemPool::GetPQShieldedPending() const
{
    LOCK(cs);
    std::vector<CTransactionRef> pending;
    for (const auto& id : pqShieldedPending) pending.push_back(get(id));
    return pending;
}
void CTxMemPool::removeInvalidPQShielded(const CCoinsViewCache& coins, int height)
{
    LOCK(cs);
    for (const auto& tx : GetPQShieldedPending()) {
        std::string reason;
        if (!CheckPQShielded(*tx, coins, height, reason)) removeRecursive(*tx, MemPoolRemovalReason::REORG);
    }
}
#endif

void CTxMemPool::_clear()
{
    mapLinks.clear();
    mapTx.clear();
    mapNextTx.clear();
    mapProTxAddresses.clear();
    mapProTxPubKeyIDs.clear();
    mapPQMN.clear();
    mapPQMNCollateral.clear();
    mapPQGov.clear();
    mapPQProposals.clear();
    mapPQCasts.clear();
#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
    pqShieldedPending.clear();
#endif
    totalTxSize = 0;
    cachedInnerUsage = 0;
    lastRollingFeeUpdate = GetTime();
    blockSinceLastRollingFeeBump = false;
    rollingMinimumFeeRate = 0;
    ++nTransactionsUpdated;
}

void CTxMemPool::clear()
{
    LOCK(cs);
    _clear();
}

void CTxMemPool::check(const CCoinsViewCache* pcoins) const
{
    if (nCheckFrequency == 0)
        return;

    if (GetRand(std::numeric_limits<uint32_t>::max()) >= nCheckFrequency)
        return;

    LogPrint(BCLog::MEMPOOL, "Checking mempool with %u transactions and %u inputs\n", (unsigned int)mapTx.size(), (unsigned int)mapNextTx.size());

    uint64_t checkTotal = 0;
    uint64_t innerUsage = 0;

    CCoinsViewCache mempoolDuplicate(const_cast<CCoinsViewCache*>(pcoins));

    LOCK(cs);
    std::list<const CTxMemPoolEntry*> waitingOnDependants;
    for (indexed_transaction_set::const_iterator it = mapTx.begin(); it != mapTx.end(); it++) {
        unsigned int i = 0;
        checkTotal += it->GetTxSize();
        innerUsage += it->DynamicMemoryUsage();
        const CTransaction& tx = it->GetTx();
        txlinksMap::const_iterator linksiter = mapLinks.find(it);
        assert(linksiter != mapLinks.end());
        const TxLinks &links = linksiter->second;
        innerUsage += memusage::DynamicUsage(links.parents) + memusage::DynamicUsage(links.children);
        bool fDependsWait = false;
        setEntries setParentCheck;
        int64_t parentSizes = 0;
        unsigned int parentSigOpCount = 0;
        for (const CTxIn& txin : tx.vin) {
            // Check that every mempool transaction's inputs refer to available coins, or other mempool tx's.
            indexed_transaction_set::const_iterator it2 = mapTx.find(txin.prevout.hash);
            if (it2 != mapTx.end()) {
                const CTransaction& tx2 = it2->GetTx();
                assert(tx2.vout.size() > txin.prevout.n && !tx2.vout[txin.prevout.n].IsNull());
                fDependsWait = true;
                if (setParentCheck.insert(it2).second) {
                    parentSizes += it2->GetTxSize();
                    parentSigOpCount += it2->GetSigOpCount();
                }
            } else {
                assert(pcoins->HaveCoin(txin.prevout));
            }
            // Check whether its inputs are marked in mapNextTx.
            auto it3 = mapNextTx.find(txin.prevout);
            assert(it3 != mapNextTx.end());
            assert(it3->first == &txin.prevout);
            assert(*it3->second == tx);
            i++;
        }
        // sapling txes
        if (tx.IsShieldedTx()) {
            for (const SpendDescription& sd : tx.sapData->vShieldedSpend) {
                SaplingMerkleTree tree;
                assert(pcoins->GetSaplingAnchorAt(sd.anchor, tree));
                assert(!pcoins->GetNullifier(sd.nullifier));
            }
        }
        assert(setParentCheck == GetMemPoolParents(it));
        // Verify ancestor state is correct.
        setEntries setAncestors;
        uint64_t nNoLimit = std::numeric_limits<uint64_t>::max();
        std::string dummy;
        CalculateMemPoolAncestors(*it, setAncestors, nNoLimit, nNoLimit, nNoLimit, nNoLimit, dummy);
        uint64_t nCountCheck = setAncestors.size() + 1;
        uint64_t nSizeCheck = it->GetTxSize();
        CAmount nFeesCheck = it->GetModifiedFee();
        unsigned int nSigOpCheck = it->GetSigOpCount();

        for (const txiter& ancestorIt : setAncestors) {
            nSizeCheck += ancestorIt->GetTxSize();
            nFeesCheck += ancestorIt->GetModifiedFee();
            nSigOpCheck += ancestorIt->GetSigOpCount();
        }

        assert(it->GetCountWithAncestors() == nCountCheck);
        assert(it->GetSizeWithAncestors() == nSizeCheck);
        assert(it->GetSigOpCountWithAncestors() == nSigOpCheck);
        assert(it->GetModFeesWithAncestors() == nFeesCheck);

        // Check children against mapNextTx
        CTxMemPool::setEntries setChildrenCheck;
        auto iter = mapNextTx.lower_bound(COutPoint(it->GetTx().GetHash(), 0));
        int64_t childSizes = 0;
        for (; iter != mapNextTx.end() && iter->first->hash == tx.GetHash(); ++iter) {
            txiter childit = mapTx.find(iter->second->GetHash());
            assert(childit != mapTx.end()); // mapNextTx points to in-mempool transactions
            if (setChildrenCheck.insert(childit).second) {
                childSizes += childit->GetTxSize();
            }
        }
        assert(setChildrenCheck == GetMemPoolChildren(it));
        // Also check to make sure size is greater than sum with immediate children.
        // just a sanity check, not definitive that this calc is correct...
        assert(it->GetSizeWithDescendants() >= (uint64_t)(childSizes + it->GetTxSize()));


        if (fDependsWait)
            waitingOnDependants.push_back(&(*it));
        else {
            CValidationState state;
            PrecomputedTransactionData precomTxData(tx);
            assert(CheckInputs(tx, state, mempoolDuplicate, false, 0, false, precomTxData, nullptr));
            UpdateCoins(tx, mempoolDuplicate, MEMPOOL_HEIGHT);
        }
    }

    unsigned int stepsSinceLastRemove = 0;
    while (!waitingOnDependants.empty()) {
        const CTxMemPoolEntry* entry = waitingOnDependants.front();
        waitingOnDependants.pop_front();
        CValidationState state;
        if (!mempoolDuplicate.HaveInputs(entry->GetTx())) {
            waitingOnDependants.push_back(entry);
            stepsSinceLastRemove++;
            assert(stepsSinceLastRemove < waitingOnDependants.size());
        } else {
            PrecomputedTransactionData precomTxData(entry->GetTx());
            assert(CheckInputs(entry->GetTx(), state, mempoolDuplicate, false, 0, false, precomTxData, nullptr));
            UpdateCoins(entry->GetTx(), mempoolDuplicate, MEMPOOL_HEIGHT);
            stepsSinceLastRemove = 0;
        }
    }
    for (auto it = mapNextTx.cbegin(); it != mapNextTx.cend(); it++) {
        const uint256& hash = it->second->GetHash();
        indexed_transaction_set::const_iterator it2 = mapTx.find(hash);
        const CTransactionRef& tx = it2->GetSharedTx();
        assert(it2 != mapTx.end());
        assert(tx == it->second);
    }

    // Consistency check for sapling nullifiers
    checkNullifiers();

    assert(totalTxSize == checkTotal);
    assert(innerUsage == cachedInnerUsage);
}

void CTxMemPool::checkNullifiers() const
{
    for (const auto& it : mapSaplingNullifiers) {
        const uint256& hash = it.second->GetHash();
        const auto& findTx = mapTx.find(hash);
        assert(findTx != mapTx.end());
        const CTransactionRef& tx = findTx->GetSharedTx();
        assert(*tx == *it.second);
    }
}

bool CTxMemPool::CompareDepthAndScore(const uint256& hasha, const uint256& hashb)
{
    LOCK(cs);
    indexed_transaction_set::const_iterator i = mapTx.find(hasha);
    if (i == mapTx.end()) return false;
    indexed_transaction_set::const_iterator j = mapTx.find(hashb);
    if (j == mapTx.end()) return true;
    uint64_t counta = i->GetCountWithAncestors();
    uint64_t countb = j->GetCountWithAncestors();
    if (counta == countb) {
        return CompareTxMemPoolEntryByScore()(*i, *j);
    }
    return counta < countb;
}

namespace {
    class DepthAndScoreComparator
    {
    public:
        bool operator()(const CTxMemPool::indexed_transaction_set::const_iterator& a, const CTxMemPool::indexed_transaction_set::const_iterator& b) const
        {
            uint64_t counta = a->GetCountWithAncestors();
            uint64_t countb = b->GetCountWithAncestors();
            if (counta == countb) {
                return CompareTxMemPoolEntryByScore()(*a, *b);
            }
            return counta < countb;
        }
    };
}

std::vector<CTxMemPool::indexed_transaction_set::const_iterator> CTxMemPool::GetSortedDepthAndScore() const
{
    std::vector<indexed_transaction_set::const_iterator> iters;
    AssertLockHeld(cs);

    iters.reserve(mapTx.size());

    for (indexed_transaction_set::iterator mi = mapTx.begin(); mi != mapTx.end(); ++mi) {
        iters.push_back(mi);
    }
    std::sort(iters.begin(), iters.end(), DepthAndScoreComparator());
    return iters;
}

void CTxMemPool::queryHashes(std::vector<uint256>& vtxid)
{
    LOCK(cs);
    auto iters = GetSortedDepthAndScore();

    vtxid.clear();
    vtxid.reserve(mapTx.size());

    for (auto it : iters) {
        vtxid.emplace_back(it->GetTx().GetHash());
    }
}

static TxMempoolInfo GetInfo(CTxMemPool::indexed_transaction_set::const_iterator it) {
    return TxMempoolInfo{it->GetSharedTx(), it->GetTime(), CFeeRate(it->GetFee(), it->GetTxSize()), it->GetModifiedFee() - it->GetFee()};
}

std::vector<TxMempoolInfo> CTxMemPool::infoAll() const
{
    LOCK(cs);
    auto iters = GetSortedDepthAndScore();

    std::vector<TxMempoolInfo> ret;
    ret.reserve(mapTx.size());
    for (auto it : iters) {
        ret.emplace_back(GetInfo(it));
    }

    return ret;
}

void CTxMemPool::getTransactions(std::set<uint256>& setTxid)
{
    setTxid.clear();

    LOCK(cs);
    for (indexed_transaction_set::iterator mi = mapTx.begin(); mi != mapTx.end(); ++mi)
        setTxid.insert(mi->GetTx().GetHash());
}

std::shared_ptr<const CTransaction> CTxMemPool::get(const uint256& hash) const
{
    LOCK(cs);
    indexed_transaction_set::const_iterator i = mapTx.find(hash);
    if (i == mapTx.end())
        return nullptr;
    return i->GetSharedTx();
}

TxMempoolInfo CTxMemPool::info(const uint256& hash) const
{
    LOCK(cs);
    indexed_transaction_set::const_iterator i = mapTx.find(hash);
    if (i == mapTx.end())
        return TxMempoolInfo();
    return GetInfo(i);
}

bool CTxMemPool::existsProviderTxConflict(const CTransaction &tx) const
{
#ifndef OLC_PQ_DAEMON
    if (!tx.IsSpecialTx()) return false;

    LOCK(cs);

    switch(tx.nType) {
        case CTransaction::TxType::PROREG: {
            ProRegPL pl;
            if (!GetTxPayload(tx, pl)) {
                LogPrint(BCLog::MEMPOOL, "%s: ERROR: Invalid transaction payload, tx: %s\n", __func__, tx.ToString());
                return true; // i.e. can't decode payload == conflict
            }
            if (mapProTxAddresses.count(pl.addr) || mapProTxPubKeyIDs.count(pl.keyIDOwner) ||
                    mapProTxBlsPubKeyHashes.count(pl.pubKeyOperator.GetHash())) {
                return true;
            }
            if (!pl.collateralOutpoint.hash.IsNull()) {
                if (mapProTxCollaterals.count(pl.collateralOutpoint)) {
                    // there is another ProRegTx that refers to the same collateral
                    return true;
                }
                if (mapNextTx.count(pl.collateralOutpoint)) {
                    // there is another tx that spends the collateral
                    return true;
                }
            }
            return false;
        }

        case CTransaction::TxType::PROUPSERV: {
            ProUpServPL pl;
            if (!GetTxPayload(tx, pl)) {
                LogPrint(BCLog::MEMPOOL, "%s: ERROR: Invalid transaction payload, tx: %s\n", __func__, tx.ToString());
                return true; // i.e. can't decode payload == conflict
            }
            auto it = mapProTxAddresses.find(pl.addr);
            return it != mapProTxAddresses.end() && it->second != pl.proTxHash;
        }

        case CTransaction::TxType::PROUPREG: {
            ProUpRegPL pl;
            if (!GetTxPayload(tx, pl)) {
                LogPrint(BCLog::MEMPOOL, "%s: ERROR: Invalid transaction payload, tx: %s\n", __func__, tx.ToString());
                return true; // i.e. can't decode payload == conflict
            }
            auto it = mapProTxBlsPubKeyHashes.find(pl.pubKeyOperator.GetHash());
            return it != mapProTxBlsPubKeyHashes.end() && it->second != pl.proTxHash;
        }

    }
#endif
    return false;
}

CFeeRate CTxMemPool::estimateFee(int nBlocks) const
{
    LOCK(cs);
    return minerPolicyEstimator->estimateFee(nBlocks);
}

CFeeRate CTxMemPool::estimateSmartFee(int nBlocks, int *answerFoundAtBlocks) const
{
    LOCK(cs);
    return minerPolicyEstimator->estimateSmartFee(nBlocks, answerFoundAtBlocks, *this);
}

bool CTxMemPool::WriteFeeEstimates(CAutoFile& fileout) const
{
    try {
        LOCK(cs);
        fileout << FEE_ESTIMATES_VERSION;
        fileout << CLIENT_VERSION;  // version that wrote the file
        minerPolicyEstimator->Write(fileout);
    } catch (const std::exception&) {
        LogPrintf("CTxMemPool::WriteFeeEstimates() : unable to write policy estimator data (non-fatal)\n");
        return false;
    }
    return true;
}

bool CTxMemPool::ReadFeeEstimates(CAutoFile& filein)
{
    try {
        int nVersionRequired, nVersionThatWrote;
        filein >> nVersionRequired >> nVersionThatWrote;
        if (nVersionRequired > FEE_ESTIMATES_VERSION)
            return error("CTxMemPool::ReadFeeEstimates() : up-version (%d) fee estimate file\n", nVersionRequired);

        LOCK(cs);
        // OLC 1.x already writes the fee-only format. An older required
        // version can still describe a legacy file with priority statistics.
        minerPolicyEstimator->Read(filein, std::max(nVersionRequired, nVersionThatWrote));
    } catch (const std::exception&) {
        LogPrintf("CTxMemPool::ReadFeeEstimates() : unable to read policy estimator data (non-fatal)\n");
        return false;
    }
    return true;
}

void CTxMemPool::PrioritiseTransaction(const uint256& hash, const CAmount& nFeeDelta)
{
    {
        LOCK(cs);
        CAmount &delta = mapDeltas[hash];
        delta += nFeeDelta;
        txiter it = mapTx.find(hash);
        if (it != mapTx.end()) {
            mapTx.modify(it, update_fee_delta(delta));
            // Now update all ancestors' modified fees with descendants
            setEntries setAncestors;
            uint64_t nNoLimit = std::numeric_limits<uint64_t>::max();
            std::string dummy;
            CalculateMemPoolAncestors(*it, setAncestors, nNoLimit, nNoLimit, nNoLimit, nNoLimit, dummy, false);
            for (const txiter& ancestorIt : setAncestors) {
                mapTx.modify(ancestorIt, update_descendant_state(0, nFeeDelta, 0));
            }
        }
    }
    LogPrintf("PrioritiseTransaction: %s feerate += %s\n", hash.ToString(), FormatMoney(nFeeDelta));
}

void CTxMemPool::ApplyDelta(const uint256& hash, CAmount& nFeeDelta) const
{
    LOCK(cs);
    std::map<uint256, CAmount>::const_iterator pos = mapDeltas.find(hash);
    if (pos == mapDeltas.end())
        return;
    const CAmount &delta = pos->second;
    nFeeDelta += delta;
}

void CTxMemPool::ClearPrioritisation(const uint256 hash)
{
    LOCK(cs);
    mapDeltas.erase(hash);
}

bool CTxMemPool::nullifierExists(const uint256& nullifier) const
{
    LOCK(cs);
    return mapSaplingNullifiers.count(nullifier);
}

bool CTxMemPool::HasNoInputsOf(const CTransaction &tx) const
{
    for (unsigned int i = 0; i < tx.vin.size(); i++)
        if (exists(tx.vin[i].prevout.hash))
            return false;
    return true;
}


CCoinsViewMemPool::CCoinsViewMemPool(CCoinsView* baseIn, CTxMemPool& mempoolIn) : CCoinsViewBacked(baseIn), mempool(mempoolIn) {}

bool CCoinsViewMemPool::GetCoin(const COutPoint& outpoint, Coin& coin) const
{
    // If an entry in the mempool exists, always return that one, as it's guaranteed to never
    // conflict with the underlying cache, and it cannot have pruned entries (as it contains full)
    // transactions. First checking the underlying cache risks returning a pruned entry instead.
    CTransactionRef ptx = mempool.get(outpoint.hash);
    if (ptx) {
        if (outpoint.n < ptx->vout.size()) {
            coin = Coin(ptx->vout[outpoint.n], MEMPOOL_HEIGHT, false, false);
            return true;
        } else {
            return false;
        }
    }
    return (base->GetCoin(outpoint, coin) && !coin.IsSpent());
}

bool CCoinsViewMemPool::HaveCoin(const COutPoint& outpoint) const
{
    return mempool.exists(outpoint) || base->HaveCoin(outpoint);
}

bool CCoinsViewMemPool::GetNullifier(const uint256& nullifier) const
{
    return mempool.nullifierExists(nullifier) || base->GetNullifier(nullifier);
}

size_t CTxMemPool::DynamicMemoryUsage() const
{
    LOCK(cs);
    // Estimate the overhead of mapTx to be 15 pointers + an allocation, as no exact formula for
    // boost::multi_index_contained is implemented.
    return memusage::MallocUsage(sizeof(CTxMemPoolEntry) + 15 * sizeof(void*)) * mapTx.size() +
            memusage::DynamicUsage(mapNextTx) +
            memusage::DynamicUsage(mapDeltas) +
            memusage::DynamicUsage(mapLinks) +
            memusage::DynamicUsage(mapPQMN) + memusage::DynamicUsage(mapPQMNCollateral) +
            memusage::DynamicUsage(mapPQGov) + memusage::DynamicUsage(mapPQProposals) +
            memusage::DynamicUsage(mapPQCasts) +
            cachedInnerUsage +
            memusage::DynamicUsage(mapSaplingNullifiers);
}

void CTxMemPool::ExpandForGovernanceRemoval(const std::set<uint256>& extraRemoved, setEntries& stage)
{
    AssertLockHeld(cs);
    if (mapPQGov.empty()) return;
    // A pending governance vote cast references its lock transaction by hash
    // in the payload, without necessarily spending it. Remove dependent casts
    // and their descendants whenever a lock leaves the mempool for a non-block
    // reason (conflict, expiry, size eviction or reorg), even when the lock was
    // absent from the pool after a failed reorg resurrection. Block inclusion
    // is checked separately because a mined lock becomes a persistent record.
    bool changed = true;
    while (changed) {
        changed = false;
        std::set<uint256> removed = extraRemoved;
        for (const auto& entry : stage) removed.insert(entry->GetTx().GetHash());
        for (const auto& item : mapPQGov) {
            if (item.second.mode != pq::GOVERNANCE_CAST || item.second.lockRefs.empty()) continue;
            const auto castIt = mapTx.find(item.first);
            if (castIt == mapTx.end() || stage.count(castIt)) continue;
            bool linked = false;
            for (const auto& ref : item.second.lockRefs) {
                if (removed.count(ref.hash)) {
                    linked = true;
                    break;
                }
            }
            if (!linked) continue;
            setEntries descendants;
            CalculateDescendants(castIt, descendants);
            for (const auto& entry : descendants) {
                if (stage.insert(entry).second) changed = true;
            }
        }
    }
}

void CTxMemPool::RemoveStaged(setEntries &stage, bool updateDescendants, MemPoolRemovalReason reason)
{
    AssertLockHeld(cs);
    if (reason != MemPoolRemovalReason::BLOCK)
        ExpandForGovernanceRemoval({}, stage);
    UpdateForRemoveFromMempool(stage, updateDescendants);
    for (const txiter& it : stage) {
        removeUnchecked(it, reason);
    }
}

int CTxMemPool::Expire(int64_t time)
{
    LOCK(cs);
    indexed_transaction_set::index<entry_time>::type::iterator it = mapTx.get<entry_time>().begin();
    setEntries toremove;
    while (it != mapTx.get<entry_time>().end() && it->GetTime() < time) {
        toremove.insert(mapTx.project<0>(it));
        it++;
    }
    setEntries stage;
    for (const txiter& removeit : toremove) {
        CalculateDescendants(removeit, stage);
    }
    RemoveStaged(stage, false, MemPoolRemovalReason::EXPIRY);
    return stage.size();
}

bool CTxMemPool::addUnchecked(const uint256&hash, const CTxMemPoolEntry &entry, bool validFeeEstimate)
{
    LOCK(cs);
    setEntries setAncestors;
    uint64_t nNoLimit = std::numeric_limits<uint64_t>::max();
    std::string dummy;
    CalculateMemPoolAncestors(entry, setAncestors, nNoLimit, nNoLimit, nNoLimit, nNoLimit, dummy);
    return addUnchecked(hash, entry, setAncestors, validFeeEstimate);
}

void CTxMemPool::UpdateChild(txiter entry, txiter child, bool add)
{
    setEntries s;
    if (add && mapLinks[entry].children.insert(child).second) {
        cachedInnerUsage += memusage::IncrementalDynamicUsage(s);
    } else if (!add && mapLinks[entry].children.erase(child)) {
        cachedInnerUsage -= memusage::IncrementalDynamicUsage(s);
    }
}

void CTxMemPool::UpdateParent(txiter entry, txiter parent, bool add)
{
    setEntries s;
    if (add && mapLinks[entry].parents.insert(parent).second) {
        cachedInnerUsage += memusage::IncrementalDynamicUsage(s);
    } else if (!add && mapLinks[entry].parents.erase(parent)) {
        cachedInnerUsage -= memusage::IncrementalDynamicUsage(s);
    }
}

const CTxMemPool::setEntries & CTxMemPool::GetMemPoolParents(txiter entry) const
{
    assert (entry != mapTx.end());
    txlinksMap::const_iterator it = mapLinks.find(entry);
    assert(it != mapLinks.end());
    return it->second.parents;
}

const CTxMemPool::setEntries & CTxMemPool::GetMemPoolChildren(txiter entry) const
{
    assert (entry != mapTx.end());
    txlinksMap::const_iterator it = mapLinks.find(entry);
    assert(it != mapLinks.end());
    return it->second.children;
}

CFeeRate CTxMemPool::GetMinFee(size_t sizelimit) const
{
    LOCK(cs);
    if (!blockSinceLastRollingFeeBump || rollingMinimumFeeRate == 0)
        return CFeeRate(rollingMinimumFeeRate);

    int64_t time = GetTime();
    if (time > lastRollingFeeUpdate + 10) {
        double halflife = ROLLING_FEE_HALFLIFE;
        if (DynamicMemoryUsage() < sizelimit / 4)
            halflife /= 4;
        else if (DynamicMemoryUsage() < sizelimit / 2)
            halflife /= 2;

        rollingMinimumFeeRate = rollingMinimumFeeRate / pow(2.0, (time - lastRollingFeeUpdate) / halflife);
        lastRollingFeeUpdate = time;

        if (rollingMinimumFeeRate < (double)minReasonableRelayFee.GetFeePerK() / 2) {
            rollingMinimumFeeRate = 0;
            return CFeeRate(0);
        }
    }
    return std::max(CFeeRate(rollingMinimumFeeRate), minReasonableRelayFee);
}

void CTxMemPool::trackPackageRemoved(const CFeeRate& rate)
{
    AssertLockHeld(cs);
    if (rate.GetFeePerK() > rollingMinimumFeeRate) {
        rollingMinimumFeeRate = rate.GetFeePerK();
        blockSinceLastRollingFeeBump = false;
    }
}

void CTxMemPool::TrimToSize(size_t sizelimit, std::vector<COutPoint>* pvNoSpendsRemaining)
{
    LOCK(cs);
    unsigned nTxnRemoved = 0;
    CFeeRate maxFeeRateRemoved(0);
    while (DynamicMemoryUsage() > sizelimit) {
        indexed_transaction_set::index<descendant_score>::type::iterator it = mapTx.get<descendant_score>().begin();

        // We set the new mempool min fee to the feerate of the removed set, plus the
        // "minimum reasonable fee rate" (ie some value under which we consider txn
        // to have 0 fee). This way, we don't allow txn to enter mempool with feerate
        // equal to txn which were removed with no block in between.
        CFeeRate removed(it->GetModFeesWithDescendants(), it->GetSizeWithDescendants());
        removed += minReasonableRelayFee;
        trackPackageRemoved(removed);
        maxFeeRateRemoved = std::max(maxFeeRateRemoved, removed);

        setEntries stage;
        CalculateDescendants(mapTx.project<0>(it), stage);
        ExpandForGovernanceRemoval({}, stage);
        nTxnRemoved += stage.size();

        std::vector<CTransaction> txn;
        if (pvNoSpendsRemaining) {
            txn.reserve(stage.size());
            for (txiter it: stage)
                txn.push_back(it->GetTx());
        }
        RemoveStaged(stage, false, MemPoolRemovalReason::SIZELIMIT);
        if (pvNoSpendsRemaining) {
            for (const CTransaction& tx: txn) {
                for (const CTxIn& txin: tx.vin) {
                    if (exists(txin.prevout.hash)) continue;
                    if (!mapNextTx.count(txin.prevout)) {
                        pvNoSpendsRemaining->push_back(txin.prevout);
                    }
                }
            }
        }
    }

    if (maxFeeRateRemoved > CFeeRate(0))
        LogPrint(BCLog::MEMPOOL, "Removed %u txn, rolling minimum fee bumped to %s\n", nTxnRemoved, maxFeeRateRemoved.ToString());
}

bool CTxMemPool::TransactionWithinChainLimit(const uint256& txid, size_t chainLimit) const {
    LOCK(cs);
    auto it = mapTx.find(txid);
    return it == mapTx.end() || (it->GetCountWithAncestors() < chainLimit &&
       it->GetCountWithDescendants() < chainLimit);
}

bool CTxMemPool::IsLoaded() const
{
    LOCK(cs);
    return m_is_loaded;
}

void CTxMemPool::SetIsLoaded(bool loaded)
{
    LOCK(cs);
    m_is_loaded = loaded;
}
