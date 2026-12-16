// Copyright (c) 2011-2014 The Bitcoin developers
// Copyright (c) 2014-2015 The Dash developers
// Copyright (c) 2015-2022 The PIVX Core developers
// Copyright (c) 2026 The OrganicLife Coin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "transactionrecord.h"

#include "chainparams.h"
#include "key_io.h"
#include "budget/budgetproposal.h"
#include "pqaddress.h"
#include "pqtransaction.h"
#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
#include <pqshielded.h>
#endif
#include "sapling/key_io_sapling.h"
#include "validation.h"
#include "wallet/wallet.h"

#include <algorithm>
#include <stdint.h>

std::string TransactionRecord::getValueOrReturnEmpty(const std::map<std::string, std::string>& mapValue, const std::string& key)
{
    const auto& it = mapValue.find(key);
    return it != mapValue.end() ? it->second : "";
}

bool TransactionRecord::TryExtractProposalName(const std::string& proposalHex, std::string& proposalNameOut)
{
    if (proposalHex.empty()) {
        return false;
    }

    const std::vector<unsigned char> vec = ParseHex(proposalHex);
    if (vec.empty()) {
        return false;
    }

    try {
        CDataStream ss(vec, SER_DISK, CLIENT_VERSION);
        CBudgetProposal proposal;
        ss >> proposal;
        proposalNameOut = proposal.GetName();
        return true;
    } catch (const std::exception& e) {
        LogPrint(BCLog::QT, "Ignoring malformed proposal metadata: %s\n", e.what());
    }
    return false;
}

TransactionRecord::Type TransactionRecord::classifyCoinbaseCredit(int blockHeight, const CAmount& credit)
{
    if (credit <= 0 || !Params().GetConsensus().NetworkUpgradeActive(blockHeight, Consensus::UPGRADE_V6_0)) {
        return TransactionRecord::Generated;
    }

    const CAmount mnReward = GetMasternodePayment(blockHeight);
    if (mnReward <= 0) {
        return TransactionRecord::Generated;
    }

    // Under OrganicLife's permanent legacy-MN policy, V6 coinbase credits are either
    // the fixed masternode reward or a governance payout larger than that reward.
    if (credit == mnReward) {
        return TransactionRecord::MNReward;
    }
    if (credit > mnReward) {
        return TransactionRecord::BudgetPayment;
    }
    return TransactionRecord::Generated;
}

