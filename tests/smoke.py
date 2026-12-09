"""Exercise the API, admin CLI and simulator without a printer or an existing database."""

import base64
import concurrent.futures
import contextlib
import http.client
import json
from pathlib import Path
import socket
import sqlite3
import ssl
import subprocess
import sys
import tempfile
import time
import uuid
from datetime import datetime, timedelta
from zoneinfo import ZoneInfo


def pdf(pages):
    objects = [
        b"<< /Type /Catalog /Pages 2 0 R >>",
        f"<< /Type /Pages /Count {pages} /Kids [{ ' '.join(f'{i + 3} 0 R' for i in range(pages)) }] >>".encode(),
    ]
    objects += [b"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 595 842] /Resources << >> >>"] * pages
    content = b"%PDF-1.4\n"
    offsets = []
    for index, obj in enumerate(objects, 1):
        offsets.append(len(content))
        content += f"{index} 0 obj\n".encode() + obj + b"\nendobj\n"
    xref = len(content)
    content += f"xref\n0 {len(objects) + 1}\n0000000000 65535 f \n".encode()
    for offset in offsets:
        content += f"{offset:010d} 00000 n \n".encode()
    return content + f"trailer\n<< /Size {len(objects) + 1} /Root 1 0 R >>\nstartxref\n{xref}\n%%EOF\n".encode()


def eventually(test, seconds=12):
    until = time.monotonic() + seconds
    while time.monotonic() < until:
        result = test()
        if result:
            return result
        time.sleep(0.2)
    raise AssertionError("Condition did not become true before the timeout")


class Harness:
    def __init__(self, build, directory):
        self.build = build
        self.directory = directory
        self.data = directory / "data"
        with socket.socket() as sock:
            sock.bind(("127.0.0.1", 0))
            self.port = sock.getsockname()[1]
        self.env = None
        self.tls = None

    def admin(self, *args):
        return subprocess.check_output(
            [self.build / "printis-admin", "--data-dir", self.data, *args], text=True
        )

    @contextlib.contextmanager
    def server(self, *args):
        with tempfile.TemporaryFile() as logs:
            process = subprocess.Popen(
                [self.build / "printis-server", "--port", str(self.port),
                 "--data-dir", self.data, *args],
                stdout=logs, stderr=logs, env=self.env,
            )

            def ready():
                if process.poll() is not None:
                    raise RuntimeError(f"Server exited: {process.returncode}")
                try:
                    return self.request("GET", "/health")[0] == 200
                except OSError:
                    return False

            try:
                eventually(ready)
                yield
            except Exception:
                logs.seek(0)
                print(logs.read().decode(), file=sys.stderr)
                raise
            finally:
                if process.poll() is None:
                    process.terminate()
                    process.wait(timeout=10)

    def request(self, method, route, body=None, key=None, source="127.0.0.1", headers=None):
        headers = dict(headers or {})
        if method == "POST":
            headers["Idempotency-Key"] = key or uuid.uuid4().hex
        kwargs = {"timeout": 5, "source_address": (source, 0)}
        if self.tls:
            connection = http.client.HTTPSConnection("127.0.0.1", self.port, context=self.tls, **kwargs)
        else:
            connection = http.client.HTTPConnection("127.0.0.1", self.port, **kwargs)
        try:
            connection.request(method, "/api/v1" + route, body=body, headers=headers)
            response = connection.getresponse()
            return response.status, json.loads(response.read())
        finally:
            connection.close()

    def check(self, options, **kwargs):
        return self.request("POST", "/print-checks", json.dumps(options), **kwargs)

    def upload(self, options, body, **kwargs):
        header = base64.urlsafe_b64encode(json.dumps(options).encode()).decode().rstrip("=")
        return self.request("POST", "/jobs", body, headers={
            "X-PrintIS-Options": header, "Content-Type": "application/pdf"
        }, **kwargs)

    def job(self, job_id, **kwargs):
        status, body = self.request("GET", f"/jobs/{job_id}", **kwargs)
        assert status == 200, (status, body)
        return body["job"]


