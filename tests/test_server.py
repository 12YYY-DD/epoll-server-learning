#!/usr/bin/env python3
"""
HTTP/1.1 服务器全场景底层 Socket 自动化测试套件（零第三方依赖）

覆盖网络层边界 + HTTP 协议状态机 + 路由 + 静态文件与安全防护（共 15 项 + 可选超时项）：
 1. 静态首页 GET / 与 CSS MIME 类型校验
 2. 动态 API GET /api/health 与 GET /api/stats 实时指标 JSON 校验
 3. HEAD 请求校验（保留 Content-Length 但无响应体）
 4. POST /api/echo 请求体 Body + URL Query（含 %XX 解码）校验
 5. TCP 半包 / 拆包（拆分请求行、Header、\\r\\n\\r\\n 及 POST Body）
 6. TCP 粘包 / HTTP 流水线保序性校验（同连接连发多条不同路由请求，验证响应严格按序返回）
 7. Keep-Alive 长连接复用与 Connection: close / HTTP/1.0 短连接发完即断
 8. 404 Not Found 与 405 Method Not Allowed（含 Allow 头）规范校验
 9. 畸形请求 400 Bad Request、超长 Body 413 Payload Too Large、非法版本 505 校验
10. 安全防护：目录穿越攻击（/../、/%2e%2e/、/../../etc/passwd）必须拦截返回 403
11. 多客户端高并发（40 连接 × 3 请求混合 GET/POST）
12. 异常 RST 断连 / 防 SIGPIPE 崩溃
13. 高并发 fd 复用风暴 / weak_ptr 防串包校验
14. 大小写不敏感 Header（content-length / cOnNeCtIoN）兼容校验
15. 空闲连接超时断开（>10s，需传入 --with-timeout 开启）
"""

import argparse
import concurrent.futures
import hashlib
import json
import os
import signal
import socket
import struct
import subprocess
import sys
import time
from pathlib import Path
from typing import Dict, Tuple


class BufferedSocket:
    """带余量缓存的 Socket 包装器，支持在同一条连接上连续解析粘包响应。"""

    def __init__(self, sock: socket.socket):
        self.sock = sock
        self.buf = bytearray()

    def recv_exact_response(
        self, timeout: float = 3.0, head_only: bool = False
    ) -> Tuple[int, Dict[str, str], bytes]:
        self.sock.settimeout(timeout)

        while b"\r\n\r\n" not in self.buf:
            chunk = self.sock.recv(4096)
            if not chunk:
                raise ConnectionError(f"连接在读完响应头前关闭，当前缓冲: {bytes(self.buf)!r}")
            self.buf.extend(chunk)

        sep_idx = self.buf.index(b"\r\n\r\n")
        raw_head = bytes(self.buf[:sep_idx]).decode("iso-8859-1")
        del self.buf[: sep_idx + 4]

        lines = raw_head.split("\r\n")
        if not lines:
            raise AssertionError("空的 HTTP 状态行")

        parts = lines[0].split(" ", 2)
        if len(parts) < 2 or not parts[0].startswith("HTTP/"):
            raise AssertionError(f"非法 HTTP 状态行: {lines[0]!r}")
        status_code = int(parts[1])

        headers: Dict[str, str] = {}
        for line in lines[1:]:
            if ":" in line:
                k, v = line.split(":", 1)
                headers[k.strip().lower()] = v.strip()

        if "content-length" not in headers:
            raise AssertionError(f"响应缺少 Content-Length 头: {headers}")
        content_length = int(headers["content-length"])

        if head_only:
            return status_code, headers, b""

        while len(self.buf) < content_length:
            chunk = self.sock.recv(4096)
            if not chunk:
                raise ConnectionError(
                    f"连接在读完响应体前关闭: 期望 {content_length} 字节，实际 {len(self.buf)} 字节"
                )
            self.buf.extend(chunk)

        body = bytes(self.buf[:content_length])
        del self.buf[:content_length]
        return status_code, headers, body


def open_conn(host: str, port: int, timeout: float = 3.0) -> socket.socket:
    return socket.create_connection((host, port), timeout=timeout)


