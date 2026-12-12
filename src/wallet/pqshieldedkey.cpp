// Copyright (c) 2026 The OrganicLife Coin developers
// Distributed under the MIT software license, see the accompanying file COPYING.

#include <wallet/pqshieldedkey.h>
#include <random.h>
#include <wallet/wallet.h>

#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
#include <base58.h>
#include <hash.h>
#include <olc_pqsh_experiment.h>
#include <sodium.h>
#include <algorithm>
#include <chrono>
#include <crypto/common.h>
#include <pqshielded.h>
#include <validation.h>

extern "C" int32_t librustzcash_pqsh_tree_hash(uint8_t, const uint64_t*, const uint64_t*, uint64_t*);

namespace pqshwallet {
static std::string AddressPrefix()
{
    const auto& network = Params().NetworkIDString();
    if (network == CBaseChainParams::MAIN) return "olcsh1";
    if (network == CBaseChainParams::TESTNET) return "olcshtest1";
    if (network == CBaseChainParams::REGTEST) return "olcshreg1";
    return {};
}

bool Available() { return !AddressPrefix().empty(); }

// The checksum covers the network and format version as well as the receiver.
std::string EncodeAddress(const Recipient& receiver)
{
    const auto prefix = AddressPrefix();
    if (prefix.empty()) return {};
    std::vector<unsigned char> data(prefix.begin(), prefix.end());
    data.insert(data.end(), receiver.begin(), receiver.end());
    return prefix + EncodeBase58Check(data);
}

bool DecodeAddress(const std::string& address, Recipient& receiver)
{
    receiver = {};
    const auto prefix = AddressPrefix();
    const size_t prefixSize = prefix.size();
    const size_t size = prefixSize + RECIPIENT_SIZE;
    if (prefix.empty() || address.size() > 1720 || address.size() < size ||
        address.compare(0, prefixSize, prefix) != 0) return false;
    std::vector<unsigned char> data;
    if (!DecodeBase58Check(address.substr(prefixSize), data, size) || data.size() != size ||
        !std::equal(data.begin(), data.begin() + prefixSize, prefix.begin()) ||
        olc_pqsh_receiver_valid(data.data() + prefixSize, RECIPIENT_SIZE) != 1) return false;
    Recipient decoded;
    std::copy(data.begin() + prefixSize, data.end(), decoded.begin());
    if (EncodeAddress(decoded) != address) return false;
    receiver = decoded;
    return true;
}

static_assert(SECRET_SIZE == OLC_PQSH_RECEIVER_SECRET_BYTES && RECIPIENT_SIZE == OLC_PQSH_RECEIVER_BYTES,
              "shielded receiver ABI width mismatch");
static_assert(crypto_aead_xchacha20poly1305_ietf_NPUBBYTES == 24 &&
              crypto_aead_xchacha20poly1305_ietf_ABYTES == 16, "shielded receiver storage width mismatch");
namespace {
bool StorageKey(const Secret& master, Secret& key)
{
    if (master.size() != crypto_kdf_KEYBYTES || sodium_init() < 0) return false;
    key.resize(crypto_aead_xchacha20poly1305_ietf_KEYBYTES);
    return crypto_kdf_derive_from_key(key.data(), key.size(), 0, "OLCSHR00", master.data()) == 0;
}

CDataStream AssociatedData(const Record& record, const uint256& genesis)
{
    CDataStream s(SER_DISK, 0);
    s << std::string("OLC/PQSH/regtest/receiver-custody/v0") << genesis << record.version << record.recipient;
    return s;
}
} // namespace

uint256 ID(const Recipient& recipient, const uint256& genesis)
{
    return SerializeHash(std::make_pair(std::string("OLC/PQSH/receiver-id/v0"), std::make_pair(genesis, recipient)));
}

bool EncodeRequest(uint8_t action, const pqshielded::Digest& root, uint32_t occupied,
                   CAmount deposit, CAmount withdrawal, CAmount fee, const pqshielded::Bytes& effects,
                   const std::vector<Spend>& spends, const std::vector<Output>& outputs,
                   Secret& request, std::string& reason)
{
    Secret{}.swap(request); reason.clear();
    const auto fail = [&](const char* message) { reason = message; return false; };
    if (action > 2 || !pqshielded::Canonical(root) || spends.size() > 2 || outputs.size() > 2 ||
        (action == 0 ? (!spends.empty() || outputs.empty()) : spends.empty()) || (action == 1 && outputs.empty()) ||
        deposit < 0 || withdrawal < 0 || fee < 0 || deposit > pqshielded::MAX_AMOUNT ||
        withdrawal > pqshielded::MAX_AMOUNT || fee > pqshielded::MAX_AMOUNT ||
        (action == 0) != (deposit > 0) || (action == 2) != (withdrawal > 0) ||
        effects.size() > 4096 || 8 + effects.size() + outputs.size() * pqshielded::ENVELOPE_SIZE > 4096)
        return fail("Invalid bounded shielded request");
    CAmount available = deposit, required = withdrawal;
    const auto add = [](CAmount& sum, CAmount value) {
        if (value < 0 || value > pqshielded::MAX_AMOUNT - sum) return false;
        sum += value; return true;
    };
    if (!add(required, fee)) return fail("Shielded request amount overflow");
    std::set<pqshielded::Digest> nullifiers;
    for (const auto& spend : spends) {
        if (spend.secret.size() != SECRET_SIZE || spend.note.plaintext.size() != OLC_PQSH_NOTE_BYTES ||
            spend.witness.root != root || spend.witness.occupied != occupied || spend.witness.index >= occupied ||
            !spend.note.position || *spend.note.position != spend.witness.index || spend.note.spent || spend.note.pending_spend ||
            !nullifiers.insert(spend.note.nullifier).second || !add(available, spend.note.value))
            return fail("Invalid shielded request input");
        Recipient recipient{};
        Secret info(OLC_PQSH_NOTE_INFO_BYTES);
        if (olc_pqsh_receiver_public(spend.secret.data(), spend.secret.size(), recipient.data(), recipient.size()) != 1 ||
            recipient != spend.note.recipient ||
            olc_pqsh_note_info(spend.secret.data(), spend.secret.size(), spend.note.plaintext.data(), spend.note.plaintext.size(),
                              info.data(), info.size()) != 1 || ReadLE64(info.data()) != uint64_t(spend.note.value))
            return fail("Invalid owned shielded request input");
        for (size_t i = 0; i < 5; ++i)
            if (ReadLE64(info.data() + 8 + i * 8) != spend.note.commitment[i] ||
                ReadLE64(info.data() + 48 + i * 8) != spend.note.nullifier[i])
                return fail("Shielded request input metadata mismatch");
        pqshielded::Digest leaf{}, next{};
        if (librustzcash_pqsh_tree_hash(1, spend.note.commitment.data(), nullptr, leaf.data()) != 1)
            return fail("Invalid shielded request commitment");
        for (size_t level = 0; level < 32; ++level) {
            const auto& sibling = spend.witness.path[level];
            const bool right = (spend.witness.index >> level) & 1;
            if (!pqshielded::Canonical(sibling) || librustzcash_pqsh_tree_hash(2,
                    (right ? sibling : leaf).data(), (right ? leaf : sibling).data(), next.data()) != 1)
                return fail("Invalid shielded request path");
            leaf = next;
        }
        if (leaf != root) return fail("Shielded request membership mismatch");
    }
    for (const auto& output : outputs) {
        pqshielded::Digest owner{};
        for (size_t i = 0; i < 5; ++i) owner[i] = ReadLE64(output.recipient.data() + i * 8);
        if (output.value <= 0 || !add(required, output.value) || !pqshielded::Canonical(owner))
            return fail("Invalid shielded request output");
    }
    if (available != required) return fail("Shielded request does not conserve value");
    Secret encoded{'O','L','C','S','H','W','0','0'};
    encoded.reserve(OLC_PQSH_EXPERIMENT_MAX_REQUEST_BYTES);
    const auto number = [&](uint64_t value, size_t size) {
        const auto offset = encoded.size(); encoded.resize(offset + size);
        if (size == 4) WriteLE32(encoded.data() + offset, value);
        else WriteLE64(encoded.data() + offset, value);
    };
    const auto digest = [&](const pqshielded::Digest& value) { for (auto word : value) number(word, 8); };
    encoded.push_back(action); digest(root); number(occupied,4);
    number(deposit,8); number(withdrawal,8); number(fee,8); number(effects.size(),4);
    encoded.insert(encoded.end(), effects.begin(), effects.end()); encoded.push_back(spends.size());
    for (const auto& spend : spends) {
        encoded.insert(encoded.end(), spend.secret.begin(), spend.secret.end());
        encoded.insert(encoded.end(), spend.note.plaintext.begin(), spend.note.plaintext.end());
        number(spend.witness.index,4);
        for (const auto& sibling : spend.witness.path) digest(sibling);
    }
    encoded.push_back(outputs.size());
    for (const auto& output : outputs) {
        encoded.insert(encoded.end(), output.recipient.begin(), output.recipient.end()); number(output.value,8);
    }
    if (encoded.size() > OLC_PQSH_EXPERIMENT_MAX_REQUEST_BYTES) return fail("Shielded request too large");
    request = std::move(encoded);
    return true;
}

bool Generate(Secret& secret, Recipient& recipient)
{
    secret.clear(); recipient = {};
    Secret result(SECRET_SIZE);
    Recipient public_result{};
    if (olc_pqsh_receiver_generate(result.data(), result.size(), public_result.data(), public_result.size()) != 1)
        return false;
    secret = std::move(result);
    recipient = public_result;
    return true;
}

bool MatchesRequest(const pqshielded::PublicStatement& expected, const pqshielded::PublicStatement& actual)
{
    return expected.action == actual.action && expected.root == actual.root && expected.occupied == actual.occupied &&
        expected.deposit == actual.deposit && expected.withdrawal == actual.withdrawal && expected.fee == actual.fee &&
        expected.nullifiers == actual.nullifiers && expected.commitments.size() == actual.commitments.size();
}

bool Store(const Secret& secret, const Secret& master, const uint256& genesis, bool encrypt, Record& record)
{
    record = {};
    Record result;
    if (genesis.IsNull() || secret.size() != SECRET_SIZE ||
        olc_pqsh_receiver_public(secret.data(), secret.size(), result.recipient.data(), result.recipient.size()) != 1)
        return false;
    result.version = encrypt ? 1 : 0;
    if (!encrypt) {
        result.plaintext.bytes = secret;
    } else {
        Secret key;
        if (!StorageKey(master, key)) return false;
        randombytes_buf(result.nonce.data(), result.nonce.size());
        const auto ad = AssociatedData(result, genesis);
        unsigned long long size = 0;
        if (crypto_aead_xchacha20poly1305_ietf_encrypt(result.ciphertext.data(), &size,
                secret.data(), secret.size(), reinterpret_cast<const unsigned char*>(ad.data()), ad.size(),
                nullptr, result.nonce.data(), key.data()) != 0 || size != result.ciphertext.size()) return false;
    }
    record = std::move(result);
    return true;
}

bool Read(const Record& record, const Secret& master, const uint256& genesis, Secret& secret)
{
    secret.clear();
    if (genesis.IsNull() || record.version > 1) return false;
    Secret result;
    if (record.version == 0) {
        result = record.plaintext.bytes;
    } else {
        if (!record.plaintext.bytes.empty()) return false;
        Secret key;
        if (!StorageKey(master, key)) return false;
        result.resize(SECRET_SIZE);
        const auto ad = AssociatedData(record, genesis);
        unsigned long long size = 0;
        if (crypto_aead_xchacha20poly1305_ietf_decrypt(result.data(), &size, nullptr,
                record.ciphertext.data(), record.ciphertext.size(),
                reinterpret_cast<const unsigned char*>(ad.data()), ad.size(), record.nonce.data(), key.data()) != 0 ||
            size != result.size()) return false;
    }
    Recipient expected{};
    if (result.size() != SECRET_SIZE ||
        olc_pqsh_receiver_public(result.data(), result.size(), expected.data(), expected.size()) != 1 ||
        expected != record.recipient) return false;
    secret = std::move(result);
    return true;
}
} // namespace pqshwallet

