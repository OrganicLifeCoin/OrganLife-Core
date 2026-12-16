// Copyright (c) 2026 The OrganicLife Coin developers
// Distributed under the MIT software license, see the accompanying file COPYING.

#include <wallet/wallet.h>
#include <coincontrol.h>
#include <evo/governancevoteindex.h>
#include <evo/pqmasternode.h>
#include <key_io.h>
#include <policy/policy.h>
#include <pqtransaction.h>
#include <random.h>
#include <script/sign.h>
#include <validation.h>
#include <wallet/fees.h>
#include <algorithm>

bool CWallet::PreparePQOperator(const fs::path& backup, mldsa44::PublicKey& public_key, std::string& reason)
{
    public_key = {}; reason.clear();
    LOCK2(cs_wallet, cs_KeyStore);
    const auto fail = [&](const char* message) { reason = message; return false; };
    const auto& params = Params();
    const int first = params.GetConsensus().vUpgrades[Consensus::UPGRADE_PQ_MASTERNODES].nActivationHeight;
    if (!pq::MasternodesActive(params, first)) return fail("PQ operator recovery requires scheduled masternodes");
    if (IsCrypted() && (IsLocked() || fWalletUnlockStaking))
        return fail("PQ operator recovery requires a fully unlocked wallet");
    const auto& genesis = params.GetConsensus().hashGenesisBlock;
    auto pending = std::find_if(m_pq_operator_recovery.begin(), m_pq_operator_recovery.end(),
                               [](const auto& entry) { return !entry.second.backed; });
    if (pending == m_pq_operator_recovery.end()) {
        pqhd::State updated;
        pqwallet::SecureBytes seed;
        if (!NextPQSeed(pqhd::OPERATOR, seed, updated)) return fail("Operator key derivation failed");
        pqwallet::OperatorRecovery recovery;
        const bool stored = IsCrypted()
            ? pqwallet::EncryptOperatorRecovery(seed, vMasterKey, params.NetworkIDString(), genesis, recovery.record)
            : pqwallet::StorePlainOperatorSeed(seed, params.NetworkIDString(), genesis, recovery.record);
        if (!stored)
            return fail("Could not encrypt PQ operator recovery key");
        const auto id = pq::GetID(recovery.record.public_key, params.NetworkIDString());
        if (!id || m_pq_keys.count(*id) || m_pq_operator_recovery.count(*id) ||
            !CommitPQChild(updated, [&](WalletBatch& batch) { return batch.WritePQOperatorRecovery(genesis, *id, recovery); }))
            return fail("Could not persist pending PQ operator recovery key");
        pending = m_pq_operator_recovery.emplace(*id, recovery).first;
    }
    // Preserve pending recovery material if any configured snapshot fails.
    if (std::max(0, std::min(10, static_cast<int>(gArgs.GetArg("-createwalletbackups", DEFAULT_CREATEWALLETBACKUPS)))) > 0) {
        std::string warning, error;
        if (!AutoBackupWallet(*this, warning, error) && !error.empty())
            return fail("PQ operator recovery automatic backup failed");
    }
    if (!backup.empty() && !BackupWallet(backup.string(), true))
        return fail("PQ operator recovery backup failed; retry with a new backup file");
    auto backed = pending->second;
    backed.backed = 1;
    if (!WalletBatch(*database).WritePQOperatorRecovery(genesis, pending->first, backed, true))
        return fail("Could not persist PQ operator recovery backup state; retry with a new backup file");
    pending->second = backed;
    public_key = backed.record.public_key;
    return true;
}

std::vector<mldsa44::PublicKey> CWallet::GetPQOperators() const
{
    LOCK(cs_KeyStore);
    std::vector<mldsa44::PublicKey> result;
    if (!Params().SupportsPQ()) return result;
    for (const auto& entry : m_pq_operator_recovery)
        if (entry.second.backed) result.push_back(entry.second.record.public_key);
    return result;
}

bool CWallet::PreparePQOperatorExport(const mldsa44::PublicKey& public_key, pqwallet::Record& record,
                                      pqwallet::SecureBytes& wrapping, std::string& reason)
{
    record = {}; wrapping.clear(); reason.clear();
    LOCK2(cs_wallet, cs_KeyStore);
    const auto fail = [&](const char* message) { reason = message; return false; };
    const auto& params = Params();
    const int first = params.GetConsensus().vUpgrades[Consensus::UPGRADE_PQ_MASTERNODES].nActivationHeight;
    if (!pq::MasternodesActive(params, first)) return fail("PQ operator export requires scheduled masternodes");
    if (IsCrypted() && (IsLocked() || fWalletUnlockStaking))
        return fail("PQ operator export requires a fully unlocked wallet");
    const auto id = pq::GetID(public_key, params.NetworkIDString());
    const auto found = id ? m_pq_operator_recovery.find(*id) : m_pq_operator_recovery.end();
    if (found == m_pq_operator_recovery.end() || found->second.backed != 1 || found->second.record.public_key != public_key)
        return fail("Unknown or unbacked PQ operator identity");
    wrapping.resize(32);
    GetStrongRandBytes(wrapping.data(), wrapping.size());
    const auto& genesis = params.GetConsensus().hashGenesisBlock;
    if (!pqwallet::RewrapOperatorRecovery(found->second, *id, vMasterKey, wrapping,
                                         params.NetworkIDString(), genesis, record))
        return fail("Could not prepare PQ operator credentials");
    return true;
}

bool CWallet::ExportPQOperator(const mldsa44::PublicKey& public_key, const fs::path& directory, std::string& reason)
{
    pqwallet::Record record;
    pqwallet::SecureBytes wrapping;
    return PreparePQOperatorExport(public_key, record, wrapping, reason) &&
        pqwallet::WriteOperatorCredentials(directory, record, wrapping, Params().NetworkIDString(),
                                           Params().GetConsensus().hashGenesisBlock, reason);
}

