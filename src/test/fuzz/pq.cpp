// Distributed under the MIT software license, see the accompanying file COPYING.
#include <test/fuzz/fuzz.h>
#include <evo/pqmasternode.h>
#include <pqfinality.h>
#include <pqjournal.h>
#include <pqtransaction.h>
#include <chainparams.h>
#include <pqservice.h>
#include <pqshielded.h>
#include <pqquorum.h>
#include <primitives/transaction.h>
#include <sodium.h>
#include <cstdlib>

namespace {
struct SodiumGuard {
    SodiumGuard() { if (sodium_init() < 0) std::abort(); }
};
const SodiumGuard g_sodium_guard;
} // namespace

void test_one_input(std::vector<uint8_t> buffer)
{
#if defined(FUZZ_PQ_PAYLOAD)
    CMutableTransaction tx;
    tx.nVersion = 3;
    tx.nType = CTransaction::PQ;
    tx.sapData = nullopt;
    tx.extraPayload = std::move(buffer);
    pq::Payload payload;
    const CTransaction immutable(tx);
    std::string reason;
    if (pq::DecodePayload(immutable, payload)) pq::CheckStructure(immutable, Params(), reason);
#elif defined(FUZZ_PQ_CERTIFICATE)
    pqquorum::Certificate cert;
    pqquorum::Decode({buffer.data(), buffer.size()}, cert);
#elif defined(FUZZ_PQ_MASTERNODE)
    pqmn::Payload payload;
    pqmn::Decode({buffer.data(), buffer.size()}, payload);
#elif defined(FUZZ_PQ_SERVICE)
    pqservice::Carrier carrier;
    pqservice::Decode({buffer.data(), buffer.size()}, carrier);
#elif defined(FUZZ_PQ_SHIELDED)
    pqshielded::PublicStatement statement;
    pqshielded::DecodePublicStatement(buffer, statement);
    CMutableTransaction tx;
    tx.nVersion = 3;
    tx.nType = CTransaction::PQ;
    tx.sapData = nullopt;
    tx.extraPayload = std::move(buffer);
    pqshielded::Payload payload;
    pqshielded::DecodePayload(CTransaction(tx), payload);
#elif defined(FUZZ_PQ_JOURNAL)
    pqfinality::Proposal proposal;
    pqfinality::DecodeProposal({buffer.data(), buffer.size()}, proposal);
    std::string reason;
    mldsa44::PublicKey key{};
    pqjournal::Journal::ValidateReplay(uint256S("01"), uint256S("02"), key, buffer, reason);
#else
#error Missing PQ fuzz target
#endif
}
