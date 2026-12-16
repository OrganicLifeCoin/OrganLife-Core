#!/usr/bin/env python3
# Copyright (c) 2026 The OrganicLife Coin developers
# Distributed under the MIT software license, see the accompanying file COPYING.
"""PQ-only reward issuance and transfers on disposable regtest nodes."""

from pathlib import Path

from test_framework.test_framework import PivxTestFramework
from test_framework.util import assert_equal, assert_raises_rpc_error


class PQOnlyTest(PivxTestFramework):
    def set_test_params(self):
        self.setup_clean_chain = True
        self.num_nodes = 2
        self.extra_args = [["-connect=0", "-dnsseed=0", "-staking=0",
                            "-createwalletbackups=0", "-acceptnonstdtxn=0"]
                           for _ in range(self.num_nodes)]

    def pq_address(self, node, name):
        backup = Path(node.datadir) / f"{name}.dat"
        address = node.getnewpqaddress(str(backup))["address"]
        assert backup.is_file()
        return address

    def run_test(self):
        miner, receiver = self.nodes
        for node in self.nodes:
            node.encryptwallet("pq-only-passphrase")
            node.walletpassphrase("pq-only-passphrase", 600)

        mining_address = self.pq_address(miner, "mining-key")
        receive_address = self.pq_address(receiver, "receive-key")
        assert_raises_rpc_error(-32601, "Method not found", miner.fundpqaddress,
                                receive_address, 1, str(Path(miner.datadir) / "unused.dat"))
        for command in [
                "getnewaddress", "dumpprivkey", "importprivkey", "dumpwallet",
                "signmessage", "sendtoaddress", "getnewstakingaddress", "delegatestake",
                "createmultisig", "verifymessage",
                "createrawtransaction", "signrawtransaction", "getbestsaplinganchor",
                "getbestchainlock", "mnsync", "spork", "getmasternodecount",
                "generateblskeypair", "listquorums", "generate",
                "setgenerate"]:
            assert_raises_rpc_error(-32601, "Method not found", getattr(miner, command))

        assert miner.validateaddress(mining_address)["ismine"]
        assert not miner.validateaddress(receive_address)["ismine"]
        assert not miner.validateaddress(receive_address + "a")["isvalid"]
        blocks = miner.generatetoaddress(1, mining_address)
        first_reward = miner.getblock(blocks[0], 2)["tx"][0]["vout"][0]["value"]
        assert_equal(miner.getwalletinfo()["immature_balance"], first_reward)
        assert_equal(miner.getbalance(), 0)
        blocks += miner.generatetoaddress(100, mining_address)
        assert_equal(len(blocks), 101)
        self.sync_all()
        assert miner.listpqunspent()
        template = miner.getblocktemplate()
        assert_equal(template["height"], 102)
        assert template["coinbasevalue"] > 0
        assert_equal(miner.getbalance(), first_reward)
        assert_equal(miner.getbalance(102), 0)
        assert_equal(miner.getwalletinfo()["balance"], first_reward)
        assert_raises_rpc_error(-5, "Invalid PQ address", miner.sendpqtoaddress,
                                "yjVR8Lk3Z4Dk2V5dYx9w1u7QfKcBz8nPqR", 1,
                                str(Path(miner.datadir) / "ordinary-recipient.dat"))

        backup = Path(miner.datadir) / "payment-change.dat"
        payment = miner.sendpqtoaddress(receive_address, 5, str(backup))
        assert backup.is_file()
        self.sync_mempools()
        for node in self.nodes:
            node.walletlock()
        assert_equal(receiver.getwalletinfo()["unconfirmed_balance"], 5)
        assert_equal(receiver.getunconfirmedbalance(), 5)
        assert_equal(receiver.getbalance(), 0)
        assert_equal(miner.getwalletinfo()["unconfirmed_balance"], first_reward - 5 - payment["fee"])
        miner.generatetoaddress(1, mining_address)
        self.sync_all()
        assert_equal(sum(coin["amount"] for coin in receiver.listpqunspent()), 5)
        assert_equal(receiver.getbalance(), 5)
        assert_equal(receiver.getwalletinfo()["balance"], 5)
        assert_equal(receiver.getunconfirmedbalance(), 0)
        assert_equal(miner.getbalance(), sum(coin["amount"] for coin in miner.listpqunspent()))
        for node in self.nodes:
            assert_equal(node.getwalletinfo()["unlocked_until"], 0)
        incoming = receiver.gettransaction(payment["txid"])
        outgoing = miner.gettransaction(payment["txid"])
        assert incoming["confirmations"] > 0
        assert_equal(incoming["amount"], 5)
        assert_equal(incoming["details"][0]["category"], "receive")
        assert_equal(outgoing["amount"], -5)
        assert_equal(outgoing["fee"], -payment["fee"])
        assert_equal(outgoing["details"][0]["category"], "send")
        assert_equal(receiver.listtransactions()[0]["amount"], 5)
        assert_equal(receiver.listsinceblock()["transactions"][0]["amount"], 5)
        outputs = [{"txid": payment["txid"], "vout": incoming["details"][0]["vout"]}]
        assert receiver.lockunspent(False, outputs)
        assert_equal(receiver.listlockunspent(), outputs)
        assert receiver.lockunspent(True)
        assert_equal(receiver.listlockunspent(), [])
        receiver.setlabel(mining_address, "first miner")
        # Advance mocktime well past TIMESTAMP_WINDOW (2h) and unlock via RPC before rescan
        # to verify P0-06 (walletpassphrase must never populate legacy keypool / nTimeFirstKey).
        future_time = receiver.getblockheader(receiver.getbestblockhash())["time"] + 86400
        receiver.setmocktime(future_time)
        receiver.walletpassphrase("pq-only-passphrase", 600)
        receiver.walletlock()
        self.restart_node(1, self.extra_args[1] + ["-rescan"])
        receiver = self.nodes[1]
        assert_equal(receiver.getbalance(), 5)
        assert_equal(receiver.validateaddress(mining_address)["label"], "first miner")
        miner.walletpassphrase("pq-only-passphrase", 600)
        miner.generatetoaddress(3, mining_address)
        merged = miner.consolidatepqutxos()
        summary = miner.gettransaction(merged["txid"])
        assert_equal(summary["amount"], 0)
        assert_equal(summary["fee"], -merged["fee"])
        assert_equal([item["category"] for item in summary["details"]], ["send", "receive"])


if __name__ == "__main__":
    PQOnlyTest().main()