bool TransactionRecord::decomposeCoinStake(const CWallet* wallet, const CWalletTx& wtx,
        const CAmount& nCredit, const CAmount& nDebit,
        std::vector<TransactionRecord>& parts)
{
    // Return if it's not a coinstake
    if (!wtx.IsCoinStake()) {
        return false;
    }

    const uint256& hash = wtx.GetHash();
    const int nIndexMN = (int)wtx.tx->vout.size() - 1;
    CAmount mnCredit{0};
    bool hasMNReward = false;
    std::string mnAddress;
    bool isBudgetPayment = false;

    // In legacy PoS flow, the masternode reward is the last coinstake output.
    // Split it out so stake and MN rewards are represented independently in the UI/chart.
    if (nIndexMN >= 2) {
        const CTxOut& mnOut = wtx.tx->vout[nIndexMN];
        isminetype mnMine = wallet->IsMine(mnOut);
        if (mnMine) {
            const int nHeight = wtx.m_confirm.block_height;
            const CAmount expectedMNReward = GetMasternodePayment(nHeight);

            // For local coinstake decomposition, only split out the canonical MN reward output.
            // This avoids misclassifying stake-split outputs in non-enforced/edge scenarios.
            if (mnOut.nValue > expectedMNReward) {
                mnMine = ISMINE_NO;
            }
        }
        if (mnMine) {
            CTxDestination destMN;
            if (ExtractDestination(mnOut.scriptPubKey, destMN)) {
                mnAddress = EncodeDestination(destMN);
            }
            mnCredit = mnOut.nValue;
            hasMNReward = true;
        }
    }

    TransactionRecord sub(hash, wtx.GetTxTime(), wtx.tx->GetTotalSize());
    bool hasStakePart = false;

    if (isminetype mine = wallet->IsMine(wtx.tx->vout[1])) {
        // Check for cold stakes.
        if (wtx.tx->HasP2CSOutputs()) {
            sub.credit = nCredit - mnCredit;
            sub.debit = -nDebit;
            loadHotOrColdStakeOrContract(wallet, wtx, sub);
            hasStakePart = true;
        } else {
            // Stake reward
            CTxDestination address;
            if (!ExtractDestination(wtx.tx->vout[1].scriptPubKey, address))
                return true;

            sub.involvesWatchAddress = mine & ISMINE_WATCH_ONLY;
            sub.type = TransactionRecord::StakeMint;
            sub.address = EncodeDestination(address);
            sub.credit = nCredit - nDebit - mnCredit;
            hasStakePart = true;
        }
    } else {
        //Masternode reward
        CTxDestination destMN;
        if (ExtractDestination(wtx.tx->vout[nIndexMN].scriptPubKey, destMN) && (mine = IsMine(*wallet, destMN)) ) {
            sub.involvesWatchAddress = mine & ISMINE_WATCH_ONLY;
            sub.address = EncodeDestination(destMN);
            sub.credit = wtx.tx->vout[nIndexMN].nValue;
            // Simple way to differentiate budget payments from MN rewards.
            int nHeight = wtx.m_confirm.block_height;
            CAmount mn_reward = GetMasternodePayment(nHeight);
            sub.type = sub.credit > mn_reward ? TransactionRecord::BudgetPayment : TransactionRecord::MNReward;
            hasMNReward = true;
            mnCredit = sub.credit;
            mnAddress = sub.address;
            isBudgetPayment = sub.type == TransactionRecord::BudgetPayment;
        }
    }

    if (hasStakePart) {
        sub.sortBlockHeight = wtx.m_confirm.block_height;
        parts.push_back(sub);
    }
    if (hasMNReward) {
        TransactionRecord mnSub(hash, wtx.GetTxTime(), wtx.tx->GetTotalSize());
        mnSub.address = mnAddress;
        mnSub.credit = mnCredit;
        mnSub.type = isBudgetPayment ? TransactionRecord::BudgetPayment : TransactionRecord::MNReward;
        mnSub.idx = nIndexMN;
        mnSub.sortBlockHeight = wtx.m_confirm.block_height;
        parts.push_back(mnSub);
    }
    return true;
}

bool TransactionRecord::decomposeP2CS(const CWallet* wallet, const CWalletTx& wtx,
                                           const CAmount& nCredit, const CAmount& nDebit,
                                           std::vector<TransactionRecord>& parts)
{
    if (wtx.tx->HasP2CSOutputs()) {
        // Delegate tx.
        TransactionRecord sub(wtx.GetHash(), wtx.GetTxTime(), wtx.tx->GetTotalSize());
        sub.credit = nCredit;
        sub.debit = -nDebit;
        loadHotOrColdStakeOrContract(wallet, wtx, sub, true);
        parts.push_back(sub);
        return true;
    } else if (wtx.HasP2CSInputs()) {
        // Delegation unlocked
        TransactionRecord sub(wtx.GetHash(), wtx.GetTxTime(), wtx.tx->GetTotalSize());
        loadUnlockColdStake(wallet, wtx, sub);
        parts.push_back(sub);
        return true;
    }
    return false;
}

/**
 * Decompose a credit transaction into a record for each received output.
 */