bool CWallet::GeneratePQShieldedReceiver(pqshwallet::Recipient& recipient, std::string& reason)
{
    recipient = {}; reason.clear();
    LOCK2(cs_wallet, cs_KeyStore);
    const auto fail = [&](const char* message) { reason = message; return false; };
    if (!pqshwallet::Available())
        return fail("Unsupported shielded network");
    if (IsCrypted() && (IsLocked() || fWalletUnlockStaking))
        return fail("Shielded receiver creation requires full wallet unlock");
    pqshwallet::Secret secret;
    pqshwallet::Recipient generated{};
    pqshwallet::Record record;
    const auto& genesis = Params().GetConsensus().hashGenesisBlock;
    if (!pqshwallet::Generate(secret, generated) ||
        !pqshwallet::Store(secret, vMasterKey, genesis, IsCrypted(), record))
        return fail("Could not create shielded receiver");
    const auto id = pqshwallet::ID(generated, genesis);
    if (m_pq_shielded_receivers.count(id) ||
        !WalletBatch(*database).WritePQShieldedReceiver(genesis, id, record))
        return fail("Could not persist shielded receiver");
    m_pq_shielded_receivers.emplace(id, record);
    if (gArgs.GetArg("-createwalletbackups", DEFAULT_CREATEWALLETBACKUPS) > 0) {
        std::string warning, error;
        if (!AutoBackupWallet(*this, warning, error) && !error.empty()) {
            if (WalletBatch(*database).ErasePQShieldedReceiver(genesis, id)) m_pq_shielded_receivers.erase(id);
            return fail("Shielded receiver automatic backup failed");
        }
    }
    recipient = generated;
    return true;
}

