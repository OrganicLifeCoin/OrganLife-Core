// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-2014 The Bitcoin developers
// Copyright (c) 2014-2015 The Dash developers
// Copyright (c) 2011-2013 The PPCoin developers
// Copyright (c) 2013-2014 The NovaCoin Developers
// Copyright (c) 2014-2018 The BlackCoin Developers
// Copyright (c) 2015-2021 The PIVX Core developers
// Copyright (c) 2026 The OrganicLife Coin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://www.opensource.org/licenses/mit-license.php.

#include "miner.h"

#include "amount.h"
#include "blockassembler.h"
#include "chainparams.h"
#include "consensus/params.h"
#include "masternode-payments.h"
#include "net.h"
#include "net_processing.h"
#include "policy/feerate.h"
#include "primitives/block.h"
#include "primitives/transaction.h"
#include "timedata.h"
#include "util/blockstatecatcher.h"
#include "util/system.h"
#include "utilmoneystr.h"
#include "validation.h"
#ifdef ENABLE_WALLET
#include "wallet/wallet.h"
#endif
#include "invalid.h"
#include "policy/policy.h"

#include <boost/thread/thread.hpp>

#ifdef ENABLE_WALLET
//////////////////////////////////////////////////////////////////////////////
//
// Internal miner
//
double dHashesPerSec = 0.0;
int64_t nHPSTimerStart = 0;

StakerSlotWait ShouldStakerWaitForSlot(CStakerStatus* status, const CBlockIndex* pindexPrev, int64_t currentSlot)
{
    if (!status || status->GetLastHash() != pindexPrev->GetBlockHash())
        return StakerSlotWait::Proceed;   // a new tip (or fresh status): search again

    const int64_t nLastTime = status->GetLastTime();
    if (nLastTime == currentSlot)
        return StakerSlotWait::Wait;      // already attempted this exact slot

    if (nLastTime > currentSlot) {
        // The recorded attempt lies in the future: it can never be reached by
        // waiting, so clear it to avoid wedging the minter indefinitely (e.g.
        // after a clock jump, or a stale artifact of a previously minted
        // too-future slot which would otherwise stall the whole network).
        LogPrintf("%s: resetting staker status with future attempt time %d (current slot %d)\n",
                  __func__, nLastTime, currentSlot);
        status->SetNull();
        return StakerSlotWait::Proceed;
    }

    return StakerSlotWait::Proceed;       // a new slot to search
}

std::unique_ptr<CBlockTemplate> CreateNewBlockWithKey(std::unique_ptr<CReserveKey>& reservekey, CWallet* pwallet)
{
    CPubKey pubkey;
    if (!reservekey->GetReservedKey(pubkey)) return nullptr;
    return CreateNewBlockWithScript(GetScriptForDestination(pubkey.GetID()), pwallet);
}

std::unique_ptr<CBlockTemplate> CreateNewBlockWithScript(const CScript& coinbaseScript, CWallet* pwallet)
{
    const int nHeightNext = chainActive.Tip()->nHeight + 1;

    // If we're building a late PoW block, don't continue
    // PoS blocks are built directly with CreateNewBlock
    if (Params().GetConsensus().NetworkUpgradeActive(nHeightNext, Consensus::UPGRADE_POS)) {
        LogPrint(BCLog::STAKING, "%s: Aborting PoW block creation during PoS phase\n", __func__);
        // sleep 1/2 a block time so we don't go into a tight loop.
        MilliSleep((Params().GetConsensus().nTargetSpacing * 1000) >> 1);
        return nullptr;
    }

    return BlockAssembler(Params(), DEFAULT_PRINTPRIORITY).CreateNewBlock(coinbaseScript, pwallet, false);
}

