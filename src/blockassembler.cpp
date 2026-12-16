// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-2021 The Bitcoin Core developers
// Copyright (c) 2021 The PIVX Core developers
// Copyright (c) 2026 The OrganicLife Coin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://www.opensource.org/licenses/mit-license.php.

#include "consensus/legacy_commitment.h"
#include "blockassembler.h"

#include "amount.h"
#include "blocksignature.h"
#include "budget/budgetmanager.h"
#include "chain.h"
#include "chainparams.h"
#include "consensus/consensus.h"
#include "consensus/merkle.h"
#include "consensus/tx_verify.h"
#include "consensus/upgrades.h"
#include "evo/governancevotetx.h"
#include "evo/governancevoteindex.h"
#include "evo/specialtx_validation.h"
#include "budget/budgetproposal.h"
#include "consensus/validation.h"
#include "pqfinality.h"
#include "pqanchors.h"
#include "evo/evodb.h"
#include "init.h"
#include "pqservice.h"
#include "pqtransaction.h"
#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
#include <pqshielded.h>
#endif
#include "llmq/quorums_blockprocessor.h"
#include "masternode-payments.h"
#include "policy/policy.h"
#include "pow.h"
#include "pqtransaction.h"
#include "primitives/transaction.h"
#include "spork.h"
#include "timedata.h"
#include "util/system.h"
#include "util/validation.h"
#include "validationinterface.h"

#ifdef ENABLE_WALLET
#include "wallet/wallet.h"
#endif

#include <algorithm>
#include <boost/thread/thread.hpp>

// Unconfirmed transactions in the memory pool often depend on other
// transactions in the memory pool. When we select transactions from the
// pool, we select by highest priority or fee rate, so we might consider
// transactions that depend on transactions that aren't yet in the block.

uint64_t nLastBlockTx = 0;
uint64_t nLastBlockSize = 0;

namespace {
bool DecodePQGovernanceCast(const CTransaction& tx, CGovVoteCastTx& cast)
{
    pq::Payload payload;
    return pq::DecodePayload(tx, payload) && payload.mode == pq::GOVERNANCE_CAST &&
           DecodeGovernanceData(payload, cast);
}
} // namespace

int64_t UpdateTime(CBlockHeader* pblock, const Consensus::Params& consensusParams, const CBlockIndex* pindexPrev)
{
    int64_t nOldTime = pblock->nTime;
    int64_t nNewTime = std::max(pindexPrev->GetMedianTimePast()+1, GetAdjustedTime());

    // Time Protocol V2 requires timestamp to be aligned to time slots (15 seconds)
    const int nHeight = pindexPrev->nHeight + 1;
    if (consensusParams.IsTimeProtocolV2(nHeight)) {
        nNewTime = GetTimeSlot(nNewTime);
        // Ensure we don't create a block with the same timestamp as the parent
        if (nNewTime <= pindexPrev->GetBlockTime()) {
            nNewTime = pindexPrev->GetBlockTime() + consensusParams.nTimeSlotLength;
        }
    }

    if (nOldTime < nNewTime)
        pblock->nTime = nNewTime;

    // Updating time can change work required on testnet:
    if (consensusParams.fPowAllowMinDifficultyBlocks)
        pblock->nBits = GetNextWorkRequired(pindexPrev, pblock);

    return nNewTime - nOldTime;
}

int64_t GetNextPoSBlockTime(const CBlockIndex* pindexPrev, bool fEnforceFutureDrift)
{
    const Consensus::Params& consensus = Params().GetConsensus();
    const int64_t slotLen = consensus.nTimeSlotLength;

    // A valid TimeV2 block must be timestamped strictly after the parent. Prefer
    // the current time slot; if it is not past the parent (the parent was
    // accepted with a near-future timestamp), fall back to the slot right after
    // the parent, preserving the historical UpdateTime behavior.
    int64_t nBlockTime = GetCurrentTimeSlot();
    if (nBlockTime <= pindexPrev->GetBlockTime()) {
        nBlockTime = GetTimeSlot(pindexPrev->GetBlockTime()) + slotLen;
    }

    // Off-regtest the fallback slot may be beyond the future-drift limit (e.g.
    // the strict 14s mainnet drift with a parent timestamped a slot ahead):
    // minting it would fail validation with "time-too-new" and wedge the stake
    // minter, stalling the whole network. Wait for the clock to advance instead.
    // (On regtest future timestamps are allowed and CheckBlockTime is a no-op.)
    if (fEnforceFutureDrift && nBlockTime > pindexPrev->MaxFutureBlockTime())
        return 0;

    return nBlockTime;
}

static CMutableTransaction NewCoinbase(const int nHeight, const CScript* pScriptPubKey = nullptr)
{
    CMutableTransaction txCoinbase;
    txCoinbase.vout.emplace_back();
    txCoinbase.vout[0].SetEmpty();
    if (pScriptPubKey) txCoinbase.vout[0].scriptPubKey = *pScriptPubKey;
    txCoinbase.vin.emplace_back();
    txCoinbase.vin[0].scriptSig = CScript() << nHeight << OP_0;
    return txCoinbase;
}

