#!/usr/bin/env bash
# Check the unstripped executable. Wire and database compatibility types
# (e.g. SaplingTxData) are allowed, legacy crypto implementations are not.
set -euo pipefail
export LC_ALL=C
binary=${1:-src/organiclifed}
symbols=$(mktemp)
trap 'rm -f "$symbols"' EXIT
nm "$binary" > "$symbols"
grep -q 'olc_pqsh_verify_experiment' "$symbols" || {
    echo "Missing PQ verifier or stripped executable: $binary" >&2
    exit 1
}
if grep -Ei 'secp256k1|chiabls|[0-9]bls[0-9]|CBLSWrapper|librustzcash|PedersenHash[0-9]+(combine|uncommitted)|SaplingValidation|groth16|bellman|jubjub|bls12_381|zcash_primitives|sapling_crypto' "$symbols"; then
    echo "Unexpected legacy crypto in $binary" >&2
    exit 1
fi
