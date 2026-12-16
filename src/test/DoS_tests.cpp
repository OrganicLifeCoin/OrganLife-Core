// Copyright (c) 2011-2014 The Bitcoin Core developers
// Copyright (c) 2019-2022 The PIVX Core developers
// Copyright (c) 2026 The OrganicLife Coin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

//
// Unit tests for denial-of-service detection/prevention code
//

#include "test/test_organiclife.h"

#include "arith_uint256.h"
#include "keystore.h"
#include "net_processing.h"
#include "net.h"
#include "netbase.h"
#include "pubkey.h"
#include "pow.h"
#include "pqtransaction.h"
#include "script/sign.h"
#include "serialize.h"
#include "tiertwo/tiertwo_sync_state.h"
#include "utiltime.h"
#include "util/system.h"
#include "validation.h"

#include <stdint.h>

#include <array>
#include <boost/test/unit_test.hpp>
#include <thread>
#include <vector>

// Tests this internal-to-validation.cpp method:
extern bool AddOrphanTx(const CTransactionRef& tx, NodeId peer);
extern bool IsRecentlyRejectedTransaction(const CTransaction& tx);
extern void AddRecentlyRejectedTransaction(const CTransaction& tx);
extern void EraseOrphansFor(NodeId peer);
extern unsigned int LimitOrphanTxSize(unsigned int nMaxOrphans);
extern bool AlreadyHave(const CInv& inv);
struct COrphanTx {
    CTransactionRef tx;
    NodeId fromPeer;
    int64_t nTimeExpire;
};
extern RecursiveMutex g_cs_orphans;
extern std::map<uint256, COrphanTx> mapOrphanTransactions GUARDED_BY(g_cs_orphans);

CService ip(uint32_t i)
{
    struct in_addr s;
    s.s_addr = i;
    return CService(CNetAddr(s), Params().GetDefaultPort());
}

static NodeId id = 0;

BOOST_FIXTURE_TEST_SUITE(DoS_tests, TestingSetup)

void misbehave(NodeId id, int value) {
    LOCK(cs_main);
    Misbehaving(id, value); // Should get banned
}

void process_node_messages(PeerLogicValidation* peerLogic, CNode& node)
{
    std::atomic<bool> interruptDummy(false);
    LOCK2(cs_main, node.cs_sendProcessing);
    peerLogic->SendMessages(&node, interruptDummy);
}

BOOST_AUTO_TEST_CASE(DoS_banning)
{
    std::atomic<bool> interruptDummy(false);
    const int banThreshold = gArgs.GetArg("-banscore", GetDynamicBanScoreThreshold());
    const int firstPenalty = banThreshold / 2;
    const int secondPenalty = banThreshold - firstPenalty;

    connman->ClearBanned();
    CAddress addr1(ip(0xa0b0c001), NODE_NONE);
    CNode dummyNode1(id++, NODE_NETWORK, 0, INVALID_SOCKET, addr1, 0, 0, "", true);
    dummyNode1.SetSendVersion(PROTOCOL_VERSION);
    peerLogic->InitializeNode(&dummyNode1);
    dummyNode1.nVersion = 1;
    dummyNode1.fSuccessfullyConnected = true;
    misbehave(dummyNode1.GetId(), banThreshold); // Should get banned
    {
        LOCK2(cs_main, dummyNode1.cs_sendProcessing);
        peerLogic->SendMessages(&dummyNode1, interruptDummy);
    }
    BOOST_CHECK(connman->IsBanned(addr1));
    BOOST_CHECK(!connman->IsBanned(ip(0xa0b0c001|0x0000ff00))); // Different IP, not banned

    CAddress addr2(ip(0xa0b0c002), NODE_NONE);
    CNode dummyNode2(id++, NODE_NETWORK, 0, INVALID_SOCKET, addr2, 1, 1, "", true);
    dummyNode2.SetSendVersion(PROTOCOL_VERSION);
    peerLogic->InitializeNode(&dummyNode2);
    dummyNode2.nVersion = 1;
    dummyNode2.fSuccessfullyConnected = true;
    misbehave(dummyNode2.GetId(), firstPenalty);
    {
        LOCK2(cs_main, dummyNode2.cs_sendProcessing);
        peerLogic->SendMessages(&dummyNode2, interruptDummy);
    }
    BOOST_CHECK(!connman->IsBanned(addr2)); // 2 not banned yet...
    BOOST_CHECK(connman->IsBanned(addr1));  // ... but 1 still should be
    misbehave(dummyNode2.GetId(), secondPenalty);
    {
        LOCK2(cs_main, dummyNode2.cs_sendProcessing);
        peerLogic->SendMessages(&dummyNode2, interruptDummy);
    }
    BOOST_CHECK(connman->IsBanned(addr2));
}