// Attaches the pending finality commit certificate (finalizing the mirror tip
// + 1) to the coinbase envelope. Best effort: an absent certificate is always
// valid and never required for block validity (finality stalls never gate PoS).
static void AttachFinalityCertificate(CMutableTransaction& txCoinbase)
{
    if (!pq::MasternodesActive(Params(), chainActive.Height() + 1)) return;
    pqquorum::Certificate certificate;
    const bool hasCertificate = pqfinality::Manager::Get().PendingCertificate(certificate);
    std::vector<pqquorum::Certificate> bundle;
    size_t signatures = 0;
    if (hasCertificate) {
        const auto* store = GetPQAnchorStore();
        const bool active = Params().PQHardeningActive(chainActive.Height() + 1);
        do {
            // Reserve room for a second quorum even at the 64-member limit.
            if (active && certificate.signatures.size() > 48) {
                std::vector<pqquorum::Member> committee;
                if (pqanchor::ChainState(*evoDb, Params()).CommitteeAt(certificate.statement.height - 1, committee) &&
                    committee.size() <= 64 && pqquorum::Threshold(committee.size()))
                    certificate.signatures.resize(48);
            }
            if (!bundle.empty() && signatures + certificate.signatures.size() > pqquorum::MAX_BUNDLE_SIGNATURES) break;
            signatures += certificate.signatures.size();
            bundle.push_back(std::move(certificate));
        } while (active && store && bundle.size() < pqquorum::MAX_BUNDLE &&
                 store->ReadCertificate(bundle.back().statement.height + 1, certificate));
    }
    const auto encoded = pqquorum::EncodeBundle(bundle);
    pq::Payload payload;
    if (pqservice::Active(Params(), chainActive.Height() + 1)) {
        payload.mode = pq::SERVICE;
        auto heartbeats = pqservice::Pending(chainActive.Tip());
        uint256 offender;
        auto evidence = pqfinality::Manager::Get().PendingEvidence(offender);
        if (!evidence.empty()) {
            heartbeats.erase(std::remove_if(heartbeats.begin(), heartbeats.end(),
                [&](const auto& hb) { return hb.registration == offender; }), heartbeats.end());
            signatures += 2;
        }
        if (signatures >= 98) heartbeats.clear();
        else if (signatures + heartbeats.size() > 98) heartbeats.resize(98 - signatures);
        payload.data = pqservice::Encode({encoded, std::move(heartbeats), std::move(evidence)});
    } else {
        payload.mode = pq::FINALITY;
        payload.data = encoded;
    }
    if (payload.data.empty()) return;
    txCoinbase.nVersion = 3;
    txCoinbase.sapData = nullopt;
    txCoinbase.nType = CTransaction::PQ;
    txCoinbase.extraPayload = pq::EncodePayload(payload);
}

bool SolveProofOfStake(CBlock* pblock, CBlockIndex* pindexPrev, CWallet* pwallet,
                       std::vector<CStakeableOutput>* availableCoins, bool stopPoSOnNewBlock)
{
#ifdef ENABLE_WALLET
    boost::this_thread::interruption_point();

    assert(pindexPrev);
    UpdateTime(pblock, Params().GetConsensus(), pindexPrev);

    // Never search kernel slots in the future. UpdateTime can bump the block
    // time past the future-drift limit when the parent was accepted with a
    // near-future timestamp; a block minted on such a slot would be rejected
    // with "time-too-new". Wait for the clock to advance instead, so the stake
    // minter cannot wedge permanently and stall the whole network.
    const bool fEnforceFutureDrift = !Params().IsRegTestNet();
    const int64_t nPoSBlockTime = GetNextPoSBlockTime(pindexPrev, fEnforceFutureDrift);
    if (nPoSBlockTime == 0) {
        LogPrint(BCLog::STAKING, "%s: parent block time %d ahead of current slot %d, waiting\n",
                 __func__, pindexPrev->GetBlockTime(), GetCurrentTimeSlot());
        // Signal the miner that the current slot has been considered and is not
        // usable, so the slot-wait logic sleeps until the next slot instead of
        // busy-looping over an unusable block time.
        if (pwallet->pStakerStatus) {
            pwallet->pStakerStatus->SetLastTip(pindexPrev);
            pwallet->pStakerStatus->SetLastTime(GetCurrentTimeSlot());
        }
        return false;
    }
    pblock->nTime = nPoSBlockTime;
    pblock->nBits = GetNextWorkRequired(pindexPrev, pblock);

    // Sync wallet before create coinstake
    pwallet->BlockUntilSyncedToCurrentChain();

    CMutableTransaction txCoinStake;
    int64_t nTxNewTime = pblock->nTime;
    if (!pwallet->CreateCoinStake(pindexPrev,
                                  pblock->nBits,
                                  txCoinStake,
                                  nTxNewTime,
                                  availableCoins,
                                  stopPoSOnNewBlock
                                  )) {
        LogPrint(BCLog::STAKING, "%s : stake not found\n", __func__);
        return false;
    }
    // Stake found

    // Move the winning MN share to coinbase before signing the PQ coinstake.
    CMutableTransaction txCoinbase = NewCoinbase(pindexPrev->nHeight + 1);
    if (!FillPQMasternodePayment(txCoinbase, &txCoinStake, pindexPrev))
        return error("Unable to determine PQ masternode payment");
    AttachFinalityCertificate(txCoinbase);
    CScript governancePayee;
    CAmount governanceAmount{0};
    uint256 governanceProposal;
    if (g_budgetman.GetPQPayment(pindexPrev->nHeight + 1, governancePayee,
                                 governanceAmount, governanceProposal) &&
        governanceAmount <= GetGovernanceCapacity(pindexPrev->nHeight + 1, pindexPrev->nChainMinted,
                                                  GetBlockValue(pindexPrev->nHeight + 1, pindexPrev->nChainMinted))) {
        // Reserve the second PQ payment output for governance on superblocks.
        if (txCoinStake.vout.size() == 3) {
            txCoinStake.vout[1].nValue += txCoinStake.vout[2].nValue;
            txCoinStake.vout.pop_back();
        }
        txCoinStake.vout.emplace_back(governanceAmount, governancePayee);
    }

    // Sign coinstake
    if (!pwallet->SignCoinStake(txCoinStake)) {
        const COutPoint& stakeIn = txCoinStake.vin[0].prevout;
        return error("Unable to sign coinstake with input %s-%d", stakeIn.hash.ToString(), stakeIn.n);
    }

    pblock->vtx.emplace_back(MakeTransactionRef(txCoinbase));
    pblock->vtx.emplace_back(MakeTransactionRef(txCoinStake));
    pblock->nTime = nTxNewTime;
    return true;
#else
    return false;
#endif
}