bool CWallet::ExportPQOperatorConfig(const mldsa44::PublicKey& public_key, std::string& credential, std::string& reason)
{
    credential.clear();
    pqwallet::Record record;
    pqwallet::SecureBytes wrapping;
    if (!PreparePQOperatorExport(public_key, record, wrapping, reason)) return false;
    credential = pqwallet::EncodeOperatorConfig(record, wrapping);
    if (credential.empty()) { reason = "Could not encode PQ operator credentials"; return false; }
    return true;
}

bool CWallet::LoadPQOperatorRecovery(const uint256& genesis, const pq::KeyID& id,
                                    const pqwallet::OperatorRecovery& recovery)
{
    LOCK(cs_KeyStore);
    const auto expected = pq::GetID(recovery.record.public_key, Params().NetworkIDString());
    mldsa44::Key plain_key;
    if (!Params().SupportsPQ() || genesis != Params().GetConsensus().hashGenesisBlock ||
        (recovery.record.version != 3 && recovery.record.version != 4) || recovery.backed > 1 || !expected || *expected != id ||
        (recovery.record.version == 4 && !pqwallet::ReadPlainOperatorKey(recovery.record, Params().NetworkIDString(), genesis, plain_key)) ||
        m_pq_keys.count(id) || m_pq_operator_recovery.count(id) ||
        (recovery.record.version == 3 && !SetCrypted())) return false;
    m_pq_operator_recovery.emplace(id, recovery);
    return true;
}

bool CWallet::GeneratePQAddress(std::string& address, bool change)
{
    address.clear();
    LOCK2(cs_wallet, cs_KeyStore);
    if (!Params().SupportsPQ() || (IsCrypted() && (IsLocked() || fWalletUnlockStaking))) return false;
    pqhd::State updated;
    pqwallet::SecureBytes seed;
    if (!NextPQSeed(change ? pqhd::CHANGE : pqhd::RECEIVE, seed, updated)) return false;
    pqwallet::Record record;
    const bool stored = IsCrypted()
        ? pqwallet::EncryptSeed(seed, vMasterKey, Params().NetworkIDString(), record)
        : pqwallet::StorePlainSeed(seed, Params().NetworkIDString(), record);
    if (!stored) return false;
    const auto id = pq::GetID(record.public_key, Params().NetworkIDString());
    if (!id || m_pq_keys.count(*id) || m_pq_operator_recovery.count(*id) ||
        !CommitPQChild(updated, [&](WalletBatch& batch) {
            return (!change || batch.WritePQChange(*id)) && batch.WritePQKey(*id, record);
        })) return false;
    m_pq_keys.emplace(*id, record);
    if (change) m_pq_change.insert(*id);
    if (std::max(0, std::min(10, static_cast<int>(gArgs.GetArg("-createwalletbackups", DEFAULT_CREATEWALLETBACKUPS)))) > 0) {
        std::string warning, error;
        if (!AutoBackupWallet(*this, warning, error) && !error.empty()) {
            ErasePQAddress(pq::EncodeAddress(*id, Params().NetworkIDString()));
            return false;
        }
    }
    address = pq::EncodeAddress(*id, Params().NetworkIDString());
    return true;
}

bool CWallet::ErasePQAddress(const std::string& address)
{
    LOCK2(cs_wallet, cs_KeyStore);
    pq::KeyID id;
    const auto& network = Params().NetworkIDString();
    if (!pq::DecodeAddress(address, network, id) || !m_pq_keys.count(id)) return false;
    auto updated = m_pq_hd;
    if (updated.version) {
        const auto branch = m_pq_change.count(id) ? pqhd::CHANGE : pqhd::RECEIVE;
        auto& next = updated.next[branch];
        // Only the last unpublished child can be returned. Never rewind
        // through a later reservation or a pre-HD random key.
        if (next) {
            pqhd::Bytes entropy;
            mldsa44::Key last;
            if (!pqhd::Open(updated, vMasterKey, entropy) ||
                !last.SetSeed(pqhd::Derive(entropy, updated.genesis, branch, next - 1))) return false;
            if (last.GetPublicKey() == m_pq_keys.at(id).public_key) {
                --next;
                if (!pqhd::Seal(entropy, vMasterKey, updated)) return false;
            }
        }
    }
    if (!CommitPQChild(updated, [&](WalletBatch& batch) { return batch.ErasePQKeyInTransaction(id); })) return false;
    m_pq_keys.erase(id);
    m_pq_change.erase(id);
    return true;
}

bool CWallet::SetPQLabel(const std::string& address, const std::string& label, bool loading)
{
    pq::KeyID id;
    bool valid = pq::DecodeAddress(address, Params().NetworkIDString(), id);
#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
    pqshwallet::Recipient recipient;
    valid = valid || pqshwallet::DecodeAddress(address, recipient);
#endif
    if (!valid) return false;
    LOCK(cs_wallet);
    if (!loading && !WalletBatch(*database).WriteName(address, label)) return false;
    m_pq_labels[address] = label;
    return true;
}

std::map<std::string, std::string> CWallet::GetPQLabels() const
{
    LOCK(cs_wallet);
    return m_pq_labels;
}

std::vector<std::string> CWallet::GetPQAddresses() const
{
    LOCK(cs_KeyStore);
    std::vector<std::string> addresses;
    if (!Params().SupportsPQ()) return addresses;
    for (const auto& entry : m_pq_keys) addresses.push_back(pq::EncodeAddress(entry.first, Params().NetworkIDString()));
    return addresses;
}

bool CWallet::GetPQKey(const std::string& address, mldsa44::Key& key) const
{
    key.Clear();
    pq::KeyID id;
    if (!pq::DecodeAddress(address, Params().NetworkIDString(), id)) return false;
    return GetPQKey(id, key, false);
}

