// Copyright (c) 2026 The OrganicLife Coin developers
// Distributed under the MIT software license, see the accompanying file COPYING.
#ifndef ORGANICLIFE_PQSHIELDEDSTATE_H
#define ORGANICLIFE_PQSHIELDEDSTATE_H

#include <serialize.h>
#include <set>

class CCoinsViewCache;
class CCoinsView;
class CChainParams;
class uint256;
namespace pqshielded {
using Digest = std::array<uint64_t, 5>;
using Bytes = std::vector<unsigned char>;
using RecordChanges = std::map<Bytes, Optional<Bytes>>;
constexpr size_t MAX_RECORD_KEY = 64;
constexpr size_t MAX_RECORD_VALUE = 64 * 1024;
constexpr size_t MAX_UNDO_RECORDS = 256;

bool Canonical(const Digest& digest);
bool ValidRecord(const Bytes& key, const Optional<Bytes>& value);

class Frontier {
    uint32_t count{0};
    std::array<Digest, 32> branches{};
public:
    uint32_t Count() const { return count; }
    Digest Root() const;
    bool Append(const Digest& commitment, RecordChanges* nodes = nullptr);

    template <typename Stream> void Serialize(Stream& s) const { s << count << branches; }
    template <typename Stream> void Unserialize(Stream& s) {
        Frontier decoded;
        s >> decoded.count >> decoded.branches;
        for (const auto& branch : decoded.branches)
            if (!Canonical(branch)) throw std::ios_base::failure("noncanonical shielded frontier");
        *this = decoded;
    }
};

// Changes contain public consensus data only, never wallet secrets.
struct RecordUndo {
    struct Entry { Bytes key; Optional<Bytes> before, after; };
    std::vector<Entry> entries;
    bool Valid() const {
        if (entries.size() > MAX_UNDO_RECORDS) return false;
        std::set<Bytes> keys;
        for (const auto& entry : entries)
            if (!ValidRecord(entry.key, entry.before) || !ValidRecord(entry.key, entry.after) || !keys.insert(entry.key).second) return false;
        return true;
    }
    template <typename Stream> void Serialize(Stream& s) const {
        if (!Valid()) throw std::ios_base::failure("invalid shielded undo");
        s << uint8_t{1};
        WriteCompactSize(s, entries.size());
        for (const auto& entry : entries) {
            s << entry.key;
            for (const auto* value : {&entry.before, &entry.after}) {
                s << uint8_t(bool(*value));
                if (*value) s << **value;
            }
        }
    }
    template <typename Stream> void Unserialize(Stream& s) {
        uint8_t version; s >> version;
        if (version != 1) throw std::ios_base::failure("unknown shielded undo version");
        const auto count = ReadCompactSize(s);
        if (count > MAX_UNDO_RECORDS) throw std::ios_base::failure("oversize shielded undo");
        auto bytes = [&s](size_t maximum) {
            const auto size = ReadCompactSize(s);
            if (size > maximum) throw std::ios_base::failure("oversize shielded undo field");
            Bytes result(size);
            if (size) s.read(reinterpret_cast<char*>(result.data()), size);
            return result;
        };
        RecordUndo decoded;
        for (size_t i = 0; i < count; ++i) {
            Entry entry; entry.key = bytes(MAX_RECORD_KEY);
            for (auto* value : {&entry.before, &entry.after}) {
                uint8_t present; s >> present;
                if (present > 1) throw std::ios_base::failure("invalid shielded undo flag");
                if (present) *value = bytes(MAX_RECORD_VALUE);
            }
            decoded.entries.push_back(std::move(entry));
        }
        if (!decoded.Valid()) throw std::ios_base::failure("invalid shielded undo records");
        *this = std::move(decoded);
    }
};
bool ApplyChanges(CCoinsViewCache& view, const RecordChanges& changes, RecordUndo& undo);
bool RestoreChanges(CCoinsViewCache& view, const RecordUndo& undo);

constexpr size_t MAX_ANCHORS = 128;
struct PoolState {
    struct Anchor {
        Digest root; uint32_t occupied;
        template <typename Stream> void Serialize(Stream& s) const { s << root << occupied; }
        template <typename Stream> void Unserialize(Stream& s) { s >> root >> occupied; }
    };
    int64_t balance{0};
    Frontier frontier;
    std::vector<Anchor> anchors{{frontier.Root(), 0}};
    bool Valid() const;
    template <typename Stream> void Serialize(Stream& s) const {
        if (!Valid()) throw std::ios_base::failure("invalid shielded pool");
        s << uint8_t{1} << balance << frontier << anchors;
    }
    template <typename Stream> void Unserialize(Stream& s) {
        uint8_t version; s >> version;
        if (version != 1) throw std::ios_base::failure("unknown shielded pool version");
        PoolState decoded;
        s >> decoded.balance >> decoded.frontier;
        const auto count = ReadCompactSize(s);
        if (!count || count > MAX_ANCHORS) throw std::ios_base::failure("invalid shielded anchor count");
        decoded.anchors.resize(count);
        for (auto& anchor : decoded.anchors) s >> anchor;
        if (!decoded.Valid()) throw std::ios_base::failure("invalid shielded pool state");
        *this = std::move(decoded);
    }
};
PoolState LoadPool(const CCoinsView& view);
PoolState RequirePool(const CCoinsView& view);
struct NoteState {
    Optional<uint32_t> position;
    bool spent{false};
};
// Trusted public pool only; throws on corrupt positions/markers.
NoteState LookupNote(const CCoinsView& view, const Digest& commitment, const Digest& nullifier);
struct MembershipWitness {
    Digest root{};
    uint32_t occupied{}, index{};
    std::array<Digest, 32> path{};
};
// Trusted current pool only. Missing/corrupt tree records require reindex.
Optional<MembershipWitness> GetWitness(const CCoinsView& view, const Digest& commitment, const Digest& nullifier);
bool BeginBlock(CCoinsViewCache& view, const CChainParams& params, int height, RecordUndo& undo, int64_t parent_mtp = 0, int64_t grandparent_mtp = 0);
bool EncodeUndoDelta(const RecordUndo& undo, Bytes& bytes);
bool RestoreUndoDelta(CCoinsViewCache& view, const Bytes& bytes);
bool SaveBlockUndo(CCoinsViewCache& view, const uint256& hash, const RecordUndo& undo);
bool UndoBlock(CCoinsViewCache& view, const uint256& hash);
// Pool checks ONLY. Apply the result only after funding and proof verification.
bool PreparePoolTransition(const CCoinsView& view, const Bytes& statement,
                           RecordChanges& changes, std::string& reason);
} // namespace pqshielded
#endif