int64_t GetStakeWaitMillis(const int64_t nNextStakeTime,
                          const int64_t nNowMicros,
                          const int64_t nAdjustedTimeOffset,
                          const int64_t nMaxWaitMillis)
{
    if (nMaxWaitMillis <= 0) return 0;

    constexpr __int128 MICROS_PER_SECOND = 1000000;
    constexpr __int128 MICROS_PER_MILLISECOND = 1000;
    const __int128 nDeadlineMicros = static_cast<__int128>(nNextStakeTime) * MICROS_PER_SECOND;
    const __int128 nAdjustedNowMicros = static_cast<__int128>(nNowMicros) +
                                        static_cast<__int128>(nAdjustedTimeOffset) * MICROS_PER_SECOND;
    const __int128 nWaitMicros = nDeadlineMicros - nAdjustedNowMicros;
    if (nWaitMicros <= 0) return 0;

    const __int128 nWaitMillis = (nWaitMicros + MICROS_PER_MILLISECOND - 1) / MICROS_PER_MILLISECOND;
    return nWaitMillis > nMaxWaitMillis ? nMaxWaitMillis : static_cast<int64_t>(nWaitMillis);
}

bool ProcessBlockFound(const std::shared_ptr<const CBlock>& pblock, CWallet& wallet, std::unique_ptr<CReserveKey>& reservekey)
{
    LogPrint(BCLog::STAKING, "%s\n", pblock->ToString());
    LogPrint(BCLog::STAKING, "generated %s\n", FormatMoney(pblock->vtx[0]->vout[0].nValue));

    // Found a solution
    {
        WAIT_LOCK(g_best_block_mutex, lock);
        if (pblock->hashPrevBlock != g_best_block)
            return error("%s: generated block is stale", __func__);
    }

    // Remove key from key pool
    if (reservekey)
        reservekey->KeepKey();

    // Process this block the same as if we had received it from another node
    LogPrint(BCLog::NET, "%s: About to process new block %s\n", __func__, pblock->GetHash().ToString());
    const int64_t nStartTime = GetTime();
    
    BlockStateCatcherWrapper sc(pblock->GetHash());
    sc.registerEvent();
    bool res = ProcessNewBlock(pblock, nullptr);
    
    // Check if process took suspiciously long (potential deadlock)
    const int64_t nTimeTaken = GetTime() - nStartTime;
    if (nTimeTaken > 5) {
        LogPrintf("%s: ProcessNewBlock took %ld seconds for block %s\n", __func__, nTimeTaken, pblock->GetHash().ToString());
    }

    if (!res || sc.get().stateErrorFound()) {
        LogPrintf("%s: ProcessNewBlock failed - res=%d, stateErrorFound=%d\n", __func__, res, sc.get().stateErrorFound() ? 1 : 0);
        return error("%s: ProcessNewBlock, block not accepted", __func__);
    }

    g_connman->ForEachNode([&pblock](CNode* node)
    {
        node->PushInventory(CInv(MSG_BLOCK, pblock->GetHash()));
    });

    return true;
}

bool fGenerateBitcoins = false;

bool CheckForCoins(CWallet* pwallet, std::vector<CStakeableOutput>* availableCoins, bool sameTip)
{
    if (!pwallet || !availableCoins) return false;
    // CreateCoinStake can erase every candidate before trying a single kernel.
    // The last attempt's status says nothing about the remaining candidates.
    if (sameTip && !availableCoins->empty()) return true;
    return pwallet->StakeableCoins(availableCoins);
}

static constexpr int MIN_STAKING_PEER_EVIDENCE = 2;

int GetMinimumStakingPeerEvidence(const CChainParams& params)
{
    if (params.IsRegTestNet()) return 0;
    if (params.IsTestnet()) return 1;
    return MIN_STAKING_PEER_EVIDENCE;
}

bool RequiresNearTipStakingPeerEvidence(const CChainParams& params)
{
    return !params.IsRegTestNet();
}

