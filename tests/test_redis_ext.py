#!/usr/bin/env python3
"""CSDBM 扩展命令与数据结构测试：位操作 / HyperLogLog / GEO / Stream。"""
import math
import sys
import threading
import time

from test_redis_cache import RespClient, eq


def raw_cmd(c, *args):
    t, v = c.cmd(*args)
    assert t != "error", f"command {args} failed: {t} {v}"
    return v


def run_tests(port):
    c = RespClient(port=port)
    c.val("FLUSHALL")

    # ---------------- BIT ----------------
    print("-- bit operations --")
    c.val("SET", "bits", "foobar")
    eq(c.val("BITCOUNT", "bits"), 26, "BITCOUNT whole string")
    eq(c.val("BITCOUNT", "bits", "0", "0"), 4, "BITCOUNT first byte")
    eq(c.val("BITCOUNT", "bits", "1", "1"), 6, "BITCOUNT second byte")
    eq(c.val("BITCOUNT", "bits", "0", "5", "BIT"), 3, "BITCOUNT BIT mode")
    eq(c.val("BITCOUNT", "bits", "1", "1", "BYTE"), 6, "BITCOUNT BYTE mode")
    eq(c.val("BITCOUNT", "no_such_key"), 0, "BITCOUNT missing")

    raw_cmd(c, "SET", "b1", b"\xff")
    eq(c.val("BITCOUNT", "b1"), 8, "BITCOUNT all ones")
    eq(c.val("BITPOS", "b1", "1"), 0, "BITPOS 1 in all ones")
    eq(c.val("BITPOS", "b1", "0"), 8, "BITPOS 0 in all ones returns strlen*8")
    eq(c.val("BITPOS", "b1", "0", "0", "0"), -1, "BITPOS 0 with explicit range")
    raw_cmd(c, "SET", "b2", b"\x00\xff")
    eq(c.val("BITPOS", "b2", "1"), 8, "BITPOS 1 skips zero byte")
    eq(c.val("BITPOS", "b2", "1", "0", "0"), -1, "BITPOS 1 range excludes")
    eq(c.val("BITPOS", "b2", "0"), 0, "BITPOS 0 at start")
    eq(c.val("BITPOS", "no_such_key", "1"), -1, "BITPOS missing bit 1")
    eq(c.val("BITPOS", "no_such_key", "0"), 0, "BITPOS missing bit 0")

    c.val("SET", "k1", "abc")
    c.val("SET", "k2", "xyz")
    eq(c.val("BITOP", "AND", "d_and", "k1", "k2"), 3, "BITOP AND")
    eq(raw_cmd(c, "GET", "d_and"), bytes(a & b for a, b in zip(b"abc", b"xyz")), "BITOP AND bytes")
    eq(c.val("BITOP", "OR", "d_or", "k1", "k2"), 3, "BITOP OR")
    eq(raw_cmd(c, "GET", "d_or"), bytes(a | b for a, b in zip(b"abc", b"xyz")), "BITOP OR bytes")
    eq(c.val("BITOP", "XOR", "d_xor", "k1", "k2"), 3, "BITOP XOR")
    eq(raw_cmd(c, "GET", "d_xor"), bytes(a ^ b for a, b in zip(b"abc", b"xyz")), "BITOP XOR bytes")
    eq(c.val("BITOP", "NOT", "d_not", "k1"), 3, "BITOP NOT")
    eq(raw_cmd(c, "GET", "d_not"), bytes((~a) & 0xFF for a in b"abc"), "BITOP NOT bytes")
    eq(c.val("BITOP", "OR", "d_or", "k1", "missing"), 3, "BITOP OR with missing key")
    eq(raw_cmd(c, "GET", "d_or"), b"abc", "BITOP OR missing treated as zero")
    eq(c.val("BITOP", "AND", "d_none", "m1", "m2"), 0, "BITOP all missing length 0")
    eq(c.val("EXISTS", "d_none"), 0, "BITOP all missing deletes dest")
    t, _ = c.cmd("BITOP", "NOT", "d_bad", "k1", "k2")
    eq(t, "error", "BITOP NOT with 2 sources errors")
    c.val("RPUSH", "alist", "x")
    t, _ = c.cmd("BITCOUNT", "alist")
    eq(t, "error", "BITCOUNT wrongtype")

    # ---------------- HLL ----------------
    print("-- HyperLogLog --")
    eq(c.val("PFADD", "hll"), 1, "PFADD empty creates key")
    eq(c.val("PFCOUNT", "hll"), 0, "PFCOUNT empty HLL")
    eq(c.val("PFADD", "hll", "a", "b", "c"), 1, "PFADD adds elements")
    eq(c.val("PFADD", "hll", "a", "b"), 0, "PFADD duplicate returns 0")
    eq(c.val("PFCOUNT", "hll"), 3, "PFCOUNT small exact-ish")
    eq(c.val("TYPE", "hll"), "string", "HLL is string type")
    eq(c.val("PFADD", "hll2", "d", "e"), 1, "PFADD second HLL")
    eq(c.val("PFMERGE", "hll_merged", "hll", "hll2"), "OK", "PFMERGE")
    eq(c.val("PFCOUNT", "hll_merged"), 5, "PFCOUNT merged")
    eq(c.val("PFCOUNT", "hll", "hll2"), 5, "PFCOUNT multiple keys union")
    eq(c.val("PFCOUNT", "hll_missing"), 0, "PFCOUNT missing")
    c.val("PFADD", "hll_big", *[f"user:{i}" for i in range(1000)])
    cnt = c.val("PFCOUNT", "hll_big")
    if not (900 <= cnt <= 1100):
        raise AssertionError(f"PFCOUNT 1000 elements out of range: {cnt}")
    print(f"  ok: PFCOUNT 1000 elements = {cnt}")
    c.val("SET", "not_hll", "abc")
    t, _ = c.cmd("PFCOUNT", "not_hll")
    eq(t, "error", "PFCOUNT invalid HLL string errors")
    t, _ = c.cmd("PFADD", "not_hll", "x")
    eq(t, "error", "PFADD invalid HLL string errors")

    # ---------------- GEO ----------------
    print("-- GEO --")
    eq(c.val("GEOADD", "sicily", "13.361389", "38.115556", "Palermo",
             "15.087269", "37.502669", "Catania"), 2, "GEOADD two cities")
    eq(c.val("TYPE", "sicily"), "zset", "GEO key is zset")
    eq(c.val("ZCARD", "sicily"), 2, "GEO uses zset storage")
    eq(c.val("GEOADD", "sicily", "NX", "13.361389", "38.115556", "Palermo"), 0, "GEOADD NX")
    eq(c.val("GEOADD", "sicily", "XX", "CH", "13.361389", "38.115556", "Palermo"), 0,
       "GEOADD XX CH unchanged")
    pos = c.val("GEOPOS", "sicily", "Palermo", "missing")
    eq(len(pos), 2, "GEOPOS result count")
    lon, lat = float(pos[0][0]), float(pos[0][1])
    if abs(lon - 13.361389) > 1e-3 or abs(lat - 38.115556) > 1e-3:
        raise AssertionError(f"GEOPOS Palermo inaccurate: {lon},{lat}")
    print(f"  ok: GEOPOS Palermo ~= {lon:.4f},{lat:.4f}")
    eq(pos[1], None, "GEOPOS missing member is nil")

    dist_km = float(c.val("GEODIST", "sicily", "Palermo", "Catania", "km"))
    if not (160.0 <= dist_km <= 172.0):
        raise AssertionError(f"GEODIST Palermo-Catania out of range: {dist_km}")
    print(f"  ok: GEODIST Palermo-Catania = {dist_km:.4f} km")
    eq(c.val("GEODIST", "sicily", "Palermo", "missing", "km"), None, "GEODIST missing member")
    if c.val("GEODIST", "sicily", "Palermo", "Catania", "m") is None:
        raise AssertionError("GEODIST meters returned nil")
    print("  ok: GEODIST meters returns value")
    t, _ = c.cmd("GEODIST", "sicily", "Palermo", "Catania", "parsec")
    eq(t, "error", "GEODIST bad unit")

    hashes = c.val("GEOHASH", "sicily", "Palermo", "Catania", "missing")
    eq(len(hashes), 3, "GEOHASH count")
    if not hashes[0].startswith("sqc8b49") or not hashes[1].startswith("sqdtr7"):
        raise AssertionError(f"GEOHASH unexpected: {hashes}")
    print(f"  ok: GEOHASH Palermo={hashes[0]} Catania={hashes[1]}")
    eq(hashes[2], None, "GEOHASH missing member")

    sr = c.val("GEOSEARCH", "sicily", "FROMLONLAT", "15", "37", "BYRADIUS", "200", "km",
               "ASC", "WITHDIST")
    eq([x[0] for x in sr], ["Catania", "Palermo"], "GEOSEARCH BYRADIUS ASC order")
    if not (50.0 <= float(sr[0][1]) <= 200.0):
        raise AssertionError(f"GEOSEARCH dist unexpected: {sr}")
    print(f"  ok: GEOSEARCH WITHDIST {sr}")
    sr2 = c.val("GEOSEARCH", "sicily", "FROMMEMBER", "Palermo", "BYBOX", "400", "400", "km",
                "ASC", "WITHCOORD", "WITHHASH")
    eq([x[0] for x in sr2], ["Palermo", "Catania"], "GEOSEARCH BYBOX")
    eq(len(sr2[0]), 3, "GEOSEARCH WITHCOORD+WITHHASH fields")
    eq(len(sr2[0][2]), 2, "GEOSEARCH WITHCOORD has lon,lat")
    sr3 = c.val("GEOSEARCH", "sicily", "FROMMEMBER", "Palermo", "BYRADIUS", "1", "m")
    eq(sr3, ["Palermo"], "GEOSEARCH small radius")
    sr4 = c.val("GEOSEARCH", "sicily", "FROMMEMBER", "missing", "BYRADIUS", "10", "km")
    eq(sr4, [], "GEOSEARCH missing center member empty")

    rr = c.val("GEORADIUS", "sicily", "15", "37", "200", "km", "ASC")
    eq(rr, ["Catania", "Palermo"], "GEORADIUS")
    rbm = c.val("GEORADIUSBYMEMBER", "sicily", "Palermo", "200", "km", "ASC")
    eq(rbm, ["Palermo", "Catania"], "GEORADIUSBYMEMBER")
    eq(c.val("GEORADIUS", "sicily", "15", "37", "200", "km", "STORE", "geo_dest"), 2,
       "GEORADIUS STORE")
    eq(c.val("TYPE", "geo_dest"), "zset", "GEORADIUS STORE dest type")
    eq(c.val("ZCARD", "geo_dest"), 2, "GEORADIUS STORE dest card")
    eq(c.val("GEORADIUS", "sicily", "15", "37", "200", "km", "STOREDIST", "geo_dist_dest"), 2,
       "GEORADIUS STOREDIST")
    sd = float(c.val("ZSCORE", "geo_dist_dest", "Palermo"))
    if not (50.0 <= sd <= 200.0):
        raise AssertionError(f"STOREDIST score unexpected: {sd}")
    print(f"  ok: GEORADIUS STOREDIST Palermo score={sd}")
    eq(c.val("GEORADIUSBYMEMBER", "sicily", "missing", "200", "km"), [],
       "GEORADIUSBYMEMBER missing member empty")
    eq(c.val("GEORADIUS", "missing_geo", "15", "37", "200", "km"), [],
       "GEORADIUS missing key empty")

    c.val("SET", "strkey", "v")
    t, _ = c.cmd("GEOADD", "strkey", "1", "1", "m")
    eq(t, "error", "GEOADD wrongtype")
    t, _ = c.cmd("GEOADD", "sicily", "200", "38", "bad")
    eq(t, "error", "GEOADD invalid longitude errors")
    t, _ = c.cmd("GEOPOS", "strkey", "m")
    eq(t, "error", "GEOPOS wrongtype")

    # ---------------- Stream ----------------
    print("-- Stream --")
    id1 = c.val("XADD", "st", "*", "f1", "v1")
    id2 = c.val("XADD", "st", "*", "f2", "v2", "f3", "v3")
    if "-" not in id1 or "-" not in id2 or not (id1 < id2):
        raise AssertionError(f"XADD ids unexpected: {id1} {id2}")
    print(f"  ok: XADD ids {id1} {id2}")
    eq(c.val("XLEN", "st"), 2, "XLEN")
    eq(c.val("TYPE", "st"), "stream", "TYPE stream")
    rng = c.val("XRANGE", "st", "-", "+")
    eq(len(rng), 2, "XRANGE count")
    eq(rng[0][0], id1, "XRANGE first id")
    eq(rng[0][1], ["f1", "v1"], "XRANGE first fields")
    eq(rng[1][1], ["f2", "v2", "f3", "v3"], "XRANGE second fields")
    eq(c.val("XRANGE", "st", "(" + id1, "+"), [rng[1]], "XRANGE exclusive start")
    eq(c.val("XRANGE", "st", "-", "+", "COUNT", "1"), [rng[0]], "XRANGE COUNT")
    rev = c.val("XREVRANGE", "st", "+", "-")
    eq([e[0] for e in rev], [id2, id1], "XREVRANGE order")
    eq(c.val("XREVRANGE", "st", "+", "-", "COUNT", "1"), [rng[1]], "XREVRANGE COUNT")

    rd = c.val("XREAD", "STREAMS", "st", "0")
    eq(len(rd), 1, "XREAD streams count")
    eq(rd[0][0], "st", "XREAD key")
    eq(len(rd[0][1]), 2, "XREAD entries")
    eq(c.val("XREAD", "COUNT", "1", "STREAMS", "st", "0")[0][1], [rng[0]], "XREAD COUNT")
    eq(c.val("XREAD", "STREAMS", "st", id2), None, "XREAD at latest returns nil")
    eq(c.val("XREAD", "BLOCK", "100", "STREAMS", "st", "$"), None, "XREAD BLOCK timeout nil")

    eq(c.val("XADD", "st2", "1000-0", "a", "1"), "1000-0", "XADD explicit id")
    eq(c.val("XADD", "st2", "1000-1", "b", "2"), "1000-1", "XADD explicit seq")
    t, _ = c.cmd("XADD", "st2", "999-0", "c", "3")
    eq(t, "error", "XADD smaller id errors")
    t, _ = c.cmd("XADD", "st2", "1000-1", "c", "3")
    eq(t, "error", "XADD duplicate id errors")
    eq(c.val("XADD", "st2", "1000-*", "c", "3"), "1000-2", "XADD ms-* auto seq")
    eq(c.val("XADD", "st2", "MAXLEN", "2", "1001-0", "d", "4"), "1001-0", "XADD MAXLEN")
    eq(c.val("XLEN", "st2"), 2, "XADD MAXLEN trims length")
    eq([e[0] for e in c.val("XRANGE", "st2", "-", "+")], ["1000-2", "1001-0"],
       "XADD MAXLEN kept newest")
    eq(c.val("XDEL", "st2", "1000-2", "999-0"), 1, "XDEL")
    t, _ = c.cmd("XDEL", "st2", "not-an-id")
    eq(t, "error", "XDEL invalid id errors")
    eq(c.val("XLEN", "st2"), 1, "XLEN after XDEL")
    eq(c.val("XTRIM", "st2", "MAXLEN", "0"), 1, "XTRIM MAXLEN 0")
    eq(c.val("XLEN", "st2"), 0, "XLEN after XTRIM")
    t, _ = c.cmd("XADD", "st2", "0-0", "x", "y")
    eq(t, "error", "XADD 0-0 errors")

    eq(c.val("XADD", "nomk", "NOMKSTREAM", "*", "a", "b"), None, "XADD NOMKSTREAM missing")
    eq(c.val("EXISTS", "nomk"), 0, "XADD NOMKSTREAM did not create")
    t, _ = c.cmd("XREAD", "STREAMS", "st")
    eq(t, "error", "XREAD unbalanced errors")
    c.val("SET", "strstream", "x")
    t, _ = c.cmd("XADD", "strstream", "*", "a", "b")
    eq(t, "error", "XADD wrongtype")
    t, _ = c.cmd("XLEN", "strstream")
    eq(t, "error", "XLEN wrongtype")

    # 阻塞 XREAD：另一个客户端 XADD 唤醒
    result = {}

    def blocker():
        bc = RespClient(port=port)
        try:
            result["v"] = bc.val("XREAD", "BLOCK", "2000", "STREAMS", "stb", "$")
        except Exception as e:  # noqa
            result["err"] = e
        finally:
            bc.close()

    th = threading.Thread(target=blocker)
    th.start()
    time.sleep(0.15)
    new_id = c.val("XADD", "stb", "*", "hello", "world")
    th.join(timeout=3)
    if th.is_alive():
        raise AssertionError("XREAD BLOCK did not return")
    if "err" in result:
        raise result["err"]
    eq(result["v"], [["stb", [[new_id, ["hello", "world"]]]]], "XREAD BLOCK woken by XADD")
    print("  ok: XREAD BLOCK wakeup")

    # 命令表包含新命令
    cmds = c.val("COMMAND", "INFO", "bitcount", "pfadd", "geoadd", "xadd")
    eq(len(cmds), 4, "COMMAND INFO ext commands")
    eq(c.val("COMMAND", "COUNT") >= 170, True, "COMMAND COUNT includes ext table")

    c.close()


if __name__ == "__main__":
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 16379
    run_tests(port)
    print("ALL EXT TESTS PASSED")