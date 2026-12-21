# PQ-only network reference

OrganicLifeCoin mainnet, testnet, and regtest use ML-DSA-44 for payments,
staking, operator signatures, and governance. This is a clean incompatible
chain. Legacy wallets, addresses, transactions, staking, multisig, Sapling
payments, delegation, WIF, and BIP32 seeds are not accepted.

## PQ shielded payments on testnet and regtest

Mainnet rejects shielded payments at every height. On testnet the first block
whose parent has median time past at least 1797638400 (2026-12-19 00:00 UTC)
initializes the pool. The activation uses the median of the previous 11 block
timestamps and is independent of the height 240,000 upgrade. The wall clock
alone cannot activate a stalled chain. Receivers with the `olcshtest1` prefix
can be created or recovered before activation. Wallet spending requires an
active tip and initialized pool. Use test coins only and upgrade every validator
to the same proof profile before testing. Regtest initializes at height 200.
The new experimental proof parameters reject old regtest proofs. Use fresh
disposable regtest data. The 128-bit PQ soundness target remains unverified. Each backup
must include all receiver keys. Fully unlock and rescan after restoring.

Use Rust 1.91.1 with the locked node manifest. Run `./autogen.sh`, configure
with `--without-libs` and rebuild. Shielded verification is mandatory. The
historical experiment option cannot disable it. Do not mix older Rust archives
with these binaries.

