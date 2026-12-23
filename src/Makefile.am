# Copyright (c) 2013-2016 The Bitcoin Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.

DIST_SUBDIRS = secp256k1 univalue chiabls

AM_LDFLAGS = $(PTHREAD_CFLAGS) $(LIBTOOL_LDFLAGS) $(HARDENED_LDFLAGS) $(GPROF_LDFLAGS) $(SANITIZER_LDFLAGS)
AM_CXXFLAGS = $(DEBUG_CXXFLAGS) $(HARDENED_CXXFLAGS) $(WARN_CXXFLAGS) $(NOWARN_CXXFLAGS) $(ERROR_CXXFLAGS) $(GPROF_CXXFLAGS) $(SANITIZER_CXXFLAGS)
AM_CPPFLAGS = $(DEBUG_CPPFLAGS) $(HARDENED_CPPFLAGS) $(SODIUM_CFLAGS)
AM_LIBTOOLFLAGS = --preserve-dup-deps
EXTRA_LIBRARIES =

if EMBEDDED_UNIVALUE
LIBUNIVALUE = univalue/libunivalue.la

$(LIBUNIVALUE): $(wildcard univalue/lib/*) $(wildcard univalue/include/*)
	$(AM_V_at)$(MAKE) $(AM_MAKEFLAGS) -C $(@D) $(@F)
else
LIBUNIVALUE = $(UNIVALUE_LIBS)
endif

BITCOIN_CONFIG_INCLUDES=-I$(builddir)/config
BITCOIN_INCLUDES=-I$(builddir) -I$(builddir)/obj $(BDB_CPPFLAGS) $(BOOST_CPPFLAGS) $(LEVELDB_CPPFLAGS)

BITCOIN_INCLUDES += -I$(srcdir)/rust/include
BITCOIN_INCLUDES += -I$(srcdir)/secp256k1/include
BITCOIN_INCLUDES += -I$(srcdir)/chiabls/src
BITCOIN_INCLUDES += -I$(srcdir)/chiabls/contrib/relic/include
BITCOIN_INCLUDES += -I$(builddir)/chiabls/contrib/relic/include
if ENABLE_PQ_SHIELDED_EXPERIMENT
BITCOIN_INCLUDES += -I$(top_srcdir)/contrib/pq-shielded-prototype/include
endif
BITCOIN_INCLUDES += $(UNIVALUE_CFLAGS)

LIBBITCOIN_SERVER=libbitcoin_server.a
LIBBITCOIN_COMMON=libbitcoin_common.a
LIBBITCOIN_CLI=libbitcoin_cli.a
LIBBITCOIN_UTIL=libbitcoin_util.a
LIBBITCOIN_CRYPTO=crypto/libbitcoin_crypto.a
LIBBITCOINQT=qt/libbitcoinqt.a
LIBSECP256K1=secp256k1/libsecp256k1.la
LIBSAPLING=libsapling.a
LIBCHIABLS=chiabls/libchiabls.la
if ENABLE_PQ_SHIELDED_EXPERIMENT
RUST_LIB_NAME=librustzcash_pqsh.a
else
RUST_LIB_NAME=librustzcash.a
endif
if HAVE_RUST_TARGET
LIBRUSTZCASH=$(top_builddir)/target/$(RUST_TARGET)/release/$(RUST_LIB_NAME)
else
LIBRUSTZCASH=$(top_builddir)/target/release/$(RUST_LIB_NAME)
endif

if ENABLE_ZMQ
LIBBITCOIN_ZMQ=libbitcoin_zmq.a
endif
if BUILD_BITCOIN_LIBS
LIBBITCOINCONSENSUS=libbitcoinconsensus.la
endif
if ENABLE_WALLET
LIBBITCOIN_WALLET=libbitcoin_wallet.a
endif

BLS_LIBS = $(LIBCHIABLS)

RELIC_CONF_H = $(builddir)/chiabls/contrib/relic/include/relic_conf.h
BUILT_SOURCES = $(RELIC_CONF_H)

RUST_ENV_VARS = RUSTC="$(RUSTC)" CARGO_TARGET_DIR="$(top_builddir)/target" TERM=dumb
RUST_BUILD_OPTS = --release
if ENABLE_PQ_SHIELDED_EXPERIMENT
RUST_MANIFEST = $(top_srcdir)/contrib/pq-shielded-prototype/node/Cargo.toml
RUST_BUILD_OPTS += --locked
else
RUST_MANIFEST = $(top_srcdir)/Cargo.toml
endif
if HAVE_RUST_TARGET
RUST_BUILD_OPTS += --target $(RUST_TARGET)
endif

if ENABLE_ONLINE_RUST
# Ensure that .cargo/config does not exist
CARGO_CONFIGURED = $(top_srcdir)/.cargo/.configured-for-online
$(CARGO_CONFIGURED):
	$(AM_V_at)mkdir -p $(top_srcdir)/.cargo
	$(AM_V_at)rm -f $(top_srcdir)/.cargo/.configured-for-offline $(top_srcdir)/.cargo/config
	$(AM_V_at)touch $@

else
# Enable dependency vendoring
RUST_BUILD_OPTS += --locked --offline

CARGO_CONFIGURED = $(top_srcdir)/.cargo/.configured-for-offline
$(CARGO_CONFIGURED): $(top_srcdir)/.cargo/config.offline
	$(AM_V_at)mkdir -p $(top_srcdir)/.cargo
	$(AM_V_at)rm -f $(top_srcdir)/.cargo/.configured-for-online
	$(AM_V_at)cp $< $(top_srcdir)/.cargo/config
	$(AM_V_at)echo "directory = \"$(RUST_VENDORED_SOURCES)\"" >> $(top_srcdir)/.cargo/config
	$(AM_V_at)touch $@
endif

# Cargo performs its own dependency discovery. Run it as the archive's
# recipe so make refreshes the archive timestamp before deciding to relink.
cargo-build: $(LIBRUSTZCASH)

# The daemon uses only the PQ ABI. The Qt and legacy test integration
# still needs the old compatibility archive.
LIBPQRUST = $(dir $(LIBRUSTZCASH))libpq_shielded_stark_benchmark.a
$(LIBPQRUST): $(CARGO_CONFIGURED) FORCE
	$(RUST_ENV_VARS) $(CARGO) build --lib $(RUST_BUILD_OPTS) --manifest-path $(top_srcdir)/contrib/pq-shielded-prototype/Cargo.toml

$(LIBRUSTZCASH): $(CARGO_CONFIGURED) FORCE
	$(RUST_ENV_VARS) $(CARGO) build $(RUST_BUILD_OPTS) --manifest-path $(RUST_MANIFEST)

$(LIBSECP256K1): $(wildcard secp256k1/src/*.h) $(wildcard secp256k1/src/*.c) $(wildcard secp256k1/include/*)
	$(AM_V_at)$(MAKE) $(AM_MAKEFLAGS) -C $(@D) $(@F)

$(LIBCHIABLS):
		$(AM_V_at)$(MAKE) $(AM_MAKEFLAGS) -C chiabls

$(RELIC_CONF_H):
		$(AM_V_at)$(MAKE) $(AM_MAKEFLAGS) -C chiabls
		$(AM_V_at)test -f $@

# Make is not made aware of per-object dependencies to avoid limiting building parallelization
# But to build the less dependent modules first, we manually select their order here:
EXTRA_LIBRARIES += \
  $(LIBBITCOIN_CRYPTO) \
  $(LIBBITCOIN_UTIL) \
  $(LIBBITCOIN_COMMON) \
  $(LIBBITCOIN_SERVER) \
  $(LIBBITCOIN_CLI) \
  $(LIBBITCOIN_WALLET) \
  $(LIBBITCOIN_ZMQ) \
  $(LIBSAPLING)

lib_LTLIBRARIES = $(LIBBITCOINCONSENSUS)

bin_PROGRAMS =
noinst_PROGRAMS =
TESTS =
BENCHMARKS =

if BUILD_BITCOIND
  bin_PROGRAMS += organiclifed
endif

if BUILD_BITCOIN_UTILS
  bin_PROGRAMS += organiclife-cli organiclife-tx
endif

LIBSAPLING_H = \
  sapling/sapling.h \
  bech32.h \
  sapling/key_io_sapling.h \
  sapling/sapling_core_write.h \
  sapling/sapling_util.h \
  sapling/prf.h \
  sapling/noteencryption.h \
  sapling/address.h \
  sapling/note.h \
  sapling/zip32.h \
  sapling/saplingscriptpubkeyman.h \
  sapling/incrementalmerkletree.h \
  sapling/sapling_transaction.h \
  sapling/transaction_builder.h \
  sapling/sapling_operation.h

.PHONY: FORCE cargo-build check-symbols check-security
# pivx core #
BITCOIN_CORE_H = \
  activemasternode.h \
  addrdb.h \
  addrman.h \
  attributes.h \
  arith_uint256.h \
  amount.h \
  base58.h \
  bip38.h \
  bloom.h \
  blocksignature.h \
  bls/bls_batchverifier.h \
  bls/bls_ies.h \
  bls/bls_worker.h \
  bls/bls_wrapper.h \
  bls/key_io.h \
  chain.h \
  chainparams.h \
  chainparamsbase.h \
  chainparamsseeds.h \
  checkpoints.h \
  checkqueue.h \
  clientversion.h \
  coincontrol.h \
  coins.h \
  cxxtimer.h \
  compat.h \
  compat/byteswap.h \
  compat/cpuid.h \
  compat/endian.h \
  compat/sanity.h \
  compressor.h \
  consensus/consensus.h \
  consensus/merkle.h \
  consensus/validation.h \
  consensus/tx_verify.h \
  consensus/legacy_commitment.h \
  consensus/params.h \
  consensus/upgrades.h \
  primitives/block.h \
  primitives/transaction.h \
  core_io.h \
  cuckoocache.h \
  crypter.h \
  ctpl_stl.h \
  cyclingvector.h \
  evo/deterministicmns.h \
  evo/evodb.h \
  evo/mnauth.h \
  evo/evonotificationinterface.h \
  evo/governancevoteindex.h \
  evo/pqmasternode.h \
  evo/pqmnauth.h \
  evo/governancevotetx.h \
  evo/providertx.h \
  evo/specialtx_validation.h \
  flatdb.h \
  llmq/quorums.h \
  llmq/quorums_blockprocessor.h \
  llmq/quorums_chainlocks.h \
  llmq/quorums_commitment.h \
  llmq/quorums_connections.h \
  llmq/quorums_debug.h \
  llmq/quorums_dkgsessionhandler.h \
  llmq/quorums_dkgsessionmgr.h \
  llmq/quorums_dkgsession.h \
  llmq/quorums_init.h \
  llmq/quorums_utils.h \
  llmq/quorums_signing.h \
  llmq/quorums_signing_shares.h \
  tiertwo/masternode_meta_manager.h \
  tiertwo/net_masternodes.h \
  addressbook.h \
  wallet/db.h \
  flatfile.h \
  fs.h \
  hash.h \
  httprpc.h \
  httpserver.h \
  indirectmap.h \
  init.h \
  tiertwo/init.h \
  interfaces/handler.h \
  interfaces/wallet.h \
  invalid.h \
  invalid_outpoints.json.h \
  legacy/stakemodifier.h \
  kernel.h \
  key.h \
  key_io.h \
  keystore.h \
  dbwrapper.h \
  limitedmap.h \
  logging.h \
  sapling/sapling_validation.h \
  budget/budgetdb.h \
  budget/budgetmanager.h \
  budget/budgetproposal.h \
  budget/budgetvote.h \
  budget/finalizedbudget.h \
  budget/finalizedbudgetvote.h \
  budget/budgetutil.h \
  budget/budgetmanager_bridge.h \
  budget/budgetvoteutil.h \
  mapport.h \
  memusage.h \
  masternode-payments.h \
  masternode-sync.h \
  masternodeconfig.h \
  merkleblock.h \
  messagesigner.h \
  blockassembler.h \
  miner.h \
  moneysupply.h \
  net.h \
  net_processing.h \
  netaddress.h \
  netbase.h \
  netmessagemaker.h \
  noui.h \
  policy/feerate.h \
  policy/fees.h \
  policy/policy.h \
  optional.h \
  operationresult.h \
  pow.h \
  prevector.h \
  protocol.h \
  pubkey.h \
  random.h \
  randomenv.h \
  reverse_iterate.h \
  rpc/client.h \
  rpc/protocol.h \
  rpc/register.h \
  rpc/server.h \
  saltedhasher.h \
  scheduler.h \
  script/descriptor.h \
  script/interpreter.h \
  script/keyorigin.h \
  script/script.h \
  script/sigcache.h \
  script/sign.h \
  script/standard.h \
  script/script_error.h \
  serialize.h \
  shutdown.h \
  span.h \
  spork.h \
  sporkdb.h \
  sporkid.h \
  stakeinput.h \
  script/ismine.h \
  streams.h \
  support/allocators/mt_pooled_secure.h \
  support/allocators/pooled_secure.h \
  support/allocators/secure.h \
  support/allocators/zeroafterfree.h \
  support/cleanse.h \
  support/events.h \
  support/lockedpool.h \
  sync.h \
  threadsafety.h \
  threadinterrupt.h \
  timedata.h \
  tinyformat.h \
  tiertwo/netfulfilledman.h \
  tiertwo/tiertwo_sync_state.h \
  torcontrol.h \
  txdb.h \
  txmempool.h \
  guiinterface.h \
  guiinterfaceutil.h \
  uint256.h \
  undo.h \
  unordered_lru_cache.h \
  util/asmap.h \
  util/blockstatecatcher.h \
  util/defaultconfig.h \
  util/system.h \
  util/macros.h \
  util/string.h \
  util/threadnames.h \
  util/validation.h \
  utilstrencodings.h \
  utilmoneystr.h \
  utiltime.h \
  util/vector.h \
  validation.h \
  validationinterface.h \
  version.h \
  wallet/hdchain.h \
  wallet/rpcwallet.h \
  wallet/scriptpubkeyman.h \
  destination_io.h \
  wallet/fees.h \
  wallet/init.h \
  wallet/wallet.h \
  wallet/walletdb.h \
  wallet/walletutil.h \
  warnings.h \
  zmq/zmqabstractnotifier.h \
  zmq/zmqconfig.h \
  zmq/zmqnotificationinterface.h \
  zmq/zmqpublishnotifier.h

obj/build.h: FORCE
	@$(MKDIR_P) $(builddir)/obj
	@$(top_srcdir)/share/genbuild.sh "$(abs_top_builddir)/src/obj/build.h" \
	  "$(abs_top_srcdir)"
libbitcoin_util_a-clientversion.$(OBJEXT): obj/build.h

# server: shared between organiclifed and organiclife-qt
libbitcoin_server_a_CPPFLAGS = $(AM_CPPFLAGS) $(BITCOIN_INCLUDES) $(MINIUPNPC_CPPFLAGS) $(NATPMP_CPPFLAGS) $(EVENT_CFLAGS) $(EVENT_PTHREADS_CFLAGS)
libbitcoin_server_a_CXXFLAGS = $(AM_CXXFLAGS) $(PIE_FLAGS)
libbitcoin_server_a_DEPENDENCIES = $(BLS_LIBS) $(RELIC_CONF_H)
pq_server_sources = \
  addrdb.cpp \
  addrman.cpp \
  bloom.cpp \
  blocksignature.cpp \
  kernel.cpp \
  legacy/stakemodifier.cpp \
  stakeinput.cpp \
  chain.cpp \
  checkpoints.cpp \
  consensus/tx_verify.cpp \
  flatfile.cpp \
  evo/evodb.cpp \
  evo/governancevoteindex.cpp \
  evo/pqmasternode.cpp \
  evo/pqmnauth.cpp \
  pqtransport.cpp \
  pqservice_runtime.cpp \
  evo/governancevotetx.cpp \
  evo/specialtx_validation.cpp \
  httprpc.cpp \
  httpserver.cpp \
  init.cpp \
  dbwrapper.cpp \
  merkleblock.cpp \
  blockassembler.cpp \
  mapport.cpp \
  miner.cpp \
  net.cpp \
  net_processing.cpp \
  noui.cpp \
  policy/fees.cpp \
  policy/policy.cpp \
  pow.cpp \
  rest.cpp \
  rpc/blockchain.cpp \
  rpc/mining.cpp \
  rpc/misc.cpp \
  rpc/net.cpp \
  rpc/pqgovernance.cpp \
  rpc/rawtransaction.cpp \
  rpc/server.cpp \
  script/sigcache.cpp \
  script/ismine.cpp \
  shutdown.cpp \
  timedata.cpp \
  torcontrol.cpp \
  txdb.cpp \
  txmempool.cpp \
  validation.cpp \
  validationinterface.cpp
libbitcoin_server_a_SOURCES = $(pq_server_sources) \
  bls/bls_ies.cpp \
  bls/bls_worker.cpp \
  bls/bls_wrapper.cpp \
  bls/key_io.cpp \
  evo/deterministicmns.cpp \
  evo/evonotificationinterface.cpp \
  pqtransport.h \
  evo/mnauth.cpp \
  evo/providertx.cpp \
  llmq/quorums.cpp \
  llmq/quorums_blockprocessor.cpp \
  llmq/quorums_chainlocks.cpp \
  llmq/quorums_commitment.cpp \
  llmq/quorums_connections.cpp \
  llmq/quorums_debug.cpp \
  llmq/quorums_dkgsessionhandler.cpp \
  llmq/quorums_dkgsessionmgr.cpp \
  llmq/quorums_dkgsession.cpp \
  llmq/quorums_init.cpp \
  llmq/quorums_utils.cpp \
  llmq/quorums_signing.cpp \
  llmq/quorums_signing_shares.cpp \
  tiertwo/masternode_meta_manager.cpp \
  tiertwo/net_masternodes.cpp \
  tiertwo/init.cpp \
  sapling/sapling_validation.cpp \
  sporkdb.cpp \
  sapling/sapling_txdb.cpp \
  $(BITCOIN_CORE_H) \
  $(LIBSAPLING_H)

if ENABLE_ZMQ
libbitcoin_zmq_a_CPPFLAGS = $(BITCOIN_INCLUDES) $(ZMQ_CFLAGS)
libbitcoin_zmq_a_CXXFLAGS = $(AM_CXXFLAGS) $(PIE_FLAGS)
libbitcoin_zmq_a_SOURCES = \
  zmq/zmqabstractnotifier.cpp \
  zmq/zmqnotificationinterface.cpp \
  zmq/zmqpublishnotifier.cpp
endif

# wallet: shared between organiclifed and organiclife-qt, but only linked
# when wallet enabled
libbitcoin_wallet_a_CPPFLAGS = $(AM_CPPFLAGS) $(BITCOIN_INCLUDES)
libbitcoin_wallet_a_CXXFLAGS = $(AM_CXXFLAGS) $(PIE_FLAGS)
pq_wallet_sources = \
  addressbook.cpp \
  crypter.cpp \
  wallet/db.cpp \
  wallet/fees.cpp \
  wallet/init.cpp \
  wallet/rpcwallet.cpp \
  wallet/hdchain.cpp \
  wallet/pqshieldedkey.cpp \
  wallet/pqprover.cpp \
  wallet/pqwallet.cpp \
  wallet/pqhd.cpp \
  wallet/pqhdrestore.cpp \
  wallet/scriptpubkeyman.cpp \
  destination_io.cpp \
  wallet/wallet.cpp \
  wallet/walletdb.cpp \
  wallet/walletutil.cpp
libbitcoin_wallet_a_SOURCES = $(pq_wallet_sources) \
  bip38.cpp \
  interfaces/wallet.cpp \
  wallet/rpcdump.cpp \
  wallet/pqkey.h \
  wallet/pqhd.h \
  wallet/pqhdwords.inc \
  wallet/pqshieldedkey.h \
  wallet/pqprover.h \
  $(BITCOIN_CORE_H) \
  $(LIBSAPLING_H)

# crypto primitives library
crypto_libbitcoin_crypto_a_CPPFLAGS = $(AM_CPPFLAGS) $(PIC_FLAGS)
crypto_libbitcoin_crypto_a_CFLAGS = $(AM_CFLAGS)
crypto_libbitcoin_crypto_a_CXXFLAGS = $(AM_CXXFLAGS) $(PIC_FLAGS)
crypto_libbitcoin_crypto_a_CCASFLAGS = $(AM_CCASFLAGS)
crypto_libbitcoin_crypto_a_SOURCES = \
  crypto/aes.cpp \
  crypto/aes.h \
  crypto/sha1.cpp \
  crypto/sha256.cpp \
  crypto/sha512.cpp \
  crypto/chacha20.h \
  crypto/chacha20.cpp \
  crypto/hmac_sha256.cpp \
  crypto/rfc6979_hmac_sha256.cpp \
  crypto/hmac_sha512.cpp \
  crypto/scrypt.cpp \
  crypto/ripemd160.cpp \
  crypto/aes_helper.c \
  crypto/blake.c \
  crypto/bmw.c \
  crypto/groestl.c \
  crypto/jh.c \
  crypto/keccak.c \
  crypto/skein.c \
  crypto/common.h \
  crypto/sha256.h \
  crypto/sha3.h \
  crypto/sha3.cpp \
  crypto/pqverifycache.h \
  crypto/mldsa44.h \
  crypto/mldsa44.cpp \
  crypto/mldsa44_config.h \
  crypto/mldsa44_native.c \
  crypto/sha512.h \
  crypto/siphash.cpp \
  crypto/siphash.h \
  crypto/hmac_sha256.h \
  crypto/rfc6979_hmac_sha256.h \
  crypto/hmac_sha512.h \
  crypto/scrypt.h \
  crypto/sha1.h \
  crypto/ripemd160.h \
  crypto/sph_blake.h \
  crypto/sph_bmw.h \
  crypto/sph_groestl.h \
  crypto/sph_jh.h \
  crypto/sph_keccak.h \
  crypto/sph_skein.h \
  crypto/sph_types.h

if ENABLE_MLDSA_SIMD
# Keep target ISA and config flags scoped to the crypto archive. Global
# CPPFLAGS/CFLAGS would also be passed to WINDRES when building Windows resources.
crypto_libbitcoin_crypto_a_CPPFLAGS += $(MLDSA_SIMD_CPPFLAGS)
crypto_libbitcoin_crypto_a_CFLAGS += $(MLDSA_SIMD_FLAGS)
crypto_libbitcoin_crypto_a_CXXFLAGS += $(MLDSA_SIMD_FLAGS)
crypto_libbitcoin_crypto_a_CCASFLAGS += $(MLDSA_SIMD_FLAGS)
crypto_libbitcoin_crypto_a_SOURCES += crypto/mldsa44_native_asm.S
endif

# common: shared between organiclifed, and organiclife-qt and non-server tools
libbitcoin_common_a_CPPFLAGS = $(AM_CPPFLAGS) $(BITCOIN_INCLUDES)
libbitcoin_common_a_CXXFLAGS = $(AM_CXXFLAGS) $(PIE_FLAGS)
pq_common_sources = \
  base58.cpp \
  budget/budgetmanager.cpp \
  budget/budgetproposal.cpp \
  budget/budgetutil.cpp \
  chainparams.cpp \
  consensus/params.cpp \
  consensus/upgrades.cpp \
  coins.cpp \
  compressor.cpp \
  consensus/merkle.cpp \
  key_io.cpp \
  pqaddress.cpp \
  pqtransaction.cpp \
  pqquorum.cpp \
  pqjournal.cpp \
  pqjournal_io.cpp \
  pqservice.cpp \
  pqanchors.cpp \
  pqfinality.cpp \
  primitives/block.cpp \
  primitives/transaction.cpp \
  core_read.cpp \
  core_write.cpp \
  hash.cpp \
  invalid.cpp \
  keystore.cpp \
  netaddress.cpp \
  netbase.cpp \
  policy/feerate.cpp \
  protocol.cpp \
  saltedhasher.cpp \
  scheduler.cpp \
  script/interpreter.cpp \
  script/script.cpp \
  script/standard.cpp \
  tiertwo/tiertwo_sync_state.cpp \
  warnings.cpp \
  script/script_error.cpp
libbitcoin_common_a_SOURCES = $(pq_common_sources) \
  spork.cpp \
  activemasternode.cpp \
  bip38.cpp \
  budget/budgetdb.cpp \
  budget/budgetvote.cpp \
  budget/finalizedbudget.cpp \
  budget/finalizedbudgetvote.cpp \
  pqaddress.h \
  pqtransaction.h \
  pqquorum.h \
  pqjournal.h \
  pqjournal_io.h \
  pqanchors.h \
  pqservice.h \
  pqfinality.h \
  key.cpp \
  masternode-payments.cpp \
  masternode-sync.cpp \
  masternodeconfig.cpp \
  messagesigner.cpp \
  pubkey.cpp \
  script/descriptor.cpp \
  script/sign.cpp \
  tiertwo_networksync.cpp \
  tiertwo/netfulfilledman.cpp \
  sporkdb.cpp \
  $(BITCOIN_CORE_H) \
  $(LIBSAPLING_H)

# util: shared between all executables.
if ENABLE_PQ_SHIELDED_EXPERIMENT
libbitcoin_common_a_SOURCES += pqshielded.h pqshielded.cpp
libbitcoin_common_a_SOURCES += pqshieldedstate.h pqshieldedstate.cpp
endif

# This library *must* be included to make sure that the glibc
# backward-compatibility objects and their sanity checks are linked.
libbitcoin_util_a_CPPFLAGS = $(AM_CPPFLAGS) $(BITCOIN_INCLUDES)
libbitcoin_util_a_CXXFLAGS = $(AM_CXXFLAGS) $(PIE_FLAGS)
libbitcoin_util_a_SOURCES = \
  arith_uint256.cpp \
  chainparamsbase.cpp \
  clientversion.cpp \
  compat/glibc_sanity.cpp \
  compat/glibcxx_sanity.cpp \
  compat/strnlen.cpp \
  fs.cpp \
  wallet/pqkey.cpp \
  wallet/pqcredentials_win.cpp \
  wallet/pqcredentials_win.h \
  interfaces/handler.cpp \
  logging.cpp \
  random.cpp \
  randomenv.cpp \
  rpc/protocol.cpp \
  support/cleanse.cpp \
  support/lockedpool.cpp \
  sync.cpp \
  threadinterrupt.cpp \
  util/asmap.cpp \
  uint256.cpp \
  util/system.cpp \
  utilmoneystr.cpp \
  util/threadnames.cpp \
  utilstrencodings.cpp \
  util/string.cpp \
  util/validation.cpp \
  utiltime.cpp \
  $(BITCOIN_CORE_H) \
  $(LIBSAPLING_H)

if GLIBC_BACK_COMPAT
libbitcoin_util_a_SOURCES += compat/glibc_compat.cpp
AM_LDFLAGS += $(COMPAT_LDFLAGS)
endif

# sapling protocol primitives #
libsapling_a_CPPFLAGS = $(AM_CPPFLAGS) $(PIC_FLAGS) $(BITCOIN_INCLUDES)
libsapling_a_CXXFLAGS = $(AM_CXXFLAGS) $(PIE_FLAGS)
libsapling_a_SOURCES = \
  bech32.cpp \
  sapling/sapling_util.cpp \
  sapling/key_io_sapling.cpp \
  sapling/sapling_core_write.cpp \
  sapling/prf.cpp \
  sapling/noteencryption.cpp \
  sapling/address.cpp \
  sapling/note.cpp \
  sapling/zip32.cpp \
  sapling/crypter_sapling.cpp \
  sapling/saplingscriptpubkeyman.cpp \
  sapling/incrementalmerkletree.cpp \
  sapling/transaction_builder.cpp \
  sapling/sapling_operation.cpp

if GLIBC_BACK_COMPAT
libsapling_a_SOURCES += compat/glibc_compat.cpp
AM_LDFLAGS += $(COMPAT_LDFLAGS)
endif

# cli: shared between organiclife-cli and organiclife-qt
libbitcoin_cli_a_CPPFLAGS = $(AM_CPPFLAGS) $(BITCOIN_INCLUDES)
libbitcoin_cli_a_CXXFLAGS = $(AM_CXXFLAGS) $(PIE_FLAGS)
libbitcoin_cli_a_SOURCES = \
  rpc/client.cpp \
  $(BITCOIN_CORE_H) \
  $(LIBSAPLING_H)

nodist_libbitcoin_util_a_SOURCES = $(srcdir)/obj/build.h
#

# organiclifed binary #
# Compile the daemon separately so that legacy implementations retained by
# GUI and compatibility tests cannot be pulled in through their archives.
organiclifed_SOURCES = organiclifed.cpp $(pq_server_sources) $(pq_common_sources) \
  pqshielded.cpp pqshieldedstate.cpp bech32.cpp masternode-payments.cpp budget/budgetvote.cpp budget/finalizedbudgetvote.cpp
if ENABLE_WALLET
organiclifed_SOURCES += $(pq_wallet_sources)
endif
organiclifed_CPPFLAGS = $(libbitcoin_server_a_CPPFLAGS) -DOLC_PQ_DAEMON
organiclifed_CXXFLAGS = $(AM_CXXFLAGS) $(PIE_FLAGS) -ffunction-sections -fdata-sections
organiclifed_LDFLAGS = $(RELDFLAGS) $(AM_LDFLAGS) $(LIBTOOL_APP_LDFLAGS)

if TARGET_DARWIN
organiclifed_LDFLAGS += -Wl,-dead_strip
else
organiclifed_LDFLAGS += -Wl,--gc-sections
endif

if TARGET_WINDOWS
# MinGW resolves references in unused COFF sections before garbage collection.
# Drop unreachable legacy paths in the compiler, before the PE link. One LTO
# partition avoids a GCC 9 partitioner crash. Throw Boost exceptions directly
# to avoid duplicate destructor thunks for its diagnostic wrappers.
organiclifed_CPPFLAGS += -DBOOST_EXCEPTION_DISABLE
organiclifed_CXXFLAGS += -flto -fno-fat-lto-objects
organiclifed_LDFLAGS += -flto -flto-partition=none
organiclifed_SOURCES += organiclifed-res.rc
endif
organiclifed_LDADD = \
  $(LIBUNIVALUE) \
  $(LIBBITCOIN_UTIL) \
  $(LIBBITCOIN_ZMQ) \
  $(LIBBITCOIN_CRYPTO) \
  $(LIBLEVELDB) \
  $(LIBLEVELDB_SSE42) \
  $(LIBMEMENV) \
  $(LIBPQRUST) \
  $(LIBZCASH_LIBS)

organiclifed_LDADD += $(BOOST_LIBS) $(MINIUPNPC_LIBS) $(NATPMP_LIBS) $(EVENT_PTHREADS_LIBS) $(EVENT_LIBS) $(ZMQ_LIBS)
if ENABLE_WALLET
organiclifed_LDADD += $(BDB_LIBS)
endif

# organiclife-cli binary #
organiclife_cli_SOURCES = organiclife-cli.cpp
organiclife_cli_CPPFLAGS = $(AM_CPPFLAGS) $(BITCOIN_INCLUDES) $(EVENT_CFLAGS)
organiclife_cli_CXXFLAGS = $(AM_CXXFLAGS) $(PIE_FLAGS)
organiclife_cli_LDFLAGS = $(RELDFLAGS) $(AM_LDFLAGS) $(LIBTOOL_APP_LDFLAGS)

if TARGET_WINDOWS
organiclife_cli_SOURCES += organiclife-cli-res.rc
endif

organiclife_cli_LDADD = \
  $(LIBBITCOIN_CLI) \
  $(LIBUNIVALUE) \
  $(LIBBITCOIN_UTIL) \
  $(LIBBITCOIN_CRYPTO) \
  $(BOOST_LIBS) $(EVENT_LIBS) $(SODIUM_LIBS)
#

# organiclife-tx binary #
organiclife_tx_SOURCES = organiclife-tx.cpp
organiclife_tx_CPPFLAGS = $(AM_CPPFLAGS) $(BITCOIN_INCLUDES)
organiclife_tx_CXXFLAGS = $(AM_CXXFLAGS) $(PIE_FLAGS)
organiclife_tx_LDFLAGS = $(RELDFLAGS) $(AM_LDFLAGS) $(LIBTOOL_APP_LDFLAGS)

if TARGET_WINDOWS
organiclife_tx_SOURCES += organiclife-tx-res.rc
endif

organiclife_tx_LDADD = \
  $(LIBUNIVALUE) \
  $(LIBBITCOIN_COMMON) \
  $(LIBBITCOIN_UTIL) \
  $(LIBBITCOIN_CRYPTO) \
  $(LIBSECP256K1) \
  $(LIBSAPLING) \
  $(LIBRUSTZCASH) \
  $(LIBZCASH_LIBS)

organiclife_tx_LDADD += $(BOOST_LIBS) $(BLS_LIBS)
#

# bitcoinconsensus library #
if BUILD_BITCOIN_LIBS
include_HEADERS = script/bitcoinconsensus.h
libbitcoinconsensus_la_SOURCES = \
  arith_uint256.cpp \
  primitives/transaction.cpp \
  crypto/hmac_sha512.cpp \
  crypto/scrypt.cpp \
  crypto/sha1.cpp \
  crypto/sha256.cpp \
  crypto/sha512.cpp \
  crypto/ripemd160.cpp \
  hash.cpp \
  pubkey.cpp \
  script/script.cpp \
  script/interpreter.cpp \
  script/bitcoinconsensus.cpp \
  uint256.cpp \
  utilstrencodings.cpp

if GLIBC_BACK_COMPAT
  libbitcoinconsensus_la_SOURCES += compat/glibc_compat.cpp
endif

libbitcoinconsensus_la_LDFLAGS = $(AM_LDFLAGS) -no-undefined $(RELDFLAGS)
libbitcoinconsensus_la_LIBADD = $(LIBSECP256K1) $(BLS_LIBS)
libbitcoinconsensus_la_CPPFLAGS = $(AM_CPPFLAGS) -I$(builddir)/obj -I$(srcdir)/secp256k1/include -DBUILD_BITCOIN_INTERNAL
libbitcoinconsensus_la_CXXFLAGS = $(AM_CXXFLAGS) $(PIE_FLAGS)

endif
#

CLEANFILES = $(EXTRA_LIBRARIES)

CLEANFILES += *.gcda *.gcno
CLEANFILES += budget/*.gcda budget/*.gcno
CLEANFILES += bls/*.gcda bls/*.gcno
CLEANFILES += compat/*.gcda compat/*.gcno
CLEANFILES += consensus/*.gcda consensus/*.gcno
CLEANFILES += crc32c/src/*.gcda crc32c/src/*.gcno
CLEANFILES += crypto/*.gcda crypto/*.gcno
CLEANFILES += evo/*.gcda evo/*.gcno
CLEANFILES += interfaces/*.gcda interfaces/*.gcno
CLEANFILES += legacy/*.gcda legacy/*.gcno
CLEANFILES += llmq/*.gcda llmq/*.gcno
CLEANFILES += policy/*.gcda policy/*.gcno
CLEANFILES += primitives/*.gcda primitives/*.gcno
CLEANFILES += rpc/*.gcda rpc/*.gcno
CLEANFILES += sapling/*.gcda sapling/*.gcno
CLEANFILES += script/*.gcda script/*.gcno
CLEANFILES += support/*.gcda support/*.gcno
CLEANFILES += tiertwo/*.gcda tiertwo/*.gcno
CLEANFILES += univalue/*.gcda univalue/*.gcno
CLEANFILES += util/*.gcda util/*.gcno
CLEANFILES += wallet/*.gcda wallet/*.gcno
CLEANFILES += wallet/test/*.gcda wallet/test/*.gcno
CLEANFILES += zmq/*.gcda zmq/*.gcno
CLEANFILES += obj/build.h

CTAES_DIST =  crypto/ctaes/bench.c
CTAES_DIST += crypto/ctaes/ctaes.c
CTAES_DIST += crypto/ctaes/ctaes.h
CTAES_DIST += crypto/ctaes/README.md
CTAES_DIST += crypto/ctaes/test.c

IMMER_DIST = immer

EXTRA_DIST = $(CTAES_DIST) rust
EXTRA_DIST += $(IMMER_DIST)
EXTRA_DIST += crypto/mldsa-native/mldsa_native_asm.S crypto/mldsa-native/src/native
EXTRA_DIST += \
  crypto/mldsa-native/LICENSE \
  crypto/mldsa-native/PROVENANCE.md \
  crypto/mldsa-native/mldsa_native.c \
  crypto/mldsa-native/mldsa_native.h \
  crypto/mldsa-native/src/capability.h \
  crypto/mldsa-native/src/cbmc.h \
  crypto/mldsa-native/src/common.h \
  crypto/mldsa-native/src/context.h \
  crypto/mldsa-native/src/ct.c \
  crypto/mldsa-native/src/ct.h \
  crypto/mldsa-native/src/debug.c \
  crypto/mldsa-native/src/debug.h \
  crypto/mldsa-native/src/fips202/fips202.c \
  crypto/mldsa-native/src/fips202/fips202.h \
  crypto/mldsa-native/src/fips202/fips202x4.c \
  crypto/mldsa-native/src/fips202/fips202x4.h \
  crypto/mldsa-native/src/fips202/keccakf1600.c \
  crypto/mldsa-native/src/fips202/keccakf1600.h \
  crypto/mldsa-native/src/packing.c \
  crypto/mldsa-native/src/packing.h \
  crypto/mldsa-native/src/params.h \
  crypto/mldsa-native/src/poly.c \
  crypto/mldsa-native/src/poly.h \
  crypto/mldsa-native/src/poly_kl.c \
  crypto/mldsa-native/src/poly_kl.h \
  crypto/mldsa-native/src/polyvec.c \
  crypto/mldsa-native/src/polyvec.h \
  crypto/mldsa-native/src/polyvec_lazy.c \
  crypto/mldsa-native/src/polyvec_lazy.h \
  crypto/mldsa-native/src/randombytes.h \
  crypto/mldsa-native/src/reduce.h \
  crypto/mldsa-native/src/rounding.h \
  crypto/mldsa-native/src/sign.c \
  crypto/mldsa-native/src/sign.h \
  crypto/mldsa-native/src/symmetric.h \
  crypto/mldsa-native/src/sys.h \
  crypto/mldsa-native/src/zetas.inc \
  test/data/mldsa44_vectors.h \
  test/mldsa/CMakeLists.txt


config/pivx-config.h: config/stamp-h1
	@$(MAKE) -C $(top_builddir) $(subdir)/$(@)
config/stamp-h1: $(top_srcdir)/$(subdir)/config/pivx-config.h.in $(top_builddir)/config.status
	$(AM_V_at)$(MAKE) -C $(top_builddir) $(subdir)/$(@)
$(top_srcdir)/$(subdir)/config/pivx-config.h.in:  $(am__configure_deps)
	$(AM_V_at)$(MAKE) -C $(top_srcdir) $(subdir)/config/pivx-config.h.in

clean-local:
	-$(MAKE) -C secp256k1 clean
	-$(MAKE) -C univalue clean
	-$(MAKE) -C chiabls clean
	-rm -f leveldb/*/*.gcda leveldb/*/*.gcno leveldb/helpers/memenv/*.gcda leveldb/helpers/memenv/*.gcno
	-rm -f config.h
	-rm -rf test/__pycache__
	-rm -rf ../target

.rc.o:
	@test -f $(WINDRES)
	## FIXME: How to get the appropriate modulename_CPPFLAGS in here?
	$(AM_V_GEN) $(WINDRES) $(DEFS) $(DEFAULT_INCLUDES) $(INCLUDES) $(CPPFLAGS) -DWINDRES_PREPROC -i $< -o $@

check-symbols: $(bin_PROGRAMS)
if TARGET_DARWIN
	@echo "Checking macOS dynamic libraries..."
	$(AM_V_at) OTOOL=$(OTOOL) $(PYTHON) $(top_srcdir)/contrib/devtools/symbol-check.py $(bin_PROGRAMS)
endif

if TARGET_WINDOWS
	@echo "Checking Windows dynamic libraries..."
	$(AM_V_at) OBJDUMP=$(OBJDUMP) $(PYTHON) $(top_srcdir)/contrib/devtools/symbol-check.py $(bin_PROGRAMS)
endif

if GLIBC_BACK_COMPAT
	@echo "Checking glibc back compat..."
	$(AM_V_at) CPPFILT=$(CPPFILT) $(PYTHON) $(top_srcdir)/contrib/devtools/symbol-check.py $(bin_PROGRAMS)
endif

check-security: $(bin_PROGRAMS)
if HARDEN
	@echo "Checking binary security..."
	$(AM_V_at) OBJDUMP=$(OBJDUMP) OTOOL=$(OTOOL) $(PYTHON) $(top_srcdir)/contrib/devtools/security-check.py $(bin_PROGRAMS)
endif

if EMBEDDED_LEVELDB
include Makefile.crc32c.include
include Makefile.leveldb.include
endif

if ENABLE_TESTS
include Makefile.test.include
endif

if ENABLE_BENCH
include Makefile.bench.include
endif

if ENABLE_QT
include Makefile.qt.include
endif

if ENABLE_QT_TESTS
include Makefile.qttest.include
endif
