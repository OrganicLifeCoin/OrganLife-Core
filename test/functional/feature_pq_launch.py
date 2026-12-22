#!/usr/bin/env python3
"""Exercise the OLC PoW/PoS transition height with two interchangeable local peers."""
import time

from test_framework.authproxy import JSONRPCException
from test_framework.test_framework import PivxTestFramework
from test_framework.util import assert_equal, set_node_times, wait_until


class Launch(PivxTestFramework):
    def set_test_params(self):
        self.setup_clean_chain = True
        self.num_nodes = 3
        self.extra_args = [["-connect=0", "-dnsseed=0", "-discover=0", "-staking=0",
                            "-createwalletbackups=0", "-nuparams=PoS:10081",
                            "-nuparams=PoS_v2:10081"] for _ in range(self.num_nodes)]
        self.mocktime = int(time.time())

    def setup_network(self):
        self.setup_nodes()
        self.connect_nodes(0, 1)
        self.connect_nodes(0, 2)

    def run_test(self):
        miner, a, b = self.nodes
        active = [miner, a]
        miner.encryptwallet("temporary")
        miner.walletpassphrase("temporary", 0)
        address = miner.getnewpqaddress()["address"]
        for _ in range(40):
            # Regtest advances the minimum block timestamp by a 15-second slot.
            self.mocktime += 252 * 15
            set_node_times(self.nodes, self.mocktime)
            miner.generatetoaddress(252, address)
        self.sync_blocks(timeout=240)
        assert_equal(miner.getblockcount(), 10080)
        assert "hashProofOfStake" not in miner.getblock(miner.getbestblockhash())
        self.stop_node(2)

        def stake():
            self.mocktime += 60
            set_node_times(active, self.mocktime)
            try:
                miner.generatetoaddress(1, address)
                return True
            except JSONRPCException as exc:
                if "Couldn't create new blocks" not in exc.error["message"]:
                    raise
                return False

        wait_until(stake, timeout=180)
        self.sync_blocks([miner, a])
        assert_equal(miner.getblockcount(), 10081)
        assert "hashProofOfStake" in miner.getblock(miner.getbestblockhash())
        b.rpc_timeout = 480
        self.start_node(2, self.extra_args[2] + ["-reindex", "-mocktime=" + str(self.mocktime)])
        self.connect_nodes(2, 1)
        self.sync_blocks(timeout=240)
        self.stop_node(1)
        self.connect_nodes(2, 0)
        active = [miner, b]
        wait_until(stake, timeout=180)
        self.sync_blocks([miner, b])
        assert_equal(miner.getblockcount(), 10082)
        a.rpc_timeout = 480
        self.start_node(1, self.extra_args[1] + ["-mocktime=" + str(self.mocktime)])
        self.connect_nodes(1, 2)
        self.sync_blocks(timeout=240)
        assert_equal(len({n.gettxoutsetinfo()["hash_serialized_2"] for n in self.nodes}), 1)


if __name__ == "__main__":
    Launch().main()