BOOST_AUTO_TEST_CASE(DoS_banscore)
{
    std::atomic<bool> interruptDummy(false);

    connman->ClearBanned();
    gArgs.ForceSetArg("-banscore", "111"); // because 11 is my favorite number
    CAddress addr1(ip(0xa0b0c001), NODE_NONE);
    CNode dummyNode1(id++, NODE_NETWORK, 0, INVALID_SOCKET, addr1, 3, 1, "", true);
    dummyNode1.SetSendVersion(PROTOCOL_VERSION);
    peerLogic->InitializeNode(&dummyNode1);
    dummyNode1.nVersion = 1;
    dummyNode1.fSuccessfullyConnected = true;
    misbehave(dummyNode1.GetId(), 100);
    {
        LOCK2(cs_main, dummyNode1.cs_sendProcessing);
        peerLogic->SendMessages(&dummyNode1, interruptDummy);
    }
    BOOST_CHECK(!connman->IsBanned(addr1));
    misbehave(dummyNode1.GetId(), 10);
    {
        LOCK2(cs_main, dummyNode1.cs_sendProcessing);
        peerLogic->SendMessages(&dummyNode1, interruptDummy);
    }
    BOOST_CHECK(!connman->IsBanned(addr1));
    misbehave(dummyNode1.GetId(), 1);
    {
        LOCK2(cs_main, dummyNode1.cs_sendProcessing);
        peerLogic->SendMessages(&dummyNode1, interruptDummy);
    }
    BOOST_CHECK(connman->IsBanned(addr1));
    gArgs.ForceSetArg("-banscore", std::to_string(DEFAULT_BANSCORE_THRESHOLD));
}

BOOST_AUTO_TEST_CASE(DoS_fork_sensitive_staged_penalties)
{
    connman->ClearBanned();

    CAddress addr(ip(0xa0b0c004), NODE_NONE);
    CNode dummyNode(id++, NODE_NETWORK, 0, INVALID_SOCKET, addr, 7, 1, "", true);
    dummyNode.SetSendVersion(PROTOCOL_VERSION);
    peerLogic->InitializeNode(&dummyNode);
    dummyNode.nVersion = 1;
    dummyNode.fSuccessfullyConnected = true;

    CValidationState state;
    state.DoS(100, false, REJECT_INVALID, "proof of stake check failed");

    for (int i = 0; i < 4; ++i) {
        LOCK(cs_main);
        HandleInvalidBlockFromPeer(dummyNode.GetId(), state, /*nDoS=*/100, connman);
    }

    process_node_messages(peerLogic.get(), dummyNode);
    BOOST_CHECK(!connman->IsBanned(addr));

    CNodeStateStats stats;
    BOOST_CHECK(GetNodeStateStats(dummyNode.GetId(), stats));
    // First 3 events are disconnect-only; 4th starts staged penalties.
    BOOST_CHECK_EQUAL(stats.nMisbehavior, 10);
}