def test_static_files_and_mime(host: str, port: int) -> None:
    with open_conn(host, port) as s:
        bs = BufferedSocket(s)
        s.sendall(b"GET / HTTP/1.1\r\nHost: localhost\r\n\r\n")
        status, headers, body = bs.recv_exact_response()
        assert status == 200, f"GET / 期望 200，实际 {status}"
        assert "text/html" in headers.get("content-type", ""), f"MIME 错误: {headers}"
        assert b"cpp-epoll-server" in body

        # 复用同一 Keep-Alive 连接请求 CSS
        s.sendall(b"GET /style.css HTTP/1.1\r\nHost: localhost\r\n\r\n")
        status, headers, body = bs.recv_exact_response()
        assert status == 200, f"GET /style.css 期望 200，实际 {status}"
        assert "text/css" in headers.get("content-type", ""), f"CSS MIME 错误: {headers}"
        assert b"--bg:" in body


def test_health_and_stats_api(host: str, port: int) -> None:
    with open_conn(host, port) as s:
        bs = BufferedSocket(s)
        s.sendall(b"GET /api/health HTTP/1.1\r\nHost: localhost\r\n\r\n")
        status, headers, body = bs.recv_exact_response()
        assert status == 200
        assert "application/json" in headers.get("content-type", "")
        health = json.loads(body.decode("utf-8"))
        assert health["status"] == "ok"

        s.sendall(b"GET /api/stats HTTP/1.1\r\nHost: localhost\r\n\r\n")
        status, _, body = bs.recv_exact_response()
        assert status == 200
        stats = json.loads(body.decode("utf-8"))
        for key in ("uptime_sec", "active_connections", "total_requests", "worker_threads", "rss_kb"):
            assert key in stats, f"/api/stats 缺少字段 {key}: {stats}"
        assert stats["active_connections"] >= 1
        assert stats["rss_kb"] > 0


def test_head_method(host: str, port: int) -> None:
    with open_conn(host, port) as s:
        bs = BufferedSocket(s)
        s.sendall(b"HEAD / HTTP/1.1\r\nHost: localhost\r\n\r\n")
        status, headers, _ = bs.recv_exact_response(head_only=True)
        assert status == 200
        assert int(headers["content-length"]) > 0
        # HEAD 后同一条长连接仍应保持干净，可继续发 GET
        s.sendall(b"GET /api/health HTTP/1.1\r\nHost: localhost\r\n\r\n")
        status, _, body = bs.recv_exact_response()
        assert status == 200
        assert json.loads(body.decode("utf-8"))["status"] == "ok"


def test_post_echo_body_and_query(host: str, port: int) -> None:
    payload = '{"msg":"hello epoll","num":42}'.encode("utf-8")
    req = (
        f"POST /api/echo?user=alice&tag=c%2B%2B+server HTTP/1.1\r\n"
        f"Host: localhost\r\n"
        f"Content-Type: application/json\r\n"
        f"Content-Length: {len(payload)}\r\n"
        f"\r\n"
    ).encode("ascii") + payload

    with open_conn(host, port) as s:
        s.sendall(req)
        status, _, body = BufferedSocket(s).recv_exact_response()
        assert status == 200
        data = json.loads(body.decode("utf-8"))
        assert data["method"] == "POST"
        assert data["path"] == "/api/echo"
        assert data["query"]["user"] == "alice"
        assert data["query"]["tag"] == "c++ server"
        assert data["body_size"] == len(payload)
        assert data["body"] == payload.decode("utf-8")


def test_partial_packet_with_body(host: str, port: int) -> None:
    """将 POST 请求行、Header、\\r\\n\\r\\n 和 Body 全部拆碎慢速发送，验证 FSM 断点续解析。"""
    body_text = "split-body-payload-0123456789"
    chunks = [
        b"PO",
        b"ST /api/echo?mode=split HTTP/1.1\r\n",
        b"Host: local",
        f"host\r\nContent-Length: {len(body_text)}\r\n\r".encode("ascii"),
        b"\n",
        body_text[:10].encode("ascii"),
        body_text[10:20].encode("ascii"),
        body_text[20:].encode("ascii"),
    ]
    with open_conn(host, port) as s:
        s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        for part in chunks:
            s.sendall(part)
            time.sleep(0.02)
        status, _, body = BufferedSocket(s).recv_exact_response()
        assert status == 200
        data = json.loads(body.decode("utf-8"))
        assert data["query"]["mode"] == "split"
        assert data["body"] == body_text