bool TransactionRecord::decomposeCreditTransaction(const CWallet* wallet, const CWalletTx& wtx, std::vector<TransactionRecord>& parts)
{
    TransactionRecord sub(wtx.GetHash(), wtx.GetTxTime(), wtx.tx->GetTotalSize());
    for (unsigned int nOut = 0; nOut < wtx.tx->vout.size(); nOut++) {
        const CTxOut& txout = wtx.tx->vout[nOut];
        isminetype mine = wallet->IsMine(txout);
        if (mine) {
            CTxDestination address;
            sub.idx = (int) nOut; // vout index
            sub.credit = txout.nValue;
            sub.involvesWatchAddress = mine & ISMINE_WATCH_ONLY;
            if (ExtractDestination(txout.scriptPubKey, address) && IsMine(*wallet, address)) {
                // Received by OrganicLife Address
                sub.type = TransactionRecord::RecvWithAddress;
                sub.address = EncodeDestination(address);
            } else {
                // Received by IP connection (deprecated features), or a multisignature or other non-simple transaction
                sub.type = TransactionRecord::RecvFromOther;
                sub.address = getValueOrReturnEmpty(wtx.mapValue, "from");
            }
            if (wtx.IsCoinBase()) {
                sub.type = classifyCoinbaseCredit(wtx.m_confirm.block_height, sub.credit);
            }

            parts.push_back(sub);
        }
    }

    if (wtx.tx->hasSaplingData()) {
        auto sspkm = wallet->GetSaplingScriptPubKeyMan();
        for (int i = 0; i < (int) wtx.tx->sapData->vShieldedOutput.size(); ++i) {
            SaplingOutPoint out(sub.hash, i);
            auto opAddr = sspkm->GetOutPointAddress(wtx, out);
            if (opAddr) {
                // skip it if change
                if (sspkm->IsNoteSaplingChange(out, *opAddr)) {
                    continue;
                }

                sub.address = (opAddr) ? KeyIO::EncodePaymentAddress(*opAddr) : "";
                sub.type = TransactionRecord::RecvWithShieldedAddress;
                sub.credit = sspkm->GetOutPointValue(wtx, out);
                sub.memo = sspkm->GetOutPointMemo(wtx, out);
                if (sub.memo && !sub.memo->empty()) {
                    sub.type = TransactionRecord::RecvWithShieldedAddressMemo;
                }
                sub.idx = i;
                parts.push_back(sub);
            }
        }
    }

    return true;
}

bool TransactionRecord::decomposeSendToSelfTransaction(const CWalletTx& wtx, const CAmount& nCredit,
                                                       const CAmount& nDebit, bool involvesWatchAddress,
                                                       std::vector<TransactionRecord>& parts, const CWallet* wallet)
{
    // Payment to self tx is presented as a single record.
    TransactionRecord sub(wtx.GetHash(), wtx.GetTxTime(), wtx.tx->GetTotalSize());
    sub.address = "";
    CAmount nChange = wtx.GetChange();
    if (!wtx.tx->hasSaplingData()) {
        sub.type = TransactionRecord::SendToSelf;
        // Label for payment to self
        CTxDestination address;
        if (ExtractDestination(wtx.tx->vout[0].scriptPubKey, address)) {
            sub.address = EncodeDestination(address);
        }
    } else {
        // we know that all of the inputs and outputs are mine and that have shielded data.
        // Let's see if only have transparent inputs, so we know that this is a
        // transparent -> shield transaction
        const auto& sspkm = wallet->GetSaplingScriptPubKeyMan();
        if (wtx.tx->sapData->vShieldedSpend.empty()) {
            sub.type = TransactionRecord::SendToSelfShieldedAddress;
            sub.shieldedCredit = wtx.GetCredit(ISMINE_SPENDABLE_SHIELDED);
            nChange += wtx.GetShieldedChange();

            SaplingOutPoint out(sub.hash, 0);
            auto opAddr = sspkm->GetOutPointAddress(wtx, out);
            if (opAddr) {
                sub.address = KeyIO::EncodePaymentAddress(*opAddr);
            }
            sub.memo = sspkm->GetOutPointMemo(wtx, out);
        } else {
            // we know that the inputs are shielded now, let's see if
            // if we have transparent outputs. if we have then we are converting back coins,
            // from shield to transparent
            if (!wtx.tx->vout.empty()) {
                sub.type = TransactionRecord::SendToSelfShieldToTransparent;
                // Label for payment to self
                CTxDestination address;
                if (ExtractDestination(wtx.tx->vout[0].scriptPubKey, address)) {
                    sub.address = EncodeDestination(address);
                }
                // little hack to show the correct amount
                sub.shieldedCredit = wtx.GetCredit(ISMINE_SPENDABLE_TRANSPARENT);
            } else {
                // we know that the outputs are only shield, this is purely a change address tx.
                // show only the fee and eventually the memo (that for self s->s txs is put at 0 position).
                sub.type = TransactionRecord::SendToSelfShieldToShieldChangeAddress;
                SaplingOutPoint out(sub.hash, 0);
                sub.memo = sspkm->GetOutPointMemo(wtx, out);
            }
        }
    }

    sub.debit = -(nDebit - nChange);
    sub.credit = nCredit - nChange;
    sub.involvesWatchAddress = involvesWatchAddress;
    parts.push_back(sub);
    return true;
}