bool CWallet::GetPQKey(const pq::KeyID& id, mldsa44::Key& key, bool staking) const
{
    key.Clear();
    LOCK2(cs_wallet, cs_KeyStore);
    if (!Params().SupportsPQ() || (IsCrypted() && (IsLocked() || (!staking && fWalletUnlockStaking)))) return false;
    const auto entry = m_pq_keys.find(id);
    if (entry == m_pq_keys.end()) return false;
    return IsCrypted()
        ? pqwallet::DecryptKey(vMasterKey, entry->second, Params().NetworkIDString(), key)
        : pqwallet::ReadPlainKey(entry->second, Params().NetworkIDString(), key);
}

bool CWallet::LoadPQKey(const pq::KeyID& id, const pqwallet::Record& record)
{
    LOCK(cs_KeyStore);
    const auto expected_id = pq::GetID(record.public_key, Params().NetworkIDString());
    mldsa44::Key plain_key;
    if (!Params().SupportsPQ() || (record.version != 1 && record.version != 4) || !expected_id || id != *expected_id ||
        (record.version == 4 && !pqwallet::ReadPlainKey(record, Params().NetworkIDString(), plain_key)) ||
        m_pq_keys.count(id) || m_pq_operator_recovery.count(id) ||
        (record.version == 1 && !SetCrypted())) return false;
    m_pq_keys.emplace(id, record);
    return true;
}

bool CWallet::PQPaymentsActive()
{
    LOCK(cs_main);
    return pq::PaymentsActive(Params(), chainActive.Height() + 1);
}

bool CWallet::IsPQMine(const CTxOut& output) const
{
    LOCK(cs_KeyStore);
    pq::KeyID id;
    return Params().SupportsPQ() && pq::ExtractID(output.scriptPubKey, id) && m_pq_keys.count(id);
}

void CWallet::LoadPQChange(const pq::KeyID& id)
{
    LOCK(cs_KeyStore);
    m_pq_change.insert(id);
}

bool CWallet::IsPQChange(const pq::KeyID& id) const
{
    LOCK(cs_KeyStore);
    return m_pq_keys.count(id) && m_pq_change.count(id);
}

bool CWallet::InvolvesPQ(const CTransaction& tx) const
{
    LOCK(cs_wallet);
    for (const auto& output : tx.vout) if (IsPQMine(output)) return true;
    for (const auto& input : tx.vin) {
        const auto previous = mapWallet.find(input.prevout.hash);
        if (previous != mapWallet.end() && input.prevout.n < previous->second.tx->vout.size() &&
            IsPQMine(previous->second.tx->vout[input.prevout.n])) return true;
    }
    return false;
}

bool CWallet::IsPQCollateral(const COutPoint& outpoint) const
{
    AssertLockHeld(cs_main);
    if (!pq::MasternodesActive(Params(), chainActive.Height() + 1)) return false;
    if (mempool.IsPQMNCollateral(outpoint)) return true;
    if (!evoDb) throw std::runtime_error("PQ masternode registry is unavailable");
    uint256 registration;
    return pqmn::Index(*evoDb, Params()).FindCollateral(outpoint, registration);
}

bool CWallet::IsPQLocked(const COutPoint& out) const
{
    AssertLockHeld(cs_main);
    LOCK(cs_wallet);
    CGovVoteLockRecord record;
    return IsLockedCoin(out.hash, out.n) || IsPQCollateral(out) ||
           (governanceVoteIndex && governanceVoteIndex->GetLockRecord(out, record) &&
            static_cast<int64_t>(chainActive.Height()) + 1 < static_cast<int64_t>(record.unlockHeight));
}

CWallet::Balance CWallet::GetPQBalance(int min_depth) const
{
    LOCK2(cs_main, cs_wallet);
    Balance balance;
    if (!PQPaymentsActive()) return balance;
    const auto& consensus = Params().GetConsensus();
    const auto add = [&](CAmount& total, CAmount value) {
        if (!consensus.MoneyRange(value) || value > consensus.nMaxMoneyOut - total)
            throw std::runtime_error("PQ wallet balance out of range");
        total += value;
    };
    for (const auto& coin : GetPQUnspent(true)) {
        if (coin.nDepth < min_depth) continue;
        const COutPoint out(coin.tx->GetHash(), coin.i);
        if (IsPQLocked(out))
            add(balance.m_pq_locked, coin.Value());
        add(balance.m_mine_trusted, coin.Value());
    }

    for (const auto& item : mapWallet) {
        const auto& wtx = item.second;
        if (!CheckFinalTx(wtx.tx) || wtx.isAbandoned() || wtx.isConflicted()) continue;
        const bool pending = wtx.isUnconfirmed() && mempool.exists(item.first) &&
            !wtx.IsCoinBase() && !wtx.IsCoinStake();
        const auto* block = wtx.isConfirmed() ? LookupBlockIndex(wtx.m_confirm.hashBlock) : nullptr;
        const bool immature = block && chainActive.Contains(block) &&
            wtx.m_confirm.block_height == block->nHeight && wtx.IsInMainChainImmature();
        if (!pending && !immature) continue;
        for (uint32_t i = 0; i < wtx.tx->vout.size(); ++i) {
            const auto& output = wtx.tx->vout[i];
            const COutPoint outpoint(item.first, i);
            if (!IsPQMine(output) || output.nValue <= 0 || IsSpent(outpoint) || mempool.isSpent(outpoint)) continue;
            if (immature) {
                const auto& coin = pcoinsTip->AccessCoin(outpoint);
                if (coin.IsSpent() || coin.out != output || coin.nHeight != block->nHeight) continue;
            }
            add(pending ? balance.m_mine_untrusted_pending : balance.m_mine_immature, output.nValue);
        }
    }
    return balance;
}

