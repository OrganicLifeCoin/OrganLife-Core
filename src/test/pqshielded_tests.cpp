// Copyright (c) 2026 The OrganicLife Coin developers
// Distributed under the MIT software license, see the accompanying file COPYING.
#include <test/test_organiclife.h>
#include <pqshielded.h>
#include <undo.h>
#include <pqshieldedstate.h>
#include <chainparams.h>
#include <streams.h>
#include <consensus/tx_verify.h>
#include <consensus/validation.h>
#include <txmempool.h>
#include <validation.h>
#include <evo/specialtx_validation.h>
#include <boost/test/unit_test.hpp>

extern "C" int32_t librustzcash_pqsh_tree_hash(uint8_t, const uint64_t*, const uint64_t*, uint64_t*);

namespace {
struct ShieldedSetup : BasicTestingSetup { ShieldedSetup() : BasicTestingSetup(CBaseChainParams::REGTEST) {} };
struct ShieldedRecordDB : CCoinsViewDB {
    ShieldedRecordDB() : CCoinsViewDB(1 << 20, true) {}
    template <typename T> void Damage(const pqshielded::Bytes& key, const T& value) { BOOST_REQUIRE(db.Write(std::make_pair('P', key), value)); }
};
struct ShieldedViewHeight {
    CBlockIndex previous;
    const uint256 hash{uint256S("abcdef")};
    explicit ShieldedViewHeight(CCoinsViewCache& view, int height) {
        previous.nHeight = height - 1;
        BOOST_REQUIRE(mapBlockIndex.emplace(hash, &previous).second);
        view.SetBestBlock(hash);
    }
    ~ShieldedViewHeight() { mapBlockIndex.erase(hash); }
};
pqshielded::Bytes TreeKey(uint8_t level, uint32_t index)
{
    CDataStream key(SER_DISK, 0); key << uint8_t{'t'} << level << index;
    return {key.begin(), key.end()};
}
pqshielded::Digest TreeHash(uint8_t kind, const pqshielded::Digest& left = {}, const pqshielded::Digest& right = {})
{
    pqshielded::Digest result{};
    BOOST_REQUIRE_EQUAL(librustzcash_pqsh_tree_hash(kind, left.data(), right.data(), result.data()), 1);
    return result;
}
void CheckWitness(const pqshielded::MembershipWitness& witness, const pqshielded::Digest& commitment)
{
    auto root = TreeHash(1, commitment);
    for (size_t level = 0; level < witness.path.size(); ++level)
        root = (witness.index >> level) & 1 ? TreeHash(2, witness.path[level], root) : TreeHash(2, root, witness.path[level]);
    BOOST_CHECK(root == witness.root);
}

// Public test fields only; cryptographic witnesses are in the Rust fixture.
std::vector<unsigned char> Statement(uint8_t action, CAmount deposit, CAmount withdrawal,
                                     CAmount fee, uint8_t inputs, uint8_t outputs)
{
    CDataStream s(SER_NETWORK, 0);
    const std::array<unsigned char, 8> magic{{'O','L','C','S','H','L','D','0'}};
    const std::string id = "OLC-PQSH-offline-experiment-0000";
    s << magic;
    s.write(id.data(), id.size());
    s << uint32_t{0} << action << inputs << outputs;
    for (int i = 0; i < 5; ++i) s << uint64_t{1};
    s << uint32_t{2} << deposit << withdrawal << fee;
    for (int i = 0; i < inputs + outputs; ++i)
        for (int j = 0; j < 5; ++j) s << uint64_t(i + 2);
    const uint32_t effects_size = 8 + outputs * pqshielded::ENVELOPE_SIZE;
    s << effects_size << uint32_t{0} << uint32_t(outputs);
    std::vector<unsigned char> envelopes(outputs * pqshielded::ENVELOPE_SIZE, 0);
    if (!envelopes.empty()) s.write(reinterpret_cast<const char*>(envelopes.data()), envelopes.size());
    return {s.begin(), s.end()};
}
CMutableTransaction Transaction(uint8_t action, const pq::KeyID& id)
{
    CMutableTransaction tx;
    tx.nVersion = 3; tx.nType = CTransaction::PQ; tx.sapData = nullopt;
    if (action == 0) tx.vin.emplace_back(COutPoint(uint256S("01"), 0), CScript(), 7);
    if (action != 1) tx.vout.emplace_back(action == 0 ? 20 : 89, pq::GetScript(id));
    return tx;
}
pqshielded::Bytes PoolStatement(const pqshielded::PoolState& pool, uint8_t action,
                               CAmount deposit, CAmount withdrawal, CAmount fee,
                               uint8_t inputs, uint8_t outputs, uint64_t first_digest = 2)
{
    auto bytes = Statement(action, deposit, withdrawal, fee, inputs, outputs);
    CDataStream fields(SER_NETWORK, 0);
    fields << pool.frontier.Root() << pool.frontier.Count();
    std::copy(fields.begin(), fields.end(), bytes.begin() + 47);
    CDataStream digests(SER_NETWORK, 0);
    for (size_t i = 0; i < inputs + outputs; ++i) {
        pqshielded::Digest digest; digest.fill(first_digest + i);
        digests << digest;
    }
    std::copy(digests.begin(), digests.end(), bytes.begin() + 115);
    return bytes;
}
} // namespace