bool TransactionRecord::decomposeShieldedDebitTransaction(const CWallet* wallet, const CWalletTx& wtx, CAmount nTxFee,
                                                          bool involvesWatchAddress, std::vector<TransactionRecord>& parts)
{
    // Return early if there are no outputs.
    if (!wtx.tx->sapData || wtx.tx->sapData->vShieldedOutput.empty()) {
        return false;
    }

    TransactionRecord sub(wtx.GetHash(), wtx.GetTxTime(), wtx.tx->GetTotalSize());
    auto sspkm = wallet->GetSaplingScriptPubKeyMan();
    for (int i = 0; i < (int) wtx.tx->sapData->vShieldedOutput.size(); ++i) {
        SaplingOutPoint out(sub.hash, i);
        auto opAddr = sspkm->GetOutPointAddress(wtx, out);
        // skip change
        if (!opAddr || sspkm->IsNoteSaplingChange(out, *opAddr)) {
            continue;
        }
        sub.idx = i;
        sub.involvesWatchAddress = involvesWatchAddress;
        sub.type = TransactionRecord::SendToShielded;
        sub.address = KeyIO::EncodePaymentAddress(*opAddr);
        sub.memo = sspkm->GetOutPointMemo(wtx, out);
        CAmount nValue = sspkm->GetOutPointValue(wtx, out);
        /* Add fee to first output */
        if (nTxFee > 0) {
            nValue += nTxFee;
            nTxFee = 0;
        }
        sub.debit = -nValue;
        parts.push_back(sub);
    }
    return true;
}

/**
 * Decompose wtx outputs in records.
 */
bool TransactionRecord::decomposeDebitTransaction(const CWallet* wallet, const CWalletTx& wtx,
                                                  const CAmount& nDebit, bool involvesWatchAddress,
                                                  std::vector<TransactionRecord>& parts)
{
    // Return early if there are no outputs.
    if (wtx.tx->vout.empty() && (!wtx.tx->sapData || wtx.tx->sapData->vShieldedOutput.empty())) {
        return false;
    }

    // GetValueOut is the sum of transparent outs and negative sapValueBalance (shielded outs minus shielded spends).
    // Therefore to get the sum of the whole outputs of the tx, must re-add the shielded inputs spent to it
    CAmount nTxFee = nDebit - (wtx.tx->GetValueOut() + wtx.GetDebit(ISMINE_SPENDABLE_SHIELDED | ISMINE_WATCH_ONLY_SHIELDED));
    unsigned int txSize = wtx.tx->GetTotalSize();
    const uint256& txHash = wtx.GetHash();
    const int64_t txTime = wtx.GetTxTime();

    for (unsigned int nOut = 0; nOut < wtx.tx->vout.size(); nOut++) {
        const CTxOut& txout = wtx.tx->vout[nOut];

        if (wallet->IsMine(txout)) {
            // Ignore parts sent to self, as this is usually the change
            // from a transaction sent back to our own address.
            continue;
        }

        // Create record
        TransactionRecord sub(txHash, txTime, txSize);
        sub.idx = (int) nOut;
        sub.involvesWatchAddress = involvesWatchAddress;

        CTxDestination address;
        if (ExtractDestination(txout.scriptPubKey, address)) {
            // Sent to OrganicLife Address
            sub.type = TransactionRecord::SendToAddress;
            sub.address = EncodeDestination(address);
        } else {
            // Sent to IP, or other non-address transaction like OP_EVAL
            sub.type = TransactionRecord::SendToOther;
            sub.address = getValueOrReturnEmpty(wtx.mapValue, "to");
            if (sub.address.empty() && txout.scriptPubKey.StartsWithOpcode(OP_RETURN)) {
                sub.type = TransactionRecord::SendToNobody;
                // Burned PIVs, op_return could be for a kind of data stored there. For now, support UTF8 comments.
                std::string comment = wtx.GetComment();
                if (!comment.empty() && IsValidUTF8(comment)) {
                    sub.address = comment;
                }
                // Check if this is a budget proposal fee (future: encapsulate functionality inside wallet/governanceModel)
                std::string prop = getValueOrReturnEmpty(wtx.mapValue, "proposal");
                std::string proposalName;
                if (TryExtractProposalName(prop, proposalName)) {
                    sub.address = "Proposal: " + proposalName;
                }
                // future: could expand this to support base64 or hex encoded messages
            }
        }

        CAmount nValue = txout.nValue;
        /* Add fee to first output */
        if (nTxFee > 0) {
            nValue += nTxFee;
            nTxFee = 0;
        }
        sub.debit = -nValue;

        parts.push_back(sub);
    }

    // Decompose shielded debit
    return decomposeShieldedDebitTransaction(wallet, wtx, nTxFee, involvesWatchAddress, parts) || !parts.empty();
}

