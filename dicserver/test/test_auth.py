#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""dicserver 连接级身份绑定回归：未登录业务请求拒绝 + 跨账号水平越权拦截。

背景：改造前业务请求直接拿报文里的 name 操作数据库，同一连接把 name 改成别人
的用户名，就能读写对方的收藏/历史/生词本（水平越权）。改造后服务端在登录成功时
把用户标识绑定到 TCP 连接，后续业务请求只认连接上的身份，不再信任报文携带的 name。

覆盖：
  1. 未登录直接发查词/历史/收藏/收藏列表/生词本增删/生词本列表，一律回 **ERROR**
  2. A 收藏单词后，B 连接伪造 name=A 拉收藏列表，看不到 A 的收藏
  3. B 连接伪造 name=A 写收藏，记录落到 B 名下，A 的收藏列表不被污染
  4. 数据库直查：收藏归属与连接身份一致，没被伪造的 name 带偏
  5. B 伪造 name=A 拉生词本列表，看不到 A 的生词
"""
import socket
import struct
import time
import sys
import os
import sqlite3

HOST = os.environ.get("DICT_HOST", "127.0.0.1")
PORT = int(os.environ.get("DICT_PORT", "8080"))
DB_PATH = os.environ.get("DICT_DB", "database.db")
MSGSIZE = 1316
R, L, Q, S, H, A, C, D = 1, 2, 3, 4, 5, 6, 7, 8
U, V, W = 9, 10, 11
SEP = "|^|"
PASS, FAIL = [], []


def check(name, cond, detail=""):
    (PASS if cond else FAIL).append(name)
    print(("%s  %s  %s" % ("PASS" if cond else "FAIL", name, detail))
          .encode("utf-8", "replace").decode())


def make_msg(mtype, name=b"", text=b""):
    m = struct.pack("!i", mtype)
    m += name.encode()[:32].ljust(32, b"\x00")
    m += text.encode()[:1280].ljust(1280, b"\x00")
    assert len(m) == MSGSIZE
    return m


def recv_exact(sock, n):
    data = b""
    while len(data) < n:
        chunk = sock.recv(n - len(data))
        if not chunk:
            break
        data += chunk
    return data


def parse(data):
    mtype = struct.unpack("!i", data[:4])[0]
    name = data[4:36].rstrip(b"\x00").decode("utf-8", "replace")
    text = data[36:].rstrip(b"\x00").decode("utf-8", "replace")
    return mtype, name, text


def wait_server():
    for _ in range(60):
        try:
            s = socket.create_connection((HOST, PORT), timeout=2)
            s.close()
            return
        except OSError:
            time.sleep(1)
    print("server not up")
    sys.exit(1)


def db_query(sql, args=()):
    for attempt in range(10):
        try:
            conn = sqlite3.connect(DB_PATH, timeout=10)
            try:
                return conn.execute(sql, args).fetchall()
            finally:
                conn.close()
        except sqlite3.OperationalError:
            time.sleep(0.5)
    raise RuntimeError("db busy: " + sql)


def register(conn, name, pwd):
    conn.sendall(make_msg(R, name, pwd))
    t, _, txt = parse(recv_exact(conn, MSGSIZE))
    return t, txt


def login(conn, name, pwd):
    conn.sendall(make_msg(L, name, pwd))
    t, _, txt = parse(recv_exact(conn, MSGSIZE))
    return t, txt


def read_list(conn, mtype):
    records = []
    over = False
    empty = False
    for _ in range(30):
        t, _, txt = parse(recv_exact(conn, MSGSIZE))
        if t != mtype:
            break
        if txt == "**OVER**":
            over = True
            break
        if txt == "**EMPTY**":
            empty = True
            continue
        records.append(txt)
    return records, over, empty


wait_server()

stamp = int(time.time())
userA = "authA_%d" % stamp
pwdA = "authpwA123"
userB = "authB_%d" % stamp
pwdB = "authpwB456"

# 取词典前两个词作为收藏/生词本观测对象
dict_path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "dict.txt")
words = []
with open(dict_path, "r", encoding="utf-8", errors="replace") as f:
    for line in f:
        parts = line.strip().split()
        if parts:
            words.append(parts[0])
        if len(words) >= 2:
            break
wordA = words[0]
wordB = words[1] if len(words) > 1 else words[0] + "_b"

# ---------- 1. 未登录业务请求必须被拒 ----------
s0 = socket.create_connection((HOST, PORT), timeout=5)
for mtype, label in [(S, "query"), (H, "history"), (C, "collect"),
                     (D, "collect-list"), (V, "vocab-add"), (W, "vocab-list")]:
    s0.sendall(make_msg(mtype, "nobody", "x"))
    t, _, txt = parse(recv_exact(s0, MSGSIZE))
    check("unauthenticated %s rejected" % label,
          t == mtype and txt == "**ERROR**", "type=%d text=%r" % (t, txt))
s0.close()

# ---------- 2. 两个账号分别登录 ----------
connA = socket.create_connection((HOST, PORT), timeout=5)
register(connA, userA, pwdA)
t, txt = login(connA, userA, pwdA)
check("A login succeeds", t == L and txt.startswith("SUCCESS:"), "text=%r" % txt)

connB = socket.create_connection((HOST, PORT), timeout=5)
register(connB, userB, pwdB)
t, txt = login(connB, userB, pwdB)
check("B login succeeds", t == L and txt.startswith("SUCCESS:"), "text=%r" % txt)

# ---------- 3. A 收藏 wordA ----------
payloadA = SEP.join([wordA, "n.测试", "/test/", "example A", "翻译A", "0"])
connA.sendall(make_msg(C, userA, payloadA))
t, _, txt = parse(recv_exact(connA, MSGSIZE))
check("A collect wordA", t == C and txt.startswith("collect_success"), "text=%r" % txt)

rows = db_query("select name from collect where word=?", (wordA,))
check("wordA stored under A", any(r[0] == userA for r in rows), "rows=%r" % rows)

# ---------- 4. B 伪造 name=A 拉收藏列表：看不到 A 的收藏 ----------
connB.sendall(make_msg(D, userA, ""))  # 报文 name 故意伪造为 A
records, _, _ = read_list(connB, D)
words_B = [r.split(SEP)[0] for r in records]
check("B cannot read A's collect list", wordA not in words_B, "records=%r" % words_B)

# ---------- 5. B 伪造 name=A 写收藏：记录应落到 B 名下 ----------
payloadB = SEP.join([wordB, "n.测试B", "/testb/", "example B", "翻译B", "0"])
connB.sendall(make_msg(C, userA, payloadB))  # 报文 name 故意伪造为 A
t, _, txt = parse(recv_exact(connB, MSGSIZE))
check("B collect request accepted",
      t == C and (txt.startswith("collect_success") or txt.startswith("already")),
      "text=%r" % txt)

rowsB = db_query("select name from collect where word=?", (wordB,))
check("wordB stored under B (not forged A)",
      any(r[0] == userB for r in rowsB) and not any(r[0] == userA for r in rowsB),
      "rows=%r" % rowsB)

# ---------- 6. A 的收藏列表不被 B 的写入污染 ----------
connA.sendall(make_msg(D, userA, ""))
recordsA, _, _ = read_list(connA, D)
words_A = [r.split(SEP)[0] for r in recordsA]
check("A collect list not polluted by B", wordB not in words_A, "records=%r" % words_A)

# ---------- 7. B 伪造 name=A 拉生词本列表：看不到 A 的生词 ----------
connB.sendall(make_msg(W, userA, ""))
vrec, _, _ = read_list(connB, W)
vwords_B = [r.split(SEP)[0] for r in vrec]
check("B cannot read A's vocabulary list", wordA not in vwords_B, "records=%r" % vwords_B)

# ---------- 清理：取消各自收藏，避免污染后续用例 ----------
connA.sendall(make_msg(C, userA, payloadA))
recv_exact(connA, MSGSIZE)
connB.sendall(make_msg(C, userB, payloadB))
recv_exact(connB, MSGSIZE)
connA.close()
connB.close()

print("\nPASS=%d FAIL=%d" % (len(PASS), len(FAIL)))
sys.exit(1 if FAIL else 0)
