#!/usr/bin/env python3
"""
PS4 TurboDrop - PC Client, Direct PKG Installer Server, GoldHEN Turbo FTP, and Local Mock Server.
Zero external dependencies (Python 3 standard library only).
"""

import argparse
import ftplib
import hashlib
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

CHUNK_SIZE = 1024 * 1024          # 1 MB socket/disk streaming buffer
UPLOAD_SLICE_SIZE = 32 * 1024 * 1024  # 32 MB resumable HTTP slice size
MAX_UPLOAD_RETRIES = 5
DEFAULT_HTTP_PORT = 8080
DEFAULT_FTP_PORT = 2121
DEFAULT_SERVE_PORT = 8090


def fmt_bytes(num: int) -> str:
    val = float(num)
    for unit in ("B", "KB", "MB", "GB", "TB"):
        if val < 1024.0 or unit == "TB":
            return f"{int(val)} B" if unit == "B" else f"{val:.2f} {unit}"
        val /= 1024.0
    return f"{num} B"


def _local_ip(target_host: Optional[str] = None) -> str:
    try:
        probe = target_host or "192.0.2.1"
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
            s.connect((probe, 80))
            return s.getsockname()[0]
    except OSError:
        return "127.0.0.1"


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        while True:
            buf = fh.read(CHUNK_SIZE)
            if not buf:
                break
            h.update(buf)
    return h.hexdigest()


def read_pkg_header(pkg_path: Path) -> Tuple[str, int]:
    """Validate PS4 PKG magic (\\x7fCNT) and extract 36-byte Content ID at offset 0x40."""
    size = pkg_path.stat().st_size
    with pkg_path.open("rb") as fh:
        hdr = fh.read(0x68)
    if len(hdr) < 0x68 or hdr[0:4] != b"\x7fCNT":
        raise ValueError(f"{pkg_path.name} no tiene cabecera PS4 PKG valida (\\x7fCNT)")
    raw_cid = hdr[0x40:0x64].split(b"\x00", 1)[0]
    cid = raw_cid.decode("ascii", errors="ignore").strip()
    if not cid:
        raise ValueError("No se pudo leer CONTENT_ID del .pkg")
    return cid, size


def sanitize_rel_path(rel_path: str) -> Optional[str]:
    """Normalize a relative archive path and reject traversal attempts."""
    norm = rel_path.replace("\\", "/").strip("/")
    if not norm:
        return None
    parts = [p for p in norm.split("/") if p and p != "."]
    if not parts or any(p == ".." for p in parts):
        return None
    return "/".join(parts)