BOOST_FIXTURE_TEST_SUITE(pqshielded_tests, ShieldedSetup)
BOOST_AUTO_TEST_CASE(membership_witnesses_cover_partial_subtrees_undo_and_reopen)
{
    SetDataDir("pqshielded-witness-records");
    ClearDatadirCache();
    std::vector<pqshielded::Digest> commitments;
    pqshielded::Digest nullifier{};
    pqshielded::RecordUndo last_undo;
    const auto tip = uint256S("01");
    {
        CCoinsViewDB database(1 << 20);
        CCoinsViewCache view(&database);
        view.SetBestBlock(tip);
        for (uint64_t count = 1; count <= 65; ++count) {
            pqshielded::RecordChanges changes;
            pqshielded::RecordUndo undo;
            std::string reason;
            const auto statement = PoolStatement(pqshielded::LoadPool(view), 0, 101, 0, 1, 0, 1, count);
            BOOST_REQUIRE(pqshielded::PreparePoolTransition(view, statement, changes, reason));
            BOOST_REQUIRE(pqshielded::ApplyChanges(view, changes, undo));
            pqshielded::Digest commitment; commitment.fill(count);
            commitments.push_back(commitment);
            const auto pool = pqshielded::RequirePool(view);
            for (uint32_t index = 0; index < commitments.size(); ++index) {
                const auto witness = pqshielded::GetWitness(view, commitments[index], nullifier);
                BOOST_REQUIRE(witness);
                BOOST_CHECK_EQUAL(witness->index, index);
                BOOST_CHECK_EQUAL(witness->occupied, count);
                BOOST_CHECK(witness->root == pool.frontier.Root());
                CheckWitness(*witness, commitments[index]);
            }
            last_undo = std::move(undo);
        }
        BOOST_REQUIRE(view.Flush());
    }
    {
        CCoinsViewDB database(1 << 20);
        CCoinsViewCache view(&database);
        BOOST_CHECK(view.GetBestBlock() == tip);
        auto witness = pqshielded::GetWitness(view, commitments[0], nullifier);
        BOOST_REQUIRE(witness);
        CheckWitness(*witness, commitments[0]);
        BOOST_REQUIRE(pqshielded::RestoreChanges(view, last_undo));
        BOOST_CHECK(!pqshielded::GetWitness(view, commitments.back(), nullifier));
        BOOST_REQUIRE(pqshielded::GetWitness(view, commitments[63], nullifier));
        pqshielded::Bytes removed;
        BOOST_CHECK(!view.GetPQShieldedRecord(TreeKey(0, 64), removed));
        pqshielded::RecordChanges changes;
        pqshielded::RecordUndo undo;
        std::string reason;
        BOOST_REQUIRE(pqshielded::PreparePoolTransition(view, PoolStatement(pqshielded::RequirePool(view), 0, 101, 0, 1, 0, 1, 66), changes, reason));
        BOOST_REQUIRE(pqshielded::ApplyChanges(view, changes, undo));
        commitments.back().fill(66);
        witness = pqshielded::GetWitness(view, commitments.back(), nullifier);
        BOOST_REQUIRE(witness);
        CheckWitness(*witness, commitments.back());
        BOOST_REQUIRE(view.Flush());
    }
}
BOOST_AUTO_TEST_CASE(membership_witnesses_fail_closed_on_corruption_and_spends)
{
    CCoinsView base;
    CCoinsViewCache view(&base);
    pqshielded::RecordChanges changes;
    pqshielded::RecordUndo undo;
    pqshielded::Digest cm{}, nf{}; cm.fill(2); nf.fill(3);
    std::string reason;
    BOOST_CHECK(!pqshielded::GetWitness(view, cm, nf));
    BOOST_REQUIRE(pqshielded::PreparePoolTransition(view, PoolStatement({}, 0, 101, 0, 1, 0, 2), changes, reason));
    BOOST_REQUIRE(pqshielded::ApplyChanges(view, changes, undo));
    BOOST_REQUIRE(pqshielded::GetWitness(view, cm, nf));
    pqshielded::Bytes original;
    BOOST_REQUIRE(view.GetPQShieldedRecord(TreeKey(0, 1), original));
    auto noncanonical = original; std::fill_n(noncanonical.begin(), 8, 255);
    auto mismatch = original; mismatch[0] ^= 1;
    for (const auto& bad : {pqshielded::Bytes(39), pqshielded::Bytes(41), noncanonical, mismatch}) {
        view.SetPQShieldedRecord(TreeKey(0, 1), bad);
        BOOST_CHECK_THROW(pqshielded::GetWitness(view, cm, nf), std::ios_base::failure);
    }
    view.SetPQShieldedRecord(TreeKey(0, 1), nullopt);
    BOOST_CHECK_THROW(pqshielded::GetWitness(view, cm, nf), std::ios_base::failure);
    view.SetPQShieldedRecord(TreeKey(0, 1), original);
    pqshielded::Bytes leaf;
    BOOST_REQUIRE(view.GetPQShieldedRecord(TreeKey(0, 0), leaf));
    view.SetPQShieldedRecord(TreeKey(0, 0), original);
    BOOST_CHECK_THROW(pqshielded::GetWitness(view, cm, nf), std::ios_base::failure);
    view.SetPQShieldedRecord(TreeKey(0, 0), leaf);
    CDataStream nkey(SER_DISK, 0); nkey << uint8_t{'n'} << nf;
    const pqshielded::Bytes spent_key(nkey.begin(), nkey.end());
    view.SetPQShieldedRecord(spent_key, pqshielded::Bytes{1});
    BOOST_CHECK(!pqshielded::GetWitness(view, cm, nf));
    view.SetPQShieldedRecord(spent_key, nullopt);
    // Completed subtree records are append-only until exact undo restores them.
    view.SetPQShieldedRecord(TreeKey(0, 2), leaf);
    BOOST_CHECK_THROW(pqshielded::PreparePoolTransition(view, PoolStatement(pqshielded::RequirePool(view), 0, 101, 0, 1, 0, 1, 4), changes, reason), std::ios_base::failure);
    BOOST_CHECK(changes.empty());
}
BOOST_AUTO_TEST_CASE(completed_tree_nodes_keep_worst_case_block_undo_bounded)
{
    CCoinsView base;
    CCoinsViewCache view(&base);
    pqshielded::PoolState pool;
    pool.balance = 100;
    CDataStream frontier(SER_DISK, 0); frontier << uint32_t{0x7fffffff};
    for (uint64_t level = 0; level < 32; ++level) {
        pqshielded::Digest digest; digest.fill(level + 1); frontier << digest;
    }
    frontier >> pool.frontier;
    pool.anchors.clear();
    for (uint32_t i = 1; i < pqshielded::MAX_ANCHORS; ++i) {
        pqshielded::Digest root; root.fill(i);
        pool.anchors.push_back({root, i});
    }
    pool.anchors.push_back({pool.frontier.Root(), pool.frontier.Count()});
    CDataStream encoded(SER_DISK, 0); encoded << pool;
    view.SetPQShieldedRecord({'s'}, pqshielded::Bytes(encoded.begin(), encoded.end()));
    view.SetPQShieldedRecord({'i'}, pqshielded::Bytes{1});
    // Synthetic completed prefix permits high-bit path tests without billions of leaves.
    for (uint8_t level = 0; level < 31; ++level) {
        pqshielded::Digest branch; branch.fill(level + 1);
        CDataStream node(SER_DISK, 0); node << branch;
        view.SetPQShieldedRecord(TreeKey(level, (pool.frontier.Count() >> level) ^ 1), pqshielded::Bytes(node.begin(), node.end()));
    }
    pqshielded::RecordChanges changes;
    pqshielded::RecordUndo undo;
    std::string reason;
    BOOST_REQUIRE(pqshielded::PreparePoolTransition(view, PoolStatement(pool, 1, 0, 0, 1, 2, 2, 1000), changes, reason));
    BOOST_CHECK_EQUAL(std::count_if(changes.begin(), changes.end(), [](const auto& change) { return change.first[0] == 't'; }), 33);
    BOOST_REQUIRE(pqshielded::ApplyChanges(view, changes, undo));
    for (uint32_t offset = 0; offset < 2; ++offset) {
        pqshielded::Digest commitment{}, nullifier{}; commitment.fill(1002 + offset);
        const auto witness = pqshielded::GetWitness(view, commitment, nullifier);
        BOOST_REQUIRE(witness);
        BOOST_CHECK_EQUAL(witness->index, 0x7fffffffU + offset);
        BOOST_CHECK_EQUAL(witness->occupied, 0x80000001U);
        CheckWitness(*witness, commitment);
    }
    CDataStream serialized(SER_DISK, 0); serialized << undo;
    BOOST_CHECK_LE(serialized.size(), pqshielded::MAX_RECORD_VALUE);
    BOOST_REQUIRE(pqshielded::SaveBlockUndo(view, uint256S("f00"), undo));
    BOOST_REQUIRE(pqshielded::UndoBlock(view, uint256S("f00")));
    BOOST_CHECK(pqshielded::RequirePool(view).frontier.Root() == pool.frontier.Root());
}
BOOST_AUTO_TEST_CASE(owned_note_public_state_tracks_undo_and_rejects_corruption)
{
    CCoinsView base;
    CCoinsViewCache view(&base);
    const auto statement = PoolStatement({}, 0, 101, 0, 1, 0, 1);
    pqshielded::PublicStatement public_data;
    BOOST_REQUIRE(pqshielded::DecodePublicStatement(statement, public_data));
    const auto commitment = public_data.commitments[0];
    pqshielded::Digest nullifier; nullifier.fill(3);
    BOOST_CHECK(!pqshielded::LookupNote(view, commitment, nullifier).position);
    pqshielded::RecordChanges changes;
    pqshielded::RecordUndo deposit_undo;
    std::string reason;
    BOOST_REQUIRE(pqshielded::PreparePoolTransition(view, statement, changes, reason));
    BOOST_REQUIRE(pqshielded::ApplyChanges(view, changes, deposit_undo));
    auto state = pqshielded::LookupNote(view, commitment, nullifier);
    BOOST_REQUIRE(state.position);
    BOOST_CHECK_EQUAL(*state.position, 0U);
    BOOST_CHECK(!state.spent);
    CDataStream nkey(SER_DISK, 0), ckey(SER_DISK, 0);
    nkey << uint8_t{'n'} << nullifier;
    ckey << uint8_t{'c'} << commitment;
    const pqshielded::Bytes nk(nkey.begin(), nkey.end()), ck(ckey.begin(), ckey.end());
    pqshielded::RecordUndo spend_undo;
    BOOST_REQUIRE(pqshielded::ApplyChanges(view, {{nk, pqshielded::Bytes{1}}}, spend_undo));
    BOOST_CHECK(pqshielded::LookupNote(view, commitment, nullifier).spent);
    BOOST_REQUIRE(pqshielded::RestoreChanges(view, spend_undo));
    BOOST_CHECK(!pqshielded::LookupNote(view, commitment, nullifier).spent);
    view.SetPQShieldedRecord(nk, pqshielded::Bytes{2});
    BOOST_CHECK_THROW(pqshielded::LookupNote(view, commitment, nullifier), std::ios_base::failure);
    view.SetPQShieldedRecord(nk, nullopt);
    for (const auto& bad : {pqshielded::Bytes{0,0,0}, pqshielded::Bytes{1,0,0,0}, pqshielded::Bytes{0,0,0,0,0}}) {
        view.SetPQShieldedRecord(ck, bad);
        BOOST_CHECK_THROW(pqshielded::LookupNote(view, commitment, nullifier), std::ios_base::failure);
    }
    view.SetPQShieldedRecord(ck, pqshielded::Bytes{0,0,0,0});
    BOOST_REQUIRE(pqshielded::RestoreChanges(view, deposit_undo));
    state = pqshielded::LookupNote(view, commitment, nullifier);
    BOOST_CHECK(!state.position);
    BOOST_CHECK(!state.spent);
    view.SetPQShieldedRecord(nk, pqshielded::Bytes{1});
    BOOST_CHECK_THROW(pqshielded::LookupNote(view, commitment, nullifier), std::ios_base::failure);
}
BOOST_AUTO_TEST_CASE(testnet_parent_mtp_activation_and_mainnet_disabled)
{
    constexpr int height = 100000;
    for (const auto& network : {CBaseChainParams::MAIN, CBaseChainParams::TESTNET}) {
        const auto params = CreateChainParams(network);
        const int64_t start = network == CBaseChainParams::MAIN ? 1799452800 : 1797638400;
        CBlockIndex history[12];
        for (int i = 0; i < 12; ++i) {
            history[i].pprev = i ? &history[i - 1] : nullptr;
            history[i].nHeight = height - 12 + i;
            history[i].nTime = start - 6 + i;
        }
        const auto before = ParentMedianTime(&history[10]);
        const auto at = ParentMedianTime(&history[11]);
        BOOST_REQUIRE_EQUAL(before, start - 1);
        BOOST_REQUIRE_EQUAL(at, start);
        BOOST_CHECK(!pqshielded::Active(*params, height, before));
        const bool testnet = params->IsTestnet();
        BOOST_CHECK_EQUAL(pqshielded::Active(*params, height, at), testnet);
        BOOST_CHECK_EQUAL(pqshielded::Active(*params, height, INT64_MAX), testnet);
        auto tx = Transaction(1, pq::KeyID{});
        pqshielded::Payload payload;
        payload.statement = Statement(1, 0, 0, 1, 1, 1);
        payload.proof = {1};
        tx.extraPayload = pqshielded::EncodePayload(payload);
        std::string reason;
        BOOST_CHECK(!pq::CheckContext(CTransaction(tx), *params, height, reason, before));
        BOOST_CHECK_EQUAL(reason, "bad-shielded-experiment-not-active");
        BOOST_REQUIRE_EQUAL(pq::CheckContext(CTransaction(tx), *params, height, reason, at), testnet);
        CCoinsViewDB database(1 << 20, true);
        CCoinsViewCache view(&database);
        pqshielded::RecordUndo init, next;
        BOOST_REQUIRE(pqshielded::BeginBlock(view, *params, height - 1, init, before, before - 1));
        BOOST_CHECK_THROW(pqshielded::RequirePool(view), std::ios_base::failure);
        BOOST_REQUIRE(pqshielded::BeginBlock(view, *params, height, init, at, before));
        BOOST_REQUIRE(pqshielded::BeginBlock(view, *params, height + 1, next, at + 1, at));
        if (testnet) {
            BOOST_CHECK_EQUAL(pqshielded::RequirePool(view).frontier.Count(), 0U);
            BOOST_REQUIRE(pqshielded::RestoreChanges(view, init));
            BOOST_CHECK_THROW(pqshielded::RequirePool(view), std::ios_base::failure);
            BOOST_REQUIRE(pqshielded::BeginBlock(view, *params, height, next, at, before));
            BOOST_CHECK_EQUAL(pqshielded::RequirePool(view).frontier.Count(), 0U);
            continue;
        }
        BOOST_CHECK_THROW(pqshielded::RequirePool(view), std::ios_base::failure);
    }
}