BOOST_AUTO_TEST_CASE(DoS_bad_prevblk_treated_as_fork_sensitive)
{
    connman->ClearBanned();

    CAddress addr(ip(0xa0b0c007), NODE_NONE);
    CNode dummyNode(id++, NODE_NETWORK, 0, INVALID_SOCKET, addr, 11, 1, "", true);
    dummyNode.SetSendVersion(PROTOCOL_VERSION);
    peerLogic->InitializeNode(&dummyNode);
    dummyNode.nVersion = 1;
    dummyNode.fSuccessfullyConnected = true;

    CValidationState state;
    state.DoS(100, false, REJECT_INVALID, "bad-prevblk");

    {
        LOCK(cs_main);
        HandleInvalidBlockFromPeer(dummyNode.GetId(), state, /*nDoS=*/100, connman);
    }

    process_node_messages(peerLogic.get(), dummyNode);
    BOOST_CHECK(!connman->IsBanned(addr));

    CNodeStateStats stats;
    BOOST_CHECK(GetNodeStateStats(dummyNode.GetId(), stats));
    BOOST_CHECK_EQUAL(stats.nMisbehavior, 0);
}

BOOST_AUTO_TEST_CASE(DoS_fork_sensitive_does_not_mask_malicious)
{
    connman->ClearBanned();
    const int banThreshold = gArgs.GetArg("-banscore", GetDynamicBanScoreThreshold());

    CAddress addr(ip(0xa0b0c005), NODE_NONE);
    CNode dummyNode(id++, NODE_NETWORK, 0, INVALID_SOCKET, addr, 8, 1, "", true);
    dummyNode.SetSendVersion(PROTOCOL_VERSION);
    peerLogic->InitializeNode(&dummyNode);
    dummyNode.nVersion = 1;
    dummyNode.fSuccessfullyConnected = true;

    CValidationState malicious;
    malicious.DoS(banThreshold, false, REJECT_INVALID, "bad-blk-length");

    {
        LOCK(cs_main);
        HandleInvalidBlockFromPeer(dummyNode.GetId(), malicious, /*nDoS=*/banThreshold, connman);
    }
    process_node_messages(peerLogic.get(), dummyNode);
    BOOST_CHECK(connman->IsBanned(addr));
}

BOOST_AUTO_TEST_CASE(DoS_fork_sensitive_persists_across_reconnects)
{
    connman->ClearBanned();

    CAddress addr(ip(0xa0b0c006), NODE_NONE);
    CValidationState state;
    state.DoS(100, false, REJECT_INVALID, "proof of stake check failed");

    CNode first(id++, NODE_NETWORK, 0, INVALID_SOCKET, addr, 9, 1, "", true);
    first.SetSendVersion(PROTOCOL_VERSION);
    peerLogic->InitializeNode(&first);
    first.nVersion = 1;
    first.fSuccessfullyConnected = true;

    for (int i = 0; i < 2; ++i) {
        LOCK(cs_main);
        HandleInvalidBlockFromPeer(first.GetId(), state, /*nDoS=*/100, connman);
    }
    process_node_messages(peerLogic.get(), first);

    bool updateConnectionTime = false;
    peerLogic->FinalizeNode(first.GetId(), updateConnectionTime);

    CNode second(id++, NODE_NETWORK, 0, INVALID_SOCKET, addr, 10, 1, "", true);
    second.SetSendVersion(PROTOCOL_VERSION);
    peerLogic->InitializeNode(&second);
    second.nVersion = 1;
    second.fSuccessfullyConnected = true;

    for (int i = 0; i < 2; ++i) {
        LOCK(cs_main);
        HandleInvalidBlockFromPeer(second.GetId(), state, /*nDoS=*/100, connman);
    }
    process_node_messages(peerLogic.get(), second);

    CNodeStateStats stats;
    BOOST_CHECK(GetNodeStateStats(second.GetId(), stats));
    BOOST_CHECK_EQUAL(stats.nMisbehavior, 10);
    BOOST_CHECK(!connman->IsBanned(addr));
}