static bool CanStakeDuringStaleTipInitialDownload()
{
    int localHeight = -1;
    int bestHeaderHeight = -1;
    int64_t bestHeaderTime = 0;
    {
        LOCK(cs_main);
        if (fImporting || fReindex || chainActive.Tip() == nullptr || pindexBestHeader == nullptr)
            return false;

        localHeight = chainActive.Height();
        bestHeaderHeight = pindexBestHeader->nHeight;
        bestHeaderTime = pindexBestHeader->GetBlockTime();
    }
    if (!g_connman)
        return false;

    std::vector<int> peerHeights;
    std::vector<CNodeStats> vstats;
    g_connman->GetNodeStats(vstats);

    for (const CNodeStats& stats : vstats) {
        if (stats.m_masternode_connection || stats.m_masternode_probe_connection)
            continue;
        if (stats.nVersion <= 0 || stats.nStartingHeight <= 0)
            continue;

        int peerHeight = stats.nStartingHeight;
        CNodeStateStats nodeState;
        if (GetNodeStateStats(stats.nodeid, nodeState)) {
            if (nodeState.nSyncHeight > 0)
                peerHeight = std::max(peerHeight, nodeState.nSyncHeight);
            if (nodeState.nCommonHeight > 0)
                peerHeight = std::max(peerHeight, nodeState.nCommonHeight);
        }
        peerHeights.push_back(peerHeight);
    }

    static constexpr int PEER_HEIGHT_TOLERANCE = 2;
    const int minPeerEvidence = GetMinimumStakingPeerEvidence(Params());
    const bool requireNearTip = RequiresNearTipStakingPeerEvidence(Params());
    const bool canStake = CanStakeDuringStaleTip(localHeight, bestHeaderHeight, bestHeaderTime,
                                                 GetTime(), nMaxTipAge, peerHeights,
                                                 minPeerEvidence, requireNearTip,
                                                 PEER_HEIGHT_TOLERANCE);
    if (canStake) {
        static int64_t nLastLog = 0;
        if (GetTime() - nLastLog > 60) {
            LogPrintf("Staking allowed during stale-tip IBD: localHeight=%d bestHeaderHeight=%d peers=%d\n",
                      localHeight, bestHeaderHeight, (int)peerHeights.size());
            nLastLog = GetTime();
        }
    }
    return canStake;
}

bool CanStakeDuringStaleTip(const int localHeight,
                            const int bestHeaderHeight,
                            const int64_t bestHeaderTime,
                            const int64_t now,
                            const int64_t maxTipAge,
                            const std::vector<int>& peerHeights,
                            const int minPeerEvidence,
                            const bool requireNearTip,
                            const int peerHeightTolerance)
{
    // The tip is not stale: the normal staking gates apply.
    if (bestHeaderTime >= now - maxTipAge)
        return false;

    // A better header is known: catch up before staking (avoid forking).
    if (localHeight < bestHeaderHeight)
        return false;

    int usablePeers = 0;
    int nearTipPeers = 0;
    int peersAhead = 0;
    for (const int peerHeight : peerHeights) {
        usablePeers++;
        if (peerHeight > localHeight + peerHeightTolerance)
            peersAhead++;
        if (peerHeight >= localHeight - peerHeightTolerance)
            nearTipPeers++;
    }

    return usablePeers >= minPeerEvidence &&
           (!requireNearTip || nearTipPeers >= minPeerEvidence) &&
           peersAhead == 0;
}

static bool HasSufficientStakingPeers(const CBlockIndex* pindexPrev, bool logFailure = true)
{
    if (!Params().MiningRequiresPeers())
        return true;

    if (!g_connman || !pindexPrev)
        return false;

    std::vector<CNodeStats> vstats;
    g_connman->GetNodeStats(vstats);

    static constexpr int PEER_HEIGHT_TOLERANCE = 2;
    const int minPeerEvidence = GetMinimumStakingPeerEvidence(Params());
    const bool requireNearTip = RequiresNearTipStakingPeerEvidence(Params());
    int usablePeers = 0;
    int nearTipPeers = 0;
    int peersAhead = 0;

    for (const CNodeStats& stats : vstats) {
        if (stats.m_masternode_connection || stats.m_masternode_probe_connection)
            continue;
        if (stats.nVersion <= 0)
            continue;

        int peerHeight = stats.nStartingHeight;
        CNodeStateStats nodeState;
        if (GetNodeStateStats(stats.nodeid, nodeState)) {
            if (nodeState.nSyncHeight > 0)
                peerHeight = std::max(peerHeight, nodeState.nSyncHeight);
            if (nodeState.nCommonHeight > 0)
                peerHeight = std::max(peerHeight, nodeState.nCommonHeight);
        }
        if (peerHeight < 0)
            continue;

        usablePeers++;
        if (peerHeight > pindexPrev->nHeight + PEER_HEIGHT_TOLERANCE)
            peersAhead++;
        if (peerHeight >= pindexPrev->nHeight - PEER_HEIGHT_TOLERANCE)
            nearTipPeers++;
    }

    const bool canStake = usablePeers >= minPeerEvidence &&
                          (!requireNearTip || nearTipPeers >= minPeerEvidence) &&
                          peersAhead == 0;
    if (!canStake && logFailure) {
        static int64_t nLastLog = 0;
        if (GetTime() - nLastLog > 30) {
            LogPrintf("Staking paused: need %d usable peer(s)%s, have usable=%d nearTip=%d peersAhead=%d height=%d\n",
                      minPeerEvidence, requireNearTip ? " near tip" : "", usablePeers, nearTipPeers, peersAhead, pindexPrev->nHeight);
            nLastLog = GetTime();
        }
    }
    return canStake;
}

