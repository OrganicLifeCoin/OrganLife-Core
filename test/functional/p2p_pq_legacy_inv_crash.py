#!/usr/bin/env python3
"""A local regtest node ignores retired inventory and continues serving requests."""
from feature_pq_peer_auth import Peer
from test_framework.mininode import MESSAGEMAP
from test_framework.messages import CInv, msg_getdata, msg_inv, msg_verack
from test_framework.test_framework import PivxTestFramework
from test_framework.util import assert_equal


class EarlyFrame(msg_inv):
    pass


class NotFound(msg_inv):
    command = b"notfound"


class InventoryPeer(Peer):
    def on_notfound(self, message):
        pass


MESSAGEMAP[NotFound.command] = NotFound


class BeforeVerack(InventoryPeer):
    def on_version(self, message):
        pass  # Deliberately withhold the final handshake message.


class InventoryTest(PivxTestFramework):
    def set_test_params(self):
        self.num_nodes = 1
        self.setup_clean_chain = True
        self.extra_args = [["-connect=0", "-dnsseed=0", "-discover=0", "-staking=0"]]

    def run_test(self):
        node = self.nodes[0]
        early = node.add_p2p_connection(BeforeVerack(), wait_for_verack=False)
        early.wait_for_verack()
        for command in [b"pqprop", b"pqvote", b"pqcmt", b"pqservice"] * 4:
            frame = EarlyFrame([])
            frame.command = command
            early.send_message(frame)
        early.send_message(msg_verack())
        early.sync_with_ping()
        peer = node.add_p2p_connection(InventoryPeer())
        retired = [CInv(kind, kind) for kind in range(4, 28)]
        peer.send_message(msg_inv(retired))
        peer.send_message(msg_getdata(retired + [CInv(1, 12345)]))
        peer.sync_with_ping()
        assert_equal(peer.last_message["notfound"].inv[0].hash, 12345)
        assert_equal(node.getblockcount(), 0)
        assert_equal(node.getblock(node.getbestblockhash())["height"], 0)


if __name__ == "__main__":
    InventoryTest().main()
