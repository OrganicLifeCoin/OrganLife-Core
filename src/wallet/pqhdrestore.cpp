// Copyright (c) 2026 The OrganicLife Coin developers
// Distributed under the MIT software license, see the accompanying file COPYING.
#include <wallet/wallet.h>
#include <evo/pqmasternode.h>
#include <random.h>
#include <validation.h>
#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
#include <olc_pqsh_experiment.h>
#endif

bool CWallet::HasPQHD() const
{
    LOCK(cs_KeyStore);
    return m_pq_hd.version != 0;
}

bool CWallet::LoadPQHD(const pqhd::State& state)
{
    LOCK(cs_KeyStore);
    if (m_pq_hd.version || state.version != 1 || state.genesis != Params().GetConsensus().hashGenesisBlock ||
        !SetCrypted()) return false;
    m_pq_hd = state;
    return true;
}

bool CWallet::NextPQSeed(pqhd::Branch branch, pqhd::Bytes& seed, pqhd::State& updated) const
{
    AssertLockHeld(cs_KeyStore);
    if (!m_pq_hd.version) {
        seed.resize(mldsa44::SEED_SIZE);
        GetStrongRandBytes(seed.data(), seed.size());
        return true;
    }
    pqhd::Bytes entropy;
    updated = m_pq_hd;
    if (branch >= pqhd::BRANCHES || updated.next[branch] == UINT32_MAX ||
        !pqhd::Open(updated, vMasterKey, entropy)) return false;
    seed = pqhd::Derive(entropy, updated.genesis, branch, updated.next[branch]++);
    return !seed.empty() && pqhd::Seal(entropy, vMasterKey, updated);
}

bool CWallet::CommitPQChild(const pqhd::State& updated, const std::function<bool(WalletBatch&)>& write)
{
    AssertLockHeld(cs_KeyStore);
    WalletBatch batch(*database);
    if (m_pq_hd.version != updated.version || !batch.TxnBegin()) return false;
    if (!write(batch) || (updated.version && !batch.WritePQHD(updated, true))) {
        batch.TxnAbort();
        return false;
    }
    if (!batch.TxnCommit()) return false;
    m_pq_hd = updated;
    return true;
}