std::vector<COutput> CWallet::GetPQUnspent(bool include_locked, const CCoinControl* coin_control, bool for_staking) const
{
    LOCK2(cs_main, cs_wallet);
    std::vector<COutput> coins;
    if (!PQPaymentsActive()) return coins;
    // Scan the existing wallet map; add an index only if measured wallet size warrants it.
    for (const auto& item : mapWallet) {
        const auto& wtx = item.second;
        const auto* block = LookupBlockIndex(wtx.m_confirm.hashBlock);
        if (!wtx.isConfirmed() || !block || !chainActive.Contains(block) || !CheckFinalTx(wtx.tx)) continue;
        const int depth = wtx.GetDepthInMainChain();
        if (depth < 1 || wtx.GetBlocksToMaturity() > (for_staking ? 1 : 0)) continue;
        for (size_t i = 0; i < wtx.tx->vout.size(); ++i) {
            const auto& output = wtx.tx->vout[i];
            const COutPoint outpoint(item.first, i);
            const auto& chain_coin = pcoinsTip->AccessCoin(outpoint);
            CGovVoteLockRecord governance_lock;
            const bool governance_locked = governanceVoteIndex &&
                    governanceVoteIndex->GetLockRecord(outpoint, governance_lock) &&
                    static_cast<int64_t>(chainActive.Height()) + 1 <
                        static_cast<int64_t>(governance_lock.unlockHeight);
            if (IsPQMine(output) && output.nValue > 0 && Params().GetConsensus().MoneyRange(output.nValue) && !IsSpent(outpoint) &&
                (include_locked || (!IsLockedCoin(outpoint.hash, outpoint.n) &&
                    (!IsPQCollateral(outpoint) || (coin_control && coin_control->IsSelected(outpoint)))) && !governance_locked) &&
                !chain_coin.IsSpent() && chain_coin.out == output && !mempool.isSpent(outpoint))
                coins.emplace_back(&wtx, i, depth, false, false, false);
        }
    }
    return coins;
}

bool CWallet::CreatePQConsolidation(CAmount threshold, CTransactionRef& tx, CAmount& fee, std::string& reason,
                                    bool allow_higher_fee)
{
    LOCK2(cs_main, cs_wallet);
    if (IsLocked() || fWalletUnlockStaking) {
        reason = "Full wallet unlock required";
        return false;
    }
    tx.reset();
    fee = 0;
    reason.clear();
    const size_t limit = Params().PQHardeningActive(chainActive.Height() + 1) ? pq::MAX_INPUTS : pq::LEGACY_MAX_INPUTS;
    // Process one group per confirmation. Avoid linking different addresses
    // or exposing new keys, and never opt collateral into coin control.
    std::map<pq::KeyID, std::vector<COutput>> groups;
    for (const auto& coin : GetPQUnspent()) {
        pq::KeyID id;
        if ((threshold > 0 && coin.Value() >= threshold) ||
            !pq::ExtractID(coin.tx->tx->vout[coin.i].scriptPubKey, id)) continue;
        groups[id].push_back(coin);
    }
    // Prefer the most fragmented address. Stable sorting preserves the
    // lexicographic key order on ties.
    std::vector<decltype(groups)::iterator> candidates;
    for (auto it = groups.begin(); it != groups.end(); ++it)
        if (it->second.size() >= 2) candidates.push_back(it);
    std::stable_sort(candidates.begin(), candidates.end(), [](const auto& a, const auto& b) {
        return a->second.size() > b->second.size();
    });
    const CAmount maxMoney = Params().GetConsensus().nMaxMoneyOut;
    for (const auto& group : candidates) {
        std::vector<COutput> coins;
        for (const auto& coin : group->second)
            if (coin.Value() > 0 && coin.Value() <= maxMoney) coins.push_back(coin);
        std::sort(coins.begin(), coins.end(), [](const COutput& a, const COutput& b) {
            if (a.Value() != b.Value()) return a.Value() < b.Value();
            return COutPoint(a.tx->GetHash(), a.i) < COutPoint(b.tx->GetHash(), b.i);
        });
        if (coins.size() < 2) continue;
        const size_t batchLimit = std::min(limit, coins.size());
        const std::string address = pq::EncodeAddress(group->first, Params().NetworkIDString());
        std::set<std::vector<size_t>> tried;
        std::string lastReason;
        std::string capReason = "Consolidation would cost more than one percent or create unexpected change";
        const auto tryIndices = [&](const std::vector<size_t>& indices, CAmount* quotedFee) -> bool {
            if (indices.size() < 2 || !tried.insert(indices).second) return false;
            CCoinControl selection;
            selection.fAllowOtherInputs = false;
            CAmount sum = 0;
            for (const size_t index : indices) {
                const COutput& coin = coins[index];
                if (coin.Value() <= 0 || coin.Value() > maxMoney - sum) {
                    lastReason = "Consolidation input amount out of range";
                    return false;
                }
                sum += coin.Value();
                selection.Select(COutPoint(coin.tx->GetHash(), coin.i));
            }
            CTransactionRef candidate;
            CAmount candidateFee = 0;
            const bool built = CreatePQTransaction(address, sum, candidate, candidateFee, lastReason, &selection, true);
            if (quotedFee) *quotedFee = candidateFee;
            if (!built) {
                tx.reset();
                fee = 0;
                return false;
            }
            if (candidate->vin.size() != indices.size() || candidate->vout.size() != 1 ||
                candidateFee <= 0 || candidate->vout.front().nValue != sum - candidateFee ||
                candidateFee > (allow_higher_fee ? maxTxFee : sum / 100)) {
                lastReason = capReason;
                tx.reset();
                fee = 0;
                return false;
            }
            tx = std::move(candidate);
            fee = candidateFee;
            reason.clear();
            return true;
        };

        // 1. Merge as many of the smallest outputs as the input limit allows.
        std::vector<size_t> smallest(batchLimit);
        for (size_t i = 0; i < batchLimit; ++i) smallest[i] = i;
        CAmount firstFee = 0;
        if (tryIndices(smallest, &firstFee)) return true;

        // 2. If strict fee policy rejects the smallest batch, add the largest
        // output(s) so one big UTXO can subsidize merging many dust outputs.
        // The fee for a fixed input count is value-independent, so choose the
        // smallest number of large outputs that clears the 1% cap.
        if (!allow_higher_fee && coins.size() > batchLimit && firstFee > 0 &&
            firstFee <= maxTxFee && firstFee <= maxMoney / 100) {
            const CAmount requiredSum = firstFee * 100;
            std::vector<CAmount> prefixSums(coins.size() + 1, 0);
            bool overflow = false;
            for (size_t i = 0; i < coins.size(); ++i) {
                if (coins[i].Value() > maxMoney - prefixSums[i]) { overflow = true; break; }
                prefixSums[i + 1] = prefixSums[i] + coins[i].Value();
            }
            if (!overflow) {
                for (size_t large = 1; large < batchLimit; ++large) {
                    const size_t small = batchLimit - large;
                    const CAmount sum = prefixSums[small] + (prefixSums[coins.size()] - prefixSums[coins.size() - large]);
                    if (sum > maxMoney) continue;
                    if (sum < requiredSum) continue;
                    std::vector<size_t> mixed;
                    mixed.reserve(batchLimit);
                    for (size_t i = 0; i < small; ++i) mixed.push_back(i);
                    for (size_t i = coins.size() - large; i < coins.size(); ++i) mixed.push_back(i);
                    if (tryIndices(mixed, &firstFee)) return true;
                    break;
                }
            }
        }

        // 3. Try largest/smaller windows as the input count decreases. This
        // also allows consolidation to drop inputs when the fee exceeds the
        // wallet's maxTxFee policy.
        for (size_t count = batchLimit; count >= 2; --count) {
            if (count > coins.size()) continue;
            std::vector<size_t> largest;
            largest.reserve(count);
            for (size_t i = coins.size() - count; i < coins.size(); ++i) largest.push_back(i);
            if (tryIndices(largest, &firstFee)) return true;
            if (count == 2) break;
        }
        if (!lastReason.empty()) reason = lastReason;
    }
    if (reason.empty()) reason = "No eligible confirmed outputs for the same address";
    return false;
}
bool CWallet::CreatePQTransaction(const std::string& address, CAmount amount,
                                  CTransactionRef& tx, CAmount& fee, std::string& reason,
                                  const CCoinControl* coin_control, bool subtract_fee)
{
    pq::KeyID recipient_id;
    if (!pq::DecodeAddress(address, Params().NetworkIDString(), recipient_id)) {
        tx.reset();
        fee = 0;
        reason = "Invalid PQ address for this network";
        return false;
    }
    return CreatePQTransaction({CTxOut(amount, pq::GetScript(recipient_id))}, pq::TRANSFER, {},
                               tx, fee, reason, coin_control, subtract_fee);
}

