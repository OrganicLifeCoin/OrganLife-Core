// Copyright (c) 2026 The OrganicLife Coin developers
// Distributed under the MIT software license, see the accompanying file COPYING.

#include <wallet/test/wallet_test_fixture.h>
#include <wallet/pqkey.h>
#include <wallet/pqhd.h>
#include <wallet/rpcwallet.h>
#include <key_io.h>
#include <interfaces/wallet.h>
#include <pqtransaction.h>
#include <policy/policy.h>
#include <wallet/fees.h>
#include <validation.h>
#include <core_io.h>
#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
#include <pqshielded.h>
#include <streams.h>
#include <wallet/test/pqshielded_fixture.h>
#include <crypto/common.h>
#include <olc_pqsh_experiment.h>
#endif
#include <rpc/server.h>
#include <script/sign.h>
#include <boost/test/unit_test.hpp>
#include <algorithm>
#include <chrono>
#include <future>
#include <fstream>
#include <set>
#include <thread>
#if defined(__linux__) || defined(__APPLE__)
#include <sys/stat.h>
#endif

extern UniValue CallRPC(std::string args);

namespace {
const SecureString PASSPHRASE = "pq-test-passphrase";
const SecureString NEW_PASSPHRASE = "pq-test-new-passphrase";

struct DiskWallet : CWallet {
    using CWallet::CWallet;
    ~DiskWallet() { GetDBHandle().Flush(true); }
};

void EncryptTestWallet(CWallet& wallet)
{
    LOCK(wallet.cs_wallet);
    CKey key;
    key.MakeNewKey(true);
    BOOST_REQUIRE(wallet.AddKeyPubKey(key, key.GetPubKey()));
    BOOST_REQUIRE(wallet.EncryptWallet(PASSPHRASE));
}

UniValue CallPQRPC(const std::string& args)
{
    static unsigned int sequence = 0;
    return CallRPC(args + " " + (GetDataDir() / ("pq-rpc-backup-" + std::to_string(++sequence) + ".dat")).string());
}

struct RegisteredWallet : TestingSetup {
    DiskWallet m_wallet;
    explicit RegisteredWallet(const std::string& network = CBaseChainParams::REGTEST) : TestingSetup(network),
        m_wallet("pq-fixture", WalletDatabase::Create(GetDataDir() / "pq-fixture"))
    {
        gArgs.ForceSetArg("-createwalletbackups", "0");
        bool first_run;
        BOOST_REQUIRE_EQUAL(m_wallet.LoadWallet(first_run), DB_LOAD_OK);
        RegisterWalletRPCCommands(tableRPC);
        vpwallets.push_back(&m_wallet);
    }
    ~RegisteredWallet()
    {
        vpwallets.erase(std::find(vpwallets.begin(), vpwallets.end(), &m_wallet));
    }
};

struct RegisteredTestnetWallet : RegisteredWallet {
    RegisteredTestnetWallet() : RegisteredWallet(CBaseChainParams::TESTNET) {}
};

struct RegisteredMainnetWallet : RegisteredWallet {
    RegisteredMainnetWallet() : RegisteredWallet(CBaseChainParams::MAIN) {}
};

void CheckWrongNetworkLoad(CWallet& wallet, const std::string& other_network)
{
    const auto network = Params().NetworkIDString();
    SelectParams(other_network);
    CWallet loaded("wrong-network", WalletDatabase::CreateDummy());
    BOOST_CHECK_EQUAL(WalletBatch(wallet.GetDBHandle()).LoadWallet(&loaded), DB_CORRUPT);
    SelectParams(network);
}
#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
struct ShieldedActiveTip {
    CBlockIndex tip, parent;
    CBlockIndex* previous{chainActive.Tip()};
    const uint256 hash{uint256S("abc42")};
    ShieldedActiveTip() {
        tip.nHeight = pqshielded::ACTIVATION_HEIGHT;
        tip.pprev = previous;
        if (!Params().IsRegTestNet()) {
            parent.nHeight = tip.nHeight - 1;
            parent.nTime = 2000000000;
            tip.pprev = &parent;
            tip.nTime = parent.nTime + 1;
        }
        tip.phashBlock = &hash;
        BOOST_REQUIRE(mapBlockIndex.emplace(hash, &tip).second);
        chainActive.SetTip(&tip);
    }
    ~ShieldedActiveTip() { chainActive.SetTip(previous); mapBlockIndex.erase(hash); }
};
CTransactionRef ShieldedFixtureTransaction()
{
    // Authenticated note envelope only; this synthetic callback fixture has no valid proof.
    CMutableTransaction tx;
    tx.nVersion = 3; tx.nType = CTransaction::PQ; tx.sapData = nullopt;
    tx.vin.emplace_back(COutPoint(uint256S("01"), 0));
    pqshielded::Payload payload;
    payload.authorizations.resize(1);
    payload.statement.assign(pqshfixture::DEPOSIT_STATEMENT.begin(), pqshfixture::DEPOSIT_STATEMENT.end());
    payload.proof = {1};
    tx.extraPayload = pqshielded::EncodePayload(payload);
    return MakeTransactionRef(tx);
}

void LoadShieldedFixtureReceiver(CWallet& wallet)
{
    const auto& genesis = Params().GetConsensus().hashGenesisBlock;
    pqshwallet::Secret secret(pqshfixture::RECEIVER_SECRET.begin(), pqshfixture::RECEIVER_SECRET.end());
    pqshwallet::Record record;
    BOOST_REQUIRE(pqshwallet::Store(secret, {}, genesis, false, record));
    const auto id = pqshwallet::ID(record.recipient, genesis);
    BOOST_REQUIRE(WalletBatch(wallet.GetDBHandle()).WritePQShieldedReceiver(genesis, id, record));
    BOOST_REQUIRE(wallet.LoadPQShieldedReceiver(genesis, id, record));
}

std::vector<unsigned char> ShieldedStatement()
{
    CDataStream s(SER_NETWORK, 0);
    const std::array<unsigned char, 8> magic{{'O','L','C','S','H','L','D','0'}};
    const std::string id = "OLC-PQSH-offline-experiment-0000";
    s << magic;
    s.write(id.data(), id.size());
    s << uint32_t{0} << uint8_t{0} << uint8_t{0} << uint8_t{1};
    for (int i = 0; i < 5; ++i) s << uint64_t{1};
    s << uint32_t{2} << uint64_t{101} << uint64_t{0} << uint64_t{1};
    for (int j = 0; j < 5; ++j) s << uint64_t{2};
    s << uint32_t{8 + pqshielded::ENVELOPE_SIZE} << uint32_t{0} << uint32_t{1};
    std::array<unsigned char, pqshielded::ENVELOPE_SIZE> envelope{};
    s.write(reinterpret_cast<const char*>(envelope.data()), envelope.size());
    return {s.begin(), s.end()};
}
bool WaitForShieldedPreparation(CWallet& wallet, CTransactionRef& tx, std::string& reason)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(180);
    do {
        const auto begin = std::chrono::steady_clock::now();
        bool done;
        { LOCK(cs_main); done = wallet.CollectPQShieldedProof(*pcoinsTip, tx, reason); }
        BOOST_CHECK(std::chrono::steady_clock::now() - begin < std::chrono::seconds(2));
        if (done || (reason != "Shielded proof is still running" && reason != "Shielded proof cancelled; worker is still running")) return done;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    } while (std::chrono::steady_clock::now() < deadline);
    BOOST_FAIL("Shielded proof worker did not complete within test deadline");
    return false;
}

void CheckTestnetShieldedDeposit(CWallet& wallet)
{
    ShieldedActiveTip active;
    std::string reason, address;
    pqshwallet::Recipient receiver;
    pq::KeyID id;
    pqshielded::RecordUndo undo;
    CMutableTransaction tx;
    tx.nVersion = 3;
    tx.nType = CTransaction::PQ;
    tx.sapData = nullopt;
    tx.vin.emplace_back(uint256S("abc987"), 0);
    {
        LOCK(cs_main);
        BOOST_REQUIRE(pqshwallet::Available());
        BOOST_REQUIRE(wallet.GeneratePQShieldedReceiver(receiver, reason));
        BOOST_CHECK_EQUAL(pqshwallet::EncodeAddress(receiver).substr(0, 10), "olcshtest1");
        BOOST_REQUIRE(wallet.GeneratePQAddress(address));
        BOOST_REQUIRE(pq::DecodeAddress(address, Params().NetworkIDString(), id));
        pcoinsTip->AddCoin(tx.vin[0].prevout, Coin(CTxOut(COIN, pq::GetScript(id)), 1, false, false), false);
        BOOST_REQUIRE(!wallet.StartPQShieldedProof(*pcoinsTip, tx, {}, {{receiver, COIN - 2*CENT}}, 2*CENT, reason));
        BOOST_REQUIRE(pqshielded::BeginBlock(*pcoinsTip, Params(), active.tip.nHeight, undo, active.parent.nTime, 0));
        BOOST_REQUIRE_MESSAGE(wallet.StartPQShieldedProof(*pcoinsTip, tx, {}, {{receiver, COIN - 2*CENT}}, 2*CENT, reason), reason);
    }
    CTransactionRef prepared;
    BOOST_REQUIRE_MESSAGE(WaitForShieldedPreparation(wallet, prepared, reason), reason);
    const auto signedHex = CallRPC("signshieldedexperiment " + EncodeHexTx(*prepared));
    CMutableTransaction signedTx;
    BOOST_REQUIRE(DecodeHexTx(signedTx, signedHex.get_str()));
    CAmount balance = 0;
    const std::vector<CTxOut> prevouts{CTxOut(COIN, pq::GetScript(id))};
    const CTransaction payment(signedTx);
    BOOST_REQUIRE_MESSAGE(pqshielded::VerifyExperiment(payment, prevouts, Params(), balance, reason), reason);
    BOOST_CHECK_EQUAL(balance, 2*CENT - COIN);
    BOOST_CHECK_LE(RelayFloor(payment, payment.GetTotalSize()), 2*CENT);
    auto other = CreateChainParams(CBaseChainParams::MAIN);
    BOOST_CHECK(!pqshielded::VerifyExperiment(payment, prevouts, *other, balance, reason));
    wallet.CancelPQShieldedProof();
    LOCK(cs_main);
    BOOST_REQUIRE(pqshielded::RestoreChanges(*pcoinsTip, undo));
}

void CheckMainnetShieldedDisabled(CWallet& wallet)
{
    ShieldedActiveTip active;
    std::string reason, address;
    pqshwallet::Recipient receiver;
    pq::KeyID id;
    pqshielded::RecordUndo undo;
    CMutableTransaction tx;
    tx.nVersion = 3;
    tx.nType = CTransaction::PQ;
    tx.sapData = nullopt;
    tx.vin.emplace_back(uint256S("abc987"), 0);
    {
        LOCK(cs_main);
        BOOST_CHECK(!pqshwallet::Available());
        BOOST_CHECK(!wallet.GeneratePQShieldedReceiver(receiver, reason));
        pqshwallet::Secret secret;
        BOOST_REQUIRE(pqshwallet::Generate(secret, receiver));
        BOOST_REQUIRE(wallet.GeneratePQAddress(address));
        BOOST_REQUIRE(pq::DecodeAddress(address, Params().NetworkIDString(), id));
        pcoinsTip->AddCoin(tx.vin[0].prevout, Coin(CTxOut(COIN, pq::GetScript(id)), 1, false, false), false);
        BOOST_REQUIRE(!wallet.StartPQShieldedProof(*pcoinsTip, tx, {}, {{receiver, COIN - 2*CENT}}, 2*CENT, reason));
        BOOST_REQUIRE(pqshielded::BeginBlock(*pcoinsTip, Params(), active.tip.nHeight, undo, active.parent.nTime, 0));
        BOOST_CHECK(!wallet.StartPQShieldedProof(*pcoinsTip, tx, {}, {{receiver, COIN - 2*CENT}}, 2*CENT, reason));
        BOOST_CHECK_THROW(pqshielded::RequirePool(*pcoinsTip), std::ios_base::failure);
    }
}
#endif
} // namespace

BOOST_FIXTURE_TEST_SUITE(pqmainnet_wallet_tests, RegisteredMainnetWallet)
#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
BOOST_AUTO_TEST_CASE(mainnet_shielded_deposit) { CheckMainnetShieldedDisabled(m_wallet); }
#endif

BOOST_AUTO_TEST_CASE(mainnet_backed_addresses_and_operator_credentials)
{
    EncryptTestWallet(m_wallet);
    BOOST_REQUIRE(m_wallet.Unlock(PASSPHRASE));
    const auto backup = GetDataDir() / "mainnet-address.dat";
    const auto created = CallRPC("getnewpqaddress " + backup.string());
    const auto address = created["address"].get_str();
    BOOST_CHECK_EQUAL(address.substr(0, 7), "olcpq1p");
    BOOST_CHECK(created["payable"].get_bool());
    BOOST_CHECK(fs::is_regular_file(backup));
    pq::KeyID id, wrongNetwork;
    BOOST_REQUIRE(pq::DecodeAddress(address, "main", id));
    BOOST_CHECK(!pq::DecodeAddress(address, "test", wrongNetwork));
    BOOST_CHECK(!pq::DecodeAddress(address, "regtest", wrongNetwork));
    mldsa44::Key key;
    BOOST_CHECK(m_wallet.GetPQKey(id, key, false));
    BOOST_CHECK(m_wallet.IsPQMine(CTxOut(COIN, pq::GetScript(id))));

    mldsa44::PublicKey operatorKey{};
    std::string reason, credential;
    BOOST_REQUIRE_MESSAGE(m_wallet.PreparePQOperator(GetDataDir() / "mainnet-operator.dat", operatorKey, reason), reason);
    BOOST_REQUIRE_MESSAGE(m_wallet.ExportPQOperatorConfig(operatorKey, credential, reason), reason);
    mldsa44::Key imported;
    BOOST_REQUIRE(pqwallet::DecodeOperatorConfig(credential, "main", Params().GetConsensus().hashGenesisBlock, imported, reason));
    BOOST_CHECK(imported.GetPublicKey() == operatorKey);
    BOOST_CHECK(!pqwallet::DecodeOperatorConfig(credential, "test", Params().GetConsensus().hashGenesisBlock, imported, reason));
    BOOST_REQUIRE(m_wallet.Lock());
    BOOST_CHECK_EQUAL(CallRPC("listpqaddresses")["addresses"].size(), 1U);
    BOOST_CHECK(!m_wallet.GetPQKey(id, key, true));
    BOOST_CHECK(!m_wallet.ExportPQOperatorConfig(operatorKey, credential, reason));
}


BOOST_AUTO_TEST_CASE(mainnet_consolidation_mixes_large_outputs_with_small_batch)
{
    std::string address;
    BOOST_REQUIRE(m_wallet.GeneratePQAddress(address));
    pq::KeyID id;
    BOOST_REQUIRE(pq::DecodeAddress(address, Params().NetworkIDString(), id));
    const CBlockIndex* tip = WITH_LOCK(cs_main, return chainActive.Tip());
    BOOST_REQUIRE(tip);
    const CWalletTx::Confirmation confirmed(CWalletTx::Status::CONFIRMED,
        tip->nHeight, tip->GetBlockHash(), 0);
    CMutableTransaction source;
    source.vin.emplace_back(uint256S("1234"), 0);
    for (int i = 0; i < 16; ++i)
        source.vout.emplace_back(COIN, pq::GetScript(id));
    for (int i = 0; i < 2; ++i)
        source.vout.emplace_back(1000 * COIN, pq::GetScript(id));
    const CTransactionRef sourceRef = MakeTransactionRef(source);
    {
        LOCK2(cs_main, m_wallet.cs_wallet);
        m_wallet.SetLastBlockProcessed(tip);
        BOOST_REQUIRE(m_wallet.AddToWalletIfInvolvingMe(sourceRef, confirmed, true));
        for (uint32_t i = 0; i < sourceRef->vout.size(); ++i)
            pcoinsTip->AddCoin(COutPoint(sourceRef->GetHash(), i),
                               Coin(sourceRef->vout[i], tip->nHeight, false, false), false);
    }
    CTransactionRef tx;
    CAmount fee = 0;
    std::string reason;
    BOOST_REQUIRE_MESSAGE(m_wallet.CreatePQConsolidation(0, tx, fee, reason), reason);
    BOOST_REQUIRE(tx);
    BOOST_CHECK_EQUAL(tx->vin.size(), 16U);
    BOOST_REQUIRE_EQUAL(tx->vout.size(), 1U);
    CAmount sum = 0;
    bool usedLarge = false;
    for (const auto& input : tx->vin) {
        BOOST_REQUIRE(input.prevout.hash == sourceRef->GetHash());
        BOOST_REQUIRE_LT(input.prevout.n, sourceRef->vout.size());
        sum += sourceRef->vout[input.prevout.n].nValue;
        if (sourceRef->vout[input.prevout.n].nValue >= 1000 * COIN) usedLarge = true;
    }
    BOOST_CHECK(usedLarge);
    BOOST_CHECK_GT(fee, 0);
    BOOST_CHECK_LE(fee, sum / 100);
    BOOST_CHECK_EQUAL(tx->vout.front().nValue, sum - fee);
    BOOST_CHECK(tx->vout.front().scriptPubKey == pq::GetScript(id));
}

