#!/usr/bin/python3
"""Stop admission before replacement. Keep the last working pair outside dpkg."""
import hashlib
import json
import os
from pathlib import Path
import shutil
import socket
import subprocess
import sys
import time

ROOT = Path("/var/lib/printis-upgrade")
DATA = Path("/var/lib/printis")
MARK = DATA / "updating"
FILES = (Path("/usr/bin/pis"), Path("/usr/bin/printis-server"),
         Path("/etc/printis/server.conf"), Path("/usr/lib/systemd/system/printis.service"))


def run(*args, **kwargs):
    return subprocess.run(args, check=True, timeout=90, **kwargs)


def command(name):
    with socket.socket(socket.AF_UNIX) as client:
        client.settimeout(60)
        client.connect("/run/printis/admin.sock")
        client.sendall((json.dumps({"cmd": name}) + "\n").encode())
        reply = json.loads(client.makefile("rb").readline())
        if "error" in reply:
            raise RuntimeError(reply["error"])
        return reply


def prepare():
    if (ROOT / "ready").exists():
        raise RuntimeError("Сначала завершите предыдущее обновление.")
    ROOT.mkdir(mode=0o700, exist_ok=True)
    running = subprocess.call(["systemctl", "is-active", "--quiet", "printis"]) == 0
    if running:
        path = command("prepare-upgrade")["text"]
    else:
        response = run("runuser", "-u", "printis", "--", "/usr/bin/printis-server", "--offline",
                       input=b'{"cmd":"prepare-upgrade"}\n', stdout=subprocess.PIPE)
        path = json.loads(response.stdout)["text"]
    try:
        # Never use the contents of the service directory as executable files.
        backup = Path(path)
        if backup.parent != Path("/var/backups/printis") or backup.is_symlink():
            raise RuntimeError("Некорректный путь к копии.")
        shutil.copyfile(backup, ROOT / "printis.db")
        with (ROOT / "printis.db").open("rb") as file:
            if hashlib.file_digest(file, "sha256").hexdigest() != json.loads(Path(path + ".json").read_bytes())["checksum"]:
                raise RuntimeError("Нарушена целостность копии.")
        for source in FILES:
            shutil.copy2(source, ROOT / source.name)
        MARK.touch()
        (ROOT / "ready").touch()
        os.sync()
        run("systemctl", "stop", "printis")
    except Exception:
        MARK.unlink(missing_ok=True)
        (ROOT / "ready").unlink(missing_ok=True)
        if running:
            command("finish-upgrade")
        raise


def start():
    run("systemctl", "daemon-reload")
    run("systemctl", "start", "printis")
    for _ in range(30):
        if not Path("/run/printis/admin.sock").exists():
            time.sleep(0.5)
            continue
        result = subprocess.run(["/usr/bin/pis", "status"], capture_output=True, timeout=15)
        if result.returncode == 0 and "Локальный API · доступен" in result.stdout.decode():
            return
        time.sleep(0.5)
    raise RuntimeError("Проверка службы не пройдена. Выполните sudo pis status.")


def verify():
    rolled_back = False
    try:
        start()
    except Exception:
        if not (ROOT / "ready").is_file():
            raise
        run("systemctl", "stop", "printis")
        for dest in FILES:
            temp = dest.with_suffix(".printis-old")
            shutil.copy2(ROOT / dest.name, temp)
            temp.replace(dest)
        for suffix in ("", "-wal", "-shm"):
            file = DATA / ("printis.db" + suffix)
            if file.exists():
                file.replace(ROOT / ("failed.db" + suffix))
        run("install", "-o", "printis", "-g", "printis", "-m", "600", ROOT / "printis.db", DATA / "printis.db")
        start()
        rolled_back = True
    if MARK.exists() or (ROOT / "ready").exists():
        command("finish-upgrade")
        MARK.unlink(missing_ok=True)
        (ROOT / "ready").unlink(missing_ok=True)
        os.sync()
    if rolled_back:
        raise RuntimeError("Обновление не удалось. Восстановлены предыдущие программы и база.")


if __name__ == "__main__":
    try:
        if sys.argv[1] == "prepare":
            prepare()
        else:
            verify()
    except Exception as exc:
        sys.exit(str(exc))