CMutableTransaction CreateCoinbaseTx(const CScript& scriptPubKeyIn, CBlockIndex* pindexPrev)
{
    assert(pindexPrev);
    const int nHeight = pindexPrev->nHeight + 1;

    // Create coinbase tx
    CMutableTransaction txCoinbase = NewCoinbase(nHeight, &scriptPubKeyIn);

    txCoinbase.vout[0].nValue = GetBlockValue(nHeight, pindexPrev->nChainMinted);
    if (!FillPQMasternodePayment(txCoinbase, nullptr, pindexPrev))
        throw std::runtime_error("Unable to determine PQ masternode payment");
    AttachFinalityCertificate(txCoinbase);
    CScript governancePayee;
    CAmount governanceAmount{0};
    uint256 governanceProposal;
    if (g_budgetman.GetPQPayment(nHeight, governancePayee, governanceAmount, governanceProposal) &&
        governanceAmount <= GetGovernanceCapacity(pindexPrev->nHeight + 1, pindexPrev->nChainMinted,
                                                  GetBlockValue(pindexPrev->nHeight + 1, pindexPrev->nChainMinted)))
        txCoinbase.vout.emplace_back(governanceAmount, governancePayee);

    return txCoinbase;
}

bool CreateCoinbaseTx(CBlock* pblock, const CScript& scriptPubKeyIn, CBlockIndex* pindexPrev)
{
    pblock->vtx.emplace_back(MakeTransactionRef(CreateCoinbaseTx(scriptPubKeyIn, pindexPrev)));
    return true;
}

BlockAssembler::BlockAssembler(const CChainParams& _chainparams, const bool _defaultPrintPriority)
        : chainparams(_chainparams), defaultPrintPriority(_defaultPrintPriority)
{
    // Largest block you're willing to create:
    unsigned int default_max = DEFAULT_BLOCK_MAX_SIZE;
#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
    if (chainparams.SupportsPQ()) default_max = std::max<unsigned int>(default_max, pqshielded::MAX_TX_SIZE + 32768);
#endif
    nBlockMaxSize = gArgs.GetArg("-blockmaxsize", default_max);
    // Limit to between 1K and MAX_BLOCK_SIZE-1K for sanity:
    nBlockMaxSize = std::max((unsigned int)1000, std::min((unsigned int)(MAX_BLOCK_SIZE_CURRENT - 1000), nBlockMaxSize));
}

void BlockAssembler::resetBlock()
{
    inBlock.clear();

    // Reserve space for coinbase tx
    nBlockSize = 1000;
    nBlockSigOps = 100;

    // These counters do not include coinbase tx
    nBlockTx = 0;
    nFees = 0;
}

