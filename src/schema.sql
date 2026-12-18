CREATE TABLE schema_version(version INTEGER PRIMARY KEY, applied_at TEXT NOT NULL);
CREATE TABLE settings(key TEXT PRIMARY KEY, value TEXT NOT NULL, type TEXT NOT NULL, updated_at TEXT NOT NULL);
CREATE TABLE backups(id INTEGER PRIMARY KEY, path TEXT UNIQUE, size INTEGER, checksum TEXT, created_at TEXT, verified_at TEXT, status TEXT);
CREATE TABLE computers(
 id INTEGER PRIMARY KEY AUTOINCREMENT, ip TEXT NOT NULL, alias TEXT NOT NULL DEFAULT '',
 daily INTEGER CHECK(daily>=0), weekly INTEGER CHECK(weekly>=0),
 created_at TEXT NOT NULL, updated_at TEXT NOT NULL, deleted_at TEXT);
CREATE UNIQUE INDEX live_ip ON computers(ip) WHERE deleted_at IS NULL;
CREATE TABLE limits(id INTEGER PRIMARY KEY CHECK(id=1),daily INTEGER NOT NULL CHECK(daily>=0),weekly INTEGER NOT NULL CHECK(weekly>=0),updated_at TEXT NOT NULL);
CREATE TABLE jobs(
 seq INTEGER PRIMARY KEY AUTOINCREMENT,id TEXT UNIQUE NOT NULL,computer_id INTEGER REFERENCES computers,
 parent_job_id TEXT REFERENCES jobs(id) ON DELETE SET NULL, ip TEXT NOT NULL,alias TEXT DEFAULT '',
 file_name TEXT,file TEXT,file_hash TEXT,file_size INTEGER,pages INTEGER,first_page INTEGER,last_page INTEGER,copies INTEGER,duplex INTEGER,
 estimated_sheets INTEGER CHECK(estimated_sheets>=0), reserved_sheets INTEGER NOT NULL DEFAULT 0 CHECK(reserved_sheets>=0),
 original_charged_sheets INTEGER CHECK(original_charged_sheets>=0),charged_sheets INTEGER CHECK(charged_sheets>=0),
 accounting TEXT CHECK(accounting IN ('actual','estimated','none')),manual_override INTEGER NOT NULL DEFAULT 0,
 status TEXT NOT NULL, reason TEXT, error_code TEXT,mode TEXT NOT NULL CHECK(mode IN ('real','simulation')),
 cups_id INTEGER,cups_queue TEXT,cups_tag TEXT UNIQUE,stage TEXT NOT NULL DEFAULT 'waiting',cancel_requested INTEGER NOT NULL DEFAULT 0,
 created_at TEXT NOT NULL,accepted_at TEXT,started_at TEXT,last_progress_at TEXT,finished_at TEXT,status_changed_at TEXT NOT NULL,
 handed_off_at TEXT,user_reported_at TEXT,queue_deadline TEXT,queue_remaining_ms INTEGER,fault_deadline TEXT,day TEXT,week TEXT,
 cups_reconciliation_pending INTEGER NOT NULL DEFAULT 0,observed_sheets INTEGER,observe_until TEXT,boot TEXT,
 CHECK((status='rejected' AND accepted_at IS NULL AND reserved_sheets=0 AND charged_sheets IS NULL AND original_charged_sheets IS NULL)
 OR (status!='rejected' AND accepted_at IS NOT NULL AND day IS NOT NULL AND week IS NOT NULL AND computer_id IS NOT NULL
 AND estimated_sheets IS NOT NULL AND estimated_sheets>0 AND
 ((finished_at IS NULL AND reserved_sheets=estimated_sheets AND charged_sheets IS NULL AND original_charged_sheets IS NULL AND accounting IS NULL)
 OR (finished_at IS NOT NULL AND reserved_sheets=0 AND charged_sheets IS NOT NULL AND original_charged_sheets IS NOT NULL AND accounting IS NOT NULL)))));
CREATE INDEX jobs_period ON jobs(computer_id,mode,week,day);
CREATE INDEX mode_day ON jobs(computer_id,mode,day);
CREATE INDEX jobs_state ON jobs(status,seq);
CREATE INDEX jobs_finish ON jobs(finished_at);
CREATE INDEX jobs_cups ON jobs(cups_queue,cups_id);
CREATE TABLE adjustments(id INTEGER PRIMARY KEY, job_id TEXT NOT NULL REFERENCES jobs(id) ON DELETE CASCADE,
 old_sheets INTEGER NOT NULL,new_sheets INTEGER NOT NULL,source TEXT NOT NULL,reason TEXT NOT NULL,created_at TEXT NOT NULL);
CREATE TABLE job_events(id INTEGER PRIMARY KEY, job_id TEXT NOT NULL REFERENCES jobs(id) ON DELETE CASCADE,
 old_status TEXT,new_status TEXT NOT NULL,reason TEXT,created_at TEXT NOT NULL);
CREATE INDEX changes ON adjustments(job_id,created_at);
CREATE INDEX events ON job_events(job_id,created_at);
CREATE TABLE attempts(
 id INTEGER PRIMARY KEY,computer_id INTEGER REFERENCES computers,actor TEXT NOT NULL,operation TEXT NOT NULL,key TEXT NOT NULL,
 request_hash TEXT NOT NULL,state TEXT NOT NULL,job_id TEXT REFERENCES jobs(id) ON DELETE SET NULL,
 http_status INTEGER,response TEXT,created_at TEXT NOT NULL,finished_at TEXT,upload_id TEXT,source_id TEXT,mode TEXT,
 UNIQUE(actor,operation,key),UNIQUE(actor,key));
CREATE INDEX pending ON attempts(state,upload_id);
CREATE TABLE uploads(
 id TEXT PRIMARY KEY,computer_id INTEGER NOT NULL REFERENCES computers,attempt_id INTEGER UNIQUE NOT NULL REFERENCES attempts,
 file_name TEXT NOT NULL,file_path TEXT NOT NULL,expected_size INTEGER NOT NULL CHECK(expected_size>0),
 received_size INTEGER NOT NULL DEFAULT 0 CHECK(received_size BETWEEN 0 AND expected_size),next_chunk INTEGER NOT NULL DEFAULT 0 CHECK(next_chunk>=0),
 sha256 TEXT NOT NULL,options TEXT NOT NULL,state TEXT NOT NULL,created_at TEXT NOT NULL,last_activity TEXT NOT NULL,job_id TEXT UNIQUE REFERENCES jobs(id) ON DELETE SET NULL,
 mode TEXT NOT NULL,ip TEXT NOT NULL,deadline TEXT,error TEXT);
CREATE INDEX upload_state ON uploads(state,attempt_id);
