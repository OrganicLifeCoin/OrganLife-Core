#!/usr/bin/env python3
# Copyright (c) 2017 The Bitcoin Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Test organiclife-cli"""

from test_framework.test_framework import PivxTestFramework
from test_framework.util import assert_equal


class TestBitcoinCli(PivxTestFramework):

    def set_test_params(self):
        self.setup_clean_chain = True
        self.num_nodes = 1

    def run_test(self):
        """Main test logic"""

        self.log.info("Compare responses from getwalletinfo RPC and `organiclife-cli getwalletinfo`")
        cli_response = self.nodes[0].cli.getwalletinfo()
        rpc_response = self.nodes[0].getwalletinfo()
        assert_equal(cli_response, rpc_response)

        self.log.info("Compare responses from getblockchaininfo RPC and `organiclife-cli getblockchaininfo`")
        cli_response = self.nodes[0].cli.getblockchaininfo()
        rpc_response = self.nodes[0].getblockchaininfo()
        assert_equal(cli_response, rpc_response)

        # getinfo has been retired. Check its replacements directly.
        cli = self.nodes[0].cli.getnetworkinfo()
        rpc = self.nodes[0].getnetworkinfo()
        for field in ("version", "protocolversion", "connections", "networks", "relayfee"):
            assert_equal(cli[field], rpc[field])

if __name__ == '__main__':
    TestBitcoinCli().main()
