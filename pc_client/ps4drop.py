#!/usr/bin/env python3
"""
PS4 TurboDrop - PC Client, GoldHEN Turbo FTP uploader, and Local Mock Server.
Zero external dependencies (Python 3 standard library only).
"""

import argparse
import ftplib
import http.client
import io
import json
import os
import queue
import shutil
import socket
import sys
import tarfile
import threading
import time
import urllib.parse
from concurrent.futures import ThreadPoolExecutor, as_completed
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Dict, Iterator, List, Optional, Tuple

CHUNK_SIZE = 1024 * 1024  # 1 MB streaming chunks
DEFAULT_HTTP_PORT = 8080
DEFAULT_FTP_PORT = 2121


def fmt_bytes(num: int) -> str:
    val = float(num)
    for unit in ("B", "KB", "MB", "GB", "TB"):
        if val < 1024.0 or unit == "TB":
            return f"{int(val)} B" if unit == "B" else f"{val:.2f} {unit}"
        val /= 1024.0
    return f"{num} B"


def _local_ip() -> str:
    try:
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
            s.connect(("192.0.2.1", 80))
            return s.getsockname()[0]
    except OSError:
        return "127.0.0.1"


def sanitize_rel_path(rel_path: str) -> Optional[str]:
    """Normalize a relative archive path and reject traversal attempts."""
    norm = rel_path.replace("\\", "/").strip("/")
    if not norm:
        return None
    parts = [p for p in norm.split("/") if p and p != "."]
    if not parts or any(p == ".." for p in parts):
        return None
    return "/".join(parts)


class MockPS4Filesystem:
    """Maps virtual PS4 paths (/data, /mnt/usb0) safely onto a local mock directory."""

    def __init__(self, root_dir: Path) -> None:
        self.root_dir = root_dir.resolve()
        self.data_dir = self.root_dir / "data"
        self.usb0_dir = self.root_dir / "mnt" / "usb0"
        self.data_dir.mkdir(parents=True, exist_ok=True)
        self.usb0_dir.mkdir(parents=True, exist_ok=True)

    def resolve(self, virtual_path: str) -> Path:
        clean = "/" + "/".join(
            p for p in virtual_path.replace("\\", "/").split("/") if p and p != "."
        )
        if ".." in clean.split("/"):
            raise ValueError("Path traversal rejected")
        rel = clean.lstrip("/")
        candidate = (self.root_dir / rel).resolve()
        if candidate != self.root_dir and self.root_dir not in candidate.parents:
            raise ValueError("Path escapes mock root")
        return candidate

    def storage_stats(self) -> List[Dict]:
        items = []
        for vpath, label in (
            ("/data", "HDD Interno (/data)"),
            ("/mnt/usb0", "USB 0 (/mnt/usb0)"),
        ):
            target = self.resolve(vpath)
            usage = shutil.disk_usage(target)
            items.append({
                "path": vpath,
                "label": label,
                "free_bytes": usage.free,
                "total_bytes": usage.total,
            })
        return items


