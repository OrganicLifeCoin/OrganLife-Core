// Copyright (c) 2014-2015 The Dash developers
// Copyright (c) 2015-2022 The PIVX Core developers
// Copyright (c) 2026 The OrganicLife Coin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "masternode-payments.h"

#include "budget/budgetmanager.h"
#include "chainparams.h"
#include "evo/deterministicmns.h"
#include "evo/pqmasternode.h"
#include "pqtransaction.h"
#include "spork.h"
#include "tiertwo/tiertwo_sync_state.h"
#include "util/system.h"
#include "utilmoneystr.h"
#include "validation.h"


/** Object for who's going to get paid on which blocks */
CMasternodePayments masternodePayments;

static void SubtractMnPaymentFromCoinstake(CMutableTransaction& txCoinstake, CAmount masternodePayment, int stakerOuts);

bool GetPQMasternodePayment(const CBlockIndex* previous, std::vector<CTxOut>& outputs)
{
    outputs.clear();
    if (!previous) return false;
    LOCK(cs_main);
    const int height = previous->nHeight + 1;
    if (!pq::MasternodesActive(Params(), height)) return true;
    if (!evoDb) return false;
    try {
        pqmn::Index index(*evoDb, Params());
        if (!index.MatchesChainTip(previous)) return false;
        const CAmount reward = GetMasternodePayment(height, GetBlockValue(height, previous->nChainMinted));
        if (reward <= 0) return true;
        uint256 id;
        pqmn::Record payee;
        if (!index.GetPayee(height, id, payee)) return true;
        const CAmount commission = reward * payee.operatorReward / 10000;
        if (reward > commission) outputs.emplace_back(reward - commission, pq::GetScript(payee.payout));
        if (commission > 0) outputs.emplace_back(commission, pq::GetScript(payee.operatorPayout));
        return true;
    } catch (const std::exception&) {
        outputs.clear();
        return false;
    }
}

bool FillPQMasternodePayment(CMutableTransaction& coinbase, CMutableTransaction* coinstake,
                            const CBlockIndex* previous)
{
    std::vector<CTxOut> outputs;
    if (!GetPQMasternodePayment(previous, outputs)) return false;
    if (outputs.empty()) return true;
    CAmount total{0};
    for (const auto& output : outputs) total += output.nValue;
    if (coinstake) {
        const size_t size = coinstake->vout.size();
        if (size < 2 || size > 3 || !coinstake->vout[0].IsEmpty())
            return false;
        const CAmount share = total / (size - 1);
        const CAmount remainder = total % (size - 1);
        for (size_t i = 1; i < size; ++i)
            if (coinstake->vout[i].nValue <= share + (i == size - 1 ? remainder : 0)) return false;
        SubtractMnPaymentFromCoinstake(*coinstake, total, size);
        coinbase.vout = std::move(outputs);
    } else {
        if (coinbase.vout.empty() || coinbase.vout[0].nValue < total) return false;
        coinbase.vout[0].nValue -= total;
        coinbase.vout.insert(coinbase.vout.begin() + 1, outputs.begin(), outputs.end());
    }
    return true;
}

CAmount GetGovernanceCapacity(int nHeight, CAmount nChainMinted, CAmount nBaseIssuance)
{
    const auto& consensus = Params().GetConsensus();
    const CAmount nTotalBudget = g_budgetman.GetTotalBudget(nHeight);
    // Regtest deliberately exercises legacy pre-PoS superblocks (for example
    // at height 144), so keep its historical unrestricted test behavior.
    if (Params().IsRegTestNet()) return consensus.nBudgetCycleAmount;
    if (nTotalBudget <= 0) return 0;
    if (nChainMinted < 0 || nChainMinted > consensus.nMaxMoneyOut) return 0;

    const CAmount nRemainingAfterBase = consensus.nMaxMoneyOut - nChainMinted - nBaseIssuance;
    return nRemainingAfterBase >= nTotalBudget ? nTotalBudget : 0;
}