std::unique_ptr<CBlockTemplate> BlockAssembler::CreateNewBlock(const CScript& scriptPubKeyIn,
                                               CWallet* pwallet,
                                               bool fProofOfStake,
                                               std::vector<CStakeableOutput>* availableCoins,
                                               bool fNoMempoolTx,
                                               bool fTestValidity,
                                               CBlockIndex* prevBlock,
                                               bool stopPoSOnNewBlock,
                                               bool fIncludeQfc,
                                               const CTransactionRef& externalCoinstake,
                                               uint32_t externalStakeTime)
{
    if (GetTime() < chainparams.GetConsensus().nLaunchTime) return nullptr;
    resetBlock();

    pblocktemplate.reset(new CBlockTemplate());

    if(!pblocktemplate) return nullptr;
    pblock = &pblocktemplate->block; // pointer for convenience
    m_prev = nullptr;

    pblocktemplate->vTxFees.push_back(-1); // updated at end
    pblocktemplate->vTxSigOps.push_back(-1); // updated at end

    CBlockIndex* pindexPrev = prevBlock ? prevBlock : WITH_LOCK(cs_main, return chainActive.Tip());
    assert(pindexPrev);
    nHeight = pindexPrev->nHeight + 1;

    m_prev = pindexPrev;
    pblock->nVersion = ComputeBlockVersion(chainparams.GetConsensus(), nHeight);
    // -regtest only: allow overriding block.nVersion with
    // -blockversion=N to test forking scenarios
    if (Params().IsRegTestNet()) {
        pblock->nVersion = gArgs.GetArg("-blockversion", pblock->nVersion);
    }

    // Depending on the tip height, try to find a coinstake who solves the block or create a coinbase tx.
    if (externalCoinstake) {
        // Only the bounded external-staking RPC may request an unsigned block.
        // Submission still passes normal consensus and signature validation.
        if (!Params().IsTestChain() || !fProofOfStake || pwallet || fTestValidity || externalStakeTime == 0)
            throw std::runtime_error("Invalid external coinstake request");
        CMutableTransaction coinstake(*externalCoinstake);
        CMutableTransaction coinbase = NewCoinbase(nHeight);
        if (!FillPQMasternodePayment(coinbase, &coinstake, pindexPrev))
            throw std::runtime_error("Unable to determine PQ masternode payment");
        AttachFinalityCertificate(coinbase);
        CScript payee;
        CAmount amount{0};
        uint256 proposal;
        if (g_budgetman.GetPQPayment(nHeight, payee, amount, proposal) &&
            amount <= GetGovernanceCapacity(nHeight, pindexPrev->nChainMinted, GetBlockValue(nHeight, pindexPrev->nChainMinted)))
            coinstake.vout.emplace_back(amount, payee);
        pblock->vtx.emplace_back(MakeTransactionRef(coinbase));
        pblock->vtx.emplace_back(MakeTransactionRef(coinstake));
        pblock->nTime = externalStakeTime;
    } else if (!(fProofOfStake ? SolveProofOfStake(pblock, pindexPrev, pwallet, availableCoins, stopPoSOnNewBlock)
                        : CreateCoinbaseTx(pblock, scriptPubKeyIn, pindexPrev))) {
        return nullptr;
    }

    // Account for the actual coinbase metadata before selecting mempool packages.
    if (pq::PaymentsActive(chainparams, nHeight)) {
        for (const auto& tx : pblock->vtx) {
            nBlockSize += tx->GetTotalSize();
            nBlockSigOps += GetLegacySigOpCount(*tx);
            if (chainparams.PQHardeningActive(nHeight)) nBlockSigOps += pq::AdditionalSigOpCost(*tx);
        }
    }

    // Legacy LLMQ commitments are not valid transactions under PQ-only rules.
    const Consensus::Params& consensus = Params().GetConsensus();
#ifndef OLC_PQ_DAEMON
    if (!pq::PaymentsActive(chainparams, nHeight) &&
        consensus.NetworkUpgradeActive(nHeight, Consensus::UPGRADE_V6_0) &&
        fIncludeQfc && llmq::quorumBlockProcessor) {
        LOCK(cs_main);
        for (const auto& p : Params().GetConsensus().llmqs) {
            CTransactionRef qcTx;
            if (llmq::quorumBlockProcessor->GetMinableCommitmentTx(p.first, nHeight, qcTx)) {
                pblock->vtx.emplace_back(qcTx);
                pblocktemplate->vTxFees.emplace_back(0);
                pblocktemplate->vTxSigOps.emplace_back(0);
                nBlockSize += qcTx->GetTotalSize();
                ++nBlockTx;
            }
        }
    }
#endif

    if (!fNoMempoolTx) {
        // Add transactions from mempool
        LOCK2(cs_main,mempool.cs);
        addPackageTxs();
    }

    if (!fProofOfStake) {
        // Coinbase can get the fees.
        CMutableTransaction txCoinbase(*pblock->vtx[0]);
        txCoinbase.vout[0].nValue += nFees;
        pblock->vtx[0] = MakeTransactionRef(txCoinbase);
        pblocktemplate->vTxFees[0] = -nFees;
    }

    nLastBlockTx = nBlockTx;
    nLastBlockSize = nBlockSize;
    LogPrintf("CreateNewBlock(): total size %u txs: %u fees: %ld sigops %d\n", nBlockSize, nBlockTx, nFees, nBlockSigOps);


    // Fill in header
    pblock->hashPrevBlock = pindexPrev->GetBlockHash();
    if (!fProofOfStake) UpdateTime(pblock, consensus, pindexPrev);
    pblock->nBits = GetNextWorkRequired(pindexPrev, pblock);
    pblock->nNonce = 0;
    pblocktemplate->vTxSigOps[0] = GetLegacySigOpCount(*(pblock->vtx[0]));
    appendSaplingTreeRoot();

    if (fProofOfStake) { // this is only for PoS because the IncrementExtraNonce does it for PoW
        pblock->hashMerkleRoot = BlockMerkleRoot(*pblock);
        LogPrintf("CPUMiner : proof-of-stake block found %s \n", pblock->GetHash().GetHex());
        if (!externalCoinstake && !SignBlock(*pblock, *pwallet)) {
            LogPrintf("%s: Signing new block with UTXO key failed \n", __func__);
            return nullptr;
        }
    }

    {
        LOCK(cs_main);
        if (prevBlock == nullptr && chainActive.Tip() != pindexPrev) return nullptr; // new block came in, move on

        CValidationState state;
        if (fTestValidity &&
            !TestBlockValidity(state, *pblock, pindexPrev, false, false, false)) {
            throw std::runtime_error(
                    strprintf("%s: TestBlockValidity failed: %s", __func__, FormatStateMessage(state)));
        }
    }

    return std::move(pblocktemplate);
}

void BlockAssembler::onlyUnconfirmed(CTxMemPool::setEntries& testSet)
{
    for (CTxMemPool::setEntries::iterator iit = testSet.begin(); iit != testSet.end(); ) {
        // Only test txs not already in the block
        if (inBlock.count(*iit)) {
            testSet.erase(iit++);
        }
        else {
            iit++;
        }
    }
}

bool BlockAssembler::TestPackage(uint64_t packageSize, unsigned int packageSigOps)
{
    if (nBlockSize + packageSize >= nBlockMaxSize)
        return false;
    if (nBlockSigOps + packageSigOps >= MAX_BLOCK_SIGOPS_CURRENT)
        return false;
    return true;
}

// Block size and sigops have already been tested.  Check that all transactions
// are final.
bool BlockAssembler::TestPackageFinality(const CTxMemPool::setEntries& package)
{
    for (const CTxMemPool::txiter& it : package) {
        if (!IsFinalTx(it->GetSharedTx(), nHeight))
            return false;
    }
    return true;
}

void BlockAssembler::AddToBlock(CTxMemPool::txiter iter)
{
    pblock->vtx.emplace_back(iter->GetSharedTx());
    pblocktemplate->vTxFees.push_back(iter->GetFee());
    pblocktemplate->vTxSigOps.push_back(iter->GetSigOpCount());
    nBlockSize += iter->GetTxSize();
    ++nBlockTx;
    nBlockSigOps += iter->GetSigOpCount();
    nFees += iter->GetFee();
    inBlock.insert(iter);

    bool fPrintPriority = gArgs.GetBoolArg("-printpriority", defaultPrintPriority);
    if (fPrintPriority) {
        LogPrintf("feerate %s txid %s\n",
                  CFeeRate(iter->GetModifiedFee(), iter->GetTxSize()).ToString(),
                  iter->GetTx().GetHash().ToString());
    }
}

void BlockAssembler::UpdatePackagesForAdded(const CTxMemPool::setEntries& alreadyAdded,
                                            indexed_modified_transaction_set& mapModifiedTx)
{
    for (const CTxMemPool::txiter& it : alreadyAdded) {
        CTxMemPool::setEntries descendants;
        mempool.CalculateDescendants(it, descendants);
        // Insert all descendants (not yet in block) into the modified set
        for (CTxMemPool::txiter desc : descendants) {
            if (alreadyAdded.count(desc))
                continue;
            modtxiter mit = mapModifiedTx.find(desc);
            if (mit == mapModifiedTx.end()) {
                CTxMemPoolModifiedEntry modEntry(desc);
                modEntry.nSizeWithAncestors -= it->GetTxSize();
                modEntry.nModFeesWithAncestors -= it->GetModifiedFee();
                modEntry.nSigOpCountWithAncestors -= it->GetSigOpCount();
                mapModifiedTx.insert(modEntry);
            } else {
                mapModifiedTx.modify(mit, update_for_parent_inclusion(it));
            }
        }
    }
}