def run(build, directory):
    demo = Harness(build, directory)
    demo.admin("init")
    first = json.loads(demo.admin("register", "127.0.0.1", "--alias", "First"))
    second = json.loads(demo.admin("register", "127.0.0.3", "--alias", "Second"))
    demo.admin("limits", "--daily", "6", "--weekly", "20")
    options = dict(fileName="five pages.pdf", pages=5, first=1, last=3, copies=2, duplex=True)
    file = pdf(5)

    with demo.server("--simulate"):
        status, overview = demo.request("GET", "/jobs?active=true", source="127.0.0.2")
        assert status == 403 and "limits" not in overview, (status, overview)
        status, overview = demo.request("GET", "/jobs?active=true")
        assert status == 200 and overview["jobs"] == [], (status, overview)
        limits = overview["limits"]
        assert limits["dailyLimit"] == limits["dailyAvailable"] == 6, limits
        assert limits["weeklyLimit"] == limits["weeklyAvailable"] == 20, limits
        for key in ("dailyResetsAt", "weeklyResetsAt"):
            reset = datetime.fromisoformat(limits[key])
            assert reset.hour == reset.minute == 0 and reset.utcoffset() == timedelta(hours=3), limits
        assert datetime.fromisoformat(limits["weeklyResetsAt"]).weekday() == 0, limits

        denied = demo.check(options, source="127.0.0.2")
        assert denied[0] == 403 and denied[1]["ip"] == "127.0.0.2", denied
        assert "администратору" in denied[1]["reason"]
        bad_range = demo.check(dict(options, first=4, last=2))
        assert bad_range[0] == 400 and bad_range[1]["code"] == "invalid_range", bad_range
        refused = demo.upload(dict(options, last=4), pdf(3))
        assert refused[0] == 422 and refused[1]["code"] == "invalid_range", refused
        assert "1–4" in refused[1]["reason"] and "только 3" in refused[1]["reason"], refused
        bad_pdf = demo.upload(options, b"invalid PDF")
        assert bad_pdf[0] == 422 and bad_pdf[1]["code"] == "invalid_pdf", bad_pdf
        for _ in range(2):
            check = demo.check(options)
            assert check[0] == 200 and check[1]["dailyAvailable"] == 6 and check[1]["required"] == 4, check

        keys = [uuid.uuid4().hex, uuid.uuid4().hex]
        with concurrent.futures.ThreadPoolExecutor(2) as pool:
            results = list(pool.map(lambda key: demo.upload(options, file, key=key), keys))
        assert sorted(status for status, _ in results) == [201, 409], results
        accepted = next(i for i, result in enumerate(results) if result[0] == 201)
        accepted_key = keys[accepted]
        accepted_job = results[accepted][1]["job"]
        job_id = accepted_job["id"]
        assert accepted_job["status_changed_at"] == accepted_job["accepted_at"], accepted_job
        assert demo.upload(options, file, key=accepted_key) == results[accepted]
        assert demo.request("GET", f"/jobs/{job_id}", source="127.0.0.3")[0] == 404
        reserved = demo.request("GET", "/jobs?active=true")[1]["limits"]
        assert reserved["dailyAvailable"] == 2 and reserved["weeklyAvailable"] == 16, reserved
        separate = demo.request("GET", "/jobs?active=true", source="127.0.0.3")[1]
        assert separate["jobs"] == [] and separate["limits"]["dailyAvailable"] == 6, separate

    with demo.server("--simulate"):
        timed_job = eventually(lambda: (job if (job := demo.job(job_id))["status"] == "simulated" else None))
        assert timed_job["charged"] == 4 and timed_job["accounting"] == "estimated", timed_job
        assert timed_job["status_changed_at"] == timed_job["finished_at"] > timed_job["accepted_at"], timed_job
        assert demo.upload(options, file, key=accepted_key)[1]["job"]["id"] == job_id
        eventually(lambda: not list((demo.data / "spool").glob("*.pdf")))

        accepted_at = datetime.fromisoformat(timed_job["accepted_at"]).astimezone(ZoneInfo("Europe/Moscow"))
        assert timed_job["day"] == accepted_at.date().isoformat()
        assert timed_job["week"] == (accepted_at.date() - timedelta(days=accepted_at.weekday())).isoformat()

        changed = json.loads(demo.admin("update", str(first["id"]), "--ip", "127.0.0.2", "--alias", "Renamed"))
        assert changed["id"] == first["id"]
        after_ip = demo.check(options, source="127.0.0.2")
        assert after_ip[0] == 409 and after_ip[1]["dailyAvailable"] == 2, after_ip
        assert demo.job(job_id, source="127.0.0.2")["alias"] == "First"
        assert demo.check(options, source="127.0.0.3")[1]["dailyAvailable"] == 6

        demo.admin("override", str(second["id"]), "--weekly", "0")
        overridden = demo.request("GET", "/jobs?active=true", source="127.0.0.3")[1]["limits"]
        assert overridden["dailyLimit"] == 6 and overridden["weeklyLimit"] == 0, overridden
        weekly_limit = demo.check(options, source="127.0.0.3")
        assert weekly_limit[0] == 409 and weekly_limit[1]["weeklyAvailable"] == 0
        demo.admin("override", str(second["id"]), "--weekly", "default")
        assert demo.check(options, source="127.0.0.3")[0] == 200

        canceled = demo.upload(options, file, source="127.0.0.3")[1]["job"]["id"]
        action = demo.request("POST", f"/jobs/{canceled}/cancel", source="127.0.0.3")
        assert action[0] == 202, action
        eventually(lambda: demo.job(canceled, source="127.0.0.3")["status"] == "canceled")
        assert demo.job(canceled, source="127.0.0.3")["charged"] == 0
        released = demo.request("GET", "/jobs?active=true", source="127.0.0.3")[1]["limits"]
        assert released["dailyAvailable"] == released["dailyLimit"] == 6, released
        assert released["weeklyAvailable"] == released["weeklyLimit"] == 20, released

        demo.admin("override", str(second["id"]), "--daily", "10")
        old = demo.upload(options, file, source="127.0.0.3")[1]["job"]["id"]
        eventually(lambda: demo.job(old, source="127.0.0.3")["status"] == "printing")
        printing = demo.job(old, source="127.0.0.3")
        assert printing["status_changed_at"] > printing["accepted_at"], printing
        time.sleep(0.65)
        assert demo.job(old, source="127.0.0.3")["status_changed_at"] == printing["status_changed_at"]
        small = dict(options, first=1, last=1, copies=1, duplex=False)
        behind = demo.upload(small, file, source="127.0.0.2")[1]["job"]["id"]
        assert demo.request("POST", f"/jobs/{behind}/cancel", source="127.0.0.2")[0] == 202
        eventually(lambda: demo.job(behind, source="127.0.0.2")["status"] == "canceled", 2)
        assert demo.job(behind, source="127.0.0.2")["charged"] == 0
        key = uuid.uuid4().hex
        retry = demo.request("POST", f"/jobs/{old}/retry", key=key, source="127.0.0.3")
        assert retry[0] == 202, retry
        assert demo.request("POST", f"/jobs/{old}/retry", key=key, source="127.0.0.3") == retry

    with demo.server("--simulate"):
        new = eventually(lambda: demo.job(old, source="127.0.0.3").get("replacement"))
        assert new["id"] != old and new["id"] != canceled
        eventually(lambda: demo.job(new["id"], source="127.0.0.3")["status"] == "simulated")
        eventually(lambda: not list((demo.data / "spool").glob("*.pdf")))
        demo.admin("override", str(second["id"]), "--daily", "20")
        queued = demo.upload(options, file, source="127.0.0.3")[1]["job"]["id"]
        demo.admin("override", str(second["id"]), "--daily", "0")
        assert demo.request("POST", f"/jobs/{queued}/retry", source="127.0.0.3")[0] == 202
        rejection = eventually(lambda: demo.job(queued, source="127.0.0.3").get("replacement"))
        assert rejection["status"] == "rejected" and "недостаточно" in rejection["reason"]
        eventually(lambda: not list((demo.data / "spool").glob("*.pdf")))

    # Emulate an older successful CUPS hand-off and verify its migration and user report.
    with sqlite3.connect(demo.data / "printis.sqlite") as db:
        db.execute("ALTER TABLE jobs DROP COLUMN status_changed_at")
        db.execute("ALTER TABLE jobs DROP COLUMN user_reported_at")
        db.execute("DROP INDEX jobs_recent")
        db.execute("ALTER TABLE jobs DROP COLUMN handed_off_at")
        db.execute("UPDATE jobs SET status = 'completed', cups_id = 17 WHERE id = ?", (job_id,))
    route = f"/jobs/{job_id}/report-no-output"
    with demo.server("--simulate"):
        migrated = demo.job(job_id, source="127.0.0.2")
        assert migrated["status"] == "submitted" and migrated["handed_off_at"], migrated
        assert migrated["status_changed_at"] == migrated["finished_at"], migrated
        assert demo.request("POST", route, source="127.0.0.3")[0] == 404
        before = demo.check(options, source="127.0.0.2")[1]["dailyAvailable"]
        status, response = demo.request("POST", route, source="127.0.0.2")
        assert status == 200 and response["job"]["user_reported_at"], response
        assert response["job"]["status_changed_at"] == migrated["status_changed_at"], response
        repeated = demo.request("POST", route, source="127.0.0.2")[1]["job"]
        assert repeated["user_reported_at"] == response["job"]["user_reported_at"]
        overview = demo.request("GET", "/jobs?active=true", source="127.0.0.2")[1]
        assert overview["jobs"] == [] and overview["recent"][0]["id"] == job_id, overview
        assert overview["limits"]["dailyAvailable"] == before
        assert response["job"]["status"] == "submitted"

    certificate = directory / "test.pem"
    key = directory / "test.key"
    subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1",
                    "-keyout", key, "-out", certificate, "-subj", "/CN=127.0.0.1",
                    "-addext", "subjectAltName=IP:127.0.0.1"],
                   check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    demo.tls = ssl.create_default_context(cafile=str(certificate))
    with demo.server("--simulate", "--cert", str(certificate), "--key", str(key)):
        assert demo.request("GET", "/health")[0] == 200

    history = json.loads(demo.admin("history"))
    assert any(job["status"] == "rejected" and job["ip"] == "127.0.0.2" for job in history)
    with sqlite3.connect(demo.data / "printis.sqlite") as db:
        assert db.execute("PRAGMA integrity_check").fetchone()[0] == "ok"
    print("OK: registration, quotas, concurrent upload, ownership, idempotency, cancellation, retry, restart, TLS, cleanup.")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="printis-smoke-") as directory:
        run(Path(sys.argv[1] if len(sys.argv) > 1 else "build").resolve(), Path(directory))