std::string GetStakingState(CWallet* wallet)
{
    if (!wallet) return "no_wallet";
    if (!gArgs.GetBoolArg("-staking", !Params().IsRegTestNet() && DEFAULT_STAKING)) return "disabled";
    const CBlockIndex* tip;
    {
        LOCK(cs_main);
        tip = chainActive.Tip();
        if (!tip || !pindexBestHeader || fReindex || fImporting) return "syncing";
        if (!Params().GetConsensus().NetworkUpgradeActive(tip->nHeight + 1, Consensus::UPGRADE_POS))
            return "proof_of_work";
    }
    if (wallet->IsLocked()) return "locked";
    if (IsForkRecoveryPauseStaking()) return "fork_recovery";
    if (!HasSufficientStakingPeers(tip, false)) return "waiting_for_peers";
    if (IsInitialBlockDownload() && !CanStakeDuringStaleTipInitialDownload()) return "syncing";
    if (!CanBuildRequiredMasternodePayment(tip)) return "payment_data";
    LOCK2(cs_main, &wallet->cs_wallet);
    if (chainActive.Tip() != tip || wallet->GetLastBlockHeightLockWallet() != tip->nHeight)
        return "wallet_syncing";
    if (wallet->IsLocked()) return "locked";
    return wallet->pStakerStatus && wallet->pStakerStatus->IsActive() ? "active" : "waiting";
}