bool IsBlockValueValid(int nHeight, CAmount& nExpectedValue, CAmount nMinted, CAmount& nBudgetAmt,
                       CAmount nChainMinted, CAmount nRecycledFees)
{
    const Consensus::Params& consensus = Params().GetConsensus();
    if (!Params().IsRegTestNet()) {
        if (nChainMinted < 0 || nChainMinted > consensus.nMaxMoneyOut) return false;
        if (nRecycledFees < 0) return false;
        nExpectedValue = std::min(nExpectedValue, consensus.nMaxMoneyOut - nChainMinted + nRecycledFees);
    }
    const CAmount nBaseExpectedValue = nExpectedValue;
    const CAmount nBaseIssuanceExpected = nBaseExpectedValue - nRecycledFees;
    // Governance payments remain exact. If a complete cycle budget cannot fit
    // below the hard cap, governance issuance stops and ordinary rewards use
    // the remaining supply instead of creating a partial proposal payment.
    const CAmount nGovernanceCapacity = GetGovernanceCapacity(nHeight, nChainMinted, nBaseIssuanceExpected);
    if (Params().SupportsPQ() && pq::PaymentsActive(Params(), nHeight) &&
        consensus.NetworkUpgradeActive(nHeight, Consensus::UPGRADE_V6_1_GOV)) {
        CScript payee;
        uint256 proposalHash;
        CAmount payment{0};
        if (g_budgetman.GetPQPayment(nHeight, payee, payment, proposalHash) &&
            payment > 0 && payment <= nGovernanceCapacity) {
            nBudgetAmt = payment;
            nExpectedValue += payment;
        }
        return nMinted == nExpectedValue;
    }
    bool fUsingBudgetWindowFallback = false;
    if (!g_tiertwo_sync_state.IsSynced()) {
        //there is no budget data to use to check anything
        //super blocks will always be on these blocks, max 100 per budgeting
        if (nHeight % consensus.nBudgetCycleBlocks < 100) {
            nExpectedValue += nGovernanceCapacity;
            fUsingBudgetWindowFallback = true;
        }
    } else {
#ifndef OLC_PQ_DAEMON
        // we're synced and have data so check the budget schedule
        // if the superblock spork is enabled (always enabled on PQ-only chains)
        if (Params().SupportsPQ() || sporkManager.IsSporkActive(SPORK_13_ENABLE_SUPERBLOCKS)) {
            // add current payee amount to the expected block value
            if (g_budgetman.GetExpectedPayeeAmount(nHeight, nBudgetAmt)) {
                if (nGovernanceCapacity > 0 && nBudgetAmt <= nGovernanceCapacity) {
                    nExpectedValue += nBudgetAmt;
                } else {
                    nBudgetAmt = 0;
                }
            }
        }
#endif
    }

    if (nMinted < 0 && consensus.NetworkUpgradeActive(nHeight, Consensus::UPGRADE_V5_3)) {
        return false;
    }

    const std::string& network = Params().NetworkIDString();
    const bool enforceExactMint = (network == CBaseChainParams::MAIN) &&
                                  consensus.NetworkUpgradeActive(nHeight, Consensus::UPGRADE_V6_1_GOV);
    if (enforceExactMint) {
        // During IBD we do not have budget data, so the budget-window fallback is only
        // an upper bound. Exact mint is safe once the actual budget amount is known.
        if (fUsingBudgetWindowFallback) {
            return nMinted >= nBaseExpectedValue && nMinted <= nExpectedValue;
        }
        return nMinted == nExpectedValue;
    }

    return nMinted <= nExpectedValue;
}

