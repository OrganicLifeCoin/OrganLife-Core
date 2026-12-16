// Copyright (c) 2026 The OrganicLife Coin developers
// Distributed under the MIT software license, see the accompanying file COPYING.
#ifndef OLC_PQSH_EXPERIMENT_H
#define OLC_PQSH_EXPERIMENT_H

#include <stddef.h>
#include <stdint.h>

#define OLC_PQSH_EXPERIMENT_MAX_STATEMENT_BYTES 4375u
#define OLC_PQSH_EXPERIMENT_MAX_PROOF_BYTES (1024u * 1024u)
#define OLC_PQSH_EXPERIMENT_MAX_REQUEST_BYTES 9600u
#define OLC_PQSH_RECEIVER_SECRET_BYTES 104u
#define OLC_PQSH_RECEIVER_BYTES 1224u
#define OLC_PQSH_NOTE_BYTES 88u
#define OLC_PQSH_NOTE_INFO_BYTES 88u

#ifdef __cplusplus
extern "C" {
#endif

// Offline experiment only: returns 1 for a valid relation, 0 otherwise.
// This does NOT authenticate funding, check spent nullifiers, credit fees,
// validate required recovery envelopes, or accept a consensus transaction.
// A future caller must construct the statement from trusted transaction effects.
// Non-null buffers must be readable for their declared lengths and must remain
// valid and immutable during the call. Null/empty/oversized buffers return 0.
int32_t olc_pqsh_verify_experiment(const uint8_t* statement, size_t statement_len,
                                const uint8_t* proof, size_t proof_len);

// Offline regtest experiment only. Synchronously builds and locally verifies a
// bounded proof from the private request, returning its canonical public
// statement and proof. One proof job may run per process; a concurrent call
// returns 0. This is expensive synchronous work: any future caller must run it
// on a worker outside wallet and chain locks, then revalidate wallet/chain state
// before signing or relaying anything. The caller must clear its original
// private request after this call. Request length must be 1..MAX_REQUEST_BYTES;
// statement and proof capacities must equal their constants exactly. All
// pointers must be valid, suitably aligned, and non-overlapping for the call;
// the request must remain readable and immutable for its entire duration.
// Failure returns 0 and leaves both output buffers and lengths unchanged.
// Panics are caught; allocation failure may abort the process. No native caller
// is enabled by this declaration.
int32_t olc_pqsh_prove_payment(const uint8_t* request, size_t request_len,
                               uint8_t* statement, size_t statement_capacity,
                               size_t* statement_len, uint8_t* proof,
                               size_t proof_capacity, size_t* proof_len);

// Offline wallet recovery only: these functions do not verify a payment proof
// or authorize spending. Secret bytes are five canonical little-endian u64
// owner-secret words followed by the standard 64-byte ML-KEM-768 seed.
// Recipient bytes are five little-endian owner-lock words followed by the
// 1184-byte ML-KEM-768 encapsulation key. Return 1 on success, 0 on failure.
// Fixed buffer lengths must equal their constants; statement length is bounded
// by OLC_PQSH_EXPERIMENT_MAX_STATEMENT_BYTES. Pointers must reference valid
// buffers for the duration of the call; buffers must not overlap. Failures
// leave output buffers unchanged. Null pointers and panics return 0.
// Only the 64-byte ML-KEM seed and public recipient. The caller must release
// the returned handle once after its last use. Null indicates failure.
struct OlcIncomingKey;
struct OlcIncomingKey* olc_pqsh_view_new(const uint8_t* seed, size_t seed_len,
                                         const uint8_t* recipient, size_t recipient_len);
void olc_pqsh_view_free(struct OlcIncomingKey* key);
// Return zero for any mismatch, invalid framing or invalid note.
uint64_t olc_pqsh_incoming_value(const struct OlcIncomingKey* key,
                                const uint8_t* statement, size_t statement_len, uint32_t index);
int32_t olc_pqsh_receiver_generate(uint8_t* secret, size_t secret_len,
                                   uint8_t* recipient, size_t recipient_len);
int32_t olc_pqsh_receiver_valid(const uint8_t* data, size_t len);
int32_t olc_pqsh_receiver_public(const uint8_t* secret, size_t secret_len,
                                 uint8_t* recipient, size_t recipient_len);
int32_t olc_pqsh_recover_output(const uint8_t* secret, size_t secret_len,
                                const uint8_t* statement, size_t statement_len,
                                uint32_t index, uint8_t* note, size_t note_len);

// Derive confidential wallet metadata for a canonical note owned by secret.
// Note bytes are value (LE u64), randomness (5 LE u64 field words), then
// owner_lock (5 LE u64 field words). Info bytes are value (LE u64), commitment
// (5 LE u64 field words), then nullifier (5 LE u64 field words). This does not
// prove payment validity or authorize spending. Exact fixed lengths are required;
// pointers must reference valid non-overlapping buffers. Failure leaves info
// unchanged. Null pointers and panics return 0.
int32_t olc_pqsh_note_info(const uint8_t* secret, size_t secret_len,
                           const uint8_t* note, size_t note_len,
                           uint8_t* info, size_t info_len);

#ifdef __cplusplus
}
#endif
#endif