def iter_tar_stream(source_dir: Path) -> Tuple[int, Iterator[bytes]]:
    """
    Compute exact USTAR .tar byte length first, then yield chunks without temp files.
    """
    source_dir = source_dir.resolve()
    root_name = source_dir.name
    entries: List[Tuple[str, Path, bool, int, int]] = []
    total_size = 1024  # 2 EOF zero blocks

    def add_entry(arcname: str, path: Path, is_dir: bool) -> None:
        nonlocal total_size
        st = path.stat()
        size = 0 if is_dir else st.st_size
        entries.append((arcname, path, is_dir, size, int(st.st_mtime)))
        total_size += 512
        if not is_dir and size > 0:
            total_size += ((size + 511) // 512) * 512

    add_entry(root_name, source_dir, True)
    for dirpath, dirnames, filenames in os.walk(source_dir):
        dirnames.sort()
        filenames.sort()
        dp = Path(dirpath)
        rel_dir = dp.relative_to(source_dir)
        for d in dirnames:
            arc = f"{root_name}/{rel_dir}/{d}" if str(rel_dir) != "." else f"{root_name}/{d}"
            add_entry(arc, dp / d, True)
        for f in filenames:
            arc = f"{root_name}/{rel_dir}/{f}" if str(rel_dir) != "." else f"{root_name}/{f}"
            add_entry(arc, dp / f, False)

    def generator() -> Iterator[bytes]:
        for arcname, path, is_dir, size, mtime in entries:
            info = tarfile.TarInfo(name=arcname)
            info.type = tarfile.DIRTYPE if is_dir else tarfile.REGTYPE
            info.mode = 0o755 if is_dir else 0o644
            info.size = size
            info.mtime = mtime
            yield info.tobuf(tarfile.USTAR_FORMAT)
            if not is_dir and size > 0:
                with path.open("rb") as fh:
                    remaining = size
                    while remaining > 0:
                        chunk = fh.read(min(CHUNK_SIZE, remaining))
                        if not chunk:
                            break
                        remaining -= len(chunk)
                        yield chunk
                rem = size % 512
                if rem:
                    yield b"\x00" * (512 - rem)
        yield b"\x00" * 1024

    return total_size, generator()


def extract_tar_stream(stream, dest_dir: Path, content_length: int) -> Tuple[int, int]:
    """Read raw USTAR .tar stream from an HTTP request body and write files to disk."""
    dest_dir.mkdir(parents=True, exist_ok=True)
    bytes_read = 0
    files_written = 0

    def read_exact(n: int) -> bytes:
        nonlocal bytes_read
        chunks = []
        need = n
        while need > 0 and bytes_read < content_length:
            to_get = min(need, content_length - bytes_read)
            part = stream.read(to_get)
            if not part:
                break
            chunks.append(part)
            bytes_read += len(part)
            need -= len(part)
        return b"".join(chunks)

    while bytes_read < content_length:
        hdr = read_exact(512)
        if len(hdr) < 512 or hdr == b"\x00" * 512:
            break

        raw_name = hdr[0:100].split(b"\x00", 1)[0].decode("utf-8", errors="replace")
        raw_prefix = hdr[345:500].split(b"\x00", 1)[0].decode("utf-8", errors="replace")
        full_rel = f"{raw_prefix}/{raw_name}" if raw_prefix else raw_name
        safe_rel = sanitize_rel_path(full_rel)

        size_str = hdr[124:136].split(b"\x00", 1)[0].decode("ascii", errors="ignore").strip()
        file_size = int(size_str, 8) if size_str else 0
        typeflag = chr(hdr[156]) if hdr[156] else "0"
        is_dir = typeflag == "5" or full_rel.endswith("/")

        if safe_rel is None:
            # Skip invalid or empty paths safely while advancing stream
            skip = ((file_size + 511) // 512) * 512
            while skip > 0:
                discard = read_exact(min(CHUNK_SIZE, skip))
                if not discard:
                    break
                skip -= len(discard)
            continue

        target = (dest_dir / safe_rel).resolve()
        if dest_dir.resolve() not in target.parents and target != dest_dir.resolve():
            raise ValueError("Archive entry escapes destination directory")

        if is_dir:
            target.mkdir(parents=True, exist_ok=True)
        else:
            target.parent.mkdir(parents=True, exist_ok=True)
            with target.open("wb") as out:
                remaining = file_size
                while remaining > 0:
                    buf = read_exact(min(CHUNK_SIZE, remaining))
                    if not buf:
                        raise IOError("Unexpected EOF inside tar stream")
                    out.write(buf)
                    remaining -= len(buf)
            rem = file_size % 512
            if rem:
                read_exact(512 - rem)
            files_written += 1

    return files_written, bytes_read


def make_mock_handler(fs: MockPS4Filesystem, web_html: bytes, port: int):
    class TurboDropHandler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, format: str, *args) -> None:
            sys.stderr.write(f"[mock] {self.address_string()} - {format % args}\n")

        def _send_json(self, code: int, payload: Dict) -> None:
            body = json.dumps(payload).encode("utf-8")
            self.send_response(code)
            self.send_header("Content-Type", "application/json; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Connection", "close")
            self.end_headers()
            self.wfile.write(body)

        def _query(self) -> Tuple[str, Dict[str, List[str]]]:
            parsed = urllib.parse.urlparse(self.path)
            return parsed.path, urllib.parse.parse_qs(parsed.query)

        def do_GET(self) -> None:
            route, qs = self._query()
            if route == "/":
                self.send_response(200)
                self.send_header("Content-Type", "text/html; charset=utf-8")
                self.send_header("Content-Length", str(len(web_html)))
                self.send_header("Connection", "close")
                self.end_headers()
                self.wfile.write(web_html)
                return

            if route == "/api/status":
                self._send_json(200, {
                    "app": "PS4 TurboDrop (Mock)",
                    "version": "1.0.0",
                    "ip": _local_ip(),
                    "port": port,
                    "sandbox_escaped": True,
                    "default_root": "/data",
                    "storages": fs.storage_stats(),
                })
                return

            if route == "/api/list":
                vpath = qs.get("path", ["/data"])[0]
                try:
                    target = fs.resolve(vpath)
                    if not target.exists() or not target.is_dir():
                        self._send_json(404, {"error": "Carpeta no encontrada"})
                        return
                    entries = []
                    for entry in target.iterdir():
                        try:
                            st = entry.stat()
                            entries.append({
                                "name": entry.name,
                                "is_dir": entry.is_dir(),
                                "size": 0 if entry.is_dir() else st.st_size,
                                "mtime": int(st.st_mtime),
                            })
                        except OSError:
                            continue
                    self._send_json(200, {"path": vpath, "entries": entries})
                except Exception as exc:
                    self._send_json(400, {"error": str(exc)})
                return

            if route == "/api/download":
                vpath = qs.get("path", [""])[0]
                try:
                    target = fs.resolve(vpath)
                    if not target.is_file():
                        self._send_json(404, {"error": "Archivo no encontrado"})
                        return
                    size = target.stat().st_size
                    self.send_response(200)
                    self.send_header("Content-Type", "application/octet-stream")
                    self.send_header("Content-Disposition", f'attachment; filename="{target.name}"')
                    self.send_header("Content-Length", str(size))
                    self.send_header("Connection", "close")
                    self.end_headers()
                    with target.open("rb") as fh:
                        while True:
                            chunk = fh.read(CHUNK_SIZE)
                            if not chunk:
                                break
                            self.wfile.write(chunk)
                except Exception as exc:
                    self._send_json(400, {"error": str(exc)})
                return

            if route == "/api/download-tar":
                vpath = qs.get("path", [""])[0]
                try:
                    target = fs.resolve(vpath)
                    if not target.is_dir():
                        self._send_json(404, {"error": "Carpeta no encontrada"})
                        return
                    total_size, gen = iter_tar_stream(target)
                    self.send_response(200)
                    self.send_header("Content-Type", "application/x-tar")
                    self.send_header("Content-Disposition", f'attachment; filename="{target.name or "ps4"}.tar"')
                    self.send_header("Content-Length", str(total_size))
                    self.send_header("Connection", "close")
                    self.end_headers()
                    for chunk in gen:
                        self.wfile.write(chunk)
                except Exception as exc:
                    self._send_json(400, {"error": str(exc)})
                return

            self._send_json(404, {"error": "Ruta no encontrada"})

        def do_POST(self) -> None:
            route, qs = self._query()
            content_len = int(self.headers.get("Content-Length", "0"))
            t0 = time.monotonic()

            if route == "/api/mkdir":
                vpath = qs.get("path", [""])[0]
                try:
                    target = fs.resolve(vpath)
                    target.mkdir(parents=True, exist_ok=True)
                    self._send_json(200, {"ok": True, "path": vpath})
                except Exception as exc:
                    self._send_json(400, {"error": str(exc)})
                return

            if route == "/api/upload":
                vpath = qs.get("path", ["/data"])[0]
                name = os.path.basename(qs.get("name", ["upload.bin"])[0])
                if not name or name in (".", ".."):
                    self._send_json(400, {"error": "Nombre de archivo inválido"})
                    return
                try:
                    dest_dir = fs.resolve(vpath)
                    dest_dir.mkdir(parents=True, exist_ok=True)
                    target = dest_dir / name
                    written = 0
                    with target.open("wb") as out:
                        remaining = content_len
                        while remaining > 0:
                            chunk = self.rfile.read(min(CHUNK_SIZE, remaining))
                            if not chunk:
                                break
                            out.write(chunk)
                            written += len(chunk)
                            remaining -= len(chunk)
                    elapsed = max(0.001, time.monotonic() - t0)
                    mbps = (written / (1024 * 1024)) / elapsed
                    self._send_json(200, {
                        "ok": True,
                        "bytes": written,
                        "elapsed_ms": int(elapsed * 1000),
                        "mbps": round(mbps, 2),
                    })
                except Exception as exc:
                    self._send_json(400, {"error": str(exc)})
                return

            if route == "/api/upload-tar":
                vpath = qs.get("path", ["/data"])[0]
                try:
                    dest_dir = fs.resolve(vpath)
                    files_count, total_bytes = extract_tar_stream(self.rfile, dest_dir, content_len)
                    elapsed = max(0.001, time.monotonic() - t0)
                    mbps = (total_bytes / (1024 * 1024)) / elapsed
                    self._send_json(200, {
                        "ok": True,
                        "files": files_count,
                        "bytes": total_bytes,
                        "elapsed_ms": int(elapsed * 1000),
                        "mbps": round(mbps, 2),
                    })
                except Exception as exc:
                    self._send_json(400, {"error": str(exc)})
                return

            self._send_json(404, {"error": "Ruta no encontrada"})

        def do_DELETE(self) -> None:
            route, qs = self._query()
            if route != "/api/file":
                self._send_json(404, {"error": "Ruta no encontrada"})
                return
            vpath = qs.get("path", [""])[0]
            try:
                target = fs.resolve(vpath)
                if target in (fs.root_dir, fs.data_dir, fs.usb0_dir):
                    self._send_json(400, {"error": "No se puede borrar el directorio raíz"})
                    return
                if target.is_dir():
                    shutil.rmtree(target)
                elif target.exists():
                    target.unlink()
                else:
                    self._send_json(404, {"error": "No existe"})
                    return
                self._send_json(200, {"ok": True})
            except Exception as exc:
                self._send_json(400, {"error": str(exc)})

    return TurboDropHandler


def run_mock_server(port: int, root: Path) -> None:
    web_path = Path(__file__).resolve().parent.parent / "web" / "index.html"
    web_html = web_path.read_bytes()
    fs = MockPS4Filesystem(root)
    handler = make_mock_handler(fs, web_html, port)
    server = ThreadingHTTPServer(("0.0.0.0", port), handler)
    ip = _local_ip()
    print(f"PS4 TurboDrop Mock listo en:")
    print(f"  Local:   http://127.0.0.1:{port}")
    print(f"  Red LAN: http://{ip}:{port}  (abre esta URL en tu celular)")
    print(f"  Carpeta simulada: {fs.root_dir}")
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        print("\nServidor detenido.")
    finally:
        server.server_close()


def _print_progress(label: str, sent: int, total: int, start_ts: float) -> None:
    elapsed = max(0.001, time.monotonic() - start_ts)
    mbps = (sent / (1024 * 1024)) / elapsed
    pct = (sent / total * 100.0) if total > 0 else 100.0
    sys.stdout.write(f"\r{label}: {pct:5.1f}% ({fmt_bytes(sent)} / {fmt_bytes(total)}) @ {mbps:.2f} MB/s")
    sys.stdout.flush()


def send_to_ps4(host: str, port: int, source: Path, dest_dir: str) -> None:
    source = source.resolve()
    if not source.exists():
        raise FileNotFoundError(f"No existe: {source}")

    conn = http.client.HTTPConnection(host, port, timeout=60)
    t0 = time.monotonic()
    sent = 0

    if source.is_file():
        total = source.stat().st_size
        q = urllib.parse.urlencode({"path": dest_dir, "name": source.name})
        conn.putrequest("POST", f"/api/upload?{q}")
        conn.putheader("Content-Type", "application/octet-stream")
        conn.putheader("Content-Length", str(total))
        conn.endheaders()
        with source.open("rb") as fh:
            while True:
                chunk = fh.read(CHUNK_SIZE)
                if not chunk:
                    break
                conn.send(chunk)
                sent += len(chunk)
                _print_progress(source.name, sent, total, t0)
    else:
        total, gen = iter_tar_stream(source)
        q = urllib.parse.urlencode({"path": dest_dir})
        conn.putrequest("POST", f"/api/upload-tar?{q}")
        conn.putheader("Content-Type", "application/x-tar")
        conn.putheader("Content-Length", str(total))
        conn.endheaders()
        for chunk in gen:
            conn.send(chunk)
            sent += len(chunk)
            _print_progress(f"Turbo .tar ({source.name})", sent, total, t0)

    print()
    resp = conn.getresponse()
    body = resp.read().decode("utf-8", errors="replace")
    conn.close()
    if resp.status >= 300:
        raise RuntimeError(f"Error HTTP {resp.status}: {body}")
    print(f"Respuesta PS4: {body}")


def pull_from_ps4(host: str, port: int, remote_path: str, local_out: Path, is_dir: bool) -> None:
    conn = http.client.HTTPConnection(host, port, timeout=60)
    route = "/api/download-tar" if is_dir else "/api/download"
    q = urllib.parse.urlencode({"path": remote_path})
    conn.request("GET", f"{route}?{q}")
    resp = conn.getresponse()
    if resp.status >= 300:
        err = resp.read().decode("utf-8", errors="replace")
        conn.close()
        raise RuntimeError(f"Error HTTP {resp.status}: {err}")

    total = int(resp.getheader("Content-Length", "0"))
    t0 = time.monotonic()
    got = 0

    if is_dir:
        local_out.mkdir(parents=True, exist_ok=True)
        buf = io.BytesIO()
        while True:
            chunk = resp.read(CHUNK_SIZE)
            if not chunk:
                break
            buf.write(chunk)
            got += len(chunk)
            _print_progress("Descargando .tar", got, total, t0)
        print()
        buf.seek(0)
        with tarfile.open(fileobj=buf, mode="r:") as tf:
            for member in tf.getmembers():
                safe = sanitize_rel_path(member.name)
                if not safe:
                    continue
                target = (local_out / safe).resolve()
                if local_out.resolve() not in target.parents and target != local_out.resolve():
                    continue
                if member.isdir():
                    target.mkdir(parents=True, exist_ok=True)
                elif member.isfile():
                    target.parent.mkdir(parents=True, exist_ok=True)
                    src = tf.extractfile(member)
                    if src:
                        with src, target.open("wb") as out:
                            shutil.copyfileobj(src, out, length=CHUNK_SIZE)
        print(f"Carpeta extraída en {local_out}")
    else:
        out_file = local_out / Path(remote_path).name if local_out.is_dir() else local_out
        out_file.parent.mkdir(parents=True, exist_ok=True)
        with out_file.open("wb") as out:
            while True:
                chunk = resp.read(CHUNK_SIZE)
                if not chunk:
                    break
                out.write(chunk)
                got += len(chunk)
                _print_progress(out_file.name, got, total, t0)
        print(f"\nGuardado en {out_file}")
    conn.close()


def _ftp_ensure_dirs(ftp: ftplib.FTP, remote_dirs: List[str]) -> None:
    created = set()
    for d in sorted(set(remote_dirs), key=lambda x: x.count("/")):
        parts = [p for p in d.split("/") if p]
        curr = ""
        for p in parts:
            curr += "/" + p
            if curr in created:
                continue
            try:
                ftp.mkd(curr)
            except ftplib.error_perm:
                pass
            created.add(curr)


def ftp_turbo_upload(
    host: str,
    port: int,
    source: Path,
    dest_dir: str,
    workers: int = 4,
    user: str = "",
    password: str = "",
) -> None:
    """Parallel high-buffer uploader for GoldHEN built-in FTP server (port 2121)."""
    source = source.resolve()
    if not source.exists():
        raise FileNotFoundError(f"No existe: {source}")

    dest_dir = "/" + dest_dir.strip("/")
    tasks: List[Tuple[Path, str]] = []
    dirs: List[str] = [dest_dir]

    if source.is_file():
        tasks.append((source, f"{dest_dir}/{source.name}"))
    else:
        base_remote = f"{dest_dir}/{source.name}"
        dirs.append(base_remote)
        for dirpath, dirnames, filenames in os.walk(source):
            rel = Path(dirpath).relative_to(source)
            rdir = base_remote if str(rel) == "." else f"{base_remote}/{rel.as_posix()}"
            for d in dirnames:
                dirs.append(f"{rdir}/{d}")
            for f in filenames:
                tasks.append((Path(dirpath) / f, f"{rdir}/{f}"))

    total_bytes = sum(p.stat().st_size for p, _ in tasks)
    print(f"GoldHEN FTP Turbo -> {host}:{port} | {len(tasks)} archivo(s), {fmt_bytes(total_bytes)} | {workers} hilos")

    ftp = ftplib.FTP()
    ftp.connect(host, port, timeout=30)
    ftp.login(user, password)
    _ftp_ensure_dirs(ftp, dirs)
    ftp.quit()

    lock = threading.Lock()
    sent_bytes = 0
    t0 = time.monotonic()

    q_items: queue.Queue = queue.Queue()
    for item in tasks:
        q_items.put(item)

    def worker_fn() -> int:
        nonlocal sent_bytes
        count = 0
        client = ftplib.FTP()
        client.connect(host, port, timeout=60)
        client.login(user, password)
        client.voidcmd("TYPE I")
        try:
            while True:
                try:
                    local_file, remote_file = q_items.get_nowait()
                except queue.Empty:
                    break
                with local_file.open("rb") as fh:
                    def on_block(buf: bytes) -> None:
                        nonlocal sent_bytes
                        with lock:
                            sent_bytes += len(buf)
                            _print_progress("FTP Turbo", sent_bytes, total_bytes, t0)

                    client.storbinary(f"STOR {remote_file}", fh, blocksize=262144, callback=on_block)
                count += 1
        finally:
            try:
                client.quit()
            except Exception:
                client.close()
        return count

    with ThreadPoolExecutor(max_workers=min(workers, max(1, len(tasks)))) as pool:
        futs = [pool.submit(worker_fn) for _ in range(min(workers, max(1, len(tasks))))]
        done_files = sum(f.result() for f in as_completed(futs))

    elapsed = max(0.001, time.monotonic() - t0)
    speed = (total_bytes / (1024 * 1024)) / elapsed
    print(f"\nCompletado: {done_files} archivo(s) en {elapsed:.2f}s @ {speed:.2f} MB/s")


def main() -> None:
    parser = argparse.ArgumentParser(description="PS4 TurboDrop CLI & Local Mock")
    sub = parser.add_subparsers(dest="cmd", required=True)

    p_mock = sub.add_parser("mock", help="Levanta servidor local simulado para probar la Web UI")
    p_mock.add_argument("--port", type=int, default=DEFAULT_HTTP_PORT)
    p_mock.add_argument("--root", type=Path, default=Path("./mock_ps4_fs"))

    p_send = sub.add_parser("send", help="Envía archivo o carpeta (Turbo .tar) al .pkg PS4 TurboDrop")
    p_send.add_argument("host", help="IP de la PS4 (ej. 192.168.1.50)")
    p_send.add_argument("source", type=Path, help="Archivo o carpeta local")
    p_send.add_argument("--port", type=int, default=DEFAULT_HTTP_PORT)
    p_send.add_argument("--dest", default="/data", help="Ruta destino en PS4 (ej. /data o /mnt/usb0)")

    p_pull = sub.add_parser("pull", help="Descarga archivo o carpeta desde PS4 TurboDrop")
    p_pull.add_argument("host", help="IP de la PS4")
    p_pull.add_argument("remote_path", help="Ruta en la PS4 (ej. /data/save.zip)")
    p_pull.add_argument("output", type=Path, help="Archivo o carpeta destino local")
    p_pull.add_argument("--port", type=int, default=DEFAULT_HTTP_PORT)
    p_pull.add_argument("--dir", action="store_true", help="Descargar carpeta completa como .tar")

    p_ftp = sub.add_parser("ftp-turbo", help="Subida paralela rápida al FTP nativo de GoldHEN (puerto 2121)")
    p_ftp.add_argument("host", help="IP de la PS4")
    p_ftp.add_argument("source", type=Path, help="Archivo o carpeta local")
    p_ftp.add_argument("--port", type=int, default=DEFAULT_FTP_PORT)
    p_ftp.add_argument("--dest", default="/data", help="Ruta destino en PS4")
    p_ftp.add_argument("--workers", type=int, default=4, help="Conexiones paralelas (2-6 recomendado)")

    args = parser.parse_args()
    if args.cmd == "mock":
        run_mock_server(args.port, args.root)
    elif args.cmd == "send":
        send_to_ps4(args.host, args.port, args.source, args.dest)
    elif args.cmd == "pull":
        pull_from_ps4(args.host, args.port, args.remote_path, args.output, args.dir)
    elif args.cmd == "ftp-turbo":
        ftp_turbo_upload(args.host, args.port, args.source, args.dest, args.workers)


if __name__ == "__main__":
    main()
