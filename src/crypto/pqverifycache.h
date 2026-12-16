// Distributed under the MIT software license, see the accompanying file COPYING.
#ifndef ORGANICLIFE_PQVERIFYCACHE_H
#define ORGANICLIFE_PQVERIFYCACHE_H
#include <crypto/sha256.h>
#include <span.h>
#include <sodium.h>
#include <array>
#include <cstring>
#include <mutex>

extern "C" void olc_ensure_sodium_init(void);

// A collision in the slot index can only evict a prior success. Match the
// complete digest, framing every input, salted per-process to prevent
// precomputed slot-eviction collisions, and never cache a contextual decision.
template <size_t Slots>
class PQVerifyCache
{
    using Digest = std::array<unsigned char, CSHA256::OUTPUT_SIZE>;
    struct Slot { Digest digest{}; bool valid{false}; };
    std::array<Slot, Slots> slots{};
    std::array<unsigned char, 32> salt{};
    std::mutex mutex;
public:
    PQVerifyCache()
    {
        olc_ensure_sodium_init();
        randombytes_buf(salt.data(), salt.size());
    }

    template <class Verify>
    bool Check(std::initializer_list<Span<const unsigned char>> fields, Verify verify)
    {
        CSHA256 hash;
        hash.Write(salt.data(), salt.size());
        for (auto field : fields) {
            const uint64_t size = field.size();
            hash.Write(reinterpret_cast<const unsigned char*>(&size), sizeof(size));
            if (size) hash.Write(field.data(), size);
        }
        Digest digest;
        hash.Finalize(digest.data());
        size_t index;
        std::memcpy(&index, digest.data(), sizeof(index));
        auto& slot = slots[index % Slots];
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (slot.valid && slot.digest == digest) return true;
        }
        if (!verify()) return false;
        std::lock_guard<std::mutex> lock(mutex);
        slot = {digest, true};
        return true;
    }
};
#endif