def test_pipelined_ordering(host: str, port: int) -> None:
    """单连接一次粘包发送 5 条带不同序号的 POST/GET 请求，验证 Reorder Buffer 严格保序。"""
    raw = bytearray()
    for i in range(5):
        p = f"seq-{i}".encode("ascii")
        raw.extend(
            (
                f"POST /api/echo?idx={i} HTTP/1.1\r\n"
                f"Host: localhost\r\n"
                f"Content-Length: {len(p)}\r\n\r\n"
            ).encode("ascii")
            + p
        )

    with open_conn(host, port) as s:
        s.sendall(bytes(raw))
        bs = BufferedSocket(s)
        for i in range(5):
            status, _, body = bs.recv_exact_response(timeout=4.0)
            assert status == 200, f"流水线第 {i} 个响应状态异常: {status}"
            data = json.loads(body.decode("utf-8"))
            assert data["query"]["idx"] == str(i), f"流水线乱序！期望 idx={i}，实际 {data}"
            assert data["body"] == f"seq-{i}"


def test_keep_alive_and_close_semantics(host: str, port: int) -> None:
    # 1. HTTP/1.1 + Connection: close -> 发完响应后服务端必须主动关闭
    with open_conn(host, port) as s:
        bs = BufferedSocket(s)
        s.sendall(b"GET /api/health HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n")
        status, headers, _ = bs.recv_exact_response()
        assert status == 200
        assert headers.get("connection", "").lower() == "close"
        s.settimeout(2.0)
        leftover = s.recv(64)
        assert leftover == b"", f"Connection: close 后服务端未关闭连接，仍收到: {leftover!r}"

    # 2. HTTP/1.0 默认短连接 -> 发完后服务端主动关闭
    with open_conn(host, port) as s:
        bs = BufferedSocket(s)
        s.sendall(b"GET /api/health HTTP/1.0\r\n\r\n")
        status, headers, _ = bs.recv_exact_response()
        assert status == 200
        assert headers.get("connection", "").lower() == "close"
        s.settimeout(2.0)
        assert s.recv(64) == b"", "HTTP/1.0 默认短连接未关闭"


def test_case_insensitive_headers(host: str, port: int) -> None:
    payload = b"case-test"
    req = (
        f"POST /api/echo HTTP/1.1\r\n"
        f"hOsT: localhost\r\n"
        f"cOnTeNt-LeNgTh: {len(payload)}\r\n"
        f"CoNnEcTiOn: Keep-Alive\r\n\r\n"
    ).encode("ascii") + payload
    with open_conn(host, port) as s:
        bs = BufferedSocket(s)
        s.sendall(req)
        status, headers, body = bs.recv_exact_response()
        assert status == 200
        assert headers.get("connection", "").lower() == "keep-alive"
        assert json.loads(body.decode("utf-8"))["body"] == "case-test"


def test_404_and_405(host: str, port: int) -> None:
    with open_conn(host, port) as s:
        bs = BufferedSocket(s)
        # 404 Not Found
        s.sendall(b"GET /this/path/does/not/exist HTTP/1.1\r\nHost: localhost\r\n\r\n")
        status, _, _ = bs.recv_exact_response()
        assert status == 404, f"期望 404，实际 {status}"

        # 405 Method Not Allowed（/api/echo 仅注册了 POST）
        s.sendall(b"GET /api/echo HTTP/1.1\r\nHost: localhost\r\n\r\n")
        status, headers, _ = bs.recv_exact_response()
        assert status == 405, f"期望 405，实际 {status}"
        assert "POST" in headers.get("allow", ""), f"405 缺少 Allow: POST 头: {headers}"


def test_protocol_errors(host: str, port: int) -> None:
    # 1. 畸形请求行 -> 400
    with open_conn(host, port) as s:
        s.sendall(b"BADREQUEST\r\n\r\n")
        status, headers, _ = BufferedSocket(s).recv_exact_response()
        assert status == 400, f"畸形请求期望 400，实际 {status}"
        assert headers.get("connection", "").lower() == "close"

    # 2. HTTP/1.1 缺少 Host 头 -> 400
    with open_conn(host, port) as s:
        s.sendall(b"GET /api/health HTTP/1.1\r\n\r\n")
        status, _, _ = BufferedSocket(s).recv_exact_response()
        assert status == 400, f"缺少 Host 期望 400，实际 {status}"

    # 3. 超大 Content-Length -> 413 Payload Too Large
    with open_conn(host, port) as s:
        s.sendall(b"POST /api/echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: 99999999\r\n\r\n")
        status, _, _ = BufferedSocket(s).recv_exact_response()
        assert status == 413, f"超长 Body 期望 413，实际 {status}"

    # 4. 不支持的 HTTP 版本 -> 505
    with open_conn(host, port) as s:
        s.sendall(b"GET /api/health HTTP/2.0\r\nHost: localhost\r\n\r\n")
        status, _, _ = BufferedSocket(s).recv_exact_response()
        assert status == 505, f"HTTP/2.0 期望 505，实际 {status}"