// Check whether all the shielded inputs and outputs are from and send to this wallet
std::pair<bool, bool> areInputsAndOutputsFromAndToMe(const CWalletTx& wtx, SaplingScriptPubKeyMan* sspkm, bool& involvesWatchAddress)
{
    if (!wtx.tx->sapData) return std::make_pair(true, true);

    // Check if all the shielded spends are from me
    bool allShieldedSpendsFromMe = true;
    for (const auto& spend : wtx.tx->sapData->vShieldedSpend) {
        if (!sspkm->IsSaplingNullifierFromMe(spend.nullifier)) {
            allShieldedSpendsFromMe = false;
            break;
        }
    }

    // Check if all the shielded outputs are to me
    bool allShieldedOutToMe = true;
    for (int i = 0; i < (int) wtx.tx->sapData->vShieldedOutput.size(); ++i) {
        SaplingOutPoint op(wtx.GetHash(), i);
        isminetype mine = sspkm->IsMine(wtx, op);
        if (mine & ISMINE_WATCH_ONLY_SHIELDED) involvesWatchAddress = true;
        if (mine != ISMINE_SPENDABLE_SHIELDED) allShieldedOutToMe = false;
    }

    return std::make_pair(allShieldedSpendsFromMe, allShieldedOutToMe);
}

/*
 * Decompose CWallet transaction to model transaction records.
 */
