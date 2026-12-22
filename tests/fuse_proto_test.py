#!/usr/bin/env python3
"""FUSE 协议级联调：用 socketpair 假装内核，按真实 ABI 收发 FUSE 请求。

不需要 /dev/fuse，也不需要 mount 权限；验证 quarkopen 的 opcode 处理、
回复长度、entry/attr 内容、readdir 打包、以及真实 Quark API 数据。
"""
import json
import os
import socket
import struct
import subprocess
import sys
import time

FUSE_LOOKUP = 1
FUSE_FORGET = 2
FUSE_GETATTR = 3
FUSE_OPEN = 14
FUSE_READ = 15
FUSE_RELEASE = 18
FUSE_INIT = 26
FUSE_OPENDIR = 27
FUSE_READDIR = 28
FUSE_RELEASEDIR = 29
FUSE_STATFS = 17
FUSE_ACCESS = 34
FUSE_FLUSH = 25
FUSE_BATCH_FORGET = 42
FUSE_MKDIR = 9
FUSE_CREATE = 35
FUSE_WRITE = 16
FUSE_UNLINK = 10
FUSE_RMDIR = 11
FUSE_RENAME = 12

FUSE_ROOT_ID = 1

IN_HDR = struct.Struct("<IIQQIIIHH")   # len opcode unique nodeid uid gid pid extlen pad
OUT_HDR = struct.Struct("<IiQ")        # len error unique
ATTR = struct.Struct("<QQQQQQIIIIIIIIII")  # 88 bytes

OP_NAMES = {
    FUSE_LOOKUP: "LOOKUP", FUSE_GETATTR: "GETATTR", FUSE_OPEN: "OPEN",
    FUSE_READ: "READ", FUSE_RELEASE: "RELEASE", FUSE_INIT: "INIT",
    FUSE_OPENDIR: "OPENDIR", FUSE_READDIR: "READDIR", FUSE_RELEASEDIR: "RELEASEDIR",
    FUSE_STATFS: "STATFS", FUSE_ACCESS: "ACCESS", FUSE_FLUSH: "FLUSH",
    FUSE_FORGET: "FORGET", FUSE_BATCH_FORGET: "BATCH_FORGET",
}

results = []
failures = []


def check(name, cond, detail=""):
    results.append((name, cond, detail))
    if not cond:
        failures.append(name)
    print(("  PASS  " if cond else "  FAIL  ") + name + (("  [" + detail + "]") if detail else ""))


class FakeKernel:
    def __init__(self, sock):
        self.sock = sock
        self.unique = 100

    def request(self, opcode, nodeid, payload=b"", timeout=90):
        self.unique += 1
        hdr = IN_HDR.pack(IN_HDR.size + len(payload), opcode, self.unique, nodeid,
                          0, 0, os.getpid(), 0, 0)
        self.sock.sendall(hdr + payload)
        # FORGET / BATCH_FORGET 无回复
        if opcode in (FUSE_FORGET, FUSE_BATCH_FORGET):
            return None
        self.sock.settimeout(timeout)
        buf = b""
        while len(buf) < OUT_HDR.size:
            chunk = self.sock.recv(OUT_HDR.size - len(buf))
            if not chunk:
                raise RuntimeError("fuse channel closed")
            buf += chunk
        total, error, unique = OUT_HDR.unpack(buf[:OUT_HDR.size])
        if unique != self.unique:
            raise RuntimeError("unique mismatch: got %d want %d" % (unique, self.unique))
        body = b""
        while len(body) < total - OUT_HDR.size:
            chunk = self.sock.recv(total - OUT_HDR.size - len(body))
            if not chunk:
                raise RuntimeError("short body")
            body += chunk
        return error, body

    def lookup(self, parent, name):
        return self.request(FUSE_LOOKUP, parent, name.encode() + b"\0")

    def getattr(self, nodeid):
        return self.request(FUSE_GETATTR, nodeid)

    def opendir(self, nodeid):
        return self.request(FUSE_OPENDIR, nodeid, struct.pack("<II", 0, 0))

    def readdir(self, fh, offset, size):
        return self.request(FUSE_READDIR, 0,
                            struct.pack("<QQIIQII", fh, offset, size, 0, 0, 0, 0))

    def open(self, nodeid):
        return self.request(FUSE_OPEN, nodeid, struct.pack("<II", 0, 0))

    def read(self, nodeid, fh, offset, size):
        return self.request(FUSE_READ, nodeid,
                            struct.pack("<QQIIQII", fh, offset, size, 0, 0, 0, 0))

    def mkdir(self, parent, name, mode=0o755):
        return self.request(FUSE_MKDIR, parent,
                            struct.pack("<II", mode, 0) + name.encode() + b"\0")

    def create(self, parent, name, mode=0o644):
        return self.request(FUSE_CREATE, parent,
                            struct.pack("<IIII", os.O_WRONLY | os.O_CREAT, mode, 0, 0)
                            + name.encode() + b"\0")

    def write(self, nodeid, fh, offset, data):
        return self.request(FUSE_WRITE, nodeid,
                            struct.pack("<QQIIQII", fh, offset, len(data), 0, 0, 0, 0) + data)

    def release(self, fh, flags=0):
        return self.request(FUSE_RELEASE, 0, struct.pack("<QIIQ", fh, flags, 0, 0))

    def unlink(self, parent, name):
        return self.request(FUSE_UNLINK, parent, name.encode() + b"\0")

    def rmdir(self, parent, name):
        return self.request(FUSE_RMDIR, parent, name.encode() + b"\0")

    def forget(self, nodeid, n=1):
        return self.request(FUSE_FORGET, nodeid, struct.pack("<Q", n))

    def rename(self, parent, old, newdir, new):
        payload = struct.pack("<Q", newdir) + old.encode() + b"\0" + new.encode() + b"\0"
        return self.request(FUSE_RENAME, parent, payload)


