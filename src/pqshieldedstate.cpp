// Copyright (c) 2026 The OrganicLife Coin developers
// Distributed under the MIT software license, see the accompanying file COPYING.
#include <pqshieldedstate.h>
#include <coins.h>

extern "C" int32_t librustzcash_pqsh_tree_hash(uint8_t, const uint64_t*, const uint64_t*, uint64_t*);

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
    if (librustzcash_pqsh_tree_hash(kind, left.data(), right.data(), result.data()) != 1)
        throw std::runtime_error("experimental shielded tree hash failed");
    return result;
}
Optional<Bytes> Read(const CCoinsView& view, const Bytes& key)
{
    Bytes value;
    if (!view.GetPQShieldedRecord(key, value)) return nullopt;
    return value;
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
    static const auto empty = [] {
        std::array<Digest, 33> roots;
        roots[0] = Hash(0);
        for (size_t level = 0; level < 32; ++level) roots[level + 1] = Hash(2, roots[level], roots[level]);
        return roots;
    }();
    Digest root = empty[0];
    for (size_t level = 0; level < 32; ++level)
        root = (count & (uint32_t{1} << level)) ? Hash(2, branches[level], root) : Hash(2, root, empty[level]);
    return root;
}
bool Frontier::Append(const Digest& commitment)
{
    if (count == UINT32_MAX || !Canonical(commitment)) return false;
    Digest current = Hash(1, commitment);
    for (size_t level = 0; level < 32; ++level) {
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
} // namespace pqshielded