BOOST_AUTO_TEST_CASE(local_activation_structure_and_fee_accounting)
{
    std::string reason;
    BOOST_CHECK(!pqshielded::Active(Params(), 199));
    BOOST_CHECK(pqshielded::Active(Params(), 200));
    for (const auto& network : {CBaseChainParams::MAIN, CBaseChainParams::TESTNET}) {
        auto params = CreateChainParams(network);
        BOOST_CHECK(!pqshielded::Active(*params, 200));
    }
    for (uint8_t action : {0, 1, 2}) {
        auto tx = Transaction(action, pq::KeyID{});
        pqshielded::Payload payload;
        payload.authorizations.resize(tx.vin.size());
        payload.statement = Statement(action, action == 0 ? 101 : 0,
                                      action == 2 ? 89 : 0, 1, action == 0 ? 0 : 1,
                                      action == 2 ? 0 : 1);
        payload.proof = {1};
        tx.extraPayload = pqshielded::EncodePayload(payload);
        const CTransaction transaction(tx);
        BOOST_REQUIRE(pq::CheckStructure(transaction, Params(), reason));
        BOOST_CHECK(!pq::CheckContext(transaction, Params(), 199, reason));
        BOOST_REQUIRE(pq::CheckContext(transaction, Params(), 200, reason));
        CValidationState state;
        BOOST_CHECK(CheckTransaction(transaction, state, true));
        CCoinsViewDB database(1 << 20, true);
        CCoinsViewCache view(&database);
        if (action == 0) view.AddCoin(tx.vin[0].prevout, Coin(CTxOut(121, pq::GetScript(pq::KeyID{})), 1, false, false), false);
        BOOST_CHECK_EQUAL(view.GetValueIn(transaction) - transaction.GetValueOut(), 1);
        BOOST_CHECK(!transaction.IsShieldedTx()); // Sapling callers must not dereference absent data.
        for (const auto& network : {CBaseChainParams::MAIN, CBaseChainParams::TESTNET}) {
            auto params = CreateChainParams(network);
            BOOST_CHECK(pq::CheckStructure(transaction, *params, reason));
            BOOST_CHECK(!pq::CheckContext(transaction, *params, 100000, reason, pqshielded::TESTNET_MTP - 1));
            BOOST_CHECK_EQUAL(pq::CheckContext(transaction, *params, 100000, reason, pqshielded::TESTNET_MTP), params->IsTestnet());
            BOOST_CHECK(!pq::CheckContext(transaction, *params, 200, reason));
        }
        auto large = tx;
        payload.proof.resize(500000);
        large.extraPayload = pqshielded::EncodePayload(payload);
        CValidationState large_state;
        BOOST_CHECK(CheckTransaction(CTransaction(large), large_state, true));
        CBlockIndex parent;
        parent.nHeight = 199;
        CValidationState special_state;
        BOOST_CHECK(CheckSpecialTx(CTransaction(large), &parent, &view, special_state));
    }
}
BOOST_AUTO_TEST_CASE(activation_initialization_journal_and_missing_state)
{
    CCoinsViewDB database(1 << 20, true);
    CCoinsViewCache view(&database);
    view.SetBestBlock(uint256S("01"));
    pqshielded::RecordUndo undo;
    BOOST_CHECK_THROW(pqshielded::RequirePool(view), std::ios_base::failure);
    BOOST_REQUIRE(pqshielded::BeginBlock(view, Params(), 199, undo));
    BOOST_CHECK(undo.entries.empty());
    BOOST_REQUIRE(pqshielded::BeginBlock(view, Params(), 200, undo));
    BOOST_CHECK_EQUAL(undo.entries.size(), 2);
    BOOST_REQUIRE(pqshielded::RequirePool(view).Valid());
    const auto hash = uint256S("02");
    BOOST_REQUIRE(pqshielded::SaveBlockUndo(view, hash, undo));
    BOOST_REQUIRE(view.Flush());
    pqshielded::RecordUndo next;
    BOOST_REQUIRE(pqshielded::BeginBlock(view, Params(), 201, next));
    BOOST_CHECK(next.entries.empty());
    BOOST_REQUIRE(pqshielded::UndoBlock(view, hash));
    BOOST_CHECK_THROW(pqshielded::RequirePool(view), std::ios_base::failure);
    BOOST_CHECK(!pqshielded::UndoBlock(view, hash));
    BOOST_CHECK_THROW(pqshielded::BeginBlock(view, Params(), 201, next), std::ios_base::failure);
}
BOOST_AUTO_TEST_CASE(block_proof_count_budget)
{
    CMutableTransaction coinbase;
    coinbase.vin.emplace_back();
    coinbase.vin[0].scriptSig = CScript() << OP_1 << OP_1;
    coinbase.vout.emplace_back(COIN, CScript() << OP_TRUE);
    auto tx = Transaction(1, pq::KeyID{});
    pqshielded::Payload payload;
    payload.statement = Statement(1, 0, 0, 1, 1, 1);
    payload.proof = {1};
    tx.extraPayload = pqshielded::EncodePayload(payload);
    CBlock block;
    block.vtx = {MakeTransactionRef(coinbase), MakeTransactionRef(tx)};
    LOCK(cs_main);
    CValidationState one;
    BOOST_CHECK(CheckBlock(block, one, false, false, false));
    tx.nLockTime = 1;
    block.vtx.push_back(MakeTransactionRef(tx));
    CValidationState two;
    BOOST_CHECK(!CheckBlock(block, two, false, false, false));
    BOOST_CHECK_EQUAL(two.GetRejectReason(), "bad-blk-shielded-experiment-count");
}
BOOST_FIXTURE_TEST_CASE(shielded_replacement_is_a_nonmutating_quote, RegTestingSetup)
{
    CCoinsViewDB database(1 << 20, true);
    CCoinsViewCache view(&database);
    view.SetBestBlock(uint256S("01"));
    pqshielded::RecordChanges changes;
    pqshielded::RecordUndo undo;
    std::string reason;
    BOOST_REQUIRE(pqshielded::PreparePoolTransition(view,
        PoolStatement(pqshielded::LoadPool(view), 0, 10 * COIN, 0, 1, 0, 1), changes, reason));
    BOOST_REQUIRE(pqshielded::ApplyChanges(view, changes, undo));
    const auto funded = pqshielded::LoadPool(view);
    const auto make = [&](CAmount fee, uint64_t digest) {
        auto tx = Transaction(1, pq::KeyID{});
        pqshielded::Payload payload;
        payload.statement = PoolStatement(funded, 1, 0, 0, fee, 1, 1, digest);
        payload.proof = {1};
        tx.extraPayload = pqshielded::EncodePayload(payload);
        return CTransaction(tx);
    };
    CTxMemPool pool(CFeeRate(0));
    TestMemPoolEntryHelper entry;
    const auto first = make(1, 100);
    pool.addUnchecked(first.GetHash(), entry.Fee(1).FromTx(first));
    CTransactionRef victim;
    BOOST_REQUIRE(pool.CheckPQShielded(make(COIN, 100), view, 201, reason, &victim));
    BOOST_REQUIRE(victim);
    BOOST_CHECK(victim->GetHash() == first.GetHash());
    BOOST_CHECK(pool.exists(first.GetHash()));
    BOOST_CHECK(!pool.CheckPQShielded(make(2, 100), view, 201, reason, &victim));
    BOOST_CHECK(!victim);
    for (unsigned i = 1; i < 8; ++i) {
        const auto tx = make(2, 100 + 2 * i);
        pool.addUnchecked(tx.GetHash(), entry.Fee(2).FromTx(tx));
    }
    BOOST_CHECK(!pool.CheckPQShielded(make(2, 300), view, 201, reason, &victim));
    BOOST_CHECK_EQUAL(reason, "shielded-experiment-mempool-full");
    BOOST_REQUIRE(pool.CheckPQShielded(make(COIN, 300), view, 201, reason, &victim));
    BOOST_REQUIRE(victim);
    BOOST_CHECK(victim->GetHash() == first.GetHash());
    BOOST_CHECK_EQUAL(pool.size(), 8U);
}

BOOST_FIXTURE_TEST_CASE(shielded_parent_outputs_are_rejected_before_confirmation, RegTestingSetup)
{
    mldsa44::Key key;
    BOOST_REQUIRE(key.Generate());
    const auto id = pq::GetID(key.GetPublicKey(), Params().NetworkIDString());
    BOOST_REQUIRE(id);
    const CScript script = pq::GetScript(*id);

    CMutableTransaction parentM;
    parentM.nVersion = 3;
    parentM.nType = CTransaction::PQ;
    parentM.sapData = nullopt;
    parentM.vin.emplace_back(GetRandHash(), 0);
    parentM.vout.emplace_back(100 * COIN, script);
    parentM.extraPayload = std::vector<unsigned char>{1, pqshielded::MODE};
    const CTransactionRef parent = MakeTransactionRef(parentM);
    BOOST_REQUIRE(pqshielded::IsExperiment(*parent));

    CMutableTransaction childM;
    childM.nVersion = 3;
    childM.nType = CTransaction::PQ;
    childM.sapData = nullopt;
    childM.vin.emplace_back(parent->GetHash(), 0);
    childM.vout.emplace_back(99 * COIN, script);
    pq::Payload payload;
    payload.mode = pq::TRANSFER;
    payload.authorizations.resize(1);
    payload.authorizations[0].public_key = key.GetPublicKey();
    payload.authorizations[0].signature.fill(0);
    childM.extraPayload = pq::EncodePayload(payload);
    const std::vector<CTxOut> prevouts{parent->vout[0]};
    const auto context = pq::SignatureContext(Params().NetworkIDString());
    BOOST_REQUIRE(context);
    const auto message = pq::SignatureMessage(childM, prevouts, payload,
                                              Params().GetConsensus().hashGenesisBlock, 0);
    std::vector<unsigned char> signature;
    BOOST_REQUIRE(!message.empty());
    BOOST_REQUIRE(key.Sign(message, *context, signature));
    BOOST_REQUIRE_EQUAL(signature.size(), payload.authorizations[0].signature.size());
    std::copy(signature.begin(), signature.end(), payload.authorizations[0].signature.begin());
    childM.extraPayload = pq::EncodePayload(payload);

    TestMemPoolEntryHelper entry;
    mempool.clear();
    BOOST_REQUIRE(mempool.addUnchecked(parent->GetHash(), entry.FromTx(*parent)));
    CValidationState state;
    {
        LOCK(cs_main);
        BOOST_CHECK(!AcceptToMemoryPool(mempool, state, MakeTransactionRef(childM), false, nullptr, true));
    }
    BOOST_CHECK_EQUAL(state.GetRejectReason(), "unconfirmed-shielded-output");
    BOOST_CHECK(!mempool.exists(childM.GetHash()));
    mempool.clear();
}

BOOST_FIXTURE_TEST_CASE(shielded_replacement_capacity_requires_extra_input_room, RegTestingSetup)
{
    CCoinsViewDB database(1 << 20, true);
    CCoinsViewCache view(&database);
    view.SetBestBlock(uint256S("01"));
    pqshielded::RecordChanges changes;
    pqshielded::RecordUndo undo;
    std::string reason;
    BOOST_REQUIRE(pqshielded::PreparePoolTransition(view,
        PoolStatement(pqshielded::LoadPool(view), 0, 10 * COIN, 0, 1, 0, 1), changes, reason));
    BOOST_REQUIRE(pqshielded::ApplyChanges(view, changes, undo));
    const auto funded = pqshielded::LoadPool(view);
    const auto make = [&](CAmount fee, uint64_t digest, bool twoInputs = false) {
        auto tx = Transaction(1, pq::KeyID{});
        if (twoInputs) tx.vin.emplace_back(GetRandHash(), 0);
        pqshielded::Payload payload;
        payload.statement = PoolStatement(funded, 1, 0, 0, fee, twoInputs ? 2 : 1, 1, digest);
        payload.proof = {1};
        tx.extraPayload = pqshielded::EncodePayload(payload);
        return CTransaction(tx);
    };
    CTxMemPool pool(CFeeRate(0));
    TestMemPoolEntryHelper entry;
    const CTransaction victim = make(1, 100);
    pool.addUnchecked(victim.GetHash(), entry.Fee(1).FromTx(victim));
    const CTransaction replacement = make(1000, 300);
    const CTxMemPoolEntry replacementEntry = entry.Fee(1000).FromTx(replacement);
    const CTxMemPoolEntry victimEntry = entry.Fee(1).FromTx(victim);
    const size_t after = pool.DynamicMemoryUsage() - victimEntry.DynamicMemoryUsage() +
                         replacementEntry.DynamicMemoryUsage();
    BOOST_CHECK(pool.ReplacementFits(MakeTransactionRef(victim), replacementEntry, after));
    BOOST_CHECK(!pool.ReplacementFits(MakeTransactionRef(victim), replacementEntry, after - 1));
    const CTransaction twoInputReplacement = make(1000, 300, true);
    const CTxMemPoolEntry twoInputEntry = entry.Fee(1000).FromTx(twoInputReplacement);
    const size_t twoInputAfter = pool.DynamicMemoryUsage() - victimEntry.DynamicMemoryUsage() +
                                 twoInputEntry.DynamicMemoryUsage();
    BOOST_CHECK(!pool.ReplacementFits(MakeTransactionRef(victim), twoInputEntry, twoInputAfter));
    BOOST_CHECK(pool.ReplacementFits(MakeTransactionRef(victim), twoInputEntry, twoInputAfter + 128));
}