def parse_attr(buf, off=0):
    vals = ATTR.unpack_from(buf, off)
    keys = ("ino", "size", "blocks", "atime", "mtime", "ctime",
            "atimensec", "mtimensec", "ctimensec", "mode", "nlink",
            "uid", "gid", "rdev", "blksize", "padding")
    return dict(zip(keys, vals))


def parse_dirents(buf):
    out = []
    i = 0
    while i + 24 <= len(buf):
        ino, off, namelen, dtype = struct.unpack_from("<QQII", buf, i)
        name = buf[i + 24:i + 24 + namelen].decode("utf-8", "replace")
        out.append((name, dtype, ino, off))
        i += (24 + namelen + 7) & ~7
    return out


def main():
    cfg = sys.argv[1] if len(sys.argv) > 1 else "_test/quarkopen"
    binary = "./quarkopen/src/quarkopen"
    print("== 启动 quarkopen（FUSE 协议级联调）==")
    s1, s2 = socket.socketpair(socket.AF_UNIX, socket.SOCK_STREAM)
    env = dict(os.environ)
    env["QM_CONFIG"] = cfg
    env["QM_FUSE_FD"] = str(s2.fileno())
    proc = subprocess.Popen([binary, "run"], env=env, pass_fds=(s2.fileno(),),
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    s2.close()
    k = FakeKernel(s1)

    try:
        # ---------------- INIT ----------------
        init_in = struct.pack("<IIIIII", 7, 40, 131072, 0xFFFFFFFF, 0, 0) + b"\0" * 44
        err, body = k.request(FUSE_INIT, 0, init_in)
        check("INIT 无错误", err == 0, "err=%d" % err)
        check("INIT 回复长度 64", len(body) == 64, "%d bytes" % len(body))
        major, minor, maxra, flags = struct.unpack_from("<IIII", body, 0)
        max_write = struct.unpack_from("<I", body, 20)[0]
        check("INIT major=7", major == 7, "major=%d minor=%d" % (major, minor))
        check("INIT max_write>0", max_write > 0, "max_write=%d" % max_write)

        # ---------------- GETATTR 根 ----------------
        err, body = k.getattr(FUSE_ROOT_ID)
        check("GETATTR 根成功", err == 0, "err=%d" % err)
        check("GETATTR 回复 104 字节", len(body) == 104, "%d" % len(body))
        root_attr = parse_attr(body, 16)
        check("根是目录 (S_IFDIR)", (root_attr["mode"] & 0o170000) == 0o040000,
              "mode=%o" % root_attr["mode"])
        check("根 nlink=2", root_attr["nlink"] == 2, "nlink=%d" % root_attr["nlink"])

        # ---------------- STATFS ----------------
        err, body = k.request(FUSE_STATFS, FUSE_ROOT_ID)
        check("STATFS 成功", err == 0 and len(body) == 80, "err=%d len=%d" % (err, len(body)))

        # ---------------- READDIR 根（真实 API） ----------------
        err, body = k.opendir(FUSE_ROOT_ID)
        check("OPENDIR 根成功", err == 0, "err=%d" % err)
        root_fh = struct.unpack_from("<Q", body, 0)[0] if err == 0 else 0
        check("OPENDIR 返回 fh>0", root_fh > 0, "fh=%d" % root_fh)

        err, body = k.readdir(root_fh, 0, 4096)
        check("READDIR 根成功", err == 0, "err=%d" % err)
        entries = parse_dirents(body)
        names = [e[0] for e in entries]
        check("READDIR 含 . 和 ..", "." in names and ".." in names, str(names[:4]))
        check("READDIR 含真实目录", len(names) > 2, "共 %d 条" % len(names))
        print("      根目录前 8 项: %s" % ", ".join(names[:8]))
        k.request(FUSE_RELEASEDIR, 0, struct.pack("<QIIQ", root_fh, 0, 0, 0))

        # ---------------- LOOKUP 真实子目录 ----------------
        target = names[2] if len(names) > 2 else None
        if target:
            err, body = k.lookup(FUSE_ROOT_ID, target)
            check("LOOKUP %s 成功" % target, err == 0, "err=%d" % err)
            check("LOOKUP 回复 128 字节", len(body) == 128, "%d" % len(body))
            nodeid = struct.unpack_from("<Q", body, 0)[0]
            attr = parse_attr(body, 40)
            check("LOOKUP 返回有效 nodeid", nodeid > 1, "nodeid=%d" % nodeid)
            check("LOOKUP 目标是目录", (attr["mode"] & 0o170000) == 0o040000,
                  "mode=%o" % attr["mode"])

            # 二级目录 READDIR
            err, body = k.opendir(nodeid)
            sub_fh = struct.unpack_from("<Q", body, 0)[0] if err == 0 else 0
            check("二级 OPENDIR 成功", err == 0 and sub_fh > 0, "fh=%d" % sub_fh)
            if sub_fh:
                err, body = k.readdir(sub_fh, 0, 4096)
                sub = parse_dirents(body)
                print("      %s 下前 6 项: %s" % (target, ", ".join(e[0] for e in sub[:6])))
                check("二级 READDIR 有内容", len(sub) >= 2, "共 %d 条" % len(sub))
                k.request(FUSE_RELEASEDIR, 0, struct.pack("<QIIQ", sub_fh, 0, 0, 0))

            # ---------------- 文件 OPEN + READ（真实 Range 下载） ----------------
            # 目录树可能很深，逐层下钻找一个真实文件
            file_node = None
            file_name = None
            file_size = 0
            cur_node, cur_entries, depth = nodeid, sub, 0
            while depth < 5 and file_node is None:
                for name, dtype, ino, off in cur_entries:
                    if dtype == 8:  # DT_REG
                        e, b = k.lookup(cur_node, name)
                        if e == 0:
                            a = parse_attr(b, 40)
                            if a["size"] > 0:
                                file_node = struct.unpack_from("<Q", b, 0)[0]
                                file_name = name
                                file_size = a["size"]
                                break
                if file_node:
                    break
                # 下钻第一个子目录
                nxt = None
                for name, dtype, ino, off in cur_entries:
                    if dtype == 4:  # DT_DIR
                        e, b = k.lookup(cur_node, name)
                        if e == 0:
                            nxt = struct.unpack_from("<Q", b, 0)[0]
                            break
                if nxt is None:
                    break
                e, b = k.opendir(nxt)
                if e != 0:
                    break
                nfh = struct.unpack_from("<Q", b, 0)[0]
                e, b = k.readdir(nfh, 0, 8192)
                k.request(FUSE_RELEASEDIR, 0, struct.pack("<QIIQ", nfh, 0, 0, 0))
                if e != 0:
                    break
                cur_node = nxt
                cur_entries = parse_dirents(b)
                depth += 1
            if file_node:
                print("      测试文件: %s (%d 字节)" % (file_name, file_size))
                err, body = k.open(file_node)
                check("OPEN 文件成功", err == 0, "err=%d" % err)
                fh = struct.unpack_from("<Q", body, 0)[0] if err == 0 else 0
                err, body = k.read(file_node, fh, 0, 65536)
                check("READ 前 64KB 成功", err == 0, "err=%d" % err)
                check("READ 返回数据", len(body) > 0, "%d 字节" % len(body))
                if len(body) >= 4:
                    head = body[:16]
                    print("      文件头: %r" % head)
                    check("READ 数据非全零", any(body[:64]), "ok")
                # 偏移读
                if file_size > 1000:
                    err, body2 = k.read(file_node, fh, 100, 256)
                    check("READ 偏移 100 成功", err == 0 and len(body2) == 256,
                          "len=%d" % len(body2))
                    if len(body) >= 356:
                        check("偏移读内容与顺序读一致", body2 == body[100:356], "字节一致")
                err, body = k.read(file_node, fh, file_size, 4096)
                check("READ 越过 EOF 返回 0 字节", err == 0 and len(body) == 0,
                      "len=%d" % len(body))
                k.request(FUSE_RELEASE, 0, struct.pack("<QIIQ", fh, 0, 0, 0))
            else:
                print("      （该目录下没有可读文件，跳过 READ 测试）")

        # ---------------- LOOKUP 不存在 ----------------
        err, body = k.lookup(FUSE_ROOT_ID, "__不存在的文件__")
        check("LOOKUP 不存在返回 ENOENT", err == -2, "err=%d" % err)

        # ---------------- ACCESS / FLUSH ----------------
        err, body = k.request(FUSE_ACCESS, FUSE_ROOT_ID, struct.pack("<II", 0, 0))
        check("ACCESS 成功", err == 0, "err=%d" % err)

        # ---------------- FORGET ----------------
        # FORGET 根节点必须不致命（根永不回收）
        k.forget(FUSE_ROOT_ID, 1)
        err, body = k.getattr(FUSE_ROOT_ID)
        check("FORGET 根后仍可 GETATTR", err == 0, "err=%d" % err)

        # ---------------- 写入链路（MKDIR / CREATE / WRITE / RELEASE 上传） ----------------
        if os.environ.get("QM_SKIP_WRITE") != "1":
            print("\n== 写入链路测试（会在网盘上建临时目录，结束后删除）==")
            tdir = "__qm_fuse_test__"
            err, body = k.mkdir(FUSE_ROOT_ID, tdir)
            check("MKDIR 成功", err == 0, "err=%d" % err)
            if err == 0:
                dirnode = struct.unpack_from("<Q", body, 0)[0]
                check("MKDIR 返回 nodeid", dirnode > 1, "nodeid=%d" % dirnode)

                payload = b"hello from quarkopen fuse\n" * 3
                err, body = k.create(dirnode, "w.txt")
                check("CREATE 成功", err == 0, "err=%d" % err)
                if err == 0:
                    wnode = struct.unpack_from("<Q", body, 0)[0]
                    wfh = struct.unpack_from("<Q", body, 128)[0]
                    check("CREATE 返回 fh", wfh > 0, "fh=%d" % wfh)
                    err, body = k.write(wnode, wfh, 0, payload)
                    check("WRITE 成功", err == 0, "err=%d" % err)
                    wsize = struct.unpack_from("<I", body, 0)[0] if err == 0 else 0
                    check("WRITE 回写字节数正确", wsize == len(payload),
                          "%d/%d" % (wsize, len(payload)))
                    err, body = k.release(wfh)
                    check("RELEASE 成功（触发上传）", err == 0, "err=%d" % err)

                    # 上传是同步的，回来后再查
                    e, b = k.lookup(dirnode, "w.txt")
                    check("上传后 LOOKUP 可见", e == 0, "err=%d" % e)
                    if e == 0:
                        a = parse_attr(b, 40)
                        check("上传文件大小正确", a["size"] == len(payload),
                              "%d vs %d" % (a["size"], len(payload)))
                        fnode = struct.unpack_from("<Q", b, 0)[0]
                        e2, b2 = k.open(fnode)
                        fh2 = struct.unpack_from("<Q", b2, 0)[0] if e2 == 0 else 0
                        if fh2:
                            e3, b3 = k.read(fnode, fh2, 0, 4096)
                            check("回读内容一致", b3 == payload,
                                  "%d bytes" % len(b3))
                            k.release(fh2)

                        # RENAME
                        e4, b4 = k.rename(dirnode, "w.txt", dirnode, "w2.txt")
                        check("RENAME 成功", e4 == 0, "err=%d" % e4)
                        if e4 == 0:
                            e5, b5 = k.lookup(dirnode, "w2.txt")
                            check("RENAME 后新名可见", e5 == 0, "err=%d" % e5)
                            if e5 == 0:
                                fnode2 = struct.unpack_from("<Q", b5, 0)[0]
                                e6, b6 = k.unlink(dirnode, "w2.txt")
                                check("UNLINK 成功", e6 == 0, "err=%d" % e6)

                # 清理临时目录
                e7, b7 = k.rmdir(FUSE_ROOT_ID, tdir)
                check("RMDIR 清理成功", e7 == 0, "err=%d" % e7)

    finally:
        s1.close()
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
        out = proc.stdout.read().decode("utf-8", "replace")
        if out.strip():
            print("\n== 程序输出 ==")
            print(out.strip()[-3000:])

    print("\n== 结果: %d 项通过, %d 项失败 ==" % (len(results) - len(failures), len(failures)))
    if failures:
        print("失败项: " + ", ".join(failures))
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