def test_directory_traversal_protection(host: str, port: int) -> None:
    malicious_paths = [
        "/../CMakeLists.txt",
        "/../../etc/passwd",
        "/%2e%2e/CMakeLists.txt",
        "/%2e%2e/%2e%2e/etc/passwd",
        "/sub/../../CMakeLists.txt",
    ]
    for path in malicious_paths:
        with open_conn(host, port) as s:
            req = f"GET {path} HTTP/1.1\r\nHost: localhost\r\n\r\n".encode("ascii")
            s.sendall(req)
            status, _, body = BufferedSocket(s).recv_exact_response()
            assert status == 403, f"目录穿越 {path} 期望 403，实际 {status}"
            assert b"cmake_minimum_required" not in body and b"root:x:0:0" not in body


def test_concurrent_clients(host: str, port: int) -> None:
    def worker(idx: int) -> None:
        with open_conn(host, port, timeout=5.0) as s:
            bs = BufferedSocket(s)
            s.sendall(b"GET /api/health HTTP/1.1\r\nHost: localhost\r\n\r\n")
            st1, _, _ = bs.recv_exact_response(timeout=5.0)
            assert st1 == 200

            body_bytes = f"worker-{idx}".encode("ascii")
            post_req = (
                f"POST /api/echo?id={idx} HTTP/1.1\r\n"
                f"Host: localhost\r\n"
                f"Content-Length: {len(body_bytes)}\r\n\r\n"
            ).encode("ascii") + body_bytes
            s.sendall(post_req)
            st2, _, resp_body = bs.recv_exact_response(timeout=5.0)
            assert st2 == 200
            parsed = json.loads(resp_body.decode("utf-8"))
            assert parsed["body"] == f"worker-{idx}"

            s.sendall(b"GET / HTTP/1.1\r\nHost: localhost\r\n\r\n")
            st3, _, _ = bs.recv_exact_response(timeout=5.0)
            assert st3 == 200

    with concurrent.futures.ThreadPoolExecutor(max_workers=20) as pool:
        futures = [pool.submit(worker, i) for i in range(40)]
        for fut in concurrent.futures.as_completed(futures):
            fut.result()


def test_abrupt_disconnect_sigpipe(host: str, port: int) -> None:
    req = b"GET / HTTP/1.1\r\nHost: localhost\r\n\r\n"
    for _ in range(30):
        s = open_conn(host, port)
        s.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
        s.sendall(req)
        s.close()

    time.sleep(0.15)
    test_health_and_stats_api(host, port)


def test_fd_reuse_storm(host: str, port: int) -> None:
    burst_req = b"GET / HTTP/1.1\r\nHost: localhost\r\n\r\n" * 4
    for i in range(40):
        old_s = open_conn(host, port)
        old_s.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
        old_s.sendall(burst_req)
        old_s.close()

        with open_conn(host, port) as new_s:
            payload = f"fresh-{i}".encode("ascii")
            req = (
                f"POST /api/echo?round={i} HTTP/1.1\r\n"
                f"Host: localhost\r\n"
                f"Content-Length: {len(payload)}\r\n\r\n"
            ).encode("ascii") + payload
            new_s.sendall(req)
            status, _, body = BufferedSocket(new_s).recv_exact_response()
            assert status == 200, f"复用连接 {i} 状态异常: {status}"
            data = json.loads(body.decode("utf-8"))
            assert data["body"] == f"fresh-{i}", f"发生 fd 复用串包！实际收到: {data}"


