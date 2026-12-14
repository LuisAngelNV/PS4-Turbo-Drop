#!/usr/bin/env python3
"""End-to-end tests for PS4 TurboDrop (Python mock server, CLI client, and compiled C server)."""

import hashlib
import http.client
import json
import os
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


def make_fake_pkg_bytes(content_id: str, total_len: int = 4096) -> bytes:
    buf = bytearray(os.urandom(total_len))
    buf[0:4] = b"\x7fCNT"
    cid_bytes = content_id.encode("ascii")[:36]
    buf[0x40 : 0x40 + 36] = cid_bytes.ljust(36, b"\x00")
    return bytes(buf)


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
        self.assertIn("uploadFileResumable", html)
        self.assertIn("cancelUploadBtn", html)
        self.assertIn("batchInstallBtn", html)
        self.assertIn("pkgSortPriority", html)
        self.assertIn("/api/install-status", html)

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

    def test_upload_and_download_large_file_with_resume_and_sha256(self):
        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / "big_backup.bin"
            payload = os.urandom(1536 * 1024 + 321)  # ~1.5 MB
            src.write_bytes(payload)
            expected_sha = hashlib.sha256(payload).hexdigest()

            # Simulate interrupted upload after first 512 KB slice
            first_chunk = payload[: 512 * 1024]
            q_part = urllib.parse.urlencode({
                "path": "/data/backups",
                "name": "big_backup.bin",
                "offset": "0",
                "total": str(len(payload)),
            })
            st_p, res_p = http_json(self.host, self.port, "POST", f"/api/upload?{q_part}", body=first_chunk)
            self.assertEqual(st_p, 200)
            self.assertFalse(res_p["completed"])

            q_st = urllib.parse.urlencode({"path": "/data/backups", "name": "big_backup.bin"})
            st_u, res_u = http_json(self.host, self.port, "GET", f"/api/upload-status?{q_st}")
            self.assertEqual(st_u, 200)
            self.assertEqual(res_u["part_size"], 512 * 1024)
            self.assertEqual(res_u["total_size"], len(payload))

            # Resume remaining slices with SHA-256 verification
            res_fin = ps4drop.send_to_ps4(
                self.host,
                self.port,
                src,
                "/data/backups",
                resume=True,
                verify=True,
                slice_size=512 * 1024,
            )
            self.assertTrue(res_fin["completed"])
            self.assertEqual(res_fin["sha256"], expected_sha)

            uploaded = self.sim_root / "data" / "backups" / "big_backup.bin"
            self.assertTrue(uploaded.is_file())
            self.assertEqual(uploaded.read_bytes(), payload)
            self.assertFalse((self.sim_root / "data" / "backups" / "big_backup.bin.part").exists())

            # Verify /api/checksum endpoint
            q_chk = urllib.parse.urlencode({"path": "/data/backups/big_backup.bin"})
            st_c, res_c = http_json(self.host, self.port, "GET", f"/api/checksum?{q_chk}")
            self.assertEqual(st_c, 200)
            self.assertEqual(res_c["sha256"], expected_sha)

            # Simulate interrupted local download and resume with HTTP Range
            pulled = Path(td) / "pulled.bin"
            pulled.write_bytes(payload[: 400 * 1024])
            ps4drop.pull_from_ps4(
                self.host,
                self.port,
                "/data/backups/big_backup.bin",
                pulled,
                is_dir=False,
                resume=True,
            )
            self.assertEqual(pulled.read_bytes(), payload)

    def test_pkg_autoinstall_and_direct_install_endpoint(self):
        with tempfile.TemporaryDirectory() as td:
            pkg_file = Path(td) / "demo_homebrew.pkg"
            pkg_bytes = make_fake_pkg_bytes("IV0000-TDRO99999_00-DEMOPKG000000001", 8192)
            pkg_file.write_bytes(pkg_bytes)

            res = ps4drop.send_to_ps4(
                self.host,
                self.port,
                pkg_file,
                "/data/pkg",
                resume=False,
                autoinstall=True,
            )
            self.assertTrue(res["completed"])
            self.assertTrue(res["install_attempted"])
            self.assertTrue(res["install_ok"])

            q_url = urllib.parse.urlencode({
                "target": "http://192.168.1.100:8090/demo_homebrew.pkg",
                "content_id": "IV0000-TDRO99999_00-DEMOPKG000000001",
                "size": str(len(pkg_bytes)),
            })
            st_i, res_i = http_json(self.host, self.port, "POST", f"/api/install-pkg?{q_url}")
            self.assertEqual(st_i, 200)
            self.assertTrue(res_i["ok"])

            # Verify live /api/install-status polling + optional delete_after on local PKG
            q_loc = urllib.parse.urlencode({
                "target": "/data/pkg/demo_homebrew.pkg",
                "delete_after": "1",
            })
            st_l, res_l = http_json(self.host, self.port, "POST", f"/api/install-pkg?{q_loc}")
            self.assertEqual(st_l, 200)
            self.assertTrue(res_l["ok"])
            tid = res_l["task_id"]

            st_p1, res_p1 = http_json(self.host, self.port, "GET", f"/api/install-status?task_id={tid}")
            self.assertEqual(st_p1, 200)
            self.assertEqual(res_p1["percent"], 50)
            self.assertTrue(res_p1["active"])
            self.assertFalse(res_p1["completed"])

            st_p2, res_p2 = http_json(self.host, self.port, "GET", f"/api/install-status?task_id={tid}")
            self.assertEqual(st_p2, 200)
            self.assertEqual(res_p2["percent"], 100)
            self.assertTrue(res_p2["completed"])
            self.assertTrue(res_p2["deleted"])
            self.assertFalse((self.sim_root / "data" / "pkg" / "demo_homebrew.pkg").exists())

            # Verify >8 sequential/tracked queue tasks (up to 64) are retained without overwriting
            task_ids = []
            for idx in range(12):
                pkg_name = f"dlc_pack_{idx:02d}.pkg"
                (self.sim_root / "data" / "pkg" / pkg_name).write_bytes(
                    make_fake_pkg_bytes(f"IV0000-TDRO99999_00-DLC{idx:013d}")
                )
                q_item = urllib.parse.urlencode({"target": f"/data/pkg/{pkg_name}"})
                st_q, res_q = http_json(self.host, self.port, "POST", f"/api/install-pkg?{q_item}")
                self.assertEqual(st_q, 200)
                task_ids.append((res_q["task_id"], pkg_name))

            for q_tid, _ in task_ids:
                st_q1, res_q1 = http_json(self.host, self.port, "GET", f"/api/install-status?task_id={q_tid}")
                self.assertEqual(st_q1, 200)
                self.assertEqual(res_q1["percent"], 50)
                self.assertTrue(res_q1["active"])
                st_q2, res_q2 = http_json(self.host, self.port, "GET", f"/api/install-status?task_id={q_tid}")
                self.assertEqual(st_q2, 200)
                self.assertEqual(res_q2["percent"], 100)
                self.assertTrue(res_q2["completed"])

    def test_web_ui_contains_pkg_queue_controls(self):
        conn = http.client.HTTPConnection(self.host, self.port, timeout=10)
        conn.request("GET", "/")
        resp = conn.getresponse()
        html = resp.read().decode("utf-8")
        conn.close()
        self.assertEqual(resp.status, 200)
        self.assertIn('id="queueBox"', html)
        self.assertIn('id="pkgSelectAllChk"', html)
        self.assertIn("QUEUE_SETTLE_DELAY_MS", html)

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