bool IsBlockPayeeValid(const CBlock& block, const CBlockIndex* pindexPrev)
{
    int nBlockHeight = pindexPrev->nHeight + 1;
    TrxValidationStatus transactionStatus = TrxValidationStatus::InValid;
    const bool fTierTwoSynced = g_tiertwo_sync_state.IsSynced();
    const bool fGovernanceWindow = nBlockHeight % Params().GetConsensus().nBudgetCycleBlocks < 100;
    const CAmount nBlockValue = GetBlockValue(nBlockHeight, pindexPrev->nChainMinted);
    const CAmount nGovernanceCapacity = GetGovernanceCapacity(nBlockHeight, pindexPrev->nChainMinted, nBlockValue);

    const bool fPayCoinstake = Params().GetConsensus().NetworkUpgradeActive(nBlockHeight, Consensus::UPGRADE_POS) &&
                               !Params().GetConsensus().NetworkUpgradeActive(nBlockHeight, Consensus::UPGRADE_V6_0);
    const CTransaction& txNew = *(fPayCoinstake ? block.vtx[1] : block.vtx[0]);

    // Governance recipients depend on off-chain votes, so they cannot be
    // reconstructed during initial sync. Outside that narrow window the DMN
    // payee is chain-derived and must be enforced even while syncing.
    if (!fTierTwoSynced && fGovernanceWindow) {
        LogPrint(BCLog::MASTERNODE, "Client not synced, deferring governance-window payee check at height %d\n",
                 nBlockHeight);
        return true;
    }

    //check if it's a budget block
    if (fTierTwoSynced && nGovernanceCapacity > 0 &&
            (Params().SupportsPQ() || sporkManager.IsSporkActive(SPORK_13_ENABLE_SUPERBLOCKS))) {
        if (g_budgetman.IsBudgetPaymentBlock(nBlockHeight)) {
            transactionStatus = g_budgetman.IsTransactionValid(txNew, block.GetHash(), nBlockHeight);
            if (transactionStatus == TrxValidationStatus::Valid) {
                return true;
            }

            if (transactionStatus == TrxValidationStatus::InValid) {
                LogPrint(BCLog::MASTERNODE,"Invalid budget payment detected %s\n", txNew.ToString().c_str());
                if (Params().SupportsPQ() || sporkManager.IsSporkActive(SPORK_9_MASTERNODE_BUDGET_ENFORCEMENT))
                    return false;

                LogPrint(BCLog::MASTERNODE,"Budget enforcement is disabled, accepting block\n");
            }
        }
    }

    // If we end here the transaction was either TrxValidationStatus::InValid and Budget enforcement is disabled, or
    // a double budget payment (status = TrxValidationStatus::DoublePayment) was detected, or no/not enough masternode
    // votes (status = TrxValidationStatus::VoteThreshold) for a finalized budget were found
    // In all cases a masternode will get the payment for this block

    //check for masternode payee
    if (masternodePayments.IsTransactionValid(txNew, pindexPrev))
        return true;
    LogPrint(BCLog::MASTERNODE,"Invalid mn payment detected %s\n", txNew.ToString().c_str());

    // OrganicLife post-v6: a block without any determinable payee (empty
    // coinbase) is valid, so the chain can advance before the first
    // masternode registers. Only reject when a payee exists but the payment
    // is missing from the block.
    if (Params().GetConsensus().NetworkUpgradeActive(nBlockHeight, Consensus::UPGRADE_V6_0)) {
        std::vector<CTxOut> vecMnOuts;
        if (!masternodePayments.GetMasternodeTxOuts(pindexPrev, vecMnOuts) || vecMnOuts.empty()) {
            LogPrint(BCLog::MASTERNODE, "No masternode payee determinable at height %d, accepting block\n", nBlockHeight);
            return true;
        }
    }

    if (Params().SupportsPQ() || sporkManager.IsSporkActive(SPORK_8_MASTERNODE_PAYMENT_ENFORCEMENT))
        return false;
    LogPrint(BCLog::MASTERNODE,"Masternode payment enforcement is disabled, accepting block\n");
    return true;
}