void BitcoinMiner(CWallet* pwallet, bool fProofOfStake)
{
    LogPrint(BCLog::STAKING, "%s: started\n", __func__);
    SetThreadPriority(THREAD_PRIORITY_LOWEST);
    util::ThreadRename("pivx-miner");
    const Consensus::Params& consensus = Params().GetConsensus();
    const int64_t nSpacingMillis = consensus.nTargetSpacing * 1000;

    // Each thread has its own key and counter
    std::unique_ptr<CReserveKey> pReservekey = fProofOfStake ? nullptr : std::make_unique<CReserveKey>(pwallet);

    // Available UTXO set
    std::vector<CStakeableOutput> availableCoins;
    const CBlockIndex* coinsTip = nullptr;
    unsigned int nExtraNonce = 0;

    while (fGenerateBitcoins || fProofOfStake) {
        CBlockIndex* pindexPrev = GetChainTip();
        if (!pindexPrev) {
            MilliSleep(nSpacingMillis);       // sleep a block
            continue;
        }

        // Testnet stability: avoid PoW mining on very low connectivity, which otherwise
        // tends to produce frequent competing tips and deep reorgs when multiple nodes
        // are mining. Override with -minpowconnections=N.
        if (!fProofOfStake && Params().MiningRequiresPeers() && g_connman) {
            // Never mine with zero connections: the hash loop below breaks immediately
            // when unconnected, so without this gate the miner would busy-loop rebuilding
            // block templates (each rebuild re-validates the template under cs_main),
            // pegging a core and starving the network threads - which in turn keeps any
            // peer from connecting at all (observed as mass disconnects).
            if (g_connman->GetNodeCount(CConnman::CONNECTIONS_ALL) == 0) {
                static int64_t nLastLog = 0;
                if (GetTime() - nLastLog > 30) {
                    LogPrintf("PoW mining paused: no connected peers\n");
                    nLastLog = GetTime();
                }
                MilliSleep(5000);
                continue;
            }

            // Keep this opt-in: by default, allow mining even with few peers.
            const int minPowConnections = gArgs.GetArg("-minpowconnections", 0);
            if (minPowConnections > 0) {
                // Require at least N peers overall and also N peers that are close to our current tip.
                // The "near-tip" check helps avoid mining while partitioned or only connected to
                // stale peers (a common cause of persistent forks on small networks).
                if (g_connman->GetNodeCount(CConnman::CONNECTIONS_ALL) < minPowConnections) {
                    MilliSleep(5000);
                    continue;
                }

                int nearTipPeers = 0;
                std::vector<CNodeStats> vstats;
                g_connman->GetNodeStats(vstats);
                for (const auto& stats : vstats) {
                    if (stats.m_masternode_connection || stats.m_masternode_probe_connection)
                        continue;
                    if (stats.nVersion <= 0 || stats.nStartingHeight <= 0)
                        continue;
                    // Best height known for this peer. Peers that connected after the
                    // initial sync (typically inbound ones) never set nCommonHeight, so
                    // fall back through the sync height to the announced starting height
                    // (same resolution as HasSufficientStakingPeers).
                    int peerHeight = stats.nStartingHeight;
                    CNodeStateStats st;
                    if (GetNodeStateStats(stats.nodeid, st)) {
                        if (st.nSyncHeight > 0)
                            peerHeight = std::max(peerHeight, st.nSyncHeight);
                        if (st.nCommonHeight > 0)
                            peerHeight = std::max(peerHeight, st.nCommonHeight);
                    }
                    // Consider a peer near-tip if its best known height is within 2 blocks of our tip.
                    if (peerHeight >= pindexPrev->nHeight - 2) nearTipPeers++;
                }
                if (nearTipPeers < minPowConnections) {
                    static int64_t nLastLog = 0;
                    if (GetTime() - nLastLog > 30) {
                        LogPrintf("PoW mining paused: need %d near-tip peer(s), have %d at height %d\n",
                                  minPowConnections, nearTipPeers, pindexPrev->nHeight);
                        nLastLog = GetTime();
                    }
                    MilliSleep(5000);
                    continue;
                }
            }
        }

        if (fProofOfStake) {
            if (!consensus.NetworkUpgradeActive(pindexPrev->nHeight + 1, Consensus::UPGRADE_POS)) {
                // The last PoW block hasn't even been mined yet.
                MilliSleep(nSpacingMillis);       // sleep a block
                continue;
            }

            // Select coins only after sync and wallet notifications have caught up.
            // Re-evaluate the tip on every retry, including while the wallet is locked.
            if (!HasSufficientStakingPeers(pindexPrev) ||
                (IsInitialBlockDownload() && !CanStakeDuringStaleTipInitialDownload()) ||
                pwallet->IsLocked() || IsForkRecoveryPauseStaking() ||
                pwallet->GetLastBlockHeightLockWallet() != pindexPrev->nHeight ||
                !CanBuildRequiredMasternodePayment(pindexPrev)) {
                coinsTip = nullptr;
                MilliSleep(5000);
                continue;
            }

            if (Params().IsTestnet() || Params().IsRegTestNet()) {
                const int64_t nNextStakeTime = pindexPrev->GetBlockTime() + consensus.nTargetSpacing;
                const int64_t nWaitMillis = GetStakeWaitMillis(nNextStakeTime,
                                                             GetTime<std::chrono::microseconds>().count(),
                                                             GetTimeOffset(), 5000);
                if (nWaitMillis > 0) {
                    MilliSleep(nWaitMillis);
                    continue;
                }
            }

            //search our map of hashed blocks, see if bestblock has been hashed yet
            //(sleep until the next slot when the current one was already tried,
            // and never wait on a recorded attempt that lies in the future)
            if (ShouldStakerWaitForSlot(pwallet->pStakerStatus, pindexPrev, GetCurrentTimeSlot()) == StakerSlotWait::Wait) {
                MilliSleep(2000);
                continue;
            }

            if (!CheckForCoins(pwallet, &availableCoins, coinsTip == pindexPrev)) {
                coinsTip = nullptr;
                MilliSleep(5000);
                continue;
            }
            coinsTip = pindexPrev;
            if (GetChainTip() != coinsTip) continue;
            if (!HasSufficientStakingPeers(pindexPrev)) {
                MilliSleep(5000);
                continue;
            }

        } else if (pindexPrev->nHeight > 6 && consensus.NetworkUpgradeActive(pindexPrev->nHeight - 6, Consensus::UPGRADE_POS)) {
            // Late PoW: run for a little while longer, just in case there is a rewind on the chain.
            LogPrint(BCLog::STAKING, "%s: Exiting PoW mining thread at height %d\n", __func__, pindexPrev->nHeight);
            return;
       }

        //
        // Create new block
        //
        unsigned int nTransactionsUpdatedLast = mempool.GetTransactionsUpdated();

        std::unique_ptr<CBlockTemplate> pblocktemplate((fProofOfStake ?
                                                        BlockAssembler(Params(), DEFAULT_PRINTPRIORITY).CreateNewBlock(CScript(), pwallet, true, &availableCoins) :
                                                        CreateNewBlockWithKey(pReservekey, pwallet)));
        if (!pblocktemplate) {
            // A failed template may not have recorded a slot (e.g. all
            // candidates were discarded). Bound retries even in that case.
            MilliSleep(fProofOfStake ? 500 : 5000);
            continue;
        }
        std::shared_ptr<CBlock> pblock = std::make_shared<CBlock>(pblocktemplate->block);

        // POS - block found: process it
        if (fProofOfStake) {
            LogPrint(BCLog::STAKING, "%s: proof-of-stake block was signed %s\n", __func__, pblock->GetHash().ToString().c_str());
            SetThreadPriority(THREAD_PRIORITY_NORMAL);
            if (!ProcessBlockFound(pblock, *pwallet, pReservekey)) {
                LogPrint(BCLog::STAKING, "%s: new block orphaned\n", __func__);
                continue;
            }
            SetThreadPriority(THREAD_PRIORITY_LOWEST);
            continue;
        }

        // POW - miner main
        IncrementExtraNonce(pblock, pindexPrev->nHeight + 1, nExtraNonce);
        LogPrint(BCLog::STAKING, "%s: candidate block with %u transactions (%u bytes)\n",
                 __func__, pblock->vtx.size(), ::GetSerializeSize(*pblock, PROTOCOL_VERSION));

        //
        // Search
        //
        int64_t nStart = GetTime();
        arith_uint256 hashTarget;
        hashTarget.SetCompact(pblock->nBits);
        while (true) {
            unsigned int nHashesDone = 0;

            arith_uint256 hash;
            while (true) {
                hash = UintToArith256(pblock->GetHash());
                if (hash <= hashTarget) {
                    // Found a solution
                    SetThreadPriority(THREAD_PRIORITY_NORMAL);
                    LogPrint(BCLog::STAKING, "%s:\n", __func__);
                    LogPrint(BCLog::STAKING, "proof-of-work found\n  hash: %s\n  target: %s\n", hash.GetHex(), hashTarget.GetHex());
                    ProcessBlockFound(pblock, *pwallet, pReservekey);
                    SetThreadPriority(THREAD_PRIORITY_LOWEST);

                    // In regression test mode, stop mining after a block is found. This
                    // allows developers to controllably generate blocks on demand.
                    if (Params().IsRegTestNet())
                        throw boost::thread_interrupted();

                    // Sleep for a short while to avoid spamming the network on low difficulty.
                    // On a chain sitting at (or near) the minimum difficulty, block discovery
                    // is nearly instant, and unthrottled mining would emit blocks far faster
                    // than the target cadence; DGW3 triples the difficulty for every such
                    // over-fast block and the whole network stalls once the difficulty outruns
                    // every miner. If our block was accepted, keep production at or below one
                    // block per target spacing by sleeping out the rest of the window.
                    int64_t nSleepMillis = 100;
                    const CBlockIndex* pindexNewTip = GetChainTip();
                    if (pindexNewTip && pindexNewTip->GetBlockHash() == pblock->GetHash()) {
                        const int64_t nNextDue = pindexNewTip->GetBlockTime() + consensus.nTargetSpacing;
                        const int64_t nWaitSeconds = nNextDue - GetAdjustedTime();
                        if (nWaitSeconds > 0)
                            nSleepMillis = std::min<int64_t>(nWaitSeconds, consensus.nTargetSpacing) * 1000;
                    }
                    MilliSleep(nSleepMillis);

                    break;
                }
                pblock->nNonce += 1;
                nHashesDone += 1;
                if ((pblock->nNonce & 0xFF) == 0)
                    break;
            }

            // Meter hashes/sec
            static int64_t nHashCounter;
            if (nHPSTimerStart == 0) {
                nHPSTimerStart = GetTimeMillis();
                nHashCounter = 0;
            } else
                nHashCounter += nHashesDone;
            if (GetTimeMillis() - nHPSTimerStart > 4000) {
                static RecursiveMutex cs;
                {
                    LOCK(cs);
                    if (GetTimeMillis() - nHPSTimerStart > 4000) {
                        dHashesPerSec = 1000.0 * nHashCounter / (GetTimeMillis() - nHPSTimerStart);
                        nHPSTimerStart = GetTimeMillis();
                        nHashCounter = 0;
                        static int64_t nLogTime;
                        if (GetTime() - nLogTime > 30 * 60) {
                            nLogTime = GetTime();
                            LogPrint(BCLog::STAKING, "hashmeter %6.0f khash/s\n", dHashesPerSec / 1000.0);
                        }
                    }
                }
            }

            // Check for stop or if block needs to be rebuilt
            boost::this_thread::interruption_point();
            if (    (g_connman && g_connman->GetNodeCount(CConnman::CONNECTIONS_ALL) == 0 && Params().MiningRequiresPeers()) || // Regtest mode doesn't require peers
                    (pblock->nNonce >= 0xffff0000) ||
                    (mempool.GetTransactionsUpdated() != nTransactionsUpdatedLast && GetTime() - nStart > 60) ||
                    (pindexPrev != chainActive.Tip())
                ) break;

            // Update nTime every few seconds
            UpdateTime(pblock.get(), consensus, pindexPrev);
            if (Params().GetConsensus().fPowAllowMinDifficultyBlocks) {
                // Changing pblock->nTime can change work required on testnet:
                hashTarget.SetCompact(pblock->nBits);
            }

        }
    }
}