BOOST_AUTO_TEST_CASE(DoS_bantime)
{
    std::atomic<bool> interruptDummy(false);

    connman->ClearBanned();
    int64_t nStartTime = GetTime();
    SetMockTime(nStartTime); // Overrides future calls to GetTime()

    CAddress addr(ip(0xa0b0c001), NODE_NONE);
    CNode dummyNode(id++, NODE_NETWORK, 0, INVALID_SOCKET, addr, 4, 4, "", true);
    dummyNode.SetSendVersion(PROTOCOL_VERSION);
    peerLogic->InitializeNode(&dummyNode);
    dummyNode.nVersion = 1;
    dummyNode.fSuccessfullyConnected = true;

    misbehave(dummyNode.GetId(), 100);
    {
        LOCK2(cs_main, dummyNode.cs_sendProcessing);
        peerLogic->SendMessages(&dummyNode, interruptDummy);
    }
    BOOST_CHECK(connman->IsBanned(addr));

    SetMockTime(nStartTime+60*60);
    BOOST_CHECK(connman->IsBanned(addr));

    SetMockTime(nStartTime+60*60*24+1);
    BOOST_CHECK(!connman->IsBanned(addr));
}

CTransactionRef RandomOrphan()
{
    std::map<uint256, COrphanTx>::iterator it;
    LOCK2(cs_main, g_cs_orphans);
    it = mapOrphanTransactions.lower_bound(InsecureRand256());
    if (it == mapOrphanTransactions.end())
        it = mapOrphanTransactions.begin();
    return it->second.tx;
}

static void MakeNewKeyWithFastRandomContext(CKey& key)
{
    std::vector<unsigned char> keydata;
    keydata = g_insecure_rand_ctx.randbytes(32);
    key.Set(keydata.data(), keydata.data() + keydata.size(), /*fCompressedIn*/ true);
    assert(key.IsValid());
}

BOOST_AUTO_TEST_CASE(DoS_mapOrphans)
{
    // This test had non-deterministic coverage due to
    // randomly selected seeds.
    // This seed is chosen so that all branches of the function
    // ecdsa_signature_parse_der_lax are executed during this test.
    // Specifically branches that run only when an ECDSA
    // signature's R and S values have leading zeros.
    g_insecure_rand_ctx = FastRandomContext(ArithToUint256(arith_uint256(33)));

    CKey key;
    MakeNewKeyWithFastRandomContext(key);
    CBasicKeyStore keystore;
    keystore.AddKey(key);

    // 50 orphan transactions:
    for (int i = 0; i < 50; i++)
    {
        CMutableTransaction tx;
        tx.vin.resize(1);
        tx.vin[0].prevout.n = 0;
        tx.vin[0].prevout.hash = InsecureRand256();
        tx.vin[0].scriptSig << OP_1;
        tx.vout.resize(1);
        tx.vout[0].nValue = 1*CENT;
        tx.vout[0].scriptPubKey = GetScriptForDestination(key.GetPubKey().GetID());

        AddOrphanTx(MakeTransactionRef(tx), i);
    }

    // ... and 50 that depend on other orphans:
    for (int i = 0; i < 50; i++)
    {
        CTransactionRef txPrev = RandomOrphan();

        CMutableTransaction tx;
        tx.vin.resize(1);
        tx.vin[0].prevout.n = 0;
        tx.vin[0].prevout.hash = txPrev->GetHash();
        tx.vout.resize(1);
        tx.vout[0].nValue = 1*CENT;
        tx.vout[0].scriptPubKey = GetScriptForDestination(key.GetPubKey().GetID());
        SignSignature(keystore, *txPrev, tx, 0, SIGHASH_ALL);

        AddOrphanTx(MakeTransactionRef(tx), i);
    }

    // This really-big orphan should be ignored:
    for (int i = 0; i < 10; i++)
    {
        CTransactionRef txPrev = RandomOrphan();

        CMutableTransaction tx;
        tx.vout.resize(1);
        tx.vout[0].nValue = 1*CENT;
        tx.vout[0].scriptPubKey = GetScriptForDestination(key.GetPubKey().GetID());
        tx.vin.resize(2777);
        for (unsigned int j = 0; j < tx.vin.size(); j++)
        {
            tx.vin[j].prevout.n = j;
            tx.vin[j].prevout.hash = txPrev->GetHash();
        }
        SignSignature(keystore, *txPrev, tx, 0, SIGHASH_ALL);
        // Re-use same signature for other inputs
        // (they don't have to be valid for this test)
        for (unsigned int j = 1; j < tx.vin.size(); j++)
            tx.vin[j].scriptSig = tx.vin[0].scriptSig;

        BOOST_CHECK(!AddOrphanTx(MakeTransactionRef(tx), i));
    }

    LOCK2(cs_main, g_cs_orphans);
    // Test EraseOrphansFor:
    for (NodeId i = 0; i < 3; i++)
    {
        size_t sizeBefore = mapOrphanTransactions.size();
        EraseOrphansFor(i);
        BOOST_CHECK(mapOrphanTransactions.size() < sizeBefore);
    }

    // Test LimitOrphanTxSize() function:
    LimitOrphanTxSize(40);
    BOOST_CHECK(mapOrphanTransactions.size() <= 40);
    LimitOrphanTxSize(10);
    BOOST_CHECK(mapOrphanTransactions.size() <= 10);
    LimitOrphanTxSize(0);
    LOCK(g_cs_orphans);
    BOOST_CHECK(mapOrphanTransactions.empty());
}

