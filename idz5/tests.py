"""Integration checks with real processes and independent loopback UDP endpoints."""
import os
import signal
import socket
import subprocess
import time
import unittest
from contextlib import ExitStack
from pathlib import Path

BIN = Path(__file__).resolve().parent / "bin"


class Peer:
    def __init__(self, stack, port):
        self.sock = stack.enter_context(socket.socket(socket.AF_INET, socket.SOCK_DGRAM))
        self.sock.connect(("127.0.0.1", port))
        self.sock.settimeout(1)
        self.token = int.from_bytes(os.urandom(8), "big") or 1
        self.seq = 0

    def send(self, command, repeat=False):
        if not repeat:
            self.seq += 1
        self.sock.send(f"{self.token} {self.seq} {command}".encode())

    def reply(self):
        token, seq, body = self.sock.recv(768).decode().split(" ", 2)
        assert (int(token), int(seq)) == (self.token, self.seq)
        return body

    def ask(self, command, repeat=False):
        self.send(command, repeat)
        return self.reply()


class Simulation(unittest.TestCase):
    def setUp(self):
        self.stack = ExitStack()
        self.addCleanup(self.stack.close)
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
            s.bind(("127.0.0.1", 0))
            self.port = s.getsockname()[1]

    def process(self, role, *args):
        p = subprocess.Popen([BIN / role, "--port", str(self.port), *args],
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        def cleanup():
            if p.poll() is None:
                p.kill()
            p.communicate()
        self.stack.callback(cleanup)
        return p

    def start(self, strategy):
        server = self.process("server", "--bind", "127.0.0.1", "--strategy", strategy,
                              "--stages", "2", "--prep-ms", "80")
        self.assertIn("UDP", server.stdout.readline())
        return server

    def peer(self, role):
        p = Peer(self.stack, self.port)
        self.assertTrue(p.ask(f"HELLO {role} 1").startswith("WELCOME "))
        return p

    def test_read_old_and_duplicates(self):
        self.start("READ_OLD")
        w, r = self.peer("writer"), self.peer("reader")
        self.assertEqual(w.ask("BEGIN 42"), "OK BEGIN 2")
        self.assertEqual(self.peer("writer").ask("BEGIN 33"), "ERR busy")
        self.assertEqual(w.ask("PUBLISH"), "ERR incomplete")
        self.assertEqual(w.ask("STAGE 0"), "OK STAGE 0")
        self.assertEqual(r.ask("READ 4"), "DATA 1 4 19 5 95")
        self.assertEqual(w.ask("STAGE 1"), "OK STAGE 1")
        self.assertEqual(w.ask("PUBLISH"), "OK PUBLISHED 2")
        self.assertEqual(w.ask("PUBLISH", repeat=True), "OK PUBLISHED 2")
        self.assertTrue(r.ask("READ 0").startswith("DATA 2 "))

    def test_writer_retries_lost_publication_reply(self):
        server = self.start("READ_OLD")
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as proxy:
            proxy.bind(("127.0.0.1", 0))
            proxy.settimeout(4)
            port = self.port
            self.port = proxy.getsockname()[1]
            writer = self.process("writer", "--ops", "1")
            self.port = port
            dropped = False
            while True:
                request, client = proxy.recvfrom(768)
                proxy.sendto(request, ("127.0.0.1", port))
                reply, _ = proxy.recvfrom(768)
                if b"OK PUBLISHED" in reply and not dropped:
                    first_request = request
                    dropped = True
                    continue
                if b"OK PUBLISHED" in reply:
                    self.assertEqual(request, first_request)
                proxy.sendto(reply, client)
                if reply.endswith(b" BYE"):
                    break
        self.assertTrue(dropped)
        self.assertIn("PUBLISHED 2", writer.communicate(timeout=3)[0])
        self.assertEqual(writer.returncode, 0)
        server.terminate()
        self.assertIn("publications=1", server.communicate(timeout=4)[0])

    def test_wait_new_and_rollback(self):
        self.start("WAIT_NEW")
        w, r = self.peer("writer"), self.peer("reader")
        for publish in (True, False):
            w.ask("BEGIN 42")
            r.send("READ 0")
            self.assertEqual(r.ask("READ 0", repeat=True), "WAIT")
            w.ask("STAGE 0")
            if publish:
                w.ask("STAGE 1")
                w.ask("PUBLISH")
            else:
                w.ask("QUIT")
            self.assertTrue(r.reply().startswith("DATA 2 "))

    def test_expired_writer(self):
        self.start("WAIT_NEW")
        w, r = self.peer("writer"), self.peer("reader")
        w.ask("BEGIN 10")
        r.send("READ 1")
        for _ in range(35):
            time.sleep(.2)
            result = r.ask("READ 1", repeat=True)
            if result.startswith("DATA"):
                break
        self.assertEqual(result, "DATA 1 1 5 2 10")
        self.assertEqual(self.peer("writer").ask("BEGIN 10"), "OK BEGIN 2")

    def test_processes_and_shutdown(self):
        server = self.start("READ_OLD")
        def observer():
            p = self.process("observer", "--ops", "0")
            while True:
                line = p.stdout.readline()
                self.assertTrue(line)
                if "STATUS version=" in line:
                    return p
        a, b = observer(), observer()
        b.send_signal(signal.SIGINT)
        b.communicate(timeout=3)
        self.assertEqual(b.returncode, 0)
        b = observer()
        for role, expected in (("writer", "PUBLISHED 2"), ("reader", "DATA 2")):
            p = self.process(role, "--ops", "1")
            self.assertIn(expected, p.communicate(timeout=5)[0])
            self.assertEqual(p.returncode, 0)
        live = [self.process(role, "--ops", "0") for role in ("reader", "writer")]
        for p in live:
            self.assertIn("подключение", p.stdout.readline())
        server.terminate()
        server.communicate(timeout=3)
        for p in [a, b, *live]:
            output = p.communicate(timeout=4)[0]
            self.assertIn("Сервер завершает работу", output)
            self.assertEqual(p.returncode, 0, output)
            if p in (a, b):
                self.assertIn("атомарно опубликована", output)
                self.assertIn("произведение=", output)


if __name__ == "__main__":
    unittest.main(verbosity=2)
