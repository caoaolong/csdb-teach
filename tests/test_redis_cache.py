#!/usr/bin/env python3
"""CSDBM Redis-compatible cache service end-to-end test (RESP2/RESP3)."""
import socket
import sys
import time


class RespClient:
    def __init__(self, host="127.0.0.1", port=16379):
        self.sock = socket.create_connection((host, port), timeout=5)
        self.buf = b""

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass

    def _read_line(self):
        while b"\r\n" not in self.buf:
            chunk = self.sock.recv(4096)
            if not chunk:
                raise ConnectionError("connection closed")
            self.buf += chunk
        line, self.buf = self.buf.split(b"\r\n", 1)
        return line

    def _read_exact(self, n):
        while len(self.buf) < n:
            chunk = self.sock.recv(4096)
            if not chunk:
                raise ConnectionError("connection closed")
            self.buf += chunk
        data, self.buf = self.buf[:n], self.buf[n:]
        return data

    def read(self):
        line = self._read_line()
        prefix, rest = line[:1], line[1:]
        if prefix == b"+":
            return ("simple", rest.decode("utf-8", "replace"))
        if prefix == b"-":
            return ("error", rest.decode("utf-8", "replace"))
        if prefix == b":":
            return ("int", int(rest))
        if prefix == b"$":
            n = int(rest)
            if n == -1:
                return ("bulk", None)
            data = self._read_exact(n + 2)[:-2]
            return ("bulk", data)
        if prefix == b"*":
            n = int(rest)
            if n == -1:
                return ("array", None)
            return ("array", [self.read() for _ in range(n)])
        if prefix == b"%":
            n = int(rest)
            out = {}
            for _ in range(n):
                k = self.read()
                v = self.read()
                out[k[1]] = v
            return ("map", out)
        if prefix == b"~":
            n = int(rest)
            return ("set", [self.read() for _ in range(n)])
        if prefix == b">":
            n = int(rest)
            return ("push", [self.read() for _ in range(n)])
        if prefix == b"_":
            return ("null", None)
        if prefix == b",":
            return ("double", float(rest))
        if prefix == b"#":
            return ("bool", rest == b"t")
        if prefix == b"=":
            n = int(rest)
            data = self._read_exact(n + 2)[:-2]
            return ("bulk", data)
        raise ValueError(f"unknown RESP prefix: {prefix!r} line={line!r}")

    def cmd(self, *args):
        parts = [b"*%d\r\n" % len(args)]
        for a in args:
            if isinstance(a, str):
                a = a.encode()
            elif isinstance(a, int):
                a = str(a).encode()
            parts.append(b"$%d\r\n" % len(a) + a + b"\r\n")
        self.sock.sendall(b"".join(parts))
        return self.read()

    def val(self, *args):
        t, v = self.cmd(*args)
        assert t not in ("error",), f"command {args} failed: {t} {v}"
        return self.decode((t, v))

    def decode(self, item):
        t, v = item
        if t in ("simple", "bulk", "error"):
            return v.decode() if isinstance(v, bytes) else v
        if t in ("int", "double", "bool"):
            return v
        if t in ("array", "set", "push"):
            return None if v is None else [self.decode(x) for x in v]
        if t == "map":
            return {k.decode() if isinstance(k, bytes) else k: self.decode(vv) for k, vv in v.items()}
        if t == "null":
            return None
        return v


def eq(actual, expected, label):
    if actual != expected:
        raise AssertionError(f"{label}: expected {expected!r}, got {actual!r}")
    print(f"  ok: {label}")