// Skip entries in mapTx that are already in a block or are present
// in mapModifiedTx (which implies that the mapTx ancestor state is
// stale due to ancestor inclusion in the block)
// Also skip transactions that we've already failed to add. This can happen if
// we consider a transaction in mapModifiedTx and it fails: we can then
// potentially consider it again while walking mapTx.  It's currently
// guaranteed to fail again, but as a belt-and-suspenders check we put it in
// failedTx and avoid re-evaluation, since the re-evaluation would be using
// cached size/sigops/fee values that are not actually correct.
bool BlockAssembler::SkipMapTxEntry(CTxMemPool::txiter it, indexed_modified_transaction_set &mapModifiedTx, CTxMemPool::setEntries &failedTx)
{
    assert (it != mempool.mapTx.end());
    if (mapModifiedTx.count(it) || inBlock.count(it) || failedTx.count(it))
        return true;
    return false;
}

void BlockAssembler::SortForBlock(const CTxMemPool::setEntries& package, CTxMemPool::txiter entry, std::vector<CTxMemPool::txiter>& sortedEntries)
{
    (void)entry;
    // Sort package by ancestor count and then resolve any additional ordering
    // constraints that are not represented as vin dependencies (e.g. governance
    // vote casts referencing governance lock tx hashes).
    std::vector<CTxMemPool::txiter> pending;
    pending.insert(pending.end(), package.begin(), package.end());
    std::sort(pending.begin(), pending.end(), CompareTxIterByAncestorCount());

    sortedEntries.clear();
    std::set<uint256> included;

    auto hasPendingGovLockDependency = [&](const CTxMemPool::txiter& txit) {
        const CTransaction& tx = txit->GetTx();
        CGovVoteCastTx castPayload;
        if (!DecodePQGovernanceCast(tx, castPayload)) {
            return false;
        }
        for (const COutPoint& lockRef : castPayload.lockRefs) {
            const auto lockIt = mempool.mapTx.find(lockRef.hash);
            if (lockIt == mempool.mapTx.end()) {
                continue;
            }
            if (package.count(lockIt) == 0) {
                continue;
            }
            if (included.count(lockRef.hash) == 0) {
                return true;
            }
        }
        return false;
    };

    while (!pending.empty()) {
        bool progressed = false;
        for (auto it = pending.begin(); it != pending.end(); ++it) {
            const auto& candidate = *it;

            bool parentsReady = true;
            for (const auto& parent : mempool.GetMemPoolParents(candidate)) {
                if (package.count(parent) != 0 && included.count(parent->GetTx().GetHash()) == 0) {
                    parentsReady = false;
                    break;
                }
            }
            if (!parentsReady || hasPendingGovLockDependency(candidate)) {
                continue;
            }

            sortedEntries.emplace_back(candidate);
            included.insert(candidate->GetTx().GetHash());
            pending.erase(it);
            progressed = true;
            break;
        }

        if (!progressed) {
            // Fallback to deterministic order if an unexpected cycle is found.
            sortedEntries.insert(sortedEntries.end(), pending.begin(), pending.end());
            break;
        }
    }
}

