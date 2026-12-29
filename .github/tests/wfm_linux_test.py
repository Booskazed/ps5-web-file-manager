#!/usr/bin/env python3
"""Runs web-file-mgr-linux and checks folder sizes, copies and archive errors.

The layout holds a folder, a tmpfs mounted inside it and an unreadable folder,
so a size that leaves its filesystem or gives up on one entry is caught.
"""
import filecmp
import json
import os
import subprocess
import sys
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
            return r.status, r.read().decode()
    except urllib.error.HTTPError as e:
        return e.code, e.read().decode()


def folder_size(path):
    status, text = request("/api/folder-size", {"path": path})
    return status, json.loads(text.strip().splitlines()[-1])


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
        status, size = folder_size(ROOT + "/src")
        check("plain folder", status == 200 and size.get("bytes") == expected and
              size.get("files") == 200 and "partial" not in size, size)

        os.makedirs(ROOT + "/src/mounted")
        sudo("mount", "-t", "tmpfs", "-o", "mode=777", "tmpfs", ROOT + "/src/mounted")
        write(ROOT + "/src/mounted/game/image.bin", 5_000_000)
        status, size = folder_size(ROOT + "/src")
        check("mounted filesystem not counted", size.get("bytes") == expected, size)
        check("mounted filesystem is not 'partial'", "partial" not in size, size)
        status, size = folder_size(ROOT + "/src/mounted")
        check("mounted filesystem measured by itself", size.get("bytes") == 5_000_000, size)

        os.makedirs(ROOT + "/src/locked/inside")
        os.chmod(ROOT + "/src/locked", 0)
        status, size = folder_size(ROOT + "/src")
        check("unreadable subfolder keeps the size", size.get("bytes") == expected, size)
        check("unreadable subfolder is reported", size.get("partial") is True, size)
        status, size = folder_size(ROOT + "/src/locked")
        check("unreadable folder itself is an error", status != 200, status)
        os.chmod(ROOT + "/src/locked", 0o755)
        status, size = folder_size(ROOT + "/absent")
        check("absent folder is an error", status != 200, status)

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
        status, text = request("/api/extract", form={
            "paths": ROOT + "/a.zip", "destination": ROOT + "/out", "separate": "0"})
        check("extraction without the helper", status == 503 and
              json.loads(text)["error_code"] == "archive_helper_not_running", text)
        check("server still alive", server.poll() is None)
    finally:
        server.terminate()
        subprocess.run(("sudo", "umount", ROOT + "/src/mounted"))
    print(f"{len(failures)} failure(s)")
    return 1 if failures else 0


sys.exit(main())