BOOST_AUTO_TEST_CASE(DoS_v2_orphans_are_keyed_by_witness_hash)
{
    LimitOrphanTxSize(0);
    const auto make = [](unsigned char signatureByte) {
        CMutableTransaction tx;
        tx.nVersion = 3;
        tx.nType = CTransaction::TxType::PQ;
        tx.sapData = nullopt;
        tx.vin.emplace_back(COutPoint(uint256S("42"), 0));
        tx.vout.emplace_back(COIN, pq::GetScript(pq::KeyID{}));
        pq::Payload payload;
        payload.version = 2;
        payload.mode = pq::TRANSFER;
        payload.authorizations.resize(1);
        payload.authorizations[0].signature.fill(signatureByte);
        tx.extraPayload = pq::EncodePayload(payload);
        return MakeTransactionRef(tx);
    };
    const CTransactionRef first = make(1);
    const CTransactionRef second = make(2);
    BOOST_REQUIRE(first->HasPQWitness());
    BOOST_REQUIRE(second->HasPQWitness());
    BOOST_REQUIRE(first->GetHash() == second->GetHash());
    BOOST_REQUIRE(first->GetWitnessHash() != second->GetWitnessHash());
    {
        LOCK(g_cs_orphans);
        BOOST_REQUIRE(AddOrphanTx(first, 1));
        BOOST_REQUIRE(AddOrphanTx(second, 2));
        BOOST_CHECK_EQUAL(mapOrphanTransactions.count(first->GetWitnessHash()), 1U);
        BOOST_CHECK_EQUAL(mapOrphanTransactions.count(second->GetWitnessHash()), 1U);
        BOOST_CHECK_EQUAL(mapOrphanTransactions.count(first->GetHash()), 0U);
    }
    LimitOrphanTxSize(0);
    BOOST_CHECK(mapOrphanTransactions.empty());
}