std::vector<TransactionRecord> TransactionRecord::decomposeTransaction(const CWallet* wallet, const CWalletTx& wtx)
{
    std::vector<TransactionRecord> parts;
    if (wtx.IsCoinBase() && wtx.tx->nType != CTransaction::PQ) {
        for (size_t i = 0; i < wtx.tx->vout.size(); ++i) {
            const auto& output = wtx.tx->vout[i];
            pq::KeyID id;
            if (!pq::ExtractID(output.scriptPubKey, id) || !wallet->IsPQMine(output)) continue;
            TransactionRecord sub(wtx.GetHash(), wtx.GetTxTime(), wtx.tx->GetTotalSize());
            sub.type = classifyCoinbaseCredit(wtx.m_confirm.block_height, output.nValue);
            sub.credit = output.nValue;
            sub.idx = static_cast<int>(i);
            sub.address = pq::EncodeAddress(id, Params().NetworkIDString());
            parts.push_back(sub);
        }
        if (!parts.empty()) {
            decomposeCreditTransaction(wallet, wtx, parts);
            return parts;
        }
    }
    if (wtx.tx->nType == CTransaction::PQ) {
        CAmount pqCredit = 0;
        CAmount pqDebit = 0;
        std::string ownedAddress;
        std::string externalAddress;
        for (const CTxOut& output : wtx.tx->vout) {
            pq::KeyID id;
            if (!pq::ExtractID(output.scriptPubKey, id)) continue;
            const std::string address = pq::EncodeAddress(id, Params().NetworkIDString());
            if (wallet->IsPQMine(output)) {
                pqCredit += output.nValue;
                if (ownedAddress.empty()) ownedAddress = address;
            } else if (externalAddress.empty()) {
                externalAddress = address;
            }
        }
        for (const CTxIn& input : wtx.tx->vin) {
            const CWalletTx* previous = wallet->GetWalletTx(input.prevout.hash);
            if (!previous || input.prevout.n >= previous->tx->vout.size()) continue;
            const CTxOut& output = previous->tx->vout[input.prevout.n];
            if (wallet->IsPQMine(output)) pqDebit += output.nValue;
        }

        TransactionRecord record(wtx.GetHash(), wtx.GetTxTime(), wtx.tx->GetTotalSize());
#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
        if (pqshielded::IsExperiment(*wtx.tx)) {
            pqshielded::Payload payload;
            pqshielded::PublicStatement statement;
            if (!pqshielded::DecodePayload(*wtx.tx, payload) ||
                !pqshielded::DecodePublicStatement(payload.statement, statement)) return parts;
            std::string reason;
            std::vector<pqshwallet::Note> notes;
            // Do not infer a private balance from public effects when locked.
            if (!wallet->FindPQShieldedNotes(*wtx.tx, notes, reason)) return parts;
            for (const auto& note : notes) {
                pqCredit += note.value;
                if (ownedAddress.empty()) ownedAddress = pqshwallet::EncodeAddress(note.recipient);
            }
            CAmount shieldedDebit = 0;
            if (!wallet->GetPQShieldedDebit(statement.nullifiers, shieldedDebit)) return parts;
            pqDebit += shieldedDebit;
            if (!pqCredit && !pqDebit) return parts;
            record.credit = pqCredit;
            record.debit = -pqDebit;
            record.address = externalAddress.empty() ? ownedAddress : externalAddress;
            if (statement.action == 0 && pqDebit) {
                record.type = !notes.empty() ? TransactionRecord::SendToSelfShieldedAddress : TransactionRecord::SendToShielded;
            } else if (statement.action == 2) record.type = pqDebit ? TransactionRecord::SendToAddress : TransactionRecord::RecvWithAddress;
            else record.type = pqDebit ? TransactionRecord::SendToShielded : TransactionRecord::RecvWithShieldedAddress;
            parts.push_back(record);
            return parts;
        }
#endif
        if (wtx.IsCoinStake()) {
            record.type = TransactionRecord::StakeMint;
            record.address = ownedAddress;
            record.credit = pqCredit - pqDebit;
        } else if (pqDebit > 0 && externalAddress.empty()) {
            record.type = TransactionRecord::SendToSelf;
            record.address = ownedAddress;
            record.debit = -pqDebit;
            record.credit = pqCredit;
        } else if (pqDebit > 0) {
            record.type = TransactionRecord::SendToAddress;
            record.address = externalAddress;
            record.debit = -(pqDebit - pqCredit);
        } else if (pqCredit > 0) {
            record.type = TransactionRecord::RecvWithAddress;
            record.address = ownedAddress;
            record.credit = pqCredit;
        }
        if (record.debit != 0 || record.credit != 0) parts.push_back(record);
        return parts;
    }
    CAmount nCredit = wtx.GetCredit(ISMINE_ALL);
    CAmount nDebit = wtx.GetDebit(ISMINE_ALL);

    // Decompose coinstake if needed (if it's not a coinstake, the method will no perform any action).
    if (decomposeCoinStake(wallet, wtx, nCredit, nDebit, parts)) {
        return parts;
    }

    // Decompose cold staking related transactions (with the exception of cold stakes that are decoupled in decomposeCoinStake)
    // future: merge this flow with the 'credit/debit decomposing flow'.
    if (decomposeP2CS(wallet, wtx, nCredit, nDebit, parts)) {
        return parts;
    }

    // Credit/Debit decomposing flow
    CAmount nNet = nCredit - nDebit;

    // Check if the tx is credit and decompose it.
    if (nNet > 0) {
        // Decouple credit tx
        if (decomposeCreditTransaction(wallet, wtx, parts)) {
            return parts;
        }
    }

    auto sspkm = wallet->GetSaplingScriptPubKeyMan();
    // As the tx is not credit, need to check if all the inputs and outputs are from and to this wallet.
    // If it's true, then it's a sendToSelf. If not, then it's an outgoing tx.

    bool involvesWatchAddress = false;
    isminetype fAllFromMe = ISMINE_SPENDABLE;
    for (const CTxIn& txin : wtx.tx->vin) {
        isminetype mine = wallet->IsMine(txin);
        if (mine & ISMINE_WATCH_ONLY) involvesWatchAddress = true;
        if (fAllFromMe > mine) fAllFromMe = mine;
    }

    isminetype fAllToMe = ISMINE_SPENDABLE;
    for (const CTxOut& txout : wtx.tx->vout) {
        isminetype mine = wallet->IsMine(txout);
        if (mine & ISMINE_WATCH_ONLY) involvesWatchAddress = true;
        if (fAllToMe > mine) fAllToMe = mine;
    }

    // Check whether all the shielded spends/outputs are from or to me.
    bool allShieldedSpendsFromMe, allShieldedOutToMe = true;
    std::tie(allShieldedSpendsFromMe, allShieldedOutToMe) =
            areInputsAndOutputsFromAndToMe(wtx, sspkm, involvesWatchAddress);

    // Check if this tx is purely a payment to self.
    if (fAllFromMe && fAllToMe && allShieldedOutToMe && allShieldedSpendsFromMe) {
        // Single record for sendToSelf.
        if (decomposeSendToSelfTransaction(wtx, nCredit, nDebit, involvesWatchAddress, parts, wallet)) {
            return parts;
        }
    }

    // Check if the tx is debit and decompose it.
    if (fAllFromMe) {
        if (decomposeDebitTransaction(wallet, wtx, nDebit, involvesWatchAddress, parts)) {
            return parts;
        }
    }

    // Check if wasn't able to decompose the transaction
    if (parts.empty()) {
        // if we get to this point, we have a mixed debit transaction, can't break down payees.
        TransactionRecord record(wtx.GetHash(), wtx.GetTxTime(), wtx.tx->GetTotalSize(), TransactionRecord::Other, "", nNet,
                                 0);
        record.involvesWatchAddress = involvesWatchAddress;
        parts.push_back(record);
    }
    return parts;
}