BOOST_AUTO_TEST_CASE(mainnet_explicit_consolidation_allows_fee_above_one_percent)
{
    std::string address;
    BOOST_REQUIRE(m_wallet.GeneratePQAddress(address));
    pq::KeyID id;
    BOOST_REQUIRE(pq::DecodeAddress(address, Params().NetworkIDString(), id));
    const CBlockIndex* tip = WITH_LOCK(cs_main, return chainActive.Tip());
    BOOST_REQUIRE(tip);
    const CWalletTx::Confirmation confirmed(CWalletTx::Status::CONFIRMED,
        tip->nHeight, tip->GetBlockHash(), 0);
    CMutableTransaction source;
    source.vin.emplace_back(uint256S("1234"), 0);
    for (int i = 0; i < 2; ++i)
        source.vout.emplace_back(COIN, pq::GetScript(id));
    const CTransactionRef sourceRef = MakeTransactionRef(source);
    {
        LOCK2(cs_main, m_wallet.cs_wallet);
        m_wallet.SetLastBlockProcessed(tip);
        BOOST_REQUIRE(m_wallet.AddToWalletIfInvolvingMe(sourceRef, confirmed, true));
        for (uint32_t i = 0; i < sourceRef->vout.size(); ++i)
            pcoinsTip->AddCoin(COutPoint(sourceRef->GetHash(), i),
                               Coin(sourceRef->vout[i], tip->nHeight, false, false), false);
    }
    CTransactionRef tx;
    CAmount fee = 0;
    std::string reason;
    BOOST_CHECK(!m_wallet.CreatePQConsolidation(0, tx, fee, reason));
    BOOST_CHECK(!tx);
    BOOST_CHECK(!reason.empty());
    BOOST_REQUIRE_MESSAGE(m_wallet.CreatePQConsolidation(0, tx, fee, reason, true), reason);
    BOOST_REQUIRE(tx);
    BOOST_CHECK_EQUAL(tx->vin.size(), 2U);
    BOOST_CHECK_GT(fee, 2 * COIN / 100);
    BOOST_CHECK_LE(fee, maxTxFee);
    BOOST_CHECK_EQUAL(tx->vout.front().nValue, 2 * COIN - fee);
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_CASE(pqhd_known_answers_and_authenticated_counters)
{
    pqhd::Bytes entropy(32), master(32, 7), restored;
    SecureString phrase, expected;
    for (int i = 0; i < 23; ++i) expected += "abandon ";
    expected += "art";
    BOOST_REQUIRE(pqhd::Encode(entropy, phrase));
    BOOST_CHECK(phrase == expected);
    BOOST_REQUIRE(pqhd::Decode(phrase, restored));
    BOOST_CHECK(restored == entropy);
    pqhd::State state;
    state.genesis = uint256S("01");
    const auto child = pqhd::Derive(entropy, state.genesis, pqhd::RECEIVE, 0);
    BOOST_CHECK_EQUAL(HexStr(child), "76b562bef12e6df1bbe547c79edd0be4d33c7b7188b455234f2ca54fb8abc773");
    BOOST_CHECK(pqhd::Derive(entropy, state.genesis, pqhd::CHANGE, 0) != child);
    BOOST_CHECK(pqhd::Derive(entropy, state.genesis, pqhd::OPERATOR, 0) != child);
    BOOST_CHECK_EQUAL(pqhd::Derive(entropy, state.genesis, pqhd::SHIELDED, 0).size(), 104U);
    BOOST_CHECK(pqhd::Derive(entropy, uint256S("02"), pqhd::RECEIVE, 0) != child);
    BOOST_CHECK(pqhd::Derive(entropy, state.genesis, pqhd::RECEIVE, 1) != child);
    BOOST_REQUIRE(pqhd::Seal(entropy, master, state));
    BOOST_REQUIRE(pqhd::Open(state, master, restored));
    BOOST_CHECK(restored == entropy);
    ++state.next[0];
    BOOST_CHECK(!pqhd::Open(state, master, restored));
    BOOST_CHECK(restored.empty());
    --state.next[0];
    state.nonce[0] ^= 1;
    BOOST_CHECK(!pqhd::Open(state, master, restored));
}

BOOST_FIXTURE_TEST_SUITE(pqwallet_tests, RegisteredWallet)
BOOST_AUTO_TEST_CASE(rescan_after_aborted_pqhd_resets_abort_flag)
{
    EncryptTestWallet(m_wallet);
    BOOST_REQUIRE(m_wallet.Unlock(PASSPHRASE));
    const auto phrase = GetDataDir() / "rescan-aborted-phrase.txt";
    pqhd::Bytes entropy;
    BOOST_REQUIRE(pqhd::PhraseFile(phrase, false, entropy));
    {
        WalletRescanReserver reserver(&m_wallet);
        BOOST_REQUIRE(reserver.reserve());
        m_wallet.AbortRescan();
        pqhd::Counters counts{};
        std::string reason;
        BOOST_CHECK(!m_wallet.SetupPQHD(phrase, true, 2, counts, reason, &reserver));
        BOOST_CHECK(reason.find("aborted") != std::string::npos);
        BOOST_CHECK(counts == pqhd::Counters{});
        BOOST_CHECK(!m_wallet.HasPQHD());
        BOOST_CHECK(m_wallet.IsAbortingRescan());
    }
    BOOST_CHECK(m_wallet.IsAbortingRescan());
    UniValue result;
    BOOST_REQUIRE_NO_THROW(result = CallRPC("rescanblockchain 0"));
    BOOST_CHECK_EQUAL(result["start_height"].get_int(), 0);
    BOOST_CHECK_EQUAL(result["stop_height"].get_int(), WITH_LOCK(cs_main, return chainActive.Height()));
    BOOST_CHECK(!m_wallet.IsAbortingRescan());
    BOOST_CHECK(!m_wallet.IsScanning());
}

BOOST_AUTO_TEST_CASE(hd_cancel_rotation_and_reload)
{
    EncryptTestWallet(m_wallet);
    BOOST_REQUIRE(m_wallet.Unlock(PASSPHRASE));
    const auto old_master = m_wallet.GetEncryptionKey();
    pqhd::State hd;
    hd.genesis = Params().GetConsensus().hashGenesisBlock;
    const pqhd::Bytes entropy(32, 7);
    BOOST_REQUIRE(pqhd::Seal(entropy, old_master, hd));
    BOOST_REQUIRE(m_wallet.LoadPQHD(hd));
    std::string first, second, change;
    BOOST_REQUIRE(m_wallet.GeneratePQAddress(first));
    BOOST_REQUIRE(m_wallet.GeneratePQAddress(second));
    BOOST_REQUIRE(m_wallet.ErasePQAddress(first));
    for (unsigned i = 0; i < 21; ++i) {
        std::string candidate;
        BOOST_REQUIRE(m_wallet.GeneratePQAddress(candidate, true));
        if (i == 0) change = candidate;
        BOOST_CHECK_EQUAL(candidate, change);
        BOOST_REQUIRE(m_wallet.ErasePQAddress(candidate));
    }
#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
    std::string reason;
    pqshwallet::Recipient receiver;
    bool called = false;
    BOOST_CHECK(!m_wallet.GeneratePQShieldedReceiver(receiver, reason, [&] { called = true; return false; }));
    BOOST_CHECK(called);
#endif
    BOOST_REQUIRE(m_wallet.ChangeWalletPassphrase(PASSPHRASE, NEW_PASSPHRASE));
    BOOST_CHECK(m_wallet.GetEncryptionKey() != old_master);
    pqhd::State disk;
    BOOST_REQUIRE(BerkeleyBatch(m_wallet.GetDBHandle()).Read(std::string("pqhd1"), disk));
    BOOST_CHECK_EQUAL(disk.next[pqhd::RECEIVE], 2U);
    BOOST_CHECK_EQUAL(disk.next[pqhd::CHANGE], 0U);
    BOOST_CHECK_EQUAL(disk.next[pqhd::SHIELDED], 0U);
    pqhd::Bytes restored;
    BOOST_CHECK(!pqhd::Open(disk, old_master, restored));
    BOOST_REQUIRE(pqhd::Open(disk, m_wallet.GetEncryptionKey(), restored));
    BOOST_CHECK(restored == entropy);
    mldsa44::Key key;
    BOOST_REQUIRE(m_wallet.GetPQKey(second, key));
    BOOST_REQUIRE(m_wallet.Lock());
    BOOST_REQUIRE(m_wallet.ChangeWalletPassphrase(NEW_PASSPHRASE, PASSPHRASE));
    BOOST_CHECK(m_wallet.IsLocked());
    BOOST_REQUIRE(m_wallet.Unlock(PASSPHRASE));
    std::string reused;
    BOOST_REQUIRE(m_wallet.GeneratePQAddress(reused, true));
    BOOST_CHECK_EQUAL(change, reused);
#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
    pqshwallet::Recipient firstReceiver{}, secondReceiver{}, regenerated{};
    std::string receiverReason;
    BOOST_REQUIRE_MESSAGE(m_wallet.GeneratePQShieldedReceiver(firstReceiver, receiverReason), receiverReason);
    BOOST_REQUIRE_MESSAGE(m_wallet.GeneratePQShieldedReceiver(secondReceiver, receiverReason), receiverReason);
    BOOST_REQUIRE(m_wallet.ErasePQShieldedReceiver(secondReceiver, receiverReason));
    pqhd::State erasedState;
    BOOST_REQUIRE(BerkeleyBatch(m_wallet.GetDBHandle()).Read(std::string("pqhd1"), erasedState));
    BOOST_CHECK_EQUAL(erasedState.next[pqhd::SHIELDED], 1U);
    BOOST_REQUIRE(m_wallet.ErasePQShieldedReceiver(firstReceiver, receiverReason));
    BOOST_REQUIRE(BerkeleyBatch(m_wallet.GetDBHandle()).Read(std::string("pqhd1"), erasedState));
    BOOST_CHECK_EQUAL(erasedState.next[pqhd::SHIELDED], 0U);
    BOOST_CHECK(!m_wallet.ErasePQShieldedReceiver(firstReceiver, receiverReason));
    BOOST_CHECK(!receiverReason.empty());
    BOOST_CHECK(m_wallet.GetPQShieldedReceivers().empty());
    BOOST_REQUIRE_MESSAGE(m_wallet.GeneratePQShieldedReceiver(regenerated, receiverReason), receiverReason);
    BOOST_CHECK(regenerated == firstReceiver);
#endif
}

BOOST_AUTO_TEST_CASE(authenticated_master_key_rewrap)
{
    EncryptTestWallet(m_wallet);
    const auto original = m_wallet.mapMasterKeys.begin()->second;
    BOOST_CHECK_EQUAL(original.nDerivationMethod, 2U);
    BOOST_CHECK_EQUAL(original.vchSalt.size(), 16U);
    const SecureString replacement("new test passphrase");
    BOOST_CHECK(!m_wallet.ChangeWalletPassphrase(replacement, PASSPHRASE));
    BOOST_REQUIRE(m_wallet.ChangeWalletPassphrase(PASSPHRASE, replacement));
    BOOST_CHECK(m_wallet.mapMasterKeys.begin()->second.vchSalt != original.vchSalt);
    BOOST_CHECK(!m_wallet.Unlock(PASSPHRASE));
    BOOST_REQUIRE(m_wallet.Unlock(replacement, true));
    BOOST_CHECK(m_wallet.fWalletUnlockStaking.load());
    BOOST_REQUIRE(m_wallet.Lock());
    BOOST_CHECK(!m_wallet.fWalletUnlockStaking.load());
    m_wallet.mapMasterKeys.begin()->second.vchCryptedKey.back() ^= 1;
    BOOST_CHECK(!m_wallet.Unlock(replacement));
}

BOOST_AUTO_TEST_CASE(add_to_wallet_updates_v2_witness_for_same_txid)
{
    std::string address;
    BOOST_REQUIRE(m_wallet.GeneratePQAddress(address));
    pq::KeyID id;
    BOOST_REQUIRE(pq::DecodeAddress(address, Params().NetworkIDString(), id));
    const auto make = [&](unsigned char marker) {
        CMutableTransaction mtx;
        mtx.nVersion = 3;
        mtx.nType = CTransaction::TxType::PQ;
        mtx.sapData = nullopt;
        mtx.vin.emplace_back(COutPoint(uint256S("42"), 0));
        mtx.vout.emplace_back(COIN, pq::GetScript(id));
        pq::Payload payload;
        payload.version = 2;
        payload.mode = pq::TRANSFER;
        payload.authorizations.resize(1);
        payload.authorizations[0].signature.fill(marker);
        mtx.extraPayload = pq::EncodePayload(payload);
        BOOST_REQUIRE(mtx.extraPayload && !mtx.extraPayload->empty());
        return CTransaction(mtx);
    };
    const CTransaction first = make(1);
    const CTransaction second = make(2);
    BOOST_REQUIRE(first.HasPQWitness());
    BOOST_REQUIRE(second.HasPQWitness());
    BOOST_REQUIRE(first.GetHash() == second.GetHash());
    BOOST_REQUIRE(first.GetWitnessHash() != second.GetWitnessHash());

    const CTransactionRef firstRef = MakeTransactionRef(first);
    const CTransactionRef secondRef = MakeTransactionRef(second);
    BOOST_REQUIRE(m_wallet.AddToWallet(CWalletTx(&m_wallet, firstRef)));
    const CWalletTx* stored = m_wallet.GetWalletTx(first.GetHash());
    BOOST_REQUIRE(stored);
    BOOST_CHECK(stored->tx->GetWitnessHash() == first.GetWitnessHash());
    BOOST_REQUIRE(m_wallet.AddToWallet(CWalletTx(&m_wallet, secondRef)));
    stored = m_wallet.GetWalletTx(first.GetHash());
    BOOST_REQUIRE(stored);
    BOOST_CHECK(stored->tx->GetWitnessHash() == second.GetWitnessHash());

    CWallet loaded("v2-witness-loaded", WalletDatabase::CreateDummy());
    BOOST_REQUIRE_EQUAL(WalletBatch(m_wallet.GetDBHandle()).LoadWallet(&loaded), DB_LOAD_OK);
    const CWalletTx* restored = loaded.GetWalletTx(first.GetHash());
    BOOST_REQUIRE(restored);
    BOOST_CHECK(restored->tx->GetWitnessHash() == second.GetWitnessHash());
}

BOOST_AUTO_TEST_CASE(consolidation_merges_subthreshold_outputs)
{
    std::string address;
    BOOST_REQUIRE(m_wallet.GeneratePQAddress(address));
    pq::KeyID id;
    BOOST_REQUIRE(pq::DecodeAddress(address, Params().NetworkIDString(), id));
    const CBlockIndex* tip = WITH_LOCK(cs_main, return chainActive.Tip());
    BOOST_REQUIRE(tip);
    const CWalletTx::Confirmation confirmed(CWalletTx::Status::CONFIRMED,
        tip->nHeight, tip->GetBlockHash(), 0);
    CMutableTransaction source;
    source.vin.emplace_back(uint256S("1234"), 0);
    source.vout.emplace_back(6 * COIN, pq::GetScript(id));
    source.vout.emplace_back(6 * COIN, pq::GetScript(id));
    const CTransactionRef sourceRef = MakeTransactionRef(source);
    {
        LOCK2(cs_main, m_wallet.cs_wallet);
        m_wallet.SetLastBlockProcessed(tip);
        BOOST_REQUIRE(m_wallet.AddToWalletIfInvolvingMe(sourceRef, confirmed, true));
        for (uint32_t i = 0; i < sourceRef->vout.size(); ++i)
            pcoinsTip->AddCoin(COutPoint(sourceRef->GetHash(), i),
                               Coin(sourceRef->vout[i], tip->nHeight, false, false), false);
    }
    CTransactionRef tx;
    CAmount fee = 0;
    std::string reason;
    BOOST_REQUIRE_MESSAGE(m_wallet.CreatePQConsolidation(10 * COIN, tx, fee, reason), reason);
    BOOST_REQUIRE(tx);
    BOOST_CHECK_EQUAL(tx->vin.size(), 2U);
    BOOST_REQUIRE_EQUAL(tx->vout.size(), 1U);
    BOOST_CHECK(tx->vout[0].scriptPubKey == pq::GetScript(id));
    BOOST_CHECK_EQUAL(tx->vout[0].nValue + fee, 12 * COIN);
    BOOST_CHECK_GT(fee, 0);
}

BOOST_AUTO_TEST_CASE(shielded_receiver_key_records_are_never_ignored)
{
    BOOST_CHECK(WalletBatch::IsKeyType("pqshreceiver0"));
    BOOST_REQUIRE(BerkeleyBatch(m_wallet.GetDBHandle()).Write(
        std::make_pair(std::string("pqshreceiver0"), uint256S("01")), uint8_t{0}));
    CWallet loaded("shielded-unsupported-key", WalletDatabase::CreateDummy());
    BOOST_CHECK_EQUAL(WalletBatch(m_wallet.GetDBHandle()).LoadWallet(&loaded), DB_CORRUPT);
}

#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
BOOST_AUTO_TEST_CASE(shielded_native_request_encoding_matches_private_abi_and_bounds)
{
    LOCK(cs_main);
    ShieldedActiveTip active;
    LoadShieldedFixtureReceiver(m_wallet);
    const auto tx = ShieldedFixtureTransaction();
    pqshielded::Payload receipt;
    BOOST_REQUIRE(pqshielded::DecodePayload(*tx, receipt));
    pqshielded::RecordChanges changes;
    pqshielded::RecordUndo undo;
    std::string reason;
    BOOST_REQUIRE(pqshielded::PreparePoolTransition(*pcoinsTip, receipt.statement, changes, reason));
    BOOST_REQUIRE(pqshielded::ApplyChanges(*pcoinsTip, changes, undo));
    m_wallet.SetLastBlockProcessed(&active.tip);
    BOOST_REQUIRE(m_wallet.AddToWalletIfInvolvingMe(tx, {CWalletTx::CONFIRMED, active.tip.nHeight, active.hash, 0}, true));
    std::vector<pqshwallet::Spend> spends;
    BOOST_REQUIRE(m_wallet.GetPQShieldedSpends(*pcoinsTip, {COutPoint(tx->GetHash(), 0)}, spends, reason));
    const auto root = spends[0].witness.root;
    const auto occupied = spends[0].witness.occupied;
    const std::vector<pqshwallet::Output> outputs{{spends[0].note.recipient, 99}};
    pqshwallet::Secret request;
    BOOST_REQUIRE_MESSAGE(pqshwallet::EncodeRequest(1, root, occupied, 0, 0, 1, {7,8}, spends, outputs, request, reason), reason);
    pqshwallet::Secret expected{'O','L','C','S','H','W','0','0',1};
    const auto number = [&](uint64_t value, size_t size) {
        const auto offset = expected.size(); expected.resize(offset + size);
        if (size == 4) WriteLE32(expected.data() + offset, value);
        else WriteLE64(expected.data() + offset, value);
    };
    for (auto word : root) number(word, 8);
    number(occupied,4); number(0,8); number(0,8); number(1,8); number(2,4);
    expected.insert(expected.end(), {7,8,1});
    expected.insert(expected.end(), spends[0].secret.begin(), spends[0].secret.end());
    expected.insert(expected.end(), spends[0].note.plaintext.begin(), spends[0].note.plaintext.end());
    number(spends[0].witness.index,4);
    for (const auto& digest : spends[0].witness.path) for (auto word : digest) number(word,8);
    expected.push_back(1);
    expected.insert(expected.end(), outputs[0].recipient.begin(), outputs[0].recipient.end()); number(99,8);
    BOOST_CHECK(request == expected);
    const auto reject = [&](uint8_t action, CAmount deposit, CAmount withdrawal, CAmount fee,
                            const pqshielded::Bytes& effects, const std::vector<pqshwallet::Spend>& inputs,
                            const std::vector<pqshwallet::Output>& recipients) {
        request = {1};
        BOOST_CHECK(!pqshwallet::EncodeRequest(action, root, occupied, deposit, withdrawal, fee, effects, inputs, recipients, request, reason));
        BOOST_CHECK(request.empty()); BOOST_CHECK(!reason.empty());
    };
    reject(3,0,0,1,{},spends,outputs);
    reject(1,0,0,-1,{},spends,outputs);
    reject(1,0,0,pqshielded::MAX_AMOUNT,{},spends,outputs);
    reject(1,0,0,2,{},spends,outputs);
    reject(1,1,0,1,{},spends,outputs);
    reject(1,0,0,1,{}, {}, outputs);
    reject(1,0,0,1,{}, {spends[0],spends[0]}, outputs);
    reject(1,0,0,1,{},spends,{});
    reject(1,0,0,1,{},spends,{outputs[0],outputs[0],outputs[0]});
    reject(1,0,0,1,{},spends,{{outputs[0].recipient,0}});
    reject(1,0,0,1,pqshielded::Bytes(4096),spends,outputs);
    auto bad = spends;
    bad[0].secret.pop_back(); reject(1,0,0,1,{},bad,outputs);
    bad = spends; bad[0].note.plaintext.pop_back(); reject(1,0,0,1,{},bad,outputs);
    bad = spends; bad[0].witness.index = occupied; reject(1,0,0,1,{},bad,outputs);
    bad = spends; bad[0].witness.root[0] ^= 1; reject(1,0,0,1,{},bad,outputs);
    bad = spends; bad[0].witness.path[0][0] = UINT64_C(0xffffffff00000001); reject(1,0,0,1,{},bad,outputs);
    BOOST_REQUIRE(pqshwallet::EncodeRequest(0, root, occupied, 100, 0, 1, {}, {}, outputs, request, reason));
    BOOST_REQUIRE(pqshwallet::EncodeRequest(2, root, occupied, 0, 99, 1, {}, spends, {}, request, reason));
    BOOST_REQUIRE(pqshielded::RestoreChanges(*pcoinsTip, undo));
}

BOOST_AUTO_TEST_CASE(shielded_background_statement_must_match_requested_public_fields)
{
    pqshielded::PublicStatement expected;
    expected.action = 1; expected.root = {1,2,3,4,5}; expected.occupied = 7; expected.fee = 1;
    expected.nullifiers = {{6,7,8,9,10}}; expected.commitments.resize(1);
    auto actual = expected;
    actual.commitments[0] = {11,12,13,14,15};
    BOOST_REQUIRE(pqshwallet::MatchesRequest(expected,actual));
    for (int field = 0; field < 8; ++field) {
        auto bad = actual;
        switch (field) {
        case 0: ++bad.action; break;
        case 1: ++bad.root[0]; break;
        case 2: ++bad.occupied; break;
        case 3: ++bad.deposit; break;
        case 4: ++bad.withdrawal; break;
        case 5: ++bad.fee; break;
        case 6: ++bad.nullifiers[0][0]; break;
        case 7: bad.commitments.clear(); break;
        }
        BOOST_CHECK(!pqshwallet::MatchesRequest(expected,bad));
    }
}

BOOST_AUTO_TEST_CASE(shielded_incoming_view_is_explicit_and_never_grants_spending)
{
    LOCK(cs_main);
    LoadShieldedFixtureReceiver(m_wallet);
    const auto tx = ShieldedFixtureTransaction();
    EncryptTestWallet(m_wallet);
    BOOST_CHECK(!m_wallet.SetPQIncomingView(true));
    BOOST_CHECK(m_wallet.PQIncomingValues(*tx).empty());
    BOOST_REQUIRE(m_wallet.Unlock(PASSPHRASE));
    BOOST_REQUIRE(m_wallet.SetPQIncomingView(true));
    BOOST_REQUIRE(m_wallet.Lock());
    BOOST_CHECK(m_wallet.InvolvesPQShielded(*tx));
    BOOST_CHECK_EQUAL(m_wallet.PQIncomingValues(*tx).at(0), 100);
    std::vector<pqshwallet::Note> notes;
    std::string reason;
    BOOST_CHECK(!m_wallet.FindPQShieldedNotes(*tx, notes, reason));
    BOOST_REQUIRE(m_wallet.Unlock(PASSPHRASE, true));
    BOOST_CHECK(!m_wallet.SetPQIncomingView(true));
    BOOST_CHECK(m_wallet.InvolvesPQShielded(*tx));
    BOOST_CHECK(!m_wallet.FindPQShieldedNotes(*tx, notes, reason));
    BOOST_REQUIRE(m_wallet.SetPQIncomingView(false));
    BOOST_CHECK(!m_wallet.InvolvesPQShielded(*tx));
    BOOST_CHECK(m_wallet.PQIncomingValues(*tx).empty());
}

BOOST_AUTO_TEST_CASE(shielded_spend_snapshots_require_current_owned_unspent_unlocked_notes)
{
    LOCK(cs_main);
    LoadShieldedFixtureReceiver(m_wallet);
    const auto tx = ShieldedFixtureTransaction();
    const COutPoint owned(tx->GetHash(), 0);
    std::vector<pqshwallet::Spend> spends;
    std::string reason;
    m_wallet.TransactionAddedToMempool(tx);
    BOOST_CHECK(!m_wallet.GetPQShieldedSpends(*pcoinsTip, {owned}, spends, reason));
    ShieldedActiveTip active;
    pqshielded::Payload payload;
    BOOST_REQUIRE(pqshielded::DecodePayload(*tx, payload));
    pqshielded::RecordChanges changes;
    pqshielded::RecordUndo undo;
    BOOST_REQUIRE(pqshielded::PreparePoolTransition(*pcoinsTip, payload.statement, changes, reason));
    BOOST_REQUIRE(pqshielded::ApplyChanges(*pcoinsTip, changes, undo));
    BOOST_CHECK(!m_wallet.GetPQShieldedSpends(*pcoinsTip, {owned}, spends, reason));
    m_wallet.SetLastBlockProcessed(&active.tip);
    BOOST_REQUIRE(m_wallet.AddToWalletIfInvolvingMe(tx, {CWalletTx::CONFIRMED, active.tip.nHeight, active.hash, 0}, true));
    BOOST_REQUIRE_MESSAGE(m_wallet.GetPQShieldedSpends(*pcoinsTip, {owned}, spends, reason), reason);
    BOOST_REQUIRE_EQUAL(spends.size(), 1U);
    BOOST_CHECK(spends[0].note.outpoint == owned);
    BOOST_CHECK(spends[0].note.plaintext == pqshwallet::Secret(pqshfixture::NOTE.begin(), pqshfixture::NOTE.end()));
    BOOST_CHECK(spends[0].secret == pqshwallet::Secret(pqshfixture::RECEIVER_SECRET.begin(), pqshfixture::RECEIVER_SECRET.end()));
    BOOST_CHECK_EQUAL(spends[0].witness.index, 0U);
    BOOST_CHECK_EQUAL(spends[0].witness.occupied, 1U);
    BOOST_CHECK(spends[0].witness.root == pqshielded::RequirePool(*pcoinsTip).frontier.Root());
    for (const auto& selection : {std::vector<COutPoint>{}, std::vector<COutPoint>{owned, owned},
                                 std::vector<COutPoint>{owned, owned, owned},
                                 std::vector<COutPoint>{COutPoint(uint256S("bad"), 0)}}) {
        BOOST_CHECK(!m_wallet.GetPQShieldedSpends(*pcoinsTip, selection, spends, reason));
        BOOST_CHECK(spends.empty());
    }
    EncryptTestWallet(m_wallet);
    BOOST_CHECK(!m_wallet.GetPQShieldedSpends(*pcoinsTip, {owned}, spends, reason));
    BOOST_REQUIRE(m_wallet.Unlock(PASSPHRASE, true));
    BOOST_CHECK(!m_wallet.GetPQShieldedSpends(*pcoinsTip, {owned}, spends, reason));
    BOOST_REQUIRE(m_wallet.Unlock(PASSPHRASE));
    BOOST_REQUIRE(m_wallet.GetPQShieldedSpends(*pcoinsTip, {owned}, spends, reason));
    SelectParams(CBaseChainParams::MAIN);
    BOOST_CHECK(!m_wallet.GetPQShieldedSpends(*pcoinsTip, {owned}, spends, reason));
    BOOST_CHECK(spends.empty());
    SelectParams(CBaseChainParams::REGTEST);
    {
        CWallet restored("shielded-spend-restored", WalletDatabase::CreateDummy());
        BOOST_REQUIRE_EQUAL(WalletBatch(m_wallet.GetDBHandle()).LoadWallet(&restored), DB_LOAD_OK);
        BOOST_REQUIRE(restored.Unlock(PASSPHRASE));
        restored.SetLastBlockProcessed(&active.tip);
        BOOST_REQUIRE(restored.GetPQShieldedSpends(*pcoinsTip, {owned}, spends, reason));
        BOOST_CHECK_EQUAL(spends[0].note.value, 100);
    }
    CDataStream nkey(SER_DISK, 0); nkey << uint8_t{'n'} << spends[0].note.nullifier;
    const pqshielded::Bytes spent_key(nkey.begin(), nkey.end());
    pcoinsTip->SetPQShieldedRecord(spent_key, pqshielded::Bytes{1});
    BOOST_CHECK(!m_wallet.GetPQShieldedSpends(*pcoinsTip, {owned}, spends, reason));
    BOOST_CHECK(spends.empty());
    pcoinsTip->SetPQShieldedRecord(spent_key, nullopt);
    // Synthetic pending withdrawal exercises the same public mempool reservation.
    CDataStream statement(SER_NETWORK, 0);
    statement.write(reinterpret_cast<const char*>(payload.statement.data()), 44);
    statement << uint8_t{2} << uint8_t{1} << uint8_t{0};
    const auto pool = pqshielded::RequirePool(*pcoinsTip);
    BOOST_REQUIRE(m_wallet.GetPQShieldedSpends(*pcoinsTip, {owned}, spends, reason));
    statement << pool.frontier.Root() << pool.frontier.Count() << uint64_t{0} << uint64_t{99} << uint64_t{1} << spends[0].note.nullifier;
    statement << uint32_t{8} << uint32_t{0} << uint32_t{0};
    pqshielded::Payload pending;
    pending.statement.assign(statement.begin(), statement.end()); pending.proof = {1};
    CMutableTransaction withdrawal;
    withdrawal.nVersion = 3; withdrawal.nType = CTransaction::PQ; withdrawal.sapData = nullopt;
    withdrawal.extraPayload = pqshielded::EncodePayload(pending);
    pq::KeyID destination{};
    withdrawal.vout.emplace_back(99, pq::GetScript(destination));
    const auto spender = MakeTransactionRef(withdrawal);
    TestMemPoolEntryHelper entry;
    BOOST_REQUIRE(mempool.addUnchecked(spender->GetHash(), entry.Fee(1).FromTx(*spender)));
    BOOST_CHECK(!m_wallet.GetPQShieldedSpends(*pcoinsTip, {owned}, spends, reason));
    BOOST_CHECK(spends.empty());
    mempool.removeRecursive(*spender, MemPoolRemovalReason::REORG);
    BOOST_REQUIRE(m_wallet.GetPQShieldedSpends(*pcoinsTip, {owned}, spends, reason));
    CDataStream tree_key(SER_DISK, 0); tree_key << uint8_t{'t'} << uint8_t{0} << uint32_t{0};
    const pqshielded::Bytes key(tree_key.begin(), tree_key.end());
    pqshielded::Bytes original;
    BOOST_REQUIRE(pcoinsTip->GetPQShieldedRecord(key, original));
    pcoinsTip->SetPQShieldedRecord(key, pqshielded::Bytes(39));
    BOOST_CHECK(!m_wallet.GetPQShieldedSpends(*pcoinsTip, {owned}, spends, reason));
    BOOST_CHECK(spends.empty());
    pcoinsTip->SetPQShieldedRecord(key, original);
    BOOST_REQUIRE(pqshielded::RestoreChanges(*pcoinsTip, undo));
    BOOST_CHECK(!m_wallet.GetPQShieldedSpends(*pcoinsTip, {owned}, spends, reason));
    BOOST_CHECK(spends.empty());
}
BOOST_AUTO_TEST_CASE(shielded_native_wallet_snapshot_proves_real_offline_transfer_and_change)
{
    // Synthetic trusted deposit receipt/pool, not node funding or chain admission.
    std::vector<pqshwallet::Spend> spends;
    pqshwallet::Recipient recipient{};
    std::string reason;
    ShieldedActiveTip active;
    {
        LOCK(cs_main);
        LoadShieldedFixtureReceiver(m_wallet);
        BOOST_REQUIRE(m_wallet.GeneratePQShieldedReceiver(recipient, reason));
        const auto tx = ShieldedFixtureTransaction();
        pqshielded::Payload payload;
        BOOST_REQUIRE(pqshielded::DecodePayload(*tx, payload));
        pqshielded::RecordChanges changes;
        pqshielded::RecordUndo undo;
        BOOST_REQUIRE(pqshielded::PreparePoolTransition(*pcoinsTip, payload.statement, changes, reason));
        BOOST_REQUIRE(pqshielded::ApplyChanges(*pcoinsTip, changes, undo));
        m_wallet.SetLastBlockProcessed(&active.tip);
        BOOST_REQUIRE(m_wallet.AddToWalletIfInvolvingMe(tx, {CWalletTx::CONFIRMED, active.tip.nHeight, active.hash, 0}, true));
        BOOST_REQUIRE(m_wallet.GetPQShieldedSpends(*pcoinsTip, {COutPoint(tx->GetHash(), 0)}, spends, reason));
    }
    pqshwallet::Secret request{'O','L','C','S','H','W','0','0'};
    const auto append = [&](uint64_t value, size_t size) {
        const auto offset = request.size(); request.resize(offset + size);
        if (size == 4) WriteLE32(request.data() + offset, value);
        else WriteLE64(request.data() + offset, value);
    };
    const auto digest = [&](const pqshielded::Digest& value) { for (auto word : value) append(word, 8); };
    request.push_back(1); digest(spends[0].witness.root); append(spends[0].witness.occupied, 4);
    append(0, 8); append(0, 8); append(1, 8); append(0, 4);
    request.push_back(1);
    request.insert(request.end(), spends[0].secret.begin(), spends[0].secret.end());
    request.insert(request.end(), spends[0].note.plaintext.begin(), spends[0].note.plaintext.end());
    append(spends[0].witness.index, 4);
    for (const auto& sibling : spends[0].witness.path) digest(sibling);
    request.push_back(2);
    request.insert(request.end(), recipient.begin(), recipient.end()); append(90, 8);
    const auto change = spends[0].note.recipient;
    request.insert(request.end(), change.begin(), change.end()); append(9, 8);
    pqshielded::Payload payment;
    payment.statement.resize(OLC_PQSH_EXPERIMENT_MAX_STATEMENT_BYTES);
    payment.proof.resize(OLC_PQSH_EXPERIMENT_MAX_PROOF_BYTES);
    size_t statement_size = 0, proof_size = 0;
    // Expensive proof generation runs without wallet or chain locks.
    BOOST_REQUIRE_EQUAL(olc_pqsh_prove_payment(request.data(), request.size(), payment.statement.data(), payment.statement.size(),
                                            &statement_size, payment.proof.data(), payment.proof.size(), &proof_size), 1);
    payment.statement.resize(statement_size); payment.proof.resize(proof_size);
    BOOST_REQUIRE_EQUAL(olc_pqsh_verify_experiment(payment.statement.data(), payment.statement.size(), payment.proof.data(), payment.proof.size()), 1);
    request.clear(); spends.clear();
    CMutableTransaction transfer;
    transfer.nVersion = 3; transfer.nType = CTransaction::PQ; transfer.sapData = nullopt;
    transfer.extraPayload = pqshielded::EncodePayload(payment);
    const auto tx = MakeTransactionRef(transfer);
    {
        LOCK(cs_main);
        std::vector<pqshwallet::Note> notes;
        BOOST_REQUIRE(m_wallet.FindPQShieldedNotes(*tx, notes, reason));
        BOOST_REQUIRE_EQUAL(notes.size(), 2U);
        BOOST_CHECK_EQUAL(notes[0].value + notes[1].value, 99);
        pqshielded::RecordChanges changes;
        pqshielded::RecordUndo undo;
        BOOST_REQUIRE(pqshielded::PreparePoolTransition(*pcoinsTip, payment.statement, changes, reason));
        BOOST_REQUIRE(pqshielded::ApplyChanges(*pcoinsTip, changes, undo));
        BOOST_REQUIRE(m_wallet.AddToWalletIfInvolvingMe(tx, {CWalletTx::CONFIRMED, active.tip.nHeight, active.hash, 0}, true));
        const std::vector<COutPoint> reverse{COutPoint(tx->GetHash(), 1), COutPoint(tx->GetHash(), 0)};
        BOOST_REQUIRE(m_wallet.GetPQShieldedSpends(*pcoinsTip, reverse, spends, reason));
        BOOST_REQUIRE_EQUAL(spends.size(), 2U);
        BOOST_CHECK_EQUAL(spends[0].note.value, 9);
        BOOST_CHECK_EQUAL(spends[1].note.value, 90);
        BOOST_CHECK_EQUAL(spends[0].witness.index, 2U);
        BOOST_CHECK_EQUAL(spends[1].witness.index, 1U);
        BOOST_CHECK(spends[0].witness.root == spends[1].witness.root);
        CWallet restored("shielded-transfer-restored", WalletDatabase::CreateDummy());
        BOOST_REQUIRE_EQUAL(WalletBatch(m_wallet.GetDBHandle()).LoadWallet(&restored), DB_LOAD_OK);
        restored.SetLastBlockProcessed(&active.tip);
        BOOST_REQUIRE(restored.GetPQShieldedSpends(*pcoinsTip, reverse, spends, reason));
        BOOST_CHECK_EQUAL(spends[0].note.value + spends[1].note.value, 99);
    }
    // Prove both selected positions, including the partial right-edge subtree.
    request = pqshwallet::Secret{'O','L','C','S','H','W','0','0'};
    request.push_back(2); digest(spends[0].witness.root); append(spends[0].witness.occupied, 4);
    append(0, 8); append(98, 8); append(1, 8); append(0, 4); request.push_back(2);
    for (const auto& spend : spends) {
        request.insert(request.end(), spend.secret.begin(), spend.secret.end());
        request.insert(request.end(), spend.note.plaintext.begin(), spend.note.plaintext.end());
        append(spend.witness.index, 4);
        for (const auto& sibling : spend.witness.path) digest(sibling);
    }
    request.push_back(0);
    payment.statement.resize(OLC_PQSH_EXPERIMENT_MAX_STATEMENT_BYTES);
    payment.proof.resize(OLC_PQSH_EXPERIMENT_MAX_PROOF_BYTES);
    BOOST_REQUIRE_EQUAL(olc_pqsh_prove_payment(request.data(), request.size(), payment.statement.data(), payment.statement.size(),
                                            &statement_size, payment.proof.data(), payment.proof.size(), &proof_size), 1);
    payment.statement.resize(statement_size); payment.proof.resize(proof_size);
    BOOST_REQUIRE_EQUAL(olc_pqsh_verify_experiment(payment.statement.data(), payment.statement.size(), payment.proof.data(), payment.proof.size()), 1);
    pqshwallet::Secret{}.swap(request);
    {
        LOCK(cs_main);
        const std::vector<COutPoint> selected{spends[0].note.outpoint, spends[1].note.outpoint};
        pqshielded::RecordChanges changes;
        pqshielded::RecordUndo undo;
        BOOST_REQUIRE(pqshielded::PreparePoolTransition(*pcoinsTip, payment.statement, changes, reason));
        BOOST_REQUIRE(pqshielded::ApplyChanges(*pcoinsTip, changes, undo));
        BOOST_CHECK_EQUAL(pqshielded::RequirePool(*pcoinsTip).balance, 0);
        BOOST_CHECK(!m_wallet.GetPQShieldedSpends(*pcoinsTip, selected, spends, reason));
        BOOST_CHECK(spends.empty());
        BOOST_REQUIRE(pqshielded::RestoreChanges(*pcoinsTip, undo));
        BOOST_REQUIRE(m_wallet.GetPQShieldedSpends(*pcoinsTip, selected, spends, reason));
        BOOST_CHECK_EQUAL(spends[0].note.value + spends[1].note.value, 99);
    }
}

BOOST_AUTO_TEST_CASE(shielded_background_proof_reserves_revalidates_and_cancels)
{
    ShieldedActiveTip active;
    const auto receipt = ShieldedFixtureTransaction();
    const COutPoint owned(receipt->GetHash(), 0);
    pqshwallet::Recipient recipient{};
    pqshielded::RecordUndo undo;
    std::string reason;
    CMutableTransaction skeleton;
    skeleton.nVersion = 3; skeleton.nType = CTransaction::PQ; skeleton.sapData = nullopt;
    const auto start = [&] {
        LOCK(cs_main);
        return m_wallet.StartPQShieldedProof(*pcoinsTip, skeleton, {owned}, {{recipient,99}}, 1, reason);
    };
    {
        LOCK(cs_main);
        LoadShieldedFixtureReceiver(m_wallet);
        BOOST_REQUIRE(m_wallet.GeneratePQShieldedReceiver(recipient, reason));
        pqshielded::Payload payload;
        BOOST_REQUIRE(pqshielded::DecodePayload(*receipt, payload));
        pqshielded::RecordChanges changes;
        BOOST_REQUIRE(pqshielded::PreparePoolTransition(*pcoinsTip, payload.statement, changes, reason));
        BOOST_REQUIRE(pqshielded::ApplyChanges(*pcoinsTip, changes, undo));
        m_wallet.SetLastBlockProcessed(&active.tip);
        BOOST_REQUIRE(m_wallet.AddToWalletIfInvolvingMe(receipt, {CWalletTx::CONFIRMED, active.tip.nHeight, active.hash, 0}, true));
    }
    // The Rust recipient decoder rejects malformed ML-KEM coefficients before proving.
    auto invalid_recipient = recipient;
    invalid_recipient[40] = 0xff; invalid_recipient[41] = 0xff;
    {
        LOCK(cs_main);
        BOOST_REQUIRE(m_wallet.StartPQShieldedProof(*pcoinsTip, skeleton, {owned}, {{invalid_recipient,99}}, 1, reason));
    }
    CTransactionRef failed;
    BOOST_CHECK(!WaitForShieldedPreparation(m_wallet, failed, reason)); BOOST_CHECK(!failed);
    BOOST_CHECK_EQUAL(reason, "Shielded proof failed or the prover was busy");
    BOOST_REQUIRE_MESSAGE(start(), reason);
    BOOST_CHECK(!start());
    {
        LOCK(cs_main);
        std::vector<pqshwallet::Note> notes;
        std::vector<pqshwallet::Spend> spends;
        BOOST_REQUIRE(m_wallet.GetPQShieldedNotes(*pcoinsTip, notes, reason));
        BOOST_REQUIRE_EQUAL(notes.size(), 1U);
        BOOST_CHECK(notes[0].proving); BOOST_CHECK(!notes[0].pending_spend);
        BOOST_CHECK(!m_wallet.GetPQShieldedSpends(*pcoinsTip, {owned}, spends, reason));
    }
    CTransactionRef prepared;
    const auto poll = [&] {
        const auto begin = std::chrono::steady_clock::now();
        bool done;
        { LOCK(cs_main); done = m_wallet.CollectPQShieldedProof(*pcoinsTip, prepared, reason); }
        // No proof work or waits in polling; the generous bound is not a benchmark.
        BOOST_CHECK(std::chrono::steady_clock::now() - begin < std::chrono::seconds(2));
        return done;
    };
    BOOST_CHECK(!poll()); BOOST_CHECK(!prepared);
    pqshielded::RecordUndo advanced_undo;
    {
        LOCK(cs_main);
        pqshielded::Payload old;
        BOOST_REQUIRE(pqshielded::DecodePayload(*receipt, old));
        const auto pool = pqshielded::RequirePool(*pcoinsTip);
        CDataStream statement(SER_NETWORK,0);
        statement.write(reinterpret_cast<const char*>(old.statement.data()),44);
        statement << uint8_t{0} << uint8_t{0} << uint8_t{1} << pool.frontier.Root() << pool.frontier.Count();
        statement << uint64_t{2} << uint64_t{0} << uint64_t{1} << pqshielded::Digest{7,8,9,10,11};
        statement << uint32_t{8 + pqshielded::ENVELOPE_SIZE} << uint32_t{0} << uint32_t{1};
        std::array<unsigned char,pqshielded::ENVELOPE_SIZE> envelope{};
        statement.write(reinterpret_cast<const char*>(envelope.data()),envelope.size());
        pqshielded::RecordChanges changes;
        BOOST_REQUIRE(pqshielded::PreparePoolTransition(*pcoinsTip, {statement.begin(),statement.end()}, changes, reason));
        BOOST_REQUIRE(pqshielded::ApplyChanges(*pcoinsTip, changes, advanced_undo));
    }
    BOOST_REQUIRE_MESSAGE(WaitForShieldedPreparation(m_wallet, prepared, reason), reason);
    pqshielded::Payload proved;
    BOOST_REQUIRE(pqshielded::DecodePayload(*prepared, proved));
    BOOST_CHECK(proved.authorizations.empty());
    BOOST_REQUIRE_EQUAL(olc_pqsh_verify_experiment(proved.statement.data(), proved.statement.size(), proved.proof.data(), proved.proof.size()), 1);
    pqshielded::Bytes bound;
    CAmount balance;
    BOOST_REQUIRE(pqshielded::BindStatement(*prepared, {}, Params(), proved.statement, bound, balance, reason));
    BOOST_CHECK(bound == proved.statement); BOOST_CHECK_EQUAL(balance, 1);
    { LOCK(cs_main); BOOST_REQUIRE(pqshielded::RestoreChanges(*pcoinsTip, advanced_undo)); }
    BOOST_CHECK(!start()); // A ready proof keeps its reservation until handoff/commit or cancel.
    m_wallet.CancelPQShieldedProof();
    BOOST_CHECK(!poll()); BOOST_CHECK(!prepared);
    BOOST_REQUIRE(start());
    m_wallet.CancelPQShieldedProof();
    BOOST_CHECK(!poll()); BOOST_CHECK(!prepared);
    BOOST_CHECK(!WaitForShieldedPreparation(m_wallet, prepared, reason));
    BOOST_CHECK(!prepared);
    // Destructor joins a running value-owned request without any wallet callback.
    {
        auto temporary = std::make_unique<CWallet>("shielded-worker-unload", WalletDatabase::CreateDummy());
        BOOST_REQUIRE_EQUAL(WalletBatch(m_wallet.GetDBHandle()).LoadWallet(temporary.get()), DB_LOAD_OK);
        temporary->SetLastBlockProcessed(&active.tip);
        {
            LOCK(cs_main);
            BOOST_REQUIRE(temporary->StartPQShieldedProof(*pcoinsTip, skeleton, {owned}, {{recipient,99}}, 1, reason));
        }
        temporary.reset();
    }
    { LOCK(cs_main); BOOST_REQUIRE(pqshielded::RestoreChanges(*pcoinsTip, undo)); }
}

BOOST_AUTO_TEST_CASE(shielded_background_proof_rejects_spends_reorgs_expired_roots_and_lock_cycles)
{
    ShieldedActiveTip active;
    const auto receipt = ShieldedFixtureTransaction();
    const COutPoint owned(receipt->GetHash(), 0);
    pqshwallet::Recipient recipient{};
    pqshielded::RecordUndo deposit_undo;
    pqshielded::Digest nullifier{};
    std::string reason;
    CMutableTransaction skeleton;
    skeleton.nVersion = 3; skeleton.nType = CTransaction::PQ; skeleton.sapData = nullopt;
    {
        LOCK(cs_main);
        LoadShieldedFixtureReceiver(m_wallet);
        BOOST_REQUIRE(m_wallet.GeneratePQShieldedReceiver(recipient, reason));
        pqshielded::Payload payload;
        BOOST_REQUIRE(pqshielded::DecodePayload(*receipt, payload));
        pqshielded::RecordChanges changes;
        BOOST_REQUIRE(pqshielded::PreparePoolTransition(*pcoinsTip, payload.statement, changes, reason));
        BOOST_REQUIRE(pqshielded::ApplyChanges(*pcoinsTip, changes, deposit_undo));
        m_wallet.SetLastBlockProcessed(&active.tip);
        BOOST_REQUIRE(m_wallet.AddToWalletIfInvolvingMe(receipt, {CWalletTx::CONFIRMED, active.tip.nHeight, active.hash, 0}, true));
        std::vector<pqshwallet::Spend> spends;
        BOOST_REQUIRE(m_wallet.GetPQShieldedSpends(*pcoinsTip, {owned}, spends, reason));
        nullifier = spends[0].note.nullifier;
    }
    const auto start = [&] {
        LOCK(cs_main);
        return m_wallet.StartPQShieldedProof(*pcoinsTip, skeleton, {owned}, {{recipient,99}}, 1, reason);
    };
    CTransactionRef prepared;
    BOOST_REQUIRE(start());
    {
        LOCK(cs_main); LOCK(m_wallet.cs_wallet);
        m_wallet.mapWallet.at(owned.hash).m_confirm.hashBlock = uint256S("bad123");
    }
    BOOST_CHECK(!WaitForShieldedPreparation(m_wallet, prepared, reason));
    BOOST_CHECK(!prepared); BOOST_CHECK_EQUAL(reason, "Selected shielded note changed; prepare again");
    { LOCK(m_wallet.cs_wallet); m_wallet.mapWallet.at(owned.hash).m_confirm.hashBlock = active.hash; }
    BOOST_REQUIRE(start());
    CDataStream nkey(SER_DISK, 0); nkey << uint8_t{'n'} << nullifier;
    const pqshielded::Bytes key(nkey.begin(), nkey.end());
    { LOCK(cs_main); pcoinsTip->SetPQShieldedRecord(key, pqshielded::Bytes{1}); }
    BOOST_CHECK(!WaitForShieldedPreparation(m_wallet, prepared, reason));
    BOOST_CHECK(!prepared); BOOST_CHECK_EQUAL(reason, "Selected shielded note changed; prepare again");
    { LOCK(cs_main); pcoinsTip->SetPQShieldedRecord(key, nullopt); }
    BOOST_REQUIRE(start());
    CTransactionRef pending;
    {
        LOCK(cs_main);
        pqshielded::Payload old;
        BOOST_REQUIRE(pqshielded::DecodePayload(*receipt, old));
        const auto pool = pqshielded::RequirePool(*pcoinsTip);
        CDataStream statement(SER_NETWORK,0);
        statement.write(reinterpret_cast<const char*>(old.statement.data()),44);
        statement << uint8_t{2} << uint8_t{1} << uint8_t{0} << pool.frontier.Root() << pool.frontier.Count();
        statement << uint64_t{0} << uint64_t{99} << uint64_t{1} << nullifier;
        statement << uint32_t{8} << uint32_t{0} << uint32_t{0};
        pqshielded::Payload payload; payload.statement.assign(statement.begin(),statement.end()); payload.proof = {1};
        CMutableTransaction spender = skeleton;
        spender.vout.emplace_back(99,pq::GetScript(pq::KeyID{}));
        spender.extraPayload = pqshielded::EncodePayload(payload);
        pending = MakeTransactionRef(spender);
        TestMemPoolEntryHelper entry;
        BOOST_REQUIRE(mempool.addUnchecked(pending->GetHash(),entry.Fee(1).FromTx(*pending)));
    }
    BOOST_CHECK(!WaitForShieldedPreparation(m_wallet, prepared, reason));
    BOOST_CHECK(!prepared); BOOST_CHECK_EQUAL(reason,"Selected shielded note changed; prepare again");
    { LOCK(cs_main); mempool.removeRecursive(*pending,MemPoolRemovalReason::REORG); }
    BOOST_REQUIRE(start());
    pqshielded::RecordUndo anchors_undo;
    {
        LOCK(cs_main);
        auto pool = pqshielded::RequirePool(*pcoinsTip);
        // Synthetic public frontier advancement expires the captured root, no chain admission claim.
        for (size_t i = 0; i < pqshielded::MAX_ANCHORS; ++i) {
            BOOST_REQUIRE(pool.frontier.Append({i + 100,2,3,4,5}));
            pool.anchors.push_back({pool.frontier.Root(), pool.frontier.Count()});
            if (pool.anchors.size() > pqshielded::MAX_ANCHORS) pool.anchors.erase(pool.anchors.begin());
        }
        CDataStream encoded(SER_DISK,0); encoded << pool;
        BOOST_REQUIRE(pqshielded::ApplyChanges(*pcoinsTip, {{{'s'}, pqshielded::Bytes(encoded.begin(),encoded.end())}}, anchors_undo));
    }
    BOOST_CHECK(!WaitForShieldedPreparation(m_wallet, prepared, reason));
    BOOST_CHECK(!prepared); BOOST_CHECK_EQUAL(reason, "bad-shielded-anchor");
    { LOCK(cs_main); BOOST_REQUIRE(pqshielded::RestoreChanges(*pcoinsTip, anchors_undo)); }
    EncryptTestWallet(m_wallet);
    BOOST_CHECK(!start());
    BOOST_REQUIRE(m_wallet.Unlock(PASSPHRASE, true)); BOOST_CHECK(!start());
    BOOST_REQUIRE(m_wallet.Unlock(PASSPHRASE)); BOOST_REQUIRE(start());
    BOOST_REQUIRE(m_wallet.Lock()); BOOST_REQUIRE(m_wallet.Unlock(PASSPHRASE));
    BOOST_CHECK(!WaitForShieldedPreparation(m_wallet, prepared, reason)); BOOST_CHECK(!prepared);
    BOOST_CHECK(reason == "No shielded proof job" || reason == "Shielded proof cancelled");
    BOOST_REQUIRE(start());
    BOOST_REQUIRE(m_wallet.Unlock(PASSPHRASE, true)); BOOST_REQUIRE(m_wallet.Unlock(PASSPHRASE));
    BOOST_CHECK(!WaitForShieldedPreparation(m_wallet, prepared, reason)); BOOST_CHECK(!prepared);
    BOOST_CHECK(reason == "No shielded proof job" || reason == "Shielded proof cancelled");
    BOOST_REQUIRE(start());
    { LOCK(cs_main); BOOST_REQUIRE(pqshielded::RestoreChanges(*pcoinsTip, deposit_undo)); }
    BOOST_CHECK(!WaitForShieldedPreparation(m_wallet, prepared, reason)); BOOST_CHECK(!prepared);
}

BOOST_AUTO_TEST_CASE(shielded_background_deposit_rechecks_funding_and_withdrawal_binds_outputs)
{
    ShieldedActiveTip active;
    std::string reason, address;
    pqshwallet::Recipient recipient{};
    CMutableTransaction deposit;
    deposit.nVersion = 3; deposit.nType = CTransaction::PQ; deposit.sapData = nullopt;
    const COutPoint funding(uint256S("abcd789"),0);
    pqshielded::RecordUndo init_undo;
    {
        LOCK(cs_main);
        BOOST_REQUIRE(m_wallet.GeneratePQShieldedReceiver(recipient, reason));
        BOOST_REQUIRE(m_wallet.GeneratePQAddress(address));
        pq::KeyID id;
        BOOST_REQUIRE(pq::DecodeAddress(address, "regtest", id));
        pcoinsTip->AddCoin(funding, Coin(CTxOut(101, pq::GetScript(id)), active.tip.nHeight - 1, false, false), false);
        BOOST_REQUIRE(pqshielded::BeginBlock(*pcoinsTip, Params(), active.tip.nHeight, init_undo));
        deposit.vin.emplace_back(funding);
        BOOST_REQUIRE(m_wallet.StartPQShieldedProof(*pcoinsTip, deposit, {}, {{recipient,100}}, 1, reason));
    }
    CTransactionRef prepared;
    BOOST_REQUIRE_MESSAGE(WaitForShieldedPreparation(m_wallet, prepared, reason), reason);
    pqshielded::Payload payload;
    BOOST_REQUIRE(pqshielded::DecodePayload(*prepared, payload));
    BOOST_REQUIRE_EQUAL(payload.authorizations.size(), 1U);
    BOOST_REQUIRE_EQUAL(olc_pqsh_verify_experiment(payload.statement.data(), payload.statement.size(), payload.proof.data(), payload.proof.size()), 1);
    pqshielded::RecordUndo note_undo;
    {
        LOCK(cs_main);
        pqshielded::RecordChanges changes;
        BOOST_REQUIRE(pqshielded::PreparePoolTransition(*pcoinsTip, payload.statement, changes, reason));
        BOOST_REQUIRE(pqshielded::ApplyChanges(*pcoinsTip, changes, note_undo));
        m_wallet.SetLastBlockProcessed(&active.tip);
        // Synthetic receipt confirmation, not signed node admission or a rescan.
        BOOST_REQUIRE(m_wallet.AddToWalletIfInvolvingMe(prepared, {CWalletTx::CONFIRMED, active.tip.nHeight, active.hash, 0}, true));
    }
    const COutPoint owned(prepared->GetHash(),0);
    m_wallet.CancelPQShieldedProof();
    CMutableTransaction withdrawal;
    withdrawal.nVersion = 3; withdrawal.nType = CTransaction::PQ; withdrawal.sapData = nullopt;
    pq::KeyID destination{};
    withdrawal.vout.emplace_back(99, pq::GetScript(destination));
    { LOCK(cs_main); BOOST_REQUIRE(m_wallet.StartPQShieldedProof(*pcoinsTip, withdrawal, {owned}, {}, 1, reason)); }
    BOOST_REQUIRE_MESSAGE(WaitForShieldedPreparation(m_wallet, prepared, reason), reason);
    BOOST_REQUIRE(pqshielded::DecodePayload(*prepared, payload));
    BOOST_REQUIRE_EQUAL(olc_pqsh_verify_experiment(payload.statement.data(), payload.statement.size(), payload.proof.data(), payload.proof.size()), 1);
    BOOST_CHECK(prepared->vout == withdrawal.vout);
    m_wallet.CancelPQShieldedProof();
    {
        LOCK(cs_main);
        // The synthetic confirmed deposit already spends the first wallet input.
        const COutPoint next_funding(uint256S("abcd790"),0);
        pcoinsTip->AddCoin(next_funding, Coin(pcoinsTip->AccessCoin(funding).out, active.tip.nHeight - 1, false, false), false);
        deposit.vin[0].prevout = next_funding;
        BOOST_REQUIRE_MESSAGE(m_wallet.StartPQShieldedProof(*pcoinsTip, deposit, {}, {{recipient,100}}, 1, reason), reason);
        pcoinsTip->SpendCoin(next_funding);
    }
    BOOST_CHECK(!WaitForShieldedPreparation(m_wallet, prepared, reason)); BOOST_CHECK(!prepared);
    BOOST_CHECK_EQUAL(reason, "Shielded funding changed; prepare again");
    {
        LOCK(cs_main);
        BOOST_REQUIRE(pqshielded::RestoreChanges(*pcoinsTip, note_undo));
        BOOST_REQUIRE(pqshielded::RestoreChanges(*pcoinsTip, init_undo));
    }
}

BOOST_AUTO_TEST_CASE(shielded_owned_envelopes_persist_in_existing_wallet_transactions)
{
    const auto path = GetDataDir() / "shielded-notes";
    const auto backup = GetDataDir() / "shielded-notes-backup.dat";
    const auto tx = ShieldedFixtureTransaction();
    std::vector<pqshwallet::Note> notes;
    std::string reason;
    {
        DiskWallet original("shielded-notes", WalletDatabase::Create(path));
        bool first_run;
        BOOST_REQUIRE_EQUAL(original.LoadWallet(first_run), DB_LOAD_OK);
        LoadShieldedFixtureReceiver(original);
        BOOST_REQUIRE_MESSAGE(original.FindPQShieldedNotes(*tx, notes, reason), reason);
        BOOST_REQUIRE_EQUAL(notes.size(), 1U);
        BOOST_CHECK_EQUAL(notes[0].value, 100);
        BOOST_CHECK(notes[0].plaintext == pqshwallet::Secret(pqshfixture::NOTE.begin(), pqshfixture::NOTE.end()));
        BOOST_CHECK(notes[0].outpoint == COutPoint(tx->GetHash(), 0));
        for (size_t i = 0; i < 5; ++i) {
            BOOST_CHECK_EQUAL(notes[0].commitment[i], ReadLE64(pqshfixture::NOTE_INFO.data() + 8 + i * 8));
            BOOST_CHECK_EQUAL(notes[0].nullifier[i], ReadLE64(pqshfixture::NOTE_INFO.data() + 48 + i * 8));
        }
        original.TransactionAddedToMempool(tx);
        original.TransactionAddedToMempool(tx);
        BOOST_REQUIRE_EQUAL(original.mapWallet.size(), 1U);
        BOOST_REQUIRE(original.BackupWallet(backup.string(), true));
    }
    for (const auto& restored_path : {path, backup}) {
        DiskWallet restored("shielded-notes-restored", WalletDatabase::Create(restored_path));
        bool first_run;
        BOOST_REQUIRE_EQUAL(restored.LoadWallet(first_run), DB_LOAD_OK);
        BOOST_REQUIRE_EQUAL(restored.mapWallet.size(), 1U);
        LOCK(cs_main);
        BOOST_REQUIRE_MESSAGE(restored.GetPQShieldedNotes(*pcoinsTip, notes, reason), reason);
        BOOST_REQUIRE_EQUAL(notes.size(), 1U);
        BOOST_CHECK_EQUAL(notes[0].value, 100);
        BOOST_CHECK(!notes[0].position);
        BOOST_CHECK(!notes[0].spent);
    }
}

BOOST_AUTO_TEST_CASE(shielded_note_inventory_requires_full_unlock)
{
    LOCK(cs_main);
    std::vector<pqshwallet::Note> notes;
    std::string reason;
    BOOST_REQUIRE_MESSAGE(m_wallet.GetPQShieldedNotes(*pcoinsTip, notes, reason), reason);
    BOOST_CHECK(notes.empty());
    EncryptTestWallet(m_wallet);
    BOOST_CHECK(!m_wallet.GetPQShieldedNotes(*pcoinsTip, notes, reason));
    BOOST_CHECK(notes.empty());
    BOOST_REQUIRE(m_wallet.Unlock(PASSPHRASE, true));
    BOOST_CHECK(!m_wallet.GetPQShieldedNotes(*pcoinsTip, notes, reason));
    BOOST_REQUIRE(m_wallet.Unlock(PASSPHRASE, false));
    BOOST_REQUIRE_MESSAGE(m_wallet.GetPQShieldedNotes(*pcoinsTip, notes, reason), reason);
    pqshwallet::Recipient receiver;
    BOOST_REQUIRE(m_wallet.GeneratePQShieldedReceiver(receiver, reason));
    const auto network = Params().NetworkIDString();
    SelectParams(CBaseChainParams::MAIN);
    BOOST_CHECK(m_wallet.GetPQShieldedReceivers().empty());
    BOOST_CHECK(!m_wallet.GetPQShieldedNotes(*pcoinsTip, notes, reason));
    BOOST_CHECK_EQUAL(reason, "Shielded receiver belongs to another network");
    SelectParams(network);
}

BOOST_AUTO_TEST_CASE(shielded_encrypted_notes_restore_and_replay_after_unlock)
{
    const auto path = GetDataDir() / "shielded-encrypted-notes";
    const auto keys_backup = GetDataDir() / "shielded-note-keys.dat";
    const auto notes_backup = GetDataDir() / "shielded-note-receipts.dat";
    const auto tx = ShieldedFixtureTransaction();
    std::vector<pqshwallet::Note> notes;
    std::string reason;
    {
        DiskWallet original("shielded-encrypted-notes", WalletDatabase::Create(path));
        bool first_run;
        BOOST_REQUIRE_EQUAL(original.LoadWallet(first_run), DB_LOAD_OK);
        LoadShieldedFixtureReceiver(original);
        EncryptTestWallet(original);
        BOOST_REQUIRE(original.BackupWallet(keys_backup.string(), true));
        original.TransactionAddedToMempool(tx);
        BOOST_CHECK(original.mapWallet.empty());
        BOOST_REQUIRE(original.Unlock(PASSPHRASE, true));
        original.TransactionAddedToMempool(tx);
        BOOST_CHECK(original.mapWallet.empty());
        BOOST_REQUIRE(original.Unlock(PASSPHRASE, false));
        original.TransactionAddedToMempool(tx);
        BOOST_REQUIRE_EQUAL(original.mapWallet.size(), 1U);
        CDataStream serialized(SER_DISK, 0);
        serialized << original.mapWallet.at(tx->GetHash());
        const std::vector<unsigned char> bytes(serialized.begin(), serialized.end());
        BOOST_CHECK(std::search(bytes.begin(), bytes.end(), pqshfixture::NOTE.begin(), pqshfixture::NOTE.end()) == bytes.end());
        BOOST_CHECK(std::search(bytes.begin(), bytes.end(), pqshfixture::RECEIVER_SECRET.begin(), pqshfixture::RECEIVER_SECRET.end()) == bytes.end());
        BOOST_REQUIRE(original.FindPQShieldedNotes(*tx, notes, reason));
        BOOST_REQUIRE_EQUAL(notes.size(), 1U);
        pqshwallet::NoteCacheRow row{};
        BOOST_REQUIRE(WalletBatch(original.GetDBHandle()).ReadPQNoteCache(tx->GetHash(), row));
        BOOST_CHECK(std::search(row.begin(), row.end(), pqshfixture::NOTE.begin(), pqshfixture::NOTE.end()) == row.end());
        BOOST_REQUIRE(original.Lock());
        BOOST_CHECK(!original.FindPQShieldedNotes(*tx, notes, reason));
        BOOST_REQUIRE(original.Unlock(PASSPHRASE));
        BOOST_REQUIRE(original.FindPQShieldedNotes(*tx, notes, reason));
        BOOST_REQUIRE_EQUAL(notes.size(), 1U);
        pqshwallet::NoteCacheRow reread{};
        BOOST_REQUIRE(WalletBatch(original.GetDBHandle()).ReadPQNoteCache(tx->GetHash(), reread));
        BOOST_CHECK(row == reread); // A hit did not re-encrypt or rotate the nonce.
        row.back() ^= 1;
        BOOST_REQUIRE(WalletBatch(original.GetDBHandle()).WritePQNoteCache(tx->GetHash(), row));
        BOOST_REQUIRE(original.Lock());
        BOOST_REQUIRE(original.Unlock(PASSPHRASE));
        BOOST_REQUIRE(original.FindPQShieldedNotes(*tx, notes, reason));
        BOOST_REQUIRE_EQUAL(notes.size(), 1U);
        BOOST_CHECK(notes[0].plaintext == pqshwallet::Secret(pqshfixture::NOTE.begin(), pqshfixture::NOTE.end()));
        BOOST_REQUIRE(WalletBatch(original.GetDBHandle()).ReadPQNoteCache(tx->GetHash(), reread));
        BOOST_CHECK(row != reread); // Authentication failure rebuilt from the stored envelope.
        BOOST_REQUIRE(original.BackupWallet(notes_backup.string(), true));
    }
    for (const auto& restored_path : {path, notes_backup, keys_backup}) {
        DiskWallet restored("shielded-encrypted-note-restore", WalletDatabase::Create(restored_path));
        bool first_run;
        BOOST_REQUIRE_EQUAL(restored.LoadWallet(first_run), DB_LOAD_OK);
        LOCK2(cs_main, restored.cs_wallet);
        BOOST_CHECK(!restored.GetPQShieldedNotes(*pcoinsTip, notes, reason));
        BOOST_CHECK(notes.empty());
        BOOST_REQUIRE(restored.Unlock(PASSPHRASE, true));
        BOOST_CHECK(!restored.GetPQShieldedNotes(*pcoinsTip, notes, reason));
        BOOST_REQUIRE(restored.Unlock(PASSPHRASE, false));
        BOOST_REQUIRE(restored.GetPQShieldedNotes(*pcoinsTip, notes, reason));
        if (restored_path == keys_backup) {
            BOOST_CHECK(notes.empty());
            BOOST_REQUIRE(restored.AddToWalletIfInvolvingMe(tx, {}, true));
        }
        BOOST_REQUIRE(restored.GetPQShieldedNotes(*pcoinsTip, notes, reason));
        BOOST_REQUIRE_EQUAL(notes.size(), 1U);
        BOOST_CHECK(notes[0].plaintext == pqshwallet::Secret(pqshfixture::NOTE.begin(), pqshfixture::NOTE.end()));
    }
}

BOOST_AUTO_TEST_CASE(shielded_passphrase_change_scrubs_note_cache)
{
    const auto path = GetDataDir() / "shielded-passphrase-cache";
    const auto tx = ShieldedFixtureTransaction();
    std::vector<pqshwallet::Note> notes;
    std::string reason;
    DiskWallet wallet("shielded-passphrase-cache", WalletDatabase::Create(path));
    bool first_run;
    BOOST_REQUIRE_EQUAL(wallet.LoadWallet(first_run), DB_LOAD_OK);
    LoadShieldedFixtureReceiver(wallet);
    EncryptTestWallet(wallet);
    BOOST_REQUIRE(wallet.Unlock(PASSPHRASE));
    wallet.TransactionAddedToMempool(tx);
    BOOST_REQUIRE_MESSAGE(wallet.FindPQShieldedNotes(*tx, notes, reason), reason);
    BOOST_REQUIRE_EQUAL(notes.size(), 1U);
    pqshwallet::NoteCacheRow cached{};
    BOOST_REQUIRE(WalletBatch(wallet.GetDBHandle()).ReadPQNoteCache(tx->GetHash(), cached));
    BOOST_REQUIRE(wallet.ChangeWalletPassphrase(PASSPHRASE, NEW_PASSPHRASE));
    BOOST_CHECK(!WalletBatch(wallet.GetDBHandle()).ReadPQNoteCache(tx->GetHash(), cached));
    BOOST_REQUIRE_MESSAGE(wallet.FindPQShieldedNotes(*tx, notes, reason), reason);
    BOOST_REQUIRE_EQUAL(notes.size(), 1U);
    pqshwallet::NoteCacheRow rebuilt{};
    BOOST_REQUIRE(WalletBatch(wallet.GetDBHandle()).ReadPQNoteCache(tx->GetHash(), rebuilt));
    BOOST_CHECK(rebuilt != cached);
    BOOST_REQUIRE(wallet.Lock());
    BOOST_CHECK(!wallet.Unlock(PASSPHRASE));
    BOOST_REQUIRE(wallet.Unlock(NEW_PASSPHRASE));
    notes.clear();
    BOOST_REQUIRE_MESSAGE(wallet.FindPQShieldedNotes(*tx, notes, reason), reason);
    BOOST_REQUIRE_EQUAL(notes.size(), 1U);
    BOOST_CHECK(notes[0].plaintext ==
                pqshwallet::Secret(pqshfixture::NOTE.begin(), pqshfixture::NOTE.end()));
}

BOOST_AUTO_TEST_CASE(shielded_note_recovery_ignores_unowned_or_tampered_envelopes)
{
    const auto tx = ShieldedFixtureTransaction();
    std::vector<pqshwallet::Note> notes;
    std::string reason;
    pqshwallet::Recipient unrelated;
    BOOST_REQUIRE(m_wallet.GeneratePQShieldedReceiver(unrelated, reason));
    BOOST_REQUIRE(m_wallet.FindPQShieldedNotes(*tx, notes, reason));
    BOOST_CHECK(notes.empty());
    m_wallet.TransactionAddedToMempool(tx);
    BOOST_CHECK(m_wallet.mapWallet.empty());
    LoadShieldedFixtureReceiver(m_wallet);
    BOOST_REQUIRE(m_wallet.FindPQShieldedNotes(*tx, notes, reason));
    BOOST_REQUIRE_EQUAL(notes.size(), 1U);
    auto damaged = CMutableTransaction(*tx);
    pqshielded::Payload payload;
    BOOST_REQUIRE(pqshielded::DecodePayload(*tx, payload));
    payload.statement.back() ^= 1;
    damaged.extraPayload = pqshielded::EncodePayload(payload);
    BOOST_REQUIRE(m_wallet.FindPQShieldedNotes(CTransaction(damaged), notes, reason));
    BOOST_CHECK(notes.empty());
    m_wallet.TransactionAddedToMempool(MakeTransactionRef(damaged));
    BOOST_CHECK(m_wallet.mapWallet.empty());
    damaged.extraPayload = std::vector<unsigned char>{1, pqshielded::MODE};
    BOOST_CHECK(!m_wallet.FindPQShieldedNotes(CTransaction(damaged), notes, reason));
    BOOST_CHECK(notes.empty());
}

BOOST_AUTO_TEST_CASE(shielded_note_inventory_tracks_active_chain_pending_spends_and_rollback)
{
    LOCK2(cs_main, m_wallet.cs_wallet);
    LoadShieldedFixtureReceiver(m_wallet);
    const auto tx = ShieldedFixtureTransaction();
    m_wallet.TransactionAddedToMempool(tx);
    std::vector<pqshwallet::Note> notes;
    std::string reason;
    BOOST_REQUIRE(m_wallet.FindPQShieldedNotes(*tx, notes, reason));
    const auto note = notes[0];
    pqshielded::RecordChanges changes;
    pqshielded::RecordUndo deposit_undo;
    pqshielded::Payload payload;
    BOOST_REQUIRE(pqshielded::DecodePayload(*tx, payload));
    BOOST_REQUIRE(pqshielded::PreparePoolTransition(*pcoinsTip, payload.statement, changes, reason));
    BOOST_REQUIRE(pqshielded::ApplyChanges(*pcoinsTip, changes, deposit_undo));
    const auto* tip = chainActive.Tip();
    BOOST_REQUIRE(tip);
    m_wallet.SetLastBlockProcessed(tip);
    // Cached confirmation depth must never substitute for active-chain membership.
    BOOST_REQUIRE(m_wallet.AddToWalletIfInvolvingMe(tx,
        {CWalletTx::CONFIRMED, tip->nHeight, uint256S("dead"), 0}, true));
    BOOST_REQUIRE(m_wallet.GetPQShieldedNotes(*pcoinsTip, notes, reason));
    BOOST_REQUIRE_EQUAL(notes.size(), 1U);
    BOOST_CHECK(!notes[0].position);
    BOOST_REQUIRE(m_wallet.AddToWalletIfInvolvingMe(tx,
        {CWalletTx::CONFIRMED, tip->nHeight, tip->GetBlockHash(), 0}, true));
    BOOST_REQUIRE(m_wallet.GetPQShieldedNotes(*pcoinsTip, notes, reason));
    BOOST_REQUIRE(notes[0].position);
    BOOST_CHECK_EQUAL(*notes[0].position, 0U);
    auto competing = CMutableTransaction(*tx);
    payload.proof = {2};
    competing.extraPayload = pqshielded::EncodePayload(payload);
    m_wallet.TransactionAddedToMempool(MakeTransactionRef(competing));
    BOOST_REQUIRE(m_wallet.GetPQShieldedNotes(*pcoinsTip, notes, reason));
    BOOST_REQUIRE_EQUAL(notes.size(), 1U);
    BOOST_CHECK(notes[0].outpoint == COutPoint(tx->GetHash(), 0));

    // Public synthetic withdrawal: tests trusted notification/pool mechanics, not proofs.
    CDataStream statement(SER_NETWORK, 0);
    statement.write(reinterpret_cast<const char*>(payload.statement.data()), 44);
    statement << uint8_t{2} << uint8_t{1} << uint8_t{0};
    const auto pool = pqshielded::RequirePool(*pcoinsTip);
    statement << pool.frontier.Root() << pool.frontier.Count();
    statement << uint64_t{0} << uint64_t{99} << uint64_t{1} << note.nullifier;
    statement << uint32_t{8} << uint32_t{0} << uint32_t{0};
    pqshielded::Payload spend_payload;
    spend_payload.statement.assign(statement.begin(), statement.end());
    spend_payload.proof = {1};
    CMutableTransaction spend;
    spend.nVersion = 3; spend.nType = CTransaction::PQ; spend.sapData = nullopt;
    pq::KeyID destination{};
    spend.vout.emplace_back(99, pq::GetScript(destination));
    spend.extraPayload = pqshielded::EncodePayload(spend_payload);
    const auto spender = MakeTransactionRef(spend);
    EncryptTestWallet(m_wallet);
    TestMemPoolEntryHelper entry;
    BOOST_REQUIRE(mempool.addUnchecked(spender->GetHash(), entry.Fee(1).FromTx(*spender)));
    m_wallet.TransactionAddedToMempool(spender);
    BOOST_CHECK_EQUAL(m_wallet.mapWallet.count(spender->GetHash()), 0U);
    BOOST_REQUIRE(m_wallet.Unlock(PASSPHRASE));
    BOOST_REQUIRE(m_wallet.GetPQShieldedNotes(*pcoinsTip, notes, reason));
    BOOST_CHECK(notes[0].pending_spend);
    BOOST_CHECK(!notes[0].spent);
    m_wallet.TransactionAddedToMempool(spender);
    BOOST_CHECK_EQUAL(m_wallet.mapWallet.count(spender->GetHash()), 1U);
    mempool.removeRecursive(*spender, MemPoolRemovalReason::REORG);
    BOOST_REQUIRE(m_wallet.GetPQShieldedNotes(*pcoinsTip, notes, reason));
    BOOST_CHECK(!notes[0].pending_spend);

    pqshielded::RecordUndo spend_undo;
    BOOST_REQUIRE(pqshielded::PreparePoolTransition(*pcoinsTip, spend_payload.statement, changes, reason));
    BOOST_REQUIRE(pqshielded::ApplyChanges(*pcoinsTip, changes, spend_undo));
    BOOST_REQUIRE(m_wallet.GetPQShieldedNotes(*pcoinsTip, notes, reason));
    BOOST_CHECK(notes[0].spent);
    BOOST_REQUIRE(pqshielded::RestoreChanges(*pcoinsTip, spend_undo));
    BOOST_REQUIRE(m_wallet.GetPQShieldedNotes(*pcoinsTip, notes, reason));
    BOOST_CHECK(!notes[0].spent);
    BOOST_REQUIRE(pqshielded::RestoreChanges(*pcoinsTip, deposit_undo));
    BOOST_CHECK(!m_wallet.GetPQShieldedNotes(*pcoinsTip, notes, reason));
    BOOST_CHECK(notes.empty());
    BOOST_REQUIRE(m_wallet.AddToWalletIfInvolvingMe(tx, {}, true));
    BOOST_REQUIRE(m_wallet.GetPQShieldedNotes(*pcoinsTip, notes, reason));
    BOOST_REQUIRE_EQUAL(notes.size(), 1U);
    BOOST_CHECK(!notes[0].position);
    BOOST_CHECK(!notes[0].spent);
}

BOOST_AUTO_TEST_CASE(shielded_receiver_plain_restart_and_backup_restore)
{
    const auto path = GetDataDir() / "shielded-receiver-plain";
    const auto backup = GetDataDir() / "shielded-receiver-backup.dat";
    pqshwallet::Recipient recipient{};
    pqshwallet::Secret secret;
    std::string reason;
    {
        DiskWallet original("shielded-receiver-plain", WalletDatabase::Create(path));
        bool first_run;
        BOOST_REQUIRE_EQUAL(original.LoadWallet(first_run), DB_LOAD_OK);
        BOOST_REQUIRE_MESSAGE(original.GeneratePQShieldedReceiver(recipient, reason), reason);
        BOOST_REQUIRE(original.GetPQShieldedSecret(recipient, secret));
        BOOST_REQUIRE_EQUAL(secret.size(), pqshwallet::SECRET_SIZE);
        BOOST_REQUIRE(original.BackupWallet(backup.string(), true));
    }
    for (const auto& restored_path : {path, backup}) {
        DiskWallet restored("shielded-restored", WalletDatabase::Create(restored_path));
        bool first_run;
        BOOST_REQUIRE_EQUAL(restored.LoadWallet(first_run), DB_LOAD_OK);
        BOOST_CHECK(!restored.IsCrypted());
        BOOST_REQUIRE_EQUAL(restored.GetPQShieldedReceivers().size(), 1U);
        BOOST_CHECK(restored.GetPQShieldedReceivers()[0] == recipient);
        pqshwallet::Secret recovered;
        BOOST_REQUIRE(restored.GetPQShieldedSecret(recipient, recovered));
        BOOST_CHECK(recovered == secret);
    }
}

BOOST_AUTO_TEST_CASE(shielded_receiver_configured_backup_precedes_publication)
{
    struct RestoreSetting { ~RestoreSetting() { gArgs.ForceSetArg("-createwalletbackups", "0"); } } restore;
    gArgs.ForceSetArg("-createwalletbackups", "2");
    const auto path = GetDataDir() / "shielded-auto-backup";
    pqshwallet::Recipient recipient{};
    pqshwallet::Secret secret;
    std::string reason;
    {
        DiskWallet original("shielded-auto-backup", WalletDatabase::Create(path));
        bool first_run;
        BOOST_REQUIRE_EQUAL(original.LoadWallet(first_run), DB_LOAD_OK);
        BOOST_REQUIRE(original.GeneratePQShieldedReceiver(recipient, reason));
        BOOST_REQUIRE(original.GetPQShieldedSecret(recipient, secret));
    }
    std::vector<fs::path> backups;
    const auto directory = GetDataDir() / "backups";
    for (const auto& item : fs::directory_iterator(directory))
        if (item.path().stem().string() == "shielded-auto-backup") backups.push_back(item.path());
    BOOST_REQUIRE_EQUAL(backups.size(), 1U);
    DiskWallet restored("shielded-auto-restored", WalletDatabase::Create(backups[0]));
    bool first_run;
    BOOST_REQUIRE_EQUAL(restored.LoadWallet(first_run), DB_LOAD_OK);
    pqshwallet::Secret recovered;
    BOOST_REQUIRE(restored.GetPQShieldedSecret(recipient, recovered));
    BOOST_CHECK(recovered == secret);

    // A regular file cannot be used as the configured automatic backup folder.
    const auto saved = GetDataDir() / "shielded-saved-backups";
    fs::rename(directory, saved);
    struct RestoreDirectory {
        fs::path original, saved;
        ~RestoreDirectory() { fs::remove(original); fs::rename(saved, original); }
    } restore_directory{directory, saved};
    { std::ofstream file(directory.string()); file << "not a directory"; }
    const auto count = m_wallet.GetPQShieldedReceivers().size();
    BOOST_CHECK(!m_wallet.GeneratePQShieldedReceiver(recipient, reason));
    BOOST_CHECK(recipient == pqshwallet::Recipient{});
    BOOST_CHECK_EQUAL(m_wallet.GetPQShieldedReceivers().size(), count);
    CWallet reloaded("shielded-failed-backup", WalletDatabase::CreateDummy());
    BOOST_REQUIRE_EQUAL(WalletBatch(m_wallet.GetDBHandle()).LoadWallet(&reloaded), DB_LOAD_OK);
    BOOST_CHECK_EQUAL(reloaded.GetPQShieldedReceivers().size(), count);
}

BOOST_AUTO_TEST_CASE(shielded_receiver_encryption_full_unlock_and_passphrase_restore)
{
    const auto path = GetDataDir() / "shielded-receiver-encrypted";
    const auto backup = GetDataDir() / "shielded-receiver-encrypted-backup.dat";
    pqshwallet::Recipient first{}, second{}, blocked{};
    pqshwallet::Secret first_secret, second_secret;
    std::string reason;
    {
        DiskWallet original("shielded-receiver-encrypted", WalletDatabase::Create(path));
        bool first_run;
        BOOST_REQUIRE_EQUAL(original.LoadWallet(first_run), DB_LOAD_OK);
        BOOST_REQUIRE_MESSAGE(original.GeneratePQShieldedReceiver(first, reason), reason);
        BOOST_REQUIRE(original.GetPQShieldedSecret(first, first_secret));
        BOOST_REQUIRE(original.EncryptWallet(PASSPHRASE));
        BOOST_CHECK(!original.GetPQShieldedSecret(first, second_secret));
        BOOST_CHECK(second_secret.empty());
        BOOST_CHECK(!original.GeneratePQShieldedReceiver(blocked, reason));
        BOOST_CHECK(blocked == pqshwallet::Recipient{});
        BOOST_REQUIRE(original.Unlock(PASSPHRASE, true));
        BOOST_CHECK(!original.GetPQShieldedSecret(first, second_secret));
        BOOST_CHECK(!original.GeneratePQShieldedReceiver(blocked, reason));
        BOOST_REQUIRE(original.Unlock(PASSPHRASE));
        BOOST_REQUIRE_MESSAGE(original.GeneratePQShieldedReceiver(second, reason), reason);
        BOOST_REQUIRE(original.GetPQShieldedSecret(second, second_secret));
        BOOST_CHECK(first != second);
        BOOST_CHECK_EQUAL(original.GetPQShieldedReceivers().size(), 2U);
        BOOST_REQUIRE(original.ChangeWalletPassphrase(PASSPHRASE, NEW_PASSPHRASE));
        BOOST_REQUIRE(original.Lock());
        BOOST_CHECK(!original.Unlock(PASSPHRASE));
        BOOST_REQUIRE(original.Unlock(NEW_PASSPHRASE));
        pqshwallet::Secret recovered;
        BOOST_REQUIRE(original.GetPQShieldedSecret(first, recovered));
        BOOST_CHECK(recovered == first_secret);
        BOOST_REQUIRE(original.BackupWallet(backup.string(), true));
    }
    for (const auto& restored_path : {path, backup}) {
        DiskWallet restored("shielded-encrypted-restored", WalletDatabase::Create(restored_path));
        bool first_run;
        BOOST_REQUIRE_EQUAL(restored.LoadWallet(first_run), DB_LOAD_OK);
        BOOST_CHECK(restored.IsLocked());
        BOOST_REQUIRE_EQUAL(restored.GetPQShieldedReceivers().size(), 2U);
        pqshwallet::Secret recovered;
        BOOST_CHECK(!restored.GetPQShieldedSecret(first, recovered));
        BOOST_CHECK(!restored.Unlock(PASSPHRASE));
        BOOST_REQUIRE(restored.Unlock(NEW_PASSPHRASE));
        BOOST_REQUIRE(restored.GetPQShieldedSecret(first, recovered));
        BOOST_CHECK(recovered == first_secret);
        BOOST_REQUIRE(restored.GetPQShieldedSecret(second, recovered));
        BOOST_CHECK(recovered == second_secret);
    }
}

BOOST_AUTO_TEST_CASE(shielded_addresses_are_network_bound)
{
    struct Restore { std::string network; ~Restore() { SelectParams(network); } } restore{Params().NetworkIDString()};
    pqshwallet::Secret secret;
    pqshwallet::Recipient receiver, decoded;
    BOOST_REQUIRE(pqshwallet::Generate(secret, receiver));
    for (const auto& network : {CBaseChainParams::TESTNET, CBaseChainParams::MAIN, CBaseChainParams::REGTEST}) {
        SelectParams(network);
        const auto address = pqshwallet::EncodeAddress(receiver);
        BOOST_REQUIRE(pqshwallet::DecodeAddress(address, decoded));
        BOOST_CHECK(decoded == receiver);
        BOOST_CHECK(!pqshwallet::DecodeAddress(address + "1", decoded));
        for (const auto& other : {CBaseChainParams::TESTNET, CBaseChainParams::MAIN, CBaseChainParams::REGTEST}) {
            if (other == network) continue;
            SelectParams(other);
            BOOST_CHECK(!pqshwallet::DecodeAddress(address, decoded));
            const auto prefix = pqshwallet::EncodeAddress(receiver);
            BOOST_CHECK(!pqshwallet::DecodeAddress(prefix.substr(0, prefix.find('1') + 1) +
                address.substr(address.find('1') + 1), decoded));
        }
    }
}

BOOST_AUTO_TEST_CASE(shielded_receiver_records_fail_closed_on_corruption_and_wrong_chain)
{
    pqshwallet::Secret secret, master(32, 7), recovered;
    pqshwallet::Recipient recipient{};
    BOOST_REQUIRE(pqshwallet::Generate(secret, recipient));
    const auto genesis = Params().GetConsensus().hashGenesisBlock;
    const auto id = pqshwallet::ID(recipient, genesis);
    pqshwallet::Record plain, encrypted;
    BOOST_REQUIRE(pqshwallet::Store(secret, {}, genesis, false, plain));
    BOOST_REQUIRE(pqshwallet::Store(secret, master, genesis, true, encrypted));
    BOOST_REQUIRE(pqshwallet::Read(encrypted, master, genesis, recovered));
    BOOST_CHECK(recovered == secret);
    BOOST_CHECK(encrypted.plaintext.bytes.empty());
    CDataStream encoded(SER_DISK, 0);
    encoded << encrypted;
    BOOST_CHECK_EQUAL(encoded.size(), 1U + pqshwallet::RECIPIENT_SIZE + 24U + 120U);
    BOOST_CHECK(std::search(encoded.begin(), encoded.end(), secret.begin(), secret.end()) == encoded.end());
    BOOST_CHECK(!pqshwallet::Read(encrypted, pqshwallet::Secret(32, 8), genesis, recovered));
    BOOST_CHECK(recovered.empty());
    BOOST_CHECK(!pqshwallet::Read(encrypted, master, uint256S("01"), recovered));
    for (int part = 0; part < 4; ++part) {
        auto bad = encrypted;
        if (part == 0) bad.recipient[0] ^= 1;
        if (part == 1) bad.nonce[0] ^= 1;
        if (part == 2) bad.ciphertext[0] ^= 1;
        if (part == 3) bad.version = 2;
        BOOST_CHECK(!pqshwallet::Read(bad, master, genesis, recovered));
        BOOST_CHECK(recovered.empty());
    }
    auto bad_plain = plain;
    bad_plain.plaintext.bytes[0] ^= 1;
    BOOST_CHECK(!pqshwallet::Read(bad_plain, {}, genesis, recovered));
    BOOST_CHECK(!m_wallet.LoadPQShieldedReceiver(genesis, uint256S("01"), plain));
    BOOST_CHECK(!m_wallet.LoadPQShieldedReceiver(uint256S("01"), id, plain));
    BOOST_CHECK(m_wallet.GetPQShieldedReceivers().empty());
    const auto dbkey = std::make_pair(std::string("pqshreceiver0"), std::make_pair(genesis, id));
    BOOST_REQUIRE(BerkeleyBatch(m_wallet.GetDBHandle()).Write(dbkey, plain));
    CheckWrongNetworkLoad(m_wallet, CBaseChainParams::TESTNET);
    {
        CWallet loaded("shielded-plain-load", WalletDatabase::CreateDummy());
        BOOST_REQUIRE_EQUAL(WalletBatch(m_wallet.GetDBHandle()).LoadWallet(&loaded), DB_LOAD_OK);
        BOOST_REQUIRE(loaded.GetPQShieldedSecret(recipient, recovered));
        BOOST_CHECK(recovered == secret);
    }
    BOOST_CHECK(WalletBatch::IsKeyType("pqshreceiver0"));
    BOOST_REQUIRE(BerkeleyBatch(m_wallet.GetDBHandle()).Write(dbkey, bad_plain));
    {
        CWallet loaded("shielded-corrupt-plain-load", WalletDatabase::CreateDummy());
        BOOST_CHECK_EQUAL(WalletBatch(m_wallet.GetDBHandle()).LoadWallet(&loaded), DB_CORRUPT);
    }
    BOOST_REQUIRE(BerkeleyBatch(m_wallet.GetDBHandle()).Write(dbkey, encrypted));
    {
        CWallet loaded("shielded-missing-master-load", WalletDatabase::CreateDummy());
        BOOST_CHECK_EQUAL(WalletBatch(m_wallet.GetDBHandle()).LoadWallet(&loaded), DB_CORRUPT);
    }
    BOOST_REQUIRE(BerkeleyBatch(m_wallet.GetDBHandle()).Erase(dbkey));
    BOOST_REQUIRE(m_wallet.EncryptWallet(PASSPHRASE));
    BOOST_REQUIRE(BerkeleyBatch(m_wallet.GetDBHandle()).Write(dbkey, plain));
    {
        CWallet loaded("shielded-mixed-load", WalletDatabase::CreateDummy());
        BOOST_CHECK_EQUAL(WalletBatch(m_wallet.GetDBHandle()).LoadWallet(&loaded), DB_CORRUPT);
    }
    BOOST_REQUIRE(BerkeleyBatch(m_wallet.GetDBHandle()).Erase(dbkey));
    BOOST_REQUIRE(m_wallet.Unlock(PASSPHRASE));
    std::string reason;
    BOOST_REQUIRE(m_wallet.GeneratePQShieldedReceiver(recipient, reason));
    const auto encrypted_key = std::make_pair(std::string("pqshreceiver0"),
        std::make_pair(genesis, pqshwallet::ID(recipient, genesis)));
    BOOST_REQUIRE(BerkeleyBatch(m_wallet.GetDBHandle()).Read(encrypted_key, encrypted));
    for (int corruption = 0; corruption < 2; ++corruption) {
        auto bad = encrypted;
        if (corruption == 0) bad.nonce[0] ^= 1;
        else bad.ciphertext[0] ^= 1;
        BOOST_REQUIRE(BerkeleyBatch(m_wallet.GetDBHandle()).Write(encrypted_key, bad));
        CWallet loaded("shielded-corrupt-encrypted-load", WalletDatabase::CreateDummy());
        BOOST_REQUIRE_EQUAL(WalletBatch(m_wallet.GetDBHandle()).LoadWallet(&loaded), DB_LOAD_OK);
        BOOST_CHECK(!loaded.Unlock(PASSPHRASE));
        BOOST_CHECK(loaded.IsLocked());
        recovered.assign(pqshwallet::SECRET_SIZE, 1);
        BOOST_CHECK(!loaded.GetPQShieldedSecret(recipient, recovered));
        BOOST_CHECK(recovered.empty());
    }
    for (int malformed = 0; malformed < 4; ++malformed) {
        {
            BerkeleyBatch batch(m_wallet.GetDBHandle());
            if (malformed == 0) BOOST_REQUIRE(batch.Write(encrypted_key, std::make_pair(encrypted, uint8_t{0})));
            if (malformed == 1) BOOST_REQUIRE(batch.Write(encrypted_key, std::array<unsigned char, 1>{{2}}));
            if (malformed == 2) BOOST_REQUIRE(batch.Write(encrypted_key, uint8_t{1}));
            if (malformed == 3) {
                BOOST_REQUIRE(batch.Erase(encrypted_key));
                BOOST_REQUIRE(batch.Write(std::make_pair(encrypted_key, uint8_t{0}), encrypted));
            }
        }
        CWallet loaded("shielded-malformed-load", WalletDatabase::CreateDummy());
        BOOST_CHECK_EQUAL(WalletBatch(m_wallet.GetDBHandle()).LoadWallet(&loaded), DB_CORRUPT);
    }
    BOOST_REQUIRE(BerkeleyBatch(m_wallet.GetDBHandle()).Erase(std::make_pair(encrypted_key, uint8_t{0})));
    BOOST_REQUIRE(BerkeleyBatch(m_wallet.GetDBHandle()).Write(encrypted_key, encrypted));
    {
        CWallet loaded("shielded-good-encrypted-load", WalletDatabase::CreateDummy());
        BOOST_REQUIRE_EQUAL(WalletBatch(m_wallet.GetDBHandle()).LoadWallet(&loaded), DB_LOAD_OK);
        BOOST_REQUIRE(loaded.Unlock(PASSPHRASE));
        BOOST_REQUIRE(loaded.GetPQShieldedSecret(recipient, recovered));
    }
}

BOOST_AUTO_TEST_CASE(shielded_rpc_rejects_malformed_input_and_signing_requires_full_unlock)
{
    std::string address;
    BOOST_REQUIRE(m_wallet.GeneratePQAddress(address));
    pq::KeyID id;
    BOOST_REQUIRE(pq::DecodeAddress(address, "regtest", id));
    mldsa44::Key key;
    BOOST_REQUIRE(m_wallet.GetPQKey(id, key, false));
    const COutPoint funding(uint256S("01"), 0);
    {
        LOCK(cs_main);
        pcoinsTip->AddCoin(funding, Coin(CTxOut(121, pq::GetScript(id)), chainActive.Height(), false, false), false);
    }
    CMutableTransaction tx;
    tx.nVersion = 3;
    tx.nType = CTransaction::PQ;
    tx.sapData = nullopt;
    tx.vin.emplace_back(funding, CScript(), 7);
    tx.vout.emplace_back(20, pq::GetScript(id));
    pqshielded::Payload payload;
    payload.statement = ShieldedStatement();
    payload.proof = {1};
    tx.extraPayload = pqshielded::EncodePayload(payload);
    const auto bound_response = CallRPC("bindshieldedexperiment " + EncodeHexTx(CTransaction(tx)));
    BOOST_CHECK_EQUAL(bound_response["value_balance_base_units"].get_int64(), -100);
    CMutableTransaction bound_tx;
    BOOST_REQUIRE(DecodeHexTx(bound_tx, bound_response["hex"].get_str()));
    pqshielded::Payload bound_payload;
    BOOST_REQUIRE(pqshielded::DecodePayload(CTransaction(bound_tx), bound_payload));
    BOOST_CHECK(bound_payload.statement != payload.statement);
    BOOST_REQUIRE_EQUAL(bound_payload.authorizations.size(), tx.vin.size());
    BOOST_CHECK_EQUAL(bound_response["statement"].get_str(), HexStr(bound_payload.statement));

    auto immature_tx = tx;
    immature_tx.vin[0].prevout = COutPoint(uint256S("02"), 0);
    {
        LOCK(cs_main);
        pcoinsTip->AddCoin(immature_tx.vin[0].prevout,
            Coin(CTxOut(121, pq::GetScript(id)), chainActive.Height(), true, false), false);
    }
    BOOST_CHECK_EXCEPTION(CallRPC("bindshieldedexperiment " + EncodeHexTx(CTransaction(immature_tx))), std::runtime_error,
        [](const std::runtime_error& e) { return std::string(e.what()).find("premature-spend") != std::string::npos; });

    auto missing_tx = tx;
    missing_tx.vin[0].prevout = COutPoint(uint256S("03"), 0);
    const auto missing_hex = EncodeHexTx(CTransaction(missing_tx));
    BOOST_CHECK_EXCEPTION(CallRPC("bindshieldedexperiment " + missing_hex), std::runtime_error,
        [](const std::runtime_error& e) { return std::string(e.what()).find("missing-funding-input") != std::string::npos; });
    const auto network = Params().NetworkIDString();
    SelectParams(CBaseChainParams::TESTNET);
    BOOST_CHECK_EXCEPTION(CallRPC("bindshieldedexperiment 00"), std::runtime_error,
        [](const std::runtime_error& e) { return std::string(e.what()).find("TX decode failed") != std::string::npos; });
    BOOST_CHECK_EXCEPTION(CallRPC("signshieldedexperiment 00"), std::runtime_error,
        [](const std::runtime_error& e) { return std::string(e.what()).find("TX decode failed") != std::string::npos; });
    SelectParams(CBaseChainParams::MAIN);
    BOOST_CHECK_EXCEPTION(CallRPC("signshieldedexperiment 00"), std::runtime_error,
        [](const std::runtime_error& e) { return std::string(e.what()).find("Unsupported shielded network") != std::string::npos; });
    SelectParams(network);

    BOOST_REQUIRE(m_wallet.EncryptWallet(PASSPHRASE));
    BOOST_REQUIRE(m_wallet.Unlock(PASSPHRASE, true));
    BOOST_CHECK_EXCEPTION(CallRPC("signshieldedexperiment 00"), std::runtime_error,
        [](const std::runtime_error& e) { return std::string(e.what()).find("walletpassphrase") != std::string::npos; });
    BOOST_REQUIRE(m_wallet.Unlock(PASSPHRASE));
    BOOST_CHECK_EXCEPTION(CallRPC("signshieldedexperiment 00"), std::runtime_error,
        [](const std::runtime_error& e) { return std::string(e.what()).find("TX decode failed") != std::string::npos; });
}
#endif

BOOST_AUTO_TEST_CASE(pq_stake_split_settings_remain_available_over_rpc)
{
    BOOST_CHECK_NO_THROW(CallRPC("setstakesplitthreshold 500"));
    BOOST_CHECK_EQUAL(m_wallet.GetStakeSplitThreshold(), 500 * COIN);
    BOOST_CHECK_NO_THROW(CallRPC("getstakesplitthreshold"));
    BOOST_CHECK_NO_THROW(CallRPC("setstakesplitthreshold 0"));
    BOOST_CHECK_EQUAL(m_wallet.GetStakeSplitThreshold(), 0);
    BOOST_CHECK_THROW(CallRPC("setstakesplitthreshold -1"), std::runtime_error);
}

BOOST_AUTO_TEST_CASE(plaintext_pq_keys_persist_sign_and_migrate_on_encryption)
{
    std::string address;
    BOOST_REQUIRE(m_wallet.GeneratePQAddress(address));
    pq::KeyID id;
    BOOST_REQUIRE(pq::DecodeAddress(address, "regtest", id));
    mldsa44::Key key;
    BOOST_REQUIRE(m_wallet.GetPQKey(id, key, false));
    const auto public_key = key.GetPublicKey();
    const std::vector<unsigned char> message{1, 2, 3};
    std::vector<unsigned char> signature;
    BOOST_REQUIRE(key.Sign(message, {}, signature));
    BOOST_CHECK(mldsa44::Verify(public_key, message, {}, signature));
    BOOST_REQUIRE(m_wallet.BackupWallet((GetDataDir() / "plaintext-pq-backup.dat").string(), true));

    CWallet loaded("plaintext-pq-reload", WalletDatabase::CreateDummy());
    BOOST_REQUIRE_EQUAL(WalletBatch(m_wallet.GetDBHandle()).LoadWallet(&loaded), DB_LOAD_OK);
    BOOST_CHECK(!loaded.IsCrypted());
    BOOST_REQUIRE(loaded.GetPQKey(id, key, false));
    BOOST_CHECK(key.GetPublicKey() == public_key);

    BOOST_REQUIRE(m_wallet.EncryptWallet(PASSPHRASE));
    BOOST_CHECK(m_wallet.IsCrypted());
    BOOST_CHECK(!m_wallet.GetPQKey(id, key, false));
    BOOST_CHECK(!m_wallet.Unlock(NEW_PASSPHRASE));
    BOOST_REQUIRE(m_wallet.Unlock(PASSPHRASE));
    BOOST_REQUIRE(m_wallet.GetPQKey(id, key, false));
    BOOST_CHECK(key.GetPublicKey() == public_key);

    CWallet encrypted_reload("encrypted-pq-reload", WalletDatabase::CreateDummy());
    BOOST_REQUIRE_EQUAL(WalletBatch(m_wallet.GetDBHandle()).LoadWallet(&encrypted_reload), DB_LOAD_OK);
    BOOST_CHECK(encrypted_reload.IsLocked());
    BOOST_CHECK(!encrypted_reload.GetPQKey(id, key, false));
    BOOST_REQUIRE(encrypted_reload.Unlock(PASSPHRASE));
    BOOST_REQUIRE(encrypted_reload.GetPQKey(id, key, false));
    BOOST_CHECK(key.GetPublicKey() == public_key);
}

BOOST_AUTO_TEST_CASE(unencrypted_pq_rpc_creation_and_operator_recovery)
{
    const auto address = CallRPC("getnewpqaddress")["address"].get_str();
    pq::KeyID id;
    BOOST_REQUIRE(pq::DecodeAddress(address, "regtest", id));
    mldsa44::Key key;
    BOOST_CHECK(m_wallet.GetPQKey(id, key, false));

    UpdateNetworkUpgradeParameters(Consensus::UPGRADE_PQ_MASTERNODES, 1);
    const auto created = CallRPC("createpqoperator");
    BOOST_CHECK(created["recovery_only"].get_bool());
    BOOST_REQUIRE_EQUAL(m_wallet.GetPQOperators().size(), 1U);
    const auto operator_bytes = ParseHex(created["publickey"].get_str());
    mldsa44::PublicKey operator_public{};
    std::copy(operator_bytes.begin(), operator_bytes.end(), operator_public.begin());
    BOOST_REQUIRE(m_wallet.EncryptWallet(PASSPHRASE));
    BOOST_REQUIRE(m_wallet.Unlock(PASSPHRASE));
    std::string credential;
    std::string reason;
    BOOST_REQUIRE(m_wallet.ExportPQOperatorConfig(operator_public, credential, reason));
    mldsa44::Key exported;
    BOOST_REQUIRE(pqwallet::DecodeOperatorConfig(credential, "regtest",
                                                 Params().GetConsensus().hashGenesisBlock, exported, reason));
    BOOST_CHECK(exported.GetPublicKey() == operator_public);
    UpdateNetworkUpgradeParameters(Consensus::UPGRADE_PQ_MASTERNODES, Consensus::NetworkUpgrade::NO_ACTIVATION_HEIGHT);
}

BOOST_AUTO_TEST_CASE(plaintext_pq_record_corruption_and_mixed_encryption_are_rejected)
{
    DiskWallet source("pq-plaintext-corruption", WalletDatabase::Create(GetDataDir() / "pq-plaintext-corruption"));
    bool first_run;
    BOOST_REQUIRE_EQUAL(source.LoadWallet(first_run), DB_LOAD_OK);
    std::string address;
    BOOST_REQUIRE(source.GeneratePQAddress(address));
    pq::KeyID id;
    BOOST_REQUIRE(pq::DecodeAddress(address, "regtest", id));
    pqwallet::Record plaintext;
    {
        BerkeleyBatch batch(source.GetDBHandle());
        BOOST_REQUIRE(batch.Read(std::make_pair(std::string("pqkey44"), id), plaintext));
    }
    CheckWrongNetworkLoad(source, CBaseChainParams::TESTNET);
    auto corrupt = plaintext;
    corrupt.plaintext_seed.bytes[0] ^= 1;
    {
        BerkeleyBatch batch(source.GetDBHandle());
        BOOST_REQUIRE(batch.Write(std::make_pair(std::string("pqkey44"), id), corrupt));
    }
    CWallet corrupt_load("pq-plaintext-corrupt-load", WalletDatabase::CreateDummy());
    BOOST_CHECK_EQUAL(WalletBatch(source.GetDBHandle()).LoadWallet(&corrupt_load), DB_CORRUPT);

    {
        BerkeleyBatch batch(source.GetDBHandle());
        BOOST_REQUIRE(batch.Write(std::make_pair(std::string("pqkey44"), id), plaintext));
    }
    BOOST_REQUIRE(source.EncryptWallet(PASSPHRASE));
    {
        BerkeleyBatch batch(source.GetDBHandle());
        BOOST_REQUIRE(batch.Write(std::make_pair(std::string("pqkey44"), id), plaintext));
    }
    CWallet mixed_load("pq-mixed-encryption-load", WalletDatabase::CreateDummy());
    BOOST_CHECK_EQUAL(WalletBatch(source.GetDBHandle()).LoadWallet(&mixed_load), DB_CORRUPT);
}

BOOST_AUTO_TEST_CASE(automatic_backups_are_unique_and_include_new_plaintext_pq_keys)
{
    CWallet sanitized_name("a b", WalletDatabase::CreateDummy());
    CWallet canonical_name("ab", WalletDatabase::CreateDummy());
    BOOST_CHECK(sanitized_name.GetUniqueWalletBackupName() != canonical_name.GetUniqueWalletBackupName());
    BOOST_CHECK(m_wallet.GetUniqueWalletBackupName().rfind("pq-fixture.", 0) == 0);

    struct RestoreBackupSetting {
        ~RestoreBackupSetting() { gArgs.ForceSetArg("-createwalletbackups", "0"); }
    } restore;
    gArgs.ForceSetArg("-createwalletbackups", "10");
    const auto directory = GetDataDir() / "backups";
    fs::create_directories(directory);
    const auto files = [&] {
        std::vector<fs::path> result;
        for (const auto& item : fs::directory_iterator(directory)) {
            if (fs::is_regular_file(item.status()) && item.path().stem().string() == "pq-fixture")
                result.push_back(item.path());
        }
        return result;
    };
    const auto before = files();
    std::string warning, error;
    BOOST_REQUIRE(AutoBackupWallet(m_wallet, warning, error));
    BOOST_REQUIRE(AutoBackupWallet(m_wallet, warning, error));
    const auto repeated = files();
    BOOST_REQUIRE_EQUAL(repeated.size(), before.size() + 2);
    BOOST_CHECK(repeated[repeated.size() - 1] != repeated[repeated.size() - 2]);

    std::string address;
    BOOST_REQUIRE(m_wallet.GeneratePQAddress(address));
    const auto after_generation = files();
    BOOST_REQUIRE_EQUAL(after_generation.size(), repeated.size() + 1);

    gArgs.ForceSetArg("-createwalletbackups", "0");
    BOOST_REQUIRE(m_wallet.GeneratePQAddress(address));
    BOOST_CHECK_EQUAL(files().size(), after_generation.size());

    gArgs.ForceSetArg("-createwalletbackups", "10");
    for (int i = 0; i < 12; ++i) {
        BOOST_REQUIRE(m_wallet.GeneratePQAddress(address));
    }
    const auto final_address = address;
    const auto retained = files();
    BOOST_REQUIRE_EQUAL(retained.size(), 10);

    {
        struct RestoreBackupDirectory {
            fs::path original;
            fs::path saved;
            bool moved{false};
            ~RestoreBackupDirectory()
            {
                if (!moved) return;
                if (fs::exists(original) && !fs::is_directory(original)) fs::remove(original);
                if (fs::exists(saved)) fs::rename(saved, original);
            }
        } restore_directory{directory, GetDataDir() / "backups-pq-test-saved"};
        BOOST_REQUIRE(!fs::exists(restore_directory.saved));
        fs::rename(restore_directory.original, restore_directory.saved);
        restore_directory.moved = true;
        std::ofstream blocker(restore_directory.original.string());
        BOOST_REQUIRE(blocker.good());
        blocker.close();
        const auto addresses_before_failure = m_wallet.GetPQAddresses();
        address = "not-empty";
        BOOST_CHECK(!m_wallet.GeneratePQAddress(address));
        BOOST_CHECK(address.empty());
        BOOST_CHECK(m_wallet.GetPQAddresses() == addresses_before_failure);
    }

    m_wallet.GetDBHandle().Flush(true);
    bool newest_contains_final_key = false;
    for (const auto& path : retained) {
        DiskWallet backup(path.filename().string(), WalletDatabase::Create(path));
        bool first_run;
        BOOST_REQUIRE_EQUAL(backup.LoadWallet(first_run), DB_LOAD_OK);
        mldsa44::Key key;
        if (backup.GetPQKey(final_address, key)) newest_contains_final_key = true;
    }
    BOOST_CHECK(newest_contains_final_key);
}

BOOST_AUTO_TEST_CASE(empty_wallet_passphrase_authentication)
{
    const SecureString wrong_passphrase = "wrong-pq-test-passphrase";
    BOOST_REQUIRE(m_wallet.EncryptWallet(PASSPHRASE));
    BOOST_CHECK(m_wallet.IsLocked());
    BOOST_CHECK(!m_wallet.Unlock(wrong_passphrase));
    BOOST_REQUIRE(m_wallet.Unlock(PASSPHRASE));
}

BOOST_AUTO_TEST_CASE(operator_identity_requires_verified_recovery_snapshot)
{
    UpdateNetworkUpgradeParameters(Consensus::UPGRADE_PQ_MASTERNODES, 1);
    const auto backup = GetDataDir() / "pq-operator-recovery.dat";
    const auto retry_backup = GetDataDir() / "pq-operator-recovery-retry.dat";
    mldsa44::PublicKey public_key{};
    std::string reason;
    const auto missing = GetDataDir() / "missing-operator-backup" / "wallet.dat";
    BOOST_CHECK(!m_wallet.PreparePQOperator(missing, public_key, reason));
    BOOST_CHECK(public_key == mldsa44::PublicKey{});
    BOOST_CHECK(m_wallet.GetPQOperators().empty());
    BOOST_REQUIRE(m_wallet.EncryptWallet(PASSPHRASE));
    BOOST_REQUIRE(m_wallet.Unlock(PASSPHRASE, true));
    BOOST_CHECK(!m_wallet.PreparePQOperator(backup, public_key, reason));
    BOOST_REQUIRE(m_wallet.Unlock(PASSPHRASE, false));
    BOOST_CHECK(!m_wallet.PreparePQOperator(missing, public_key, reason));
    BOOST_CHECK(public_key == mldsa44::PublicKey{});
    BOOST_CHECK(m_wallet.GetPQOperators().empty());
    BOOST_REQUIRE_MESSAGE(m_wallet.PreparePQOperator(retry_backup, public_key, reason), reason);
    BOOST_CHECK(reason.empty());
    BOOST_CHECK(fs::is_regular_file(retry_backup));
    BOOST_REQUIRE_EQUAL(m_wallet.GetPQOperators().size(), 1U);
    BOOST_CHECK(m_wallet.GetPQOperators().front() == public_key);
    BOOST_CHECK(m_wallet.GetPQAddresses().empty());
    const auto id = pq::GetID(public_key, "regtest");
    BOOST_REQUIRE(id);
    mldsa44::Key spending_key;
    BOOST_CHECK(!m_wallet.GetPQKey(*id, spending_key, false));
    BOOST_CHECK(!spending_key.IsValid());
    BOOST_REQUIRE(m_wallet.Lock());
    BOOST_CHECK_EQUAL(m_wallet.GetPQOperators().size(), 1U);
    BOOST_CHECK(!m_wallet.PreparePQOperator(backup, public_key, reason));
    BOOST_CHECK(public_key == mldsa44::PublicKey{});
    BOOST_REQUIRE(m_wallet.Unlock(PASSPHRASE));
    BOOST_REQUIRE(m_wallet.ChangeWalletPassphrase(PASSPHRASE, NEW_PASSPHRASE));
    BOOST_REQUIRE(m_wallet.Lock());
    BOOST_CHECK(!m_wallet.Unlock(PASSPHRASE));
    BOOST_REQUIRE(m_wallet.Unlock(NEW_PASSPHRASE));
    UpdateNetworkUpgradeParameters(Consensus::UPGRADE_PQ_MASTERNODES, Consensus::NetworkUpgrade::NO_ACTIVATION_HEIGHT);
    BOOST_CHECK(!m_wallet.PreparePQOperator(GetDataDir() / "disabled.dat", public_key, reason));
    CheckWrongNetworkLoad(m_wallet, CBaseChainParams::MAIN);
}

BOOST_AUTO_TEST_CASE(operator_export_cannot_bypass_controller_authorization)
{
    UpdateNetworkUpgradeParameters(Consensus::UPGRADE_PQ_MASTERNODES, 1);
    const auto destination = GetDataDir() / "must-not-exist";
    mldsa44::PublicKey public_key{};
    std::string reason;
    const auto denied = [&](const mldsa44::PublicKey& key) {
        BOOST_CHECK(!m_wallet.ExportPQOperator(key, destination, reason));
        std::string credential = "must-clear-on-failure";
        BOOST_CHECK(!m_wallet.ExportPQOperatorConfig(key, credential, reason));
        BOOST_CHECK(credential.empty());
    };
    denied(public_key);
    BOOST_CHECK(reason.find("Unknown or unbacked") != std::string::npos);
    BOOST_REQUIRE(m_wallet.EncryptWallet(PASSPHRASE));
    denied(public_key);
    BOOST_CHECK(reason.find("fully unlocked") != std::string::npos);
    BOOST_REQUIRE(m_wallet.Unlock(PASSPHRASE));
    BOOST_REQUIRE(m_wallet.PreparePQOperator({}, public_key, reason));
    BOOST_REQUIRE(m_wallet.PreparePQOperator(GetDataDir() / "export-recovery.dat", public_key, reason));
    BOOST_REQUIRE(m_wallet.Lock());
    BOOST_REQUIRE(m_wallet.Unlock(PASSPHRASE, true));
    denied(public_key);
    BOOST_CHECK(reason.find("fully unlocked") != std::string::npos);
    BOOST_REQUIRE(m_wallet.Unlock(PASSPHRASE, false));
    std::string spending_address;
    BOOST_REQUIRE(m_wallet.GeneratePQAddress(spending_address));
    mldsa44::Key spending_key;
    BOOST_REQUIRE(m_wallet.GetPQKey(spending_address, spending_key));
    denied(spending_key.GetPublicKey());
    BOOST_CHECK(reason.find("Unknown or unbacked") != std::string::npos);
    UpdateNetworkUpgradeParameters(Consensus::UPGRADE_PQ_MASTERNODES, Consensus::NetworkUpgrade::NO_ACTIVATION_HEIGHT);
    denied(public_key);
    BOOST_CHECK(reason.find("scheduled masternodes") != std::string::npos);
    SelectParams(CBaseChainParams::TESTNET);
    denied(public_key);
    BOOST_CHECK(reason.find("Unknown or unbacked") != std::string::npos);
    SelectParams(CBaseChainParams::MAIN);
    denied(public_key);
    BOOST_CHECK(reason.find("Unknown or unbacked") != std::string::npos);
    SelectParams(CBaseChainParams::REGTEST);
    BOOST_CHECK(!fs::exists(destination));
}

BOOST_AUTO_TEST_CASE(operator_failed_snapshot_reuses_one_persisted_pending_key)
{
    UpdateNetworkUpgradeParameters(Consensus::UPGRADE_PQ_MASTERNODES, 1);
    const auto path = GetDataDir() / "operator-pending";
    mldsa44::PublicKey pending_public{}, returned{};
    std::string reason;
    {
        DiskWallet original("operator-pending", WalletDatabase::Create(path));
        bool first_run;
        BOOST_REQUIRE_EQUAL(original.LoadWallet(first_run), DB_LOAD_OK);
        BOOST_REQUIRE(original.EncryptWallet(PASSPHRASE));
        BOOST_REQUIRE(original.Unlock(PASSPHRASE));
        for (int attempt = 0; attempt < 3; ++attempt) {
            BOOST_CHECK(!original.PreparePQOperator(GetDataDir() / "missing-pending" / "wallet.dat", returned, reason));
            BOOST_CHECK(returned == mldsa44::PublicKey{});
            BOOST_CHECK(original.GetPQOperators().empty());
        }
        BerkeleyBatch batch(original.GetDBHandle());
        Dbc* cursor = batch.GetCursor();
        BOOST_REQUIRE(cursor);
        unsigned count = 0;
        while (true) {
            CDataStream key(SER_DISK, CLIENT_VERSION), value(SER_DISK, CLIENT_VERSION);
            const int ret = batch.ReadAtCursor(cursor, key, value);
            if (ret == DB_NOTFOUND) break;
            BOOST_REQUIRE_EQUAL(ret, 0);
            std::string type;
            key >> type;
            if (type != "pqoperatorrecovery44") continue;
            pqwallet::OperatorRecovery recovery;
            value >> recovery;
            BOOST_CHECK_EQUAL(recovery.backed, 0);
            pending_public = recovery.record.public_key;
            ++count;
        }
        cursor->close();
        BOOST_REQUIRE_EQUAL(count, 1U);
    }
    {
        DiskWallet restarted("operator-pending", WalletDatabase::Create(path));
        bool first_run;
        BOOST_REQUIRE_EQUAL(restarted.LoadWallet(first_run), DB_LOAD_OK);
        BOOST_CHECK(restarted.GetPQOperators().empty());
        BOOST_REQUIRE(restarted.Unlock(PASSPHRASE));
        BOOST_REQUIRE(restarted.PreparePQOperator(GetDataDir() / "pending-retry.dat", returned, reason));
        BOOST_CHECK(returned == pending_public);
        BOOST_REQUIRE_EQUAL(restarted.GetPQOperators().size(), 1U);
        BOOST_CHECK(restarted.GetPQAddresses().empty());
    }
    UpdateNetworkUpgradeParameters(Consensus::UPGRADE_PQ_MASTERNODES, Consensus::NetworkUpgrade::NO_ACTIVATION_HEIGHT);
}

BOOST_AUTO_TEST_CASE(operator_recovery_snapshot_retries_after_restore)
{
    UpdateNetworkUpgradeParameters(Consensus::UPGRADE_PQ_MASTERNODES, 1);
    const auto original_path = GetDataDir() / "operator-original";
    const auto backup = GetDataDir() / "operator-backup.dat";
    const auto retry_backup = GetDataDir() / "operator-retry.dat";
    mldsa44::PublicKey first{}, second{};
    std::string reason;
    {
        DiskWallet original("operator-original", WalletDatabase::Create(original_path));
        bool first_run;
        BOOST_REQUIRE_EQUAL(original.LoadWallet(first_run), DB_LOAD_OK);
        BOOST_REQUIRE(original.EncryptWallet(PASSPHRASE));
        BOOST_REQUIRE(original.Unlock(PASSPHRASE));
        BOOST_REQUIRE_MESSAGE(original.PreparePQOperator(backup, first, reason), reason);
    }
    {
        DiskWallet restored("operator-backup", WalletDatabase::Create(backup));
        bool first_run;
        BOOST_REQUIRE_EQUAL(restored.LoadWallet(first_run), DB_LOAD_OK);
        BOOST_CHECK(restored.IsLocked());
        BOOST_CHECK(restored.GetPQOperators().empty()); // Snapshot captured pending state.
        BOOST_REQUIRE(restored.Unlock(PASSPHRASE));
        BOOST_REQUIRE_MESSAGE(restored.PreparePQOperator(retry_backup, second, reason), reason);
        BOOST_CHECK(first == second); // Retry the recovered seed, never generate a replacement.
        BOOST_CHECK(restored.GetPQAddresses().empty());
        BOOST_REQUIRE_MESSAGE(restored.PreparePQOperator(GetDataDir() / "operator-third.dat", second, reason), reason);
        BOOST_CHECK(first != second);
        BOOST_CHECK_EQUAL(restored.GetPQOperators().size(), 2U);
    }
    UpdateNetworkUpgradeParameters(Consensus::UPGRADE_PQ_MASTERNODES, Consensus::NetworkUpgrade::NO_ACTIVATION_HEIGHT);
}

BOOST_AUTO_TEST_CASE(operator_recovery_corruption_and_namespace_gates)
{
    UpdateNetworkUpgradeParameters(Consensus::UPGRADE_PQ_MASTERNODES, 1);
    BOOST_REQUIRE(m_wallet.EncryptWallet(PASSPHRASE));
    BOOST_REQUIRE(m_wallet.Unlock(PASSPHRASE));
    mldsa44::PublicKey public_key{};
    std::string reason;
    BOOST_REQUIRE(m_wallet.PreparePQOperator(GetDataDir() / "operator-corruption.dat", public_key, reason));
    const auto genesis = Params().GetConsensus().hashGenesisBlock;
    const auto id = pq::GetID(public_key, "regtest");
    BOOST_REQUIRE(id);
    const auto dbkey = std::make_pair(std::string("pqoperatorrecovery44"), std::make_pair(genesis, *id));
    pqwallet::OperatorRecovery recovery;
    {
        BerkeleyBatch batch(m_wallet.GetDBHandle());
        BOOST_REQUIRE(batch.Read(dbkey, recovery));
    }
    BOOST_CHECK_EQUAL(recovery.record.version, 3);
    BOOST_CHECK_EQUAL(recovery.backed, 1);
    BOOST_CHECK(WalletBatch::IsKeyType("pqoperatorrecovery44"));
    auto spending = recovery.record;
    spending.version = 1;
    BOOST_CHECK(!m_wallet.LoadPQKey(*id, spending));
    BOOST_CHECK(m_wallet.GetPQAddresses().empty());
    CheckWrongNetworkLoad(m_wallet, CBaseChainParams::TESTNET);
    for (int corruption = 0; corruption < 6; ++corruption) {
        auto bad = recovery;
        if (corruption == 0) bad.record.version = 2;
        if (corruption == 1) bad.record.public_key[0] ^= 1;
        if (corruption == 2) bad.backed = 2;
        if (corruption == 3) bad.record.encrypted_seed[0] ^= 1;
        {
            BerkeleyBatch batch(m_wallet.GetDBHandle());
            if (corruption == 4) BOOST_REQUIRE(batch.Write(dbkey, std::make_pair(bad, uint8_t{0})));
            else if (corruption == 5) BOOST_REQUIRE(batch.Write(dbkey, std::array<unsigned char, 1385>{}));
            else BOOST_REQUIRE(batch.Write(dbkey, bad));
        }
        CWallet loaded("operator-corrupt", WalletDatabase::CreateDummy());
        const auto result = WalletBatch(m_wallet.GetDBHandle()).LoadWallet(&loaded);
        if (corruption == 3) {
            BOOST_REQUIRE_EQUAL(result, DB_LOAD_OK);
            BOOST_CHECK(!loaded.Unlock(PASSPHRASE));
            BOOST_CHECK(loaded.IsLocked());
        } else BOOST_CHECK_EQUAL(result, DB_CORRUPT);
    }
    {
        BerkeleyBatch batch(m_wallet.GetDBHandle());
        BOOST_REQUIRE(batch.Erase(dbkey));
        BOOST_REQUIRE(batch.Write(std::make_pair(std::string("pqoperatorrecovery44"),
                                                std::make_pair(uint256S("1234"), *id)), recovery));
    }
    CWallet wrong_chain("operator-wrong-genesis", WalletDatabase::CreateDummy());
    BOOST_CHECK_EQUAL(WalletBatch(m_wallet.GetDBHandle()).LoadWallet(&wrong_chain), DB_CORRUPT);
    {
        BerkeleyBatch batch(m_wallet.GetDBHandle());
        BOOST_REQUIRE(batch.Erase(std::make_pair(std::string("pqoperatorrecovery44"),
                                                std::make_pair(uint256S("1234"), *id))));
        BOOST_REQUIRE(batch.Write(dbkey, recovery));
        for (const auto& master : m_wallet.mapMasterKeys)
            BOOST_REQUIRE(batch.Erase(std::make_pair(std::string("mkey"), master.first)));
    }
    CWallet no_master("operator-no-master", WalletDatabase::CreateDummy());
    BOOST_CHECK_EQUAL(WalletBatch(m_wallet.GetDBHandle()).LoadWallet(&no_master), DB_CORRUPT);
    UpdateNetworkUpgradeParameters(Consensus::UPGRADE_PQ_MASTERNODES, Consensus::NetworkUpgrade::NO_ACTIVATION_HEIGHT);
}

BOOST_AUTO_TEST_CASE(encryption_lock_staking_and_network_gates)
{
    std::string address;
    BOOST_REQUIRE(m_wallet.GeneratePQAddress(address));
    EncryptTestWallet(m_wallet);
    std::string denied_address;
    BOOST_CHECK(!m_wallet.GeneratePQAddress(denied_address));
    BOOST_REQUIRE(m_wallet.Unlock(PASSPHRASE, true));
    BOOST_CHECK(!m_wallet.GeneratePQAddress(denied_address));
    BOOST_REQUIRE(m_wallet.Unlock(PASSPHRASE, false));
    mldsa44::Key key;
    BOOST_REQUIRE(m_wallet.GetPQKey(address, key));
    const auto pub = key.GetPublicKey();
    BOOST_REQUIRE(m_wallet.Lock());
    BOOST_CHECK(!m_wallet.GetPQKey(address, key));
    BOOST_CHECK(!key.IsValid());
    BOOST_CHECK_EQUAL(m_wallet.GetPQAddresses().size(), 1U);
    BOOST_REQUIRE(m_wallet.Unlock(PASSPHRASE, true));
    BOOST_CHECK(!m_wallet.GetPQKey(address, key));
    BOOST_REQUIRE(m_wallet.Unlock(PASSPHRASE, false));
    BOOST_REQUIRE(m_wallet.GetPQKey(address, key));
    BOOST_CHECK(key.GetPublicKey() == pub);
    CheckWrongNetworkLoad(m_wallet, CBaseChainParams::TESTNET);
    SelectParams(CBaseChainParams::MAIN);
    BOOST_CHECK(!m_wallet.GetPQKey(address, key));
    BOOST_CHECK(!key.IsValid());
    SelectParams(CBaseChainParams::REGTEST);
}

BOOST_AUTO_TEST_CASE(binary_backup_restore_and_passphrase_change)
{
    const auto original_path = GetDataDir() / "pq-original";
    const auto backup_path = GetDataDir() / "pq-backup";
    fs::create_directories(backup_path);
    std::vector<std::string> addresses;
    mldsa44::PublicKey public_key;
    {
        DiskWallet original("pq-original", WalletDatabase::Create(original_path));
        bool first_run;
        BOOST_REQUIRE_EQUAL(original.LoadWallet(first_run), DB_LOAD_OK);
        EncryptTestWallet(original);
        BOOST_REQUIRE(original.Unlock(PASSPHRASE));
        std::string address;
        BOOST_REQUIRE(original.GeneratePQAddress(address));
        std::string second;
        BOOST_REQUIRE(original.GeneratePQAddress(second));
        BOOST_CHECK(address != second);
        addresses = original.GetPQAddresses();
        BOOST_REQUIRE_EQUAL(addresses.size(), 2U);
        mldsa44::Key key;
        BOOST_REQUIRE(original.GetPQKey(addresses[0], key));
        public_key = key.GetPublicKey();
        BOOST_REQUIRE(original.ChangeWalletPassphrase(PASSPHRASE, NEW_PASSPHRASE));
        BOOST_REQUIRE(original.Lock());
        BOOST_REQUIRE(original.BackupWallet(backup_path.string()));
    }
    for (const auto& path : {original_path, backup_path}) {
        DiskWallet restored(path.filename().string(), WalletDatabase::Create(path));
        bool first_run;
        BOOST_REQUIRE_EQUAL(restored.LoadWallet(first_run), DB_LOAD_OK);
        BOOST_CHECK(restored.IsLocked());
        BOOST_CHECK(restored.GetPQAddresses() == addresses);
        mldsa44::Key key;
        BOOST_CHECK(!restored.GetPQKey(addresses[0], key));
        BOOST_CHECK(!restored.Unlock(PASSPHRASE));
        BOOST_REQUIRE(restored.Unlock(NEW_PASSPHRASE));
        BOOST_REQUIRE(restored.GetPQKey(addresses[0], key));
        BOOST_CHECK(key.GetPublicKey() == public_key);
        const std::vector<unsigned char> message{0, 1, 255};
        std::vector<unsigned char> signature;
        BOOST_REQUIRE(key.Sign(message, {}, signature));
        BOOST_CHECK(mldsa44::Verify(public_key, message, {}, signature));
        BOOST_REQUIRE(restored.Lock());
    }
}

BOOST_AUTO_TEST_CASE(corrupt_records_are_not_silently_ignored)
{
    EncryptTestWallet(m_wallet);
    BOOST_REQUIRE(m_wallet.Unlock(PASSPHRASE));
    std::string address;
    BOOST_REQUIRE(m_wallet.GeneratePQAddress(address));
    pq::KeyID id;
    BOOST_REQUIRE(pq::DecodeAddress(address, "regtest", id));
    pqwallet::Record record;
    {
        BerkeleyBatch batch(m_wallet.GetDBHandle());
        BOOST_REQUIRE(batch.Read(std::make_pair(std::string("pqkey44"), id), record));
    }
    BOOST_CHECK(!m_wallet.LoadPQKey(id, record));
    auto wrong_id = id;
    wrong_id[0] ^= 1;
    BOOST_CHECK(!m_wallet.LoadPQKey(wrong_id, record));
    BOOST_CHECK(WalletBatch::IsKeyType("pqkey44"));
    for (bool valid : {true, false}) {
        auto recover_record = record;
        if (!valid) recover_record.version = 2;
        CDataStream key_bytes(SER_DISK, CLIENT_VERSION), value_bytes(SER_DISK, CLIENT_VERSION);
        key_bytes << std::make_pair(std::string("pqkey44"), id);
        value_bytes << recover_record;
        CWallet recovery("recovery", WalletDatabase::CreateDummy());
        BOOST_CHECK_EQUAL(WalletBatch::RecoverKeysOnlyFilter(&recovery, key_bytes, value_bytes), valid);
    }
    for (int corruption = 0; corruption < 3; ++corruption) {
        auto bad = record;
        if (corruption == 0) bad.version = 2;
        if (corruption == 1) bad.public_key[0] ^= 1;
        if (corruption == 2) bad.encrypted_seed[0] ^= 1;
        {
            BerkeleyBatch batch(m_wallet.GetDBHandle());
            BOOST_REQUIRE(batch.Write(std::make_pair(std::string("pqkey44"), id), bad));
        }
        CWallet loaded("corrupt", WalletDatabase::CreateDummy());
        const auto result = WalletBatch(m_wallet.GetDBHandle()).LoadWallet(&loaded);
        if (corruption < 2) {
            BOOST_CHECK_EQUAL(result, DB_CORRUPT);
        } else {
            BOOST_REQUIRE_EQUAL(result, DB_LOAD_OK);
            BOOST_CHECK(!loaded.Unlock(PASSPHRASE));
            BOOST_CHECK(loaded.IsLocked());
        }
    }
    // Exact record sizes, including key/value trailing bytes, are mandatory.
    for (int malformed = 0; malformed < 3; ++malformed) {
        {
            BerkeleyBatch batch(m_wallet.GetDBHandle());
            const auto dbkey = std::make_pair(std::string("pqkey44"), id);
            if (malformed == 0) BOOST_REQUIRE(batch.Write(dbkey, std::make_pair(record, uint8_t{0})));
            if (malformed == 1) BOOST_REQUIRE(batch.Write(dbkey, std::array<unsigned char, 1384>{}));
            if (malformed == 2) {
                BOOST_REQUIRE(batch.Erase(dbkey));
                BOOST_REQUIRE(batch.Write(std::make_pair(dbkey, uint8_t{0}), record));
            }
        }
        CWallet loaded("malformed", WalletDatabase::CreateDummy());
        BOOST_CHECK_EQUAL(WalletBatch(m_wallet.GetDBHandle()).LoadWallet(&loaded), DB_CORRUPT);
    }
    {
        BerkeleyBatch batch(m_wallet.GetDBHandle());
        BOOST_REQUIRE(batch.Erase(std::make_pair(std::make_pair(std::string("pqkey44"), id), uint8_t{0})));
        BOOST_REQUIRE(batch.Write(std::make_pair(std::string("pqkey44"), id), record));
    }
    SelectParams(CBaseChainParams::MAIN);
    CWallet wrong_network("wrong-network", WalletDatabase::CreateDummy());
    BOOST_CHECK_EQUAL(WalletBatch(m_wallet.GetDBHandle()).LoadWallet(&wrong_network), DB_CORRUPT);
    SelectParams(CBaseChainParams::REGTEST);
}

BOOST_AUTO_TEST_CASE(missing_master_key_is_corrupt)
{
    EncryptTestWallet(m_wallet);
    BOOST_REQUIRE(m_wallet.Unlock(PASSPHRASE));
    std::string address;
    BOOST_REQUIRE(m_wallet.GeneratePQAddress(address));
    {
        BerkeleyBatch batch(m_wallet.GetDBHandle());
        for (const auto& master : m_wallet.mapMasterKeys)
            BOOST_REQUIRE(batch.Erase(std::make_pair(std::string("mkey"), master.first)));
    }
    CWallet loaded("missing-master", WalletDatabase::CreateDummy());
    BOOST_CHECK_EQUAL(WalletBatch(m_wallet.GetDBHandle()).LoadWallet(&loaded), DB_CORRUPT);
}

BOOST_AUTO_TEST_CASE(rpc_addresses_use_only_the_pq_payment_path)
{
    const auto plaintext_created = CallRPC("getnewpqaddress");
    BOOST_CHECK(plaintext_created["experimental"].isNull());
    mldsa44::Key plaintext_key;
    BOOST_CHECK(m_wallet.GetPQKey(plaintext_created["address"].get_str(), plaintext_key));
    EncryptTestWallet(m_wallet);
    BOOST_REQUIRE(m_wallet.Unlock(PASSPHRASE));
    const auto created = CallPQRPC("getnewpqaddress");
    const auto address = created["address"].get_str();
    BOOST_CHECK(created["experimental"].isNull());
    BOOST_CHECK(created["payable"].get_bool());
    BOOST_CHECK(!IsValidDestination(DecodeDestination(address)));
    BOOST_CHECK_THROW(CallRPC("sendtoaddress " + address + " 1"), std::runtime_error);
    BOOST_CHECK_THROW(CallRPC("getnewpqaddress unexpected extra"), std::runtime_error);
    BOOST_CHECK_THROW(CallRPC("listpqaddresses unexpected"), std::runtime_error);
    BOOST_CHECK_THROW(CallRPC("dumpwallet unused"), std::runtime_error);
    BOOST_CHECK_THROW(CallRPC("dumpprivkey " + address), std::runtime_error);
    BOOST_REQUIRE(m_wallet.Lock());
    const auto listed = CallRPC("listpqaddresses");
    BOOST_CHECK_EQUAL(listed["addresses"].size(), 2U);
    const std::set<std::string> listed_addresses{listed["addresses"][0].get_str(), listed["addresses"][1].get_str()};
    BOOST_CHECK(listed_addresses.count(plaintext_created["address"].get_str()));
    BOOST_CHECK(listed_addresses.count(address));
    BOOST_CHECK(listed["payable"].get_bool());
    BOOST_CHECK_THROW(CallPQRPC("getnewpqaddress"), std::runtime_error);
}

BOOST_AUTO_TEST_CASE(rpc_address_creation_requires_a_successful_backup)
{
    EncryptTestWallet(m_wallet);
    BOOST_REQUIRE(m_wallet.Unlock(PASSPHRASE));
    const auto no_backup_address = CallRPC("getnewpqaddress")["address"].get_str();
    const auto addresses_without_backup = m_wallet.GetPQAddresses();
    BOOST_CHECK_EQUAL(addresses_without_backup.size(), 1U);
    BOOST_CHECK(std::find(addresses_without_backup.begin(), addresses_without_backup.end(), no_backup_address) !=
                addresses_without_backup.end());
    const auto key_count = addresses_without_backup.size();
    const auto missing_parent = GetDataDir() / "missing-pq-backup-dir" / "wallet.dat";
    BOOST_CHECK_EXCEPTION(CallRPC("getnewpqaddress " + missing_parent.string()), std::runtime_error,
        [](const std::runtime_error& e) { return std::string(e.what()).find("backup failed") != std::string::npos; });
    BOOST_CHECK_EQUAL(m_wallet.GetPQAddresses().size(), key_count);
    CWallet reloaded("pq-rpc-cleanup", WalletDatabase::CreateDummy());
    BOOST_REQUIRE_EQUAL(WalletBatch(m_wallet.GetDBHandle()).LoadWallet(&reloaded), DB_LOAD_OK);
    BOOST_CHECK_EQUAL(reloaded.GetPQAddresses().size(), key_count);
    const auto backup = GetDataDir() / "pq-rpc-address-backup.dat";
    const auto created = CallRPC("getnewpqaddress " + backup.string());
    BOOST_CHECK(fs::exists(backup));
    const auto addresses = m_wallet.GetPQAddresses();
    BOOST_CHECK(addresses.end() != std::find(addresses.begin(), addresses.end(), created["address"].get_str()));
}

BOOST_AUTO_TEST_CASE(encrypted_snapshots_are_exclusive_and_restorable)
{
    const auto plaintext_destination = GetDataDir() / "pq-plaintext-exclusive.dat";
    std::string plaintext_address;
    {
        DiskWallet plaintext_source("pq-plaintext-exclusive-source",
            WalletDatabase::Create(GetDataDir() / "pq-plaintext-exclusive-source"));
        bool source_first_run;
        BOOST_REQUIRE_EQUAL(plaintext_source.LoadWallet(source_first_run), DB_LOAD_OK);
        BOOST_REQUIRE(plaintext_source.GeneratePQAddress(plaintext_address));
        BOOST_REQUIRE(plaintext_source.BackupWallet(plaintext_destination.string(), true));
        plaintext_source.GetDBHandle().Flush(true);
    }
    DiskWallet plaintext_restored("pq-plaintext-exclusive", WalletDatabase::Create(plaintext_destination));
    bool plaintext_first_run;
    BOOST_REQUIRE_EQUAL(plaintext_restored.LoadWallet(plaintext_first_run), DB_LOAD_OK);
    BOOST_CHECK(!plaintext_restored.IsCrypted());
    mldsa44::Key plaintext_key;
    BOOST_REQUIRE(plaintext_restored.GetPQKey(plaintext_address, plaintext_key));

    const auto destination = GetDataDir() / "pq-exclusive.dat";
    EncryptTestWallet(m_wallet);
    BOOST_REQUIRE(m_wallet.Unlock(PASSPHRASE));
    std::string address;
    BOOST_REQUIRE(m_wallet.GeneratePQAddress(address));
    // Exercise multiple copy/readback chunks, not just a small wallet file.
    BOOST_REQUIRE(WalletBatch(m_wallet.GetDBHandle()).WriteName(address, std::string(200000, 'x')));
    BOOST_REQUIRE(m_wallet.BackupWallet(destination.string(), true));
    const auto read = [](const fs::path& path) {
        fsbridge::ifstream file(path, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(file), {});
    };
    const auto saved = read(destination);
    BOOST_REQUIRE_GT(saved.size(), 200000U);
    BOOST_CHECK(!m_wallet.BackupWallet(destination.string(), true));
    BOOST_CHECK(read(destination) == saved);
    BOOST_CHECK(!m_wallet.BackupWallet(GetDataDir().string(), true));
    BOOST_CHECK(!m_wallet.BackupWallet(destination.string() + std::string("\0ignored", 8), true));
#ifndef WIN32
    const auto alias = GetDataDir() / "pq-snapshot-alias.dat";
    fs::create_symlink(destination, alias);
    BOOST_CHECK(!m_wallet.BackupWallet(alias.string(), true));
    BOOST_CHECK(read(destination) == saved);
    const auto dangling = GetDataDir() / "pq-snapshot-dangling.dat";
    const auto victim = GetDataDir() / "pq-snapshot-victim.dat";
    fs::create_symlink(victim, dangling);
    BOOST_CHECK(!m_wallet.BackupWallet(dangling.string(), true));
    BOOST_CHECK(!fs::exists(victim));
    BOOST_CHECK((fs::status(destination).permissions() & fs::perms(0777)) == fs::owner_read + fs::owner_write);
#endif
    const auto contested = GetDataDir() / "pq-snapshot-contested.dat";
    auto one = std::async(std::launch::async, [&] { return m_wallet.BackupWallet(contested.string(), true); });
    auto two = std::async(std::launch::async, [&] { return m_wallet.BackupWallet(contested.string(), true); });
    const bool first = one.get(), second = two.get();
    BOOST_CHECK(first != second);
    BOOST_CHECK(read(contested) == saved);
    m_wallet.GetDBHandle().Flush(true);
    DiskWallet restored("pq-exclusive", WalletDatabase::Create(destination));
    bool first_run;
    BOOST_REQUIRE_EQUAL(restored.LoadWallet(first_run), DB_LOAD_OK);
    BOOST_CHECK(restored.IsLocked());
    BOOST_REQUIRE(restored.Unlock(PASSPHRASE));
    mldsa44::Key key;
    BOOST_REQUIRE(restored.GetPQKey(address, key));
    std::vector<unsigned char> signature;
    const std::vector<unsigned char> message{1, 2, 3};
    BOOST_REQUIRE(key.Sign(message, {}, signature));
    BOOST_CHECK(mldsa44::Verify(key.GetPublicKey(), message, {}, signature));
}

BOOST_AUTO_TEST_CASE(payment_rpc_activation_and_unlock_gates)
{
    UpdateNetworkUpgradeParameters(Consensus::UPGRADE_PQ, Consensus::NetworkUpgrade::NO_ACTIVATION_HEIGHT);
    EncryptTestWallet(m_wallet);
    BOOST_REQUIRE(m_wallet.Unlock(PASSPHRASE));
    const auto address = CallPQRPC("getnewpqaddress")["address"].get_str();
    BOOST_CHECK_THROW(CallRPC("fundpqaddress"), std::runtime_error);
    BOOST_CHECK_EXCEPTION(CallPQRPC("sendpqtoaddress " + address + " 1"), std::runtime_error,
        [](const std::runtime_error& e) { return std::string(e.what()).find("active") != std::string::npos; });
    UpdateNetworkUpgradeParameters(Consensus::UPGRADE_PQ, 0);
    BOOST_CHECK(CallRPC("listpqaddresses")["payable"].get_bool());
    BOOST_CHECK(CallPQRPC("getnewpqaddress")["payable"].get_bool());
    BOOST_CHECK_EQUAL(CallRPC("listpqunspent").size(), 0U);
    const std::string call = "sendpqtoaddress " + address + " 1";
    BOOST_CHECK_EXCEPTION(CallPQRPC(call), std::runtime_error,
        [](const std::runtime_error& e) { return std::string(e.what()).find("Insufficient") != std::string::npos; });
    BOOST_CHECK_THROW(CallPQRPC("sendpqtoaddress invalid 1"), std::runtime_error);
    BOOST_CHECK_THROW(CallPQRPC("sendpqtoaddress " + address + " -1"), std::runtime_error);
    BOOST_REQUIRE(m_wallet.Lock());
    BOOST_CHECK_THROW(CallPQRPC(call), std::runtime_error);
    BOOST_CHECK_EQUAL(CallRPC("listpqunspent").size(), 0U);
    BOOST_REQUIRE(m_wallet.Unlock(PASSPHRASE, true));
    BOOST_CHECK_THROW(CallPQRPC(call), std::runtime_error);
    BOOST_REQUIRE(m_wallet.Unlock(PASSPHRASE, false));
    BOOST_CHECK_THROW(CallRPC("listpqunspent unexpected"), std::runtime_error);
}

BOOST_AUTO_TEST_CASE(pq_relevance_is_separate_from_ordinary_coin_selection)
{
    UpdateNetworkUpgradeParameters(Consensus::UPGRADE_V5_0, Consensus::NetworkUpgrade::ALWAYS_ACTIVE);
    UpdateNetworkUpgradeParameters(Consensus::UPGRADE_V6_0, Consensus::NetworkUpgrade::ALWAYS_ACTIVE);
    EncryptTestWallet(m_wallet);
    BOOST_REQUIRE(m_wallet.Unlock(PASSPHRASE));
    std::string address;
    BOOST_REQUIRE(m_wallet.GeneratePQAddress(address));
    pq::KeyID id;
    BOOST_REQUIRE(pq::DecodeAddress(address, "regtest", id));
    CMutableTransaction incoming;
    incoming.vin.emplace_back(uint256S("1234"), 0);
    incoming.vout.emplace_back(10 * COIN, pq::GetScript(id));
    const auto incoming_ref = MakeTransactionRef(incoming);
    const auto* tip = WITH_LOCK(cs_main, return chainActive.Tip());
    const CWalletTx::Confirmation confirmed(CWalletTx::Status::CONFIRMED,
        tip->nHeight, tip->GetBlockHash(), 0);
    {
        LOCK2(cs_main, m_wallet.cs_wallet);
        m_wallet.SetLastBlockProcessed(tip);
        BOOST_REQUIRE(m_wallet.AddToWalletIfInvolvingMe(incoming_ref, confirmed, true));
        pcoinsTip->AddCoin(COutPoint(incoming_ref->GetHash(), 0), Coin(incoming.vout[0], tip->nHeight, false, false), false);
        BOOST_CHECK_EQUAL(m_wallet.IsMine(incoming.vout[0]), ISMINE_NO);
        std::vector<COutput> ordinary_coins;
        m_wallet.AvailableCoins(&ordinary_coins);
        BOOST_CHECK(ordinary_coins.empty());
        BOOST_CHECK_EQUAL(m_wallet.GetAvailableBalance(), 0);
    }
    const auto listed = CallRPC("listpqunspent");
    BOOST_REQUIRE_EQUAL(listed.size(), 1U);
    BOOST_CHECK_EQUAL(listed[0]["address"].get_str(), address);
    BOOST_CHECK_EQUAL(listed[0]["confirmations"].get_int(), 1);
    BOOST_CHECK(!listed[0]["locked"].get_bool());
    WITH_LOCK(m_wallet.cs_wallet, m_wallet.LockCoin(COutPoint(incoming_ref->GetHash(), 0)));
    BOOST_CHECK(CallRPC("listpqunspent")[0]["locked"].get_bool());
    WITH_LOCK(m_wallet.cs_wallet, m_wallet.UnlockCoin(COutPoint(incoming_ref->GetHash(), 0)));
    CMutableTransaction outgoing;
    outgoing.vin.emplace_back(incoming_ref->GetHash(), 0);
    outgoing.vout.emplace_back(9 * COIN, CScript() << OP_RETURN);
    {
        LOCK2(cs_main, m_wallet.cs_wallet);
        BOOST_REQUIRE(m_wallet.AddToWalletIfInvolvingMe(MakeTransactionRef(outgoing),
            CWalletTx::Confirmation{}, true));
        BOOST_CHECK(m_wallet.IsSpent(incoming_ref->GetHash(), 0));
    }
    BOOST_CHECK_EQUAL(CallRPC("listpqunspent").size(), 0U);
    BOOST_REQUIRE(m_wallet.AbandonTransaction(outgoing.GetHash()));
    BOOST_CHECK_EQUAL(CallRPC("listpqunspent").size(), 1U);
}

BOOST_AUTO_TEST_CASE(pq_balance_reports_confirmed_immature_and_pending_while_locked)
{
    UpdateNetworkUpgradeParameters(Consensus::UPGRADE_PQ, 0);
    BOOST_REQUIRE(m_wallet.EncryptWallet(PASSPHRASE));
    BOOST_REQUIRE(m_wallet.Unlock(PASSPHRASE));
    std::string address;
    BOOST_REQUIRE(m_wallet.GeneratePQAddress(address));
    pq::KeyID id;
    BOOST_REQUIRE(pq::DecodeAddress(address, "regtest", id));
    BOOST_REQUIRE(m_wallet.Lock());
    const auto* tip = WITH_LOCK(cs_main, return chainActive.Tip());
    WITH_LOCK(m_wallet.cs_wallet, m_wallet.SetLastBlockProcessed(tip));
    auto add = [&](unsigned tag, CAmount value, bool confirmed, bool coinbase) {
        LOCK2(cs_main, m_wallet.cs_wallet);
        CMutableTransaction tx;
        tx.nLockTime = tag;
        tx.vin.emplace_back(coinbase ? COutPoint() : COutPoint(uint256S("abcd"), tag), CScript());
        tx.vout.emplace_back(value, pq::GetScript(id));
        auto ref = MakeTransactionRef(tx);
        const auto confirmation = confirmed ? CWalletTx::Confirmation{CWalletTx::Status::CONFIRMED,
            tip->nHeight, tip->GetBlockHash(), 0} : CWalletTx::Confirmation{};
        BOOST_REQUIRE(m_wallet.AddToWalletIfInvolvingMe(ref, confirmation, true));
        if (confirmed) pcoinsTip->AddCoin({ref->GetHash(), 0}, Coin(tx.vout[0], tip->nHeight, coinbase, false), false);
        else mempool.addUnchecked(ref->GetHash(), TestMemPoolEntryHelper().FromTx(tx));
        return ref;
    };
    const auto mature = add(0, 13 * COIN, true, false);
    const auto immature = add(1, 7 * COIN, true, true);
    const auto pending = add(2, 3 * COIN, false, false);
    WITH_LOCK(m_wallet.cs_wallet, m_wallet.LockCoin({mature->GetHash(), 0}));
    auto check = [&](CAmount confirmed, CAmount unconfirmed, CAmount immature_value) {
        const auto info = CallRPC("getwalletinfo");
        BOOST_CHECK_EQUAL(AmountFromValue(info["balance"]), confirmed);
        BOOST_CHECK_EQUAL(AmountFromValue(info["unconfirmed_balance"]), unconfirmed);
        BOOST_CHECK_EQUAL(AmountFromValue(info["immature_balance"]), immature_value);
        const auto displayed = interfaces::Wallet(m_wallet).getBalances();
        BOOST_CHECK_EQUAL(displayed.balance + displayed.locked_balance, confirmed);
        BOOST_CHECK_EQUAL(displayed.balance, 0);
        BOOST_CHECK_EQUAL(displayed.unconfirmed_balance, unconfirmed);
        BOOST_CHECK_EQUAL(displayed.immature_balance, immature_value);
        BOOST_CHECK_NO_THROW(BOOST_CHECK_EQUAL(AmountFromValue(CallRPC("getbalance")), confirmed));
        BOOST_CHECK_NO_THROW(BOOST_CHECK_EQUAL(AmountFromValue(CallRPC("getunconfirmedbalance")), unconfirmed));
        BOOST_CHECK(m_wallet.IsLocked());
    };
    check(13 * COIN, 3 * COIN, 7 * COIN);
    BOOST_CHECK_EQUAL(AmountFromValue(CallRPC("getbalance 2")), 0);
    BOOST_CHECK_EQUAL(AmountFromValue(CallRPC("getbalance 0 true true true")), 13 * COIN);
    BOOST_CHECK_EQUAL(AmountFromValue(CallRPC("getbalance 0 false false false")), 13 * COIN);
    // Balance visibility must not authorize the old signing/selection path.
    BOOST_CHECK_EQUAL(m_wallet.GetAvailableBalance(), 0);
    BOOST_CHECK(m_wallet.GetPQUnspent(false).empty());
    BOOST_CHECK_EQUAL(m_wallet.GetPQUnspent(true).size(), 1U);
    // A mempool child consumes the incoming output even before a wallet
    // notification arrives. Count only its remaining owned change.
    CMutableTransaction child;
    child.vin.emplace_back(pending->GetHash(), 0);
    child.vout.emplace_back(2 * COIN, pq::GetScript(id));
    const auto child_ref = MakeTransactionRef(child);
    mempool.addUnchecked(child_ref->GetHash(), TestMemPoolEntryHelper().FromTx(child));
    check(13 * COIN, 0, 7 * COIN);
    WITH_LOCK(m_wallet.cs_wallet, BOOST_REQUIRE(m_wallet.AddToWalletIfInvolvingMe(child_ref, {}, true)));
    check(13 * COIN, 2 * COIN, 7 * COIN);
    WITH_LOCK(m_wallet.cs_wallet, m_wallet.mapWallet.at(child_ref->GetHash()).setAbandoned());
    check(13 * COIN, 0, 7 * COIN);
    mempool.removeRecursive(*child_ref, MemPoolRemovalReason::CONFLICT);
    check(13 * COIN, 3 * COIN, 7 * COIN);
    mempool.clear();
    check(13 * COIN, 0, 7 * COIN);
    WITH_LOCK(m_wallet.cs_wallet, m_wallet.mapWallet.at(pending->GetHash()).fInMempool = true); // stale notification is not membership
    check(13 * COIN, 0, 7 * COIN);
    WITH_LOCK(cs_main, pcoinsTip->SpendCoin({mature->GetHash(), 0}));
    WITH_LOCK(cs_main, pcoinsTip->SpendCoin({immature->GetHash(), 0}));
    check(0, 0, 0);
}

BOOST_AUTO_TEST_CASE(pq_listing_waits_for_pending_wallet_notifications)
{
    UpdateNetworkUpgradeParameters(Consensus::UPGRADE_V5_0, Consensus::NetworkUpgrade::ALWAYS_ACTIVE);
    UpdateNetworkUpgradeParameters(Consensus::UPGRADE_V6_0, Consensus::NetworkUpgrade::ALWAYS_ACTIVE);
    EncryptTestWallet(m_wallet);
    BOOST_REQUIRE(m_wallet.Unlock(PASSPHRASE));
    std::string address;
    BOOST_REQUIRE(m_wallet.GeneratePQAddress(address));
    pq::KeyID id;
    BOOST_REQUIRE(pq::DecodeAddress(address, "regtest", id));
    CMutableTransaction incoming;
    incoming.vin.emplace_back(uint256S("9abc"), 0);
    incoming.vout.emplace_back(COIN, pq::GetScript(id));
    const auto tx = MakeTransactionRef(incoming);
    std::promise<void> release_notification, notification_started, notification_finished;
    auto gate = release_notification.get_future().share();
    auto started = notification_started.get_future();
    auto finished = notification_finished.get_future();
    bool recorded = false;
    CallFunctionInValidationInterfaceQueue([&] {
        notification_started.set_value();
        gate.wait();
        LOCK2(cs_main, m_wallet.cs_wallet);
        const auto* tip = chainActive.Tip();
        m_wallet.SetLastBlockProcessed(tip);
        recorded = m_wallet.AddToWalletIfInvolvingMe(tx,
            {CWalletTx::Status::CONFIRMED, tip->nHeight, tip->GetBlockHash(), 0}, true);
        pcoinsTip->AddCoin(COutPoint(tx->GetHash(), 0), Coin(tx->vout[0], tip->nHeight, false, false), false);
        notification_finished.set_value();
    });
    started.wait();
    auto listing = std::async(std::launch::async, [] { return CallRPC("listpqunspent"); });
    const bool waited = listing.wait_for(std::chrono::milliseconds(100)) == std::future_status::timeout;
    release_notification.set_value();
    const auto result = listing.get();
    finished.wait();
    BOOST_CHECK(waited);
    BOOST_CHECK(recorded);
    BOOST_REQUIRE_EQUAL(result.size(), 1U);
    BOOST_CHECK_EQUAL(result[0]["address"].get_str(), address);
}

void CheckPaymentTransactions(CWallet& m_wallet)
{
    UpdateNetworkUpgradeParameters(Consensus::UPGRADE_PQ, 0);
    std::string address;
    BOOST_REQUIRE(m_wallet.GeneratePQAddress(address));
    pq::KeyID id;
    BOOST_REQUIRE(pq::DecodeAddress(address, Params().NetworkIDString(), id));
    const auto other_address = pq::EncodeAddress(id, Params().IsRegTestNet() ? "test" : "regtest");
    BOOST_CHECK_EXCEPTION(CallPQRPC("sendpqtoaddress " + other_address + " 1"), std::runtime_error,
        [](const std::runtime_error& e) { return std::string(e.what()).find("Invalid") != std::string::npos; });
    const auto* tip = WITH_LOCK(cs_main, return chainActive.Tip());
    const CWalletTx::Confirmation confirmed(CWalletTx::Status::CONFIRMED,
        tip->nHeight, tip->GetBlockHash(), 0);
    CMutableTransaction source;
    source.vin.emplace_back(uint256S("5678"), 0);
    source.vout.emplace_back(30 * COIN, pq::GetScript(id));
    const auto source_ref = MakeTransactionRef(source);
    const COutPoint pq_coin(source_ref->GetHash(), 0);
    {
        LOCK2(cs_main, m_wallet.cs_wallet);
        m_wallet.SetLastBlockProcessed(tip);
        BOOST_REQUIRE(m_wallet.AddToWalletIfInvolvingMe(source_ref, confirmed, true));
        pcoinsTip->AddCoin(COutPoint(source_ref->GetHash(), 0), Coin(source.vout[0], tip->nHeight, false, false), false);
        std::vector<COutput> ordinary_coins;
        m_wallet.AvailableCoins(&ordinary_coins);
        BOOST_CHECK(ordinary_coins.empty());
    }
    BOOST_REQUIRE_EQUAL(CallRPC("listpqunspent").size(), 1U);
    CMutableTransaction stake;
    stake.vin.emplace_back(pq_coin);
    stake.vout.emplace_back(0, CScript());
    stake.vout.emplace_back(30 * COIN, pq::GetScript(id));
    BOOST_REQUIRE(m_wallet.SignCoinStake(stake));
    BOOST_CHECK(stake.vin[0].scriptSig.empty());
    pq::Payload stake_payload;
    BOOST_REQUIRE(pq::DecodePayload(stake, stake_payload));
    BOOST_CHECK_EQUAL(stake_payload.mode, pq::STAKE);
    std::string stake_reason;
    BOOST_CHECK(pq::VerifyInputs(stake, {source.vout[0]}, Params(), stake_reason));
    WITH_LOCK(m_wallet.cs_wallet, m_wallet.LockCoin(pq_coin));
    BOOST_CHECK_THROW(CallPQRPC("sendpqtoaddress " + address + " 1"), std::runtime_error);
    WITH_LOCK(m_wallet.cs_wallet, m_wallet.UnlockCoin(pq_coin));
    const auto transaction_count = WITH_LOCK(m_wallet.cs_wallet, return m_wallet.mapWallet.size());
    const auto key_count = m_wallet.GetPQAddresses().size();
    const auto missing_backup = GetDataDir() / "missing-pq-payment-backup-dir" / "wallet.dat";
    BOOST_CHECK_EXCEPTION(CallRPC("sendpqtoaddress " + address + " 1 " + missing_backup.string()), std::runtime_error,
        [](const std::runtime_error& e) { return std::string(e.what()).find("backup failed") != std::string::npos; });
    BOOST_CHECK_EQUAL(WITH_LOCK(m_wallet.cs_wallet, return m_wallet.mapWallet.size()), transaction_count);
    BOOST_CHECK_EQUAL(m_wallet.GetPQAddresses().size(), key_count);
    BOOST_CHECK(!WITH_LOCK(m_wallet.cs_wallet, return m_wallet.IsSpent(pq_coin)));
    const auto old_key_count = m_wallet.GetPQAddresses().size();
    const auto sent = CallRPC("sendpqtoaddress " + address + " 1");
    const auto transfer = WITH_LOCK(m_wallet.cs_wallet, return m_wallet.mapWallet.at(uint256S(sent["txid"].get_str())).tx);
    BOOST_REQUIRE_EQUAL(transfer->vin.size(), 1U);
    BOOST_CHECK(transfer->vin[0].scriptSig.empty());
    BOOST_REQUIRE_EQUAL(transfer->vout.size(), 2U);
    for (const auto& out : transfer->vout) {
        pq::KeyID output_id;
        BOOST_CHECK(pq::ExtractID(out.scriptPubKey, output_id));
        BOOST_CHECK(!IsDust(out, dustRelayFee));
        BOOST_CHECK_EQUAL(GetDustThreshold(out, dustRelayFee),
            dustRelayFee.GetFee(GetSerializeSize(out, 0) + 32 + 4 + 1 + 4 + pq::AUTH_SIZE + 3));
    }
    pq::Payload payload;
    BOOST_REQUIRE(pq::DecodePayload(*transfer, payload));
    BOOST_CHECK_EQUAL(payload.mode, pq::TRANSFER);
    BOOST_REQUIRE_EQUAL(payload.authorizations.size(), 1U);
    std::string reason;
    BOOST_CHECK(pq::VerifyInputs(*transfer, {source.vout[0]}, Params(), reason));
    {
        LOCK(cs_main);
        BOOST_CHECK_MESSAGE(IsStandardTx(transfer, chainActive.Height() + 1, reason), reason);
        BOOST_CHECK(AreInputsStandard(*transfer, *pcoinsTip));
    }
    BOOST_CHECK(AmountFromValue(sent["fee"]) >= GetMinimumFee(GetSerializeSize(*transfer, PROTOCOL_VERSION), nTxConfirmTarget, mempool));
    BOOST_CHECK_EQUAL(m_wallet.GetPQAddresses().size(), old_key_count + 1);
    BOOST_CHECK(WITH_LOCK(m_wallet.cs_wallet, return m_wallet.IsSpent(pq_coin)));
    // Both outputs belong to this test wallet. Spending almost their full sum requires both authorizations.
    {
        LOCK2(cs_main, m_wallet.cs_wallet);
        pcoinsTip->SpendCoin(pq_coin);
        mempool.clear();
        BOOST_REQUIRE(m_wallet.AddToWalletIfInvolvingMe(transfer, confirmed, true));
        m_wallet.mapWallet.at(transfer->GetHash()).fInMempool = false;
        for (size_t i = 0; i < transfer->vout.size(); ++i)
            pcoinsTip->AddCoin(COutPoint(transfer->GetHash(), i), Coin(transfer->vout[i], tip->nHeight, false, false), false);
    }
    const auto combined = CallPQRPC("sendpqtoaddress " + address + " 29");
    const auto two_input_tx = WITH_LOCK(m_wallet.cs_wallet, return m_wallet.mapWallet.at(uint256S(combined["txid"].get_str())).tx);
    BOOST_REQUIRE_EQUAL(two_input_tx->vin.size(), 2U);
    std::vector<CTxOut> combined_prevouts;
    for (const auto& input : two_input_tx->vin) {
        BOOST_CHECK(input.scriptSig.empty());
        combined_prevouts.push_back(transfer->vout[input.prevout.n]);
    }
    BOOST_REQUIRE(pq::DecodePayload(*two_input_tx, payload));
    BOOST_CHECK_EQUAL(payload.authorizations.size(), 2U);
    BOOST_CHECK(pq::VerifyInputs(*two_input_tx, combined_prevouts, Params(), reason));
    BOOST_CHECK(AmountFromValue(combined["fee"]) >= GetMinimumFee(GetSerializeSize(*two_input_tx, PROTOCOL_VERSION), nTxConfirmTarget, mempool));
    {
        LOCK2(cs_main, m_wallet.cs_wallet);
        for (const auto& input : two_input_tx->vin) pcoinsTip->SpendCoin(input.prevout);
        mempool.clear();
        BOOST_REQUIRE(m_wallet.AddToWalletIfInvolvingMe(two_input_tx, confirmed, true));
        m_wallet.mapWallet.at(two_input_tx->GetHash()).fInMempool = false;
        for (size_t i = 0; i < two_input_tx->vout.size(); ++i)
            pcoinsTip->AddCoin(COutPoint(two_input_tx->GetHash(), i), Coin(two_input_tx->vout[i], tip->nHeight, false, false), false);
    }
    BOOST_REQUIRE(m_wallet.Lock());
    BOOST_CHECK_EQUAL(CallRPC("listpqunspent").size(), 2U);
    const auto backup_path = GetDataDir() / "pq-payment-backup";
    fs::create_directories(backup_path);
    BOOST_REQUIRE(m_wallet.BackupWallet(backup_path.string()));
    m_wallet.GetDBHandle().Flush(true); // Close the original BDB handle before opening its same-file-id backup.
    DiskWallet restored("pq-payment-backup", WalletDatabase::Create(backup_path));
    bool first_run;
    BOOST_REQUIRE_EQUAL(restored.LoadWallet(first_run), DB_LOAD_OK);
    BOOST_CHECK(restored.GetPQAddresses() == m_wallet.GetPQAddresses());
    BOOST_CHECK_EQUAL(restored.mapWallet.count(source_ref->GetHash()), 1U);
    BOOST_CHECK_EQUAL(restored.mapWallet.count(transfer->GetHash()), 1U);
    BOOST_CHECK_EQUAL(restored.mapWallet.count(two_input_tx->GetHash()), 1U);
    for (const auto& restored_address : restored.GetPQAddresses()) {
        pq::KeyID restored_id;
        mldsa44::Key key;
        BOOST_CHECK(pq::DecodeAddress(restored_address, Params().NetworkIDString(), restored_id));
        BOOST_CHECK(restored.GetPQKey(restored_address, key));
    }
}

BOOST_AUTO_TEST_CASE(pq_transfer_uses_finalized_payload_and_full_size_fees)
{
    CheckPaymentTransactions(m_wallet);
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_FIXTURE_TEST_SUITE(pqwallet_testnet_tests, RegisteredTestnetWallet)
#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
BOOST_AUTO_TEST_CASE(testnet_shielded_deposit) { CheckTestnetShieldedDeposit(m_wallet); }
#endif

BOOST_AUTO_TEST_CASE(operator_controller_backup_export_and_reload_are_network_bound)
{
    BOOST_REQUIRE(m_wallet.EncryptWallet(PASSPHRASE));
    BOOST_REQUIRE(m_wallet.Unlock(PASSPHRASE));
    mldsa44::PublicKey public_key{};
    std::string reason;
    const auto backup = GetDataDir() / "testnet-operator-recovery.dat";
    BOOST_REQUIRE_MESSAGE(m_wallet.PreparePQOperator(backup, public_key, reason), reason);
    BOOST_REQUIRE(fs::is_regular_file(backup));
    BOOST_REQUIRE_EQUAL(m_wallet.GetPQOperators().size(), 1U);
    BOOST_CHECK(m_wallet.GetPQOperators().front() == public_key);
    BOOST_CHECK(m_wallet.GetPQAddresses().empty());
#if defined(__linux__) || defined(__APPLE__)
    // The generic core fixture creates a public parent. Export intentionally
    // requires owner-only storage; native Windows ACL/export coverage is in Qt.
    BOOST_REQUIRE_EQUAL(chmod(GetDataDir().c_str(), 0700), 0);
    const auto directory = GetDataDir() / "testnet-operator-export";
    BOOST_REQUIRE_MESSAGE(m_wallet.ExportPQOperator(public_key, directory, reason), reason);
    mldsa44::Key exported;
    BOOST_REQUIRE_MESSAGE(pqwallet::LoadOperatorCredentials(directory, "test",
        Params().GetConsensus().hashGenesisBlock, exported, reason), reason);
    BOOST_CHECK(exported.GetPublicKey() == public_key);
    BOOST_CHECK(!pqwallet::LoadOperatorCredentials(directory, "regtest",
        CreateChainParams(CBaseChainParams::REGTEST)->GetConsensus().hashGenesisBlock, exported, reason));
    BOOST_CHECK(!exported.IsValid());
#endif
    CWallet loaded("operator-reloaded", WalletDatabase::CreateDummy());
    BOOST_REQUIRE_EQUAL(WalletBatch(m_wallet.GetDBHandle()).LoadWallet(&loaded), DB_LOAD_OK);
    BOOST_CHECK(loaded.IsLocked());
    BOOST_CHECK(loaded.GetPQOperators() == m_wallet.GetPQOperators());
    BOOST_REQUIRE(loaded.Unlock(PASSPHRASE));
#if defined(__linux__) || defined(__APPLE__)
    BOOST_REQUIRE_MESSAGE(loaded.ExportPQOperator(public_key, GetDataDir() / "reloaded-export", reason), reason);
#endif
    CheckWrongNetworkLoad(m_wallet, CBaseChainParams::REGTEST);
}

BOOST_AUTO_TEST_CASE(finality_status_is_available_without_claiming_activation)
{
    const auto status = CallRPC("getpqfinalityinfo");
    BOOST_CHECK(status["configured"].get_bool()); // Automatic testnet history validation.
    BOOST_CHECK(!status["validated"].get_bool());
    BOOST_CHECK(!status["member"].get_bool());
    SelectParams(CBaseChainParams::MAIN);
    BOOST_CHECK_NO_THROW(CallRPC("getpqfinalityinfo"));
    SelectParams(CBaseChainParams::TESTNET);
}

BOOST_AUTO_TEST_CASE(receiving_before_activation_preserves_security_and_network_gates)
{
    UpdateNetworkUpgradeParameters(Consensus::UPGRADE_PQ, 20);
    BOOST_CHECK(!CWallet::PQPaymentsActive());
    BOOST_CHECK_EQUAL(CallRPC("listpqaddresses")["addresses"].size(), 0U);
    const auto plaintext = CallRPC("getnewpqaddress");
    BOOST_CHECK(!plaintext["payable"].get_bool());
    EncryptTestWallet(m_wallet);
    BOOST_CHECK_THROW(CallPQRPC("getnewpqaddress"), std::runtime_error);
    BOOST_REQUIRE(m_wallet.Unlock(PASSPHRASE, true));
    BOOST_CHECK_THROW(CallPQRPC("getnewpqaddress"), std::runtime_error);
    BOOST_REQUIRE(m_wallet.Unlock(PASSPHRASE, false));
    const auto created = CallPQRPC("getnewpqaddress");
    const auto address = created["address"].get_str();
    BOOST_CHECK_EQUAL(address.size(), 69U);
    BOOST_CHECK_EQUAL(address.substr(0, 10), "olcpqtest1");
    BOOST_CHECK(!created["payable"].get_bool());
    BOOST_CHECK(!IsValidDestination(DecodeDestination(address)));
    BOOST_CHECK_THROW(CallRPC("sendtoaddress " + address + " 1"), std::runtime_error);
    mldsa44::Key key;
    BOOST_REQUIRE(m_wallet.GetPQKey(address, key));
    const auto public_key = key.GetPublicKey();
    {
        CWallet loaded("testnet-reloaded", WalletDatabase::CreateDummy());
        BOOST_REQUIRE_EQUAL(WalletBatch(m_wallet.GetDBHandle()).LoadWallet(&loaded), DB_LOAD_OK);
        BOOST_CHECK(loaded.IsLocked());
        BOOST_CHECK(loaded.GetPQAddresses() == m_wallet.GetPQAddresses());
        BOOST_REQUIRE(loaded.Unlock(PASSPHRASE));
        BOOST_REQUIRE(loaded.GetPQKey(address, key));
        BOOST_CHECK(key.GetPublicKey() == public_key);
    }
    BOOST_CHECK_THROW(CallRPC("fundpqaddress"), std::runtime_error);
    BOOST_CHECK_EXCEPTION(CallPQRPC("sendpqtoaddress " + address + " 1"), std::runtime_error,
        [](const std::runtime_error& e) { return std::string(e.what()).find("active") != std::string::npos; });
    BOOST_CHECK_EQUAL(CallRPC("listpqunspent").size(), 0U);
    CheckWrongNetworkLoad(m_wallet, CBaseChainParams::REGTEST);
    // Switching back restores the network defaults, not this test's delayed activation.
    UpdateNetworkUpgradeParameters(Consensus::UPGRADE_PQ, 20);
    BOOST_REQUIRE(m_wallet.Lock());
    const auto listed = CallRPC("listpqaddresses")["addresses"];
    BOOST_REQUIRE_EQUAL(listed.size(), 2U);
    const std::set<std::string> addresses{listed[0].get_str(), listed[1].get_str()};
    BOOST_CHECK(addresses.count(address));
    BOOST_CHECK(addresses.count(plaintext["address"].get_str()));
    BOOST_CHECK(!CallRPC("listpqaddresses")["payable"].get_bool());
    BOOST_CHECK(!m_wallet.GetPQKey(address, key));
    BOOST_CHECK(!key.IsValid());
    BOOST_REQUIRE(m_wallet.Unlock(PASSPHRASE, true));
    BOOST_CHECK(!m_wallet.GetPQKey(address, key));
    BOOST_REQUIRE(m_wallet.Unlock(PASSPHRASE, false));
    BOOST_REQUIRE(m_wallet.GetPQKey(address, key));
    BOOST_CHECK(key.GetPublicKey() == public_key);
    UpdateNetworkUpgradeParameters(Consensus::UPGRADE_PQ, 0);
    const auto call = "sendpqtoaddress " + address + " 1";
    BOOST_CHECK_EXCEPTION(CallPQRPC(call), std::runtime_error,
        [](const std::runtime_error& e) { return std::string(e.what()).find("Insufficient") != std::string::npos; });
    BOOST_REQUIRE(m_wallet.Lock());
    BOOST_CHECK_EXCEPTION(CallPQRPC(call), std::runtime_error,
        [](const std::runtime_error& e) { return std::string(e.what()).find("walletpassphrase") != std::string::npos; });
    BOOST_REQUIRE(m_wallet.Unlock(PASSPHRASE, true));
    BOOST_CHECK_EXCEPTION(CallPQRPC(call), std::runtime_error,
        [](const std::runtime_error& e) { return std::string(e.what()).find("walletpassphrase") != std::string::npos; });
    BOOST_REQUIRE(m_wallet.Unlock(PASSPHRASE, false));
}

BOOST_AUTO_TEST_CASE(transfer_change_and_backup_use_testnet_keys)
{
    UpdateNetworkUpgradeParameters(Consensus::UPGRADE_PQ, 0);
    pqwallet_tests::CheckPaymentTransactions(m_wallet);
}

BOOST_AUTO_TEST_CASE(key_and_coin_listing_resource_samples)
{
    UpdateNetworkUpgradeParameters(Consensus::UPGRADE_PQ, 0);
    EncryptTestWallet(m_wallet);
    BOOST_REQUIRE(m_wallet.Unlock(PASSPHRASE));
    const auto* tip = WITH_LOCK(cs_main, return chainActive.Tip());
    WITH_LOCK(m_wallet.cs_wallet, m_wallet.SetLastBlockProcessed(tip));
    size_t created = 0;
    for (size_t target : {size_t{1}, size_t{100}, size_t{1000}}) {
        for (; created < target; ++created) {
            std::string address;
            BOOST_REQUIRE(m_wallet.GeneratePQAddress(address));
            pq::KeyID id;
            BOOST_REQUIRE(pq::DecodeAddress(address, "test", id));
            CMutableTransaction incoming;
            incoming.vin.emplace_back(uint256S("beef"), created);
            incoming.vout.emplace_back(COIN, pq::GetScript(id));
            const auto tx = MakeTransactionRef(incoming);
            LOCK2(cs_main, m_wallet.cs_wallet);
            BOOST_REQUIRE(m_wallet.AddToWalletIfInvolvingMe(tx,
                {CWalletTx::Status::CONFIRMED, tip->nHeight, tip->GetBlockHash(), 0}, true));
            for (uint32_t i = 0; i < tx->vout.size(); ++i)
                pcoinsTip->AddCoin(COutPoint(tx->GetHash(), i), Coin(tx->vout[i], tip->nHeight, false, false), false);
        }
        BOOST_REQUIRE_EQUAL(m_wallet.GetPQAddresses().size(), target);
        BOOST_REQUIRE_EQUAL(m_wallet.GetPQUnspent().size(), target);
        BOOST_CHECK_EQUAL(m_wallet.GetAvailableBalance(), 0);
        for (int sample = 0; sample < 3; ++sample) {
            BOOST_REQUIRE(m_wallet.Lock());
            const auto list_start = std::chrono::steady_clock::now();
            const auto addresses = CallRPC("listpqaddresses");
            const auto coins = CallRPC("listpqunspent");
            const auto list_us = std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - list_start).count();
            BOOST_CHECK_EQUAL(addresses["addresses"].size(), target);
            BOOST_CHECK_EQUAL(coins.size(), target);
            BOOST_CHECK(m_wallet.IsLocked());
            const auto unlock_start = std::chrono::steady_clock::now();
            const bool unlocked = m_wallet.Unlock(PASSPHRASE);
            const auto unlock_us = std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - unlock_start).count();
            BOOST_REQUIRE(unlocked);
            BOOST_TEST_MESSAGE("PQ wallet keys=" << target << " wallet_entries=" << m_wallet.mapWallet.size()
                << " trusted_utxos=" << target << " sample=" << sample
                << " locked_address_plus_coin_RPC_us=" << list_us << " passphrase_unlock_us=" << unlock_us
                << " tip_cache_bytes=" << WITH_LOCK(cs_main, return pcoinsTip->DynamicMemoryUsage()));
        }
    }
    // Real encrypted records and wallet/RPC scans, with synthetic confirmed
    // transactions and trusted UTXOs. Setup/persistence is outside these timings;
    // unlock includes the existing calibrated passphrase KDF. RSS is external.
}

