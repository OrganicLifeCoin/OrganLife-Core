#!/usr/bin/env python3
# Copyright (c) 2026 The OrganicLife Coin developers
# Distributed under the MIT software license, see the accompanying file COPYING.
"""Read-only proof/funding/pool checks; no admission or live network use."""
from pathlib import Path
import struct
import subprocess

from test_framework.messages import ser_string
from test_framework.test_framework import PivxTestFramework
from test_framework.util import assert_equal, assert_raises_rpc_error


class ShieldedExperimentTest(PivxTestFramework):
    def set_test_params(self):
        self.setup_clean_chain = True
        self.bind_to_localhost_only = False  # Listening is disabled instead.
        self.num_nodes = 1
        self.extra_args = [["-connect=0", "-listen=0", "-dnsseed=0", "-discover=0",
                            "-staking=0", "-disablewallet=1"]]

    def add_options(self, parser):
        parser.add_option("--fixture-prover", help="Built standalone public-fixture prover")

    @staticmethod
    def transaction(statement, proof, locktime=0):
        carrier = b"\x01\x09\x00" + ser_string(statement) + ser_string(proof)
        # No transparent inputs/outputs, no Sapling data, present extraPayload.
        return (struct.pack("<hh", 3, 8) + b"\x00\x00" + struct.pack("<I", locktime) +
                b"\x00\x01" + ser_string(carrier)).hex()

    def run_test(self):
        node = self.nodes[0]
        assert_equal(node.getblockcount(), 0)
        assert_equal(node.getconnectioncount(), 0)
        assert_raises_rpc_error(-22, "TX decode failed", node.verifyshieldedexperiment, "00")
        prover = Path(self.options.fixture_prover).resolve(strict=True)
        fixture = Path(self.options.tmpdir) / "public.statement"
        bound_file = Path(self.options.tmpdir) / "bound.statement"
        proof_file = Path(self.options.tmpdir) / "bound.proof"
        subprocess.run([str(prover), "export-payment-statement", str(fixture)], check=True)
        original = fixture.read_bytes()
        assert_equal(original[44:47], b"\x01\x02\x02")
        # Independent encoding of the C++ binding, using only public fake data.
        base = (bytes.fromhex(node.getblockhash(0))[::-1] + struct.pack("<hhBBB", 3, 8, 1, 9, 1) +
                b"\x00\x00" + struct.pack("<I", 0))
        effects = struct.pack("<I", len(base)) + base + struct.pack("<I", 2) + bytes(2 * 1204)
        prefix_size = 115 + 4 * 40
        statement = original[:prefix_size] + struct.pack("<I", len(effects)) + effects
        bound_file.write_bytes(statement)
        subprocess.run([str(prover), "prove-bound-fixture", str(bound_file), str(proof_file)], check=True)
        proof = proof_file.read_bytes()
        raw = self.transaction(statement, proof)
        result = node.verifyshieldedexperiment(raw)
        assert_equal(result["relation_and_funding_valid"], True)
        assert_equal(result["pool_state_checked"], True)
        # A real valid transfer proof cannot spend a fresh, empty chain's pool.
        assert_equal(result["pool_requirements_valid"], False)
        assert_equal(result["pool_reason"], "bad-shielded-anchor")
        assert_equal(result["funding_maturity_valid"], True)
        assert_equal(result["snapshot_tip"], node.getbestblockhash())
        assert_equal(result["accepted"], False)
        assert_equal(result["value_balance_base_units"], 1)
        assert_equal(result["fee_base_units"], 1)
        assert_equal(node.getrawmempool(), [])
        result = node.verifyshieldedexperiment(self.transaction(statement, proof, locktime=1))
        assert_equal(result["relation_and_funding_valid"], False)
        assert_equal(result["reason"], "bad-shielded-experiment-effects")
        tampered = bytearray(statement)
        tampered[-1] ^= 1
        result = node.verifyshieldedexperiment(self.transaction(tampered, proof))
        assert_equal(result["relation_and_funding_valid"], False)
        assert_equal(result["reason"], "bad-shielded-experiment-proof")
        assert_equal(result["pool_requirements_valid"], False)
        altered_fee = bytearray(statement)
        altered_fee[107] = 2
        result = node.verifyshieldedexperiment(self.transaction(altered_fee, proof))
        assert_equal(result["relation_and_funding_valid"], False)
        assert_equal(result["reason"], "bad-shielded-experiment-proof")
        missing_input = (b"\x01" + bytes.fromhex("ff" * 32) + struct.pack("<I", 0) +
                         b"\x00" + struct.pack("<I", 7))
        carrier = b"\x01\x09\x00" + ser_string(statement) + ser_string(proof)
        missing_raw = (struct.pack("<hh", 3, 8) + missing_input + b"\x00" +
                       struct.pack("<I", 0) + b"\x00\x01" + ser_string(carrier)).hex()
        result = node.verifyshieldedexperiment(missing_raw)
        assert_equal(result["relation_and_funding_valid"], False)
        assert_equal(result["reason"], "missing-funding-input")
        malformed = bytearray(statement)
        malformed[279 + 4 + len(base)] = 1
        result = node.verifyshieldedexperiment(self.transaction(malformed, proof))
        assert_equal(result["relation_and_funding_valid"], False)
        assert_equal(result["reason"], "bad-shielded-experiment-statement")
        result = node.verifyshieldedexperiment(self.transaction(statement, proof[:-8]))
        assert_equal(result["relation_and_funding_valid"], False)
        assert_equal(result["reason"], "bad-shielded-experiment-proof")
        assert_raises_rpc_error(-22, "TX decode failed", node.verifyshieldedexperiment, "00" * (2 * 1024 * 1024))
        # Ordinary admission remains closed, even for a valid experimental proof.
        assert_raises_rpc_error(-26, "", node.sendrawtransaction, raw)
        assert_equal(node.getrawmempool(), [])
        assert_equal(node.getblockcount(), 0)


if __name__ == "__main__":
    ShieldedExperimentTest().main()
