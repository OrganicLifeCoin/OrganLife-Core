#!/usr/bin/env python3
"""Interrupt the real flush between the synchronized coin and EvoDB batches."""

from test_framework.test_framework import PivxTestFramework
from test_framework.util import assert_equal


class PQFlushRecovery(PivxTestFramework):
    def set_test_params(self):
        self.num_nodes = 2
        self.setup_clean_chain = True
        self.extra_args = [["-connect=0", "-dnsseed=0", "-staking=0", "-createwalletbackups=0",
                            "-nuparams=pq_masternodes:1"] for _ in range(self.num_nodes)]

    def run_test(self):
        node, witness = self.nodes
        address = node.getnewpqaddress()["address"]
        node.generatetoaddress(105, address)
        self.sync_blocks()
        self.restart_node(0, self.extra_args[0] + ["-dbcrashratio=1"])
        self.connect_nodes(0, 1)
        payment = node.sendpqtoaddress(witness.getnewpqaddress()["address"], 1)["txid"]
        tip = node.generatetoaddress(2, address)[-1]
        self.sync_blocks()
        # Querying the crash target's UTXO stats would force the flush early.
        expected = witness.gettxoutsetinfo()
        node.stop_node()
        node.wait_until_stopped()
        self.start_node(0, self.extra_args[0])
        assert_equal(node.getbestblockhash(), tip)
        assert_equal(node.getblockcount(), 107)
        actual = node.gettxoutsetinfo()
        for field in ("bestblock", "txouts", "hash_serialized_2", "total_amount"):
            assert_equal(actual[field], expected[field])
        assert_equal(node.gettransaction(payment)["confirmations"], 2)
        assert node.verifychain(5)
        assert_equal(len(node.generatetoaddress(1, address)), 1)


if __name__ == "__main__":
    PQFlushRecovery().main()
