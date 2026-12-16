#!/usr/bin/env python3
"""Interrupt the real flush between the synchronized coin and EvoDB batches."""

from test_framework.test_framework import PivxTestFramework
from test_framework.util import assert_equal


class PQFlushRecovery(PivxTestFramework):
    def set_test_params(self):
        self.num_nodes = 1
        self.setup_clean_chain = True
        self.extra_args = [["-connect=0", "-dnsseed=0", "-staking=0", "-createwalletbackups=0",
                            "-nuparams=pq_masternodes:1"]]

    def run_test(self):
        node = self.nodes[0]
        address = node.getnewpqaddress()["address"]
        node.generatetoaddress(3, address)
        self.restart_node(0, self.extra_args[0] + ["-dbcrashratio=1"])
        tip = node.generatetoaddress(2, address)[-1]
        node.stop_node()
        node.wait_until_stopped()
        self.start_node(0, self.extra_args[0])
        assert_equal(node.getbestblockhash(), tip)
        assert_equal(node.getblockcount(), 5)
        assert node.verifychain(5)
        assert_equal(len(node.generatetoaddress(1, address)), 1)


if __name__ == "__main__":
    PQFlushRecovery().main()
