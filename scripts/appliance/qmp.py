#!/usr/bin/env python3
# qmp.py -- drive a qemu guest over its QMP socket: press key combos, type
# strings (into the focused window), and screendump the framebuffer.
#
# usage:
#   qmp.py <sock> key   <qcode> [<qcode> ...]   # one chord, e.g. meta_l shift ret
#   qmp.py <sock> type  <text>                  # types text then Enter
#   qmp.py <sock> term                          # Mod4+Shift+Return
#   qmp.py <sock> shot  <file.ppm>              # screendump to an absolute path
import socket, json, sys, time

M = {}
for c in "abcdefghijklmnopqrstuvwxyz":
    M[c] = (c, False); M[c.upper()] = (c, True)
for d in "0123456789":
    M[d] = (d, False)
M.update({" ": ("spc", False), "-": ("minus", False), "_": ("minus", True),
          ".": ("dot", False), "/": ("slash", False), "=": ("equal", False),
          "+": ("equal", True), ":": ("semicolon", True), ";": ("semicolon", False),
          ",": ("comma", False)})


def conn(sock):
    s = socket.socket(socket.AF_UNIX)
    s.connect(sock)
    s.settimeout(8)
    time.sleep(0.2); s.recv(65536)
    s.sendall(b'{"execute":"qmp_capabilities"}\n')
    time.sleep(0.2); s.recv(65536)
    return s


def key(s, qcodes):
    keys = [{"type": "qcode", "data": q} for q in qcodes]
    s.sendall(json.dumps({"execute": "send-key",
                          "arguments": {"keys": keys}}).encode() + b"\n")
    time.sleep(0.22)
    try:
        s.recv(65536)
    except Exception:
        pass


def typ(s, text):
    for ch in text:
        if ch not in M:
            sys.stderr.write("qmp: skip %r\n" % ch); continue
        q, sh = M[ch]
        key(s, ["shift", q] if sh else [q])
    key(s, ["ret"])


def shot(s, path):
    s.sendall(json.dumps({"execute": "screendump",
                          "arguments": {"filename": path}}).encode() + b"\n")
    time.sleep(1.0)
    try:
        s.recv(65536)
    except Exception:
        pass


def main():
    sock, cmd = sys.argv[1], sys.argv[2]
    s = conn(sock)
    if cmd == "key":
        key(s, sys.argv[3:])
    elif cmd == "type":
        typ(s, sys.argv[3])
    elif cmd == "term":
        key(s, ["meta_l", "shift", "ret"])
    elif cmd == "shot":
        shot(s, sys.argv[3])
    else:
        sys.stderr.write("qmp: unknown command %s\n" % cmd); sys.exit(2)
    s.close()


if __name__ == "__main__":
    main()