def test_sendfile_large_binary(host: str, port: int) -> None:
    """生成 2MB 二进制文件验证 sendfile 零拷贝 + EAGAIN/EPOLLOUT 断点续传与 SHA256 逐字节一致。"""
    www_dir = Path(__file__).resolve().parent.parent / "www"
    tmp_file = www_dir / "_test_large_2mb.bin"
    payload = os.urandom(2 * 1024 * 1024)
    expected_sha = hashlib.sha256(payload).hexdigest()
    tmp_file.write_bytes(payload)
    try:
        with open_conn(host, port, timeout=5.0) as s:
            bs = BufferedSocket(s)
            s.sendall(b"GET /_test_large_2mb.bin HTTP/1.1\r\nHost: localhost\r\n\r\n")
            status, headers, body = bs.recv_exact_response(timeout=10.0)
            assert status == 200, f"大文件下载期望 200，实际 {status}"
            assert int(headers["content-length"]) == len(payload)
            assert len(body) == len(payload), f"大小不符: {len(body)} != {len(payload)}"
            actual_sha = hashlib.sha256(body).hexdigest()
            assert actual_sha == expected_sha, "2MB sendfile 内容 SHA256 校验不一致！"

            # 同一条 Keep-Alive 连接紧接着查询 /api/stats 验证 sendfile 计数与流对齐
            s.sendall(b"GET /api/stats HTTP/1.1\r\nHost: localhost\r\n\r\n")
            st2, _, stats_body = bs.recv_exact_response(timeout=3.0)
            assert st2 == 200
            stats = json.loads(stats_body.decode("utf-8"))
            assert stats.get("sendfile_count", 0) >= 1, f"sendfile_count 未递增: {stats}"
            assert stats.get("sendfile_bytes", 0) >= len(payload), f"sendfile_bytes 异常: {stats}"
    finally:
        tmp_file.unlink(missing_ok=True)


def test_mixed_sendfile_and_json_pipeline(host: str, port: int) -> None:
    """在单条连接上混合粘包发送 sendfile 静态文件与内存 JSON 接口，验证队列无缝衔接与顺序正确。"""
    pipeline = (
        b"GET / HTTP/1.1\r\nHost: localhost\r\n\r\n"
        b"GET /api/health HTTP/1.1\r\nHost: localhost\r\n\r\n"
        b"GET /style.css HTTP/1.1\r\nHost: localhost\r\n\r\n"
        b"GET /api/stats HTTP/1.1\r\nHost: localhost\r\n\r\n"
    )
    with open_conn(host, port, timeout=5.0) as s:
        s.sendall(pipeline)
        bs = BufferedSocket(s)

        st1, h1, b1 = bs.recv_exact_response()
        assert st1 == 200 and "text/html" in h1.get("content-type", "") and b"cpp-epoll-server" in b1

        st2, h2, b2 = bs.recv_exact_response()
        assert st2 == 200 and "application/json" in h2.get("content-type", "")
        assert json.loads(b2.decode("utf-8"))["status"] == "ok"

        st3, h3, b3 = bs.recv_exact_response()
        assert st3 == 200 and "text/css" in h3.get("content-type", "") and b"--bg:" in b3

        st4, h4, b4 = bs.recv_exact_response()
        assert st4 == 200 and "application/json" in h4.get("content-type", "")
        assert json.loads(b4.decode("utf-8"))["io_threads"] >= 1


def test_idle_timeout(host: str, port: int) -> None:
    with open_conn(host, port) as s:
        s.settimeout(14.0)
        start = time.monotonic()
        try:
            data = s.recv(1024)
            elapsed = time.monotonic() - start
            assert data == b"", f"空闲连接不应收到数据: {data!r}"
            assert elapsed >= 9.0, f"连接过早断开 ({elapsed:.2f}s)"
        except (ConnectionResetError, BrokenPipeError):
            elapsed = time.monotonic() - start
            assert elapsed >= 9.0, f"连接过早重置 ({elapsed:.2f}s)"


def wait_port_ready(host: str, port: int, proc: subprocess.Popen, timeout: float = 5.0) -> None:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            raise RuntimeError(f"子进程提前退出 (code={proc.returncode})")
        try:
            with socket.create_connection((host, port), timeout=0.2):
                return
        except OSError:
            time.sleep(0.05)
    raise TimeoutError(f"等待 {host}:{port} 就绪超时")


def test_cli_and_config_flags(binary: str) -> None:
    """验证 --help / --version 以及非法端口/未知参数退出码。"""
    res_help = subprocess.run([binary, "--help"], capture_output=True, text=True, check=False)
    assert res_help.returncode == 0, f"--help 退出码异常: {res_help.returncode}"
    assert "--max-conns" in res_help.stdout and "--access-log" in res_help.stdout

    res_ver = subprocess.run([binary, "--version"], capture_output=True, text=True, check=False)
    assert res_ver.returncode == 0
    assert "cpp-epoll-server 1.0.0" in res_ver.stdout

    res_bad_port = subprocess.run([binary, "--port", "99999"], capture_output=True, text=True, check=False)
    assert res_bad_port.returncode == 2, f"非法端口期望退出码 2，实际 {res_bad_port.returncode}"

    res_unknown = subprocess.run([binary, "--no-such-option"], capture_output=True, text=True, check=False)
    assert res_unknown.returncode == 2


