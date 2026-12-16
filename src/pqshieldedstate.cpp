// Copyright (c) 2026 The OrganicLife Coin developers
// Distributed under the MIT software license, see the accompanying file COPYING.
#include <pqshieldedstate.h>
#include <pqshielded.h>
#include <coins.h>
#include <chainparams.h>
#include <streams.h>
#include <hash.h>

extern "C" int32_t olc_pqsh_tree_hash(uint8_t, const uint64_t*, const uint64_t*, uint64_t*);

namespace pqshielded {
bool Canonical(const Digest& digest) {
    return std::all_of(digest.begin(), digest.end(), [](uint64_t word) { return word < UINT64_C(0xffffffff00000001); });
}
bool ValidRecord(const Bytes& key, const Optional<Bytes>& value) {
    return !key.empty() && key.size() <= MAX_RECORD_KEY && (!value || value->size() <= MAX_RECORD_VALUE);
}
namespace {
Digest Hash(uint8_t kind, const Digest& left = {}, const Digest& right = {})
{
    Digest result;
    if (olc_pqsh_tree_hash(kind, left.data(), right.data(), result.data()) != 1)
        throw std::runtime_error("experimental shielded tree hash failed");
    return result;
}
const std::array<Digest, 33>& EmptyRoots()
{
    static const auto roots = [] {
        std::array<Digest, 33> result;
        result[0] = Hash(0);
        for (size_t level = 0; level < 32; ++level) result[level + 1] = Hash(2, result[level], result[level]);
        return result;
    }();
    return roots;
}
Optional<Bytes> Read(const CCoinsView& view, const Bytes& key)
{
    Bytes value;
    if (!view.GetPQShieldedRecord(key, value)) return nullopt;
    return value;
}
const Bytes POOL_KEY{'s'};
const Bytes POOL_INIT_KEY{'i'};
Bytes DigestKey(unsigned char kind, const Digest& digest)
{
    CDataStream s(SER_DISK, 0); s << kind << digest;
    return {s.begin(), s.end()};
}
Bytes TreeKey(uint8_t level, uint32_t index)
{
    CDataStream s(SER_DISK, 0); s << uint8_t{'t'} << level << index;
    return {s.begin(), s.end()};
}
Digest Subtree(const CCoinsView& view, uint8_t level, uint32_t index, uint32_t occupied)
{
    const uint64_t start = uint64_t(index) << level;
    const uint64_t width = uint64_t{1} << level;
    if (start >= occupied) return EmptyRoots()[level];
    if (start + width <= occupied) {
        const auto bytes = Read(view, TreeKey(level, index));
        if (!bytes || bytes->size() != 40)
            throw std::ios_base::failure("missing or malformed shielded tree node; reindex required");
        CDataStream s(*bytes, SER_DISK, 0);
        Digest digest; s >> digest;
        if (!Canonical(digest)) throw std::ios_base::failure("noncanonical shielded tree node; reindex required");
        return digest;
    }
    return Hash(2, Subtree(view, level - 1, index * 2, occupied), Subtree(view, level - 1, index * 2 + 1, occupied));
}
bool Matches(const CCoinsView& view, const RecordUndo& undo)
{
    if (!undo.Valid()) return false;
    for (const auto& entry : undo.entries) if (Read(view, entry.key) != entry.after) return false;
    return true;
}
} // namespace
Digest Frontier::Root() const
{
    const auto& empty = EmptyRoots();
    Digest root = empty[0];
    for (size_t level = 0; level < 32; ++level)
        root = (count & (uint32_t{1} << level)) ? Hash(2, branches[level], root) : Hash(2, root, empty[level]);
    return root;
}
bool Frontier::Append(const Digest& commitment, RecordChanges* nodes)
{
    if (count == UINT32_MAX || !Canonical(commitment)) return false;
    Digest current = Hash(1, commitment);
    for (size_t level = 0; level < 32; ++level) {
        if (nodes) {
            CDataStream s(SER_DISK, 0); s << current;
            (*nodes)[TreeKey(level, count >> level)] = Bytes(s.begin(), s.end());
        }
        if (!(count & (uint32_t{1} << level))) {
            branches[level] = current;
            ++count;
            return true;
        }
        current = Hash(2, branches[level], current);
    }
    return false;
}
bool ApplyChanges(CCoinsViewCache& view, const RecordChanges& changes, RecordUndo& undo)
{
    if (changes.size() > MAX_UNDO_RECORDS || !Matches(view, undo)) return false;
    for (const auto& change : changes) if (!ValidRecord(change.first, change.second)) return false;
    RecordUndo next = undo;
    CCoinsViewCache child(&view);
    child.SetBestBlock(view.GetBestBlock());
    child.GetBestAnchor();
    for (const auto& change : changes) {
        auto it = std::find_if(next.entries.begin(), next.entries.end(), [&](const RecordUndo::Entry& entry) { return entry.key == change.first; });
        if (it == next.entries.end()) next.entries.push_back({change.first, Read(view, change.first), change.second});
        else it->after = change.second;
        if (next.entries.size() > MAX_UNDO_RECORDS) return false;
        child.SetPQShieldedRecord(change.first, change.second);
    }
    if (!child.Flush()) return false;
    undo = std::move(next);
    return true;
}
bool RestoreChanges(CCoinsViewCache& view, const RecordUndo& undo)
{
    if (!Matches(view, undo)) return false;
    CCoinsViewCache child(&view);
    child.SetBestBlock(view.GetBestBlock());
    child.GetBestAnchor();
    for (const auto& entry : undo.entries) child.SetPQShieldedRecord(entry.key, entry.before);
    return child.Flush();
}
bool PoolState::Valid() const
{
    if (balance < 0 || balance > MAX_AMOUNT || anchors.empty() || anchors.size() > MAX_ANCHORS ||
        anchors.back().occupied != frontier.Count() || anchors.back().root != frontier.Root()) return false;
    std::set<Digest> roots;
    for (size_t i = 0; i < anchors.size(); ++i) {
        const auto& anchor = anchors[i];
        if (!Canonical(anchor.root) || anchor.occupied > frontier.Count() ||
            (i && anchor.occupied <= anchors[i - 1].occupied) || !roots.insert(anchor.root).second ||
            (!anchor.occupied && anchor.root != Frontier{}.Root())) return false;
    }
    return true;
}
PoolState LoadPool(const CCoinsView& view)
{
    const auto record = Read(view, POOL_KEY);
    const auto initialized = Read(view, POOL_INIT_KEY);
    if (!record && !initialized) return {};
    if (!record || initialized != Optional<Bytes>(Bytes{1}))
        throw std::ios_base::failure("missing or invalid initialized shielded pool");
    CDataStream s(*record, SER_DISK, 0);
    PoolState pool; s >> pool;
    if (!s.empty()) throw std::ios_base::failure("trailing shielded pool data");
    return pool;
}
PoolState RequirePool(const CCoinsView& view)
{
    if (!Read(view, POOL_KEY) || !Read(view, POOL_INIT_KEY))
        throw std::ios_base::failure("missing active shielded pool; reindex required");
    return LoadPool(view);
}
NoteState LookupNote(const CCoinsView& view, const Digest& commitment, const Digest& nullifier)
{
    if (!Canonical(commitment) || !Canonical(nullifier))
        throw std::ios_base::failure("noncanonical shielded note identifier");
    const auto pool = LoadPool(view);
    NoteState state;
    const auto position = Read(view, DigestKey('c', commitment));
    if (position) {
        CDataStream s(*position, SER_DISK, 0);
        uint32_t index; s >> index;
        if (!s.empty() || index >= pool.frontier.Count())
            throw std::ios_base::failure("invalid shielded commitment position");
        state.position = index;
    }
    const auto marker = Read(view, DigestKey('n', nullifier));
    if (marker) {
        if (*marker != Bytes{1} || !state.position)
            throw std::ios_base::failure("invalid shielded note nullifier marker");
        state.spent = true;
    }
    return state;
}
Optional<MembershipWitness> GetWitness(const CCoinsView& view, const Digest& commitment, const Digest& nullifier)
{
    const auto state = LookupNote(view, commitment, nullifier);
    if (!state.position || state.spent) return nullopt;
    const auto pool = RequirePool(view);
    MembershipWitness result;
    result.root = pool.frontier.Root();
    result.occupied = pool.frontier.Count();
    result.index = *state.position;
    auto root = Hash(1, commitment);
    if (root != Subtree(view, 0, result.index, result.occupied))
        throw std::ios_base::failure("shielded commitment leaf mismatch; reindex required");
    for (uint8_t level = 0; level < 32; ++level) {
        result.path[level] = Subtree(view, level, (result.index >> level) ^ 1, result.occupied);
        root = (result.index >> level) & 1 ? Hash(2, result.path[level], root) : Hash(2, root, result.path[level]);
    }
    if (root != result.root) throw std::ios_base::failure("shielded membership root mismatch; reindex required");
    return result;
}
bool BeginBlock(CCoinsViewCache& view, const CChainParams& params, int height, RecordUndo& undo, int64_t parent_mtp, int64_t grandparent_mtp)
{
    if (!Active(params, height, parent_mtp)) return true;
    if (Active(params, height - 1, grandparent_mtp)) { RequirePool(view); return true; }
    if (Read(view, POOL_KEY) || Read(view, POOL_INIT_KEY))
        throw std::ios_base::failure("shielded pool already initialized before activation");
    CDataStream s(SER_DISK, 0); s << PoolState{};
    return ApplyChanges(view, {{POOL_KEY, Bytes(s.begin(), s.end())}, {POOL_INIT_KEY, Bytes{1}}}, undo);
}
namespace {
Bytes UndoKey(const uint256& hash)
{
    CDataStream s(SER_DISK, 0); s << uint8_t{'u'} << hash;
    return {s.begin(), s.end()};
}
} // namespace
bool EncodeUndoDelta(const RecordUndo& undo, Bytes& bytes)
{
    bytes.clear();
    if (!undo.Valid()) return false;
    if (undo.entries.empty()) return true;
    try {
        RecordUndo delta = undo;
        for (auto& entry : delta.entries) {
            if (entry.key == POOL_KEY && entry.before) {
                if (!entry.after) return false;
                PoolState before, after;
                CDataStream old(*entry.before, SER_DISK, 0), current(*entry.after, SER_DISK, 0);
                old >> before;
                current >> after;
                if (!old.empty() || !current.empty()) return false;
                // At most one new root per block. The rest of the anchor
                // window is already in chainstate. Keep only the evicted root.
                const bool appended = after.frontier.Count() != before.frontier.Count();
                const bool evicted = appended && before.anchors.size() == MAX_ANCHORS;
                if (after.anchors.size() != before.anchors.size() + appended - evicted) return false;
                for (size_t i = evicted; i < before.anchors.size(); ++i) {
                    const auto& a = before.anchors[i];
                    const auto& b = after.anchors[i - evicted];
                    if (a.occupied != b.occupied || a.root != b.root) return false;
                }
                CDataStream prior(SER_DISK, 0);
                prior << before.balance << before.frontier << uint8_t(evicted);
                if (evicted) prior << before.anchors.front();
                entry.before = Bytes(prior.begin(), prior.end());
            }
            entry.after = nullopt;
        }
        CDataStream s(SER_DISK, 0);
        s << uint8_t{3} << SerializeHash(undo) << delta;
        if (s.size() > MAX_RECORD_VALUE) return false;
        bytes.assign(s.begin(), s.end());
        return true;
    } catch (const std::ios_base::failure&) { return false; }
}

bool RestoreUndoDelta(CCoinsViewCache& view, const Bytes& bytes)
{
    if (bytes.empty() || bytes.size() > MAX_RECORD_VALUE) return false;
    try {
        CDataStream s(bytes, SER_DISK, 0);
        RecordUndo undo;
        if (bytes.front() == 2 || bytes.front() == 3) {
            uint8_t version;
            uint256 expected;
            s >> version >> expected >> undo;
            for (auto& entry : undo.entries) {
                if (entry.after) return false;
                entry.after = Read(view, entry.key);
                if (version == 3 && entry.key == POOL_KEY && entry.before) {
                    auto pool = RequirePool(view);
                    const auto count = pool.frontier.Count();
                    CDataStream prior(*entry.before, SER_DISK, 0);
                    uint8_t evicted;
                    prior >> pool.balance >> pool.frontier >> evicted;
                    if (pool.frontier.Count() > count || evicted > 1) return false;
                    if (pool.frontier.Count() != count) pool.anchors.pop_back();
                    if (evicted) {
                        PoolState::Anchor front;
                        prior >> front;
                        pool.anchors.insert(pool.anchors.begin(), front);
                    }
                    if (!prior.empty()) return false;
                    CDataStream old(SER_DISK, 0);
                    old << pool;
                    entry.before = Bytes(old.begin(), old.end());
                }
            }
            if (!undo.Valid() || expected != SerializeHash(undo)) return false;
        } else {
            s >> undo; // legacy v1 full undo
        }
        return s.empty() && RestoreChanges(view, undo);
    } catch (const std::ios_base::failure&) { return false; }
}

// Reconnecting an old block can reuse a legacy rev file without an extension.
bool SaveBlockUndo(CCoinsViewCache& view, const uint256& hash, const RecordUndo& undo)
{
    Bytes bytes;
    if (Read(view, UndoKey(hash)) || !EncodeUndoDelta(undo, bytes)) return false;
    if (!bytes.empty()) view.SetPQShieldedRecord(UndoKey(hash), bytes);
    return true;
}

bool UndoBlock(CCoinsViewCache& view, const uint256& hash)
{
    const auto record = Read(view, UndoKey(hash));
    if (!record || !RestoreUndoDelta(view, *record)) return false;
    view.SetPQShieldedRecord(UndoKey(hash), nullopt);
    return true;
}
bool PreparePoolTransition(const CCoinsView& view, const Bytes& statement,
                           RecordChanges& changes, std::string& reason)
{
    changes.clear(); reason.clear();
    auto fail = [&reason](const char* error) { reason = error; return false; };
    PublicStatement p;
    if (!DecodePublicStatement(statement, p)) return fail("bad-shielded-experiment-statement");
    auto pool = LoadPool(view);
    if (std::none_of(pool.anchors.begin(), pool.anchors.end(), [&](const PoolState::Anchor& anchor) {
        return anchor.root == p.root && anchor.occupied == p.occupied;
    })) return fail("bad-shielded-anchor");
    if (p.deposit > MAX_AMOUNT - pool.balance || p.withdrawal > pool.balance + p.deposit ||
        p.fee > pool.balance + p.deposit - p.withdrawal) return fail("bad-shielded-pool-balance");
    pool.balance += p.deposit - p.withdrawal - p.fee;
    const auto original_count = pool.frontier.Count();
    if (p.commitments.size() > UINT32_MAX - pool.frontier.Count()) return fail("bad-shielded-tree-full");
    RecordChanges prepared;
    for (const auto& nf : p.nullifiers) {
        const auto key = DigestKey('n', nf);
        const auto marker = Read(view, key);
        if (marker) {
            if (*marker != Bytes{1}) throw std::ios_base::failure("invalid shielded nullifier marker");
            return fail("bad-shielded-spent-nullifier");
        }
        prepared[key] = Bytes{1};
    }
    for (const auto& cm : p.commitments) {
        const auto key = DigestKey('c', cm);
        const auto position = Read(view, key);
        if (position) {
            CDataStream s(*position, SER_DISK, 0); uint32_t occupied; s >> occupied;
            if (!s.empty() || occupied >= original_count) throw std::ios_base::failure("invalid shielded commitment position");
            return fail("bad-shielded-duplicate-commitment");
        }
        CDataStream s(SER_DISK, 0); s << pool.frontier.Count();
        prepared[key] = Bytes(s.begin(), s.end());
        if (!pool.frontier.Append(cm, &prepared)) return fail("bad-shielded-tree-full");
    }
    for (const auto& change : prepared)
        if (change.first[0] == 't' && Read(view, change.first))
            throw std::ios_base::failure("pre-existing shielded append node; reindex required");
    if (!p.commitments.empty()) {
        pool.anchors.push_back({pool.frontier.Root(), pool.frontier.Count()});
        if (pool.anchors.size() > MAX_ANCHORS) pool.anchors.erase(pool.anchors.begin());
    }
    CDataStream s(SER_DISK, 0); s << pool;
    prepared[POOL_KEY] = Bytes(s.begin(), s.end());
    if (!Read(view, POOL_INIT_KEY)) prepared[POOL_INIT_KEY] = Bytes{1};
    changes = std::move(prepared);
    return true;
}
bool FundingCoins(const CCoinsViewCache& view, const CTransaction& tx,
                  const CChainParams& params, int spend_height,
                  std::vector<CTxOut>& prevouts, std::string& reason)
{
    prevouts.clear(); reason.clear();
    auto fail = [&reason](const char* error) { reason = error; return false; };
    if (!params.SupportsPQ()) return fail("bad-shielded-network");
    if (spend_height < 0 || tx.vin.size() > 2) return fail("bad-shielded-funding-height-or-count");
    std::vector<CTxOut> outputs;
    for (const auto& input : tx.vin) {
        const auto& coin = view.AccessCoin(input.prevout);
        if (coin.IsSpent()) return fail("missing-funding-input");
        if (uint64_t(coin.nHeight) >= uint64_t(spend_height))
            return fail("shielded-experiment-unconfirmed-funding");
        if ((coin.IsCoinBase() || coin.IsCoinStake()) &&
            int64_t(spend_height) - coin.nHeight < int64_t(params.GetConsensus().nCoinbaseMaturity))
            return fail("bad-txns-premature-spend-of-coinbase-coinstake");
        outputs.push_back(coin.out);
    }
    prevouts = std::move(outputs);
    return true;
}
} // namespace pqshielded