void FillBlockPayee(CMutableTransaction& txCoinbase, CMutableTransaction& txCoinstake, const CBlockIndex* pindexPrev, bool fProofOfStake)
{
    const int nHeight = pindexPrev->nHeight + 1;
    const CAmount nBlockValue = GetBlockValue(nHeight, pindexPrev->nChainMinted);
    const CAmount nGovernanceCapacity = GetGovernanceCapacity(nHeight, pindexPrev->nChainMinted, nBlockValue);
    if ((!Params().SupportsPQ() && !sporkManager.IsSporkActive(SPORK_13_ENABLE_SUPERBLOCKS)) ||           // if superblocks are not enabled
            // ... or this is not a superblock
            !g_budgetman.FillBlockPayee(txCoinbase, txCoinstake, nHeight, fProofOfStake,
                                        nBlockValue, nGovernanceCapacity) ) {
        // ... or there's no budget with enough votes, then pay a masternode
        masternodePayments.FillBlockPayee(txCoinbase, txCoinstake, pindexPrev, fProofOfStake);
    }
}

bool CanBuildRequiredMasternodePayment(const CBlockIndex* pindexPrev)
{
    if (!pindexPrev)
        return false;

    if (Params().SupportsPQ() || Params().IsRegTestNet() || (Params().IsTestnet() && !deterministicMNManager))
        return true;

    const int nHeight = pindexPrev->nHeight + 1;
    if (!Params().GetConsensus().NetworkUpgradeActive(nHeight, Consensus::UPGRADE_POS))
        return true;

    const CAmount nBlockValue = GetBlockValue(nHeight, pindexPrev->nChainMinted);
    const CAmount nGovernanceCapacity = GetGovernanceCapacity(nHeight, pindexPrev->nChainMinted, nBlockValue);
    if (sporkManager.IsSporkActive(SPORK_13_ENABLE_SUPERBLOCKS) &&
            nGovernanceCapacity > 0 && g_budgetman.IsBudgetPaymentBlock(nHeight)) {
        CAmount budgetPayment{0};
        if (g_budgetman.GetExpectedPayeeAmount(nHeight, budgetPayment) &&
                budgetPayment > 0 && budgetPayment <= nGovernanceCapacity)
            return true;
    }

    if (GetMasternodePayment(nHeight, nBlockValue) <= 0)
        return true;

    std::vector<CTxOut> vecMnOuts;
    // Testnet accepts an empty coinbase when no masternode payee exists.
    // Allow its background minter to bootstrap under that same rule.
    return masternodePayments.GetMasternodeTxOuts(pindexPrev, vecMnOuts) &&
           (Params().IsTestnet() || !vecMnOuts.empty());
}

std::string GetRequiredPaymentsString(int nBlockHeight)
{
    if ((Params().SupportsPQ() || sporkManager.IsSporkActive(SPORK_13_ENABLE_SUPERBLOCKS)) && g_budgetman.IsBudgetPaymentBlock(nBlockHeight)) {
        return g_budgetman.GetRequiredPaymentsString(nBlockHeight);
    } else {
        return masternodePayments.GetRequiredPaymentsString(nBlockHeight);
    }
}

bool CMasternodePayments::GetMasternodeTxOuts(const CBlockIndex* pindexPrev, std::vector<CTxOut>& voutMasternodePaymentsRet) const
{
    if (!pindexPrev)
        return false;
    if (!deterministicMNManager)
        return Params().IsTestnet();

    if (deterministicMNManager->LegacyMNObsolete(pindexPrev->nHeight + 1)) {
        const CAmount blockValue = GetBlockValue(pindexPrev->nHeight + 1, pindexPrev->nChainMinted);
        CAmount masternodeReward = GetMasternodePayment(pindexPrev->nHeight + 1, blockValue);
        if (masternodeReward <= 0) {
            LogPrint(BCLog::MASTERNODE, "%s: Masternode reward is zero at height %d, skipping payment\n",
                     __func__, pindexPrev->nHeight + 1);
            return true; // No MN payment required if reward is zero
        }
        auto dmnPayee = deterministicMNManager->GetListForBlock(pindexPrev).GetMNPayee();
        if (!dmnPayee) {
            // No determinable DMN payee: no payment. The coinbase stays empty
            // and the block is valid (post-v6 no-payee blocks are allowed so
            // the chain can advance before the first masternode registers).
            LogPrint(BCLog::MASTERNODE, "%s: no DMN payee at height %d, no payment\n",
                     __func__, pindexPrev->nHeight + 1);
            return true;
        }
        CAmount operatorReward = 0;
        if (dmnPayee->nOperatorReward != 0 && !dmnPayee->pdmnState->scriptOperatorPayout.empty()) {
            operatorReward = (masternodeReward * dmnPayee->nOperatorReward) / 10000;
            masternodeReward -= operatorReward;
        }
        if (masternodeReward > 0) {
            voutMasternodePaymentsRet.emplace_back(masternodeReward, dmnPayee->pdmnState->scriptPayout);
        }
        if (operatorReward > 0) {
            voutMasternodePaymentsRet.emplace_back(operatorReward, dmnPayee->pdmnState->scriptOperatorPayout);
        }
        return true;
    }

    // Pre-v6 (regtest only, since mainnet/testnet activate v6 at genesis):
    // the legacy masternode system is gone, so no masternode payment is
    // required at all.
    return true;
}

