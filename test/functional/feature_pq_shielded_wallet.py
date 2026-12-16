#!/usr/bin/env python3
# Copyright (c) 2026 The OrganicLife Coin developers
# Distributed under the MIT software license, see the accompanying file COPYING.
"""Exercise real receiver keys and private proofs on disposable regtest nodes."""
import os
from decimal import Decimal
from pathlib import Path
from shutil import copyfile
from time import monotonic, sleep

from test_framework.authproxy import JSONRPCException
from test_framework.test_framework import PivxTestFramework
from test_framework.util import assert_equal, assert_raises_rpc_error


class ShieldedWalletTest(PivxTestFramework):
    def set_test_params(self):
        self.setup_clean_chain = True
        self.num_nodes = 2
        self.extra_args = [["-dnsseed=0", "-discover=0", "-staking=0", "-createwalletbackups=0",
                            "-persistmempool=0",
                            "-nuparams=pq_masternodes:1"] for _ in range(2)]

    def pay(self, node, *, funding=(), notes=(), transparent=(), shielded=()):
        rpc = node.walletshieldedexperiment
        job = rpc("prepare", dict(funding=list(funding), notes=list(notes), transparent=list(transparent),
                                  shielded=list(shielded), fee="0.02"))
        assert_raises_rpc_error(-8, "Unknown shielded job", rpc, "send", {"job": "0" * 64})
        deadline = monotonic() + 180
        while True:
            try:
                txid = rpc("send", {"job": job})
                break
            except JSONRPCException as exc:
                if exc.error["message"] != "Shielded proof is still running" or monotonic() > deadline:
                    raise
                sleep(0.25)
        assert_raises_rpc_error(-8, "Unknown shielded job", rpc, "send", {"job": job})
        self.sync_all()
        assert txid in self.nodes[0].getrawmempool()
        block = self.nodes[0].generatetoaddress(1, self.address)[0]
        self.sync_all()
        assert txid in self.nodes[1].getblock(block)["tx"]
        return {"txid": txid, "index": 0}

    def run_test(self):
        miner, peer = self.nodes
        self.address = miner.getnewpqaddress()["address"]
        first = miner.generatetoaddress(200, self.address)[0]
        self.sync_all()
        phrase = Path(miner.datadir) / "shielded-offline.words"
        if os.name == "posix":
            miner.encryptwallet("shielded-hd")
            miner.walletpassphrase("shielded-hd", 1800)
            miner.setuppqhd("create", str(phrase))
        alice = miner.walletshieldedexperiment
        bob = peer.walletshieldedexperiment
        coin = miner.getblock(first)["tx"][0]
        value = miner.getrawtransaction(coin, True, first)["vout"][0]["value"]
        deposited = self.pay(miner, funding=[dict(txid=coin, index=0)],
                             transparent=[dict(address=self.address, amount=value - Decimal("1.02"))],
                             shielded=[dict(receiver=alice("newreceiver"), amount="1.00")])
        assert_equal(alice("notes")[0]["amount"], Decimal("1.00"))
        assert_equal(bob("notes"), [])
        receiver = bob("newreceiver")
        assert receiver.startswith("olcshreg1")
        corrupt = receiver[:-1] + ("1" if receiver[-1] != "1" else "2")
        for invalid in [corrupt, "olcshmain1" + receiver[9:], receiver[:-1], receiver + " ", "f" * 2448]:
            assert_raises_rpc_error(-5, "Invalid shielded receiver", alice, "prepare",
                                    dict(funding=[], notes=[deposited], transparent=[],
                                         shielded=[dict(receiver=invalid, amount="0.98")], fee="0.02"))
        directory = Path(self.options.tmpdir) / "node1"
        backup = directory / "before-payment.bak"
        peer.backupwallet(str(backup))
        peer.encryptwallet("view-test")
        peer.walletpassphrase("view-test", 600)
        assert bob("loadview")
        peer.walletlock()
        received = self.pay(miner, notes=[deposited],
                            shielded=[dict(receiver=receiver, amount="0.98")])
        assert alice("notes")[0]["spent"]
        lookup = dict(txid=received["txid"])
        assert_equal(bob("incoming", lookup), [dict(index=0, amount=Decimal("0.98"))])
        assert bob("clearview")
        assert_equal(bob("incoming", lookup), [])
        peer.walletpassphrase("view-test", 600)
        assert bob("notes")[0]["confirmed"]
        assert_equal(bob("notes")[0]["amount"], Decimal("0.98"))
        # Recover from a copy that has the receiver key but no payment record.
        self.stop_node(1)
        copyfile(backup, directory / "regtest" / "wallets" / "wallet.dat")
        self.start_node(1, self.extra_args[1] + ["-rescan"])
        self.connect_nodes(0, 1)
        self.sync_all()
        peer = self.nodes[1]
        bob = peer.walletshieldedexperiment
        assert_equal(bob("notes")[0]["txid"], received["txid"])
        dest = peer.getnewpqaddress()["address"]
        withdrawal = self.pay(peer, notes=[received], transparent=[dict(address=dest, amount="0.96")])
        assert bob("notes")[0]["spent"]
        coins = [item for item in peer.listpqunspent() if item["txid"] == withdrawal["txid"]]
        assert_equal(len(coins), 1)
        assert_equal(coins[0]["address"], dest)
        assert_equal(coins[0]["amount"], Decimal("0.96"))
        assert_raises_rpc_error(-4, "not confirmed, owned and available", bob, "prepare",
                                dict(funding=[], notes=[received], transparent=[dict(address=dest, amount="0.96")],
                                     shielded=[], fee="0.02"))

        # Recover Alice's spent deposit while preserving Bob's existing receiver.
        if os.name == "posix":
            peer.encryptwallet("recovery-test")
            peer.walletpassphrase("recovery-test", 600)
            assert_equal(peer.setuppqhd("restore", str(phrase), 2)["shielded"], 1)
            notes = {note["txid"]: note for note in bob("notes")}
            assert notes[deposited["txid"]]["spent"]
            assert notes[received["txid"]]["spent"]
            assert_equal(alice("newreceiver"), bob("newreceiver"))


if __name__ == '__main__':
    ShieldedWalletTest().main()