#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
BOOST_FIXTURE_TEST_CASE(shielded_full_queue_tie_evicts_larger_transaction, RegTestingSetup)
{
    CCoinsViewDB database(1 << 20, true);
    CCoinsViewCache view(&database);
    view.SetBestBlock(uint256S("01"));
    pqshielded::RecordChanges changes;
    pqshielded::RecordUndo undo;
    std::string reason;
    BOOST_REQUIRE(pqshielded::PreparePoolTransition(view,
        PoolStatement(pqshielded::LoadPool(view), 0, 10 * COIN, 0, 1, 0, 1), changes, reason));
    BOOST_REQUIRE(pqshielded::ApplyChanges(view, changes, undo));
    const auto funded = pqshielded::LoadPool(view);
    const auto make = [&](CAmount fee, uint64_t digest, size_t proofSize) {
        auto tx = Transaction(1, pq::KeyID{});
        pqshielded::Payload payload;
        payload.statement = PoolStatement(funded, 1, 0, 0, fee, 1, 1, digest);
        payload.proof.assign(proofSize, 1);
        tx.extraPayload = pqshielded::EncodePayload(payload);
        return CTransaction(tx);
    };
    const CTransaction smaller = make(10, 100, 1);
    const CTransaction larger = make(10, 200, 1000);
    BOOST_REQUIRE_GT(larger.GetTotalSize(), smaller.GetTotalSize());
    CTxMemPool pool(CFeeRate(0));
    TestMemPoolEntryHelper entry;
    pool.addUnchecked(smaller.GetHash(), entry.Fee(10).FromTx(smaller));
    pool.addUnchecked(larger.GetHash(), entry.Fee(10).FromTx(larger));
    for (uint64_t i = 0; i < 6; ++i) {
        const CTransaction other = make(20, 300 + 2 * i, 1);
        pool.addUnchecked(other.GetHash(), entry.Fee(20).FromTx(other));
    }
    BOOST_REQUIRE_EQUAL(pool.GetPQShieldedPending().size(), 8U);
    const CTransaction replacement = make(COIN, 500, 1);
    CTransactionRef victim;
    BOOST_REQUIRE_MESSAGE(pool.CheckPQShielded(replacement, view, 201, reason, &victim), reason);
    BOOST_REQUIRE(victim);
    BOOST_CHECK(victim->GetHash() == larger.GetHash());
}

BOOST_FIXTURE_TEST_CASE(reorg_evicts_descendants_of_shielded_parent, RegTestingSetup)
{
    CCoinsViewDB database(1 << 20, true);
    CCoinsViewCache view(&database);
    view.SetBestBlock(uint256S("01"));
    pqshielded::RecordChanges changes;
    pqshielded::RecordUndo undo;
    std::string reason;
    BOOST_REQUIRE(pqshielded::PreparePoolTransition(view,
        PoolStatement(pqshielded::LoadPool(view), 0, 10 * COIN, 0, 1, 0, 1), changes, reason));
    BOOST_REQUIRE(pqshielded::ApplyChanges(view, changes, undo));
    const auto funded = pqshielded::LoadPool(view);
    auto parentM = Transaction(1, pq::KeyID{});
    pqshielded::Payload shieldedPayload;
    shieldedPayload.statement = PoolStatement(funded, 1, 0, 0, 1, 1, 1, 100);
    shieldedPayload.proof = {1};
    parentM.extraPayload = pqshielded::EncodePayload(shieldedPayload);
    const CTransaction parent(parentM);
    BOOST_REQUIRE(pqshielded::IsExperiment(parent));

    CMutableTransaction childM;
    childM.nVersion = 3;
    childM.nType = CTransaction::PQ;
    childM.sapData = nullopt;
    childM.vin.emplace_back(COutPoint(parent.GetHash(), 0));
    childM.vout.emplace_back(89, pq::GetScript(pq::KeyID{}));
    pq::Payload childPayload;
    childPayload.mode = pq::TRANSFER;
    childPayload.authorizations.resize(1);
    childM.extraPayload = pq::EncodePayload(childPayload);
    const CTransaction child(childM);

    CTxMemPool pool(CFeeRate(0));
    TestMemPoolEntryHelper entry;
    BOOST_REQUIRE(pool.addUnchecked(child.GetHash(), entry.FromTx(child)));
    BOOST_REQUIRE(pool.addUnchecked(parent.GetHash(), entry.FromTx(parent)));
    BOOST_CHECK_EQUAL(pool.GetEntry(parent.GetHash())->GetCountWithDescendants(), 1U);
    pool.UpdateTransactionsFromBlock({parent.GetHash()});
    BOOST_REQUIRE_EQUAL(pool.GetEntry(parent.GetHash())->GetCountWithDescendants(), 2U);

    LOCK(cs_main);
    pool.removeForReorg(&view, 201, 0);
    BOOST_CHECK(pool.exists(parent.GetHash()));
    BOOST_CHECK(!pool.exists(child.GetHash()));
    BOOST_CHECK_EQUAL(pool.GetEntry(parent.GetHash())->GetCountWithDescendants(), 1U);
}

BOOST_FIXTURE_TEST_CASE(shielded_replacement_restore_skips_expired_victim, RegTestingSetup)
{
    CCoinsViewDB database(1 << 20, true);
    CCoinsViewCache view(&database);
    view.SetBestBlock(uint256S("01"));
    pqshielded::RecordChanges changes;
    pqshielded::RecordUndo undo;
    std::string reason;
    BOOST_REQUIRE(pqshielded::PreparePoolTransition(view,
        PoolStatement(pqshielded::LoadPool(view), 0, 10 * COIN, 0, 1, 0, 1), changes, reason));
    BOOST_REQUIRE(pqshielded::ApplyChanges(view, changes, undo));
    const auto funded = pqshielded::LoadPool(view);
    auto tx = Transaction(1, pq::KeyID{});
    pqshielded::Payload payload;
    payload.statement = PoolStatement(funded, 1, 0, 0, 1, 1, 1, 100);
    payload.proof = {1};
    tx.extraPayload = pqshielded::EncodePayload(payload);
    const CTransaction victim(tx);
    TestMemPoolEntryHelper entry;
    entry.Time(100).Fee(1);
    const CTxMemPoolEntry previousEntry = entry.FromTx(victim);
    CTxMemPool pool(CFeeRate(0));
    BOOST_REQUIRE(pool.addUnchecked(victim.GetHash(), previousEntry));
    pool.removeRecursive(victim, MemPoolRemovalReason::REPLACED);
    BOOST_CHECK(!pool.exists(victim.GetHash()));
    BOOST_CHECK(!RestoreReplacedTransaction(pool, MakeTransactionRef(victim), previousEntry, 101));
    BOOST_CHECK(!pool.exists(victim.GetHash()));
    const auto restored = RestoreReplacedTransaction(pool, MakeTransactionRef(victim), previousEntry, 100);
    BOOST_REQUIRE(restored);
    BOOST_CHECK(restored->GetHash() == victim.GetHash());
    BOOST_CHECK(pool.exists(victim.GetHash()));
    pool.removeRecursive(victim, MemPoolRemovalReason::EXPIRY);
}
#endif

