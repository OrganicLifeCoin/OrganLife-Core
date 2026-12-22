#!/usr/bin/env python3
# Copyright (c) 2014-2017 The Bitcoin Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Test running organiclifed with -reindex and -reindex-chainstate options.

- Start a single node and generate 3 blocks.
- Stop the node and restart it with -reindex. Verify that the node has reindexed up to block 3.
- Stop the node and restart it with -reindex-chainstate. Verify that the node has reindexed up to block 3.
"""

from test_framework.test_framework import PivxTestFramework
from test_framework.util import assert_equal

class ReindexTest(PivxTestFramework):

    def set_test_params(self):
        self.setup_clean_chain = True
        self.num_nodes = 1

    def reindex(self, justchainstate=False):
        self.nodes[0].generatetoaddress(3, self.nodes[0].getnewpqaddress()['address'])
        blockcount = self.nodes[0].getblockcount()
        tip = self.nodes[0].getbestblockhash()
        utxo = self.nodes[0].gettxoutsetinfo()["hash_serialized_2"]
        self.log.info("Stopping node...")
        self.stop_nodes()
        extra_args = [["-reindex-chainstate" if justchainstate else "-reindex", "-checkblockindex=1"]]
        self.log.info("Reindexing %s [block count: %d]" % (
            "chainstate" if justchainstate else "blocks", blockcount))
        self.start_nodes(extra_args)
        assert_equal(self.nodes[0].getblockcount(), blockcount)  # start_node is blocking on reindex
        assert_equal(self.nodes[0].getbestblockhash(), tip)
        assert_equal(self.nodes[0].gettxoutsetinfo()["hash_serialized_2"], utxo)
        self.log.info("Success")

    def run_test(self):
        self.reindex(False)
        self.reindex(True)
        self.reindex(False)
        self.reindex(True)


if __name__ == '__main__':
    ReindexTest().main()