// This transaction selection algorithm orders the mempool based
// on feerate of a transaction including all unconfirmed ancestors.
// Since we don't remove transactions from the mempool as we select them
// for block inclusion, we need an alternate method of updating the feerate
// of a transaction with its not-yet-selected ancestors as we go.
// This is accomplished by walking the in-mempool descendants of selected
// transactions and storing a temporary modified state in mapModifiedTxs.
// Each time through the loop, we compare the best transaction in
// mapModifiedTxs with the next transaction in the mempool to decide what
// transaction package to work on next.
void BlockAssembler::addPackageTxs()
{
    // mapModifiedTx will store sorted packages after they are modified
    // because some of their txs are already in the block
    indexed_modified_transaction_set mapModifiedTx;
    // Keep track of entries that failed inclusion, to avoid duplicate work
    CTxMemPool::setEntries failedTx;
    std::set<uint256> includedGovProposals;
    std::set<std::pair<uint256, COutPoint>> includedGovCasts;
#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
    bool proofIncluded = false;
    // A proof must have confirmed funding, so it has no unconfirmed parents.
    // Allocate the single proof slot before comparing transparent packages.
    // Resolve equal absolute fees deterministically by transaction id.
    const auto shieldedPending = mempool.GetPQShieldedPending();
    auto best = mempool.mapTx.end();
    for (const auto& tx : shieldedPending) {
        const auto candidate = mempool.mapTx.find(tx->GetHash());
        if (candidate == mempool.mapTx.end() || candidate->GetCountWithAncestors() != 1 ||
            candidate->GetModifiedFee() < RelayFloor(*tx, candidate->GetTxSize()) ||
            !TestPackage(candidate->GetTxSize(), candidate->GetSigOpCount()) ||
            !IsFinalTx(tx, nHeight)) continue;
        if (best == mempool.mapTx.end() || candidate->GetModifiedFee() > best->GetModifiedFee() ||
            (candidate->GetModifiedFee() == best->GetModifiedFee() && tx->GetHash() < best->GetTx().GetHash()))
            best = candidate;
    }
    if (best != mempool.mapTx.end()) {
        AddToBlock(best);
        proofIncluded = true;
    }
#endif

    // Start by adding all descendants of previously added txs to mapModifiedTx
    // and modifying them for their already included ancestors
    UpdatePackagesForAdded(inBlock, mapModifiedTx);

    CTxMemPool::indexed_transaction_set::index<ancestor_score>::type::iterator mi = mempool.mapTx.get<ancestor_score>().begin();
    CTxMemPool::txiter iter;
    while (mi != mempool.mapTx.get<ancestor_score>().end() || !mapModifiedTx.empty())
    {
        // First try to find a new transaction in mapTx to evaluate.
        if (mi != mempool.mapTx.get<ancestor_score>().end() &&
                SkipMapTxEntry(mempool.mapTx.project<0>(mi), mapModifiedTx, failedTx)) {
            ++mi;
            continue;
        }

        // Now that mi is not stale, determine which transaction to evaluate:
        // the next entry from mapTx, or the best from mapModifiedTx?
        bool fUsingModified = false;

        modtxscoreiter modit = mapModifiedTx.get<ancestor_score>().begin();
        if (mi == mempool.mapTx.get<ancestor_score>().end()) {
            // We're out of entries in mapTx; use the entry from mapModifiedTx
            iter = modit->iter;
            fUsingModified = true;
        } else {
            // Try to compare the mapTx entry to the mapModifiedTx entry
            iter = mempool.mapTx.project<0>(mi);
            if (modit != mapModifiedTx.get<ancestor_score>().end() &&
                    CompareModifiedEntry()(*modit, CTxMemPoolModifiedEntry(iter))) {
                // The best entry in mapModifiedTx has higher score
                // than the one from mapTx.
                // Switch which transaction (package) to consider
                iter = modit->iter;
                fUsingModified = true;
            } else {
                // Either no entry in mapModifiedTx, or it's worse than mapTx.
                // Increment mi for the next loop iteration.
                ++mi;
            }
        }

        // We skip mapTx entries that are inBlock, and mapModifiedTx shouldn't
        // contain anything that is inBlock.
        assert(!inBlock.count(iter));

        uint64_t packageSize = iter->GetSizeWithAncestors();
        CAmount packageFees = iter->GetModFeesWithAncestors();
        unsigned int packageSigOps = iter->GetSigOpCountWithAncestors();
        if (fUsingModified) {
            packageSize = modit->nSizeWithAncestors;
            packageFees = modit->nModFeesWithAncestors;
            packageSigOps = modit->nSigOpCountWithAncestors;
        }

        if (packageFees < RelayFloor(iter->GetTx(), packageSize)) {
            // A lower-rate shielded proof may still qualify under its own floor.
#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
            if (proofIncluded || shieldedPending.empty()) return;
#else
            return;
#endif
            if (fUsingModified) {
                mapModifiedTx.get<ancestor_score>().erase(modit);
                failedTx.insert(iter);
            }
            continue;
        }

        if (!TestPackage(packageSize, packageSigOps)) {
            if (fUsingModified) {
                // Since we always look at the best entry in mapModifiedTx,
                // we must erase failed entries so that we can consider the
                // next best entry on the next loop iteration
                mapModifiedTx.get<ancestor_score>().erase(modit);
                failedTx.insert(iter);
            }
            continue;
        }

        CTxMemPool::setEntries ancestors;
        uint64_t nNoLimit = std::numeric_limits<uint64_t>::max();
        std::string dummy;
        mempool.CalculateMemPoolAncestors(*iter, ancestors, nNoLimit, nNoLimit, nNoLimit, nNoLimit, dummy, false);

        onlyUnconfirmed(ancestors);
        ancestors.insert(iter);

        // Include non-vin governance dependencies (vote-cast -> vote-lock) when
        // referenced lock txes are still in mempool.
        bool addedGovDependencies = true;
        while (addedGovDependencies) {
            addedGovDependencies = false;
            std::vector<CTxMemPool::txiter> current(ancestors.begin(), ancestors.end());
            for (const auto& candidate : current) {
                CGovVoteCastTx castPayload;
                if (!DecodePQGovernanceCast(candidate->GetTx(), castPayload)) {
                    continue;
                }
                for (const COutPoint& lockRef : castPayload.lockRefs) {
                    auto lockIt = mempool.mapTx.find(lockRef.hash);
                    if (lockIt == mempool.mapTx.end() || inBlock.count(lockIt) != 0) {
                        continue;
                    }
                    if (ancestors.count(lockIt) == 0) {
                        CTxMemPool::setEntries lockAncestors;
                        mempool.CalculateMemPoolAncestors(*lockIt, lockAncestors, nNoLimit, nNoLimit, nNoLimit, nNoLimit, dummy, false);
                        onlyUnconfirmed(lockAncestors);
                        ancestors.insert(lockAncestors.begin(), lockAncestors.end());
                        ancestors.insert(lockIt);
                        addedGovDependencies = true;
                    }
                }
            }
        }

        uint64_t packageSizeWithGovDeps = 0;
        CAmount packageFeesWithGovDeps = 0;
        unsigned int packageSigOpsWithGovDeps = 0;
        for (const auto& txIt : ancestors) {
            packageSizeWithGovDeps += txIt->GetTxSize();
            packageFeesWithGovDeps += txIt->GetModifiedFee();
            packageSigOpsWithGovDeps += txIt->GetSigOpCount();
        }

        if (packageFeesWithGovDeps < RelayFloor(iter->GetTx(), packageSizeWithGovDeps) ||
                !TestPackage(packageSizeWithGovDeps, packageSigOpsWithGovDeps)) {
            if (fUsingModified) {
                mapModifiedTx.get<ancestor_score>().erase(modit);
                failedTx.insert(iter);
            }
            continue;
        }

#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
        const auto proofs = std::count_if(ancestors.begin(), ancestors.end(),
            [](const auto& entry) { return pqshielded::IsExperiment(entry->GetTx()); });
        if (proofs + int(proofIncluded) > 1) {
            if (fUsingModified) mapModifiedTx.get<ancestor_score>().erase(modit);
            failedTx.insert(iter);
            continue;
        }
#endif
        // Test if all tx's are Final
        if (!TestPackageFinality(ancestors)) {
            if (fUsingModified) {
                mapModifiedTx.get<ancestor_score>().erase(modit);
                failedTx.insert(iter);
            }
            continue;
        }

        // Revalidate governance operations against the actual tip and the
        // already selected transactions so an expired or conflicting vote,
        // proposal, lock or cast can never make the template invalid.
        {
            bool governanceValid = true;
            std::set<uint256> newGovProposals;
            std::set<std::pair<uint256, COutPoint>> newGovCasts;
            const auto readGovProposal = [&](const uint256& hash, CBudgetProposal& proposal) {
                if (governanceVoteIndex && governanceVoteIndex->ReadProposal(hash, proposal)) return true;
                return g_budgetman.GetProposal(hash, proposal);
            };
            const int freeze = Params().PQHardeningActive(nHeight) ? 6 : 0;
            for (const auto& txIt : ancestors) {
                const CTransaction& governanceTx = txIt->GetTx();
                pq::Payload payload;
                if (!pq::DecodePayload(governanceTx, payload) || !pq::IsGovernanceMode(payload.mode)) continue;
                if (payload.mode == pq::GOVERNANCE_PROPOSAL) {
                    CGovProposalTx proposalPayload;
                    if (!DecodeGovernanceData(payload, proposalPayload)) {
                        governanceValid = false;
                        break;
                    }
                    CBudgetProposal proposal(proposalPayload.name, proposalPayload.url,
                                             proposalPayload.paymentCount,
                                             pq::GetScript(proposalPayload.recipient),
                                             proposalPayload.amount, proposalPayload.blockStart,
                                             governanceTx.GetHash());
                    const uint256 hash = proposal.GetHash();
                    if ((governanceVoteIndex && governanceVoteIndex->HasProposal(hash)) ||
                        g_budgetman.GetProposal(hash, proposal) ||
                        includedGovProposals.count(hash) || !newGovProposals.insert(hash).second ||
                        proposalPayload.blockStart <= static_cast<uint32_t>(nHeight) ||
                        (Params().PQHardeningActive(nHeight) &&
                         (proposalPayload.paymentCount != 1 ||
                          int64_t(proposalPayload.blockStart) <
                              int64_t(nHeight) + chainparams.GetConsensus().nBudgetCycleBlocks / 2))) {
                        governanceValid = false;
                        break;
                    }
                } else if (payload.mode == pq::GOVERNANCE_LOCK) {
                    CGovVoteLockTx lockPayload;
                    CBudgetProposal proposal;
                    if (!DecodeGovernanceData(payload, lockPayload) ||
                        !readGovProposal(lockPayload.proposalHash, proposal)) {
                        governanceValid = false;
                        break;
                    }
                    const CScript ownerScript = pq::GetScript(lockPayload.ownerKeyId);
                    size_t matches = 0;
                    for (const CTxOut& out : governanceTx.vout)
                        if (out.nValue == lockPayload.lockAmount && out.scriptPubKey == ownerScript) ++matches;
                    if (nHeight >= proposal.GetBlockStart() - freeze || !matches ||
                        (Params().PQHardeningActive(nHeight) && matches != 1) ||
                        lockPayload.unlockHeight <= static_cast<uint32_t>(proposal.GetBlockEnd())) {
                        governanceValid = false;
                        break;
                    }
                } else if (payload.mode == pq::GOVERNANCE_CAST) {
                    CGovVoteCastTx castPayload;
                    CBudgetProposal proposal;
                    if (!DecodeGovernanceData(payload, castPayload) ||
                        !readGovProposal(castPayload.proposalHash, proposal) ||
                        nHeight >= proposal.GetBlockStart() - freeze) {
                        governanceValid = false;
                        break;
                    }
                    const auto signer = pq::GetID(castPayload.ownerPublicKey, Params().NetworkIDString());
                    pq::KeyID owner{};
                    bool ownerSet = false;
                    if (!signer) {
                        governanceValid = false;
                        break;
                    }
                    for (const COutPoint& lockRef : castPayload.lockRefs) {
                        const auto key = std::make_pair(castPayload.proposalHash, lockRef);
                        if (includedGovCasts.count(key) || !newGovCasts.insert(key).second) {
                            governanceValid = false;
                            break;
                        }
                        CGovVoteLockRecord record;
                        if (governanceVoteIndex && governanceVoteIndex->GetLockRecord(lockRef, record)) {
                            if (record.proposalHash != castPayload.proposalHash ||
                                record.HasVotedForProposal(castPayload.proposalHash) ||
                                record.unlockHeight <= static_cast<uint32_t>(nHeight) ||
                                std::any_of(record.proposalVoteDirections.begin(),
                                            record.proposalVoteDirections.end(),
                                            [&](const auto& direction) {
                                                return direction.first != record.proposalHash;
                                            })) {
                                governanceValid = false;
                                break;
                            }
                            if (!ownerSet) {
                                owner = record.ownerKeyId;
                                ownerSet = true;
                            } else if (owner != record.ownerKeyId) {
                                governanceValid = false;
                                break;
                            }
                            if (*signer != owner) {
                                governanceValid = false;
                                break;
                            }
                            continue;
                        }
                        const auto lockIt = mempool.mapTx.find(lockRef.hash);
                        if (lockIt == mempool.mapTx.end()) {
                            governanceValid = false;
                            break;
                        }
                        pq::Payload lockEnvelope;
                        CGovVoteLockTx lockPayload;
                        if (!pq::DecodePayload(lockIt->GetTx(), lockEnvelope) ||
                            lockEnvelope.mode != pq::GOVERNANCE_LOCK ||
                            !DecodeGovernanceData(lockEnvelope, lockPayload) ||
                            lockPayload.proposalHash != castPayload.proposalHash ||
                            lockPayload.unlockHeight <= static_cast<uint32_t>(nHeight) ||
                            lockPayload.unlockHeight <= static_cast<uint32_t>(proposal.GetBlockEnd())) {
                            governanceValid = false;
                            break;
                        }
                        const CScript ownerScript = pq::GetScript(lockPayload.ownerKeyId);
                        uint32_t firstMatch = UINT32_MAX;
                        size_t matches = 0;
                        for (uint32_t i = 0; i < lockIt->GetTx().vout.size(); ++i) {
                            const CTxOut& out = lockIt->GetTx().vout[i];
                            if (out.nValue == lockPayload.lockAmount && out.scriptPubKey == ownerScript) {
                                if (!matches++) firstMatch = i;
                            }
                        }
                        if (!matches || lockRef.n != firstMatch ||
                            lockRef.n >= lockIt->GetTx().vout.size() ||
                            (Params().PQHardeningActive(nHeight) && matches != 1)) {
                            governanceValid = false;
                            break;
                        }
                        if (!ownerSet) {
                            owner = lockPayload.ownerKeyId;
                            ownerSet = true;
                        } else if (owner != lockPayload.ownerKeyId) {
                            governanceValid = false;
                            break;
                        }
                        if (*signer != owner) {
                            governanceValid = false;
                            break;
                        }
                    }
                    if (!governanceValid) break;
                }
            }
            if (!governanceValid) {
                if (fUsingModified) mapModifiedTx.get<ancestor_score>().erase(modit);
                failedTx.insert(iter);
                continue;
            }
            includedGovProposals.insert(newGovProposals.begin(), newGovProposals.end());
            includedGovCasts.insert(newGovCasts.begin(), newGovCasts.end());
        }

        // Package can be added. Sort the entries in a valid order.
        std::vector<CTxMemPool::txiter> sortedEntries;
        SortForBlock(ancestors, iter, sortedEntries);

        for (size_t i = 0; i < sortedEntries.size(); ++i) {
            CTxMemPool::txiter& iterSortedEntries = sortedEntries[i];
            if (iterSortedEntries->IsShielded()) {
                // Don't add SHIELD transactions if in maintenance (SPORK_20)
                if (!chainparams.SupportsPQ() && sporkManager.IsSporkActive(SPORK_20_SAPLING_MAINTENANCE)) {
                    break;
                }
                // Don't add SHIELD transactions if there's no reserved space left in the block
                if (nSizeShielded + iterSortedEntries->GetTxSize() > MAX_BLOCK_SHIELDED_TXES_SIZE) {
                    break;
                }
                // Update cumulative size of SHIELD transactions in this block
                nSizeShielded += iterSortedEntries->GetTxSize();
            }
#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
            proofIncluded |= pqshielded::IsExperiment(iterSortedEntries->GetTx());
#endif
            AddToBlock(iterSortedEntries);
            // Erase from the modified set, if present
            mapModifiedTx.erase(iterSortedEntries);
        }

        // Update transactions that depend on each of these
        UpdatePackagesForAdded(ancestors, mapModifiedTx);
    }
}