std::vector<pqshwallet::Recipient> CWallet::GetPQShieldedReceivers() const
{
    LOCK(cs_KeyStore);
    std::vector<pqshwallet::Recipient> result;
    if (pqshwallet::Available()) {
        const auto& genesis = Params().GetConsensus().hashGenesisBlock;
        for (const auto& entry : m_pq_shielded_receivers)
            if (entry.first == pqshwallet::ID(entry.second.recipient, genesis)) result.push_back(entry.second.recipient);
    }
    return result;
}

bool CWallet::GetPQShieldedSecret(const pqshwallet::Recipient& recipient, pqshwallet::Secret& secret) const
{
    secret.clear();
    LOCK2(cs_wallet, cs_KeyStore);
    if (!pqshwallet::Available() ||
        (IsCrypted() && (IsLocked() || fWalletUnlockStaking))) return false;
    const auto& genesis = Params().GetConsensus().hashGenesisBlock;
    const auto found = m_pq_shielded_receivers.find(pqshwallet::ID(recipient, genesis));
    return found != m_pq_shielded_receivers.end() && found->second.version == (IsCrypted() ? 1 : 0) &&
        pqshwallet::Read(found->second, vMasterKey, genesis, secret);
}

bool CWallet::LoadPQShieldedReceiver(const uint256& genesis, const uint256& id, const pqshwallet::Record& record)
{
    LOCK(cs_KeyStore);
    pqshwallet::Secret secret;
    if (!pqshwallet::Available() ||
        genesis != Params().GetConsensus().hashGenesisBlock || record.version > 1 ||
        id != pqshwallet::ID(record.recipient, genesis) || m_pq_shielded_receivers.count(id) ||
        (record.version == 0 && !pqshwallet::Read(record, {}, genesis, secret)) ||
        (record.version == 1 && !SetCrypted())) return false;
    m_pq_shielded_receivers.emplace(id, record);
    return true;
}

