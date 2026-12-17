// Copyright (c) 2026 The OrganicLife Coin developers
// Distributed under the MIT software license, see the accompanying file COPYING.

#include <chainparams.h>
#include <blockassembler.h>
#include <coins.h>
#include <consensus/legacy_commitment.h>
#include <consensus/merkle.h>
#include <consensus/tx_verify.h>
#include <consensus/validation.h>
#include <evo/evodb.h>
#include <evo/governancevoteindex.h>
#include <evo/specialtx_validation.h>
#include <miner.h>
#include <pow.h>
#include <primitives/block.h>
#include <pqshielded.h>
#include <pqtransaction.h>
#include <pubkey.h>
#include <scheduler.h>
#include <script/interpreter.h>
#include <script/script.h>
#include <txdb.h>
#include <util/system.h>
#include <utilstrencodings.h>
#include <validation.h>
#include <validationinterface.h>
#include <wallet/pqhd.h>
#include <wallet/wallet.h>

#include <cassert>
#include <limits>
#include <thread>

#if !defined(OLC_PQ_DAEMON) || defined(NDEBUG)
#error This test requires the daemon build and enabled assertions
#endif

namespace {
void CheckLegacyECDSASignaturesAreRejected()
{
    const std::vector<unsigned char> publicBytes =
        ParseHex("021dc24744f6a2a927d53a07d95ab96b5de876cb6f290d53c3de416dbff61c0c62");
    const CPubKey pubkey(publicBytes);
    assert(pubkey.IsValid());
    const CKeyID id = pubkey.GetID();
    const CScript scriptPubKey = CScript() << OP_DUP << OP_HASH160
        << std::vector<unsigned char>(id.begin(), id.end())
        << OP_EQUALVERIFY << OP_CHECKSIG;
    CMutableTransaction mtx;
    mtx.nVersion = CTransaction::LEGACY;
    mtx.nType = CTransaction::NORMAL;
    mtx.sapData = nullopt;
    mtx.vin.emplace_back(COutPoint(uint256S("01"), 0));
    mtx.vout.emplace_back(COIN, scriptPubKey);
    std::vector<unsigned char> sigWithHash = ParseHex(
        "30450221008e8dd2675b0995f44111ae1dcf80f23c099910625117b52c52e5121a5232f6a6"
        "022045a18e69f59cc8def500ae524ff1efc3c30b03ebd784570dc3f535941300649e01");
    // A real valid low-S ECDSA signature/pubkey pair for this txn. The daemon
    // build has no ECDSA verifier, so rejection must be EVAL_FALSE from the
    // disabled signature check, not from malformed DER or an invalid pubkey.
    const CScript scriptSig = CScript() << sigWithHash << publicBytes;
    ScriptError error = SCRIPT_ERR_OK;
    assert(!VerifyScript(scriptSig, scriptPubKey, SCRIPT_VERIFY_P2SH,
                         MutableTransactionSignatureChecker(&mtx, 0, COIN),
                         SIGVERSION_BASE, &error));
    assert(error == SCRIPT_ERR_EVAL_FALSE);
    error = SCRIPT_ERR_OK;
    assert(!VerifyScript(scriptSig, scriptPubKey, SCRIPT_VERIFY_P2SH | SCRIPT_VERIFY_LOW_S,
                         MutableTransactionSignatureChecker(&mtx, 0, COIN),
                         SIGVERSION_BASE, &error));
    assert(error == SCRIPT_ERR_SIG_DER);
}

void CheckLegacyProTxTypesAreRejected()
{
    LOCK(cs_main);
    for (const auto type : {CTransaction::PROREG, CTransaction::PROUPSERV,
                            CTransaction::PROUPREG, CTransaction::PROUPREV,
                            CTransaction::LLMQCOMM}) {
        CMutableTransaction mtx;
        mtx.nVersion = CTransaction::SAPLING;
        mtx.nType = type;
        mtx.sapData = nullopt;
        mtx.vin.emplace_back(uint256S("01"), 0);
        mtx.vout.emplace_back(COIN, pq::GetScript(pq::KeyID{}));
        mtx.extraPayload = std::vector<unsigned char>{1, 2, 3};
        CValidationState state;
        assert(!CheckSpecialTxNoContext(CTransaction(mtx), state));
        assert(state.GetRejectReason() == "bad-legacy-type");
    }
}

void CheckLegacyCommitmentConnectDisconnect()
{
    UpdateNetworkUpgradeParameters(Consensus::UPGRADE_POS, Consensus::NetworkUpgrade::NO_ACTIVATION_HEIGHT);
    UpdateNetworkUpgradeParameters(Consensus::UPGRADE_POS_V2, Consensus::NetworkUpgrade::NO_ACTIVATION_HEIGHT);
    UpdateNetworkUpgradeParameters(Consensus::UPGRADE_V5_0, 2);
    UpdateNetworkUpgradeParameters(Consensus::UPGRADE_V5_2, 2);

    CScheduler scheduler;
    std::thread schedulerThread([&] { scheduler.serviceQueue(); });
    GetMainSignals().RegisterBackgroundSignalScheduler(scheduler);
    pblocktree.reset(new CBlockTreeDB(1 << 20, true));
    pcoinsdbview.reset(new CCoinsViewDB(1 << 23, true));
    pcoinsTip.reset(new CCoinsViewCache(pcoinsdbview.get()));
    evoDb.reset(new CEvoDB(1 << 20, true, true));
    governanceVoteIndex.reset(new CGovernanceVoteIndex(*evoDb));
    assert(LoadGenesisBlock());
    {
        CValidationState state;
        assert(ActivateBestChain(state));
        assert(WITH_LOCK(cs_main, return chainActive.Height()) == 0);
    }

    const CScript payout = pq::GetScript(pq::KeyID{});
    const auto makeBlock = [&](int height) {
        std::unique_ptr<CBlockTemplate> tmpl = BlockAssembler(Params(), DEFAULT_PRINTPRIORITY)
            .CreateNewBlock(payout, nullptr, false, nullptr, true, false, nullptr, false, false);
        assert(tmpl);
        auto block = std::make_shared<CBlock>(tmpl->block);
        assert(SolveBlock(block, height));
        return block;
    };

    for (int height = 1; height <= 2; ++height) {
        auto block = makeBlock(height);
        const uint256 hash = block->GetHash();
        assert(ProcessNewBlock(block, nullptr));
        assert(WITH_LOCK(cs_main, return chainActive.Height()) == height);
        assert(WITH_LOCK(cs_main, return chainActive.Tip()->GetBlockHash()) == hash);
    }
    {
        // A V5 block must commit to the empty legacy Sapling root on the daemon.
        auto invalid = makeBlock(3);
        invalid->hashFinalSaplingRoot = uint256S("01");
        CValidationState state;
        LOCK(cs_main);
        assert(!TestBlockValidity(state, *invalid, chainActive.Tip(), false, true, true));
        assert(state.GetRejectReason() == "bad-sapling-root-in-block");
    }
    {
        LOCK(cs_main);
        assert(pcoinsTip->GetBestAnchor() == EmptyLegacyCommitment());
        CValidationState state;
        CBlockIndex* tip = chainActive.Tip();
        assert(tip && tip->nHeight == 2);
        assert(InvalidateBlock(state, Params(), tip));
        assert(chainActive.Height() == 1);
        assert(pcoinsTip->GetBestAnchor() == EmptyLegacyCommitment());
        assert(ReconsiderBlock(state, tip));
        assert(ActivateBestChain(state));
        assert(chainActive.Height() == 2);
        assert(chainActive.Tip()->GetBlockHash() == tip->GetBlockHash());
    }
    scheduler.stop();
    schedulerThread.join();
    GetMainSignals().FlushBackgroundCallbacks();
    GetMainSignals().UnregisterBackgroundSignalScheduler();
    governanceVoteIndex.reset();
    evoDb.reset();
    pcoinsTip.reset();
    pcoinsdbview.reset();
    pblocktree.reset();
}

void CheckPQHDSigning(const fs::path& root, const SecureString& passphrase)
{
    const auto phrase = root / "hd-phrase.txt";
    {
        CWallet hd("daemon-hd", WalletDatabase::Create(root / "daemon-hd"));
        bool first = false;
        assert(hd.LoadWallet(first) == DB_LOAD_OK && first);
        assert(hd.EncryptWallet(passphrase));
        assert(hd.Unlock(passphrase));
        pqhd::Counters counts{};
        std::string reason;
        assert(hd.SetupPQHD(phrase, false, 20, counts, reason));
        assert(counts == pqhd::Counters{});
        std::string address;
        assert(hd.GeneratePQAddress(address));
        mldsa44::Key key;
        assert(hd.GetPQKey(address, key));
        const std::vector<unsigned char> message{9, 8, 7};
        const auto context = pq::SignatureContext(Params().NetworkIDString());
        assert(context);
        std::vector<unsigned char> signature;
        assert(key.Sign(message, *context, signature));
        assert(mldsa44::Verify(key.GetPublicKey(), message, *context, signature));

        const SecureString replacement("daemon-hd-replacement");
        assert(hd.ChangeWalletPassphrase(passphrase, replacement));
        assert(hd.Lock());
        assert(!hd.Unlock(passphrase));
        assert(hd.Unlock(replacement));
        mldsa44::Key restored;
        assert(hd.GetPQKey(address, restored));
        assert(restored.GetPublicKey() == key.GetPublicKey());
        signature.clear();
        assert(restored.Sign(message, *context, signature));
        assert(mldsa44::Verify(restored.GetPublicKey(), message, *context, signature));
        hd.GetDBHandle().Flush(true);
    }
    assert(fs::is_regular_file(phrase));
    {
        CWallet aborted("daemon-hd-aborted", WalletDatabase::Create(root / "daemon-hd-aborted"));
        bool first = false;
        assert(aborted.LoadWallet(first) == DB_LOAD_OK && first);
        assert(aborted.EncryptWallet(passphrase));
        assert(aborted.Unlock(passphrase));
        pqhd::Counters counts{};
        std::string reason;
        WalletRescanReserver reserver(&aborted);
        assert(reserver.reserve());
        aborted.AbortRescan();
        assert(!aborted.SetupPQHD(phrase, true, 20, counts, reason, &reserver));
        assert(reason.find("aborted") != std::string::npos);
        assert(counts == pqhd::Counters{} && !aborted.HasPQHD());
        aborted.GetDBHandle().Flush(true);
    }
}
} // namespace