BOOST_AUTO_TEST_CASE(DoS_v2_recent_rejects_reset_before_witness_lookup)
{
    const auto make = [](unsigned char signatureByte) {
        CMutableTransaction tx;
        tx.nVersion = 3;
        tx.nType = CTransaction::TxType::PQ;
        tx.sapData = nullopt;
        tx.vin.emplace_back(COutPoint(uint256S("43"), 0));
        tx.vout.emplace_back(COIN, pq::GetScript(pq::KeyID{}));
        pq::Payload payload;
        payload.version = 2;
        payload.mode = pq::TRANSFER;
        payload.authorizations.resize(1);
        payload.authorizations[0].signature.fill(signatureByte);
        tx.extraPayload = pq::EncodePayload(payload);
        return CTransaction(tx);
    };
    const CTransaction first = make(1);
    const CTransaction second = make(2);
    BOOST_REQUIRE(first.HasPQWitness());
    BOOST_REQUIRE(first.GetHash() == second.GetHash());
    BOOST_REQUIRE(first.GetWitnessHash() != second.GetWitnessHash());
    LOCK(cs_main);
    const CBlockIndex* previousTip = chainActive.Tip();
    BOOST_REQUIRE(previousTip);
    CBlockIndex fakeTip;
    const uint256 fakeHash = uint256S("9001");
    fakeTip.phashBlock = &fakeHash;
    fakeTip.pprev = const_cast<CBlockIndex*>(previousTip);
    fakeTip.nHeight = previousTip->nHeight + 1;
    fakeTip.nTime = previousTip->nTime + 1;
    BOOST_REQUIRE(mapBlockIndex.emplace(fakeHash, &fakeTip).second);
    AddRecentlyRejectedTransaction(first);
    BOOST_CHECK(IsRecentlyRejectedTransaction(first));
    BOOST_CHECK(!IsRecentlyRejectedTransaction(second));
    chainActive.SetTip(&fakeTip);
    BOOST_CHECK(!IsRecentlyRejectedTransaction(first));
    AddRecentlyRejectedTransaction(first);
    BOOST_CHECK(IsRecentlyRejectedTransaction(first));
    chainActive.SetTip(const_cast<CBlockIndex*>(previousTip));
    mapBlockIndex.erase(fakeHash);
    BOOST_CHECK(!IsRecentlyRejectedTransaction(first));
}

BOOST_AUTO_TEST_CASE(DoS_v2_orphan_limits_and_inv_non_censorship)
{
    LimitOrphanTxSize(0);
    const auto make = [](const uint256& prevout, unsigned char signatureByte) {
        CMutableTransaction tx;
        tx.nVersion = 3;
        tx.nType = CTransaction::TxType::PQ;
        tx.sapData = nullopt;
        tx.vin.emplace_back(COutPoint(prevout, 0));
        tx.vout.emplace_back(COIN, pq::GetScript(pq::KeyID{}));
        pq::Payload payload;
        payload.version = 2;
        payload.mode = pq::TRANSFER;
        payload.authorizations.resize(1);
        payload.authorizations[0].signature.fill(signatureByte);
        tx.extraPayload = pq::EncodePayload(payload);
        return MakeTransactionRef(tx);
    };
    const auto first = make(uint256S("44"), 1);
    const auto second = make(uint256S("44"), 2);
    const auto third = make(uint256S("44"), 3);
    BOOST_REQUIRE(first->HasPQWitness());
    BOOST_REQUIRE(first->GetHash() == second->GetHash());
    {
        LOCK(g_cs_orphans);
        BOOST_REQUIRE(AddOrphanTx(first, 1));
        // One witness variant per (txid, peer), at most two per txid.
        BOOST_CHECK(!AddOrphanTx(make(uint256S("44"), 4), 1));
        BOOST_REQUIRE(AddOrphanTx(second, 2));
        BOOST_CHECK(!AddOrphanTx(third, 3));
        for (unsigned i = 0; i < DEFAULT_MAX_ORPHAN_TRANSACTIONS_PER_PEER; ++i) {
            const auto tx = make(ArithToUint256(arith_uint256(0x500 + i)), static_cast<unsigned char>(i + 10));
            BOOST_CHECK(AddOrphanTx(tx, 7));
        }
        const auto overLimit = make(ArithToUint256(arith_uint256(0x600)), 20);
        BOOST_CHECK(!AddOrphanTx(overLimit, 7));
    }
    {
        LOCK(cs_main);
        // A witness-keyed orphan must not suppress an INV for its txid, while
        // exact map keys (including non-witness txids) still short-circuit.
        BOOST_CHECK(!AlreadyHave(CInv(MSG_TX, first->GetHash())));
        BOOST_CHECK(AlreadyHave(CInv(MSG_TX, first->GetWitnessHash())));
    }
    CMutableTransaction plainM;
    plainM.vin.emplace_back(COutPoint(uint256S("55"), 0));
    plainM.vout.emplace_back(COIN, pq::GetScript(pq::KeyID{}));
    const auto plain = MakeTransactionRef(plainM);
    {
        LOCK(g_cs_orphans);
        BOOST_REQUIRE(AddOrphanTx(plain, 8));
    }
    {
        LOCK(cs_main);
        BOOST_CHECK(AlreadyHave(CInv(MSG_TX, plain->GetHash())));
    }
    LimitOrphanTxSize(0);
    BOOST_CHECK(mapOrphanTransactions.empty());
}

