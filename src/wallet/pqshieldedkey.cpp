// Copyright (c) 2026 The OrganicLife Coin developers
// Distributed under the MIT software license, see the accompanying file COPYING.

#include <wallet/pqshieldedkey.h>
#include <wallet/wallet.h>

#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
#include <hash.h>
#include <olc_pqsh_experiment.h>
#include <sodium.h>
#include <algorithm>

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
#endif
