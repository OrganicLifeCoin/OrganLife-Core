// Copyright (c) 2026 The OrganicLife Coin developers
// Distributed under the MIT software license, see the accompanying file COPYING.
#include <wallet/pqhd.h>
#include <crypto/common.h>
#include <crypto/sha256.h>
#include <random.h>
#include <sodium.h>
#include <algorithm>
#include <string_view>
#ifndef WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#else
#include <wallet/pqcredentials_win.h>
#endif

namespace pqhd {
namespace {
constexpr std::string_view words[] = {
#include <wallet/pqhdwords.inc>
};
static_assert(std::size(words) == 2048);
unsigned char Checksum(const Bytes& bytes)
{
    Bytes digest(32);
    CSHA256 hash;
    hash.Write(bytes.data(), bytes.size()).Finalize(digest.data());
    sodium_memzero(&hash, sizeof(hash));
    return digest.front();
}

extern "C" void olc_ensure_sodium_init(void);

// RFC 5869, SHA-512. Genesis is the fixed extract salt. The info field
// separates custody from derivation, and each path has a fixed-width suffix.
Bytes Expand(const Bytes& input, const uint256& genesis, const std::string& info, size_t length)
{
    olc_ensure_sodium_init();
    if (length == 0 || length > 255U * 64U) return {};
    crypto_auth_hmacsha512_state h;
    Bytes prk(64), block(64), result;
    result.reserve(length);
    crypto_auth_hmacsha512_init(&h, genesis.begin(), 32);
    crypto_auth_hmacsha512_update(&h, input.data(), input.size());
    crypto_auth_hmacsha512_final(&h, prk.data());
    for (unsigned char i = 1; result.size() < length; ++i) {
        crypto_auth_hmacsha512_init(&h, prk.data(), prk.size());
        if (i > 1) crypto_auth_hmacsha512_update(&h, block.data(), block.size());
        crypto_auth_hmacsha512_update(&h, reinterpret_cast<const unsigned char*>(info.data()), info.size());
        crypto_auth_hmacsha512_update(&h, &i, 1);
        crypto_auth_hmacsha512_final(&h, block.data());
        result.insert(result.end(), block.begin(), block.begin() + std::min(length - result.size(), block.size()));
    }
    sodium_memzero(&h, sizeof(h));
    return result;
}
std::array<unsigned char, 49> Associated(const State& state)
{
    std::array<unsigned char, 49> ad{};
    ad[0] = state.version;
    std::copy_n(state.genesis.begin(), 32, ad.begin() + 1);
    for (size_t i = 0; i < BRANCHES; ++i) WriteLE32(ad.data() + 33 + 4*i, state.next[i]);
    return ad;
}
}

bool Encode(const Bytes& entropy, SecureString& phrase)
{
    if (entropy.size() != 32) return false;
    Bytes bits = entropy;
    bits.push_back(Checksum(entropy));
    phrase.clear();
    phrase.reserve(216);
    for (size_t i = 0; i < 264; i += 11) {
        size_t index = 0;
        for (size_t j = i; j < i + 11; ++j) index = 2*index + ((bits[j/8] >> (7-j%8)) & 1);
        if (i) phrase.push_back(' ');
        phrase.append(words[index].data(), words[index].size());
    }
    return true;
}

bool Decode(const SecureString& phrase, Bytes& entropy)
{
    entropy.clear();
    Bytes bits(33);
    size_t pos = 0;
    for (size_t i = 0; i < 24; ++i) {
        const size_t end = phrase.find(' ', pos);
        if ((end == SecureString::npos) != (i == 23)) return false;
        const std::string_view token(phrase.data() + pos, (i == 23 ? phrase.size() : end) - pos);
        auto it = std::lower_bound(std::begin(words), std::end(words), token);
        if (it == std::end(words) || *it != token) return false;
        const size_t index = it - words;
        for (size_t j = 0; j < 11; ++j) {
            const size_t k = i*11+j;
            bits[k/8] |= ((index >> (10-j)) & 1) << (7-k%8);
        }
        pos = end + 1;
    }
    const auto checksum = bits.back();
    bits.pop_back();
    if (Checksum(bits) != checksum) return false;
    entropy = std::move(bits);
    return true;
}

bool PhraseFile(const fs::path& path, bool restore, Bytes& entropy)
{
    if (!path.is_absolute() || path.native().find(fs::path::value_type{}) != fs::path::string_type::npos) return false;
    SecureString phrase;
    if (!restore) {
        entropy.resize(32);
        GetStrongRandBytes(entropy.data(), entropy.size());
        if (!Encode(entropy, phrase)) return false;
        phrase.push_back('\n');
    } else {
        phrase.resize(256);
    }
#ifdef WIN32
    size_t size = phrase.size();
    if (!pqwallet::WindowsPhraseFile(path.wstring(), restore,
            {reinterpret_cast<unsigned char*>(&phrase[0]), phrase.size()}, size)) return false;
    if (!restore) return true;
    phrase.resize(size);
#else
    // Never truncate an existing path or follow its final symlink. A partial
    // file is never accepted as a credential and no wallet change follows.
    int fd = open(path.c_str(), O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK |
                  (restore ? O_RDONLY : O_CREAT | O_EXCL | O_WRONLY), 0600);
    if (fd < 0) return false;
    struct stat st{};
    bool ok = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == geteuid() &&
              !(st.st_mode & 0077) && st.st_nlink == 1;
    if (ok && restore) {
        size_t total = 0;
        while (total < phrase.size()) {
            const ssize_t n = read(fd, &phrase[total], phrase.size() - total);
            if (n < 0) {
                if (errno == EINTR) continue;
                ok = false;
                break;
            }
            if (n == 0) break;
            total += size_t(n);
        }
        ok = ok && total > 0 && total < 256 && ssize_t(total) == st.st_size;
        if (ok) phrase.resize(total);
    } else if (ok) {
        size_t written = 0;
        while (written < phrase.size()) {
            const ssize_t n = write(fd, phrase.data() + written, phrase.size() - written);
            if (n < 0) {
                if (errno == EINTR) continue;
                ok = false;
                break;
            }
            written += size_t(n);
        }
        ok = ok && written == phrase.size() && fsync(fd) == 0;
    }
    const bool closed = close(fd) == 0;
    if (!restore && (!ok || !closed)) unlink(path.c_str());
    if (!closed || !ok) return false;
    if (!restore) return true;
#endif
    if (!phrase.empty() && phrase.back() == '\n') phrase.pop_back();
    if (!phrase.empty() && phrase.back() == '\r') phrase.pop_back();
    return Decode(phrase, entropy);
}

Bytes Derive(const Bytes& entropy, const uint256& genesis, Branch branch, uint32_t index)
{
    if (entropy.size() != 32 || genesis.IsNull() || branch >= BRANCHES) return {};
    std::string info("OLC/PQHD/v1/child");
    info.push_back(static_cast<char>(branch));
    for (int i = 0; i < 4; ++i) info.push_back(static_cast<char>(index >> (8*i)));
    // Receiver owner words are canonical Goldilocks elements. Rejection
    // sampling leaves the ML-KEM key material uniformly distributed.
    for (unsigned int attempt = 0; attempt < 256; ++attempt) {
        auto seed = Expand(entropy, genesis, info + char(attempt), branch == SHIELDED ? 104 : 32);
        if (branch != SHIELDED) return seed;
        bool valid = true;
        for (int i = 0; i < 5; ++i) valid &= ReadLE64(seed.data()+8*i) < 0xffffffff00000001ULL;
        if (valid) return seed;
    }
    return {};
}

bool Seal(const Bytes& entropy, const Bytes& master, State& state)
{
    olc_ensure_sodium_init();
    if (entropy.size() != 32 || master.size() != 32 || state.genesis.IsNull()) return false;
    State sealed = state;
    sealed.version = 1;
    randombytes_buf(sealed.nonce.data(), sealed.nonce.size());
    const auto ad = Associated(sealed);
    const auto key = Expand(master, sealed.genesis, "OLC/PQHD/v1/storage", 32);
    if (key.size() != 32 ||
        crypto_aead_xchacha20poly1305_ietf_encrypt(sealed.encrypted.data(), nullptr, entropy.data(),
        entropy.size(), ad.data(), ad.size(), nullptr, sealed.nonce.data(), key.data()) != 0)
        return false;
    state = sealed;
    return true;
}

bool Open(const State& state, const Bytes& master, Bytes& entropy)
{
    olc_ensure_sodium_init();
    entropy.clear();
    if (state.version != 1 || master.size() != 32 || state.genesis.IsNull()) return false;
    const auto key = Expand(master, state.genesis, "OLC/PQHD/v1/storage", 32);
    if (key.size() != 32) return false;
    const auto ad = Associated(state);
    Bytes plain(32);
    if (crypto_aead_xchacha20poly1305_ietf_decrypt(plain.data(), nullptr, nullptr, state.encrypted.data(),
        state.encrypted.size(), ad.data(), ad.size(), state.nonce.data(), key.data()) != 0) return false;
    entropy = std::move(plain);
    return true;
}
}
