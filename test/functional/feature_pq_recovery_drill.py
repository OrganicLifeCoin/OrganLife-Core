#!/usr/bin/env python3
"""Prove the recovery boundary between a phrase and a complete encrypted backup."""
from pathlib import Path
from shutil import copyfile

from test_framework.test_framework import PivxTestFramework
from test_framework.util import assert_equal


class RecoveryDrill(PivxTestFramework):
    def set_test_params(self):
        self.setup_clean_chain = True
        self.num_nodes = 2
        self.extra_args = [["-connect=0", "-dnsseed=0", "-discover=0", "-staking=0",
                            "-createwalletbackups=0", "-nuparams=pq_masternodes:1"]
                           for _ in range(self.num_nodes)]

    def run_test(self):
        original, recovered = self.nodes
        folder = Path(original.datadir)
        words = folder / "test-only.words"
        for node in self.nodes:
            node.encryptwallet("disposable-recovery-test")
            node.walletpassphrase("disposable-recovery-test", 600)
        old = original.getnewpqaddress(str(folder / "old.dat"))["address"]
        original.setuppqhd("create", str(words))
        addresses = [original.getnewpqaddress()["address"] for _ in range(5)]
        # The three unused keys between the two used ones fit a gap of four.
        original.generatetoaddress(1, addresses[0])
        original.generatetoaddress(1, old)
        original.generatetoaddress(120, addresses[-1])
        self.sync_blocks()
        operator = original.createpqoperator(str(folder / "operator.dat"))["publickey"]
        # Exercise the change branch before either recovery. Keep the final
        # receive address used so discovery traverses the unused gap.
        outgoing = original.sendpqtoaddress(old, 1)
        original.generatetoaddress(1, addresses[-1])
        self.sync_blocks()
        backup = folder / "full.dat"
        original.backupwallet(str(backup))
        expected = original.getbalance()
        result = recovered.setuppqhd("restore", str(words), 4)
        assert_equal(result["receive"], len(addresses))
        assert_equal(result["change"], 1)
        assert_equal(recovered.gettransaction(outgoing["txid"])["confirmations"], 1)
        assert old not in recovered.listpqaddresses()["addresses"]
        assert recovered.getbalance() < expected
        payment = recovered.sendpqtoaddress(old, 1)
        self.sync_mempools()
        original.generatetoaddress(1, addresses[-1])
        self.sync_blocks()
        assert_equal(original.gettransaction(payment["txid"])["confirmations"], 1)

        # Load the actual backup on a different node, including the pre-HD key.
        self.stop_node(1)
        dest = Path(recovered.chain_path) / "wallets" / "restored.dat"
        assert not dest.exists()
        copyfile(backup, dest)
        self.start_node(1, self.extra_args[1] + ["-wallet=restored.dat", "-rescan"])
        wallet = recovered.get_wallet_rpc(recovered.listwallets()[0])
        assert_equal(wallet.getwalletinfo()["unlocked_until"], 0)
        wallet.walletpassphrase("disposable-recovery-test", 600)
        assert old in wallet.listpqaddresses()["addresses"]
        assert operator in wallet.listpqoperators()
        assert_equal(wallet.getbalance(), original.getbalance())
        self.connect_nodes(0, 1)
        recipient = original.getnewpqaddress()["address"]
        tx = wallet.sendpqtoaddress(recipient, 1)
        self.sync_mempools()
        original.generatetoaddress(1, addresses[-1])
        self.sync_blocks()
        assert_equal(wallet.gettransaction(tx["txid"])["confirmations"], 1)


if __name__ == "__main__":
    RecoveryDrill().main()