namespace {
// Search a bounded set of candidates per pass. Do not retain the chain's
// outputs in memory or hold the wallet and chain locks across disk reads.
bool Discover(CWallet& wallet, const pqhd::Bytes& root, const CBlockIndex* tip, unsigned gap,
              pqhd::State& state, const CBlockIndex* through)
{
    using namespace pqhd;
    // On a tip extension only the outstanding gap can reveal new keys.
    // Once that gap advances, newly exposed indices need the entire chain.
    Counters scanned = state.next;
    while (true) {
        std::map<pq::KeyID, std::pair<Branch,uint32_t>> ids;
        std::map<uint32_t, Bytes> receivers;
        for (auto branch : {RECEIVE, CHANGE, OPERATOR, SHIELDED}) {
#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
            if (branch == SHIELDED && !pqshwallet::Available()) continue;
#else
            if (branch == SHIELDED) continue;
#endif
            if (state.next[branch] > UINT32_MAX - gap) return false;
            while (scanned[branch] < state.next[branch] + gap) {
                const auto n = scanned[branch]++;
                auto seed = Derive(root, state.genesis, branch, n);
                if (branch == SHIELDED) {
                    receivers.emplace(n, std::move(seed));
                    continue;
                }
                mldsa44::Key key;
                if (!key.SetSeed(seed)) return false;
                const auto id = pq::GetID(key.GetPublicKey(), Params().NetworkIDString());
                if (!id || !ids.emplace(*id, std::make_pair(branch,n)).second) return false;
            }
        }
        if (ids.empty() && receivers.empty()) return true;
        const auto mark = [&](const pq::KeyID& id, bool isOperator) {
            const auto it = ids.find(id);
            if (it == ids.end()) return;
            const auto branch = it->second.first;
            if ((branch == OPERATOR) == isOperator)
                state.next[branch] = std::max(state.next[branch], it->second.second + 1);
        };
        const auto* stop = through;
        through = nullptr;
        for (auto* index = tip; index && index != stop; index = index->pprev) {
            if (wallet.IsAbortingRescan() || wallet.IsLocked()) return false;
            CBlock block;
            if (!ReadBlockFromDisk(block, index)) return false;
            for (const auto& tx : block.vtx) {
                for (const auto& output : tx->vout) {
                    pq::KeyID id;
                    if (pq::ExtractID(output.scriptPubKey, id)) mark(id, false);
                }
                if (pq::IsMasternode(*tx)) {
                    pq::Payload payload;
                    pqmn::Payload op;
                    if (!pq::DecodePayload(*tx, payload) || !pqmn::Decode(payload.data, op)) return false;
                    if (op.action == pqmn::Action::REGISTER || op.action == pqmn::Action::UPDATE) {
                        auto id = pq::GetID(op.operatorKey, Params().NetworkIDString());
                        if (id) mark(*id, true);
                        mark(op.payout, false);
                        mark(op.operatorPayout, false);
                        auto owner = pq::GetID(op.owner, Params().NetworkIDString());
                        if (owner) mark(*owner, false);
                    }
                }
#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
                if (!receivers.empty() && pqshielded::IsExperiment(*tx)) {
                    pqshielded::Payload payload;
                    pqshielded::PublicStatement statement;
                    if (!pqshielded::DecodePayload(*tx, payload) ||
                        !pqshielded::DecodePublicStatement(payload.statement, statement)) return false;
                    Bytes note(OLC_PQSH_NOTE_BYTES);
                    for (const auto& [n, secret] : receivers) {
                        for (size_t i = 0; i < statement.commitments.size(); ++i) {
                            if (olc_pqsh_recover_output(secret.data(), secret.size(), payload.statement.data(),
                                    payload.statement.size(), i, note.data(), note.size()) == 1)
                                state.next[SHIELDED] = std::max(state.next[SHIELDED], n + 1);
                        }
                    }
                }
#endif
            }
        }
    }
}
}