bool ExtractAddress(const CScript& scriptPubKey, bool fColdStake, std::string& addressStr) {
    CTxDestination address;
    if (!ExtractDestination(scriptPubKey, address, fColdStake)) {
        // this shouldn't happen..
        addressStr = "No available address";
        return false;
    } else {
        addressStr = EncodeDestination(
                address,
                (fColdStake ? CChainParams::STAKING_ADDRESS : CChainParams::PUBKEY_ADDRESS)
        );
        return true;
    }
}

void TransactionRecord::loadUnlockColdStake(const CWallet* wallet, const CWalletTx& wtx, TransactionRecord& record)
{
    record.involvesWatchAddress = false;

    // Get the p2cs
    const CScript* p2csScript = nullptr;
    bool isSpendable = false;

    for (const auto &input : wtx.tx->vin) {
        const CWalletTx* tx = wallet->GetWalletTx(input.prevout.hash);
        if (tx && tx->tx->vout[input.prevout.n].scriptPubKey.IsPayToColdStaking()) {
            p2csScript = &tx->tx->vout[input.prevout.n].scriptPubKey;
            isSpendable = wallet->IsMine(input) & ISMINE_SPENDABLE_ALL;
            break;
        }
    }

    if (isSpendable) {
        // owner unlocked the cold stake
        record.type = TransactionRecord::P2CSUnlockOwner;
        record.debit = -(wtx.GetStakeDelegationDebit());
        record.credit = wtx.GetCredit(ISMINE_ALL);
    } else {
        // hot node watching the unlock
        record.type = TransactionRecord::P2CSUnlockStaker;
        record.debit = -(wtx.GetColdStakingDebit());
        record.credit = -(wtx.GetColdStakingCredit());
    }

    // Extract and set the owner address
    if (p2csScript) {
        ExtractAddress(*p2csScript, false, record.address);
    }
}

void TransactionRecord::loadHotOrColdStakeOrContract(
        const CWallet* wallet,
        const CWalletTx& wtx,
        TransactionRecord& record,
        bool isContract)
{
    record.involvesWatchAddress = false;

    // Get the p2cs
    CTxOut p2csUtxo;
    for (const auto & txout : wtx.tx->vout) {
        if (txout.scriptPubKey.IsPayToColdStaking()) {
            p2csUtxo = txout;
            break;
        }
    }

    bool isSpendable = (wallet->IsMine(p2csUtxo) & ISMINE_SPENDABLE_DELEGATED);
    bool isFromMe = wallet->IsFromMe(wtx.tx);

    if (isContract) {
        if (isSpendable && isFromMe) {
            // Wallet delegating balance
            record.type = TransactionRecord::P2CSDelegationSentOwner;
        } else if (isFromMe){
            // Wallet delegating balance and transferring ownership
            record.type = TransactionRecord::P2CSDelegationSent;
        } else {
            // Wallet receiving a delegation
            record.type = TransactionRecord::P2CSDelegation;
        }
    } else {
        // Stake
        if (isSpendable) {
            // Offline wallet receiving an stake due a delegation
            record.type = TransactionRecord::StakeDelegated;
            record.credit = wtx.GetCredit(ISMINE_SPENDABLE_DELEGATED);
            record.debit = -(wtx.GetDebit(ISMINE_SPENDABLE_DELEGATED));
        } else {
            // Online wallet receiving an stake due a received utxo delegation that won a block.
            record.type = TransactionRecord::StakeHot;
        }
    }

    // Extract and set the owner address
    ExtractAddress(p2csUtxo.scriptPubKey, false, record.address);
}

