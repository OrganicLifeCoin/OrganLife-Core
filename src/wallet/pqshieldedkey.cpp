// Copyright (c) 2026 The OrganicLife Coin developers
// Distributed under the MIT software license, see the accompanying file COPYING.

#include <wallet/pqshieldedkey.h>
#include <wallet/wallet.h>

#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
#include <hash.h>
#include <olc_pqsh_experiment.h>
#include <sodium.h>
#include <algorithm>
#include <crypto/common.h>
#include <pqshielded.h>
#include <validation.h>

namespace pqshwallet {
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
    if (Params().NetworkIDString() != CBaseChainParams::REGTEST)
        return fail("Shielded receivers are experimental and regtest-only");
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
    if (Params().NetworkIDString() == CBaseChainParams::REGTEST)
        for (const auto& entry : m_pq_shielded_receivers) result.push_back(entry.second.recipient);
    return result;
}

bool CWallet::GetPQShieldedSecret(const pqshwallet::Recipient& recipient, pqshwallet::Secret& secret) const
{
    secret.clear();
    LOCK2(cs_wallet, cs_KeyStore);
    if (Params().NetworkIDString() != CBaseChainParams::REGTEST ||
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
    if (Params().NetworkIDString() != CBaseChainParams::REGTEST ||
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
    if (Params().NetworkIDString() != CBaseChainParams::REGTEST)
        return fail("Shielded note recovery is experimental and regtest-only");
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
    // Check the unlock gate even when the wallet has no transactions.
    std::vector<pqshwallet::Note> recovered;
    if (!FindPQShieldedNotes(CTransaction{}, recovered, reason)) return false;
    try {
        if (pqshielded::Active(Params(), chainActive.Height())) pqshielded::RequirePool(view);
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
    if (!pqshielded::Active(Params(), chainActive.Height()))
        return fail("Shielded spending is experimental and requires active regtest");
    if (selected.empty() || selected.size() > 2 || std::set<COutPoint>(selected.begin(), selected.end()).size() != selected.size())
        return fail("Select one or two distinct shielded notes");
    std::vector<pqshwallet::Note> notes;
    if (!GetPQShieldedNotes(view, notes, reason)) return false;
    try {
        std::vector<pqshwallet::Spend> result;
        for (const auto& outpoint : selected) {
            const auto found = std::find_if(notes.begin(), notes.end(), [&](const auto& note) { return note.outpoint == outpoint; });
            if (found == notes.end() || !found->position || found->spent || found->pending_spend)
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
#endif