bool CWallet::FindPQShieldedNotes(const CTransaction& tx, std::vector<pqshwallet::Note>& notes, std::string& reason) const
{
    notes.clear(); reason.clear();
    LOCK2(cs_wallet, cs_KeyStore);
    const auto fail = [&](const char* message) { reason = message; return false; };
    if (!pqshwallet::Available())
        return fail("Unsupported shielded network");
    if (IsCrypted() && (IsLocked() || fWalletUnlockStaking))
        return fail("Shielded note recovery requires full wallet unlock; rescan after unlocking");
    if (!pqshielded::IsExperiment(tx)) return true;
    pqshielded::Payload payload;
    pqshielded::PublicStatement statement;
    if (!pqshielded::DecodePayload(tx, payload) || !pqshielded::DecodePublicStatement(payload.statement, statement))
        return fail("Invalid shielded note transaction");
    std::vector<pqshwallet::Note> recovered;
    std::set<uint32_t> outputs;
    const auto& genesis = Params().GetConsensus().hashGenesisBlock;
    for (const auto& entry : m_pq_shielded_receivers) {
        pqshwallet::Secret secret;
        if (entry.second.version != (IsCrypted() ? 1 : 0) ||
            !pqshwallet::Read(entry.second, vMasterKey, genesis, secret))
            return fail("Could not read shielded receiver");
        for (uint32_t i = 0; i < statement.commitments.size(); ++i) {
            pqshwallet::Note note;
            note.plaintext.resize(OLC_PQSH_NOTE_BYTES);
            if (olc_pqsh_recover_output(secret.data(), secret.size(), payload.statement.data(), payload.statement.size(),
                                      i, note.plaintext.data(), note.plaintext.size()) != 1) continue;
            pqshwallet::Secret info(OLC_PQSH_NOTE_INFO_BYTES);
            if (olc_pqsh_note_info(secret.data(), secret.size(), note.plaintext.data(), note.plaintext.size(),
                                 info.data(), info.size()) != 1 || !outputs.insert(i).second)
                return fail("Invalid owned shielded note");
            note.outpoint = COutPoint(tx.GetHash(), i);
            note.recipient = entry.second.recipient;
            const auto value = ReadLE64(info.data());
            if (!value || value > uint64_t(pqshielded::MAX_AMOUNT)) return fail("Invalid shielded note value");
            note.value = value;
            for (size_t j = 0; j < 5; ++j) {
                note.commitment[j] = ReadLE64(info.data() + 8 + j * 8);
                note.nullifier[j] = ReadLE64(info.data() + 48 + j * 8);
            }
            if (note.commitment != statement.commitments[i]) return fail("Shielded note commitment mismatch");
            recovered.push_back(std::move(note));
        }
    }
    notes = std::move(recovered);
    return true;
}