void BlockAssembler::appendSaplingTreeRoot()
{
    // Update header
    pblock->hashFinalSaplingRoot = CalculateSaplingTreeRoot(pblock, nHeight, chainparams);
}

uint256 CalculateSaplingTreeRoot(CBlock* pblock, int nHeight, const CChainParams& chainparams)
{
    if (NetworkUpgradeActive(nHeight, chainparams.GetConsensus(), Consensus::UPGRADE_V5_0)) {
#ifndef OLC_PQ_DAEMON
        SaplingMerkleTree sapling_tree;
        assert(pcoinsTip->GetSaplingAnchorAt(pcoinsTip->GetBestAnchor(), sapling_tree));

        // Update the Sapling commitment tree.
        for (const auto &tx : pblock->vtx) {
            if (tx->IsShieldedTx()) {
                for (const OutputDescription &odesc : tx->sapData->vShieldedOutput) {
                    sapling_tree.append(odesc.cmu);
                }
            }
        }
        return sapling_tree.root();
#else
        return EmptyLegacyCommitment();
#endif
    }
    return UINT256_ZERO;
}

bool SolveBlock(std::shared_ptr<CBlock>& pblock, int nHeight)
{
    unsigned int extraNonce = 0;
    IncrementExtraNonce(pblock, nHeight, extraNonce);
    while (pblock->nNonce < std::numeric_limits<uint32_t>::max() &&
           !CheckProofOfWork(pblock->GetHash(), pblock->nBits)) {
        ++pblock->nNonce;
    }
    return pblock->nNonce != std::numeric_limits<uint32_t>::max();
}

