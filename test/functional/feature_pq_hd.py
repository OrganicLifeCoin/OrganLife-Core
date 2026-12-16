#!/usr/bin/env python3
"""Recover confirmed PQ outputs and change on a second disposable wallet."""
import os
import socket
from pathlib import Path
from test_framework.test_framework import PivxTestFramework, SkipTest
from test_framework.util import assert_equal, assert_raises_rpc_error, p2p_port
from test_framework.mininode import MAGIC_BYTES, P2PConnection
from test_framework.messages import msg_version


class PQHDTest(PivxTestFramework):
    def add_options(self, parser):
        parser.add_option("--encrypted", action="store_true", default=False)

    def set_test_params(self):
        self.setup_clean_chain = True
        self.num_nodes = 2
        self.extra_args = [["-connect=0", "-dnsseed=0", "-staking=0", "-createwalletbackups=0", "-nuparams=pq_masternodes:1", "-nuparams=PoS:350", "-nuparams=PoS_v2:350"]
                           for _ in range(self.num_nodes)]

    def setup_network(self):
        if self.options.encrypted:
            for args in self.extra_args:
                args.append("-pqtransport=1")
        super().setup_network()

    def skip_test_if_missing_module(self):
        if os.name == "nt":
            raise SkipTest("Recovery phrase file permissions require POSIX")

    def run_test(self):
        miner, restored = self.nodes
        for node in self.nodes:
            peers = node.getpeerinfo()
            assert peers and all(p["pq_encrypted"] == self.options.encrypted for p in peers)
        if self.options.encrypted:
            legacy = P2PConnection()
            legacy.magic_bytes = MAGIC_BYTES["regtest"]
            with socket.create_connection(("127.0.0.1", p2p_port(0)), timeout=10) as client:
                client.sendall(legacy.build_message(msg_version()))
                try:
                    assert_equal(client.recv(1), b"")
                except ConnectionResetError:
                    pass
        phrase = Path(miner.datadir) / "offline.words"
        for node in self.nodes:
            node.encryptwallet("hd-test")
            node.walletpassphrase("hd-test", 600)
        assert not miner.getwalletinfo()["pqhd"]
        assert_equal(miner.setuppqhd("create", str(phrase))["receive"], 0)
        assert_equal(phrase.stat().st_mode & 0o077, 0)
        assert_equal(len(phrase.read_text().split()), 24)
        assert miner.getwalletinfo()["pqhd"]
        assert_raises_rpc_error(-4, "without a PQ HD seed", miner.setuppqhd, "create", str(phrase))
        assert_raises_rpc_error(-4, "absolute local path", restored.setuppqhd, "create", str(phrase))
        bad = phrase.parent / "bad.words"
        bad.write_text("abandon " * 23 + "abandon\n")
        bad.chmod(0o600)
        assert_raises_rpc_error(-4, "checksummed", restored.setuppqhd, "restore", str(bad))
        # Exercise path and ownership checks with the disposable test phrase.
        link = phrase.parent / "linked.words"
        link.symlink_to(phrase)
        assert_raises_rpc_error(-4, "private", restored.setuppqhd, "restore", str(link))
        phrase.chmod(0o644)
        try:
            assert_raises_rpc_error(-4, "private", restored.setuppqhd, "restore", str(phrase))
        finally:
            phrase.chmod(0o600)
        assert_raises_rpc_error(-8, "gap", restored.setuppqhd, "restore", str(phrase), 0)
        assert_raises_rpc_error(-8, "gap", restored.setuppqhd, "restore", str(phrase), 1001)
        assert not restored.getwalletinfo()["pqhd"]
        addresses = [miner.getnewpqaddress()["address"] for _ in range(10)]
        for address in addresses:
            miner.generatetoaddress(1, address)
        miner.generatetoaddress(276, addresses[0])
        assert_raises_rpc_error(-1, "PQ transfer v2 is not active", miner.sendpqmany, {addresses[0]: 1})
        miner.generatetoaddress(2, addresses[0])
        # Wait until both peers enforce v2 before announcing its first tx.
        self.sync_blocks()
        external = restored.getnewpqaddress()["address"]
        payments = []
        funds = miner.listpqunspent()
        selected = [{"txid": item["txid"], "vout": item["vout"]} for item in funds[:3]]
        for i in range(5):
            payment = miner.sendpqtoaddress(external, i+1, "", selected) if i == 0 else miner.sendpqtoaddress(external, i+1)
            payments.append(payment["txid"])
            if i == 0:
                self.sync_mempools()
                decoded = restored.getrawtransaction(payment["txid"], True)
                assert_equal(len(decoded["vin"]), 3)
                assert decoded["wtxid"] != payment["txid"]
            miner.generatetoaddress(1, addresses[-1])
        self.sync_blocks()
        # Seven recipients plus new change. Force eight inputs to exercise
        # multi-input signing, relay, block commitments and wallet rescan.
        assert_raises_rpc_error(-8, "1 to 15", miner.sendpqmany, {})
        assert_raises_rpc_error(-8, "1 to 15", miner.sendpqmany, {str(i): 1 for i in range(16)})
        selected = [{"txid": item["txid"], "vout": item["vout"]} for item in miner.listpqunspent()[:8]]
        payees = {address: i + 1 for i, address in enumerate(addresses[:7])}
        batch = miner.sendpqmany(payees, "", selected)
        self.sync_mempools()
        decoded = restored.getrawtransaction(batch["txid"], True)
        assert_equal(len(decoded["vin"]), 8)
        assert_equal(len(decoded["vout"]), 8)
        assert_equal([out["value"] for out in decoded["vout"][:7]], list(payees.values()))
        assert decoded["wtxid"] != batch["txid"]
        payments.append(batch["txid"])
        miner.generatetoaddress(1, addresses[-1])
        self.sync_blocks()
        # Fill both caps, with independent and self-owned outputs in the same tx.
        others = [restored.getnewpqaddress()["address"] for _ in range(5)]
        all_payees = {a: 1 for a in addresses + others}
        selected = [{"txid": item["txid"], "vout": item["vout"]} for item in miner.listpqunspent()[:17]]
        assert_equal(len(selected), 17)
        assert_raises_rpc_error(-8, "input limit", miner.sendpqmany, all_payees, "", selected)
        maximum = miner.sendpqmany(all_payees, "", selected[:16])
        self.sync_mempools()
        decoded = restored.getrawtransaction(maximum["txid"], True)
        assert_equal(len(decoded["vin"]), 16)
        assert_equal(len(decoded["vout"]), 16)
        payments.append(maximum["txid"])
        miner.generatetoaddress(1, addresses[-1])
        self.sync_blocks()
        assert_equal(restored.gettransaction(maximum["txid"])["confirmations"], 1)
        operator = miner.createpqoperator(str(phrase.parent / "operator.dat"))["publickey"]
        registration = dict(owner_address=addresses[1], collateral_address=addresses[2],
                            operator_publickey=operator, payout_address=addresses[3])
        miner.sendpqmasternode("register", registration, str(phrase.parent / "registration.dat"))
        miner.generatetoaddress(1, addresses[-1])
        self.sync_blocks()
        # The second wallet keeps its own legacy key. Use a small gap to
        # require multiple discovery windows and compare per-output ownership.
        result = restored.setuppqhd("restore", str(phrase), 3)
        assert_equal(result["receive"], 10)
        # Registration reuses its funding key. Each transfer consumes one change key.
        assert_equal(result["change"], len(payments))
        assert_equal(result["operator"], 1)
        assert_equal(restored.listpqoperators(), [operator])
        assert_equal(set(restored.listpqaddresses()["addresses"]), set(miner.listpqaddresses()["addresses"]) | {external} | set(others))
        assert_equal(restored.getbalance(), miner.getbalance() + 15 + len(others))
        for txid in payments:
            assert_equal(restored.gettransaction(txid)["confirmations"], miner.gettransaction(txid)["confirmations"])

        def check_batch_history(wallet):
            rows = wallet.gettransaction(batch["txid"])["details"]
            for category in ("send", "receive"):
                entries = [r for r in rows if r["category"] == category]
                assert_equal([r["address"] for r in entries], list(payees))
                assert_equal([abs(r["amount"]) for r in entries], list(payees.values()))
            assert_equal([r["fee"] for r in rows if "fee" in r], [-batch["fee"]])

        check_batch_history(miner)
        check_batch_history(restored)
        restored.walletpassphrasechange("hd-test", "hd-rotated")
        self.restart_node(1)
        assert_raises_rpc_error(-14, "incorrect", restored.walletpassphrase, "hd-test", 600)
        restored.walletpassphrase("hd-rotated", 600)
        assert restored.getwalletinfo()["pqhd"]
        check_batch_history(restored)
        assert_equal(restored.getnewpqaddress()["address"], miner.getnewpqaddress()["address"])
        self.connect_nodes(0, 1)
        merged = miner.consolidatepqutxos()
        self.sync_mempools()
        tx = restored.getrawtransaction(merged["txid"], True)
        assert_equal(merged["inputs"], 16)
        assert_equal(len(tx["vin"]), 16)
        assert_equal(len(tx["vout"]), 1)


if __name__ == "__main__":
    PQHDTest().main()