bool CWallet::SetupPQHD(const fs::path& phrase, bool restore, unsigned gap,
                        pqhd::Counters& counts, std::string& reason,
                        WalletRescanReserver* rescanReserver)
{
    const auto fail = [&](const char* msg) { reason = msg; return false; };
    if (!Params().SupportsPQ() || gap < 1 || gap > 1000) return fail("Invalid network or discovery gap");
    {
        LOCK2(cs_wallet, cs_KeyStore);
        if (!IsCrypted() || IsLocked() || fWalletUnlockStaking || m_pq_hd.version)
            return fail("Requires a fully unlocked encrypted wallet without a PQ HD seed");
    }
    std::unique_ptr<WalletRescanReserver> ownedReserver;
    WalletRescanReserver* reserverPtr = rescanReserver;
    if (!reserverPtr) {
        ownedReserver = std::make_unique<WalletRescanReserver>(this);
        reserverPtr = ownedReserver.get();
    }
    if (!reserverPtr->isReserved() && !reserverPtr->reserve())
        return fail("Wallet scan already running");
    WalletRescanReserver& reserver = *reserverPtr;
    pqhd::State state;
    state.genesis = Params().GetConsensus().hashGenesisBlock;
    pqhd::Bytes root;
    if (!pqhd::PhraseFile(phrase, restore, root))
        return fail("Expected an absolute local path, new for creation or private and checksummed for recovery");
    struct PhraseCleanup {
        fs::path path;
        bool active;
        ~PhraseCleanup() { if (active) { boost::system::error_code ec; fs::remove(path, ec); } }
    } cleanup{phrase, !restore};
    {
        WAIT_LOCK(cs_main, chainLock);
        if (restore) {
            if (IsAbortingRescan()) return fail("PQ HD recovery was aborted");
            const CBlockIndex* scanned = nullptr;
            do {
                const auto* tip = chainActive.Tip();
                {
                    REVERSE_LOCK(chainLock);
                    if (!tip || !Discover(*this, root, tip, gap, state, scanned))
                        return fail("PQ HD discovery failed or was interrupted");
                }
                if (!chainActive.Contains(tip)) return fail("Chain reorganized during discovery. Retry recovery.");
                scanned = tip;
            } while (scanned != chainActive.Tip());
            if (IsAbortingRescan()) return fail("PQ HD recovery was aborted");
        }
        LOCK2(cs_wallet, cs_KeyStore);
        if (restore && IsAbortingRescan()) return fail("PQ HD recovery was aborted");
        if (m_pq_hd.version || IsLocked() || fWalletUnlockStaking ||
            !pqhd::Seal(root, vMasterKey, state)) return fail("Chain or wallet changed during setup");
        std::map<pq::KeyID, pqwallet::Record> keys;
        std::set<pq::KeyID> change;
        std::map<pq::KeyID, pqwallet::OperatorRecovery> operators;
#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
        std::map<uint256, pqshwallet::Record> receivers;
#endif
        const auto& network = Params().NetworkIDString();
        for (auto branch : {pqhd::RECEIVE, pqhd::CHANGE, pqhd::OPERATOR, pqhd::SHIELDED}) {
            for (uint32_t i = 0; i < state.next[branch]; ++i) {
                auto seed = pqhd::Derive(root, state.genesis, branch, i);
#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
                if (branch == pqhd::SHIELDED) {
                    pqshwallet::Record receiver;
                    if (!pqshwallet::Store(seed, vMasterKey, state.genesis, true, receiver))
                        return fail("Invalid recovered receiver");
                    receivers.emplace(pqshwallet::ID(receiver.recipient, state.genesis), receiver);
                    continue;
                }
#endif
                pqwallet::Record record;
                if (!(branch == pqhd::OPERATOR ?
                      pqwallet::EncryptOperatorRecovery(seed, vMasterKey, network, state.genesis, record) :
                      pqwallet::EncryptSeed(seed, vMasterKey, network, record))) return fail("Key recovery failed");
                const auto id = pq::GetID(record.public_key, network);
                if (!id || m_pq_keys.count(*id) || m_pq_operator_recovery.count(*id))
                    return fail("Key already exists, restore into a fresh wallet");
                if (branch == pqhd::OPERATOR) operators.emplace(*id, pqwallet::OperatorRecovery{record, 1});
                else keys.emplace(*id, record);
                if (branch == pqhd::CHANGE) change.insert(*id);
            }
        }
        WalletBatch batch(*database);
        if (!batch.TxnBegin()) return fail("Could not begin recovery");
        bool ok = batch.WritePQHD(state, false);
        for (const auto& id : change) ok = ok && batch.WritePQChange(id);
        for (const auto& [id, record] : keys) ok = ok && batch.WritePQKey(id, record);
        for (const auto& [id, record] : operators) ok = ok && batch.WritePQOperatorRecovery(state.genesis, id, record);
#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
        for (const auto& [id, record] : receivers) ok = ok && batch.WritePQShieldedReceiver(state.genesis, id, record);
#endif
        if (!ok) {
            batch.TxnAbort();
            return fail("Could not persist recovered keys");
        }
        if (restore && IsAbortingRescan()) {
            batch.TxnAbort();
            return fail("PQ HD recovery was aborted");
        }
        if (!batch.TxnCommit()) return fail("Recovery commit failed");
        m_pq_hd = state;
        m_pq_keys.merge(keys);
        m_pq_change.merge(change);
        m_pq_operator_recovery.merge(operators);
#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
        m_pq_shielded_receivers.merge(receivers);
        ClearPQNoteCache();
#endif
        nTimeFirstKey = 1;
        counts = state.next;
        cleanup.active = false;
    }
    // Both Qt and RPC reserve discovery and the subsequent history scan as
    // one operation. Release the chain and wallet locks before scanning.
    if (restore) {
        auto* start = WITH_LOCK(cs_main, return chainActive.Genesis(); );
        if (!start || ScanForWalletTransactions(start, nullptr, reserver, true) || IsAbortingRescan())
            return fail("PQ keys installed. Unlock and retry rescanblockchain from height 0.");
    }
    return true;
}
