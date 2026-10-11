// Copyright (c) 2026 The OrganicLife Coin developers
// Distributed under the MIT software license, see the accompanying file COPYING.
#ifndef OLC_PQSH_EXPERIMENT_H
#define OLC_PQSH_EXPERIMENT_H

#include <stddef.h>
#include <stdint.h>

#define OLC_PQSH_EXPERIMENT_MAX_STATEMENT_BYTES 4375u
#define OLC_PQSH_EXPERIMENT_MAX_PROOF_BYTES (1024u * 1024u)
#define OLC_PQSH_RECEIVER_SECRET_BYTES 104u
#define OLC_PQSH_RECEIVER_BYTES 1224u
#define OLC_PQSH_NOTE_BYTES 88u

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

// Offline wallet recovery only: these functions do not verify a payment proof
// or authorize spending. Secret bytes are five canonical little-endian u64
// owner-secret words followed by the standard 64-byte ML-KEM-768 seed.
// Recipient bytes are five little-endian owner-lock words followed by the
// 1184-byte ML-KEM-768 encapsulation key. Return 1 on success, 0 on failure.
// Fixed buffer lengths must equal their constants; statement length is bounded
// by OLC_PQSH_EXPERIMENT_MAX_STATEMENT_BYTES. Pointers must reference valid
// buffers for the duration of the call; buffers must not overlap. Failures
// leave output buffers unchanged. Null pointers and panics return 0.
int32_t olc_pqsh_receiver_generate(uint8_t* secret, size_t secret_len,
                                   uint8_t* recipient, size_t recipient_len);
int32_t olc_pqsh_receiver_public(const uint8_t* secret, size_t secret_len,
                                 uint8_t* recipient, size_t recipient_len);
int32_t olc_pqsh_recover_output(const uint8_t* secret, size_t secret_len,
                                const uint8_t* statement, size_t statement_len,
                                uint32_t index, uint8_t* note, size_t note_len);

#ifdef __cplusplus
}
#endif
#endif
