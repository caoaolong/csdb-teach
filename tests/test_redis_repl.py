#!/usr/bin/env python3
"""CSDBM cache service master/slave replication end-to-end test."""
import os
import shutil
import socket
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from test_redis_cache import RespClient, eq


def parse_info(text):
    out = {}
    section = ""
    for line in text.splitlines():
        line = line.strip()
        if not line:
            continue
        if line.startswith("#"):
            section = line[1:].strip().lower()
            continue
        if ":" in line:
            k, v = line.split(":", 1)
            out[k] = v
    return out


def wait_port(port, timeout=8.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            s = socket.create_connection(("127.0.0.1", port), timeout=0.3)
            s.close()
            return True
        except OSError:
            time.sleep(0.05)
    return False


def start_server(exe, d, port):
    os.makedirs(d, exist_ok=True)
    redis_dir = os.path.join(d, "redis")
    p = subprocess.Popen(
        [exe, d, "--redis-port", str(port), "--redis-dir", redis_dir],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    if not wait_port(port):
        p.kill()
        raise RuntimeError(f"server on port {port} failed to start")
    return p


def stop_server(p):
    try:
        p.terminate()
        p.wait(timeout=3)
    except Exception:
        try:
            p.kill()
        except Exception:
            pass


def poll(fn, timeout=6.0, interval=0.05):
    deadline = time.time() + timeout
    last = None
    while time.time() < deadline:
        last = fn()
        if last:
            return last
        time.sleep(interval)
    return last


def raw_psync(port, replid, offset):
    s = socket.create_connection(("127.0.0.1", port), timeout=5)
    s.sendall(b"*3\r\n$8\r\nREPLCONF\r\n$14\r\nlistening-port\r\n$1\r\n0\r\n")
    s.sendall(
        ("*3\r\n$5\r\nPSYNC\r\n$%d\r\n%s\r\n$%d\r\n%d\r\n"
         % (len(replid), replid, len(str(offset)), offset)).encode()
    )
    buf = b""
    deadline = time.time() + 5
    while buf.count(b"\r\n") < 2 and time.time() < deadline:
        chunk = s.recv(4096)
        if not chunk:
            break
        buf += chunk
    first, _, rest = buf.partition(b"\r\n")
    assert first == b"+OK", f"REPLCONF reply: {first!r}"
    line, _, rest = rest.partition(b"\r\n")
    return s, line.decode(), rest


def run_tests(exe, base, mport, rport):
    mdir = os.path.join(base, "master")
    rdir = os.path.join(base, "replica")
    for d in (mdir, rdir):
        if os.path.exists(d):
            shutil.rmtree(d)
    master = start_server(exe, mdir, mport)
    replica = start_server(exe, rdir, rport)
    m = RespClient(port=mport)
    r = RespClient(port=rport)
    try:
        # ---- 1. 主库预置数据 ----
        eq(m.val("SET", "pre", "v0"), "OK", "master SET pre")
        eq(m.val("HSET", "h", "f", "v"), 1, "master HSET h")
        eq(m.val("RPUSH", "list", "a", "b"), 2, "master RPUSH list")
        eq(m.val("ZADD", "zset", "1.5", "mem"), 1, "master ZADD zset")

        # ---- 2. 副本建立 ----
        eq(r.val("REPLICAOF", "127.0.0.1", mport), "OK", "replica REPLICAOF")
        ok = poll(lambda: "master_link_status:up" in r.val("INFO", "replication"))
        eq(bool(ok), True, "replica master_link_status:up")
        eq(r.val("GET", "pre"), "v0", "replica got pre-existing string")
        eq(r.val("HGET", "h", "f"), "v", "replica got pre-existing hash")
        eq(r.val("LRANGE", "list", "0", "-1"), ["a", "b"], "replica got pre-existing list")
        eq(r.val("ZSCORE", "zset", "mem"), "1.5", "replica got pre-existing zset")

        # ---- 3. 副本只读 ----
        res = r.cmd("SET", "ro", "x")
        eq(res[0], "error", "replica SET rejected")
        eq("READONLY" in res[1], True, "replica SET is READONLY")
        res = r.cmd("EVAL", "return redis.call('set', KEYS[1], ARGV[1])", "1", "ro", "x")
        eq(res[0], "error", "replica EVAL write rejected")
        eq("READONLY" in res[1], True, "replica EVAL is READONLY")
        res = r.cmd("MULTI")
        eq(res, ("simple", "OK"), "replica MULTI ok")
        eq(r.cmd("SET", "x", "1")[0], "error", "replica MULTI SET rejected")
        eq(r.cmd("EXEC"), ("array", None), "replica EXEC aborted array")

        # ---- 4. 写入传播 ----
        eq(m.val("SET", "s1", "hello"), "OK", "master SET s1")
        eq(m.val("INCR", "counter"), 1, "master INCR counter")
        eq(m.val("INCR", "counter"), 2, "master INCR counter 2")
        eq(m.val("LPUSH", "list", "c"), 3, "master LPUSH")
        eq(m.val("HSET", "h", "f2", "v2"), 1, "master HSET f2")
        eq(m.val("SADD", "st", "m1", "m2"), 2, "master SADD")
        eq(m.val("ZADD", "zset", "2", "m2"), 1, "master ZADD m2")
        eq(m.val("SET", "s1", "hello2", "EX", "100"), "OK", "master SET EX")
        eq(m.val("DEL", "pre"), 1, "master DEL pre")
        eq(m.val("SET", "waitkey", "wv"), "OK", "master SET waitkey")
        t0 = time.time()
        w = m.val("WAIT", "1", "5000")
        dt = time.time() - t0
        eq(w, 1, "master WAIT sees replica ack")
        eq(dt < 0.7, True, f"WAIT returns quickly via GETACK (took {dt:.3f}s)")
        eq(r.val("GET", "s1"), "hello2", "replica s1 updated")
        eq(r.val("GET", "counter"), "2", "replica counter")
        eq(r.val("LRANGE", "list", "0", "-1"), ["c", "a", "b"], "replica list")
        eq(r.val("HGET", "h", "f2"), "v2", "replica hash field")
        eq(sorted(r.val("SMEMBERS", "st")), ["m1", "m2"], "replica set")
        eq(r.val("ZSCORE", "zset", "m2"), "2", "replica zset")
        eq(r.val("GET", "pre"), None, "replica DEL applied")
        ttl = r.val("TTL", "s1")
        eq(isinstance(ttl, int) and 0 < ttl <= 100, True, "replica TTL of EX key in range")

        # ---- 4b. 副本不按本地 maxmemory 自行淘汰 ----
        eq(r.val("CONFIG", "SET", "maxmemory", "1"), "OK", "replica CONFIG SET maxmemory 1")
        eq(r.val("CONFIG", "SET", "maxmemory-policy", "allkeys-random"), "OK",
           "replica CONFIG SET allkeys-random")
        eq(m.val("SET", "noevict1", "v1"), "OK", "master SET noevict1")
        eq(m.val("SET", "noevict2", "v2"), "OK", "master SET noevict2")
        eq(m.val("WAIT", "1", "3000") >= 1, True, "WAIT after replica maxmemory change")
        eq(r.val("GET", "noevict1"), "v1", "replica did not evict noevict1")
        eq(r.val("GET", "noevict2"), "v2", "replica did not evict noevict2")
        eq(r.val("DBSIZE") >= 2, True, "replica keeps data even over local maxmemory")
        eq(r.val("CONFIG", "SET", "maxmemory", "0"), "OK", "replica restore maxmemory")

        # ---- 5. 脚本与过期传播 ----
        eq(m.val("EVAL", "redis.call('set', KEYS[1], ARGV[1]); return 1", "1", "sc", "sv"), 1,
           "master EVAL write")
        eq(m.val("SET", "exp", "v", "PX", "250"), "OK", "master SET PX")
        poll(lambda: r.val("GET", "exp") is None, timeout=3)
        eq(r.val("GET", "sc"), "sv", "replica applied script write")
        eq(r.val("GET", "exp"), None, "replica expired key gone")

        # ---- 6. ROLE / INFO ----
        role = m.val("ROLE")
        eq(role[0], "master", "master ROLE master")
        eq(len(role) == 3 and isinstance(role[2], list) and len(role[2]) >= 1, True,
           "master ROLE lists slave")
        eq(role[2][0][1], str(rport), "master ROLE slave port")
        rrole = r.val("ROLE")
        eq(rrole[0], "slave", "replica ROLE slave")
        eq(rrole[1], "127.0.0.1", "replica ROLE master host")
        eq(rrole[2], mport, "replica ROLE master port")
        eq(rrole[3], "connected", "replica ROLE state connected")
        minfo = parse_info(m.val("INFO", "replication"))
        eq(minfo.get("connected_slaves"), "1", "master INFO connected_slaves")
        eq("slave0" in minfo, True, "master INFO slave0 line")
        rinfo = parse_info(r.val("INFO", "replication"))
        eq(rinfo.get("role"), "slave", "replica INFO role")
        eq(rinfo.get("master_link_status"), "up", "replica INFO link up")

        # ---- 7. PSYNC 部分/全量重传（原始 socket） ----
        minfo = parse_info(m.val("INFO", "replication"))
        replid = minfo["master_replid"]
        off = int(minfo["master_repl_offset"])
        s, line, rest = raw_psync(mport, replid, off)
        eq(line, "+CONTINUE", "PSYNC valid replid+offset -> +CONTINUE")
        eq(m.val("SET", "after_continue", "c1"), "OK", "master write after CONTINUE")
        data = rest
        s.settimeout(2.0)
        deadline = time.time() + 2
        while b"after_continue" not in data and time.time() < deadline:
            try:
                chunk = s.recv(4096)
            except socket.timeout:
                break
            if not chunk:
                break
            data += chunk
        eq(b"after_continue" in data, True, "raw replica received streamed write")
        s.close()

        s2, line2, rest2 = raw_psync(mport, "0" * 40, off)
        eq(line2.startswith("+FULLRESYNC"), True, "PSYNC wrong replid -> +FULLRESYNC")
        eq(line2.split()[0], "+FULLRESYNC", "PSYNC FULLRESYNC line")
        data2 = rest2
        s2.settimeout(2.0)
        deadline = time.time() + 3
        while b"CSDBRDB1" not in data2 and time.time() < deadline:
            try:
                chunk = s2.recv(4096)
            except socket.timeout:
                break
            if not chunk:
                break
            data2 += chunk
        eq(b"CSDBRDB1" in data2, True, "PSYNC full resync carries CSDBRDB1 snapshot")
        s2.close()

        s3, line3, _ = raw_psync(mport, replid, off + 10000)
        eq(line3.startswith("+FULLRESYNC"), True, "PSYNC offset ahead of master -> +FULLRESYNC")
        s3.close()

        # 积压缓冲裁剪后，过旧偏移也回退为全量
        eq(m.val("CONFIG", "SET", "repl-backlog-size", "1024"), "OK", "set small backlog")
        eq(m.val("SET", "big", "x" * 4096), "OK", "write big value to trim backlog")
        s4, line4, _ = raw_psync(mport, replid, off)
        eq(line4.startswith("+FULLRESYNC"), True, "PSYNC trimmed-away offset -> +FULLRESYNC")
        s4.close()

        # ---- 8. 配置持久化：重启副本进程后自动恢复主从（无需重发 REPLICAOF） ----
        bigval = "z" * (4 * 1024 * 1024)
        eq(m.val("SET", "huge", bigval), "OK", "master SET 4MB value")
        eq(m.val("WAIT", "1", "5000") >= 1, True, "WAIT after huge value")
        stop_server(replica)
        replica = start_server(exe, rdir, rport)
        r.close()
        r = RespClient(port=rport)
        eq(parse_info(r.val("INFO", "replication")).get("role"), "slave",
           "restarted replica remembers role=slave")
        ok = poll(lambda: "master_link_status:up" in r.val("INFO", "replication"))
        eq(bool(ok), True, "restarted replica auto reconnects (replica.conf persisted)")
        eq(m.val("SET", "after_restart", "ar"), "OK", "master write after restart")
        eq(m.val("WAIT", "1", "5000") >= 1, True, "WAIT after replica restart")
        eq(r.val("GET", "after_restart"), "ar", "restarted replica caught up")
        eq(r.val("GET", "huge") == bigval, True, "restarted replica got 4MB value")

        # ---- 8b. 慢副本全量同步不阻塞主库 ----
        slow = socket.create_connection(("127.0.0.1", mport), timeout=5)
        slow.sendall(b"*3\r\n$8\r\nREPLCONF\r\n$14\r\nlistening-port\r\n$1\r\n0\r\n")
        slow.sendall(b"*3\r\n$5\r\nPSYNC\r\n$1\r\n?\r\n$2\r\n-1\r\n")
        time.sleep(0.2)  # 让后台同步线程开始发送大快照并阻塞在慢 socket 上
        t0 = time.time()
        eq(m.val("SET", "while_sync", "ok"), "OK", "master SET during slow full sync")
        eq(m.val("GET", "while_sync"), "ok", "master GET during slow full sync")
        dt = time.time() - t0
        eq(dt < 1.0, True, f"master responsive during slow full sync (took {dt:.3f}s)")
        eq(m.val("SET", "online_still", "1"), "OK", "master SET for online replica")
        eq(m.val("WAIT", "1", "3000") >= 1, True, "online replica ACKs during slow full sync")
        eq(r.val("GET", "online_still"), "1", "online replica got write during slow full sync")
        slow.close()

        # ---- 9. 提升为主 ----
        eq(r.val("REPLICAOF", "NO", "ONE"), "OK", "replica REPLICAOF NO ONE")
        eq(os.path.exists(os.path.join(rdir, "redis", "replica.conf")), False,
           "replica.conf removed on REPLICAOF NO ONE")
        eq(r.val("ROLE")[0], "master", "promoted ROLE master")
        eq(r.val("SET", "promoted", "pv"), "OK", "promoted replica writable")
        eq(m.val("SET", "master_only", "mv"), "OK", "old master write")
        time.sleep(0.4)
        eq(r.val("GET", "master_only"), None, "promoted node no longer follows old master")

        # ---- 10. 错误参数 ----
        res = m.cmd("REPLICAOF", "127.0.0.1", "notaport")
        eq(res[0], "error", "REPLICAOF bad port error")
        res = m.cmd("SLAVEOF", "127.0.0.1", "0")
        eq(res[0], "error", "SLAVEOF invalid port error")

        print("Replication tests passed")
    finally:
        try:
            m.close()
        except Exception:
            pass
        try:
            r.close()
        except Exception:
            pass
        stop_server(replica)
        stop_server(master)


if __name__ == "__main__":
    base = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    exe = os.path.join(base, "build", "csdbm.exe")
    mport = int(sys.argv[1]) if len(sys.argv) > 1 else 16500
    rport = int(sys.argv[2]) if len(sys.argv) > 2 else 16501
    run_tests(exe, os.path.join(base, "build", "repl-test"), mport, rport)