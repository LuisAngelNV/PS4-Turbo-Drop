#!/usr/bin/env python3
"""End-to-end tests for PS4 TurboDrop (Python mock server, CLI client, and compiled C server)."""

import http.client
import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
import unittest
import urllib.parse
from http.server import ThreadingHTTPServer
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "pc_client"))

import ps4drop  # noqa: E402


def free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def http_json(host: str, port: int, method: str, path: str, body: bytes = b""):
    conn = http.client.HTTPConnection(host, port, timeout=10)
    conn.request(method, path, body=body)
    resp = conn.getresponse()
    raw = resp.read()
    conn.close()
    return resp.status, json.loads(raw.decode("utf-8"))


class BaseProtocolTests:
    """Shared tests executed against both Python Mock Server and compiled C Server."""

    host = "127.0.0.1"
    port = 0
    sim_root = Path()

    def test_root_serves_web_ui(self):
        conn = http.client.HTTPConnection(self.host, self.port, timeout=5)
        conn.request("GET", "/")
        resp = conn.getresponse()
        html = resp.read().decode("utf-8")
        conn.close()
        self.assertEqual(resp.status, 200)
        self.assertIn("PS4 TurboDrop", html)
        self.assertIn("buildTarBlob", html)

    def test_status_and_mkdir_and_delete(self):
        status, data = http_json(self.host, self.port, "GET", "/api/status")
        self.assertEqual(status, 200)
        self.assertEqual(data["port"], self.port)

        q = urllib.parse.urlencode({"path": "/data/test_dir/sub"})
        st, res = http_json(self.host, self.port, "POST", f"/api/mkdir?{q}")
        self.assertEqual(st, 200)
        self.assertTrue(res["ok"])
        self.assertTrue((self.sim_root / "data" / "test_dir" / "sub").is_dir())

        q_del = urllib.parse.urlencode({"path": "/data/test_dir"})
        st_del, res_del = http_json(self.host, self.port, "DELETE", f"/api/file?{q_del}")
        self.assertEqual(st_del, 200)
        self.assertTrue(res_del["ok"])
        self.assertFalse((self.sim_root / "data" / "test_dir").exists())

    def test_upload_and_download_large_file(self):
        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / "payload_sample.pkg"
            payload = os.urandom(2 * 1024 * 1024 + 12345)  # ~2 MB random binary
            src.write_bytes(payload)

            ps4drop.send_to_ps4(self.host, self.port, src, "/data/pkgs")
            uploaded = self.sim_root / "data" / "pkgs" / "payload_sample.pkg"
            self.assertTrue(uploaded.is_file())
            self.assertEqual(uploaded.read_bytes(), payload)

            pulled = Path(td) / "pulled.pkg"
            ps4drop.pull_from_ps4(self.host, self.port, "/data/pkgs/payload_sample.pkg", pulled, is_dir=False)
            self.assertEqual(pulled.read_bytes(), payload)

    def test_tar_folder_upload_and_download(self):
        with tempfile.TemporaryDirectory() as td:
            src_dir = Path(td) / "my_roms"
            (src_dir / "nes").mkdir(parents=True)
            (src_dir / "snes" / "usa").mkdir(parents=True)
            (src_dir / "readme.txt").write_text("hola ps4", encoding="utf-8")
            (src_dir / "nes" / "game1.nes").write_bytes(b"\x01\x02\x03" * 500)
            (src_dir / "snes" / "usa" / "game2.sfc").write_bytes(os.urandom(70000))

            ps4drop.send_to_ps4(self.host, self.port, src_dir, "/data/roms")

            dst_base = self.sim_root / "data" / "roms" / "my_roms"
            self.assertEqual((dst_base / "readme.txt").read_text(encoding="utf-8"), "hola ps4")
            self.assertEqual((dst_base / "nes" / "game1.nes").read_bytes(), b"\x01\x02\x03" * 500)
            self.assertEqual(
                (dst_base / "snes" / "usa" / "game2.sfc").read_bytes(),
                (src_dir / "snes" / "usa" / "game2.sfc").read_bytes(),
            )

            out_dir = Path(td) / "restored"
            ps4drop.pull_from_ps4(self.host, self.port, "/data/roms/my_roms", out_dir, is_dir=True)
            self.assertEqual((out_dir / "my_roms" / "readme.txt").read_text(encoding="utf-8"), "hola ps4")
            self.assertEqual(
                (out_dir / "my_roms" / "snes" / "usa" / "game2.sfc").read_bytes(),
                (src_dir / "snes" / "usa" / "game2.sfc").read_bytes(),
            )

    def test_path_traversal_rejected(self):
        q = urllib.parse.urlencode({"path": "/data/../../etc"})
        st, _ = http_json(self.host, self.port, "GET", f"/api/list?{q}")
        self.assertEqual(st, 400)


class TestPythonMockServer(BaseProtocolTests, unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.sim_root = Path(cls.tmp.name)
        cls.port = free_port()
        web_html = (ROOT / "web" / "index.html").read_bytes()
        fs = ps4drop.MockPS4Filesystem(cls.sim_root)
        handler = ps4drop.make_mock_handler(fs, web_html, cls.port)
        cls.httpd = ThreadingHTTPServer(("127.0.0.1", cls.port), handler)
        cls.thread = threading.Thread(target=cls.httpd.serve_forever, daemon=True)
        cls.thread.start()

    @classmethod
    def tearDownClass(cls):
        cls.httpd.shutdown()
        cls.httpd.server_close()
        cls.tmp.cleanup()


class TestCompiledCServer(BaseProtocolTests, unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        c_bin = ROOT / "ps4_app" / "build" / "ps4turbodrop-host"
        if not c_bin.exists():
            raise unittest.SkipTest("ps4turbodrop-host not built")
        cls.tmp = tempfile.TemporaryDirectory()
        cls.sim_root = Path(cls.tmp.name)
        (cls.sim_root / "data").mkdir(parents=True, exist_ok=True)
        (cls.sim_root / "mnt" / "usb0").mkdir(parents=True, exist_ok=True)
        cls.port = free_port()
        cls.proc = subprocess.Popen(
            [str(c_bin), str(cls.port), str(cls.sim_root)],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        # Wait up to 3s for C server socket to listen
        for _ in range(30):
            try:
                with socket.create_connection(("127.0.0.1", cls.port), timeout=0.2):
                    break
            except OSError:
                time.sleep(0.1)

    @classmethod
    def tearDownClass(cls):
        if hasattr(cls, "proc") and cls.proc.poll() is None:
            cls.proc.terminate()
            cls.proc.wait(timeout=3)
        cls.tmp.cleanup()


if __name__ == "__main__":
    unittest.main(verbosity=2)