bool CWallet::QuotePQRegistration(const pqmn::Payload& operation, CAmount& fee, std::string& reason,
                                  const CCoinControl& coin_control)
{
    LOCK2(cs_main, cs_wallet);
    if (operation.action != pqmn::Action::REGISTER || !operation.collateral.hash.IsNull() ||
        !pq::MasternodesActive(Params(), chainActive.Height() + 1) || !evoDb) {
        reason = "PQ registration is unavailable";
        return false;
    }
    // All four identities and all signatures are fixed width. Use placeholders
    // and the real funding selection, stopping before signing or persistence.
    CTransactionRef unused;
    return CreatePQTransactionInternal({CTxOut(Params().GetConsensus().nMNCollateralAmt, pq::GetScript({}))},
        pq::MASTERNODE, pqmn::Encode(operation), unused, fee, reason, &coin_control, false, &operation, nullptr, true);
}

bool CWallet::PreparePQMasternodeTransaction(const pqmn::Payload& operation, const fs::path& backup,
                                            CTransactionRef& tx, CAmount& fee, std::string& reason,
                                            const CCoinControl* coin_control)
{
    tx.reset(); fee = 0; reason.clear();
    LOCK2(cs_main, cs_wallet);
    LOCK(cs_KeyStore);
    const auto fail = [&](const char* message) { reason = message; return false; };
    const auto& params = Params();
    if (!pq::MasternodesActive(params, chainActive.Height() + 1) || !evoDb)
        return fail("PQ masternodes are not active on this network");
    if (IsCrypted() && (IsLocked() || fWalletUnlockStaking))
        return fail("PQ masternodes require a fully unlocked wallet");
    try {
        pqmn::Index index(*evoDb, params);
        if (!index.MatchesChainTip(chainActive.Tip())) return fail("PQ masternode registry is not current");
        pqmn::Record current;
        if (operation.action != pqmn::Action::REGISTER && !index.Get(operation.registration, current))
            return fail("Unknown PQ masternode registration");
        mldsa44::Key signer;
        if (operation.action != pqmn::Action::UPDATE || operation.operatorKey != current.operatorKey) {
            const auto& expected = (operation.action == pqmn::Action::REGISTER || operation.action == pqmn::Action::UPDATE)
                ? operation.operatorKey : current.operatorKey;
            const auto id = pq::GetID(expected, params.NetworkIDString());
            const auto found = id ? m_pq_operator_recovery.find(*id) : m_pq_operator_recovery.end();
            if (found == m_pq_operator_recovery.end() || found->second.backed != 1 ||
                found->second.record.public_key != expected ||
                !(IsCrypted()
                    ? pqwallet::DecryptOperatorRecovery(vMasterKey, found->second.record, params.NetworkIDString(),
                                                        params.GetConsensus().hashGenesisBlock, signer)
                    : pqwallet::ReadPlainOperatorKey(found->second.record, params.NetworkIDString(),
                                                     params.GetConsensus().hashGenesisBlock, signer)))
                return fail("Unknown or unbacked PQ operator identity");
        }
        CTransactionRef prepared;
        CAmount prepared_fee;
        if (!CreatePQMasternodeTransaction(operation, &signer, prepared, prepared_fee, reason, coin_control)) return false;
        if (!backup.empty() && !BackupWallet(backup.string(), true))
            return fail("PQ masternode backup failed; transaction was not relayed");
        tx = std::move(prepared); fee = prepared_fee;
        return true;
    } catch (const std::exception&) {
        return fail("PQ masternode wallet, registry or backup is unavailable");
    }
}