void static ThreadBitcoinMiner(void* parg)
{
    boost::this_thread::interruption_point();
    CWallet* pwallet = (CWallet*)parg;
    try {
        BitcoinMiner(pwallet, false);
        boost::this_thread::interruption_point();
    } catch (const boost::thread_interrupted&) {
        LogPrint(BCLog::STAKING, "%s: interrupted\n", __func__);
    } catch (const std::exception& e) {
        LogPrintf("%s: exception: %s\n", __func__, e.what());
    } catch (...) {
        LogPrintf("%s: unknown exception\n", __func__);
    }
    LogPrint(BCLog::STAKING, "%s: exiting\n", __func__);
}

void GenerateBitcoins(bool fGenerate, CWallet* pwallet, int nThreads)
{
    static boost::thread_group* minerThreads = nullptr;
    fGenerateBitcoins = fGenerate;

    if (minerThreads != nullptr) {
        minerThreads->interrupt_all();
        minerThreads->join_all();
        delete minerThreads;
        minerThreads = nullptr;
    }

    // -1 means "all cores" (match -genproclimit semantics).
    if (nThreads < 0) {
        nThreads = std::max(1, GetNumCores());
    }

    if (nThreads == 0 || !fGenerate)
        return;

    minerThreads = new boost::thread_group();
    for (int i = 0; i < nThreads; i++)
        minerThreads->create_thread(std::bind(&ThreadBitcoinMiner, pwallet));
}

void ThreadStakeMinter(CWallet* pwallet)
{
    boost::this_thread::interruption_point();
    if (!pwallet) {
        LogPrintf("ThreadStakeMinter started without a wallet\n");
        return;
    }

    LogPrintf("ThreadStakeMinter started for wallet '%s'\n", pwallet->GetName());
    while (true) {
        try {
            BitcoinMiner(pwallet, true);
            boost::this_thread::interruption_point();
            break;
        } catch (const boost::thread_interrupted&) {
            LogPrint(BCLog::STAKING, "ThreadStakeMinter interrupted for wallet '%s'\n", pwallet->GetName());
            break;
        } catch (const std::exception& e) {
            LogPrintf("ThreadStakeMinter('%s') exception: %s\n", pwallet->GetName(), e.what());
            MilliSleep(2000);
        } catch (...) {
            LogPrintf("ThreadStakeMinter('%s') unknown error\n", pwallet->GetName());
            MilliSleep(2000);
        }
    }
    LogPrintf("ThreadStakeMinter exiting for wallet '%s'\n", pwallet->GetName());
}

#endif // ENABLE_WALLET
