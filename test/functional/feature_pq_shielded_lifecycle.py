#!/usr/bin/env python3
# Copyright (c) 2026 The OrganicLife Coin developers
# Distributed under the MIT software license, see the accompanying file COPYING.
"""Unaudited public-witness payments on disposable regtest nodes only."""
from decimal import Decimal
from pathlib import Path
import struct
import subprocess

from test_framework.messages import ser_string
from test_framework.test_framework import PivxTestFramework
from test_framework.test_node import ErrorMatch
from test_framework.util import assert_equal, assert_raises_rpc_error


class ShieldedLifecycleTest(PivxTestFramework):
    def set_test_params(self):
        self.setup_clean_chain = True
        self.num_nodes = 2
        # Tiny public fixtures deliberately use base-unit fees/outputs, not live policy.
        self.extra_args = [["-dnsseed=0", "-discover=0", "-staking=0",
                            "-createwalletbackups=0", "-minrelaytxfee=0", "-dustrelayfee=0.00000001", "-persistmempool=0",
                            "-nuparams=pq_masternodes:1"] for _ in range(2)]

    def add_options(self, parser):
        parser.add_option("--fixture-prover", help="Built standalone public-fixture prover")

    @staticmethod
    def transaction(statement, proof, inputs=(), outputs=(), locktime=0):
        auth_size = 1312 + 2420  # ML-DSA-44; public zero slots filled inside the wallet.
        carrier = (b"\x01\x09" + bytes([len(inputs)]) + bytes(auth_size * len(inputs)) +
                   ser_string(statement) + ser_string(proof))
        vin = bytes([len(inputs)]) + b"".join(
            bytes.fromhex(txid)[::-1] + struct.pack("<I", index) + b"\x00" +
            struct.pack("<I", 0xffffffff) for txid, index in inputs)
        vout = bytes([len(outputs)]) + b"".join(
            struct.pack("<q", value) + ser_string(script) for value, script in outputs)
        return (struct.pack("<hh", 3, 8) + vin + vout + struct.pack("<I", locktime) +
                b"\x00\x01" + ser_string(carrier)).hex()

    def fixture(self, action, inputs=(), outputs=(), locktime=0):
        node = self.nodes[0]
        root = Path(self.options.tmpdir)
        name = f"{action}-{locktime}"
        statement_file = root / (name + ".statement")
        bound_file = root / (name + ".bound")
        proof_file = root / (name + ".proof")
        subprocess.run([str(self.prover), "export-lifecycle-statement", action,
                        str(statement_file)], check=True)
        bound = node.bindshieldedexperiment(self.transaction(
            statement_file.read_bytes(), b"\x01", inputs, outputs, locktime))
        statement = bytes.fromhex(bound["statement"])
        bound_file.write_bytes(statement)
        subprocess.run([str(self.prover), "prove-bound-fixture", str(bound_file),
                        str(proof_file)], check=True)
        raw = self.transaction(statement, proof_file.read_bytes(), inputs, outputs, locktime)
        return node.signshieldedexperiment(raw)

    def pool(self, raw, balance, count):
        for node in self.nodes:
            result = node.verifyshieldedexperiment(raw)
            assert_equal(result["pool_balance_base_units"], balance)
            assert_equal(result["pool_occupied"], count)

    def run_test(self):
        miner, peer = self.nodes
        self.prover = Path(self.options.fixture_prover).resolve(strict=True)
        address = miner.getnewpqaddress()["address"]
        hashes = miner.generatetoaddress(198, address)
        self.sync_all()
        coinbase_id = miner.getblock(hashes[0])["tx"][0]
        coinbase = miner.getrawtransaction(coinbase_id, True, hashes[0])["vout"][0]
        script = bytes.fromhex(coinbase["scriptPubKey"]["hex"])
        value = int(coinbase["value"] * Decimal(100000000))
        deposit = self.fixture("deposit", [(coinbase_id, 0)], [(value - 101, script)])
        assert_raises_rpc_error(-4, "Wallet does not hold the matching PQ funding key", peer.signshieldedexperiment, deposit)
        assert_raises_rpc_error(-26, "bad-shielded-experiment-not-active", miner.sendrawtransaction, deposit, True)
        miner.generatetoaddress(1, address)
        self.sync_all()
        assert_equal(miner.getblockcount(), 199)
        # Empty activation is initialized, persisted, reindexed and reversible too.
        empty_activation = miner.generatetoaddress(1, address)[0]
        self.sync_all()
        assert_equal(len(miner.getblock(empty_activation)["tx"]), 1)
        self.pool(deposit, 0, 0)
        self.restart_node(0, self.extra_args[0] + ["-reindex"])
        assert_equal(miner.getbestblockhash(), empty_activation)
        self.pool(deposit, 0, 0)
        for node in self.nodes:
            node.invalidateblock(empty_activation)
        self.connect_nodes(0, 1)
        self.sync_all()
        deposit_id = miner.sendrawtransaction(deposit, True)
        self.sync_mempools()
        deposit_block = miner.generatetoaddress(1, address)[0]
        self.sync_all()
        assert_equal(miner.getblockcount(), 200)
        assert deposit_id in miner.getblock(deposit_block)["tx"]
        self.pool(deposit, 100, 1)
        assert_equal(miner.gettxout(coinbase_id, 0), None)
        # Fee is credited once to the miner, not once again through pool accounting.
        reward_id = miner.getblock(deposit_block)["tx"][0]
        reward = miner.getrawtransaction(reward_id, True, deposit_block)
        assert_equal(sum(v["value"] for v in reward["vout"]), Decimal("250.00000001"))

        transfer = self.fixture("transfer")
        transfer_id = miner.sendrawtransaction(transfer, True)
        self.sync_mempools()
        conflict = self.fixture("transfer", locktime=1)
        assert_raises_rpc_error(-26, "shielded-experiment-mempool-full", miner.sendrawtransaction, conflict, True)
        transfer_block = miner.generatetoaddress(1, address)[0]
        self.sync_all()
        assert transfer_id in peer.getblock(transfer_block)["tx"]
        self.pool(transfer, 99, 3)
        assert_raises_rpc_error(-26, "bad-shielded-spent-nullifier", miner.sendrawtransaction, conflict, True)

        withdrawal = self.fixture("withdraw", outputs=[(89, script)])
        withdrawal_id = miner.sendrawtransaction(withdrawal, True)
        self.sync_mempools()
        withdrawal_block = miner.generatetoaddress(1, address)[0]
        self.sync_all()
        self.pool(withdrawal, 9, 3)
        assert_equal(miner.gettxout(withdrawal_id, 0)["value"], Decimal("0.00000089"))
        assert_equal(miner.getrawmempool(), [])

        # Both copies reconnect a removed block with the same pool/UTXO result.
        for node in self.nodes:
            node.invalidateblock(withdrawal_block)
        self.sync_all()
        self.pool(withdrawal, 99, 3)
        assert_equal(miner.gettxout(withdrawal_id, 0, False), None)
        for node in self.nodes:
            node.reconsiderblock(withdrawal_block)
        self.sync_all()
        self.pool(withdrawal, 9, 3)
        # Disconnect note-tree writes as well as nullifiers and monetary state.
        for node in self.nodes:
            node.invalidateblock(transfer_block)
        self.sync_all()
        self.pool(transfer, 100, 1)
        for node in self.nodes:
            assert_equal(node.verifyshieldedexperiment(transfer)["pool_requirements_valid"], True)
            node.reconsiderblock(transfer_block)
        self.sync_all()
        self.pool(withdrawal, 9, 3)
        for index in range(2):
            self.restart_node(index, self.extra_args[index])
        self.pool(withdrawal, 9, 3)
        # Rebuild rather than trust the cached pool; block files/proofs are the source.
        self.restart_node(0, self.extra_args[0] + ["-reindex"])
        self.pool(withdrawal, 9, 3)
        assert_equal(miner.getbestblockhash(), withdrawal_block)
        assert miner.verifychain(4)
        # Crash an existing partial coin-DB write before the pool's final batch.
        peer.invalidateblock(withdrawal_block)
        self.restart_node(1, self.extra_args[1] + ["-dbcrashratio=1", "-dbbatchsize=1"])
        peer.reconsiderblock(withdrawal_block)
        with peer.assert_debug_log(["Simulating a crash. Goodbye."]):
            self.stop_node(1)
        peer.assert_start_raises_init_error(self.extra_args[1],
            "Inconsistent block databases.*-reindex", ErrorMatch.PARTIAL_REGEX)
        self.start_node(1, self.extra_args[1] + ["-reindex"])
        self.pool(withdrawal, 9, 3)
        assert_equal(peer.getbestblockhash(), withdrawal_block)
        assert peer.verifychain(4)


if __name__ == "__main__":
    ShieldedLifecycleTest().main()
