"""Black-box tests. No system data, physical print jobs or privileged calls."""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import hashlib
import http.client
import json
import os
import socket
import sqlite3
import subprocess
import sys
import tempfile
import time
import uuid

BIN = Path(sys.argv[1]).resolve()
CHUNK = 4194304


def make_pdf(count=5, padding=0):
    data = b"%PDF-1.4\n"
    pages = " ".join(f"{n+3} 0 R" for n in range(count))
    objs = ["<< /Type /Catalog /Pages 2 0 R >>", f"<< /Type /Pages /Count {count} /Kids [{pages}] >>"]
    objs.extend(["<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] >>"] * count)
    offsets = []
    for n, obj in enumerate(objs, 1):
        offsets.append(len(data))
        data += f"{n} 0 obj\n{obj}\nendobj\n".encode()
    data += b" " * padding
    xref = len(data)
    data += f"xref\n0 {len(objs)+1}\n0000000000 65535 f \n".encode()
    for pos in offsets:
        data += f"{pos:010} 00000 n \n".encode()
    return data + f"trailer\n<< /Size {len(objs)+1} /Root 1 0 R >>\nstartxref\n{xref}\n%%EOF\n".encode()


def eventually(fn, timeout=9):
    limit = time.monotonic() + timeout
    while time.monotonic() < limit:
        value = fn()
        if value:
            return value
        time.sleep(0.08)
    raise AssertionError(f"timeout {fn}")


def uid():
    return str(uuid.uuid4())


def start():
    global server
    server = subprocess.Popen([BIN/"printis-server"], env=env)
    def ready():
        assert server.poll() is None
        try:
            return api("health") == {"status": "ok"}
        except OSError:
            return False
    eventually(ready)


def stop():
    if server.poll() is None:
        server.terminate()
        server.wait(timeout=4)


def cli(*args, fail=False):
    p = subprocess.run([BIN/"pis", *map(str, args)], capture_output=True, text=True, timeout=12, env=env)
    assert (p.returncode != 0) == fail, (args, p.stdout, p.stderr)
    return (p.stderr if fail else p.stdout).strip()


def api(route, data=None, expected=200, key=None, version="1.0.0", ip="127.0.0.1", method=None):
    raw = isinstance(data, bytes)
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=6, source_address=(ip, 0))
    headers = {"Accept":"application/json", "Content-Type":"application/octet-stream" if raw else "application/json",
               "Idempotency-Key":key or uid(), "X-PrintIS-Version":version}
    conn.request(method or ("PUT" if raw else "GET" if data is None else "POST"), "/api/v1/"+route,
                 data if raw or data is None else json.dumps(data).encode(), headers)
    r = conn.getresponse()
    o = json.loads(r.read())
    conn.close()
    assert r.status == expected, (route, r.status, o)
    if expected >= 400:
        assert {"code", "reason", "retryable", "details"} <= o.keys()
    return o


def metadata(doc, **kw):
    d = dict(fileName="Отчёт.pdf", pages=5, fileSize=len(doc), sha256=hashlib.sha256(doc).hexdigest(),
             first=0, last=0, copies=1, duplex=True)
    d.update(kw)
    return d


def upload(doc, **kw):
    u = api("uploads", metadata(doc, **kw), 201)["uploadId"]
    for i in range(0, len(doc), CHUNK):
        api(f"uploads/{u}/chunks/{i//CHUNK}", doc[i:i+CHUNK])
    return u


def create(u):
    r = api("jobs", {"uploadId":u}, 202)
    key = r["attemptId"]
    def finished():
        a = api("attempts/"+key)
        if a["state"] != "pending":
            return a
    return eventually(finished)


