#!/usr/bin/env python3
# Copyright (c) 2019 The Bitcoin Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or https://www.opensource.org/licenses/mit-license.php.
"""Test organiclifed aborts if can't disconnect a block.

- Start a single node and generate 3 blocks.
- Delete the undo data.
- Mine a fork that requires disconnecting the tip.
- Verify a safe abort and automatic database rebuild.
"""

import os

from test_framework.test_framework import PivxTestFramework
from test_framework.util import assert_equal, wait_until, get_datadir_path


class AbortNodeTest(PivxTestFramework):

    def set_test_params(self):
        self.setup_clean_chain = True
        self.num_nodes = 2

    def setup_network(self):
        self.setup_nodes()
        # We'll connect the nodes later

    def run_test(self):
        self.nodes[0].generatetoaddress(3, self.nodes[0].getnewpqaddress()['address'])
        datadir = get_datadir_path(self.options.tmpdir, 0)

        # Deleting the undo file will result in reorg failure
        os.unlink(os.path.join(datadir, 'regtest', 'blocks', 'rev00000.dat'))

        # Connecting to a node with a more work chain will trigger a reorg
        # attempt.
        # Establish strictly greater work before connecting, since equal-work
        # forks now converge deterministically and could select node zero.
        self.nodes[1].generatetoaddress(4, self.nodes[1].getnewpqaddress()['address'])
        with self.nodes[0].assert_debug_log(["Failed to disconnect block"]):
            self.connect_nodes(0, 1, wait_for_connect=False)

            # Check that node0 aborted
            self.log.info("Waiting for crash")
            wait_until(lambda: self.nodes[0].is_node_stopped(), timeout=60)
        self.log.info("Verify that the automatic rebuild recovers the winning fork")
        with self.nodes[0].assert_debug_log(["found bad undo data"]):
            self.start_node(0)
        self.connect_nodes(0, 1)
        self.sync_blocks()
        assert_equal(self.nodes[0].getblockcount(), 4)
        assert_equal(self.nodes[0].gettxoutsetinfo()["hash_serialized_2"],
                     self.nodes[1].gettxoutsetinfo()["hash_serialized_2"])
        assert self.nodes[0].verifychain(4)

if __name__ == '__main__':
    AbortNodeTest().main()