BOOST_AUTO_TEST_CASE(DoS_tiertwo_sync_state_thread_safety)
{
    g_tiertwo_sync_state.ResetData();

    constexpr int kThreads = 12;
    constexpr int kItersPerThread = 300000;
    std::array<uint256, 32> hashes{};
    for (size_t i = 0; i < hashes.size(); ++i) {
        hashes[i] = ArithToUint256(arith_uint256(i + 1));
    }

    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([t, &hashes]() {
            for (int i = 0; i < kItersPerThread; ++i) {
                const uint256& hash = hashes[(i + t) % hashes.size()];
                switch (i % 3) {
                case 0:
                    g_tiertwo_sync_state.AddedMasternodeList(hash);
                    if ((i & 1) == 0) g_tiertwo_sync_state.EraseSeenMNB(hash);
                    break;
                case 1:
                    g_tiertwo_sync_state.AddedMasternodeWinner(hash);
                    if ((i & 1) == 0) g_tiertwo_sync_state.EraseSeenMNW(hash);
                    break;
                default:
                    g_tiertwo_sync_state.AddedBudgetItem(hash);
                    if ((i & 1) == 0) g_tiertwo_sync_state.EraseSeenSyncBudget(hash);
                    break;
                }
                if ((i % 128) == 0) {
                    (void)g_tiertwo_sync_state.GetlastMasternodeList();
                    (void)g_tiertwo_sync_state.GetlastMasternodeWinner();
                    (void)g_tiertwo_sync_state.GetlastBudgetItem();
                }
            }
        });
    }

    for (auto& worker : workers) {
        worker.join();
    }

    g_tiertwo_sync_state.AddedMasternodeWinner(hashes[0]);
    BOOST_CHECK(g_tiertwo_sync_state.GetlastMasternodeWinner() > 0);
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_FIXTURE_TEST_SUITE(DoS_orphan_inv_tests, RegTestingSetup)

