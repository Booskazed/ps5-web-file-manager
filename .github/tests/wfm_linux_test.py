#!/usr/bin/env python3
"""Runs web-file-mgr-linux and checks browsing, game names, copies and archive errors.

Browsing must open the folder asked for and nothing below it: inotify reports any
subfolder or file that the server opens. Game names must not come from inside a
mounted game either.
"""
import ctypes
import filecmp
import gzip
import json
import os
import socket
import struct
import subprocess
import sys
import threading
import time
import urllib.error
import urllib.parse
import urllib.request

BASE = "http://127.0.0.1:8888"
ROOT = "/tmp/wfm-test"
failures = []


def check(name, condition, detail=""):
    print(("ok    " if condition else "FAIL  ") + name + (f"  [{detail}]" if detail else ""))
    if not condition:
        failures.append(name)


def request(path, query=None, form=None):
    url = BASE + path + ("?" + urllib.parse.urlencode(query) if query else "")
    data = urllib.parse.urlencode(form).encode() if form is not None else None
    try:
        with urllib.request.urlopen(urllib.request.Request(url, data=data), timeout=30) as r:
            body = r.read()
            if r.headers.get("Content-Encoding") == "gzip":
                body = gzip.decompress(body)
            return r.status, body.decode()
    except urllib.error.HTTPError as e:
        return e.code, e.read().decode()


class Opened:
    """Names opened in the watched folders since the last call."""
    IN_OPEN = 0x20

    def __init__(self, folders):
        self.libc = ctypes.CDLL(None, use_errno=True)
        self.fd = self.libc.inotify_init1(os.O_NONBLOCK)
        self.folders = {self.libc.inotify_add_watch(self.fd, f.encode(), self.IN_OPEN): f for f in folders}
        assert self.fd >= 0 and -1 not in self.folders

    def take(self):
        found = set()
        while True:
            try:
                data = os.read(self.fd, 65536)
            except BlockingIOError:
                return found
            pos = 0
            while pos < len(data):
                wd, _, _, length = struct.unpack_from("iIII", data, pos)
                name = data[pos + 16:pos + 16 + length].rstrip(b"\0").decode()
                found.add(os.path.join(self.folders[wd], name) if name else self.folders[wd])
                pos += 16 + length


class Helper:
    """Answers WFM like wfm-7zip-helper, without extracting anything."""
    PATH = "/tmp/wfm-7zip-helper.sock"
    PING, PONG, EXTRACT, ACCEPTED, DONE = 1, 2, 10, 20, 24
    ANSWERS = {PING: (PONG,), EXTRACT: (ACCEPTED, DONE)}

    def __init__(self):
        self.requests = []
        if os.path.exists(self.PATH):
            os.unlink(self.PATH)
        self.server = socket.socket(socket.AF_UNIX)
        self.server.bind(self.PATH)
        self.server.listen()
        threading.Thread(target=self.accept, daemon=True).start()

    def accept(self):
        while True:
            client = self.server.accept()[0]
            threading.Thread(target=self.serve, args=(client,), daemon=True).start()

    def serve(self, client):
        with client, client.makefile("rb") as stream:
            while len(header := stream.read(20)) == 20:
                _, kind, _, size, job = struct.unpack(">4sHHIQ", header)
                payload = stream.read(size)
                if kind == self.EXTRACT:
                    self.requests.append(payload)
                for answer in self.ANSWERS.get(kind, ()):
                    client.sendall(struct.pack(">4sHHIQ", b"W7HP", answer, 0, 0, job))


def names(path):
    status, text = request("/api/list", {"path": path})
    assert status == 200, text
    return {e["name"]: e.get("title") for e in json.loads(text)["entries"]}


def same_tree(a, b):
    c = filecmp.dircmp(a, b)
    if c.left_only or c.right_only or c.funny_files:
        return False
    _, mismatch, errors = filecmp.cmpfiles(a, b, c.common_files, shallow=False)
    return not mismatch and not errors and all(
        same_tree(os.path.join(a, d), os.path.join(b, d)) for d in c.common_dirs)


def write(path, size):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as f:
        f.write(os.urandom(size))


def sudo(*args):
    subprocess.run(("sudo",) + args, check=True)


