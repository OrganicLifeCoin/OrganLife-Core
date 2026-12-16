#!/usr/bin/env python3
# Copyright (c) 2015-2017 The Bitcoin Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Test a node with the -disablewallet option.

- Test that validateaddress RPC works when running with -disablewallet
- Reject legacy addresses and decode a regtest PQ address without a wallet.
"""

from test_framework.test_framework import PivxTestFramework
from test_framework.util import assert_raises_rpc_error

class DisableWalletTest (PivxTestFramework):
    def set_test_params(self):
        self.setup_clean_chain = True
        self.num_nodes = 1
        self.extra_args = [["-disablewallet"]]

    def run_test (self):
        # Make sure wallet is really disabled
        assert_raises_rpc_error(-32601, 'Method not found: getwalletinfo', self.nodes[0].getwalletinfo)
        x = self.nodes[0].validateaddress('3J98t1WpEZ73CNmQviecrnyiWrnqRhWNLy')
        assert x['isvalid'] == False
        x = self.nodes[0].validateaddress('xwMWGTnBNUmGxMm8vfAdbL45bWXyVTYctd')
        assert not x['isvalid']
        # The ML-DSA-44 regtest vector from src/test/pqkey_tests.cpp.
        address = 'olcpqregtest1ptg5w9rz7lg3wfm0kpkqcucf8k7egr24c68pve32tqklksmw08h8syk3x80'
        x = self.nodes[0].validateaddress(address)
        assert x['isvalid'] and x['address'] == address
        assert not x['isshielded'] and 'ismine' not in x
        assert not self.nodes[0].validateaddress(address[:-1] + 'q')['isvalid']

if __name__ == '__main__':
    DisableWalletTest ().main ()
