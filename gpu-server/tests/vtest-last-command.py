"""Regression: buffered vtest command must receive its reply after peer SHUT_WR."""
import socket
import struct


def run(path):
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as peer:
        peer.settimeout(3)
        peer.connect(str(path))
        name = b'last-command\0'
        # CREATE_RENDERER does not reply; PING does, even if the peer has
        # already half-closed its write direction before gpud's poll wakes.
        peer.sendall(struct.pack('=II', len(name), 8) + name +
                     struct.pack('=II', 0, 10))
        peer.shutdown(socket.SHUT_WR)
        reply = peer.recv(8, socket.MSG_WAITALL)
        assert reply == struct.pack('=II', 0, 10), reply
        assert peer.recv(1) == b''
    print('vtest-last-command: half-close drains buffered ping reply PASS')