def main():
    server = subprocess.Popen([os.path.abspath(sys.argv[1])], stdout=subprocess.DEVNULL)
    try:
        for _ in range(100):
            try:
                request("/api/tasks")
                break
            except (urllib.error.URLError, ConnectionError):
                time.sleep(0.1)

        expected = 0
        for i in range(200):
            write(f"{ROOT}/src/d{i % 10}/sub/f{i}.bin", 1000 + i)
            expected += 1000 + i
        folders = [d for d, _, _ in os.walk(ROOT + "/src")]
        opened = Opened(folders)
        names(ROOT + "/src/d1")
        check("the watch sees the listed folder", ROOT + "/src/d1" in opened.take())
        names(ROOT + "/src")
        request("/api/space", {"path": ROOT + "/src"})
        request("/api/tasks")
        time.sleep(1)
        check("browsing opens nothing below the folder", opened.take() <= {ROOT + "/src"})
        status, text = request("/api/folder-size", {"path": ROOT + "/src"})
        check("no folder size on the server", status == 404 and not opened.take(), text)
        page = request("/main.js")[1]
        check("no folder size in the page", "folder-size" not in page and "/api/list" in page)

        def param(folder, title):
            sudo("mkdir", "-p", folder)
            sudo("chmod", "-R", "777", "/" + folder.split("/")[1])
            with open(folder + "/param.json", "w") as f:
                json.dump({"titleName": title, "localizedParameters": {
                    "defaultLanguage": "en-US", "en-US": {"titleName": title}}}, f)

        param("/system_ex/app/PPSA00001/sce_sys", "Inside the mounted game")
        param("/system_ex/app/PPSA00002/sce_sys", "Inside the mounted game")
        param("/system_ex/app/NPXS00003/sce_sys", "System app")
        param("/mnt/sandbox/PPSA00001_000/sce_sys", "Inside the sandbox")
        param("/mnt/usb0/homebrew/PPSA00004/sce_sys", "Folder on the drive")
        param("/user/appmeta/PPSA00001", "Installed game")
        param("/user/app/TILE00005/sce_sys", "Homebrew tile")
        param("/system_ex/app/TILE00005/sce_sys", "Inside the mounted tile")
        opened = Opened(["/system_ex/app/PPSA00001/sce_sys", "/system_ex/app/PPSA00002/sce_sys",
                         "/mnt/sandbox/PPSA00001_000/sce_sys"])
        found = names("/system_ex/app")
        check("installed game named by the console", found["PPSA00001"] == "Installed game", found)
        check("mounted game without a known name", found["PPSA00002"] is None, found)
        check("homebrew tile named from the internal drive", found["TILE00005"] == "Homebrew tile", found)
        check("system app still named", found["NPXS00003"] == "System app", found)
        found = names("/mnt/sandbox")
        check("sandbox named by the console", found["PPSA00001_000"] == "Installed game", found)
        found = names("/mnt/usb0/homebrew")
        check("folder on a drive still named", found["PPSA00004"] == "Folder on the drive", found)
        check("nothing opened inside mounted games", not opened.take())

        os.makedirs(ROOT + "/src/mounted")
        sudo("mount", "-t", "tmpfs", "-o", "mode=777", "tmpfs", ROOT + "/src/mounted")
        write(ROOT + "/src/mounted/game/image.bin", 5_000_000)

        # A copy still takes everything, mounted filesystems included.
        os.makedirs(ROOT + "/dst")
        status, text = request("/api/copy", form={"paths": ROOT + "/src", "dst": ROOT + "/dst"})
        check("copy accepted", status == 200, text)
        task = {}
        for _ in range(300):
            tasks = json.loads(request("/api/tasks")[1])["tasks"]
            task = tasks[0] if tasks else task
            if not tasks or task["state"] in ("done", "failed", "canceled"):
                break
            time.sleep(0.1)
        check("copy finished", task.get("state") in (None, "done"), task.get("state"))
        check("copy identical, mounted files included", same_tree(ROOT + "/src", ROOT + "/dst/src"))
        check("copy counted every byte", task.get("total") in (None, expected + 5_000_000), task.get("total"))

        write(ROOT + "/a.zip", 100)
        form = {"paths": ROOT + "/a.zip", "destination": ROOT + "/out", "separate": "0"}
        status, text = request("/api/extract", form=form)
        check("extraction without the helper", status == 503 and
              json.loads(text)["error_code"] == "archive_helper_not_running", text)

        # The helper that started with WFM is only asked to work.
        helper = Helper()
        status, text = request("/api/extract", form=form)
        check("extraction with the helper", status == 200, text)
        for _ in range(100):
            if helper.requests:
                break
            time.sleep(0.1)
        check("the helper gets the archive once", len(helper.requests) == 1 and
              (ROOT + "/a.zip").encode() in helper.requests[0] and
              (ROOT + "/out").encode() in helper.requests[0], helper.requests)
        check("server still alive", server.poll() is None)
    finally:
        server.terminate()
        subprocess.run(("sudo", "umount", ROOT + "/src/mounted"))
    print(f"{len(failures)} failure(s)")
    return 1 if failures else 0


sys.exit(main())
