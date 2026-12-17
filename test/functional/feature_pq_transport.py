#!/usr/bin/env python3
"""Exercise required v2 transport with public chain profiles on loopback only."""
from test_framework.test_framework import PivxTestFramework
from test_framework.util import assert_equal, assert_raises_rpc_error, wait_until


class PQTransportTest(PivxTestFramework):
    def add_options(self, parser):
        parser.add_option("--mainnet", action="store_true", default=False)

    def set_test_params(self):
        self.setup_clean_chain = True
        self.num_nodes = 2
        self.extra_args = [["-connect=0", "-listen=1",
                            "-dnsseed=0", "-discover=0", "-staking=0", "-pqtransport=1",
                            "-createwalletbackups=0"] for _ in range(2)]

    def setup_chain(self):
        self.chain = "main" if self.options.mainnet else "test"
        super().setup_chain()

    def run_test(self):
        for node in self.nodes:
            assert_equal(node.getblockchaininfo()["chain"], self.chain)
            assert_equal(node.getblockcount(), 0)
            if self.chain == "main":
                assert_raises_rpc_error(-32601, "Method not found", node.walletshieldedexperiment, "newreceiver")
            else:
                assert node.walletshieldedexperiment("newreceiver").startswith("olcshtest1")
            node.ping()
            wait_until(lambda: any(p.get("pingtime", 0) > 0 for p in node.getpeerinfo()))
            peers = node.getpeerinfo()
            assert peers and all(p["pq_encrypted"] and p["addr"].startswith("127.0.0.1:") for p in peers)
            for peer in peers:
                sent = peer["bytessent_per_msg"]
                assert sent.get("pqkem", 0) > 0 and sent.get("pqframe", 0) > 0
                assert not any(cmd in sent for cmd in ("version", "verack", "ping", "pong"))


if __name__ == "__main__":
    PQTransportTest().main()
