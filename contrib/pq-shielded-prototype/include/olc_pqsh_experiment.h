// Copyright (c) 2026 The OrganicLife Coin developers
// Distributed under the MIT software license, see the accompanying file COPYING.
#ifndef OLC_PQSH_EXPERIMENT_H
#define OLC_PQSH_EXPERIMENT_H

#include <stddef.h>
#include <stdint.h>

#define OLC_PQSH_EXPERIMENT_MAX_STATEMENT_BYTES 4375u
#define OLC_PQSH_EXPERIMENT_MAX_PROOF_BYTES (1024u * 1024u)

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

#ifdef __cplusplus
}
#endif
#endif
