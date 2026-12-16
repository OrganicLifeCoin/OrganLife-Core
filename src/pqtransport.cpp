// Copyright (c) 2026 The OrganicLife Coin developers
// Distributed under the MIT software license, see the accompanying file COPYING.
#include <pqtransport.h>
#include <crypto/common.h>
#include <random.h>
#include <sodium.h>
#include <algorithm>
#include <cstring>
#include <limits>

extern "C" {
void olc_ensure_sodium_init(void);
int olc_transport_public(const unsigned char*, unsigned char*);
int olc_transport_encap(const unsigned char*, unsigned char*, unsigned char*);
int olc_transport_decap(const unsigned char*, const unsigned char*, unsigned char*);
}

namespace {
// Version the handshake so pre-ratchet peers fail before VERSION, not
// silently at the first key change. Never retry a failed session in cleartext.
constexpr unsigned char KEY_SCHEDULE = 1;
constexpr uint64_t RECORDS_PER_KEY = 1ULL << 16;

bool Advance(std::array<unsigned char, 32>& key, uint64_t& sequence)
{
    // Called only after successful authentication. Each direction advances
    // independently and the monotonic nonce is never reset on a key change.
    if (++sequence % RECORDS_PER_KEY) return true;
    std::array<unsigned char, 32> next{};
    const bool ok = crypto_kdf_derive_from_key(next.data(), next.size(),
        sequence / RECORDS_PER_KEY, "OLCRKEY1", key.data()) == 0;
    sodium_memzero(key.data(), key.size());
    if (ok) key = next;
    sodium_memzero(next.data(), next.size());
    return ok;
}
} // namespace

void PQTransport::Reset()
{
    sodium_memzero(seed.data(), seed.size());
    sodium_memzero(sendKey.data(), sendKey.size());
    sodium_memzero(recvKey.data(), recvKey.size());
    binding.SetNull();
    Bytes{}.swap(offer);
    sendSeq = 0;
    recvSeq = 0;
    sendDead = false;
}

PQTransport::~PQTransport()
{
    Reset();
}

bool PQTransport::Start(Bytes& out)
{
    if (Active() || !offer.empty()) return false;
    olc_ensure_sodium_init();
    GetStrongRandBytes(seed.data(), 32);
    GetStrongRandBytes(seed.data() + 32, 32);
    offer.resize(1 + OFFER);
    offer.front() = KEY_SCHEDULE;
    if (!olc_transport_public(seed.data(), offer.data() + 1)) {
        sodium_memzero(seed.data(), seed.size());
        Bytes{}.swap(offer);
        return false;
    }
    out = offer;
    return true;
}

bool PQTransport::Finish(bool inbound, const uint256& genesis, const Bytes& input, Bytes& reply)
{
    if (sendDead || Active() || genesis.IsNull() || inbound != offer.empty() ||
        input.size() != 1 + (inbound ? OFFER : REPLY) || input.front() != KEY_SCHEDULE) return false;
    olc_ensure_sodium_init();
    // Both endpoints derive separate direction keys and a channel binding
    // over the same fixed-width network-specific transcript.
    static constexpr unsigned char domain[] = "OLC/P2P/v2/ML-KEM-768/ChaCha20-Poly1305";
    Bytes transcript(domain, domain + sizeof(domain) - 1);
    transcript.insert(transcript.end(), genesis.begin(), genesis.end());
    reply.resize(inbound ? 1 + REPLY : 0);
    if (inbound) reply.front() = KEY_SCHEDULE;
    unsigned char shared[32]{};
    const int ok = inbound ? olc_transport_encap(input.data() + 1, reply.data() + 1, shared) :
                             olc_transport_decap(seed.data(), input.data() + 1, shared);
    sodium_memzero(seed.data(), seed.size());
    if (!ok) {
        sodium_memzero(shared, sizeof(shared));
        Bytes{}.swap(offer);
        return false;
    }
    const auto& pub = inbound ? input : offer;
    const auto& ct = inbound ? reply : input;
    transcript.insert(transcript.end(), pub.begin(), pub.end());
    transcript.insert(transcript.end(), ct.begin(), ct.end());
    unsigned char master[crypto_kdf_KEYBYTES];
    const bool derived =
        crypto_generichash(master, sizeof(master), transcript.data(), transcript.size(), shared, sizeof(shared)) == 0 &&
        crypto_kdf_derive_from_key(sendKey.data(), 32, inbound ? 2 : 1, "OLCNET02", master) == 0 &&
        crypto_kdf_derive_from_key(recvKey.data(), 32, inbound ? 1 : 2, "OLCNET02", master) == 0 &&
        crypto_kdf_derive_from_key(binding.begin(), 32, 3, "OLCNET02", master) == 0;
    sodium_memzero(shared, sizeof(shared));
    sodium_memzero(master, sizeof(master));
    Bytes{}.swap(offer);
    if (!derived || !Active()) {
        Reset();
        return false;
    }
    return true;
}

bool PQTransport::Seal(std::string& command, Bytes& data)
{
    if (sendDead || !Active() || sendSeq == UINT64_MAX || command.empty() || command.size() > 12 ||
        data.size() > std::numeric_limits<size_t>::max() - OVERHEAD ||
        !std::all_of(command.begin(), command.end(), [](unsigned char c) { return c >= 32 && c <= 126; }))
        return false;
    unsigned char nonce[12]{};
    WriteLE64(nonce + 4, sendSeq);
    Bytes record(data.size() + OVERHEAD);
    std::copy(command.begin(), command.end(), record.begin());
    std::copy(data.begin(), data.end(), record.begin() + 12);
    if (crypto_aead_chacha20poly1305_ietf_encrypt(record.data(), nullptr, record.data(),
        12 + data.size(), binding.begin(), 32, nullptr, nonce, sendKey.data()) != 0) {
        // Only poison the send direction. Reset() also clears receive state
        // owned by the receive thread and would be a data race here.
        PoisonSend();
        return false;
    }
    if (!Advance(sendKey, sendSeq)) {
        PoisonSend();
        return false;
    }
    data.swap(record);
    command = "pqframe";
    return true;
}

void PQTransport::PoisonSend()
{
    sodium_memzero(sendKey.data(), sendKey.size());
    sendDead = true;
}

bool PQTransport::Open(std::string& command, Bytes& data)
{
    if (!Active() || recvSeq == UINT64_MAX || command != "pqframe" || data.size() < OVERHEAD) return false;
    unsigned char nonce[12]{};
    WriteLE64(nonce + 4, recvSeq);
    if (crypto_aead_chacha20poly1305_ietf_decrypt(data.data(), nullptr, nullptr, data.data(),
        data.size(), binding.begin(), 32, nonce, recvKey.data()) != 0) return false;
    const auto last = data.begin() + 12;
    const auto end = std::find(data.begin(), last, 0);
    if (end == data.begin() || !std::all_of(end, last, [](unsigned char c) { return c == 0; }) ||
        !std::all_of(data.begin(), end, [](unsigned char c) { return c >= 32 && c <= 126; }))
        return false;
    command.assign(data.begin(), end);
    if (command == "pqframe" || command == "pqkem") return false;
    data.resize(data.size() - crypto_aead_chacha20poly1305_ietf_ABYTES);
    data.erase(data.begin(), data.begin() + 12);
    return Advance(recvKey, recvSeq);
}
