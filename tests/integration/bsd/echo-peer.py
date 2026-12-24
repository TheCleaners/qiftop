#!/usr/bin/env python3
"""TCP + UDP echo server for measure.py: echo-peer.py <bind-ip> <port>

A datagram "connect <port>" makes it open one connection back to the sender.
"""
import socket
import socketserver
import sys
import threading


class Tcp(socketserver.BaseRequestHandler):
    def handle(self):
        while data := self.request.recv(2048):
            self.request.sendall(data)


class Udp(socketserver.BaseRequestHandler):
    def handle(self):
        data, sock = self.request
        if data.startswith(b"connect "):
            back = (self.client_address[0], int(data.split()[1]))
            threading.Thread(target=connect_back, args=(back,), daemon=True).start()
        else:
            sock.sendto(data, self.client_address)


def connect_back(addr):
    with socket.create_connection(addr, 5) as s:
        s.sendall(b"x")
        s.recv(1)


class TcpServer(socketserver.ThreadingTCPServer):
    allow_reuse_address = True
    daemon_threads = True
    request_queue_size = 128


addr = (sys.argv[1], int(sys.argv[2]))
threading.Thread(target=TcpServer(addr, Tcp).serve_forever, daemon=True).start()
socketserver.UDPServer(addr, Udp).serve_forever()