bool CWallet::GetPQShieldedNotes(const CCoinsView& view, std::vector<pqshwallet::Note>& notes, std::string& reason) const
{
    AssertLockHeld(cs_main);
    LOCK2(cs_wallet, cs_KeyStore);
    notes.clear(); reason.clear();
    // Refuse to report a misleading empty inventory if the active network
    // changed while a wallet with receiver keys was loaded.
    const auto& genesis = Params().GetConsensus().hashGenesisBlock;
    for (const auto& entry : m_pq_shielded_receivers) {
        if (entry.first != pqshwallet::ID(entry.second.recipient, genesis)) {
            reason = "Shielded receiver belongs to another network";
            return false;
        }
    }
    // Check the unlock gate even when the wallet has no transactions.
    std::vector<pqshwallet::Note> recovered;
    if (!FindPQShieldedNotes(CTransaction{}, recovered, reason)) return false;
    try {
        if (pqshielded::Active(Params(), chainActive.Height(), PreviousMedianTime(chainActive.Tip()))) pqshielded::RequirePool(view);
        std::set<pqshielded::Digest> pending_nullifiers;
        if (const auto pending = mempool.GetPQShieldedPending()) {
            pqshielded::Payload payload;
            pqshielded::PublicStatement statement;
            if (!pqshielded::DecodePayload(*pending, payload) || !pqshielded::DecodePublicStatement(payload.statement, statement))
                throw std::ios_base::failure("invalid pending shielded transaction");
            pending_nullifiers.insert(statement.nullifiers.begin(), statement.nullifiers.end());
        }
        std::vector<pqshwallet::Note> result;
        std::map<pqshielded::Digest, size_t> commitments;
        for (const auto& entry : mapWallet) {
            const auto& wtx = entry.second;
            if (!pqshielded::IsExperiment(*wtx.tx) || wtx.isAbandoned() || wtx.isConflicted()) continue;
            if (!FindPQShieldedNotes(*wtx.tx, recovered, reason)) return false;
            const auto* block = LookupBlockIndex(wtx.m_confirm.hashBlock);
            const bool confirmed = wtx.isConfirmed() && block && chainActive.Contains(block) &&
                                   block->nHeight == wtx.m_confirm.block_height;
            for (auto& note : recovered) {
                const auto state = pqshielded::LookupNote(view, note.commitment, note.nullifier);
                if (confirmed && !state.position)
                    throw std::ios_base::failure("confirmed shielded note missing from public pool");
                // A competing proof may carry the same note under another txid.
                // Pool membership alone cannot confirm that competing transaction.
                note.position = confirmed ? state.position : nullopt;
                note.spent = state.spent;
                note.pending_spend = pending_nullifiers.count(note.nullifier) != 0;
                if (m_pq_shielded_job && !m_pq_shielded_job->cancelled)
                    note.proving = std::any_of(m_pq_shielded_job->reservations.begin(), m_pq_shielded_job->reservations.end(),
                        [&](const auto& reservation) { return reservation.nullifier == note.nullifier; });
                const auto old = commitments.find(note.commitment);
                if (old != commitments.end()) {
                    auto& previous = result[old->second];
                    if (previous.position && note.position)
                        throw std::ios_base::failure("duplicate confirmed shielded note");
                    if (!previous.position && note.position) previous = std::move(note);
                } else {
                    commitments.emplace(note.commitment, result.size());
                    result.push_back(std::move(note));
                }
            }
        }
        notes = std::move(result);
        return true;
    } catch (const std::exception& e) {
        reason = e.what();
        return false;
    }
}

