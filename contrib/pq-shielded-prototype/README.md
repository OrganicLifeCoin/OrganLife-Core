# Native PQ shielded payments

Version 1.12.0 enables the verifier in all node builds. The [network reference](../../doc/pq-only.md)
defines activation and compatibility. Use the public fixture keys and example
transactions only on disposable regtest nodes. Never send funds to fixture keys.

The experiment uses Triton VM 9.0.0 with native STARK proofs and Tip5 hashes.
The VM constrains hidden ownership, note openings, Merkle membership, integer
amounts and fee-inclusive conservation. Payments support at most two private
inputs and two private outputs. The note tree has depth 32 and at most
4,294,967,295 occupied leaves.

The in-memory pool rejects unknown roots, duplicate commitments and spent
nullifiers. Each payment updates its balance by `deposit - withdrawal - fee`.
Failed proof acceptance leaves the pool unchanged. The offline pool does not
authenticate deposits against real UTXOs or award fees to real stakers.

## Run the experiment

Use Rust 1.89 or newer. Run these commands from this directory:

```sh
RAYON_NUM_THREADS=4 cargo +1.89.0 test --locked --release -- --test-threads=1
cargo +1.89.0 run --locked --release -- payment-demo
cargo +1.89.0 fmt --check
cargo +1.89.0 clippy --locked --release --all-targets -- -D warnings
```

The demo creates fresh receiver keys and canonical random note fields.
It performs a fake deposit, an encrypted private transfer with change, and a
withdrawal. It recovers notes from the final proof-bound effects before client
acceptance. It prints public proof sizes and timing metrics, not keys or openings.
The remaining fake pool balance is 9 base units, not 9 OLC.

Run the resource-heavy proof suite serially, including its deliberate busy-job
test. The tests exercise native proofs, invalid witnesses, replay rejection and
unchanged state after failed acceptance. Recovery tests reject wrong receivers,
altered envelopes, invalid fields and forged authenticated note openings.
Published vectors cover HKDF-SHA256, AES-256-GCM and ML-KEM-768 decapsulation.
These checks do not prove privacy, soundness, anonymity or a quantum security margin.

## Exchange a payment proof

Use these commands for the fixed public payment fixture:

```sh
cargo +1.89.0 run --locked --release -- prove-payment payment.proof
cargo +1.89.0 run --locked --release -- verify-payment payment.proof
```

The fixture uses two inputs and two outputs. Its witnesses are public test data.
This fixture demonstrates cross-machine verification, not payment privacy.
The verifier constructs the program, claim and STARK parameters locally.
A proof file cannot select a different program or claim.

Proof files contain little-endian 64-bit field words. Imports require canonical
field values, exact native encoding and at most 1 MiB. Exports refuse to
overwrite an existing file. The encoding is not a network transaction format.

The original arithmetic benchmark remains available:

```sh
cargo +1.89.0 run --locked --release
cargo +1.89.0 run --locked --release -- prove sample.proof
cargo +1.89.0 run --locked --release -- verify sample.proof
```

That benchmark proves three secret squares with the public sum 227.
Its public test witness does not represent a private payment.
Its metrics do not represent the payment relation.

## Experimental C++ verifier boundary

The crate also builds a Rust static library with the C interface in
`include/olc_pqsh_experiment.h`. This interface verifies the offline payment
relation only. It does not accept a node transaction, authenticate transparent
funding, check pool state, credit fees or validate required recovery envelopes.
The optional node build links the verifier through one Rust archive. Normal
builds and consensus acceptance guards are unchanged.

Export the public statement for the same fixed fixture:

```sh
cargo +1.89.0 build --locked --release
target/release/pq-shielded-stark-benchmark export-payment-statement payment.statement
target/release/pq-shielded-stark-benchmark prove-payment payment.proof
```

Both exports refuse to overwrite existing files. The statement contains a fixed
experimental marker, identity and version, action, counts, canonical field
digests, occupied count, integer amounts and length-prefixed effects. It is capped
at 4,375 bytes; the native proof is capped at 1 MiB. Unknown contexts/versions,
invalid shapes/amounts, noncanonical fields and truncated/trailing encodings are
rejected. A proof cannot supply a verifier program or security parameters.

Compile the small C++ check against the actual static library. On Linux:

```sh
c++ -std=c++17 -Wall -Wextra -Werror -Iinclude tests/verify_ffi.cpp \
  target/release/libpq_shielded_stark_benchmark.a -ldl -lpthread -lm -o /tmp/olc-verify-ffi
/tmp/olc-verify-ffi payment.statement payment.proof
```

On macOS, use `-liconv -lm` instead of `-ldl -lpthread -lm`.
The check verifies a real proof and rejects altered effects/context, truncation,
null buffers and oversized lengths. The caller must provide readable, immutable
buffers and eventually construct statements from trusted transaction effects.
The interface rejects invalid sizes before reading and contains Rust unwinding.
It cannot make arbitrary invalid foreign pointers safe or catch allocation aborts.

## Node integration

Build with Rust 1.91.1 and `--without-libs`. The locked manifest in `node/`
produces `librustzcash_pqsh.a`. The legacy experiment names remain in the
wire format and RPC names for compatibility.

The hidden `verifyshieldedexperiment "hexstring"` RPC is a diagnostic.
It snapshots actual mature funding outputs from the node's UTXO view, checks ML-DSA
funding signatures, reconstructs proof-bound transaction effects, validates one
fixed-size recovery envelope per private output, and verifies the native proof.
It separately checks statement-vs-pool requirements: balance, retained root and
occupied count, spent nullifiers and duplicate commitments. These diagnostic
fields are independent: pool requirements can pass even when proof or funding
fails. The response names the snapshot tip and always reports `accepted: false`.
It never accepts or relays a transaction. A successful result is not consensus
approval, receiver recovery or a privacy certificate.

Transparent input/output sums are U/O, deposit is D, withdrawal W and fee F.
Deposits require D=U-O; withdrawals require W=O and no transparent inputs;
private transfers have no transparent inputs/outputs. Signed value balance is
W+F-D. Experimental consensus accounting credits F exactly once, satisfying
U+(W+F-D)-O=F. The pool delta is D-W-F.

Funding signatures bind the final statement, exact proof bytes, ordered funding
public keys and input index under a distinct experimental ML-DSA context.
Construct final effects, generate the proof, then sign. Signing only the statement
would allow a deposit recipient to replace its randomized proof and change the
transaction ID without the funding key. Proof claims do not include signatures.

After building the standalone fixture prover and experimental node, run the
disposable-node integration check from the repository root:

```sh
python3 test/functional/feature_pq_shielded_experiment.py \
  --srcdir="$PWD/build-pq-shielded/src" \
  --configfile="$PWD/build-pq-shielded/test/config.ini" \
  --fixture-prover="$PWD/contrib/pq-shielded-prototype/target/release/pq-shielded-stark-benchmark"
```

The test starts a fresh node with wallets, listening, discovery, staking and
external connections disabled. It uses public fake witnesses, checks a real
proof and rejects altered fees/effects/transactions, malformed framing, missing
funding and truncated proofs. Admission rejects its unknown pool root and
pre-activation height.
The fixture command `prove-bound-fixture <statement-file> <new-proof-file>`
accepts only fixed public fixture fields with changed effects; it is not a
wallet prover and refuses to overwrite proof files.

The hidden `bindshieldedexperiment` RPC fills trusted effects without signing or
relaying. `signshieldedexperiment` verifies the proof and signs funding inputs
with matching wallet keys; encrypted wallets require full unlock. Keys do not
leave the wallet. Neither hook creates private notes or recovery keys.

The default node queues eight independent shielded payments by default
(1–32 depending on the mempool budget) and mines one
per block, with confirmed transparent funding only. Mode-specific transaction
and payload limits allow a proof up to 1 MiB; other limits remain unchanged. The
default block template reserves enough space. See the network reference for fees.
Run the real-node public-witness deposit/transfer/withdrawal check with:

```sh
python3 test/functional/feature_pq_shielded_lifecycle.py \
  --srcdir="$PWD/build-pq-shielded/src" \
  --configfile="$PWD/build-pq-shielded/test/config.ini" \
  --fixture-prover="$PWD/contrib/pq-shielded-prototype/target/release/pq-shielded-stark-benchmark"
```