def run():
    doc = make_pdf()
    params = metadata(doc)
    other = subprocess.run([BIN / "printis-server", "--offline"], input=b'{"cmd":"defaults"}\n',
                           capture_output=True, timeout=5, env=env)
    assert other.returncode and "уже занят" in other.stderr.decode(), other
    assert "PrintIS" in cli("--version")
    assert cli("help", "limits") == cli("limits", "--help")
    assert len(api("info")) == 4
    key = uid()
    for _ in range(2):
        assert api("print-checks", params, 403, key)["code"] == "computer_not_registered"
    assert json.loads(cli("history", "--json"))["total"] == 1
    assert "ПК 1" in cli("register", "127.0.0.1", "--alias", "ПК тест")
    cli("register", "127.0.0.1", fail=True)
    cli("register", "127.0.0.2")
    assert api("limits", expected=409, version="2")["code"] == "version_mismatch"
    assert api("print-checks", params, 503)["code"] == "printer_unavailable"
    cli("simulate", "on")
    assert api("info")["mode"] == "simulation"
    cli("limits", "--weekly", 30, "--daily", 6)
    cli("limits", 1, "--daily", 8, "--weekly", -1, fail=True)
    assert api("limits")["dailyLimit"] == 6
    for cmd in [("history","--limit",101), ("stats","--today","--month"), ("remove",1), ("pause","extra"), ("config","print-stall-timeout",0)]:
        cli(*cmd, fail=True)
    assert api("print-checks", dict(params, first=5, last=2), 400)["code"]=="invalid_range"
    assert api("print-checks", dict(params, copies=2))["requiredSheets"] == 6
    assert api("print-checks",dict(params,copies=3),409)["code"] == "daily_limit_exceeded"
    assert api("limits")["dailyReserved"] == 0
    key = uid()
    assert api("print-checks",params,key=key) == api("print-checks", params, key=key)
    assert api("uploads",params,409,key)["code"] == "idempotency_conflict"
    assert api("jobs?active=true&recent=true",expected=400)["code"] == "invalid_request"
    print("registration, options, accounting and idempotency OK",flush=True)
    cli("config","uploads",1)
    u=api("uploads",params,201)["uploadId"]
    w=api("uploads",params,202)["uploadId"]
    assert api("uploads/"+w)["state"]=="waiting"
    api("uploads/"+u,method="DELETE")
    eventually(lambda:api("uploads/"+w)["state"]=="uploading")
    api("uploads/"+w,method="DELETE")
    cli("config","uploads",10)
    bad=create(upload(doc,sha256="0"*64))
    assert bad["error"]["code"]=="checksum_mismatch",bad
    assert create(upload(b"%PDF-1.5\nbad"))["error"]["code"]=="invalid_pdf"
    big=make_pdf(padding=CHUNK)
    u=api("uploads",metadata(big),201)["uploadId"]
    path="uploads/"+u
    api(path,expected=404,ip="127.0.0.2")
    api(path+"/chunks/1",big[CHUNK:],409)
    key=uid()
    for _ in range(2):
        assert api(path+"/chunks/0",big[:CHUNK],key=key)["receivedBytes"]==CHUNK
    stop()
    start()
    assert api(path)["nextChunk"]==1
    api(path+"/chunks/1",big[CHUNK:])
    cli("limits",1,"--daily",0)
    assert create(u)["error"]["code"]=="daily_limit_exceeded"
    cli("limits",1,"--daily","default")
    print("upload FIFO, resume, digest and quota recheck OK",flush=True)
    u1,u2=upload(doc,duplex=False),upload(doc,duplex=False)
    with ThreadPoolExecutor(2) as pool:
        results=list(pool.map(create,[u1,u2]))
    assert sorted(x["httpStatus"] for x in results)==[201,409],results
    idx=0 if results[0]["httpStatus"]==201 else 1
    job=results[idx]["response"]["job"]
    assert api("jobs",{"uploadId":[u1,u2][idx]},201)["job"]["id"]==job["id"]
    assert api("limits")["dailyReserved"]==5
    api("jobs/"+job["id"],expected=404,ip="127.0.0.2")
    cli("update",1,"--ip","127.0.0.3",fail=True)
    cli("simulate","off",fail=True)
    cli("remove",1,"--yes",fail=True)
    cli("pause")
    cli("pause")
    stop()
    start()
    assert api("info")["paused"] is True
    assert api("print-checks",params,503)["code"]=="printing_paused"
    cli("resume")
    eventually(lambda:api("limits")["dailyUsed"]==5)
    closed = api("jobs/"+job["id"])["job"]
    assert api("jobs?recent=true&limit=1")["recent"] == [closed]
    assert api("jobs?recent=true&limit=1&page=2")["recent"] == []
    assert not list((folder/"simulation/jobs").glob("*.pdf"))
    for _ in range(2):
        cli("adjust",job["number"],"--sheets",1,"--reason","Замятие")
    assert "После ручной правки 1" in cli("stats","--week")
    assert api("limits")["weeklyAvailable"]==29
    assert "Замятие" in cli("job",job["number"],"--events")
    cli("config","max-jobs",1)
    assert create(upload(doc))["httpStatus"]==201
    page = api("jobs?limit=1")
    assert page["hasMore"] and page["total"] == 2 and len(page["jobs"]) == 1
    assert page["jobs"][0]["duplex"] is True and page["recent"] == []
    assert api("jobs?limit=1&page=2")["recent"][0]["id"] == job["id"]
    assert api("print-checks",params,409)["code"]=="queue_limit_exceeded"
    cli("cancel","--all","--yes")
    assert api("limits")["dailyReserved"]==0
    cli("simulate","off")
    assert api("limits")["dailyUsed"]==0
    cli("simulate","on")
    cli("update",1,"--ip","127.0.0.3")
    api("limits",expected=403)
    assert api("limits",ip="127.0.0.3")["dailyUsed"]==1
    cli("remove",1,"--yes")
    cli("register","127.0.0.1")
    assert api("limits")["dailyUsed"]==0 and api("jobs")["total"]==0
    print("concurrent admission, pause, restart, cancellation, correction and isolation OK",flush=True)
    cli("backup")
    stop()
    db=folder/"printis.db"
    db.write_bytes(b"corrupt")
    start()
    assert api("info")["registered"] and "неполные" in cli("stats")
    stop()
    with sqlite3.connect(db) as con:
        con.execute("UPDATE schema_version SET version=999")
        assert con.execute("pragma integrity_check").fetchone()[0]=="ok"
    con.close()
    p=subprocess.run([BIN/"printis-server","--offline"],input=b'{"cmd":"status"}\n',capture_output=True,env=env)
    assert p.returncode and "999" in p.stdout.decode(),p
    (folder/"backups").rename(folder/"backups-unavailable")
    db.write_bytes(b"corrupt")
    p = subprocess.run([BIN / "printis-server", "--offline"], input=b'{"cmd":"status"}\n',
                       capture_output=True, timeout=5, env=env)
    assert p.returncode and "Исправных копий нет" in p.stdout.decode(), p
    assert db.read_bytes() == b"corrupt"
    print("restore, schema guard and blocking without valid backups OK",flush=True)


if __name__=="__main__":
    with tempfile.TemporaryDirectory() as temp:
        folder=Path(temp)
        env=dict(os.environ,PRINTIS_HOME=temp)
        with socket.socket() as sock:
            sock.bind(("127.0.0.1",0))
            port=sock.getsockname()[1]
        subprocess.run([BIN/"printis-server","--offline"],input=json.dumps({"cmd":"config","arg":"port","value":str(port)}).encode(),check=True,env=env)
        start()
        try:
            run()
        finally:
            stop()