In Receive choose Shielded and generate an address. In Send the selected tab
sets the source. The recipient address determines whether the output is
transparent or private. The Qt shielded flow selects at most two inputs,
lets the sender edit the total fee (default 0.02 OLC), creates fresh
change and shuffles shielded outputs.
The [wallet RPC](../contrib/pq-shielded-prototype/README.md#private-wallet-payments)
requires explicit outputs including change.
Addresses bind the public receiver to its network with Base58Check.

The mempool queue admits one shielded transaction per 36 MB of
`-maxmempool`, clamped to 1–32 entries (eight by default). A replacement
may displace one conflicting shielded transaction or, when full, the
lowest-fee eligible entry. Its fee rate must increase and the absolute fee
increase must cover the relay floor for the new transaction (minimum one
base unit). Transparent transactions and entries with descendants cannot be
displaced this way. Block templates select one eligible proof by fee.
Funding must be confirmed. Nodes do not store shielded orphans.
Proofs can reach 1 MiB. The default shielded relay floor is 1,000 base units per kB.
Explicit `-minrelaytxfee` and `-blockmaxsize` settings can prevent inclusion.
Transparent payments retain their existing fee policy. Fees, timing, input
and output counts, deposits and withdrawals remain observable.

Wallet proving runs in a child process on macOS and on Linux with glibc 2.34
or newer at runtime. Linux checks for `posix_spawn_file_actions_addclosefrom_np`
before launching the worker. Windows and older glibc systems can verify proofs
but cannot create them. The worker disables Triton trace caching to reduce peak memory
at the cost of extra computation. Unsupported hosts fail the job. The worker receives private inputs
through a socket and has a ten-minute deadline. It shares the user's OS
permissions. A separate process limits the effects of a prover crash but
cannot guarantee that a machine under memory pressure will stay responsive.

On testnet or regtest, fully unlock an encrypted wallet and use
`walletshieldedexperiment loadview` to retain incoming viewing keys for
the current receivers in memory. This explicitly permits incoming detection
and amount lookup while locked or staking. Use
`walletshieldedexperiment incoming '{"txid":"…"}'` for a wallet transaction.
The result cannot tell whether a note was spent. Use `clearview` or restart
to remove viewing keys. Load again after adding receivers. A full unlock
and rescan recover missed transactions.

For encrypted wallets a full unlock also allows reading a fixed-size encrypted
note and nullifier cache in `wallet.dat`. Each entry authenticates the transaction,
network and receiver set. A missing or damaged entry is rebuilt from the stored
transaction. Spend status, position and pending reservations are checked live.
The wallet clears its normal scanning keys on lock. Only explicitly loaded
viewing keys can persist in memory until `clearview` or exit.

## Network profiles

### Mainnet

- Release profile: v1.42.0, retaining the existing mainnet genesis and chain history.
- Genesis launch: 2026-09-16 14:00 UTC (16:00 Europe/Prague).
- Genesis hash: `0000091cf3aeeed50f65d6e640a35029d7b541b4e42950232385b13e88a12fdb`.
- PQ address HRP: `olcpq`.
- P2P and RPC ports: `43721` and `43723`.
- PQ registry and service activation: height 1.
- PoS activation: height 10,081.
- Bootstrap peers: `2.29.11.56:43721` and `2.29.14.202:43721`.

The daemon can start before genesis for wallet and operator preparation. It must
not accept or create a non-genesis mainnet block before the launch time.
Mainnet and testnet use separate services and data directories on the bootstrap hosts.
Never use a testnet peer for mainnet.

The block-1 reward is `264,444,444.18 OLC`. The miner selected for block 1
chooses the PQ payout address. The chain does not assign this reward to a fixed
address. The supply cap is `777,777,777 OLC`.

Mainnet derives its first finality bootstrap from validated chain history after
registry and service activation. The first historical committee needs at least
four mature, non-revoked, service-configured operators. A missing quorum pauses
finality; it does not stop ordinary payments or PoS production.

### Testnet

Testnet retains its existing genesis, network magic, and configured peers.
New nodes derive the first finality committee from validated chain history;
no manual checkpoint is needed for initial sync. The historical delayed first
certificate is accepted only if that committee stayed unchanged through its
predecessor, and its signatures and block ancestry verify. Existing explicit
testnet checkpoints remain supported. Before the first accepted certificate,
an unconfigured testnet node does not vote from a provisional checkpoint.
Its PQ address HRP is `olcpqtest`, P2P port is
`49716`, and RPC port is `49718`. Public testnet registry and service rules use
their configured activation height. Use a separate data directory, wallet, and
key set from mainnet.

### Regtest

Regtest uses HRP `olcpqregtest` and explicit local activation settings. The
regtest options described below are for disposable local qualification and must
not be used as mainnet recovery controls.

## Wallet and backup safety

Wallet encryption is optional. Encrypted wallets require full unlock before
creating an address or sending a payment. The Qt
Dashboard, Send, Receive, and history screens use the PQ path automatically.
By default, the wallet stores an independent ML-DSA-44 seed for each key. A text private-key export, WIF, or BIP32 seed cannot replace
a PQ wallet backup.

Qt and the daemon create the wallet on first start. Automatic backups are on
by default and retain up to 10 snapshots in the network data directory's
`backups` folder. New PQ receiving, change, and operator keys are backed up
before use. Set `createwalletbackups=0` to opt out. A separate backup destination
is optional; if requested, it must succeed before the address or transaction is
exposed. Unencrypted wallets produce unencrypted backups.
Encrypting the wallet later does not encrypt its older backup files.
After encryption or a passphrase change, make and verify a new backup.
Secure older copies separately, including snapshots in `backups`. Changing
the passphrase rotates the master key and re-encrypts the live wallet.
Older backups still hold the old keys. A copy containing HD entropy can
also derive later keys from that phrase. Move funds to an independent
wallet if the phrase or an earlier backup was exposed.

Automatic snapshots create a new file, flush it, compare it with the wallet checkpoint, and
do not replace existing files or links. A failed snapshot may leave an
incomplete new file; do not use it for recovery. The ordinary `backupwallet`
RPC keeps its existing overwrite behavior.

Filesystem or hardware failure can still defeat recovery. These checks are not
power-loss certification. Keep an independent, tested encrypted backup. Wallet
metadata is not fully encrypted, so use a private backup directory when its
metadata requires protection. Platform ACL inheritance remains the owner's
responsibility.

Useful RPCs are:

- `getnewpqaddress ( backup_destination )`
- `listpqaddresses`
- `listpqunspent`
- `sendpqtoaddress address amount ( backup_destination selected_inputs )`
- `sendpqmany {"address":amount,...} ( backup_destination selected_inputs )`
- `backupwallet destination`
- `getstakingstatus`

## Operator and masternode safety

A controller wallet holds the collateral and controls funds. The operator host
runs without the controller wallet. Operator credentials authorize service and
signing actions; they cannot spend controller funds. Keep the collateral wallet
off the operator host.

Each registration requires `4,000 OLC` collateral, an operator identity, a
service endpoint, and a payout address. Registration, update, service, and
revocation state is validated against the confirmed registry and undone with
blocks. Collateral spends remove the registration. Revoked, immature, missing,
or endpoint-less registrations are not eligible.

The controller information dialog copies exactly these settings:

```text
pqoperatorid
pqoperatorconfig
externalip
```

Paste them into the existing operator configuration. Keep `disablewallet=1`,
the correct network selection, and the registered service port. Do not copy a
controller wallet. Protect the configuration and clear clipboard history.
Keep operator credentials private. Anyone holding them can operate the node,
but the credentials do not grant access to controller funds.

Use one node instance and data directory for each operator. Preserve the
operator signing journal and checkpoint history. Never delete, restore, clone,
or roll back journal state to bypass a signing refusal. Rotate the operator key
through the controller when its exclusive history cannot be proven.

Operator record files use authenticated network and genesis binding, an
independent wrapping key, and strict file checks. Protected files must have
trusted ancestors, safe ownership, safe permissions, and no unsafe links.
The loader rejects wrong-chain records, malformed payloads, and ambiguous sources.
It does not protect against a
privileged administrator or a compromised service account.

On Windows, operator files require local fixed NTFS, ownership by the process
user, a nonempty DACL granting access to that user or LocalSystem, and safe
single-link regular files. Reparse points, UNC paths, alternate streams,
device paths, aliases, wrong sizes, and concurrent writers are rejected.
Native Windows checks use handle-based security inspection. Cross-compilation
does not qualify runtime behavior; run the native executable on local NTFS.

## Deterministic PQ recovery

Start with a fully unlocked encrypted wallet without an existing
PQ phrase. In Qt, open the wallet backup settings and choose **Create
recovery phrase** or **Restore from file**. On Windows use a private
directory on a fixed local NTFS volume. The file must have a private ACL
and cannot be a reparse point. Native Windows runtime qualification is pending.

For RPC, check the `pqhd` flag in `getwalletinfo`. Run the following commands
on **separate wallets** for creation and recovery, respectively.

```text
setuppqhd create "/absolute/private/new.words"
setuppqhd restore "/absolute/private/new.words" 20
```

The file is on the node host. Creation requires a new path and writes
**plaintext** with owner-only permissions. Anyone with the words can derive
the keys. Use a private directory on protected storage. Keep the phrase
offline and never paste it into the console. Restore requires a regular
owner-only file without symlinks or additional hard links.

The 24 English words encode 256 bits and a checksum using the
[BIP39 word list and checksum](https://bips.dev/39/). OrganicLife takes the
decoded entropy directly into HKDF-SHA512 with the network genesis as salt.
It uses separate receive, change, operator and shielded branches. Generic
BIP39 wallets use a different key derivation and cannot reproduce these keys.

Restore needs the complete confirmed block history. Each branch stops after
the configured number of consecutive unused keys (default 20, range 1–1,000).
Cancelling a new unused address rolls back the counter only if that key
is still the most recent on its branch. Choose a gap larger than any unused
run before a used key. Later unused
addresses may be issued again. A phrase cannot restore older random keys,
labels, unused keys or an operator's finality journal. Preserve and test full
wallet backups. Do not start a recovered operator with an old signing journal.

## Transactions and consensus

PQ transfers use transaction version 3 and type 8. Payload v1 allows two
inputs. From mainnet height 0, testnet height 240,000 and regtest height 288,
wallets emit transfer payload v2 with up to 16 inputs and 16 outputs. V1
allows two outputs. The `sendpqmany` RPC pays up to 15 distinct recipients
in one v2 transaction, reserving one output for change. V1 keeps its historical hash. Masternode and
governance wallet operations also use v2 from the same heights, with up to
16 inputs, two outputs and a 76,000-byte limit. Their txid commits to the
operation data and excludes trailing role or vote signatures. All of these
v2 txids exclude the input authorization witnesses. The wtxid hashes the complete wire bytes.
Block Merkle proofs use the full witness hash. Outpoints use the txid.
Qt backup settings offer **Consolidate outputs** for same-address UTXOs.
Consolidation takes up to two inputs before hardening and 16 afterwards.

At a PoS transition with hardening active and retargeting enabled, the first
PoS target resets to `posLimitV2`. Staking coinbase outputs requires both
coinbase maturity and the staking depth. Stake mode has one ML-DSA input, an empty coinstake marker, a staker output, and an optional masternode output. Coinbase and
stake rewards use PQ outputs, and matured rewards require ML-DSA authorization.

Transaction, block, Merkle, and staking identifiers retain 256-bit hashes.
ML-DSA is a signature algorithm, not a hash or encryption algorithm. Transaction
and block signatures bind the network genesis and use separate PQ contexts.
Non-PQ payments and staking are invalid after their network activation height;
pending invalid descendants are removed from the mempool.

Masternode fee inputs and external collateral must be confirmed. One operation
per registration may be pending. Registration updates, collateral spends,
ordinary child transactions, block connection, reorganization, and mempool
removal preserve the registry invariants. Automatic wallet funding and staking
exclude collateral, including revoked collateral. Explicit coin control may
select confirmed collateral and deliberately remove that registration.

The optional `sendpqtoaddress` or `sendpqmany` input list selects unique confirmed inputs up to the active limit. No other inputs are added. Malformed, unavailable, locked, or
insufficient selections fail before relay. Controller registration uses the
same automatic backup policy. The Qt dialog asks for fee and action approval.

Masternode rewards use one whole `6 OLC` network share per eligible block,
subject to the supply cap. One selected operator receives the share. Selection
uses deterministic eligible-operator state; registration alone does not ensure
payment. Service activity, collateral maturity, endpoint status, and revocation
remain consensus requirements.

## Governance

Governance is on-chain and PQ-only on all activated profiles. `createpqproposal`
creates a proposal with a PQ payment address. `creategovvotelock` locks PQ coins
until the proposal ends. `castgovvote` authorizes a vote with ML-DSA-44.
`listgovlocks`, `getgovvotestatus`, `getnextsuperblock`, and `getbudgetinfo`
report the resulting state.

Legacy proposal broadcasts, masternode votes, and finalized-budget messages are
ignored while PQ governance is active. Net locked-coin votes rank proposals
within the cycle budget. PoS blocks must include the exact selected PQ treasury
payment. Reorganization and reindex restore proposals, locks, votes, and
payments from the chain.

## Finality and service activity

Finality uses signed votes from a registered operator committee. Four eligible
members require three signatures for quorum. Operator credentials do not grant
voting authority. Nodes retain finalized checkpoints and reject conflicting
branches. Voting loss pauses finality, not ordinary payments or staking.

The first mainnet committee comes from validated historical registry state.
Later registrations do not replace that initial bootstrap committee. Before a
valid quorum certificate, the derived checkpoint remains rollbackable. After a
certificate, durable anchor protection applies. A reorganization that changes
an operator's signing context must not reuse its earlier votes or locks.

Service heartbeats and operator proofs bind the genesis, registration, operator
key, registry sequence, and a recent ancestor. Revocation, rotation, collateral
immaturity, and stale endpoints invalidate service eligibility. Service proofs
do not prove endpoint ownership, encryption, rewards, or committee membership.

After hardening, one block may carry up to four sequential finality certificates
with at most 96 signatures in total. Two conflicting authenticated votes by
one operator in the same committee, height, round and voting step can be
included as evidence. The operator loses eligibility for future rewards.
Collateral stays intact. The owner can replace the operator with a fresh key.
Disconnecting the evidence block restores the previous registry state.

## Experimental encrypted transport

Start both endpoints with `-pqtransport=1` to require encryption on every
connection. All profiles default to plaintext. Use `-connect` with upgraded
peers when testing this mode. A node with no compatible connections cannot
synchronize or contribute to finality. The transport requires
an ephemeral ML-KEM-768 exchange before VERSION. Each direction has its own
ChaCha20-Poly1305 key and sequence counter. Handshake key schedule 1
requires both encrypted endpoints to upgrade together. After 65,536
authenticated records in a direction the endpoints derive its next key,
erase that direction’s old key and continue the sequence counter. The
derivation adds no fresh entropy. Operator proofs bind the channel.
Check `pq_encrypted` in `getpeerinfo` after the handshake. Encrypted nodes
reject plaintext and cannot connect to default-mode nodes. Sizes and timing
remain visible. Ordinary peers have no authenticated identity. This experimental
protocol needs independent review before production use.

## Regtest qualification controls

The following controls are for disposable regtest qualification:

- `-nuparams=pq_masternodes:HEIGHT` selects a positive registry activation height.
- `-nuparams=pq_service:HEIGHT` selects service-heartbeat activation.
- `-pqautobootstrap=1` exercises automatic finality bootstrap locally.

On test chains, `-pqemergencycheckpoint=HEIGHT:BLOCKHASH` supports approved recovery
from a historical committee with fewer than four members and an existing durable anchor.

These controls require local validated history and do not authorize peer-selected
checkpoints, mainnet recovery, or bypassing journal protection. Emergency
recovery retains anchors, certificates, and signing journals. Healthy backlogs,
missing snapshots, wrong ancestry, and unsigned checkpoints do not qualify.

Regtest fault-injection and native platform tests cover wallet snapshots,
credential ACLs, journal append and flush failures, replacement failures,
reindex, restart, and process crashes. They are process-crash checks, not
physical power-loss, cryptographic certification, or deployment qualification.
Run Windows credential and journal executables on native Windows with `TEMP` on
local NTFS. Cross-built binaries require native runtime checks.

## Recovery invariants

Startup refuses inconsistent UTXO, EvoDB, chainstate, credential, or journal
metadata. It does not silently rebuild or delete wallet data. After a wallet
backup, use explicit `-reindex` or `-reindex-chainstate` to rebuild from existing
block files. Reindex does not reset the chain or remove the wallet.

The wallet's **Resync** action (`-resync`) rebuilds the block index, chainstate
and EvoDB together. Without a saved finalized anchor it deletes the block files
and downloads the chain again. With a saved anchor it replays the local blocks
to verify finalized ancestry before syncing from peers. Keep the original block
files and `pqanchors` together. If finalized history is missing, restore the
matching block files from backup before reindexing. Never delete the anchor
store or operator journal to bypass a startup error.

Signing requires the existing journal and lock files. Missing or partial files
refuse signing. Journal growth limits stop new signing, not PoS. Preserve the
files outside chainstate and rotate the operator key when exclusive history is
lost. These rules protect against accidental reuse; they do not defend against
a privileged host administrator or cloned state on another host.