Its witnesses and zero-filled recovery envelopes are public test data, not usable
private wallet notes. The command `export-lifecycle-statement` takes an action
(`deposit`, `transfer` or `withdraw`) and a new output filename. These fixtures
leave 9 base units in the pool, not 9 OLC. The separate wallet test below
uses privately generated notes and a restored receiver. Resource qualification and independent cryptographic review remain open.
Mainnet remains disabled. Testnet uses the [experimental activation schedule](../../doc/pq-only.md#pq-shielded-payments-on-testnet-and-regtest).

## Native state foundation

The optional node build has a fixed-size depth-32 commitment frontier. Its hash
bridge uses the same Tip5 tree functions as the Rust prototype and rejects
noncanonical field words. Native tests compare roots with Rust fixtures.

Appending notes also stores their public leaf hashes and newly completed subtree
hashes in the same atomic batch and undo journal. It does not store historical
tree snapshots or private witnesses. Current-root membership paths read completed
subtrees and combine the partial right edge with deterministic empty hashes.
The selected leaf and reconstructed root must match; missing or damaged nodes
fail closed. Disposable databases created before this index need reindex before
wallet spending can prepare membership paths.

Bounded public shielded records use the existing coin-view cache and chainstate
database, not a separate database or all-history snapshot store. Records and the
consistent best-block marker share the final LevelDB batch. Damaged records raise
an error instead of appearing missing. Bounded undo journals preserve the first
value of each changed record and require a matching post-state before rollback.
Tests cover discarded child caches, disk reopen, record/coin/tip persistence,
reverse undo, corruption and write rejection before arguments are consumed.

A versioned pool record stores balance, frontier and up to 128 recent append
roots, each paired with its occupied count. An initialization marker detects
missing metadata in an initialized pool. Separate records store spent
nullifiers and commitment positions. Preparation checks the shared bounded
statement format, subtracts both withdrawals and fees, rejects stale roots and
duplicates, and returns changes without applying them. Applying those changes
requires separate successful funding and proof verification. Tests use synthetic
public statements to check state mechanics, disk restart and guarded undo; they
are not admitted payments.

Block connection initializes the pool even at an empty activation block. Later
heights require initialized metadata. Bounded per-block public journals restore
the exact pool, commitment and nullifier pre-state on disconnect, alongside the
existing UTXO undo. Mempool checks run again after blocks and reorgs. Corrupt or
missing active metadata and partially committed coin batches require explicit
reindex; a failed flush must not be blindly retried. Reindex rebuilds from blocks.

## Candidate note recovery

Recovery uses final ML-KEM-768, HKDF-SHA256 and AES-256-GCM.
Each output has a fresh KEM encapsulation and a fresh 12-byte nonce.
The fixed envelope contains 1,204 bytes, including an 88-byte note and a
16-byte authentication tag. The transaction does not publish receiver keys or
stable receiver tags.

The authenticated context contains the experiment, suite, pre-encryption
effects, output index, commitment and KEM ciphertext. The KDF also includes the
locally known receiver tuple. The receiver requires a canonical, positive,
bounded value, its own owner lock and the exact note commitment.

The proof binds envelope bytes but does not prove correct note encryption.
A malicious sender can create an unusable envelope and lose its funds.
Client acceptance requires successful recovery. Recovery is not a consensus rule.

The experiment pins RustCrypto `ml-kem` 0.3.2, `aes-gcm` 0.11.1, `hkdf` 0.13.0
and `sha2` 0.11.0. The [ML-KEM publisher states that the implementation is
unaudited](https://docs.rs/ml-kem/0.3.2/ml_kem/).
The historical AES-GCM audit does not certify this version or this composition.
Standard algorithms do not certify recipient anonymity or the complete payment system.

### Experimental receiver custody

The wallet can now store real receiver secrets in its existing
wallet database. A receiver uses five canonical owner-secret words and the
64-byte ML-KEM seed. The public tuple contains the owner lock and the ML-KEM
encapsulation key. These internal bytes are not a final receiving address.

Unencrypted wallets store the secret with the existing secure allocator.
Wallet encryption replaces it with a fixed-size XChaCha20-Poly1305 record in
the same database transaction as the wallet master key. The storage key has a
separate derivation domain; the authentication binds the record version, chain
genesis and public receiver. Every decrypted or plain secret must reconstruct
that receiver. Locked and staking-only wallets cannot create or read secrets.
Configured automatic backups complete before a new receiver is returned;
users can still disable automatic backups under the existing wallet policy.
Restart, backup restore and passphrase changes have native wallet tests.

The C recovery interface returns a note only after checking its authenticated
envelope, exact output index, owner lock and commitment. It does not verify a
proof, chain membership, confirmations or whether the note has been spent.
Do not credit a balance or authorize a spend from recovery alone. The internal
note-info interface checks canonical ownership before deriving value, commitment
and nullifier; its result is confidential wallet data, not an address export.
The RPC below exposes only the public receiver. Keep a wallet backup
made after creating each receiver. There is no receiver key export.

### Experimental wallet note inventory

Native wallet notifications and rescans can recognize owned recovery envelopes
and persist their transactions through the existing wallet database and backups.
The encrypted envelope is the durable note record. Fully unlocked encrypted
wallets can cache note bytes and nullifiers in fixed-size XChaCha20-Poly1305
records. The associated data binds the network, transaction and receiver set.
A missing or invalid record triggers recovery from the envelope. Unencrypted
wallets keep the index in memory only. Expanded ML-KEM keys used for scanning
are dropped on lock. Explicit `loadview` permits incoming amount detection while
locked or staking. The spending inventory still requires a full unlock.
Unlock fully and rescan for receipts missed while locked or after restoring a
keys-only backup.

Internal snapshots check commitment positions and spent nullifiers against the
current trusted public pool. Confirmed notes also require an active-chain wallet
transaction; competing transaction IDs cannot double-count one commitment.
Pending spend reservations use the bounded experimental mempool queue, including
spends notified while locked. Pool rollback therefore does not leave a separate
private spend journal stale. Corrupt public markers or positions fail closed.

Native tests cover authentic recovery envelopes, restart, plain/encrypted backup
restoration, unlock/replay, competing receipts and synthetic pool/pending/rollback
mechanics. Their public-fake wallet fixture has no valid payment proof. This is
not end-to-end chain-rescan qualification or a restored-wallet spending test.
The Qt Send page shows confirmed available notes when Shielded is selected.

An internal full-unlock method can prepare up to two distinct selected spend
snapshots in selection order. It requires an active pool, current-chain confirmed
ownership, unspent/nonpending notes and trusted current-root membership paths.
Secure receiver/note buffers are ephemeral; no private witness file is written.
Native tests use these snapshots to prove a real offline transfer with change
and a two-input withdrawal outside wallet/chain locks, including restored receipt
database state. The initial trusted deposit fixture is synthetic: this is not
node funding, relay, full restored-wallet chain-rescan or usable-wallet approval.
Internal native preparation now runs the prover on a value-owned background
request, without wallet or chain pointers. One job per wallet reserves selected
notes; polling and cancellation do not wait for the synchronous prover. Cancellation
discards publication, but its secure request remains in memory until proving ends;
wallet unload/shutdown joins the worker. Ready proofs retain their reservation
until cancellation, failed revalidation or handoff to wallet commit.

Handoff rechecks full unlock, chain-confirmed ownership and note positions,
spent/pending nullifiers, the retained root, pool balance/conflicts, exact funding
outputs and maturity/ownership, requested public fields and final transaction
effects. The wallet RPC verifies the proof, authorizes funding with ML-DSA-44
and submits through the usual wallet commit and relay path under the same locks.

### Private wallet payments

For local tests activate the regtest pool at height 200.
Use an isolated wallet and trusted local RPC client. RPC arguments and results
reveal amounts, receivers and links to previous transactions. Avoid command
history, request logging and shared clients. Keep fixtures isolated from real funds.

#### Addresses and Qt

The version 1 address is the ASCII prefix `olcsh1` (mainnet), `olcshtest1` (testnet) or `olcshreg1` (regtest) followed by Base58Check
of that same ASCII prefix and the 1,224-byte public tuple. The checksum covers
both the network domain and version. Decoding checks the exact length, canonical
encoding, field elements and ML-KEM public key. Old raw hex is rejected. Existing
receiver secrets and payment encodings are unchanged. Copy the full new address
from Receive. The QR contains that same address without a URI wrapper.

On Receive select Shielded and create a new address. On Send the original
Transparent / Shielded switch selects the source. Paste a shielded address to
deposit or transfer. Select Shielded and paste a transparent PQ address to
withdraw. Review the recipient, amount, fee and total before confirming.
The Qt path charges 0.02 OLC, selects up to two largest available inputs and
returns change to the last funding key or receiver. Clear manual coin control,
custom change and custom fee settings before sending. Input address reuse can
link transparent change to its source. Use RPC for explicit input and change
selection.

The hidden `walletshieldedexperiment` RPC accepts the following actions.

* `newreceiver` stores a fresh key and returns its public receiver.
* `notes` returns owned notes with amount, confirmation and spend state.
* `prepare` takes an object with all four arrays and an explicit fee in OLC.
  For example, to transfer one 1 OLC note minus a 0.01 OLC fee, pass
  `{"funding":[],"notes":[{"txid":"<txid>","index":0}],"transparent":[],"shielded":[{"receiver":"<olcshreg1…>","amount":"0.99"}],"fee":"0.01"}`.
  For deposits use wallet PQ outpoints in `funding` instead of notes. For a
  withdrawal include `{"address":"<regtest PQ address>","amount":"0.99"}` in
  `transparent`. Specify all change explicitly. Each array allows two entries.
  The result is a random job ID scoped to this wallet session.
* `send` with `{"job":"<id>"}` returns the transaction ID on successful commit.
  Retry the same job while the proof is running. After a lost response check
  wallet history before preparing another payment.
* `cancel` with the same object discards the job. A running worker finishes
  before the wallet can start the next proof.

The two-node test uses a 0.02 OLC fee per transaction and default regtest relay
policy. It restores the receiving wallet from a backup taken before the transfer,
rescans, spends the recovered note and checks the PQ payout. It needs no external
fixture prover.

```sh
python3 test/functional/feature_pq_shielded_wallet.py \
  --srcdir="$PWD/build-pq-shielded/src" \
  --configfile="$PWD/build-pq-shielded/test/config.ini"
```

Normal builds of this branch reject experimental receiver key records instead
of silently ignoring them. Do not open these disposable wallets with older
binaries. Encryption does not remove earlier unencrypted wallet backups.
Zeroizing receiver storage and temporary seeds do not harden all VM witness
copies or certify the cryptographic composition.

### Experimental private-payment builder

The internal Rust builder and `olc_pqsh_prove_payment` C interface construct a
payment from owned private notes, exact depth-32 membership paths and public
receiver tuples. They check canonical fields, recipient keys, ownership,
membership, unique inputs, action shape and fee-inclusive value conservation
before proving. New output notes and authenticated recovery envelopes use fresh
randomness. The result is only a bounded public statement and a locally verified
native proof, not a signed or accepted node transaction.

The private request is at most 9,600 bytes and is not a network or file format.
It has the marker `OLCSHW00`, action byte, root (five LE u64 field words), occupied
LE u32, deposit/withdrawal/fee LE u64, base-effects length LE u32 and those bytes,
then an input count byte and input records, then an output count byte and output
records. Each input is receiver secret (104 bytes), note (88 bytes), index
LE u32 and 32 sibling digests (five LE u64 field words each). Each output is the
1224-byte receiver tuple followed by a positive LE u64 value. At most two inputs
and two outputs are allowed; trailing bytes and noncanonical values are rejected.
Base effects plus framing and all recovery envelopes must fit 4,096 bytes.

The C interface requires exactly 4,375-byte statement and 1-MiB proof capacities,
plus separate output lengths. Valid aligned buffers must not overlap, and the
request must remain immutable throughout the call. Failure
leaves every output and length unchanged, including when another native proof
job is busy. It contains Rust unwinding, not allocation aborts. The request copy
is zeroizing, but callers must clear their original private request too; typed
note, digest and VM witness copies still need secret-lifetime qualification.
The serialized proving witness stays inside the wallet process.

Construction is synchronous and resource-heavy. The optional native wallet caller
runs it on a worker outside wallet/chain locks, then revalidates the current pool,
tip, note reservations, fees and funding before returning an unsigned preparation.
The send RPC holds the chain and wallet locks from revalidation through commit.
The ABI serializes native proof jobs with a nonblocking process-local lock;
the internal Rust entry point leaves serialization to its caller. It does not
check current chain membership, spent state, transparent funding or recipient
acceptance. Tests with randomly generated receivers exercise deposit, transfer
with change, and withdrawal, including recovery and spending with restored
receiver secrets in the offline pool. They are not native wallet restore/rescan
qualification, platform/resource qualification or a privacy certificate.

## Integration limits

Observed payment proofs contain approximately 0.77-0.88 MB of native data.
Actual sizes vary with prover randomness. This exceeds ordinary OLC transaction
limits; PQ shielded payments have a separate size limit. The
experiment does not use an elliptic-curve wrapper.
### Regtest proof profile

The payment prover, wallet and verifier pin Triton VM 9.0.0 to expansion 8
and 86 FRI queries. The verifier takes no parameters from the sender.
The educational sum-of-squares example retains the default query count.

Under the heuristic that each independent query has error 1/8, the query
term is (1/8)^86 = 2^-258. Halving that exponent for idealized quantum search
gives 129 bits for that term. This is a **model for one term only**.
No proven end-to-end post-quantum bit count is available. The arithmetic
does not bound the AIR, extension-field challenges, Tip5, the Fiat–Shamir
transform in the quantum random oracle model or multi-target attacks.
Mainnet activation remains disabled pending independent analysis of all terms.
The current cubic extension over a roughly 64-bit base field has fewer
than 192 bits of challenge space per element. More queries and grinding
alone cannot certify a 128-bit PQ bound for this protocol. A replacement
profile must justify its field, commitments and transcript together.

The wallet child sets `TVM_LDE_TRACE=no_cache`. On macOS arm64 a local
two-input benchmark using this setting proved and verified a 992,680-byte
proof with 1,463,074,816 bytes peak RSS. An earlier cached run used
6,872,907,776 bytes peak RSS and produced a 984,320-byte proof. Both are
samples. Proof sizes vary, and the 1,048,576-byte cap still applies.
Disabling trace caching changes the time and memory trade-off only.

The local Triton fork requires a 16-bit SHA-256 work check after the last
FRI polynomial and before sampling any opening indices. The prefix hashes
the ASCII domain `OrganicLife/PQSH/FRI/grind/v1`, difficulty as LE32 and
one squeeze of the transcript sponge copy (each field element as LE64).
The prover appends a LE32 nonce to this hash input until the first 16 hash
bits are zero. The verifier checks once. Both absorb the tagged nonce item
in the original sponge before deriving the queries. No grinding bits are
credited to the estimate. Old proofs fail verification. Use a fresh
disposable regtest chain for this profile.

The source under `third_party/triton-vm-9.0.0` comes from the crates.io
archive with SHA-256
`dc5c2b343f60bdaaff8f5174a237a32609a07cc865713b9b0f1f8f39c8839b58`
and upstream revision `b37f47373a12c34a54db8a78cc7db25f35fb7cc6`.
The fork adds sha2 in Cargo.toml, a tagged nonce in src/proof_item.rs,
errors in src/error.rs and the protocol in src/fri.rs. Both Rust entry
points use this source. Treat protocol updates as incompatible until tested.

Run `cargo test --release --locked --lib measure_high_query_payment -- --ignored --nocapture`
to measure the two-input fixture and check the 1 MiB cap.

Under the older proof profile one measured two-input proof required about 5 seconds and 3.5-3.6 GiB of peak
resident memory on Mac ARM64 and Linux x86-64. Cross-machine verification took
about 22-33 ms. The three-payment Mac demo reached approximately 4.1 GiB of peak
resident memory. These samples do not establish worst-case resource limits.

The offline Rust pool keeps roots and spent nullifiers in memory. Its acceptance
uses temporary tree and pool snapshots; it does not use the native storage
helpers. Public-fixture node payments exercise separate C++ persistence and undo;
they do not establish wallet recovery. The VM also copies secret witnesses, so this is not hardened
key storage.

Node integration requires an independently reviewed protocol and resource budget.
The regtest wallet test covers one restored-wallet spend. Encrypted recovery
qualification, cross-platform GUI testing and public network qualification
require separate work.
Mac ARM64 and Linux x86-64 tests do not replace Linux ARM64 tests.
There is no client-ready or value-bearing release from this experiment.

## Primitive vector sources

- [RFC 5869, Appendix A.1](https://www.rfc-editor.org/rfc/rfc5869)
- [NIST CAVS AES-GCM vectors in the pinned RustCrypto source](https://docs.rs/crate/aes-gcm/0.11.1/source/tests/aes256gcm.rs)
- [NIST ML-KEM prompt, group 6, test 96](https://github.com/usnistgov/ACVP-Server/blob/975de31eb83d87039ec88934fdc47d8c312b892d/gen-val/json-files/ML-KEM-encapDecap-FIPS203-tr1/prompt.json)
- [NIST ML-KEM expected result](https://github.com/usnistgov/ACVP-Server/blob/975de31eb83d87039ec88934fdc47d8c312b892d/gen-val/json-files/ML-KEM-encapDecap-FIPS203-tr1/expectedResults.json)