int main()
{
    SelectParams(CBaseChainParams::MAIN);
    assert(!pqshielded::Active(Params(), std::numeric_limits<int>::max(), std::numeric_limits<int64_t>::max()));
    SelectParams(CBaseChainParams::TESTNET);
    assert(!pqshielded::Active(Params(), 230156, pqshielded::TESTNET_MTP - 1));
    assert(pqshielded::Active(Params(), 230156, pqshielded::TESTNET_MTP));
    assert(!pqshielded::Active(Params(), 0, pqshielded::TESTNET_MTP));
    SelectParams(CBaseChainParams::REGTEST);
    assert(pqshielded::Active(Params(), pqshielded::ACTIVATION_HEIGHT));
    CMutableTransaction coinbase;
    coinbase.nVersion = CTransaction::SAPLING;
    coinbase.vin.emplace_back();
    coinbase.vin.front().scriptSig = CScript() << OP_1 << OP_1;
    coinbase.vout.emplace_back(1, pq::GetScript(pq::KeyID{}));
    coinbase.sapData->valueBalance = 1;
    CValidationState state;
    assert(!CheckTransaction(CTransaction(coinbase), state, false));
    assert(state.GetRejectReason() == "bad-legacy-shielded");

    CheckLegacyECDSASignaturesAreRejected();
    CheckLegacyProTxTypesAreRejected();

    gArgs.ForceSetArg("-createwalletbackups", "0");
    const auto temp = fs::temp_directory_path() / fs::unique_path("olc-daemon-%%%%-%%%%-%%%%");
    assert(fs::create_directory(temp));
    gArgs.ForceSetArg("-datadir", temp.string());
    ClearDatadirCache();
    CheckLegacyCommitmentConnectDisconnect();
    CheckPQHDSigning(temp, SecureString("daemon-test-only"));
    {
        CWallet wallet("daemon-test", WalletDatabase::Create(temp / "daemon-test"));
        bool first = false;
        assert(wallet.LoadWallet(first) == DB_LOAD_OK && first);
        std::string address;
        assert(wallet.GeneratePQAddress(address));
        const SecureString old_pass("daemon-test-only"), new_pass("replacement");
        assert(wallet.EncryptWallet(old_pass));
        assert(wallet.Unlock(old_pass));
        const auto old_master = wallet.GetEncryptionKey();
        assert(wallet.ChangeWalletPassphrase(old_pass, new_pass));
        assert(wallet.GetEncryptionKey() != old_master);
        mldsa44::Key key;
        assert(wallet.GetPQKey(address, key));
        assert(wallet.Lock());
        assert(!wallet.Unlock(old_pass));
        assert(!wallet.Unlock(old_master));
        assert(wallet.Unlock(new_pass));
        assert(wallet.GetPQKey(address, key));
        wallet.GetDBHandle().Flush(true);
    }
    fs::remove_all(temp);
}