void TransactionRecord::updateStatus(const CWalletTx& wtx, int chainHeight)
{
    // Determine transaction status

    // Update time if needed
    int64_t nTxTime = wtx.GetTxTime();
    if (time != nTxTime) time = nTxTime;

    // Sort order, unrecorded transactions sort to the top
    status.sortKey = strprintf("%010d-%01d-%010u-%03d",
        wtx.m_confirm.block_height,
        ((wtx.IsCoinBase() || wtx.IsCoinStake()) ? 1 : 0),
        time,
        idx);

    bool fConflicted = false;
    int depth = 0;
    bool isTrusted = wtx.IsTrusted(depth, fConflicted);
    int nBlocksToMaturity = (wtx.IsCoinBase() || wtx.IsCoinStake()) ? std::max(0, (Params().GetConsensus().nCoinbaseMaturity + 1) - depth) : 0;

    status.countsForBalance = isTrusted && !(nBlocksToMaturity > 0);
    status.cur_num_blocks = chainHeight;
    status.depth = depth;

    if (!IsFinalTx(wtx.tx, chainHeight + 1)) {
        if (wtx.tx->nLockTime < LOCKTIME_THRESHOLD) {
            status.status = TransactionStatus::OpenUntilBlock;
            status.open_for = wtx.tx->nLockTime - chainHeight;
        } else {
            status.status = TransactionStatus::OpenUntilDate;
            status.open_for = wtx.tx->nLockTime;
        }
    }
    // For generated transactions, determine maturity
    else if (type == TransactionRecord::Generated ||
            type == TransactionRecord::StakeMint ||
            type == TransactionRecord::MNReward ||
            type == TransactionRecord::BudgetPayment ||
            type == TransactionRecord::StakeDelegated ||
            type == TransactionRecord::StakeHot) {

        if (nBlocksToMaturity > 0) {
            status.status = TransactionStatus::Immature;
            status.matures_in = nBlocksToMaturity;

            if (status.depth < 0 || fConflicted) {
                status.status = TransactionStatus::NotAccepted;
            }
        } else {
            status.status = TransactionStatus::Confirmed;
            status.matures_in = 0;
        }
    } else {
        if (status.depth < 0 || fConflicted) {
            status.status = TransactionStatus::Conflicted;
        } else if (status.depth == 0) {
            status.status = TransactionStatus::Unconfirmed;
        } else if (status.depth < RecommendedNumConfirmations) {
            status.status = TransactionStatus::Confirming;
        } else {
            status.status = TransactionStatus::Confirmed;
        }
    }
    status.needsUpdate = false;
}

bool TransactionRecord::statusUpdateNeeded(int blockHeight) const
{
    return status.cur_num_blocks != blockHeight || status.needsUpdate;
}

int TransactionRecord::getOutputIndex() const
{
    return idx;
}

bool TransactionRecord::isCoinStake() const
{
    return type == TransactionRecord::StakeMint || type == TransactionRecord::Generated;
}

bool TransactionRecord::isMNReward() const
{
    return type == TransactionRecord::MNReward;
}

bool TransactionRecord::isAnyColdStakingType() const
{
    return (type == TransactionRecord::P2CSDelegation || type == TransactionRecord::P2CSDelegationSent
            || type == TransactionRecord::P2CSDelegationSentOwner
            || type == TransactionRecord::StakeDelegated || type == TransactionRecord::StakeHot
            || type == TransactionRecord::P2CSUnlockOwner || type == TransactionRecord::P2CSUnlockStaker);
}

bool TransactionRecord::isNull() const
{
    return hash.IsNull() || size == 0;
}

std::string TransactionRecord::statusToString(){
    switch (status.status){
        case TransactionStatus::Confirmed:
            return "Confirmed";
        case TransactionStatus::OpenUntilDate:
            return "OpenUntilDate";
        case TransactionStatus::OpenUntilBlock:
            return "OpenUntilBlock";
        case TransactionStatus::Unconfirmed:
            return "Unconfirmed";
        case TransactionStatus::Confirming:
            return "Confirming";
        case TransactionStatus::Conflicted:
            return "Conflicted";
        case TransactionStatus::Immature:
            return "Immature";
        case TransactionStatus::NotAccepted:
            return "Not Accepted";
        default:
            return "No status";
    }
}
