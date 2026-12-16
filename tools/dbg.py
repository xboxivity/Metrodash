#!/usr/bin/env python3
"""The PC's side of debuglink.xex.

    dbg.py status
    dbg.py ls [folder]
    dbg.py get <console file> [local file]
    dbg.py tail <console file> [bytes]
    dbg.py log                      the dashboard's log, the last 8 KB
    dbg.py put <local file> <console file>      sent, read back and compared
    dbg.py del <console file>
    dbg.py dash | reboot
    dbg.py unstable                 one start of Metrodash_unstable.xex (the default is the stable Metrodash.xex)
    dbg.py press <button> [...]     on the dashboard: up down left right a b x y lb rb start back
    dbg.py burst <button> [...]     the same, as quickly one after another as hands could (up to 12)
    dbg.py launch <title ID>        the dashboard starts that game

Console paths are from the hard disk's root. The address and token come from debuglink.json beside this file
({"host": "...", "token": "..."}), or DBG_HOST and DBG_TOKEN.
"""
import ftplib
import hashlib
import io
import json
import os
import re
import socket
import sys
import time

PORT = 7360
UNSTABLE = "\\Device\\Harddisk0\\Partition1\\PeerPressure\\Metrodash\\Metrodash_unstable.xex"


def config():
    path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "debuglink.json")
    data = {}
    if os.path.exists(path):
        with open(path, encoding="utf-8-sig") as f:
            data = json.load(f)
    host = os.environ.get("DBG_HOST") or data.get("host")
    token = os.environ.get("DBG_TOKEN") or data.get("token")
    if not host or not token:
        sys.exit("no address or token: make tools/debuglink.json")
    return host, token


def ask(command, payload=b""):
    # An upload through the plugin runs at a few hundred KB/s: give it the time its size needs.
    patience = 20 + len(payload) // 50000
    host, token = config()
    with socket.create_connection((host, PORT), timeout=20) as s:
        s.settimeout(patience)
        s.sendall(f"{token} {command}\n".encode("ascii") + payload)
        stream = s.makefile("rb")
        head = stream.readline().decode("ascii", "replace").strip()
        if not head.startswith("OK "):
            sys.exit(head or "no answer")
        size = head[3:]
        if size == "-":
            return stream.read()
        data = stream.read(int(size))
        if len(data) != int(size):
            sys.exit(f"cut short: {len(data)} of {size} bytes")
        return data


def tail(path, count):
    """The end of a file. A file the running dashboard holds open (its own log) is refused to the plugin (0xC0000022); the
    dashboard's FTP server, which is up exactly then, reads it."""
    try:
        return ask(f"GET {-count} {path}")
    except SystemExit as e:
        if "C0000022" not in str(e):
            raise
    data = io.BytesIO()
    with ftplib.FTP(config()[0], "xbox", "xbox", timeout=20) as f:
        f.retrbinary(f"RETR /Hdd1/{path.lstrip('/')}", data.write)
    return data.getvalue()[-count:]


def send(data, path):
    """A file to the console: over the dashboard's FTP when it is up (faster), else through the plugin."""
    try:
        with ftplib.FTP(config()[0], "xbox", "xbox", timeout=60) as f:
            f.storbinary(f"STOR /Hdd1/{path.lstrip('/')}", io.BytesIO(data))
    except (OSError, ftplib.Error):
        ask(f"PUT {len(data)} {path}", data)


def main():
    args = sys.argv[1:]
    if not args:
        sys.exit(__doc__)
    name, rest = args[0], args[1:]
    if name == "status":
        sys.stdout.write(ask("STATUS").decode())
    elif name == "ls":
        sys.stdout.write(ask(f"LS {rest[0] if rest else '/'}").decode("latin-1"))
    elif name == "get":
        local = rest[1] if len(rest) > 1 else os.path.basename(rest[0])
        data = ask(f"GET 0 {rest[0]}")
        with open(local, "wb") as f:
            f.write(data)
        print(f"{local}: {len(data)} bytes")
    elif name in ("tail", "log"):
        path = rest[0] if name == "tail" else "PeerPressure/Metrodash/Metrodash.log"
        count = int(rest[1]) if name == "tail" and len(rest) > 1 else 8192
        sys.stdout.buffer.write(tail(path, count))
    elif name == "put":
        with open(rest[0], "rb") as f:
            data = f.read()
        send(data, rest[1])
        back = ask(f"GET 0 {rest[1]}")
        if hashlib.sha256(back).digest() != hashlib.sha256(data).digest():
            sys.exit("what is on the console differs from what was sent")
        print(f"{rest[1]}: {len(data)} bytes, verified")
    elif name == "del":
        ask(f"DEL {rest[0]}")
    elif name == "burst":
        # all in one command: pressed one after another a few frames apart, as fast hands would
        data = f"press {' '.join(rest)}\n".encode("ascii")
        ask(f"PUT {len(data)} PeerPressure/Metrodash/debug_cmd.txt", data)
        print("sent")
    elif name in ("press", "launch"):
        for value in rest:
            data = f"{name} {value}\n".encode("ascii")
            ask(f"PUT {len(data)} PeerPressure/Metrodash/debug_cmd.txt", data)
            time.sleep(0.8)
        print("sent")
    elif name == "unstable":
        # One start of Metrodash_unstable.xex: Config.ini names it, the dashboard names the stable one again as it starts.
        config_path = "PeerPressure/System/Config.ini"
        text = ask(f"GET 0 {config_path}").decode("latin-1")
        new, count = re.subn(r'(?im)^([ \t]*DashboardPath[ \t]*=[ \t]*)"[^"\r\n]*"',
                             lambda m: m.group(1) + '"' + UNSTABLE + '"', text)
        if count != 1:
            sys.exit("no single DashboardPath line in Config.ini")
        data = new.encode("latin-1")
        ask(f"PUT {len(data)} {config_path}", data)
        if ask(f"GET 0 {config_path}") != data:
            sys.exit("Config.ini differs from what was sent")
        ask("DASH")
        print("asked: Metrodash_unstable.xex starts once")
    elif name in ("dash", "reboot"):
        ask(name.upper())
        print("asked")
    else:
        sys.exit(__doc__)


if __name__ == "__main__":
    main()