bool CWallet::CreatePQMasternodeTransaction(const pqmn::Payload& operation, const mldsa44::Key* operator_key,
                                          CTransactionRef& tx, CAmount& fee, std::string& reason,
                                          const CCoinControl* coin_control)
{
    tx.reset(); fee = 0; reason.clear();
    LOCK2(cs_main, cs_wallet);
    if (!pq::MasternodesActive(Params(), chainActive.Height() + 1) || !evoDb) {
        reason = "PQ masternodes are not active on this network";
        return false;
    }
    pqmn::Payload op;
    if (!pqmn::Decode(pqmn::Encode(operation), op)) {
        reason = "Invalid PQ masternode operation";
        return false;
    }
    op.ownerSignature = {}; op.operatorSignature = {}; op.collateralSignature = {};
    if (op.action == pqmn::Action::REGISTER && coin_control && coin_control->IsSelected(op.collateral)) {
        reason = "The registration collateral cannot be selected to fund its own fee";
        return false;
    }
    std::vector<CTxOut> outputs;
    if (op.action == pqmn::Action::REGISTER && op.collateral.hash.IsNull()) {
        const auto id = pq::GetID(op.collateralKey, Params().NetworkIDString());
        if (op.collateral.n != 0 || !id) {
            reason = "Internal PQ collateral must use output zero";
            return false;
        }
        outputs.emplace_back(Params().GetConsensus().nMNCollateralAmt, pq::GetScript(*id));
    }
    try {
        CTransactionRef prepared;
        pqmn::Record checked;
        if (CreatePQTransactionInternal(outputs, pq::MASTERNODE, pqmn::Encode(op), prepared, fee, reason,
                                        coin_control, false, &op, operator_key) &&
            pqmn::Index(*evoDb, Params()).Check(*prepared, *pcoinsTip, chainActive.Height() + 1, checked, reason)) {
            tx = std::move(prepared);
            return true;
        }
    } catch (const std::exception&) {
        reason = "PQ masternode wallet or registry is unavailable";
    }
    fee = 0;
    return false;
}

bool CWallet::CreatePQTransaction(const std::vector<CTxOut>& outputs, uint8_t mode,
                                  const std::vector<unsigned char>& data,
                                  CTransactionRef& tx, CAmount& fee, std::string& reason,
                                  const CCoinControl* coin_control, bool subtract_fee)
{
    return CreatePQTransactionInternal(outputs, mode, data, tx, fee, reason, coin_control, subtract_fee, nullptr, nullptr);
}