BOOST_AUTO_TEST_CASE(gettransaction_reports_pq_coinbase_reward)
{
    const auto* tip = chainActive.Tip();
    BOOST_REQUIRE(tip);
    WITH_LOCK(m_wallet.cs_wallet, m_wallet.SetLastBlockProcessed(tip));
    BOOST_REQUIRE(m_wallet.EncryptWallet(PASSPHRASE));
    BOOST_REQUIRE(m_wallet.Unlock(PASSPHRASE));
    std::string address;
    BOOST_REQUIRE(m_wallet.GeneratePQAddress(address));
    pq::KeyID id;
    BOOST_REQUIRE(pq::DecodeAddress(address, "test", id));

    CMutableTransaction coinbase;
    coinbase.nLockTime = 991;
    coinbase.vin.emplace_back();
    coinbase.vout.emplace_back(1 * COIN, CScript() << OP_TRUE); // Not ours; reward is not vout 0.
    coinbase.vout.emplace_back(6 * COIN, pq::GetScript(id));
    const auto tx = MakeTransactionRef(coinbase);
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(m_wallet.AddToWalletIfInvolvingMe(tx, {}, true));
    }

    const UniValue result = CallRPC("gettransaction " + tx->GetHash().GetHex());
    BOOST_CHECK_EQUAL(AmountFromValue(result["amount"]), 6 * COIN);
    BOOST_REQUIRE_EQUAL(result["details"].size(), 1U);
    BOOST_CHECK_EQUAL(AmountFromValue(result["details"][0]["amount"]), 6 * COIN);
    BOOST_CHECK_EQUAL(result["details"][0]["vout"].get_int(), 1);
    BOOST_CHECK_EQUAL(result["details"][0]["category"].get_str(), "orphan");
    {
        LOCK(m_wallet.cs_wallet);
        m_wallet.SetLastBlockProcessed(tip);
        m_wallet.mapWallet.at(tx->GetHash()).m_confirm =
            {CWalletTx::Status::CONFIRMED, tip->nHeight, tip->GetBlockHash(), 0};
    }
    const auto immature = CallRPC("gettransaction " + tx->GetHash().GetHex());
    BOOST_CHECK_EQUAL(immature["details"][0]["category"].get_str(), "immature");
    BOOST_CHECK_EQUAL(AmountFromValue(immature["amount"]), 6 * COIN);
    CBlockIndex matureTip = *tip;
    matureTip.nHeight += Params().GetConsensus().nCoinbaseMaturity;
    WITH_LOCK(m_wallet.cs_wallet, m_wallet.SetLastBlockProcessed(&matureTip));
    const auto mature = CallRPC("gettransaction " + tx->GetHash().GetHex());
    BOOST_CHECK_EQUAL(mature["details"][0]["category"].get_str(), "generate");
    BOOST_CHECK_EQUAL(AmountFromValue(mature["amount"]), 6 * COIN);
}

BOOST_AUTO_TEST_SUITE_END()