static void SubtractMnPaymentFromCoinstake(CMutableTransaction& txCoinstake, CAmount masternodePayment, int stakerOuts)
{
    assert (stakerOuts >= 2);
    //subtract mn payment from the stake reward
    if (stakerOuts == 2) {
        // Majority of cases; do it quick and move on
        txCoinstake.vout[1].nValue -= masternodePayment;
    } else {
        // special case, stake is split between (stakerOuts-1) outputs
        unsigned int outputs = stakerOuts-1;
        CAmount mnPaymentSplit = masternodePayment / outputs;
        CAmount mnPaymentRemainder = masternodePayment - (mnPaymentSplit * outputs);
        for (unsigned int j=1; j<=outputs; j++) {
            txCoinstake.vout[j].nValue -= mnPaymentSplit;
        }
        // in case it's not an even division, take the last bit of dust from the last one
        txCoinstake.vout[outputs].nValue -= mnPaymentRemainder;
    }
}

static void EnsureEmptyCoinbaseOutput(CMutableTransaction& txCoinbase)
{
    if (!txCoinbase.vout.empty())
        return;

    txCoinbase.vout.emplace_back();
    txCoinbase.vout[0].SetEmpty();
}

void CMasternodePayments::FillBlockPayee(CMutableTransaction& txCoinbase, CMutableTransaction& txCoinstake, const CBlockIndex* pindexPrev, bool fProofOfStake) const
{
    const int nHeight = pindexPrev->nHeight + 1;
    const bool fPayCoinstake = fProofOfStake && !Params().GetConsensus().NetworkUpgradeActive(nHeight, Consensus::UPGRADE_V6_0);
    const bool fPayCoinbase = fProofOfStake && !fPayCoinstake;

    // Starting from OrganicLife v6.0 masternode and budgets are paid in the coinbase tx.
    // Keep a valid empty coinbase if there is no payee yet on a small or unsynced network.
    if (fPayCoinbase) txCoinbase.vout.clear();

    std::vector<CTxOut> vecMnOuts;
    if (!GetMasternodeTxOuts(pindexPrev, vecMnOuts)) {
        if (fPayCoinbase) EnsureEmptyCoinbaseOutput(txCoinbase);
        return;
    }
    if (vecMnOuts.empty()) {
        if (fPayCoinbase) EnsureEmptyCoinbaseOutput(txCoinbase);
        return;
    }

    const int initial_cstake_outs = txCoinstake.vout.size();

    CAmount masternodePayment{0};
    for (const CTxOut& mnOut: vecMnOuts) {
        // Add the mn payment to the coinstake/coinbase tx
        if (fPayCoinstake) {
            txCoinstake.vout.emplace_back(mnOut);
        } else {
            txCoinbase.vout.emplace_back(mnOut);
        }
        masternodePayment += mnOut.nValue;
        CTxDestination payeeDest;
        ExtractDestination(mnOut.scriptPubKey, payeeDest);
        LogPrint(BCLog::MASTERNODE,"Masternode payment of %s to %s\n", FormatMoney(mnOut.nValue), EncodeDestination(payeeDest));
    }

    // Subtract mn payment value from the block reward
    if (fProofOfStake) {
        SubtractMnPaymentFromCoinstake(txCoinstake, masternodePayment, initial_cstake_outs);
    } else {
        txCoinbase.vout[0].nValue = GetBlockValue(nHeight, pindexPrev->nChainMinted) - masternodePayment;
    }
}