bool CWallet::GetPQShieldedSpends(const CCoinsView& view, const std::vector<COutPoint>& selected,
                                std::vector<pqshwallet::Spend>& spends, std::string& reason) const
{
    AssertLockHeld(cs_main);
    LOCK2(cs_wallet, cs_KeyStore);
    spends.clear(); reason.clear();
    const auto fail = [&](const char* message) { reason = message; return false; };
    if (!pqshielded::Active(Params(), chainActive.Height(), PreviousMedianTime(chainActive.Tip())))
        return fail("Shielded payments are not active yet");
    if (selected.empty() || selected.size() > 2 || std::set<COutPoint>(selected.begin(), selected.end()).size() != selected.size())
        return fail("Select one or two distinct shielded notes");
    std::vector<pqshwallet::Note> notes;
    if (!GetPQShieldedNotes(view, notes, reason)) return false;
    try {
        std::vector<pqshwallet::Spend> result;
        for (const auto& outpoint : selected) {
            const auto found = std::find_if(notes.begin(), notes.end(), [&](const auto& note) { return note.outpoint == outpoint; });
            if (found == notes.end() || !found->position || found->spent || found->pending_spend || found->proving)
                return fail("Selected shielded note is not confirmed, owned and available");
            const auto witness = pqshielded::GetWitness(view, found->commitment, found->nullifier);
            if (!witness || witness->index != *found->position)
                return fail("Selected shielded note has no current membership witness");
            pqshwallet::Spend spend;
            if (!GetPQShieldedSecret(found->recipient, spend.secret))
                return fail("Could not read shielded spending receiver");
            spend.note = *found;
            spend.witness = *witness;
            result.push_back(std::move(spend));
        }
        spends = std::move(result);
        return true;
    } catch (const std::exception& e) {
        reason = e.what();
        return false;
    }
}

bool CWallet::InvolvesPQShielded(const CTransaction& tx) const
{
    if (!pqshielded::IsExperiment(tx)) return false;
    LOCK2(cs_wallet, cs_KeyStore);
    if (m_pq_shielded_receivers.empty()) return false;
    std::vector<pqshwallet::Note> notes;
    std::string reason;
    if (!FindPQShieldedNotes(tx, notes, reason)) return false;
    if (!notes.empty()) return true;
    pqshielded::Payload payload;
    pqshielded::PublicStatement statement;
    if (!pqshielded::DecodePayload(tx, payload) || !pqshielded::DecodePublicStatement(payload.statement, statement)) return false;
    if (statement.nullifiers.empty()) return false;
    for (const auto& entry : mapWallet) {
        if (!pqshielded::IsExperiment(*entry.second.tx)) continue;
        if (!FindPQShieldedNotes(*entry.second.tx, notes, reason)) return false;
        for (const auto& note : notes)
            if (std::find(statement.nullifiers.begin(), statement.nullifiers.end(), note.nullifier) != statement.nullifiers.end()) return true;
    }
    return false;
}