void IncrementExtraNonce(std::shared_ptr<CBlock>& pblock, int nHeight, unsigned int& nExtraNonce)
{
    // Update nExtraNonce
    static uint256 hashPrevBlock;
    if (hashPrevBlock != pblock->hashPrevBlock) {
        nExtraNonce = 0;
        hashPrevBlock = pblock->hashPrevBlock;
    }
    ++nExtraNonce;
    CMutableTransaction txCoinbase(*pblock->vtx[0]);
    txCoinbase.vin[0].scriptSig = (CScript() << nHeight << CScriptNum(nExtraNonce)) + COINBASE_FLAGS;
    assert(txCoinbase.vin[0].scriptSig.size() <= 100);

    pblock->vtx[0] = MakeTransactionRef(txCoinbase);
    pblock->hashMerkleRoot = BlockMerkleRoot(*pblock);
}

int32_t ComputeBlockVersion(const Consensus::Params& consensus, int nHeight)
{
    if (NetworkUpgradeActive(nHeight, consensus, Consensus::UPGRADE_V5_0)) {
        return CBlockHeader::CURRENT_VERSION;       // v11 (since 5.2.99)
    } else if (consensus.NetworkUpgradeActive(nHeight, Consensus::UPGRADE_V4_0)) {
        return 7;
    } else if (consensus.NetworkUpgradeActive(nHeight, Consensus::UPGRADE_V3_4)) {
        return 6;
    } else if (consensus.NetworkUpgradeActive(nHeight, Consensus::UPGRADE_BIP65)) {
        return 5;
    } else {
        return 3;
    }
}