def test_max_connections_limit(binary: str) -> None:
    """启动 --max-conns 5 实例，验证第 6 条连接精准触发 503 拒流并在释放连接后立即恢复。"""
    root_dir = Path(__file__).resolve().parent.parent
    test_port = 18081
    proc = subprocess.Popen(
        [
            binary,
            "--config",
            str(root_dir / "config" / "server.conf"),
            "--port",
            str(test_port),
            "--threads",
            "2",
            "--max-conns",
            "5",
        ],
        cwd=str(root_dir),
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
    )
    held_sockets = []
    try:
        wait_port_ready("127.0.0.1", test_port, proc)
        time.sleep(0.05)  # 等待 wait_port_ready 的探测连接关闭回收

        # 1. 占满 5 条并发活跃连接
        for _ in range(5):
            s = open_conn("127.0.0.1", test_port)
            held_sockets.append(s)

        # 验证已接纳的连接正常工作
        held_sockets[0].sendall(b"GET /api/health HTTP/1.1\r\nHost: localhost\r\n\r\n")
        st_ok, _, _ = BufferedSocket(held_sockets[0]).recv_exact_response()
        assert st_ok == 200

        # 2. 第 6 条连接超限 -> 服务端在 accept 阶段立刻回复 503 Service Unavailable 并关闭
        with open_conn("127.0.0.1", test_port) as extra:
            st_503, headers_503, body_503 = BufferedSocket(extra).recv_exact_response()
            assert st_503 == 503, f"超限连接期望 503，实际 {st_503}"
            assert headers_503.get("connection", "").lower() == "close"
            assert b"503" in body_503

        # 3. 释放 2 条连接，验证限流自动恢复且 stats 记录了 rejected_connections >= 1
        for _ in range(2):
            held_sockets.pop().close()
        time.sleep(0.1)

        with open_conn("127.0.0.1", test_port) as recovered:
            recovered.sendall(b"GET /api/stats HTTP/1.1\r\nHost: localhost\r\n\r\n")
            st_rec, _, stats_body = BufferedSocket(recovered).recv_exact_response()
            assert st_rec == 200, f"释放连接后期望 200，实际 {st_rec}"
            stats = json.loads(stats_body.decode("utf-8"))
            assert stats["max_connections"] == 5
            assert stats["rejected_connections"] >= 1, f"rejected_connections 未递增: {stats}"
    finally:
        for s in held_sockets:
            try:
                s.close()
            except OSError:
                pass
        proc.send_signal(signal.SIGTERM)
        out, _ = proc.communicate(timeout=5.0)
        assert proc.returncode == 0, f"限流测试子进程未优雅退出 (code={proc.returncode}):\n{out}"
        assert "ERROR: AddressSanitizer" not in out and "ERROR: LeakSanitizer" not in out, out


def test_access_log_output(binary: str) -> None:
    """启动 --access-log 实例，验证类 Nginx 异步访问日志格式与优雅落盘。"""
    root_dir = Path(__file__).resolve().parent.parent
    test_port = 18082
    log_path = root_dir / "logs" / "_test_access.log"
    log_path.parent.mkdir(parents=True, exist_ok=True)
    log_path.unlink(missing_ok=True)

    proc = subprocess.Popen(
        [
            binary,
            "--port",
            str(test_port),
            "--threads",
            "2",
            "--access-log",
            "--log-file",
            str(log_path),
        ],
        cwd=str(root_dir),
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
    )
    try:
        wait_port_ready("127.0.0.1", test_port, proc)
        with open_conn("127.0.0.1", test_port) as s:
            bs = BufferedSocket(s)
            s.sendall(b"GET /api/health HTTP/1.1\r\nHost: localhost\r\n\r\n")
            assert bs.recv_exact_response()[0] == 200
            s.sendall(b"GET /missing-access-log-test HTTP/1.1\r\nHost: localhost\r\n\r\n")
            assert bs.recv_exact_response()[0] == 404

        proc.send_signal(signal.SIGTERM)
        out, _ = proc.communicate(timeout=5.0)
        assert proc.returncode == 0, f"AccessLog 子进程退出异常: {proc.returncode}\n{out}"
        assert "ERROR: AddressSanitizer" not in out and "ERROR: LeakSanitizer" not in out, out

        content = log_path.read_text(encoding="utf-8")
        assert 'ACCESS 127.0.0.1 "GET /api/health HTTP/1.1" 200' in content, content
        assert 'ACCESS 127.0.0.1 "GET /missing-access-log-test HTTP/1.1" 404' in content, content
        assert "Server stopped cleanly" in content, content
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()
        log_path.unlink(missing_ok=True)