def run_tests(port):
    # ---- RESP3 basics & connection commands ----
    c = RespClient(port=port)
    hello = c.cmd("HELLO", "3")
    eq(hello[0], "map", "HELLO 3 returns RESP3 map")
    hmap = c.decode(hello)
    eq(hmap["server"], "redis", "HELLO server=redis")
    eq(hmap["proto"], 3, "HELLO proto=3")
    eq(c.decode(c.cmd("CLIENT", "SETINFO", "LIB-NAME", "lettuce")), "OK", "CLIENT SETINFO")
    eq(c.decode(c.cmd("CLIENT", "MAINT_NOTIFICATIONS", "ON")), "OK", "CLIENT MAINT_NOTIFICATIONS")
    eq(c.decode(c.cmd("SELECT", "5")), "OK", "SELECT 5")
    eq(c.decode(c.cmd("FLUSHDB")), "OK", "FLUSHDB")
    eq(c.decode(c.cmd("READONLY")), "OK", "READONLY")
    eq(c.decode(c.cmd("READWRITE")), "OK", "READWRITE")
    eq(c.decode(c.cmd("PING")), "PONG", "PING")

    # ---- string / key commands ----
    eq(c.val("SET", "s", "hello"), "OK", "SET")
    eq(c.val("GET", "s"), "hello", "GET")
    eq(c.val("SET", "s2", "v", "EX", "100"), "OK", "SET EX")
    if c.val("TTL", "s2") <= 0:
        raise AssertionError("TTL should be positive")
    print("  ok: TTL > 0")
    eq(c.val("PEXPIRE", "s2", "60"), 1, "PEXPIRE")
    time.sleep(0.12)
    eq(c.val("GET", "s2"), None, "key expired lazily")
    eq(c.val("SET", "n", "10"), "OK", "SET n")
    eq(c.val("INCRBY", "n", "5"), 15, "INCRBY")
    eq(c.val("INCRBYFLOAT", "f", "1.5"), "1.5", "INCRBYFLOAT")
    eq(c.val("MSET", "a", "1", "b", "2"), "OK", "MSET")
    eq(c.val("MGET", "a", "b", "missing"), ["1", "2", None], "MGET")
    eq(c.val("APPEND", "s", "!"), 6, "APPEND")
    eq(c.val("STRLEN", "s"), 6, "STRLEN")
    eq(c.val("SET", "g", "val"), "OK", "SET g")
    eq(c.val("GETDEL", "g"), "val", "GETDEL")
    eq(c.val("GET", "g"), None, "GETDEL removed")
    eq(c.val("EXISTS", "a", "nope"), 1, "EXISTS")
    eq(c.val("TYPE", "a"), "string", "TYPE")
    eq(c.val("SETNX", "a", "x"), 0, "SETNX existing")
    eq(c.val("SETNX", "newk", "x"), 1, "SETNX new")
    keys = c.val("KEYS", "*")
    if "s" not in keys:
        raise AssertionError(f"KEYS missing s: {keys}")
    print("  ok: KEYS")
    scan = c.val("SCAN", "0")
    eq(scan[0], "0", "SCAN cursor complete")

    # ---- collections ----
    eq(c.val("RPUSH", "l", "a", "b", "c"), 3, "RPUSH")
    eq(c.val("LRANGE", "l", "0", "-1"), ["a", "b", "c"], "LRANGE")
    eq(c.val("LPOP", "l"), "a", "LPOP")
    eq(c.val("LLEN", "l"), 2, "LLEN")
    eq(c.val("LPUSH", "bl", "v1"), 1, "LPUSH for BLPOP")
    eq(c.val("BLPOP", "bl", "1"), ["bl", "v1"], "BLPOP")
    eq(c.val("HSET", "h", "f1", "v1", "f2", "v2"), 2, "HSET")
    hgetall = c.cmd("HGETALL", "h")
    eq(hgetall[0], "map", "HGETALL RESP3 map")
    eq(c.decode(hgetall), {"f1": "v1", "f2": "v2"}, "HGETALL values")
    eq(c.val("HGET", "h", "f1"), "v1", "HGET")
    eq(c.val("HINCRBY", "h", "cnt", "3"), 3, "HINCRBY")
    eq(c.val("HDEL", "h", "f2"), 1, "HDEL")
    eq(c.val("SADD", "set1", "x", "y", "x"), 2, "SADD")
    members = sorted(c.val("SMEMBERS", "set1"))
    eq(members, ["x", "y"], "SMEMBERS")
    eq(c.val("SISMEMBER", "set1", "x"), 1, "SISMEMBER")
    eq(c.val("ZADD", "z", "1", "a", "2", "b"), 2, "ZADD")
    zrange = c.cmd("ZRANGE", "z", "0", "-1", "WITHSCORES")
    eq(zrange[0], "array", "ZRANGE WITHSCORES RESP3 nested array")
    eq(c.decode(zrange), [["a", 1.0], ["b", 2.0]], "ZRANGE values")
    eq(c.val("ZSCORE", "z", "b"), 2.0, "ZSCORE")
    eq(c.val("ZCARD", "z"), 2, "ZCARD")

    # ---- errors ----
    t, v = c.cmd("GET", "l")
    eq(t, "error", "GET list -> error")
    if not v.startswith("WRONGTYPE"):
        raise AssertionError(f"expected WRONGTYPE, got {v!r}")
    print("  ok: WRONGTYPE")
    t, _ = c.cmd("SELECT", "99")
    eq(t, "error", "SELECT out of range")

    # ---- transactions ----
    eq(c.val("SELECT", "5"), "OK", "SELECT 5 again")
    eq(c.val("MULTI"), "OK", "MULTI")
    eq(c.val("SET", "tx", "1"), "QUEUED", "queued SET")
    eq(c.val("INCR", "tx"), "QUEUED", "queued INCR")
    eq(c.val("EXEC"), ["OK", 2], "EXEC")
    eq(c.val("GET", "tx"), "2", "transaction result")

    # ---- scripting (pig DistributedLock) ----
    lock_lua = "if redis.call('get', KEYS[1]) == ARGV[1] then return redis.call('del', KEYS[1]) else return 0 end"
    eq(c.val("SET", "lock:1", "owner"), "OK", "SET lock")
    eq(c.val("EVAL", "if redis.call('get', KEYS[1]) == ARGV[1] then return redis.call('del', KEYS[1]) else return 0 end", "1", "lock:1", "other"), 0, "EVAL release wrong owner")
    eq(c.val("EVAL", lock_lua, "1", "lock:1", "owner"), 1, "EVAL release owner")
    eq(c.val("EVAL", "return 1 + 2", "0"), 3, "EVAL arithmetic")
    eq(c.val("EVAL", "return redis.call('set', KEYS[1], ARGV[1])", "1", "evk", "evv"), "OK", "EVAL redis.call set")
    eq(c.val("GET", "evk"), "evv", "EVAL wrote key")
    sha = c.val("SCRIPT", "LOAD", "return redis.version and 'x' or 'ok'")
    eq(c.val("EVALSHA", sha, "0"), "ok", "EVALSHA")

    # ---- admin commands ----
    info = c.val("INFO")
    if "redis_version:7.0.0" not in info:
        raise AssertionError("INFO missing redis_version")
    print("  ok: INFO")
    if c.val("DBSIZE") <= 0:
        raise AssertionError("DBSIZE should be > 0")
    print("  ok: DBSIZE")
    eq(c.decode(c.cmd("CONFIG", "GET", "appendonly")), {"appendonly": "yes"}, "CONFIG GET appendonly")
    eq(c.decode(c.cmd("CONFIG", "SET", "appendfsync", "always")), "OK", "CONFIG SET appendfsync")
    if c.val("COMMAND", "COUNT") < 50:
        raise AssertionError("COMMAND COUNT too small")
    print("  ok: COMMAND COUNT")
    eq(c.cmd("COMMAND", "INFO", "get")[0], "array", "COMMAND INFO")
    eq(c.cmd("COMMAND", "DOCS", "get")[0], "map", "COMMAND DOCS")
    eq(c.cmd("MEMORY", "USAGE", "s")[0], "int", "MEMORY USAGE")
    eq(c.cmd("TIME")[0], "array", "TIME")
    eq(c.decode(c.cmd("ROLE"))[0], "master", "ROLE")
    eq(c.val("WAIT", "0", "0"), 0, "WAIT")
    eq(c.cmd("LOLWUT")[0], "bulk", "LOLWUT")
    eq(c.cmd("PUBSUB", "CHANNELS")[0], "array", "PUBSUB CHANNELS")
    eq(c.cmd("PUBSUB", "NUMPAT")[0], "int", "PUBSUB NUMPAT")

    # ---- pubsub ----
    sub = RespClient(port=port)
    sub.cmd("HELLO", "3")
    sub.cmd("CLIENT", "SETINFO", "LIB-NAME", "lettuce")
    sub.cmd("SELECT", "5")
    r = sub.cmd("SUBSCRIBE", "ch1")
    eq(r[0], "push", "SUBSCRIBE push")
    eq(c.decode(r), ["subscribe", "ch1", 1], "subscribe ack")
    eq(c.val("PUBLISH", "ch1", "hello"), 1, "PUBLISH receivers")
    msg = sub.read()
    eq(msg[0], "push", "message is push")
    eq(c.decode(msg), ["message", "ch1", "hello"], "pubsub message")
    r = sub.cmd("PSUBSCRIBE", "news.*")
    eq(c.decode(r), ["psubscribe", "news.*", 2], "psubscribe ack")
    eq(c.val("PUBLISH", "news.tech", "t"), 1, "PUBLISH pattern receivers")
    msg = sub.read()
    eq(c.decode(msg), ["pmessage", "news.*", "news.tech", "t"], "pmessage")
    eq(c.decode(sub.cmd("UNSUBSCRIBE", "ch1")), ["unsubscribe", "ch1", 1], "UNSUBSCRIBE")
    eq(c.decode(sub.cmd("PUNSUBSCRIBE")), ["punsubscribe", "news.*", 0], "PUNSUBSCRIBE")
    sub.close()

    # ---- RESP2 connection ----
    c2 = RespClient(port=port)
    eq(c2.decode(c2.cmd("PING")), "PONG", "RESP2 PING")
    eq(c2.decode(c2.cmd("SELECT", "5")), "OK", "RESP2 SELECT")
    h2 = c2.cmd("HGETALL", "h")
    eq(h2[0], "array", "RESP2 HGETALL flat array")
    flat = c2.decode(h2)
    if "f1" not in flat or "v1" not in flat:
        raise AssertionError(f"RESP2 HGETALL missing fields: {flat}")
    print("  ok: RESP2 HGETALL")
    hello2 = c2.cmd("HELLO", "2")
    eq(hello2[0], "array", "HELLO 2 returns flat map in RESP2")
    c2.close()

    # ---- persistence commands + AOF ----
    eq(c.val("SAVE"), "OK", "SAVE")
    eq(c.val("LASTSAVE") > 0, True, "LASTSAVE")
    eq(c.decode(c.cmd("BGREWRITEAOF")), "Background append only file rewriting started", "BGREWRITEAOF")
    eq(c.val("SET", "after_rewrite", "persist-me"), "OK", "SET after rewrite")
    time.sleep(0.2)
    c.close()
    print("RESP tests passed")


if __name__ == "__main__":
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 16379
    run_tests(port)