BOOST_AUTO_TEST_CASE(DoS_same_peer_v2_orphan_inv_does_not_reask)
{
    LimitOrphanTxSize(0);
    CConnman::Options options;
    options.nSendBufferMaxSize = 1000000;
    options.nReceiveFloodSize = 1000000;
    connman->Init(options);
    const auto* tip = WITH_LOCK(cs_main, return chainActive.Tip());
    BOOST_REQUIRE(tip);
    SetMockTime(tip->GetBlockTime());

    CNode peer1(9001, NODE_NETWORK, 0, INVALID_SOCKET,
        CAddress(LookupNumeric("198.51.100.1", 7777), NODE_NETWORK), 0, 0, "", true);
    CNode peer2(9002, NODE_NETWORK, 0, INVALID_SOCKET,
        CAddress(LookupNumeric("198.51.100.2", 7777), NODE_NETWORK), 0, 0, "", true);
    for (CNode* node : {&peer1, &peer2}) {
        peerLogic->InitializeNode(node);
        node->nVersion = PROTOCOL_VERSION;
        node->SetSendVersion(PROTOCOL_VERSION);
        node->nRecvVersion = PROTOCOL_VERSION;
        node->fSuccessfullyConnected = true;
    }
    struct Cleanup {
        PeerLogicValidation* logic;
        CNode* first;
        CNode* second;
        ~Cleanup()
        {
            LimitOrphanTxSize(0);
            bool update = false;
            logic->FinalizeNode(first->GetId(), update);
            logic->FinalizeNode(second->GetId(), update);
            SetMockTime(0);
        }
    } cleanup{peerLogic.get(), &peer1, &peer2};

    CMutableTransaction mtx;
    mtx.nVersion = 3;
    mtx.nType = CTransaction::PQ;
    mtx.sapData = nullopt;
    mtx.vin.emplace_back(COutPoint(uint256S("42"), 0));
    mtx.vout.emplace_back(COIN, pq::GetScript(pq::KeyID{}));
    pq::Payload payload;
    payload.version = 2;
    payload.mode = pq::TRANSFER;
    payload.authorizations.resize(1);
    payload.authorizations[0].signature.fill(1);
    mtx.extraPayload = pq::EncodePayload(payload);
    const CTransactionRef orphan = MakeTransactionRef(mtx);
    BOOST_REQUIRE(orphan->HasPQWitness());
    {
        LOCK(g_cs_orphans);
        BOOST_REQUIRE(AddOrphanTx(orphan, peer1.GetId()));
    }
    BOOST_REQUIRE(!IsInitialBlockDownload());

    const auto receive = [&](CNode& sender, const CDataStream& payload) {
        CMessageHeader header(Params().MessageStart(), NetMsgType::INV, payload.size());
        const uint256 checksum = Hash(payload.begin(), payload.end());
        std::copy_n(checksum.begin(), CMessageHeader::CHECKSUM_SIZE, header.pchChecksum);
        CDataStream wire(SER_NETWORK, PROTOCOL_VERSION);
        wire << header;
        CNetMessage message(Params().MessageStart(), SER_NETWORK, PROTOCOL_VERSION);
        BOOST_REQUIRE_EQUAL(message.readHeader(wire.data(), wire.size()), int(wire.size()));
        BOOST_REQUIRE_EQUAL(message.readData(payload.data(), payload.size()), int(payload.size()));
        {
            LOCK(sender.cs_vProcessMsg);
            sender.nProcessQueueSize += payload.size() + CMessageHeader::HEADER_SIZE;
            sender.vProcessMsg.push_back(std::move(message));
        }
        std::atomic<bool> interrupted{false};
        BOOST_REQUIRE(!sender.fPauseSend);
        peerLogic->ProcessMessages(&sender, interrupted);
        BOOST_CHECK(sender.vProcessMsg.empty());
        BOOST_CHECK(!sender.fDisconnect);
    };
    CDataStream inventory(SER_NETWORK, PROTOCOL_VERSION);
    inventory << std::vector<CInv>{CInv(MSG_TX, orphan->GetHash())};
    receive(peer1, inventory);
    {
        LOCK(peer1.cs_inventory);
        BOOST_CHECK(peer1.setAskFor.empty());
        BOOST_CHECK(peer1.mapAskFor.empty());
    }
    receive(peer1, inventory);
    {
        LOCK(peer1.cs_inventory);
        BOOST_CHECK(peer1.setAskFor.empty());
        BOOST_CHECK(peer1.mapAskFor.empty());
    }
    receive(peer2, inventory);
    {
        LOCK(peer2.cs_inventory);
        BOOST_CHECK_EQUAL(peer2.setAskFor.count(orphan->GetHash()), 1U);
        BOOST_CHECK(!peer2.mapAskFor.empty());
    }
    {
        LOCK(cs_mapAlreadyAskedFor);
        mapAlreadyAskedFor.erase(CInv(MSG_TX, orphan->GetHash()));
    }
}

BOOST_AUTO_TEST_SUITE_END()