bool CWallet::CreatePQTransactionInternal(const std::vector<CTxOut>& outputs, uint8_t mode,
    const std::vector<unsigned char>& data, CTransactionRef& tx, CAmount& fee, std::string& reason,
    const CCoinControl* coin_control, bool subtract_fee,
    const pqmn::Payload* operation, const mldsa44::Key* operator_key, bool quote_only)
{
    tx.reset();
    fee = 0;
    reason.clear();
    LOCK2(cs_main, cs_wallet);
    LOCK(cs_KeyStore);
    const auto fail = [&](const char* message) { reason = message; return false; };
    const auto& consensus = Params().GetConsensus();
    if (!PQPaymentsActive()) return fail("PQ payments are not active on this network");
    if (IsCrypted() && (IsLocked() || fWalletUnlockStaking))
        return fail("PQ payments require a fully unlocked wallet");
    const bool masternode = mode == pq::MASTERNODE && operation;
    const bool batch = mode == pq::TRANSFER && Params().PQHardeningActive(chainActive.Height() + 1);
    // Keep room for change. Subtracting the fee is defined only for one payee.
    const size_t maxPayees = batch && !subtract_fee ? pq::MAX_OUTPUTS - 1 : 1;
    if (masternode ? (data.empty() || outputs.size() > 1) :
        ((mode != pq::TRANSFER && !pq::IsGovernanceMode(mode)) ||
         (pq::IsGovernanceMode(mode) != !data.empty()) || outputs.empty() || outputs.size() > maxPayees))
        return fail("Invalid PQ transaction mode or outputs");
    if (subtract_fee && mode != pq::TRANSFER) return fail("Fee subtraction is only available for payments");
    CAmount amount = 0;
    for (const CTxOut& output : outputs) {
        pq::KeyID id;
        if (!pq::ExtractID(output.scriptPubKey, id) || output.nValue <= 0 ||
            !consensus.MoneyRange(output.nValue) ||
            output.nValue > consensus.nMaxMoneyOut - amount || IsDust(output, dustRelayFee))
            return fail("Invalid PQ output");
        amount += output.nValue;
    }

    CMutableTransaction tx_new;
    tx_new.nVersion = CTransaction::SAPLING;
    tx_new.nType = CTransaction::PQ;
    tx_new.sapData = nullopt;
    pq::Payload payload;
    payload.mode = mode;
    if (pq::WitnessMode(mode) && Params().PQHardeningActive(chainActive.Height() + 1)) payload.version = 2;
    const auto inputLimit = payload.version == 2 ? pq::MAX_INPUTS : pq::LEGACY_MAX_INPUTS;
    payload.data = data;
    pq::KeyID governance_change_id{};
    std::vector<COutput> coins = GetPQUnspent(false, mode == pq::TRANSFER ? coin_control : nullptr);
    const auto selected = [&](const COutput& out) {
        return coin_control && coin_control->IsSelected(COutPoint(out.tx->GetHash(), out.i));
    };
    const size_t required_inputs = coin_control ? coin_control->QuantitySelected() : 0;
    if (required_inputs > inputLimit) return fail(inputLimit == 2 ? "Select at most two coins for this transaction" : "Select at most 16 coins for this transaction");
    if (static_cast<size_t>(std::count_if(coins.begin(), coins.end(), selected)) != required_inputs)
        return fail("A selected coin is spent, locked, immature or no longer confirmed");
    if (required_inputs && !coin_control->fAllowOtherInputs) {
        coins.erase(std::remove_if(coins.begin(), coins.end(), [&](const COutput& out) { return !selected(out); }), coins.end());
    }
    std::sort(coins.begin(), coins.end(), [&](const COutput& a, const COutput& b) {
        if (selected(a) != selected(b)) return selected(a);
        return a.Value() > b.Value();
    });
    pq::KeyID custom_change_id{};
    const bool custom_change = coin_control && !coin_control->destPQChange.empty();
    if (custom_change && (!pq::DecodeAddress(coin_control->destPQChange, Params().NetworkIDString(), custom_change_id) || mode != pq::TRANSFER))
        return fail("Invalid PQ change address for this network");
    const auto required_fee = [&](unsigned int bytes) {
        CAmount result = GetMinimumFee(bytes, nTxConfirmTarget, mempool);
        if (coin_control) {
            if (coin_control->fOverrideFeeRate) result = std::max(GetRequiredFee(bytes), coin_control->nFeeRate.GetFee(bytes));
            result = std::max(result, coin_control->nMinimumTotalFee);
        }
        return result;
    };
    CAmount selected_value = 0;
    CAmount last_minimum_fee = 0;
    bool built = false;
    reason = "Insufficient eligible confirmed funds";
    for (const auto& candidate : coins) {
        const COutPoint outpoint(candidate.tx->GetHash(), candidate.i);
        // An external registration's bond is not indexed yet, but cannot fund its own fee.
        if (masternode && operation->action == pqmn::Action::REGISTER && outpoint == operation->collateral) continue;
        if (IsLockedCoin(outpoint.hash, outpoint.n) || IsSpent(outpoint) || mempool.isSpent(outpoint)) continue;
        const auto& chain_coin = pcoinsTip->AccessCoin(outpoint);
        if (chain_coin.IsSpent() || chain_coin.out != candidate.tx->tx->vout[candidate.i]) continue;
        if (candidate.Value() <= 0 || !consensus.MoneyRange(candidate.Value()) ||
            candidate.Value() > consensus.nMaxMoneyOut - selected_value) return fail("PQ input amount out of range");
        selected_value += candidate.Value();
        tx_new.vin.emplace_back(outpoint);
        tx_new.vout = outputs;
        pq::KeyID id;
        if (!pq::ExtractID(chain_coin.out.scriptPubKey, id)) return fail("Invalid owned PQ output");
        if (tx_new.vin.size() == 1) governance_change_id = id;
        payload.authorizations.emplace_back();
        payload.authorizations.back().public_key = m_pq_keys.at(id).public_key;
        tx_new.extraPayload = pq::EncodePayload(payload);
        const CAmount minimum_fee = required_fee(GetSerializeSize(tx_new, PROTOCOL_VERSION));
        last_minimum_fee = minimum_fee;
        if (tx_new.vin.size() >= required_inputs && selected_value >= amount &&
            (subtract_fee || selected_value - amount >= minimum_fee)) {
            const auto change_script = pq::GetScript(pq::KeyID{});
            tx_new.vout.emplace_back(0, change_script);
            fee = required_fee(GetSerializeSize(tx_new, PROTOCOL_VERSION));
            if (fee > maxTxFee) return fail("PQ transaction fee is outside wallet policy");
            const CAmount change = selected_value - amount - (subtract_fee ? 0 : fee);
            if (subtract_fee && change > 0 && IsDust(CTxOut(change, change_script), dustRelayFee))
                return fail("Fee subtraction would leave dust change; adjust the amount or selected coins");
            if (change > 0 && !IsDust(CTxOut(change, change_script), dustRelayFee)) {
                pq::KeyID change_id = custom_change ? custom_change_id : governance_change_id;
                if (!custom_change && !pq::IsGovernanceMode(mode) && !masternode) {
                    std::string change_address;
                    if (!GeneratePQAddress(change_address, true) ||
                        !pq::DecodeAddress(change_address, Params().NetworkIDString(), change_id))
                        return fail("Could not persist PQ change key; transaction was not broadcast");
                }
                tx_new.vout.back() = CTxOut(change, pq::GetScript(change_id));
            } else {
                tx_new.vout.pop_back();
                if (masternode && outputs.empty()) {
                    // A masternode operation without an explicit output still
                    // requires one positive change output. Try more funding
                    // instead of building a zero-output carrier transaction.
                    reason = "PQ masternode transaction requires a non-dust change output; add funds or adjust the fee";
                    if (tx_new.vin.size() >= inputLimit) break;
                    continue;
                }
                fee = subtract_fee ? required_fee(GetSerializeSize(tx_new, PROTOCOL_VERSION)) : selected_value - amount;
            }
            if (subtract_fee) {
                if (amount <= fee) return fail("The amount does not cover the transaction fee");
                tx_new.vout.front().nValue = amount - fee;
                if (IsDust(tx_new.vout.front(), dustRelayFee)) return fail("The amount after subtracting the fee is too small");
            }
            built = true;
            break;
        }
        if (tx_new.vin.size() == inputLimit) break;
    }
    if (!built) {
        if (coins.size() > inputLimit && tx_new.vin.size() == inputLimit) {
            CAmount available = 0;
            for (const auto& coin : coins) {
                if (coin.Value() > consensus.nMaxMoneyOut - available) return fail("PQ input amount out of range");
                available += coin.Value();
            }
            const CAmount needed = subtract_fee ? amount : (amount <= consensus.nMaxMoneyOut - last_minimum_fee ? amount + last_minimum_fee : consensus.nMaxMoneyOut);
            if (available >= needed && selected_value < needed)
                return fail("Balance is fragmented across too many inputs. Consolidate PQ outputs first.");
        }
        return false;
    }

    if (quote_only) {
        if (!masternode || fee > maxTxFee || fee < minRelayTxFee.GetFee(GetSerializeSize(tx_new, PROTOCOL_VERSION)))
            return fail("PQ transaction fee is outside wallet policy");
        return true;
    }

    // Re-read complete spent outputs from the trusted chain view before signing.
    std::vector<CTxOut> prevouts;
    CAmount input_value = 0;
    for (const auto& input : tx_new.vin) {
        const auto& coin = pcoinsTip->AccessCoin(input.prevout);
        if (coin.IsSpent() || IsSpent(input.prevout) || IsLockedCoin(input.prevout.hash, input.prevout.n) ||
            mempool.isSpent(input.prevout) || coin.nHeight > chainActive.Height()) return fail("PQ input is no longer available");
        if (!consensus.MoneyRange(coin.out.nValue) || coin.out.nValue > consensus.nMaxMoneyOut - input_value)
            return fail("PQ input amount out of range");
        input_value += coin.out.nValue;
        prevouts.push_back(coin.out);
    }
    if (masternode) {
        pqmn::Payload op = *operation;
        pqmn::Record original;
        if (op.action != pqmn::Action::REGISTER && !pqmn::Index(*evoDb, Params()).Get(op.registration, original))
            return fail("Unknown PQ masternode registration");
        const auto message = pqmn::SigningMessage(tx_new, prevouts, consensus.hashGenesisBlock);
        const auto sign = [&](const mldsa44::Key& key, pqmn::Role role, pqmn::Signature& output) {
            std::vector<unsigned char> signature;
            if (message.empty() || !key.Sign(message, pqmn::Context(role), signature) || signature.size() != output.size()) return false;
            std::copy(signature.begin(), signature.end(), output.begin());
            return true;
        };
        const auto wallet_sign = [&](const mldsa44::PublicKey& public_key, pqmn::Role role, pqmn::Signature& output) {
            const auto id = pq::GetID(public_key, Params().NetworkIDString());
            mldsa44::Key key;
            return id && GetPQKey(*id, key, false) && key.GetPublicKey() == public_key && sign(key, role, output);
        };
        if ((op.action == pqmn::Action::REGISTER || op.action == pqmn::Action::UPDATE) &&
            !wallet_sign(op.action == pqmn::Action::REGISTER ? op.owner : original.owner, pqmn::Role::OWNER, op.ownerSignature))
            return fail("PQ masternode owner key is unavailable in this wallet");
        if (op.action == pqmn::Action::REGISTER && !wallet_sign(op.collateralKey, pqmn::Role::COLLATERAL, op.collateralSignature))
            return fail("PQ masternode collateral key is unavailable in this wallet");
        if (op.action != pqmn::Action::UPDATE || op.operatorKey != original.operatorKey) {
            const auto& expected = (op.action == pqmn::Action::REGISTER || op.action == pqmn::Action::UPDATE) ? op.operatorKey : original.operatorKey;
            if (!operator_key || operator_key->GetPublicKey() != expected || !sign(*operator_key, pqmn::Role::OPERATOR, op.operatorSignature))
                return fail("PQ masternode operator signer is unavailable or does not match");
        }
        payload.data = pqmn::Encode(op);
        tx_new.extraPayload = pq::EncodePayload(payload);
    }
    const CTransaction signing_tx(tx_new);
    for (size_t i = 0; i < tx_new.vin.size(); ++i) {
        pq::KeyID id;
        mldsa44::Key key;
        if (!pq::ExtractID(prevouts[i].scriptPubKey, id) ||
            !GetPQKey(pq::EncodeAddress(id, Params().NetworkIDString()), key)) return fail("Could not decrypt PQ input key");
        const auto message = pq::SignatureMessage(signing_tx, prevouts, payload, consensus.hashGenesisBlock, i);
        std::vector<unsigned char> signature;
        const auto context = pq::SignatureContext(Params().NetworkIDString());
        if (message.empty() || !context || !key.Sign(message, *context, signature) ||
            signature.size() != payload.authorizations[i].signature.size()) return fail("Signing PQ transaction failed");
        std::copy(signature.begin(), signature.end(), payload.authorizations[i].signature.begin());
    }
    tx_new.extraPayload = pq::EncodePayload(payload);
    const CTransaction finalized(tx_new);
    if (!pq::VerifyInputs(finalized, prevouts, Params(), reason)) return false;
    CAmount output_value = 0;
    for (const auto& output : tx_new.vout) {
        if (!consensus.MoneyRange(output.nValue) || output.nValue > consensus.nMaxMoneyOut - output_value ||
            IsDust(output, dustRelayFee)) return fail("Invalid PQ output amount");
        output_value += output.nValue;
    }
    if (output_value > input_value) return fail("PQ inputs do not cover outputs");
    fee = input_value - output_value;
    const auto size = GetSerializeSize(finalized, PROTOCOL_VERSION);
    if (fee > maxTxFee || fee < required_fee(size) || fee < minRelayTxFee.GetFee(size))
        return fail("PQ transaction fee is outside wallet policy");
    tx = MakeTransactionRef(std::move(tx_new));
    reason.clear();
    return true;
}