std::string CMasternodePayments::GetRequiredPaymentsString(int nBlockHeight)
{
    if (!deterministicMNManager || !deterministicMNManager->LegacyMNObsolete()) {
        return "Unknown";
    }

    // DMN branch: the payee is derived from the deterministic list.
    const CBlockIndex* pindexTip = GetChainTip();
    if (!pindexTip) return "Unknown";
    auto mnList = deterministicMNManager->GetListAtChainTip();
    const unsigned int nValid = mnList.GetValidMNsCount();
    if (nValid == 0) return "Unknown";

    auto fmtPayees = [](const std::vector<CTxOut>& outs) {
        std::vector<std::string> payees;
        for (const CTxOut& out : outs) {
            CTxDestination dest;
            const std::string& addr = ExtractDestination(out.scriptPubKey, dest)
                                          ? EncodeDestination(dest)
                                          : HexStr(out.scriptPubKey);
            payees.emplace_back(strprintf("%s:0", addr));
        }
        return payees.empty() ? std::string("Unknown") : Join(payees, ",");
    };

    if (nBlockHeight <= pindexTip->nHeight) {
        // Past height: the exact payee of that block.
        const CBlockIndex* pindexPrev = nBlockHeight > 0 ? pindexTip->GetAncestor(nBlockHeight - 1) : nullptr;
        if (!pindexPrev) return "Unknown";
        std::vector<CTxOut> vecMnOuts;
        if (!GetMasternodeTxOuts(pindexPrev, vecMnOuts) || vecMnOuts.empty()) return "Unknown";
        return fmtPayees(vecMnOuts);
    }

    // Future height: the deterministic rotation (least-recently-paid order).
    const auto projected = mnList.GetProjectedMNPayees(nValid);
    const unsigned int pos = (nBlockHeight - pindexTip->nHeight - 1) % nValid;
    const CDeterministicMNCPtr& dmn = projected[pos];
    if (!dmn) return "Unknown";
    std::vector<CTxOut> vecMnOuts;
    CAmount masternodeReward = GetMasternodePayment(nBlockHeight);
    CAmount operatorReward = 0;
    if (dmn->nOperatorReward != 0 && !dmn->pdmnState->scriptOperatorPayout.empty()) {
        operatorReward = (masternodeReward * dmn->nOperatorReward) / 10000;
        masternodeReward -= operatorReward;
    }
    if (masternodeReward > 0) vecMnOuts.emplace_back(masternodeReward, dmn->pdmnState->scriptPayout);
    if (operatorReward > 0) vecMnOuts.emplace_back(operatorReward, dmn->pdmnState->scriptOperatorPayout);
    return fmtPayees(vecMnOuts);
}

bool CMasternodePayments::IsTransactionValid(const CTransaction& txNew, const CBlockIndex* pindexPrev)
{
    const int nBlockHeight = pindexPrev->nHeight + 1;
    if (!deterministicMNManager) return Params().SupportsPQ() || Params().IsTestnet();
    if (deterministicMNManager->LegacyMNObsolete(nBlockHeight)) {
        std::vector<CTxOut> vecMnOuts;
        if (!GetMasternodeTxOuts(pindexPrev, vecMnOuts)) {
            // No masternode scheduled to be paid.
            return true;
        }

        for (const CTxOut& o : vecMnOuts) {
            if (std::find(txNew.vout.begin(), txNew.vout.end(), o) == txNew.vout.end()) {
                CTxDestination mnDest;
                const std::string& payee = ExtractDestination(o.scriptPubKey, mnDest) ? EncodeDestination(mnDest)
                                                                                      : HexStr(o.scriptPubKey);
                LogPrint(BCLog::MASTERNODE, "%s: Failed to find expected payee %s in block at height %d (tx %s)\n",
                                            __func__, payee, pindexPrev->nHeight + 1, txNew.GetHash().ToString());
                return false;
            }
        }
        // all the expected payees have been found in txNew outputs
        return true;
    }

    // Pre-v6 (regtest only, since mainnet/testnet activate v6 at genesis):
    // the legacy masternode system is gone, so no payment is required.
    return true;
}

