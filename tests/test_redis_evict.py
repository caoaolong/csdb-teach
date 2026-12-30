#!/usr/bin/env python3
"""CSDBM Redis-compatible cache: maxmemory & eviction end-to-end test."""
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from test_redis_cache import RespClient, eq


def used_memory(c):
    info = c.val("INFO", "memory")
    for line in info.splitlines():
        if line.startswith("used_memory:"):
            return int(line.split(":", 1)[1])
    raise AssertionError("INFO memory missing used_memory")


def info_int(c, field):
    info = c.val("INFO")
    for line in info.splitlines():
        if line.startswith(field + ":"):
            return int(line.strip().split(":", 1)[1])
    raise AssertionError(f"INFO missing {field}")


def order_int(c, *args):
    t, v = c.cmd(*args)
    assert t == "int", f"{args} expected int, got {t} {v}"
    return v


def wait_recount(c, timeout=4.0):
    """Wait for cron recount to reflect writes (only needed for maxmemory>0 idle checks)."""
    time.sleep(0.1)


def run_tests(port):
    c = RespClient(port=port)
    c.cmd("HELLO", "3")
    c.val("SELECT", "0")
    eq(c.val("FLUSHALL"), "OK", "FLUSHALL reset")
    eq(c.val("CONFIG", "SET", "maxmemory", "0"), "OK", "maxmemory off")
    eq(c.val("CONFIG", "SET", "maxmemory-policy", "noeviction"), "OK", "policy noeviction")

    # ---- 1. CONFIG validation / units ----
    t, v = c.cmd("CONFIG", "SET", "maxmemory-policy", "bogus-policy")
    eq(t, "error", "bogus policy rejected")
    if "maxmemory-policy" not in v:
        raise AssertionError(f"unexpected error text: {v}")
    print("  ok: invalid policy message mentions argument")

    eq(c.val("CONFIG", "SET", "maxmemory", "10kb"), "OK", "SET maxmemory 10kb")
    eq(c.decode(c.cmd("CONFIG", "GET", "maxmemory")), {"maxmemory": "10240"}, "10kb -> 10240")
    eq(c.val("CONFIG", "SET", "maxmemory", "2m"), "OK", "SET maxmemory 2m")
    eq(c.decode(c.cmd("CONFIG", "GET", "maxmemory")), {"maxmemory": "2000000"}, "2m -> 2000000")
    eq(c.val("CONFIG", "SET", "maxmemory", "1g"), "OK", "SET maxmemory 1g")
    eq(c.decode(c.cmd("CONFIG", "GET", "maxmemory")), {"maxmemory": "1000000000"}, "1g -> 1e9")
    t, _ = c.cmd("CONFIG", "SET", "maxmemory", "12xb")
    eq(t, "error", "bad maxmemory unit rejected")
    eq(c.val("CONFIG", "SET", "maxmemory-samples", "7"), "OK", "SET maxmemory-samples")
    eq(c.decode(c.cmd("CONFIG", "GET", "maxmemory-samples")), {"maxmemory-samples": "7"}, "samples=7")
    t, _ = c.cmd("CONFIG", "SET", "maxmemory-samples", "0")
    eq(t, "error", "samples 0 rejected")
    eq(c.val("CONFIG", "SET", "maxmemory-samples", "5"), "OK", "restore samples")
    eq(c.val("CONFIG", "SET", "maxmemory", "0"), "OK", "maxmemory off again")

    # ---- 2. noeviction: OOM rejected, frees still allowed, accounting exact ----
    eq(c.val("FLUSHALL"), "OK", "FLUSHALL")
    base = used_memory(c)
    eq(c.val("SET", "acct:k", "a" * 1000), "OK", "SET acct:k")
    u1 = used_memory(c)
    if not (u1 > base + 1000):
        raise AssertionError(f"used_memory did not grow: base={base} u1={u1}")
    print("  ok: SET grows used_memory")
    n = c.val("APPEND", "acct:k", "b" * 5000)
    eq(n, 6000, "APPEND length")
    u2 = used_memory(c)
    if not (u2 > u1 + 4000):
        raise AssertionError(f"APPEND in-place delta not tracked: u1={u1} u2={u2}")
    print("  ok: APPEND in-place growth tracked")
    eq(c.val("DEL", "acct:k"), 1, "DEL acct:k")
    u3 = used_memory(c)
    if abs(u3 - base) > 256:
        raise AssertionError(f"accounting drift after DEL: base={base} u3={u3}")
    print("  ok: DEL returns used_memory to baseline")

    # collections in-place growth then delete
    for i in range(50):
        c.val("RPUSH", "acct:l", "v" * 100)
    eq(c.val("HSET", "acct:h", "f", "x" * 500), 1, "HSET")
    eq(c.val("SADD", "acct:s", *[f"m{i}-" + "m" * 40 for i in range(20)]), 20, "SADD")
    eq(c.val("ZADD", "acct:z", "1", "a" * 100, "2", "b" * 100), 2, "ZADD")
    ub = used_memory(c)
    eq(c.val("LPUSH", "acct:l", "w" * 3000), 51, "LPUSH big")
    ua = used_memory(c)
    if not (ua > ub + 2800):
        raise AssertionError(f"LPUSH in-place delta not tracked: ub={ub} ua={ua}")
    print("  ok: collection in-place growth tracked")
    eq(c.val("FLUSHALL"), "OK", "FLUSHALL")
    eq(used_memory(c), base, "FLUSHALL restores exact baseline")

    # EVAL inner write accounted once
    eq(c.val("EVAL", "return redis.call('set', KEYS[1], ARGV[1])", "1", "evk", "z" * 700), "OK", "EVAL set")
    ue = used_memory(c)
    if not (ue > base + 650):
        raise AssertionError(f"EVAL write not tracked: base={base} ue={ue}")
    eq(c.val("DEL", "evk"), 1, "DEL evk")
    if abs(used_memory(c) - base) > 256:
        raise AssertionError("EVAL accounting double counted")
    print("  ok: EVAL write accounted once")

    # noeviction OOM behaviour
    eq(c.val("FLUSHALL"), "OK", "FLUSHALL for OOM")
    eq(c.val("CONFIG", "RESETSTAT"), "OK", "RESETSTAT")
    base = used_memory(c)
    limit = base + 4500
    eq(used_memory(c), base, "baseline before limit")
    eq(c.val("CONFIG", "SET", "maxmemory", str(limit)), "OK", "set tight maxmemory")
    ok_count = 0
    saw_oom = False
    for i in range(60):
        t, v = c.cmd("SET", f"oom:{i}", "x" * 900)
        if t == "error":
            if not v.startswith("OOM"):
                raise AssertionError(f"expected OOM error, got {v}")
            saw_oom = True
            break
        ok_count += 1
    eq(saw_oom, True, "noeviction rejects write with OOM")
    if ok_count < 2:
        raise AssertionError(f"expected several writes before OOM, got {ok_count}")
    print(f"  ok: OOM after {ok_count} writes")
    if used_memory(c) <= limit:
        raise AssertionError("expected used_memory over limit after last accepted write")
    print("  ok: next command sees over-limit and rejects")
    eq(info_int(c, "evicted_keys"), 0, "noeviction does not evict")
    # reads still work
    eq(c.val("GET", "oom:0"), "x" * 900, "GET allowed over limit")
    # frees still allowed over limit
    eq(c.val("DEL", "oom:0"), 1, "DEL allowed over limit")
    eq(c.val("GET", "oom:0"), None, "key really deleted")
    # now a write should fit again
    eq(c.val("SET", "oom:again", "y" * 500), "OK", "SET fits after freeing")
    # 用一条大写入把用量推过上限（命令开始前未超限所以允许执行），下一条命令应被拒绝
    t, v = c.cmd("SET", "oom:big", "z" * 4000)
    if t == "error":
        # 若上一条已经超限，直接验证拒绝即可
        eq(v.startswith("OOM"), True, "big SET rejected with OOM")
    t, v = c.cmd("MSET", "oom:a", "x" * 2000, "oom:b", "y" * 2000)
    eq(t, "error", "MSET rejected when too large")
    if not v.startswith("OOM"):
        raise AssertionError(f"expected OOM for MSET, got {v}")
    eq(c.val("CONFIG", "SET", "maxmemory", "0"), "OK", "maxmemory off")

    # ---- 3. allkeys-lru ----
    eq(c.val("FLUSHALL"), "OK", "FLUSHALL lru")
    eq(c.val("CONFIG", "SET", "maxmemory-policy", "allkeys-lru"), "OK", "policy allkeys-lru")
    nkeys = 200
    for i in range(nkeys):
        c.val("SET", f"lru:{i}", "v" * 500)
    time.sleep(0.02)
    for i in range(nkeys - 10, nkeys):
        c.val("GET", f"lru:{i}")
    full = used_memory(c)
    limit = int(full * 0.7)
    eq(c.val("CONFIG", "SET", "maxmemory", str(limit)), "OK", "set lru limit")
    # trigger eviction with a read
    c.val("GET", "lru:199")
    time.sleep(0.05)
    used = used_memory(c)
    if used > limit:
        raise AssertionError(f"used_memory {used} still above limit {limit}")
    print("  ok: allkeys-lru brought memory under limit")
    size = c.val("DBSIZE")
    if not (0 < size < nkeys):
        raise AssertionError(f"expected eviction, dbsize={size}")
    print(f"  ok: dbsize {nkeys} -> {size}")
    evicted = info_int(c, "evicted_keys")
    if evicted <= 0:
        raise AssertionError("evicted_keys statistic not incremented")
    print(f"  ok: evicted_keys={evicted}")
    missing_hot = [i for i in range(nkeys - 10, nkeys) if c.val("GET", f"lru:{i}") is None]
    eq(missing_hot, [], "recently used keys survived LRU")
    c.val("CONFIG", "SET", "maxmemory", "0")

    # ---- 4. volatile-lru ----
    eq(c.val("FLUSHALL"), "OK", "FLUSHALL volatile-lru")
    eq(c.val("CONFIG", "SET", "maxmemory-policy", "volatile-lru"), "OK", "policy volatile-lru")
    for i in range(60):
        c.val("SET", f"p:{i}", "v" * 400)
        c.val("SET", f"vl:{i}", "v" * 400, "EX", "1000")
    full = used_memory(c)
    limit = int(full * 0.75)
    eq(c.val("CONFIG", "SET", "maxmemory", str(limit)), "OK", "set volatile-lru limit")
    c.val("GET", "p:0")  # trigger eviction pass
    time.sleep(0.05)
    if used_memory(c) > limit:
        raise AssertionError(f"over limit: {used_memory(c)} > {limit}")
    print("  ok: volatile-lru under limit")
    pkeys = c.val("KEYS", "p:*")
    eq(len(pkeys), 60, "persistent keys untouched by volatile-lru")
    vkeys = c.val("KEYS", "vl:*")
    if not (0 < len(vkeys) < 60):
        raise AssertionError(f"volatile keys should be partially evicted, got {len(vkeys)}")
    print(f"  ok: volatile-lru kept all persistent, volatile left={len(vkeys)}")

    # squeeze until no volatile keys remain -> then OOM for growth commands
    eq(c.val("CONFIG", "SET", "maxmemory", "1"), "OK", "near-zero limit")
    c.val("GET", "p:0")
    time.sleep(0.05)
    eq(len(c.val("KEYS", "vl:*")), 0, "all volatile keys evicted")
    eq(len(c.val("KEYS", "p:*")), 60, "persistent keys still present")
    t, v = c.cmd("SET", "newkey", "v")
    eq(t, "error", "over limit with no volatile candidates -> OOM")
    if not v.startswith("OOM"):
        raise AssertionError(f"expected OOM, got {v}")
    print("  ok: volatile-lru OOM when no volatile keys remain")
    c.val("CONFIG", "SET", "maxmemory", "0")

    # ---- 5. volatile-ttl ----
    eq(c.val("FLUSHALL"), "OK", "FLUSHALL volatile-ttl")
    eq(c.val("CONFIG", "SET", "maxmemory-policy", "volatile-ttl"), "OK", "policy volatile-ttl")
    for i in range(50):
        c.val("SET", f"long:{i}", "v" * 400, "EX", "3000")
        c.val("SET", f"short:{i}", "v" * 400, "EX", "60")
    full = used_memory(c)
    limit = int(full * 0.8)
    eq(c.val("CONFIG", "SET", "maxmemory", str(limit)), "OK", "set volatile-ttl limit")
    c.val("GET", "long:0")
    time.sleep(0.05)
    if used_memory(c) > limit:
        raise AssertionError(f"over limit: {used_memory(c)} > {limit}")
    long_left = len(c.val("KEYS", "long:*"))
    short_left = len(c.val("KEYS", "short:*"))
    # 采样淘汰是近似的：should 几乎全部先淘汰短 TTL，允许极少量采样误选
    if long_left < 45:
        raise AssertionError(f"volatile-ttl evicted too many long-ttl keys: {long_left}/50")
    if not (0 < short_left < 50):
        raise AssertionError(f"short ttl keys should be partially evicted: {short_left}")
    print(f"  ok: volatile-ttl evicted shortest first, long left={long_left} short left={short_left}")
    c.val("CONFIG", "SET", "maxmemory", "0")

    # ---- 6. allkeys-random ----
    eq(c.val("FLUSHALL"), "OK", "FLUSHALL random")
    eq(c.val("CONFIG", "SET", "maxmemory-policy", "allkeys-random"), "OK", "policy allkeys-random")
    for i in range(120):
        c.val("SET", f"rnd:{i}", "v" * 300)
    full = used_memory(c)
    limit = int(full * 0.5)
    eq(c.val("CONFIG", "SET", "maxmemory", str(limit)), "OK", "set random limit")
    c.val("GET", "rnd:0")
    time.sleep(0.05)
    if used_memory(c) > limit:
        raise AssertionError(f"over limit: {used_memory(c)} > {limit}")
    size = c.val("DBSIZE")
    if not (0 < size < 120):
        raise AssertionError(f"allkeys-random did not evict: dbsize={size}")
    print(f"  ok: allkeys-random dbsize={size} within limit")
    c.val("CONFIG", "SET", "maxmemory", "0")

    # ---- 7. WATCH invalidated by eviction ----
    eq(c.val("FLUSHALL"), "OK", "FLUSHALL watch")
    eq(c.val("CONFIG", "SET", "maxmemory-policy", "allkeys-random"), "OK", "policy allkeys-random")
    for i in range(30):
        c.val("SET", f"w:{i}", "v" * 300)
    w = RespClient(port=port)
    eq(w.val("WATCH", "w:0"), "OK", "WATCH w:0")
    eq(c.val("CONFIG", "SET", "maxmemory", "1"), "OK", "final squeeze limit")
    c.val("GET", "w:1")
    time.sleep(0.05)
    eq(c.val("EXISTS", "w:0"), 0, "w:0 evicted")
    eq(w.val("MULTI"), "OK", "MULTI")
    eq(w.val("SET", "w:tx", "1"), "QUEUED", "queued")
    eq(w.val("EXEC"), None, "WATCH aborted by eviction")
    w.close()
    print("  ok: WATCH invalidated on eviction")
    c.val("CONFIG", "SET", "maxmemory", "0")

    # ---- 8. after eviction INFO/DB consistency & cleanup ----
    eq(c.val("FLUSHALL"), "OK", "final FLUSHALL")
    eq(c.val("CONFIG", "SET", "maxmemory-policy", "noeviction"), "OK", "restore policy")
    c.close()
    print("EVICT tests passed")


if __name__ == "__main__":
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 16379
    run_tests(port)