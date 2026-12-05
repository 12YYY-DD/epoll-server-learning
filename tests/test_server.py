#!/usr/bin/env python3
"""
HTTP 服务器底层 Socket 自动化测试套件（零第三方依赖）

覆盖当前基线及核心网络层边界：
1. 基础 HTTP GET 请求与响应头/Content-Length 校验
2. TCP 半包 / 拆包（把请求头和 \r\n\r\n 切碎分批发送）
3. TCP 粘包 / 流水线（一次 send 连发多个 HTTP 请求）
4. 多客户端并发请求（验证线程池 + eventfd 主线程收口）
5. 异常 RST 断连（验证服务端不会因 SIGPIPE 或无效 fd 操作崩溃）
6. 空闲连接超时断开（需传入 --with-timeout 开启）
"""

import argparse
import concurrent.futures
import socket
import struct
import sys
import time
from typing import Dict, Tuple


class BufferedSocket:
    """带余量缓存的 Socket 包装器，支持在同一条连接上连续解析粘包响应。"""

    def __init__(self, sock: socket.socket):
        self.sock = sock
        self.buf = bytearray()

    def recv_exact_response(self, timeout: float = 3.0) -> Tuple[int, Dict[str, str], bytes]:
        self.sock.settimeout(timeout)

        # 1. 读取完整响应头（直到 \r\n\r\n）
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

        # 2. 精确读取 Content-Length 指定长度的响应体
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


def test_basic_get(host: str, port: int) -> None:
    with open_conn(host, port) as s:
        req = b"GET / HTTP/1.1\r\nHost: localhost\r\nUser-Agent: epoll-test\r\n\r\n"
        s.sendall(req)
        status, headers, body = BufferedSocket(s).recv_exact_response()
        assert status == 200, f"期望状态码 200，实际 {status}"
        assert int(headers["content-length"]) == len(body), "Content-Length 与 body 长度不一致"
        assert len(body) > 0, "响应体不应为空"


def test_partial_packet(host: str, port: int) -> None:
    """将请求分片并从 \\r\\n\\r\\n 中间切断发送，验证服务端读缓冲拆包拼接。"""
    chunks = [
        b"GE",
        b"T /partial HTTP/1.1\r\n",
        b"Host: local",
        b"host\r\nX-Test: split\r\n\r",
        b"\n",
    ]
    with open_conn(host, port) as s:
        s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        for part in chunks:
            s.sendall(part)
            time.sleep(0.03)
        status, _, body = BufferedSocket(s).recv_exact_response()
        assert status == 200, f"拆包请求期望 200，实际 {status}"
        assert len(body) > 0


def test_pipelined_sticky_packets(host: str, port: int) -> None:
    """一次 send 粘合 3 个完整 HTTP 请求，验证服务端循环拆包能力。"""
    req = b"GET /sticky HTTP/1.1\r\nHost: localhost\r\n\r\n"
    with open_conn(host, port) as s:
        s.sendall(req * 3)
        bs = BufferedSocket(s)
        for i in range(3):
            status, _, body = bs.recv_exact_response(timeout=4.0)
            assert status == 200, f"粘包第 {i + 1} 个响应期望 200，实际 {status}"
            assert len(body) > 0


def test_concurrent_clients(host: str, port: int) -> None:
    """并发多连接测试，验证线程池与主线程 eventfd 回调的稳定性。"""

    def worker(idx: int) -> None:
        with open_conn(host, port, timeout=5.0) as s:
            bs = BufferedSocket(s)
            for round_no in range(2):
                req = (
                    f"GET /concurrent/{idx}/{round_no} HTTP/1.1\r\n"
                    f"Host: localhost\r\n\r\n"
                ).encode("ascii")
                s.sendall(req)
                status, _, body = bs.recv_exact_response(timeout=5.0)
                assert status == 200, f"并发任务 {idx}-{round_no} 返回 {status}"
                assert len(body) > 0

    with concurrent.futures.ThreadPoolExecutor(max_workers=20) as pool:
        futures = [pool.submit(worker, i) for i in range(40)]
        for fut in concurrent.futures.as_completed(futures):
            fut.result()


def test_abrupt_disconnect_sigpipe(host: str, port: int) -> None:
    """发送请求后立即发 RST 强行断连，检测服务端是否会因 SIGPIPE 崩溃。"""
    req = b"GET /rst HTTP/1.1\r\nHost: localhost\r\n\r\n"
    for _ in range(30):
        s = open_conn(host, port)
        # SO_LINGER(on=1, linger=0) 会在 close() 时直接发送 TCP RST
        s.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
        s.sendall(req)
        s.close()

    time.sleep(0.15)
    # 关键验证：服务端必须仍然存活且能正常响应后续请求
    test_basic_get(host, port)


def test_fd_reuse_storm(host: str, port: int) -> None:
    """高频率建连-连发粘包-立即强关-新连接立刻复用，验证 weak_ptr 防 fd 复用串包与稳定性。"""
    burst_req = b"GET /old HTTP/1.1\r\nHost: localhost\r\n\r\n" * 4
    for i in range(40):
        old_s = open_conn(host, port)
        old_s.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
        old_s.sendall(burst_req)
        old_s.close()

        # 紧接着打开新连接（内核极高概率复用刚刚释放的 fd），要求收到干净准确的响应
        with open_conn(host, port) as new_s:
            new_s.sendall(f"GET /fresh/{i} HTTP/1.1\r\nHost: localhost\r\n\r\n".encode("ascii"))
            status, headers, body = BufferedSocket(new_s).recv_exact_response()
            assert status == 200, f"复用连接 {i} 状态异常: {status}"
            assert int(headers["content-length"]) == len(body)


def test_idle_timeout(host: str, port: int) -> None:
    """建立连接后静默超过 10s，验证服务端超时清理机制生效。"""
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


def main() -> int:
    parser = argparse.ArgumentParser(description="epoll HTTP 服务器自动化测试")
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=8080)
    parser.add_argument(
        "--with-timeout",
        action="store_true",
        help="包含 10s+ 空闲连接超时测试（耗时约 12 秒）",
    )
    args = parser.parse_args()

    tests = [
        ("基础 HTTP GET", test_basic_get),
        ("TCP 拆包 / 半包拼接", test_partial_packet),
        ("TCP 粘包 / 流水线拆包", test_pipelined_sticky_packets),
        ("多客户端并发 (40连接×2请求)", test_concurrent_clients),
        ("异常 RST 断连 / 防 SIGPIPE", test_abrupt_disconnect_sigpipe),
        ("高并发 fd 复用风暴 / weak_ptr 校验", test_fd_reuse_storm),
    ]
    if args.with_timeout:
        tests.append(("空闲连接超时断开 (>10s)", test_idle_timeout))

    passed = 0
    failed = 0
    print(f"=== 开始执行 {len(tests)} 项网络自动化测试 ({args.host}:{args.port}) ===")

    for name, fn in tests:
        t0 = time.monotonic()
        try:
            fn(args.host, args.port)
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