bool IsCoinbaseValueValid(const CTransactionRef& tx, CAmount nBudgetAmt, CValidationState& _state, const CBlockIndex* pindexPrev)
{
    assert(tx->IsCoinBase());
    assert(pindexPrev);
    const int nHeight = pindexPrev->nHeight + 1;
    const CAmount nCBaseOutAmt = tx->GetValueOut();
    if (nBudgetAmt > 0) {
        // Superblock
        if (nCBaseOutAmt != nBudgetAmt) {
            const std::string strError = strprintf("%s: invalid coinbase payment for budget (%s vs expected=%s)",
                                                   __func__, FormatMoney(nCBaseOutAmt), FormatMoney(nBudgetAmt));
            return _state.DoS(100, error("%s", strError.c_str()), REJECT_INVALID, "bad-superblock-cb-amt");
        }
        return true;
    }

    // Regular block. The exact payee cannot be reconstructed while tier-two
    // data is still syncing, but the required total payment amount is known.
    const CAmount blockValue = GetBlockValue(nHeight, pindexPrev->nChainMinted);
    const CAmount requiredMasternodePayment = GetMasternodePayment(nHeight, blockValue);
    if (!g_tiertwo_sync_state.IsSynced()) {
        // Either the expected total payment, or nothing at all when no payee
        // is determinable yet (small or unsynced network: FillBlockPayee keeps
        // a valid empty coinbase).
        if (requiredMasternodePayment > 0 && nCBaseOutAmt != requiredMasternodePayment && nCBaseOutAmt != 0) {
            const std::string strError = strprintf("%s: invalid coinbase payment while masternode payee is syncing (%s vs expected=%s)",
                                                   __func__, FormatMoney(nCBaseOutAmt), FormatMoney(requiredMasternodePayment));
            return _state.DoS(100, error("%s", strError.c_str()), REJECT_INVALID, "bad-cb-amt");
        }
        return true;
    }

    std::vector<CTxOut> vecMnOuts;
    const bool havePayee = masternodePayments.GetMasternodeTxOuts(pindexPrev, vecMnOuts);
    if (!havePayee || vecMnOuts.empty()) {
        // No payee determinable (no masternodes yet): an empty coinbase is
        // valid, so the chain can advance and the first masternodes can
        // register (OrganicLife post-v6 design decision).
        const CAmount expectedCoinbase = 0;
        if (nCBaseOutAmt != expectedCoinbase) {
            const std::string strError = strprintf("%s: invalid coinbase payment without masternode payee (%s vs expected=%s)",
                                                   __func__, FormatMoney(nCBaseOutAmt), FormatMoney(expectedCoinbase));
            return _state.DoS(100, error("%s", strError.c_str()), REJECT_INVALID, "bad-cb-amt");
        }
        return true;
    }

    CAmount nMnAmt = 0;
    for (const CTxOut& out : vecMnOuts) {
        nMnAmt += out.nValue;
    }
    // if enforcement is disabled, there could be no masternode payment
    bool sporkEnforced = sporkManager.IsSporkActive(SPORK_8_MASTERNODE_PAYMENT_ENFORCEMENT);
    const std::string strError = strprintf("%s: invalid coinbase payment for masternode (%s vs expected=%s)",
                                           __func__, FormatMoney(nCBaseOutAmt), FormatMoney(nMnAmt));

    if (sporkEnforced && nCBaseOutAmt != nMnAmt) {
        return _state.DoS(100, error("%s", strError.c_str()), REJECT_INVALID, "bad-cb-amt");
    }
    if (!sporkEnforced && nCBaseOutAmt > nMnAmt) {
        return _state.DoS(100, error("%s", strError.c_str()), REJECT_INVALID, "bad-cb-amt-spork8-disabled");
    }
    return true;
}