BOOST_FIXTURE_TEST_CASE(mempool_budget_cleanup_and_state_conflicts, RegTestingSetup)
{
    CCoinsViewDB database(1 << 20, true);
    CCoinsViewCache view(&database);
    view.SetBestBlock(uint256S("01"));
    pqshielded::RecordChanges changes;
    pqshielded::RecordUndo undo;
    std::string reason;
    auto initial = pqshielded::LoadPool(view);
    BOOST_REQUIRE(pqshielded::PreparePoolTransition(view, PoolStatement(initial, 0, 101, 0, 1, 0, 1), changes, reason));
    BOOST_REQUIRE(pqshielded::ApplyChanges(view, changes, undo));
    const auto funded = pqshielded::LoadPool(view);
    auto tx = Transaction(1, pq::KeyID{});
    pqshielded::Payload payload;
    payload.statement = PoolStatement(funded, 1, 0, 0, 1, 1, 1, 100);
    payload.proof = {1}; // Unchecked insertion tests pool policy, not the proof.
    tx.extraPayload = pqshielded::EncodePayload(payload);
    CTxMemPool pool(CFeeRate(0));
    const CTransaction first(tx);
    auto second = tx; second.nLockTime = 1;
    BOOST_REQUIRE(pool.CheckPQShielded(first, view, 201, reason));
    TestMemPoolEntryHelper entry;
    pool.addUnchecked(first.GetHash(), entry.Fee(1).FromTx(first));
    BOOST_CHECK(!pool.CheckPQShielded(CTransaction(second), view, 201, reason));
    BOOST_CHECK_EQUAL(reason, "shielded-experiment-mempool-conflict");
    auto independent = tx;
    auto independentPayload = payload;
    independentPayload.statement = PoolStatement(funded, 1, 0, 0, 1, 1, 1, 200);
    independent.extraPayload = pqshielded::EncodePayload(independentPayload);
    BOOST_REQUIRE(pool.CheckPQShielded(CTransaction(independent), view, 201, reason));
    pool.addUnchecked(independent.GetHash(), entry.FromTx(CTransaction(independent)));
    BOOST_CHECK_EQUAL(pool.GetPQShieldedPending().size(), 2U);
    pool.removeRecursive(CTransaction(independent));
    pool.removeRecursive(first);
    BOOST_REQUIRE(pool.CheckPQShielded(CTransaction(second), view, 201, reason));
    pool.addUnchecked(first.GetHash(), entry.FromTx(first));
    pool.clear();
    BOOST_REQUIRE(pool.CheckPQShielded(first, view, 201, reason));
    pool.addUnchecked(first.GetHash(), entry.FromTx(first));
    BOOST_REQUIRE(pqshielded::PreparePoolTransition(view, payload.statement, changes, reason));
    BOOST_REQUIRE(pqshielded::ApplyChanges(view, changes, undo));
    LOCK(cs_main);
    pool.removeForReorg(&view, 201, 0);
    BOOST_CHECK(!pool.exists(first.GetHash()));
    BOOST_CHECK(!pool.CheckPQShielded(first, view, 201, reason));
    BOOST_CHECK_EQUAL(reason, "bad-shielded-spent-nullifier");
}
BOOST_AUTO_TEST_CASE(frontier_matches_rust_tree_and_bounds)
{
    using pqshielded::Digest;
    const std::array<Digest, 5> roots{{
        {{12180223035489165720ULL, 9011227930571491896ULL, 18301291577598823491ULL, 5091150908970000913ULL, 7613680242825004172ULL}},
        {{14959988785511493378ULL, 10996261884932988232ULL, 12604563184551634623ULL, 2557561036641073846ULL, 15068152981230195471ULL}},
        {{9202434782239211461ULL, 5403106212478327873ULL, 2035523999132048670ULL, 5706154152326779672ULL, 2859761207122423594ULL}},
        {{3852029514205700344ULL, 1461313067161333509ULL, 6813186892866287650ULL, 8162534928699866082ULL, 14223372433710587585ULL}},
        {{11894805486860569919ULL, 1209265780674176052ULL, 7174382491097231292ULL, 3391441328858513622ULL, 5383713136567842615ULL}}
    }};
    pqshielded::Frontier tree;
    BOOST_CHECK(tree.Root() == roots[0]);
    for (uint64_t i = 1; i < roots.size(); ++i) {
        Digest commitment; commitment.fill(i);
        BOOST_REQUIRE(tree.Append(commitment));
        BOOST_CHECK_EQUAL(tree.Count(), i);
        BOOST_CHECK(tree.Root() == roots[i]);
    }
    CDataStream encoded(SER_DISK, 0); encoded << tree;
    BOOST_CHECK_EQUAL(encoded.size(), 4 + 32 * 40);
    const pqshielded::Bytes original(encoded.begin(), encoded.end());
    pqshielded::Frontier reopened;
    encoded >> reopened;
    BOOST_CHECK(reopened.Root() == tree.Root());
    Digest invalid{}; invalid[4] = UINT64_C(0xffffffff00000001);
    BOOST_CHECK(!tree.Append(invalid));
    BOOST_CHECK(tree.Root() == roots.back());
    auto full = original; std::fill_n(full.begin(), 4, 255);
    CDataStream full_stream(full, SER_DISK, 0); full_stream >> reopened;
    BOOST_CHECK_EQUAL(reopened.Count(), UINT32_MAX);
    BOOST_CHECK(!reopened.Append(Digest{}));
    auto malformed = original; std::fill_n(malformed.begin() + 4, 8, 255);
    CDataStream malformed_stream(malformed, SER_DISK, 0);
    BOOST_CHECK_THROW(malformed_stream >> reopened, std::ios_base::failure);
}
BOOST_AUTO_TEST_CASE(record_changes_reject_invalid_or_unsupported_storage)
{
    CCoinsView unsupported;
    CCoinsViewCache view(&unsupported);
    pqshielded::RecordUndo undo;
    BOOST_CHECK(!pqshielded::ApplyChanges(view, {{pqshielded::Bytes(65), pqshielded::Bytes{2}}}, undo));
    BOOST_CHECK(!pqshielded::ApplyChanges(view, {{{1}, pqshielded::Bytes(pqshielded::MAX_RECORD_VALUE + 1)}}, undo));
    BOOST_CHECK(undo.entries.empty());
    view.SetPQShieldedRecord({1}, pqshielded::Bytes{2});
    BOOST_CHECK(!view.Flush());
}
BOOST_AUTO_TEST_CASE(record_changes_apply_and_restore)
{
    SetDataDir("pqshielded-records");
    ClearDatadirCache();
    CCoinsViewDB database(1 << 20, true);
    CCoinsViewCache view(&database);
    view.SetBestBlock(uint256S("01"));
    SaplingMerkleTree sapling;
    sapling.append(uint256S("03"));
    view.PushAnchor(sapling);
    const auto original_anchor = sapling.root();
    pqshielded::RecordUndo undo;
    BOOST_REQUIRE(pqshielded::ApplyChanges(view, {{{1}, pqshielded::Bytes{2}}}, undo));
    BOOST_REQUIRE_EQUAL(undo.entries.size(), 1);
    BOOST_CHECK(view.GetBestAnchor() == original_anchor);
    BOOST_REQUIRE(view.Flush());
    BOOST_CHECK(database.GetBestAnchor() == original_anchor);
    BOOST_REQUIRE(pqshielded::RestoreChanges(view, undo));
    BOOST_CHECK(view.GetBestAnchor() == original_anchor);
}
BOOST_AUTO_TEST_CASE(record_storage_restart_atomic_marker_and_discarded_child)
{
    SetDataDir("pqshielded-disk-records");
    ClearDatadirCache();
    const COutPoint outpoint(uint256S("02"), 0);
    const auto tip = uint256S("01");
    const pqshielded::Bytes key{1}, value{2};
    pqshielded::RecordUndo undo;
    {
        CCoinsViewDB database(1 << 20);
        CCoinsViewCache view(&database);
        view.SetBestBlock(tip);
        view.AddCoin(outpoint, Coin(CTxOut(100, CScript() << OP_TRUE), 1, false, false), false);
        const auto before = view.DynamicMemoryUsage();
        {
            CCoinsViewCache discarded(&view);
            discarded.SetPQShieldedRecord({9}, value);
            BOOST_CHECK(discarded.DynamicMemoryUsage() > 0);
        }
        pqshielded::Bytes read{255};
        BOOST_CHECK(!view.GetPQShieldedRecord({9}, read));
        BOOST_CHECK(read.empty());
        BOOST_REQUIRE(pqshielded::ApplyChanges(view, {{key, value}}, undo));
        BOOST_CHECK(view.DynamicMemoryUsage() > before);
        BOOST_REQUIRE(view.GetPQShieldedRecord(key, read));
        BOOST_CHECK(read == value);
        BOOST_CHECK(!database.GetPQShieldedRecord(key, read));
        BOOST_CHECK(database.GetBestBlock().IsNull());
        BOOST_REQUIRE(view.Flush());
        BOOST_CHECK(database.GetBestBlock() == tip);
        BOOST_CHECK(database.GetHeadBlocks().empty());
        BOOST_REQUIRE(database.GetPQShieldedRecord(key, read));
        BOOST_CHECK(read == value);
        Coin coin;
        BOOST_REQUIRE(database.GetCoin(outpoint, coin));
        BOOST_CHECK_EQUAL(coin.out.nValue, 100);
        BOOST_REQUIRE(database.Sync());
    }
    {
        CCoinsViewDB database(1 << 20);
        BOOST_CHECK(database.GetBestBlock() == tip);
        BOOST_CHECK(database.GetHeadBlocks().empty());
        Coin coin;
        BOOST_REQUIRE(database.GetCoin(outpoint, coin));
        pqshielded::Bytes read;
        BOOST_REQUIRE(database.GetPQShieldedRecord(key, read));
        BOOST_CHECK(read == value);
        CCoinsViewCache view(&database);
        BOOST_REQUIRE(pqshielded::RestoreChanges(view, undo));
        view.SpendCoin(outpoint);
        view.SetBestBlock(uint256S("03"));
        BOOST_REQUIRE(view.Flush());
        BOOST_CHECK(!database.GetPQShieldedRecord(key, read));
        BOOST_CHECK(read.empty());
        BOOST_CHECK(!database.HaveCoin(outpoint));
        BOOST_CHECK(database.GetBestBlock() == uint256S("03"));
    }
    {
        CCoinsViewDB database(1 << 20);
        pqshielded::Bytes read;
        BOOST_CHECK(!database.GetPQShieldedRecord(key, read));
        BOOST_CHECK(!database.HaveCoin(outpoint));
        BOOST_CHECK(database.GetBestBlock() == uint256S("03"));
    }
}
BOOST_AUTO_TEST_CASE(record_undo_preserves_first_value_and_requires_matching_poststate)
{
    using pqshielded::Bytes;
    SetDataDir("pqshielded-undo"); ClearDatadirCache();
    CCoinsViewDB database(1 << 20, true);
    CCoinsViewCache view(&database);
    view.SetBestBlock(uint256S("01"));
    pqshielded::RecordUndo first, second;
    BOOST_REQUIRE(pqshielded::ApplyChanges(view, {{{1}, Bytes{2}}}, first));
    BOOST_REQUIRE(pqshielded::ApplyChanges(view, {{{1}, Bytes{3}}, {{2}, Bytes{}}, {{3}, Bytes{5}}}, second));
    BOOST_REQUIRE(pqshielded::ApplyChanges(view, {{{1}, Bytes{4}}, {{3}, nullopt}}, second));
    BOOST_REQUIRE_EQUAL(second.entries.size(), 3);
    BOOST_CHECK(second.entries[0].before == Optional<Bytes>(Bytes{2}));
    BOOST_CHECK(second.entries[0].after == Optional<Bytes>(Bytes{4}));
    BOOST_CHECK(!second.entries[2].before);
    BOOST_CHECK(!second.entries[2].after);
    CDataStream encoded(SER_DISK, 0); encoded << second;
    const Bytes serialized(encoded.begin(), encoded.end());
    pqshielded::RecordUndo restored; encoded >> restored;
    BOOST_CHECK(encoded.empty());
    CDataStream roundtrip(SER_DISK, 0); roundtrip << restored;
    BOOST_CHECK(Bytes(roundtrip.begin(), roundtrip.end()) == serialized);
    BOOST_CHECK(!pqshielded::RestoreChanges(view, first));
    Bytes read;
    BOOST_REQUIRE(view.GetPQShieldedRecord({1}, read)); BOOST_CHECK(read == Bytes{4});
    view.SetPQShieldedRecord({2}, Bytes{255});
    BOOST_CHECK(!pqshielded::RestoreChanges(view, restored));
    BOOST_REQUIRE(view.GetPQShieldedRecord({1}, read)); BOOST_CHECK(read == Bytes{4});
    BOOST_CHECK(!pqshielded::ApplyChanges(view, {{{1}, Bytes{6}}}, second));
    view.SetPQShieldedRecord({2}, Bytes{});
    BOOST_REQUIRE(pqshielded::RestoreChanges(view, restored));
    BOOST_REQUIRE(view.GetPQShieldedRecord({1}, read)); BOOST_CHECK(read == Bytes{2});
    BOOST_CHECK(!view.GetPQShieldedRecord({2}, read));
    BOOST_REQUIRE(pqshielded::RestoreChanges(view, first));
    BOOST_CHECK(!view.GetPQShieldedRecord({1}, read));
    BOOST_CHECK(!pqshielded::RestoreChanges(view, first));
    for (size_t size = 0; size < serialized.size(); ++size) {
        CDataStream truncated(Bytes(serialized.begin(), serialized.begin() + size), SER_DISK, 0);
        BOOST_CHECK_THROW(truncated >> restored, std::ios_base::failure);
    }
    auto duplicate = second; duplicate.entries.push_back(duplicate.entries.front());
    BOOST_CHECK(!pqshielded::RestoreChanges(view, duplicate));
    BOOST_CHECK_THROW(roundtrip << duplicate, std::ios_base::failure);
    CDataStream oversize(SER_DISK, 0); oversize << uint8_t{1}; WriteCompactSize(oversize, pqshielded::MAX_UNDO_RECORDS + 1);
    BOOST_CHECK_THROW(oversize >> restored, std::ios_base::failure);
    pqshielded::RecordChanges too_many;
    for (size_t i = 0; i <= pqshielded::MAX_UNDO_RECORDS; ++i) too_many[{4, uint8_t(i), uint8_t(i >> 8)}] = Bytes{1};
    pqshielded::RecordUndo empty;
    BOOST_CHECK(!pqshielded::ApplyChanges(view, too_many, empty));
    BOOST_CHECK(empty.entries.empty());
    BOOST_CHECK(!view.GetPQShieldedRecord({4, 0, 0}, read));
}
BOOST_AUTO_TEST_CASE(record_storage_corruption_is_not_an_empty_pool)
{
    using pqshielded::Bytes;
    SetDataDir("pqshielded-corrupt"); ClearDatadirCache();
    ShieldedRecordDB database;
    Bytes value{255};
    BOOST_CHECK(!database.GetPQShieldedRecord({1}, value));
    BOOST_CHECK(value.empty());
    database.Damage({1}, std::array<unsigned char, 2>{{2, 6}});
    BOOST_CHECK_THROW(database.GetPQShieldedRecord({1}, value), dbwrapper_error);
    database.Damage({1}, std::array<unsigned char, 3>{{1, 6, 7}});
    BOOST_CHECK_THROW(database.GetPQShieldedRecord({1}, value), dbwrapper_error);
    database.Damage({1}, Bytes(pqshielded::MAX_RECORD_VALUE + 1));
    BOOST_CHECK_THROW(database.GetPQShieldedRecord({1}, value), dbwrapper_error);
    CCoinsMap coins;
    CAnchorsSaplingMap anchors;
    CNullifiersMap nullifiers;
    pqshielded::RecordChanges invalid{{Bytes(65), Bytes{1}}};
    BOOST_CHECK(!database.BatchWritePQ(coins, uint256S("01"), {}, anchors, nullifiers, invalid));
    BOOST_CHECK(database.GetBestBlock().IsNull());
    BOOST_CHECK_EQUAL(invalid.size(), 1);
    BOOST_CHECK_THROW(database.GetPQShieldedRecord({}, value), std::logic_error);
}
BOOST_AUTO_TEST_CASE(record_flush_retains_unconsumed_changes_on_failure)
{
    struct FailOnce : CCoinsViewBacked {
        bool fail{true};
        explicit FailOnce(CCoinsView* view) : CCoinsViewBacked(view) {}
        bool BatchWritePQ(CCoinsMap& coins, const uint256& block, const uint256& anchor,
                          CAnchorsSaplingMap& anchors, CNullifiersMap& nullifiers,
                          pqshielded::RecordChanges& records) override {
            if (fail) { fail = false; return false; }
            return base->BatchWritePQ(coins, block, anchor, anchors, nullifiers, records);
        }
    };
    SetDataDir("pqshielded-write-failure"); ClearDatadirCache();
    CCoinsViewDB database(1 << 20, true);
    FailOnce backed(&database);
    CCoinsViewCache view(&backed);
    view.SetBestBlock(uint256S("01"));
    const COutPoint outpoint(uint256S("02"), 0);
    view.AddCoin(outpoint, Coin(CTxOut(100, CScript() << OP_TRUE), 1, false, false), false);
    view.SetPQShieldedRecord({1}, pqshielded::Bytes{2});
    BOOST_CHECK(!view.Flush());
    BOOST_CHECK(database.GetBestBlock().IsNull());
    pqshielded::Bytes read;
    BOOST_CHECK(view.GetPQShieldedRecord({1}, read));
    BOOST_CHECK(read == pqshielded::Bytes{2});
    BOOST_CHECK(view.HaveCoin(outpoint));
    BOOST_REQUIRE(view.Flush());
    BOOST_CHECK(database.GetBestBlock() == uint256S("01"));
    BOOST_CHECK(database.GetPQShieldedRecord({1}, read));
    BOOST_CHECK(read == pqshielded::Bytes{2});
    BOOST_CHECK(database.HaveCoin(outpoint));
}
BOOST_AUTO_TEST_CASE(typed_pool_fee_accounting_disk_restart_and_undo)
{
    SetDataDir("pqshielded-typed-pool"); ClearDatadirCache();
    pqshielded::RecordUndo deposit_undo, transfer_undo, withdrawal_undo;
    pqshielded::Digest deposited_root;
    {
        CCoinsViewDB database(1 << 20);
        CCoinsViewCache view(&database);
        view.SetBestBlock(uint256S("01"));
        auto initial = pqshielded::LoadPool(view);
        BOOST_CHECK_EQUAL(initial.balance, 0);
        BOOST_CHECK_EQUAL(initial.frontier.Count(), 0);
        pqshielded::RecordChanges changes;
        std::string reason;
        const auto deposit = PoolStatement(initial, 0, 101, 0, 1, 0, 1);
        pqshielded::PublicStatement decoded;
        BOOST_REQUIRE(pqshielded::DecodePublicStatement(deposit, decoded));
        BOOST_CHECK(decoded.root == initial.frontier.Root());
        BOOST_CHECK_EQUAL(decoded.occupied, 0);
        BOOST_REQUIRE(pqshielded::PreparePoolTransition(view, deposit, changes, reason));
        BOOST_CHECK_EQUAL(pqshielded::LoadPool(view).balance, 0);
        BOOST_REQUIRE(pqshielded::ApplyChanges(view, changes, deposit_undo));
        auto funded = pqshielded::LoadPool(view);
        BOOST_CHECK_EQUAL(funded.balance, 100);
        BOOST_CHECK_EQUAL(funded.frontier.Count(), 1);
        deposited_root = funded.frontier.Root();
        BOOST_REQUIRE(pqshielded::PreparePoolTransition(view, PoolStatement(funded, 1, 0, 0, 2, 1, 1, 10), changes, reason));
        BOOST_REQUIRE(pqshielded::ApplyChanges(view, changes, transfer_undo));
        auto transferred = pqshielded::LoadPool(view);
        BOOST_CHECK_EQUAL(transferred.balance, 98);
        BOOST_CHECK_EQUAL(transferred.frontier.Count(), 2);
        BOOST_CHECK(!pqshielded::PreparePoolTransition(view, PoolStatement(transferred, 1, 0, 0, 1, 1, 1, 10), changes, reason));
        BOOST_CHECK_EQUAL(reason, "bad-shielded-spent-nullifier");
        BOOST_CHECK(changes.empty());
        BOOST_REQUIRE(pqshielded::PreparePoolTransition(view, PoolStatement(transferred, 2, 0, 97, 1, 1, 0, 20), changes, reason));
        BOOST_REQUIRE(pqshielded::ApplyChanges(view, changes, withdrawal_undo));
        BOOST_CHECK_EQUAL(pqshielded::LoadPool(view).balance, 0);
        BOOST_REQUIRE(view.Flush());
        BOOST_REQUIRE(database.Sync());
    }
    {
        CCoinsViewDB database(1 << 20);
        CCoinsViewCache view(&database);
        BOOST_CHECK_EQUAL(pqshielded::LoadPool(view).balance, 0);
        BOOST_CHECK_EQUAL(pqshielded::LoadPool(view).frontier.Count(), 2);
        BOOST_CHECK(!pqshielded::RestoreChanges(view, deposit_undo));
        BOOST_REQUIRE(pqshielded::RestoreChanges(view, withdrawal_undo));
        BOOST_CHECK_EQUAL(pqshielded::LoadPool(view).balance, 98);
        BOOST_REQUIRE(pqshielded::RestoreChanges(view, transfer_undo));
        BOOST_CHECK_EQUAL(pqshielded::LoadPool(view).balance, 100);
        BOOST_CHECK(pqshielded::LoadPool(view).frontier.Root() == deposited_root);
        BOOST_REQUIRE(pqshielded::RestoreChanges(view, deposit_undo));
        BOOST_CHECK_EQUAL(pqshielded::LoadPool(view).balance, 0);
        BOOST_CHECK_EQUAL(pqshielded::LoadPool(view).frontier.Count(), 0);
        BOOST_REQUIRE(view.Flush());
    }
    CCoinsViewDB database(1 << 20);
    BOOST_CHECK_EQUAL(pqshielded::LoadPool(database).frontier.Count(), 0);
}
BOOST_AUTO_TEST_CASE(typed_pool_bounds_roots_and_duplicate_commitments)
{
    SetDataDir("pqshielded-pool-bounds"); ClearDatadirCache();
    CCoinsViewDB database(1 << 20, true);
    CCoinsViewCache view(&database);
    view.SetBestBlock(uint256S("01"));
    const auto initial = pqshielded::LoadPool(view);
    pqshielded::RecordChanges changes;
    pqshielded::RecordUndo undo;
    std::string reason;
    BOOST_CHECK(!pqshielded::PreparePoolTransition(view, PoolStatement(initial, 0, 1, 0, 2, 0, 1), changes, reason));
    BOOST_CHECK_EQUAL(reason, "bad-shielded-pool-balance");
    auto wrong_count = PoolStatement(initial, 0, 100, 0, 0, 0, 1);
    wrong_count[87] = 1;
    BOOST_CHECK(!pqshielded::PreparePoolTransition(view, wrong_count, changes, reason));
    BOOST_CHECK_EQUAL(reason, "bad-shielded-anchor");
    for (size_t i = 0; i <= pqshielded::MAX_ANCHORS; ++i) {
        const auto current = pqshielded::LoadPool(view);
        BOOST_REQUIRE(pqshielded::PreparePoolTransition(view, PoolStatement(current, 0, 1, 0, 0, 0, 1, 100 + i), changes, reason));
        pqshielded::RecordUndo step;
        BOOST_REQUIRE(pqshielded::ApplyChanges(view, changes, step));
    }
    const auto current = pqshielded::LoadPool(view);
    BOOST_CHECK_EQUAL(current.anchors.size(), pqshielded::MAX_ANCHORS);
    BOOST_CHECK_EQUAL(current.anchors.front().occupied, 2);
    BOOST_CHECK(!pqshielded::PreparePoolTransition(view, PoolStatement(initial, 0, 1, 0, 0, 0, 1, 900), changes, reason));
    BOOST_CHECK_EQUAL(reason, "bad-shielded-anchor");
    auto recent = PoolStatement(current, 0, 1, 0, 0, 0, 1, 900);
    CDataStream anchor(SER_NETWORK, 0); anchor << current.anchors.front();
    std::copy(anchor.begin(), anchor.end(), recent.begin() + 47);
    BOOST_REQUIRE(pqshielded::PreparePoolTransition(view, recent, changes, reason));
    BOOST_CHECK(!pqshielded::PreparePoolTransition(view, PoolStatement(current, 0, 1, 0, 0, 0, 1, 100), changes, reason));
    BOOST_CHECK_EQUAL(reason, "bad-shielded-duplicate-commitment");
    BOOST_CHECK(!pqshielded::PreparePoolTransition(view, PoolStatement(current, 2, 0, current.balance, 1, 1, 0, 900), changes, reason));
    BOOST_CHECK_EQUAL(reason, "bad-shielded-pool-balance");
    BOOST_CHECK(!pqshielded::PreparePoolTransition(view, PoolStatement(current, 0, pqshielded::MAX_AMOUNT, 0, 0, 0, 1, 900), changes, reason));
    BOOST_CHECK_EQUAL(reason, "bad-shielded-pool-balance");
    BOOST_CHECK(changes.empty());
    BOOST_CHECK_EQUAL(pqshielded::LoadPool(view).balance, pqshielded::MAX_ANCHORS + 1);
    // Both pool snapshots have the full root window, plus two spent/new notes.
    BOOST_REQUIRE(pqshielded::PreparePoolTransition(view, PoolStatement(current, 1, 0, 0, 0, 2, 2, 1000), changes, reason));
    pqshielded::RecordUndo full_window;
    BOOST_REQUIRE(pqshielded::ApplyChanges(view, changes, full_window));
    CBlockUndo stored, decoded;
    stored.vtxundo.resize(1);
    BOOST_REQUIRE(pqshielded::EncodeUndoDelta(full_window, stored.shielded));
    BOOST_CHECK_LT(stored.shielded.size(), 2048U);
    CDataStream disk(SER_DISK, 0);
    disk << stored << CBlockUndo{};
    disk >> decoded;
    BOOST_CHECK(decoded.shielded == stored.shielded);
    BOOST_CHECK_EQUAL(decoded.vtxundo.size(), 1U);
    decoded.shielded[1] ^= 1;
    BOOST_CHECK(!pqshielded::RestoreUndoDelta(view, decoded.shielded));
    disk >> decoded;
    BOOST_CHECK(decoded.shielded.empty() && decoded.vtxundo.empty() && disk.empty());
    BOOST_REQUIRE(pqshielded::SaveBlockUndo(view, uint256S("02"), full_window));
    BOOST_REQUIRE(pqshielded::UndoBlock(view, uint256S("02")));
    BOOST_CHECK(pqshielded::LoadPool(view).frontier.Root() == current.frontier.Root());
}
BOOST_AUTO_TEST_CASE(typed_pool_decoding_rejects_inconsistent_or_corrupt_state)
{
    SetDataDir("pqshielded-pool-corrupt"); ClearDatadirCache();
    CCoinsViewDB database(1 << 20, true);
    CCoinsViewCache view(&database);
    const auto initial = pqshielded::LoadPool(view);
    CDataStream encoded(SER_DISK, 0); encoded << initial;
    const pqshielded::Bytes original(encoded.begin(), encoded.end());
    pqshielded::PoolState reopened; encoded >> reopened;
    BOOST_CHECK(encoded.empty());
    auto malformed = initial;
    malformed.balance = -1; BOOST_CHECK(!malformed.Valid());
    malformed.balance = pqshielded::MAX_AMOUNT + 1; BOOST_CHECK(!malformed.Valid());
    malformed = initial; malformed.anchors.clear(); BOOST_CHECK(!malformed.Valid());
    malformed = initial; malformed.anchors[0].occupied = 1; BOOST_CHECK(!malformed.Valid());
    malformed = initial; malformed.anchors[0].root[0] ^= 1; BOOST_CHECK(!malformed.Valid());
    malformed = initial; malformed.anchors.push_back(malformed.anchors[0]); BOOST_CHECK(!malformed.Valid());
    for (size_t size = 0; size < original.size(); ++size) {
        CDataStream truncated(pqshielded::Bytes(original.begin(), original.begin() + size), SER_DISK, 0);
        BOOST_CHECK_THROW(truncated >> reopened, std::ios_base::failure);
    }
    const size_t count_offset = 1 + 8 + 4 + 32 * 40;
    auto oversize = original; oversize[count_offset] = pqshielded::MAX_ANCHORS + 1;
    CDataStream too_many(oversize, SER_DISK, 0);
    BOOST_CHECK_THROW(too_many >> reopened, std::ios_base::failure);
    pqshielded::RecordChanges changes;
    std::string reason;
    BOOST_REQUIRE(pqshielded::PreparePoolTransition(view, PoolStatement(initial, 0, 100, 0, 1, 0, 1), changes, reason));
    const auto pool_record = changes.find(pqshielded::Bytes{'s'});
    BOOST_REQUIRE(pool_record != changes.end());
    auto trailing = original; trailing.push_back(0);
    view.SetPQShieldedRecord(pool_record->first, trailing);
    BOOST_CHECK_THROW(pqshielded::LoadPool(view), std::ios_base::failure);
    view.SetPQShieldedRecord(pool_record->first, pqshielded::Bytes{});
    BOOST_CHECK_THROW(pqshielded::LoadPool(view), std::ios_base::failure);
    view.SetPQShieldedRecord(pool_record->first, nullopt);
    pqshielded::RecordUndo undo;
    BOOST_REQUIRE(pqshielded::ApplyChanges(view, changes, undo));
    view.SetPQShieldedRecord({'i'}, nullopt);
    BOOST_CHECK_THROW(pqshielded::LoadPool(view), std::ios_base::failure);
    view.SetPQShieldedRecord({'i'}, pqshielded::Bytes{0});
    BOOST_CHECK_THROW(pqshielded::LoadPool(view), std::ios_base::failure);
    view.SetPQShieldedRecord({'i'}, pqshielded::Bytes{1});
    view.SetPQShieldedRecord(pool_record->first, nullopt);
    BOOST_CHECK_THROW(pqshielded::LoadPool(view), std::ios_base::failure);
    view.SetPQShieldedRecord(pool_record->first, pool_record->second);
    // A prior commitment's position is bounded by the original tree, not by
    // the temporary tree after earlier outputs have already been appended.
    pqshielded::Digest existing; existing.fill(101);
    CDataStream key(SER_DISK, 0); key << uint8_t{'c'} << existing;
    CDataStream position(SER_DISK, 0); position << uint32_t{1};
    view.SetPQShieldedRecord(pqshielded::Bytes(key.begin(), key.end()), pqshielded::Bytes(position.begin(), position.end()));
    const auto funded = pqshielded::LoadPool(view);
    BOOST_CHECK_THROW(pqshielded::PreparePoolTransition(view, PoolStatement(funded, 0, 100, 0, 1, 0, 2, 100), changes, reason), std::ios_base::failure);
}
BOOST_AUTO_TEST_CASE(funding_coin_maturity_and_missing_inputs)
{
    SetDataDir("pqshielded-funding-coins"); ClearDatadirCache();
    CCoinsViewDB database(1 << 20, true);
    CCoinsViewCache view(&database);
    const auto tx = Transaction(0, pq::KeyID{});
    std::vector<CTxOut> prevouts{CTxOut(1, CScript())};
    std::string reason;
    BOOST_CHECK(!pqshielded::FundingCoins(view, CTransaction(tx), Params(), 500, prevouts, reason));
    BOOST_CHECK(prevouts.empty());
    BOOST_CHECK_EQUAL(reason, "missing-funding-input");
    const int height = 10, maturity = Params().GetConsensus().nCoinbaseMaturity;
    for (bool stake : {false, true}) {
        view.AddCoin(tx.vin[0].prevout, Coin(CTxOut(121, pq::GetScript(pq::KeyID{})), height, !stake, stake), true);
        BOOST_CHECK(!pqshielded::FundingCoins(view, CTransaction(tx), Params(), height + maturity - 1, prevouts, reason));
        BOOST_CHECK(prevouts.empty());
        BOOST_CHECK_EQUAL(reason, "bad-txns-premature-spend-of-coinbase-coinstake");
        BOOST_REQUIRE(pqshielded::FundingCoins(view, CTransaction(tx), Params(), height + maturity, prevouts, reason));
        BOOST_REQUIRE_EQUAL(prevouts.size(), 1);
        BOOST_CHECK_EQUAL(prevouts[0].nValue, 121);
    }
    BOOST_CHECK(!pqshielded::FundingCoins(view, CTransaction(tx), Params(), height - 1, prevouts, reason));
    BOOST_CHECK(prevouts.empty());
    view.AddCoin(tx.vin[0].prevout, Coin(CTxOut(121, pq::GetScript(pq::KeyID{})), height, false, false), true);
    BOOST_CHECK(!pqshielded::FundingCoins(view, CTransaction(tx), Params(), height, prevouts, reason));
    BOOST_CHECK_EQUAL(reason, "shielded-experiment-unconfirmed-funding");
    BOOST_REQUIRE(pqshielded::FundingCoins(view, CTransaction(tx), Params(), height + 1, prevouts, reason));
    auto deposit = tx;
    pqshielded::Payload payload;
    payload.authorizations.resize(1);
    payload.statement = Statement(0, 101, 0, 1, 0, 1);
    payload.proof = {1};
    deposit.extraPayload = pqshielded::EncodePayload(payload);
    {
        LOCK(cs_main);
        CCoinsViewCache block_view(&database);
        ShieldedViewHeight previous(block_view, 200);
        // The parent output has already been added by an earlier tx in this block.
        block_view.AddCoin(tx.vin[0].prevout, Coin(CTxOut(121, pq::GetScript(pq::KeyID{})), 200, false, false), false);
        const CTransaction candidate(deposit);
        for (bool scripts : {false, true}) {
            CValidationState state; PrecomputedTransactionData data(candidate);
            BOOST_CHECK(!CheckInputs(candidate, state, block_view, scripts, 0, true, data));
            BOOST_CHECK_EQUAL(state.GetRejectReason(), "shielded-experiment-unconfirmed-funding");
        }
    }
    BOOST_CHECK(!pqshielded::FundingCoins(view, CTransaction(tx), Params(), -1, prevouts, reason));
    BOOST_CHECK(prevouts.empty());
    auto missing_second = tx;
    missing_second.vin.emplace_back(COutPoint(uint256S("02"), 0));
    BOOST_CHECK(!pqshielded::FundingCoins(view, CTransaction(missing_second), Params(), height + 1, prevouts, reason));
    BOOST_CHECK(prevouts.empty());
    BOOST_CHECK_EQUAL(reason, "missing-funding-input");
    auto other = CreateChainParams(CBaseChainParams::TESTNET);
    BOOST_CHECK(!pqshielded::FundingCoins(view, CTransaction(tx), *other, height, prevouts, reason));
    BOOST_CHECK(prevouts.empty());
}
BOOST_AUTO_TEST_CASE(funding_contract_and_fail_closed_carrier)
{
    const pq::KeyID id{};
    auto tx = Transaction(0, id);
    const std::vector<CTxOut> prev{CTxOut(121, pq::GetScript(id))};
    auto statement = Statement(0, 101, 0, 1, 0, 1);
    std::vector<unsigned char> bound;
    CAmount balance = 123;
    std::string reason;
    BOOST_REQUIRE(pqshielded::BindStatement(CTransaction(tx), prev, Params(), statement, bound, balance, reason));
    BOOST_CHECK_EQUAL(balance, -100);
    BOOST_CHECK_EQUAL(prev[0].nValue + balance - tx.vout[0].nValue, 1);
    BOOST_CHECK(bound != statement);
    std::vector<unsigned char> rebound;
    BOOST_REQUIRE(pqshielded::BindStatement(CTransaction(tx), prev, Params(), bound, rebound, balance, reason));
    BOOST_CHECK(rebound == bound);
    auto wrong_prev = prev; wrong_prev[0].nValue += 1;
    BOOST_CHECK(!pqshielded::BindStatement(CTransaction(tx), wrong_prev, Params(), statement, rebound, balance, reason));
    BOOST_CHECK_EQUAL(balance, 0);
    auto other = CreateChainParams(CBaseChainParams::TESTNET);
    BOOST_REQUIRE(pqshielded::BindStatement(CTransaction(tx), prev, *other, statement, rebound, balance, reason));
    BOOST_CHECK(rebound != bound);
    auto withdraw = Transaction(2, id);
    BOOST_REQUIRE(pqshielded::BindStatement(CTransaction(withdraw), {}, Params(), Statement(2, 0, 89, 1, 1, 0), bound, balance, reason));
    BOOST_CHECK_EQUAL(balance, 90);
    BOOST_CHECK_EQUAL(balance - withdraw.vout[0].nValue, 1);
    pqshielded::Payload payload;
    payload.statement = bound; payload.proof = {1};
    withdraw.extraPayload = pqshielded::EncodePayload(payload);
    BOOST_REQUIRE(!withdraw.extraPayload->empty());
    pqshielded::Payload decoded;
    BOOST_REQUIRE(pqshielded::DecodePayload(CTransaction(withdraw), decoded));
    BOOST_CHECK(decoded.statement == bound);
    BOOST_CHECK(pq::CheckStructure(CTransaction(withdraw), Params(), reason));
    BOOST_CHECK(!pq::CheckContext(CTransaction(withdraw), Params(), 1, reason));
    withdraw.extraPayload->push_back(0);
    BOOST_CHECK(!pqshielded::DecodePayload(CTransaction(withdraw), decoded));
    payload.proof.resize(pqshielded::MAX_PROOF + 1);
    BOOST_CHECK(pqshielded::EncodePayload(payload).empty());
}
BOOST_AUTO_TEST_CASE(funding_authentication_binds_complete_effects)
{
    mldsa44::Key key;
    BOOST_REQUIRE(key.Generate());
    const auto id = *pq::GetID(key.GetPublicKey(), "regtest");
    auto tx = Transaction(0, id);
    const std::vector<CTxOut> prev{CTxOut(121, pq::GetScript(id))};
    pqshielded::Payload payload;
    payload.authorizations.resize(1);
    payload.authorizations[0].public_key = key.GetPublicKey();
    payload.proof = {1};
    CAmount balance;
    std::string reason;
    BOOST_REQUIRE(pqshielded::BindStatement(CTransaction(tx), prev, Params(), Statement(0, 101, 0, 1, 0, 1), payload.statement, balance, reason));
    tx.extraPayload = pqshielded::EncodePayload(payload);
    pqshielded::Payload decoded;
    BOOST_CHECK(!pqshielded::CheckFunding(CTransaction(tx), prev, Params(), decoded, balance, reason));
    BOOST_CHECK_EQUAL(balance, 0);
    std::vector<unsigned char> signature;
    BOOST_REQUIRE(key.Sign(pqshielded::SignatureMessage(payload.statement, payload, 0), pqshielded::SignatureContext(Params()), signature));
    std::copy(signature.begin(), signature.end(), payload.authorizations[0].signature.begin());
    tx.extraPayload = pqshielded::EncodePayload(payload);
    BOOST_REQUIRE(pqshielded::CheckFunding(CTransaction(tx), prev, Params(), decoded, balance, reason));
    BOOST_CHECK_EQUAL(balance, -100);
    auto replaced_proof = payload;
    replaced_proof.proof[0] ^= 1;
    auto malleated = tx;
    malleated.extraPayload = pqshielded::EncodePayload(replaced_proof);
    BOOST_CHECK(CTransaction(malleated).GetHash() != CTransaction(tx).GetHash());
    BOOST_CHECK(!pqshielded::CheckFunding(CTransaction(malleated), prev, Params(), decoded, balance, reason));
    BOOST_CHECK_EQUAL(reason, "bad-shielded-experiment-signature");
    BOOST_CHECK_EQUAL(balance, 0);
    BOOST_REQUIRE(key.Sign(pqshielded::SignatureMessage(replaced_proof.statement, replaced_proof, 0), pqshielded::SignatureContext(Params()), signature));
    std::copy(signature.begin(), signature.end(), replaced_proof.authorizations[0].signature.begin());
    malleated.extraPayload = pqshielded::EncodePayload(replaced_proof);
    BOOST_CHECK(pqshielded::CheckFunding(CTransaction(malleated), prev, Params(), decoded, balance, reason));
    BOOST_CHECK_EQUAL(balance, -100);
    replaced_proof.proof.clear();
    BOOST_CHECK(pqshielded::SignatureMessage(replaced_proof.statement, replaced_proof, 0).empty());
    replaced_proof.proof.resize(pqshielded::MAX_PROOF + 1);
    BOOST_CHECK(pqshielded::SignatureMessage(replaced_proof.statement, replaced_proof, 0).empty());
    BOOST_CHECK(!pqshielded::VerifyExperiment(CTransaction(tx), prev, Params(), balance, reason));
    BOOST_CHECK_EQUAL(reason, "bad-shielded-experiment-proof");
    BOOST_CHECK_EQUAL(balance, 0);
    for (int mutation = 0; mutation < 5; ++mutation) {
        auto changed = tx;
        auto changed_prev = prev;
        if (mutation == 0) changed.nLockTime++;
        if (mutation == 1) changed.vin[0].nSequence++;
        if (mutation == 2) changed.vin[0].prevout.n++;
        auto other_id = id; other_id[0] ^= 1;
        if (mutation == 3) changed.vout[0].scriptPubKey = pq::GetScript(other_id);
        if (mutation == 4) changed_prev[0].scriptPubKey = pq::GetScript(other_id);
        BOOST_CHECK(!pqshielded::CheckFunding(CTransaction(changed), changed_prev, Params(), decoded, balance, reason));
        BOOST_CHECK_EQUAL(balance, 0);
    }
    payload.authorizations[0].signature[0] ^= 1;
    tx.extraPayload = pqshielded::EncodePayload(payload);
    BOOST_CHECK(!pqshielded::CheckFunding(CTransaction(tx), prev, Params(), decoded, balance, reason));
}
BOOST_AUTO_TEST_CASE(amount_and_parser_boundaries)
{
    const pq::KeyID id{};
    auto tx = Transaction(0, id);
    std::vector<CTxOut> prev{CTxOut(121, pq::GetScript(id))};
    const auto statement = Statement(0, 101, 0, 1, 0, 1);
    std::vector<unsigned char> bound;
    CAmount balance;
    std::string reason;
    for (size_t size = 0; size < statement.size(); ++size) {
        BOOST_CHECK(!pqshielded::BindStatement(CTransaction(tx), prev, Params(), {statement.begin(), statement.begin() + size}, bound, balance, reason));
        BOOST_CHECK(bound.empty());
        BOOST_CHECK_EQUAL(balance, 0);
    }
    for (size_t offset : {size_t(0), size_t(8), size_t(40), size_t(44), size_t(45), size_t(46), size_t(159), size_t(163)}) {
        auto malformed = statement; malformed[offset] = 255;
        BOOST_CHECK(!pqshielded::BindStatement(CTransaction(tx), prev, Params(), malformed, bound, balance, reason));
    }
    auto noncanonical = statement;
    std::fill(noncanonical.begin() + 47, noncanonical.begin() + 55, 255);
    BOOST_CHECK(!pqshielded::BindStatement(CTransaction(tx), prev, Params(), noncanonical, bound, balance, reason));
    auto trailing = statement; trailing.push_back(0);
    BOOST_CHECK(!pqshielded::BindStatement(CTransaction(tx), prev, Params(), trailing, bound, balance, reason));
    auto maximum = tx; maximum.vout[0].nValue = 0;
    prev[0].nValue = pqshielded::MAX_AMOUNT;
    BOOST_REQUIRE(pqshielded::BindStatement(CTransaction(maximum), prev, Params(), Statement(0, pqshielded::MAX_AMOUNT, 0, 1, 0, 1), bound, balance, reason));
    BOOST_CHECK_EQUAL(balance, 1 - pqshielded::MAX_AMOUNT);
    prev[0].nValue++;
    BOOST_CHECK(!pqshielded::BindStatement(CTransaction(maximum), prev, Params(), Statement(0, pqshielded::MAX_AMOUNT, 0, 1, 0, 1), bound, balance, reason));
    auto withdraw = Transaction(2, id); withdraw.vout[0].nValue = pqshielded::MAX_AMOUNT;
    BOOST_CHECK(!pqshielded::BindStatement(CTransaction(withdraw), {}, Params(), Statement(2, 0, pqshielded::MAX_AMOUNT, 1, 1, 0), bound, balance, reason));
    auto main = CreateChainParams(CBaseChainParams::MAIN);
    BOOST_CHECK(!pqshielded::BindStatement(CTransaction(tx), prev, *main, statement, bound, balance, reason));
    auto transfer = Transaction(1, id);
    const auto private_statement = Statement(1, 0, 0, 1, 2, 2);
    for (size_t offset : {size_t(115), size_t(195)}) {
        auto duplicate = private_statement;
        std::copy_n(duplicate.begin() + offset, 40, duplicate.begin() + offset + 40);
        BOOST_CHECK(!pqshielded::BindStatement(CTransaction(transfer), {}, Params(), duplicate, bound, balance, reason));
    }
    auto overflow = maximum;
    overflow.vin.emplace_back(COutPoint(uint256S("02"), 0));
    BOOST_CHECK(!pqshielded::BindStatement(CTransaction(overflow), {CTxOut(pqshielded::MAX_AMOUNT, pq::GetScript(id)), CTxOut(1, pq::GetScript(id))},
                                          Params(), Statement(0, pqshielded::MAX_AMOUNT, 0, 1, 0, 1), bound, balance, reason));
    auto null_input = tx; null_input.vin[0].prevout.SetNull();
    BOOST_CHECK(!pqshielded::BindStatement(CTransaction(null_input), {CTxOut(121, pq::GetScript(id))}, Params(), statement, bound, balance, reason));
    auto negative = tx; negative.vout[0].nValue = -1;
    BOOST_CHECK(!pqshielded::BindStatement(CTransaction(negative), {CTxOut(121, pq::GetScript(id))}, Params(), statement, bound, balance, reason));
    pqshielded::Payload payload; payload.statement = statement; payload.proof = {1};
    tx.extraPayload = pqshielded::EncodePayload(payload);
    const auto carrier = *tx.extraPayload;
    pqshielded::Payload decoded;
    for (size_t size = 0; size < carrier.size(); ++size) {
        tx.extraPayload = std::vector<unsigned char>(carrier.begin(), carrier.begin() + size);
        BOOST_CHECK(!pqshielded::DecodePayload(CTransaction(tx), decoded));
    }
    // Noncanonical CompactSize for the statement length.
    tx.extraPayload = carrier;
    (*tx.extraPayload)[3] = 254;
    tx.extraPayload->insert(tx.extraPayload->begin() + 6, 2, 0);
    BOOST_CHECK(!pqshielded::DecodePayload(CTransaction(tx), decoded));
}
BOOST_AUTO_TEST_SUITE_END()