def main() -> int:
    parser = argparse.ArgumentParser(description="epoll HTTP/1.1 服务器全场景自动化测试")
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=8080)
    parser.add_argument(
        "--binary",
        default="",
        help="可选：服务端可执行文件路径，用于额外运行 CLI/配置/503限流/AccessLog 进程级测试",
    )
    parser.add_argument(
        "--with-timeout",
        action="store_true",
        help="包含 10s+ 空闲连接超时测试（耗时约 12 秒）",
    )
    args = parser.parse_args()

    tests = [
        ("静态首页 GET / 与 CSS MIME", lambda: test_static_files_and_mime(args.host, args.port)),
        ("动态 JSON API (/api/health & /api/stats)", lambda: test_health_and_stats_api(args.host, args.port)),
        ("HEAD 方法与长连接复用", lambda: test_head_method(args.host, args.port)),
        ("POST /api/echo Body + URL Query 解析", lambda: test_post_echo_body_and_query(args.host, args.port)),
        ("TCP 半包拆包（含 POST Body 切碎）", lambda: test_partial_packet_with_body(args.host, args.port)),
        ("TCP 粘包 / HTTP 流水线严格保序", lambda: test_pipelined_ordering(args.host, args.port)),
        ("Keep-Alive 与 Connection: close / HTTP/1.0", lambda: test_keep_alive_and_close_semantics(args.host, args.port)),
        ("大小写不敏感 Header 兼容", lambda: test_case_insensitive_headers(args.host, args.port)),
        ("404 Not Found 与 405 Method Not Allowed", lambda: test_404_and_405(args.host, args.port)),
        ("协议安全错误码 (400 / 413 / 505)", lambda: test_protocol_errors(args.host, args.port)),
        ("目录穿越攻击拦截 (403 Forbidden)", lambda: test_directory_traversal_protection(args.host, args.port)),
        ("多客户端高并发 (40连接×3混合请求)", lambda: test_concurrent_clients(args.host, args.port)),
        ("异常 RST 断连 / 防 SIGPIPE", lambda: test_abrupt_disconnect_sigpipe(args.host, args.port)),
        ("高并发 fd 复用风暴 / 防串包校验", lambda: test_fd_reuse_storm(args.host, args.port)),
        ("2MB 大文件 sendfile 零拷贝 + SHA256 校验", lambda: test_sendfile_large_binary(args.host, args.port)),
        ("sendfile 静态文件 + 动态 JSON 混合流水线", lambda: test_mixed_sendfile_and_json_pipeline(args.host, args.port)),
    ]
    if args.binary:
        tests.extend([
            ("CLI 参数 (--help/--version/非法拦截)", lambda: test_cli_and_config_flags(args.binary)),
            ("最大连接数精准限流 (503 拒流与恢复)", lambda: test_max_connections_limit(args.binary)),
            ("类 Nginx 异步 Access Log 格式与落盘", lambda: test_access_log_output(args.binary)),
        ])
    if args.with_timeout:
        tests.append(("空闲连接超时断开 (>10s)", lambda: test_idle_timeout(args.host, args.port)))

    passed = 0
    failed = 0
    print(f"=== 开始执行 {len(tests)} 项 HTTP/1.1 自动化测试 ({args.host}:{args.port}) ===")

    for name, fn in tests:
        t0 = time.monotonic()
        try:
            fn()
            cost = (time.monotonic() - t0) * 1000
            print(f"  [PASS] {name} ({cost:.1f} ms)")
            passed += 1
        except Exception as exc:
            cost = (time.monotonic() - t0) * 1000
            print(f"  [FAIL] {name} ({cost:.1f} ms) -> {type(exc).__name__}: {exc}")
            failed += 1

    print(f"=== 测试结束: {passed} 通过, {failed} 失败 ===")
    return 0 if failed == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
