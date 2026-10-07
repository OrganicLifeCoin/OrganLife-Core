// Copyright (c) 2026 The OrganicLife Coin developers
// Distributed under the MIT software license, see the accompanying file COPYING.
#include <test/test_organiclife.h>
#include <pqshielded.h>
#include <chainparams.h>
#include <streams.h>
#include <boost/test/unit_test.hpp>

namespace {
struct ShieldedSetup : BasicTestingSetup { ShieldedSetup() : BasicTestingSetup(CBaseChainParams::REGTEST) {} };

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
} // namespace

BOOST_FIXTURE_TEST_SUITE(pqshielded_tests, ShieldedSetup)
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
    BOOST_CHECK(!pqshielded::BindStatement(CTransaction(tx), prev, *other, statement, rebound, balance, reason));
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
    BOOST_CHECK(!pq::CheckStructure(CTransaction(withdraw), Params(), reason));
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
    BOOST_REQUIRE(key.Sign(pqshielded::SignatureMessage(payload.statement, payload, 0), pqshielded::SignatureContext(), signature));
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
    BOOST_REQUIRE(key.Sign(pqshielded::SignatureMessage(replaced_proof.statement, replaced_proof, 0), pqshielded::SignatureContext(), signature));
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