def parse_range_header(range_hdr: Optional[str], file_size: int) -> Optional[Tuple[int, int]]:
    if not range_hdr or not range_hdr.startswith("bytes="):
        return None
    spec = range_hdr[6:].split(",", 1)[0].strip()
    if "-" not in spec or file_size == 0:
        raise ValueError("Rango invalido")
    left, right = spec.split("-", 1)
    if left == "":
        suffix = int(right)
        if suffix <= 0:
            raise ValueError("Rango invalido")
        start = max(0, file_size - suffix)
        end = file_size - 1
    else:
        start = int(left)
        end = int(right) if right else (file_size - 1)
        if start >= file_size or end < start:
            raise ValueError("Rango fuera de limite")
        end = min(end, file_size - 1)
    return start, end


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
    """Compute exact USTAR .tar byte length first, then yield chunks without temp files."""
    source_dir = source_dir.resolve()
    root_name = source_dir.name
    entries: List[Tuple[str, Path, bool, int, int]] = []
    total_size = 1024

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
    install_tasks: Dict[int, Dict] = {}
    install_lock = threading.Lock()
    next_task_id = [1]

    def register_mock_task(local_path: Optional[Path], size_val: int, delete_after: bool) -> int:
        with install_lock:
            tid = next_task_id[0]
            next_task_id[0] += 1
            install_tasks[tid] = {
                "path": local_path,
                "size": size_val,
                "delete_after": delete_after,
                "polls": 0,
                "deleted": False,
            }
            return tid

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
                    "version": "1.2.0",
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
                        if entry.name.endswith(".part.meta"):
                            continue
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

            if route == "/api/upload-status":
                vpath = qs.get("path", ["/data"])[0]
                name = os.path.basename(qs.get("name", [""])[0])
                if not name or name in (".", ".."):
                    self._send_json(400, {"error": "Nombre de archivo invalido"})
                    return
                try:
                    dest_dir = fs.resolve(vpath)
                    final_p = dest_dir / name
                    part_p = dest_dir / f"{name}.part"
                    meta_p = dest_dir / f"{name}.part.meta"
                    exists_final = final_p.is_file()
                    final_size = final_p.stat().st_size if exists_final else 0
                    part_size = part_p.stat().st_size if part_p.is_file() else 0
                    total_size = int(meta_p.read_text().strip()) if meta_p.is_file() else 0
                    self._send_json(200, {
                        "exists_final": exists_final,
                        "final_size": final_size,
                        "part_size": part_size,
                        "total_size": total_size,
                    })
                except Exception as exc:
                    self._send_json(400, {"error": str(exc)})
                return

            if route == "/api/install-status":
                tid_str = qs.get("task_id", [""])[0]
                if not tid_str:
                    self._send_json(400, {"error": "Falta task_id"})
                    return
                try:
                    tid = int(tid_str)
                except ValueError:
                    self._send_json(400, {"error": "task_id invalido"})
                    return
                with install_lock:
                    info = install_tasks.get(tid)
                    if not info:
                        self._send_json(200, {
                            "ok": True,
                            "task_id": tid,
                            "active": False,
                            "completed": True,
                            "failed": False,
                            "deleted": False,
                            "percent": 100,
                            "preparing_pct": 100,
                            "copy_pct": 100,
                            "error_code": 0,
                            "transferred": 0,
                            "total": 0,
                            "error": "",
                        })
                        return
                    info["polls"] += 1
                    sz = info["size"]
                    if info["polls"] == 1:
                        self._send_json(200, {
                            "ok": True,
                            "task_id": tid,
                            "active": True,
                            "completed": False,
                            "failed": False,
                            "deleted": False,
                            "percent": 50,
                            "preparing_pct": 100,
                            "copy_pct": 50,
                            "error_code": 0,
                            "transferred": sz // 2,
                            "total": sz,
                            "error": "",
                        })
                    else:
                        if info["delete_after"] and info["path"] is not None and not info["deleted"]:
                            try:
                                info["path"].unlink(missing_ok=True)
                                info["deleted"] = True
                            except OSError:
                                pass
                        self._send_json(200, {
                            "ok": True,
                            "task_id": tid,
                            "active": False,
                            "completed": True,
                            "failed": False,
                            "deleted": info["deleted"],
                            "percent": 100,
                            "preparing_pct": 100,
                            "copy_pct": 100,
                            "error_code": 0,
                            "transferred": sz,
                            "total": sz,
                            "error": "",
                        })
                return

            if route == "/api/checksum":
                vpath = qs.get("path", [""])[0]
                try:
                    target = fs.resolve(vpath)
                    if not target.is_file():
                        self._send_json(404, {"error": "Archivo no encontrado"})
                        return
                    self._send_json(200, {
                        "ok": True,
                        "path": vpath,
                        "size": target.stat().st_size,
                        "sha256": sha256_file(target),
                    })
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
                    try:
                        rng = parse_range_header(self.headers.get("Range"), size)
                    except ValueError:
                        self._send_json(416, {"error": "Rango invalido"})
                        return

                    if rng is not None:
                        start, end = rng
                        send_len = end - start + 1
                        self.send_response(206)
                        self.send_header("Content-Range", f"bytes {start}-{end}/{size}")
                    else:
                        start, send_len = 0, size
                        self.send_response(200)

                    self.send_header("Content-Type", "application/octet-stream")
                    self.send_header("Accept-Ranges", "bytes")
                    self.send_header("Content-Disposition", f'attachment; filename="{target.name}"')
                    self.send_header("Content-Length", str(send_len))
                    self.send_header("Connection", "close")
                    self.end_headers()
                    with target.open("rb") as fh:
                        fh.seek(start)
                        left = send_len
                        while left > 0:
                            chunk = fh.read(min(CHUNK_SIZE, left))
                            if not chunk:
                                break
                            self.wfile.write(chunk)
                            left -= len(chunk)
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

            if route == "/api/install-pkg":
                target_val = qs.get("target", [""])[0]
                del_after = qs.get("delete_after", ["0"])[0] in ("1", "true")
                if not target_val:
                    self._send_json(400, {"error": "Falta parametro target"})
                    return
                local_pkg: Optional[Path] = None
                pkg_sz = 0
                if target_val.startswith("/"):
                    try:
                        local_pkg = fs.resolve(target_val)
                        _, pkg_sz = read_pkg_header(local_pkg)
                    except Exception as exc:
                        self._send_json(500, {"error": str(exc)})
                        return
                elif not (target_val.startswith("http://") or target_val.startswith("https://")):
                    self._send_json(400, {"error": "Ruta o URL invalida"})
                    return
                else:
                    pkg_sz = int(qs.get("size", ["0"])[0] or 0)
                tid = register_mock_task(local_pkg, pkg_sz, del_after)
                self._send_json(200, {"ok": True, "task_id": tid})
                return

            if route == "/api/upload":
                vpath = qs.get("path", ["/data"])[0]
                name = os.path.basename(qs.get("name", ["upload.bin"])[0])
                offset = int(qs.get("offset", ["0"])[0])
                total = int(qs.get("total", ["0"])[0])
                expected_sha = qs.get("sha256", [""])[0].strip().lower()
                autoinstall = qs.get("autoinstall", ["0"])[0] in ("1", "true")
                del_after = qs.get("delete_after", ["0"])[0] in ("1", "true")
                if not name or name in (".", ".."):
                    self._send_json(400, {"error": "Nombre de archivo inválido"})
                    return
                try:
                    dest_dir = fs.resolve(vpath)
                    dest_dir.mkdir(parents=True, exist_ok=True)
                    final_p = dest_dir / name
                    part_p = dest_dir / f"{name}.part"
                    meta_p = dest_dir / f"{name}.part.meta"
                    chunked = total > 0
                    write_p = part_p if chunked else final_p

                    if chunked and offset > 0:
                        if not part_p.is_file() or part_p.stat().st_size < offset:
                            self._send_json(409, {"error": "Offset excede tamano parcial"})
                            return

                    mode = "wb" if (not chunked or offset == 0) else "r+b"
                    written = 0
                    with write_p.open(mode) as out:
                        if chunked and offset > 0:
                            out.seek(offset)
                        remaining = content_len
                        while remaining > 0:
                            chunk = self.rfile.read(min(CHUNK_SIZE, remaining))
                            if not chunk:
                                break
                            out.write(chunk)
                            written += len(chunk)
                            remaining -= len(chunk)

                    if chunked:
                        meta_p.write_text(f"{total}\n", encoding="utf-8")

                    completed = (not chunked) or (offset + written >= total)
                    actual_sha = ""
                    if completed and expected_sha:
                        actual_sha = sha256_file(write_p)
                        if actual_sha != expected_sha:
                            self._send_json(422, {"error": "SHA-256 no coincide"})
                            return

                    if chunked and completed:
                        write_p.replace(final_p)
                        meta_p.unlink(missing_ok=True)

                    install_attempted = False
                    install_ok = False
                    install_err = ""
                    task_id = -1
                    if completed and autoinstall and name.lower().endswith(".pkg"):
                        install_attempted = True
                        try:
                            _, pkg_sz = read_pkg_header(final_p)
                            install_ok = True
                            task_id = register_mock_task(final_p, pkg_sz, del_after)
                        except Exception as exc:
                            install_err = str(exc)

                    elapsed = max(0.001, time.monotonic() - t0)
                    mbps = (written / (1024 * 1024)) / elapsed
                    self._send_json(200, {
                        "ok": True,
                        "completed": completed,
                        "offset": offset + written,
                        "bytes": written,
                        "total": total if chunked else written,
                        "elapsed_ms": int(elapsed * 1000),
                        "mbps": round(mbps, 2),
                        "sha256": actual_sha,
                        "install_attempted": install_attempted,
                        "install_ok": install_ok,
                        "task_id": task_id,
                        "install_error": install_err,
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
            if route == "/api/upload-part":
                vpath = qs.get("path", ["/data"])[0]
                name = os.path.basename(qs.get("name", [""])[0])
                try:
                    dest_dir = fs.resolve(vpath)
                    (dest_dir / f"{name}.part").unlink(missing_ok=True)
                    (dest_dir / f"{name}.part.meta").unlink(missing_ok=True)
                    self._send_json(200, {"ok": True})
                except Exception as exc:
                    self._send_json(400, {"error": str(exc)})
                return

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
    print("PS4 TurboDrop Mock listo en:")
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


def _http_json(host: str, port: int, method: str, path: str) -> Tuple[int, Dict]:
    conn = http.client.HTTPConnection(host, port, timeout=60)
    conn.request(method, path)
    resp = conn.getresponse()
    raw = resp.read().decode("utf-8", errors="replace")
    conn.close()
    return resp.status, json.loads(raw or "{}")


def send_to_ps4(
    host: str,
    port: int,
    source: Path,
    dest_dir: str,
    resume: bool = True,
    verify: bool = False,
    autoinstall: bool = False,
    slice_size: int = UPLOAD_SLICE_SIZE,
) -> Dict:
    source = source.resolve()
    if not source.exists():
        raise FileNotFoundError(f"No existe: {source}")

    if source.is_dir():
        conn = http.client.HTTPConnection(host, port, timeout=60)
        t0 = time.monotonic()
        sent = 0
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
        return json.loads(body or "{}")

    total = source.stat().st_size
    expected_sha = ""
    if verify:
        print(f"Calculando SHA-256 local de {source.name}...")
        expected_sha = sha256_file(source)

    offset = 0
    if resume and total > 0:
        q_st = urllib.parse.urlencode({"path": dest_dir, "name": source.name})
        st_code, st_data = _http_json(host, port, "GET", f"/api/upload-status?{q_st}")
        if st_code == 200 and st_data.get("part_size", 0) > 0 and st_data.get("total_size") == total:
            part_sz = int(st_data["part_size"])
            if 0 < part_sz < total:
                offset = part_sz
                print(f"Reanudando {source.name} desde {fmt_bytes(offset)} / {fmt_bytes(total)}")
    elif not resume and total > 0:
        q_del = urllib.parse.urlencode({"path": dest_dir, "name": source.name})
        _http_json(host, port, "DELETE", f"/api/upload-part?{q_del}")

    if total == 0:
        conn = http.client.HTTPConnection(host, port, timeout=60)
        q = urllib.parse.urlencode({"path": dest_dir, "name": source.name})
        conn.putrequest("POST", f"/api/upload?{q}")
        conn.putheader("Content-Length", "0")
        conn.endheaders()
        resp = conn.getresponse()
        body = resp.read().decode("utf-8", errors="replace")
        conn.close()
        return json.loads(body or "{}")

    t0 = time.monotonic()
    start_offset = offset
    last_data: Dict = {}

    with source.open("rb") as fh:
        while offset < total:
            cur_slice = min(slice_size, total - offset)
            is_last = (offset + cur_slice >= total)
            params = {
                "path": dest_dir,
                "name": source.name,
                "offset": str(offset),
                "total": str(total),
            }
            if is_last and expected_sha:
                params["sha256"] = expected_sha
            if is_last and autoinstall:
                params["autoinstall"] = "1"
            q = urllib.parse.urlencode(params)

            attempt = 0
            while True:
                conn = None
                try:
                    fh.seek(offset)
                    conn = http.client.HTTPConnection(host, port, timeout=120)
                    conn.putrequest("POST", f"/api/upload?{q}")
                    conn.putheader("Content-Type", "application/octet-stream")
                    conn.putheader("Content-Length", str(cur_slice))
                    conn.endheaders()

                    left = cur_slice
                    sent_in_slice = 0
                    while left > 0:
                        chunk = fh.read(min(CHUNK_SIZE, left))
                        if not chunk:
                            break
                        conn.send(chunk)
                        sent_in_slice += len(chunk)
                        left -= len(chunk)
                        _print_progress(
                            source.name,
                            (offset + sent_in_slice) - start_offset,
                            total - start_offset,
                            t0,
                        )
                    resp = conn.getresponse()
                    body = resp.read().decode("utf-8", errors="replace")
                    conn.close()
                    if resp.status >= 300:
                        raise RuntimeError(f"Error HTTP {resp.status}: {body}")
                    last_data = json.loads(body or "{}")
                    break
                except (OSError, http.client.HTTPException) as exc:
                    if conn:
                        conn.close()
                    attempt += 1
                    if attempt > MAX_UPLOAD_RETRIES:
                        raise RuntimeError(f"Fallo tras {MAX_UPLOAD_RETRIES} reintentos: {exc}") from exc
                    wait_s = min(8, attempt * 2)
                    print(f"\nCorte de red @ {fmt_bytes(offset)} ({exc}). Reintentando en {wait_s}s...")
                    time.sleep(wait_s)
            offset += cur_slice

    print()
    print(f"Respuesta PS4: {json.dumps(last_data)}")
    return last_data


def pull_from_ps4(
    host: str,
    port: int,
    remote_path: str,
    local_out: Path,
    is_dir: bool,
    resume: bool = True,
) -> None:
    conn = http.client.HTTPConnection(host, port, timeout=60)
    route = "/api/download-tar" if is_dir else "/api/download"
    q = urllib.parse.urlencode({"path": remote_path})

    if is_dir:
        conn.request("GET", f"{route}?{q}")
        resp = conn.getresponse()
        if resp.status >= 300:
            err = resp.read().decode("utf-8", errors="replace")
            conn.close()
            raise RuntimeError(f"Error HTTP {resp.status}: {err}")
        total = int(resp.getheader("Content-Length", "0"))
        t0 = time.monotonic()
        got = 0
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
        conn.close()
        return

    out_file = local_out / Path(remote_path).name if local_out.is_dir() else local_out
    out_file.parent.mkdir(parents=True, exist_ok=True)
    existing = out_file.stat().st_size if (resume and out_file.is_file()) else 0

    headers = {}
    if existing > 0:
        headers["Range"] = f"bytes={existing}-"

    conn.request("GET", f"{route}?{q}", headers=headers)
    resp = conn.getresponse()
    if resp.status == 416 and existing > 0:
        conn.close()
        print(f"Archivo ya completo localmente: {out_file}")
        return
    if resp.status >= 300:
        err = resp.read().decode("utf-8", errors="replace")
        conn.close()
        raise RuntimeError(f"Error HTTP {resp.status}: {err}")

    is_partial = (resp.status == 206)
    part_len = int(resp.getheader("Content-Length", "0"))
    total_display = existing + part_len if is_partial else part_len
    mode = "ab" if is_partial else "wb"
    got = existing if is_partial else 0
    if is_partial:
        print(f"Reanudando descarga desde {fmt_bytes(existing)} / {fmt_bytes(total_display)}")

    t0 = time.monotonic()
    with out_file.open(mode) as out:
        while True:
            chunk = resp.read(CHUNK_SIZE)
            if not chunk:
                break
            out.write(chunk)
            got += len(chunk)
            _print_progress(out_file.name, got, total_display, t0)
    print(f"\nGuardado en {out_file}")
    conn.close()


def direct_install_pkg(host: str, ps4_port: int, pkg_path: Path, serve_port: int = DEFAULT_SERVE_PORT) -> None:
    """Serve a local .pkg via Range-capable HTTP and trigger direct PS4 BGFT install without copying."""
    pkg_path = pkg_path.resolve()
    if not pkg_path.is_file():
        raise FileNotFoundError(f"No existe: {pkg_path}")

    content_id, pkg_size = read_pkg_header(pkg_path)
    pc_ip = _local_ip(host)
    served_url = f"http://{pc_ip}:{serve_port}/{urllib.parse.quote(pkg_path.name)}"

    stats = {"sent": 0, "done": threading.Event(), "t0": time.monotonic()}

    class PkgRangeHandler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, format: str, *args) -> None:
            pass

        def _send_head_or_get(self, send_body: bool) -> None:
            try:
                rng = parse_range_header(self.headers.get("Range"), pkg_size)
            except ValueError:
                self.send_response(416)
                self.send_header("Content-Length", "0")
                self.end_headers()
                return

            if rng is not None:
                start, end = rng
                length = end - start + 1
                self.send_response(206)
                self.send_header("Content-Range", f"bytes {start}-{end}/{pkg_size}")
            else:
                start, end = 0, pkg_size - 1
                length = pkg_size
                self.send_response(200)

            self.send_header("Content-Type", "application/octet-stream")
            self.send_header("Accept-Ranges", "bytes")
            self.send_header("Content-Length", str(length))
            self.send_header("Connection", "close")
            self.end_headers()

            if not send_body:
                return

            with pkg_path.open("rb") as fh:
                fh.seek(start)
                left = length
                while left > 0:
                    buf = fh.read(min(CHUNK_SIZE, left))
                    if not buf:
                        break
                    self.wfile.write(buf)
                    left -= len(buf)
                    stats["sent"] += len(buf)
                    _print_progress(f"Direct Install ({pkg_path.name})", min(stats["sent"], pkg_size), pkg_size, stats["t0"])
            if end >= pkg_size - 1:
                stats["done"].set()

        def do_HEAD(self) -> None:
            self._send_head_or_get(False)

        def do_GET(self) -> None:
            self._send_head_or_get(True)

    httpd = ThreadingHTTPServer(("0.0.0.0", serve_port), PkgRangeHandler)
    actual_port = httpd.server_address[1]
    served_url = f"http://{pc_ip}:{actual_port}/{urllib.parse.quote(pkg_path.name)}"
    srv_thread = threading.Thread(target=httpd.serve_forever, daemon=True)
    srv_thread.start()

    print(f"PKG: {pkg_path.name} ({fmt_bytes(pkg_size)}) | Content-ID: {content_id}")
    print(f"Sirviendo en {served_url} -> enviando orden de instalacion a PS4 ({host}:{ps4_port})...")

    try:
        q = urllib.parse.urlencode({
            "target": served_url,
            "content_id": content_id,
            "title": pkg_path.stem,
            "size": str(pkg_size),
        })
        code, data = _http_json(host, ps4_port, "POST", f"/api/install-pkg?{q}")
        if code >= 300:
            raise RuntimeError(f"PS4 rechazo instalacion (HTTP {code}): {data}")
        print(f"Instalacion iniciada en PS4 (task_id={data.get('task_id')}). Manteniendo servidor activo (Ctrl+C para salir)...")
        while not stats["done"].is_set():
            time.sleep(0.5)
        print("\nTransferencia directa completada por la PS4.")
    except KeyboardInterrupt:
        print("\nServidor detenido por usuario.")
    finally:
        httpd.shutdown()
        httpd.server_close()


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

    p_send = sub.add_parser("send", help="Envia archivo (reanudable) o carpeta (Turbo .tar) al .pkg PS4 TurboDrop")
    p_send.add_argument("host", help="IP de la PS4 (ej. 192.168.1.50)")
    p_send.add_argument("source", type=Path, help="Archivo o carpeta local")
    p_send.add_argument("--port", type=int, default=DEFAULT_HTTP_PORT)
    p_send.add_argument("--dest", default="/data", help="Ruta destino en PS4 (ej. /data o /mnt/usb0)")
    p_send.add_argument("--no-resume", action="store_true", help="Reinicia subida desde cero si habia un .part")
    p_send.add_argument("--verify", action="store_true", help="Verifica SHA-256 al terminar de subir")
    p_send.add_argument("--autoinstall", action="store_true", help="Si es .pkg, lo instala automaticamente al terminar")

    p_inst = sub.add_parser("install", help="Instala un .pkg directo en PS4 por HTTP sin copiarlo a /data primero")
    p_inst.add_argument("host", help="IP de la PS4")
    p_inst.add_argument("pkg_file", type=Path, help="Ruta local al archivo .pkg")
    p_inst.add_argument("--port", type=int, default=DEFAULT_HTTP_PORT)
    p_inst.add_argument("--serve-port", type=int, default=DEFAULT_SERVE_PORT)

    p_pull = sub.add_parser("pull", help="Descarga archivo (reanudable) o carpeta desde PS4 TurboDrop")
    p_pull.add_argument("host", help="IP de la PS4")
    p_pull.add_argument("remote_path", help="Ruta en la PS4 (ej. /data/save.zip)")
    p_pull.add_argument("output", type=Path, help="Archivo o carpeta destino local")
    p_pull.add_argument("--port", type=int, default=DEFAULT_HTTP_PORT)
    p_pull.add_argument("--dir", action="store_true", help="Descargar carpeta completa como .tar")
    p_pull.add_argument("--no-resume", action="store_true", help="Sobrescribe archivo local desde cero")

    p_ftp = sub.add_parser("ftp-turbo", help="Subida paralela rapida al FTP nativo de GoldHEN (puerto 2121)")
    p_ftp.add_argument("host", help="IP de la PS4")
    p_ftp.add_argument("source", type=Path, help="Archivo o carpeta local")
    p_ftp.add_argument("--port", type=int, default=DEFAULT_FTP_PORT)
    p_ftp.add_argument("--dest", default="/data", help="Ruta destino en PS4")
    p_ftp.add_argument("--workers", type=int, default=4, help="Conexiones paralelas (2-6 recomendado)")

    args = parser.parse_args()
    if args.cmd == "mock":
        run_mock_server(args.port, args.root)
    elif args.cmd == "send":
        send_to_ps4(
            args.host,
            args.port,
            args.source,
            args.dest,
            resume=not args.no_resume,
            verify=args.verify,
            autoinstall=args.autoinstall,
        )
    elif args.cmd == "install":
        direct_install_pkg(args.host, args.port, args.pkg_file, args.serve_port)
    elif args.cmd == "pull":
        pull_from_ps4(args.host, args.port, args.remote_path, args.output, args.dir, resume=not args.no_resume)
    elif args.cmd == "ftp-turbo":
        ftp_turbo_upload(args.host, args.port, args.source, args.dest, args.workers)


if __name__ == "__main__":
    main()