bool CWallet::StartPQShieldedProof(const CCoinsViewCache& view, const CMutableTransaction& transaction,
                                 const std::vector<COutPoint>& selected, const std::vector<pqshwallet::Output>& outputs,
                                 CAmount fee, std::string& reason)
{
    AssertLockHeld(cs_main);
    LOCK2(cs_wallet, cs_KeyStore);
    reason.clear();
    const auto fail = [&](const char* message) { reason = message; return false; };
    if (m_pq_shielded_job) {
        if (!m_pq_shielded_job->cancelled ||
            (m_pq_shielded_job->future.valid() && m_pq_shielded_job->future.wait_for(std::chrono::seconds(0)) != std::future_status::ready))
            return fail("A shielded proof job is already reserved");
        m_pq_shielded_job.reset();
    }
    if (!pqshielded::Active(Params(), chainActive.Height(), PreviousMedianTime(chainActive.Tip())) || (IsCrypted() && (IsLocked() || fWalletUnlockStaking)))
        return fail("Shielded payments require network activation and full wallet unlock");
    if (transaction.extraPayload) return fail("Shielded preparation requires an unsigned transaction skeleton");
    try {
        auto job = std::make_unique<pqshwallet::ProofJob>();
        job->id = GetRandHash();
        job->transaction = transaction;
        job->genesis = Params().GetConsensus().hashGenesisBlock;
        const CTransaction tx(transaction);
        if (!pqshielded::FundingCoins(view, tx, Params(), chainActive.Height() + 1, job->prevouts, reason)) return false;
        for (size_t i = 0; i < job->prevouts.size(); ++i) {
            const auto& point = tx.vin[i].prevout;
            pq::KeyID id;
            mldsa44::Key key;
            if (IsSpent(point) || IsLockedCoin(point.hash, point.n) || mempool.isSpent(point) ||
                !pq::ExtractID(job->prevouts[i].scriptPubKey, id) || !GetPQKey(id, key, false))
                return fail("Shielded funding is not owned and available");
        }
        const uint8_t action = !tx.vin.empty() ? 0 : (tx.vout.empty() ? 1 : 2);
        pqshielded::Bytes effects;
        CAmount deposit, withdrawal;
        if (!pqshielded::BaseEffects(tx, job->prevouts, Params(), action, effects, deposit, withdrawal, reason)) return false;
        std::vector<pqshwallet::Spend> spends;
        if (!selected.empty() && !GetPQShieldedSpends(view, selected, spends, reason)) return false;
        const auto pool = pqshielded::RequirePool(view);
        pqshwallet::Secret request;
        if (!pqshwallet::EncodeRequest(action, pool.frontier.Root(), pool.frontier.Count(), deposit, withdrawal, fee,
                                      effects, spends, outputs, request, reason)) return false;
        for (const auto& spend : spends)
            job->reservations.push_back({spend.note.outpoint, spend.note.commitment, spend.note.nullifier, spend.witness.index});
        job->expected.action = action; job->expected.root = pool.frontier.Root(); job->expected.occupied = pool.frontier.Count();
        job->expected.deposit = deposit; job->expected.withdrawal = withdrawal; job->expected.fee = fee;
        for (const auto& spend : spends) job->expected.nullifiers.push_back(spend.note.nullifier);
        job->expected.commitments.resize(outputs.size());
        // Worker owns only secure request bytes; never wallet, chain or caller pointers.
        job->future = std::async(std::launch::async, [request = std::move(request)]() mutable {
            pqshielded::Payload result;
            try {
                result.statement.resize(pqshielded::MAX_STATEMENT); result.proof.resize(pqshielded::MAX_PROOF);
                size_t statement_size = 0, proof_size = 0;
                if (olc_pqsh_prove_payment(request.data(), request.size(), result.statement.data(), result.statement.size(),
                        &statement_size, result.proof.data(), result.proof.size(), &proof_size) != 1 ||
                    !statement_size || statement_size > result.statement.size() || !proof_size || proof_size > result.proof.size())
                    result = {};
                else { result.statement.resize(statement_size); result.proof.resize(proof_size); }
            } catch (...) { result = {}; }
            pqshwallet::Secret{}.swap(request);
            return result;
        });
        m_pq_shielded_job = std::move(job);
        return true;
    } catch (const std::exception&) { return fail("Could not prepare shielded proof job"); }
}
bool CWallet::CollectPQShieldedProof(const CCoinsViewCache& view, CTransactionRef& transaction, std::string& reason)
{
    AssertLockHeld(cs_main);
    LOCK2(cs_wallet, cs_KeyStore);
    transaction.reset(); reason.clear();
    const auto fail = [&](const char* message) { reason = message; return false; };
    if (!m_pq_shielded_job) return fail("No shielded proof job");
    auto& job = *m_pq_shielded_job;
    const bool running = job.future.valid() && job.future.wait_for(std::chrono::seconds(0)) != std::future_status::ready;
    if (running) return fail(job.cancelled ? "Shielded proof cancelled; worker is still running" : "Shielded proof is still running");
    const auto reject = [&](const char* message) { m_pq_shielded_job.reset(); return fail(message); };
    if (job.cancelled) return reject("Shielded proof cancelled");
    if (!pqshielded::Active(Params(), chainActive.Height(), PreviousMedianTime(chainActive.Tip())) || job.genesis != Params().GetConsensus().hashGenesisBlock ||
        (IsCrypted() && (IsLocked() || fWalletUnlockStaking))) return reject("Shielded wallet state changed; prepare again");
    try {
        if (!job.ready) job.ready = job.future.get();
        if (job.ready->statement.empty() || job.ready->proof.empty()) return reject("Shielded proof failed or the prover was busy");
        pqshielded::PublicStatement statement;
        if (!pqshielded::DecodePublicStatement(job.ready->statement, statement) || !pqshwallet::MatchesRequest(job.expected, statement))
            return reject("Invalid prepared shielded statement");
        std::vector<pqshwallet::Note> notes;
        if (!GetPQShieldedNotes(view, notes, reason)) { m_pq_shielded_job.reset(); return false; }
        for (size_t i = 0; i < job.reservations.size(); ++i) {
            const auto& reserved = job.reservations[i];
            const auto found = std::find_if(notes.begin(), notes.end(), [&](const auto& note) { return note.outpoint == reserved.outpoint; });
            if (found == notes.end() || !found->position || *found->position != reserved.index || found->spent || found->pending_spend ||
                found->commitment != reserved.commitment || found->nullifier != reserved.nullifier || statement.nullifiers[i] != reserved.nullifier)
                return reject("Selected shielded note changed; prepare again");
        }
        pqshielded::RequirePool(view);
        CMutableTransaction prepared = job.transaction;
        auto payload = *job.ready;
        payload.authorizations.resize(prepared.vin.size());
        prepared.extraPayload = pqshielded::EncodePayload(payload);
        const auto tx = MakeTransactionRef(prepared);
        std::vector<CTxOut> current;
        if (!pqshielded::FundingCoins(view, *tx, Params(), chainActive.Height() + 1, current, reason) || current != job.prevouts) {
            m_pq_shielded_job.reset(); return fail("Shielded funding changed; prepare again");
        }
        for (size_t i = 0; i < current.size(); ++i) {
            const auto& point = tx->vin[i].prevout;
            pq::KeyID id; mldsa44::Key key;
            if (IsSpent(point) || IsLockedCoin(point.hash, point.n) || mempool.isSpent(point) ||
                !pq::ExtractID(current[i].scriptPubKey, id) || !GetPQKey(id, key, false))
                return reject("Shielded funding is no longer owned and available");
        }
        pqshielded::Bytes bound;
        CAmount balance;
        pqshielded::RecordChanges changes;
        if (!pqshielded::CheckStructure(*tx, Params(), reason) ||
            !pqshielded::BindStatement(*tx, current, Params(), payload.statement, bound, balance, reason) || bound != payload.statement ||
            !pqshielded::PreparePoolTransition(view, payload.statement, changes, reason)) {
            m_pq_shielded_job.reset();
            if (reason.empty()) reason = "Shielded effects changed; prepare again";
            return false;
        }
        transaction = tx;
        return true;
    } catch (const std::exception&) { return reject("Shielded proof revalidation failed; prepare again"); }
}
uint256 CWallet::PQShieldedJobID() const
{
    LOCK(cs_wallet);
    return m_pq_shielded_job && !m_pq_shielded_job->cancelled ? m_pq_shielded_job->id : uint256{};
}

void CWallet::CancelPQShieldedProof()
{
    LOCK(cs_wallet);
    // Cancellation cannot interrupt the synchronous ABI or erase its live buffer.
    if (m_pq_shielded_job) {
        m_pq_shielded_job->cancelled = true;
        if (!m_pq_shielded_job->future.valid() ||
            m_pq_shielded_job->future.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
            m_pq_shielded_job.reset();
    }
}
#endif
