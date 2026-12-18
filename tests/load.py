"""Local HTTP latency sample, 100 different registered loopback source IPs."""
from concurrent.futures import ThreadPoolExecutor
from datetime import datetime, timedelta, timezone
from pathlib import Path
import os
import socket
import sqlite3
import subprocess
import tempfile
import threading
import time
import smoke


def measure(route, data=None, full=False):
    ready = threading.Barrier(100, timeout=30)

    def send(i):
        ready.wait()
        start = time.monotonic()
        result = smoke.api(route, data, ip=f"127.0.0.{i}")
        assert result
        if full and route == "jobs":
            assert result["activeCount"] == len(result["jobs"]) == 3
            assert result["queueSize"] == 300
            assert [job["position"] for job in result["jobs"]] == [i, i+100, i+200]
        if full and route == "limits":
            assert result["dailyReserved"] == result["weeklyReserved"] == 3
        return (time.monotonic()-start)*1000

    with ThreadPoolExecutor(100) as pool:
        timings = sorted(pool.map(send, range(1, 101)))
    print(f"{route} n=100  p50={timings[49]:.1f} ms  p95={timings[94]:.1f} ms  max={timings[-1]:.1f} ms")


with tempfile.TemporaryDirectory() as temp:
    smoke.env = dict(os.environ, PRINTIS_HOME=temp)
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        smoke.port = sock.getsockname()[1]
    subprocess.run([smoke.BIN / "printis-server", "--offline"], input=b'{"cmd":"defaults"}\n',
                   env=smoke.env, check=True, stdout=subprocess.DEVNULL)
    with sqlite3.connect(Path(temp)/"printis.db") as db:
        db.execute("UPDATE settings SET value='simulation' WHERE key='mode'")
        db.execute("UPDATE settings SET value=? WHERE key='port'", (str(smoke.port),))
        db.executemany("INSERT INTO computers(ip,created_at,updated_at) VALUES(?,datetime('now'),datetime('now'))",
                       [(f"127.0.0.{i}",) for i in range(1, 101)])
    db.close()
    smoke.start()
    try:
        measure("limits")
        measure("jobs")
        measure("print-checks", smoke.metadata(smoke.make_pdf()))
    finally:
        smoke.stop()

    # Preload the maximum default queue in the isolated database. Pausing
    # dispatch keeps all 300 reservations stable throughout the sample.
    now = datetime.now(timezone.utc)
    date = now.astimezone(timezone(timedelta(hours=3))).date()
    monday = date - timedelta(days=date.weekday())
    stamp = now.isoformat(timespec="milliseconds").replace("+00:00", "Z")
    with sqlite3.connect(Path(temp)/"printis.db") as db:
        db.execute("UPDATE settings SET value='1' WHERE key='paused'")
        for i in range(300):
            pc = i % 100 + 1
            uid = smoke.uid()
            file = Path(temp)/"simulation/jobs"/(uid+".pdf")
            file.write_bytes(smoke.make_pdf(1))
            db.execute("""INSERT INTO jobs(id, computer_id, ip, file, file_name, pages, copies,
                first_page, last_page, duplex, mode, status, queue_remaining_ms, estimated_sheets,
                reserved_sheets, created_at, accepted_at, status_changed_at, day, week)
                VALUES(?,?,?,?,'test.pdf',1,1,0,0,0,'simulation','queued',600000,1,1,?,?,?,?,?)""",
                (uid, pc, f"127.0.0.{pc}", str(file), stamp, stamp, stamp, str(date), str(monday)))
    db.close()
    smoke.start()
    try:
        print("300 queued jobs")
        measure("limits", full=True)
        measure("jobs", full=True)
    finally:
        smoke.stop()
