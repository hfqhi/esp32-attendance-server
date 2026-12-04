import csv
import os
import sqlite3
import threading
import time
from datetime import datetime, timedelta

_auto_mark_lock = threading.Lock()
_last_auto_mark_ts = 0.0
AUTO_MARK_THROTTLE_SEC = 45.0

DB_PATH = "attendance.db"

VALID_DAYS = ("Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday", "Sunday")


def get_db():
    conn = sqlite3.connect(DB_PATH)
    conn.row_factory = sqlite3.Row
    return conn


def sanitize_db_slug(text, fallback="General"):
    clean = "_".join(str(text).strip().split())
    clean = "".join(c for c in clean if c.isalnum() or c in ("-", "_"))
    return clean or fallback


def init_db():
    conn = get_db()
    cursor = conn.cursor()

    cursor.execute("""
        CREATE TABLE IF NOT EXISTS students (
            student_id TEXT PRIMARY KEY,
            full_name TEXT NOT NULL,
            section TEXT DEFAULT 'CPE-3B',
            embedding_file TEXT NOT NULL,
            created_at TEXT NOT NULL
        )
    """)

    cursor.execute("""
        CREATE TABLE IF NOT EXISTS student_subjects (
            student_id TEXT NOT NULL,
            subject_code TEXT NOT NULL DEFAULT '',
            subject TEXT NOT NULL,
            PRIMARY KEY (student_id, subject)
        )
    """)

    cursor.execute("""
        CREATE TABLE IF NOT EXISTS schedules (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            day_of_week TEXT NOT NULL DEFAULT 'Monday',
            subject_code TEXT NOT NULL DEFAULT '',
            subject TEXT NOT NULL,
            start_time TEXT NOT NULL,
            end_time TEXT NOT NULL
        )
    """)

    cursor.execute("""
        CREATE TABLE IF NOT EXISTS attendance_logs (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            student_id TEXT NOT NULL,
            full_name TEXT NOT NULL,
            subject_code TEXT NOT NULL DEFAULT '',
            subject TEXT NOT NULL,
            status TEXT NOT NULL,
            date_str TEXT NOT NULL,
            time_str TEXT NOT NULL,
            proof_image TEXT NOT NULL DEFAULT '',
            UNIQUE(student_id, subject, date_str)
        )
    """)

    cursor.execute("""
        CREATE TABLE IF NOT EXISTS sd_sync_queue (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            action TEXT NOT NULL,
            sd_path TEXT NOT NULL,
            local_rel_path TEXT NOT NULL DEFAULT '',
            payload TEXT NOT NULL DEFAULT '',
            created_at TEXT NOT NULL
        )
    """)

    sched_cols = [r["name"] for r in cursor.execute("PRAGMA table_info(schedules)").fetchall()]
    if "day_of_week" not in sched_cols:
        cursor.execute("ALTER TABLE schedules ADD COLUMN day_of_week TEXT NOT NULL DEFAULT 'Monday'")
    if "subject_code" not in sched_cols:
        cursor.execute("ALTER TABLE schedules ADD COLUMN subject_code TEXT NOT NULL DEFAULT ''")

    log_cols = [r["name"] for r in cursor.execute("PRAGMA table_info(attendance_logs)").fetchall()]
    if "subject_code" not in log_cols:
        cursor.execute("ALTER TABLE attendance_logs ADD COLUMN subject_code TEXT NOT NULL DEFAULT ''")
    if "proof_image" not in log_cols:
        cursor.execute("ALTER TABLE attendance_logs ADD COLUMN proof_image TEXT NOT NULL DEFAULT ''")

    # Migrate legacy student_subjects table schema if it existed without `subject` or `subject_code`
    ss_cols = [r["name"] for r in cursor.execute("PRAGMA table_info(student_subjects)").fetchall()]
    if ss_cols and "subject" not in ss_cols:
        migrated_rows = []
        if "subject_name" in ss_cols:
            legacy_rows = cursor.execute("SELECT student_id, subject_name FROM student_subjects").fetchall()
            for lr in legacy_rows:
                s_name = (lr["subject_name"] or "").strip()
                if not s_name:
                    continue
                sc_row = cursor.execute(
                    "SELECT subject_code FROM schedules WHERE LOWER(subject) = LOWER(?) AND subject_code != '' LIMIT 1",
                    (s_name,),
                ).fetchone()
                migrated_rows.append((lr["student_id"], sc_row["subject_code"] if sc_row else "", s_name))
        elif "schedule_id" in ss_cols:
            legacy_rows = cursor.execute("""
                SELECT ss.student_id, sc.subject_code, sc.subject
                FROM student_subjects ss
                JOIN schedules sc ON sc.id = ss.schedule_id
            """).fetchall()
            for lr in legacy_rows:
                migrated_rows.append((lr["student_id"], lr["subject_code"] or "", lr["subject"]))
        elif "subject_code" in ss_cols:
            legacy_rows = cursor.execute("""
                SELECT ss.student_id, ss.subject_code, sc.subject
                FROM student_subjects ss
                JOIN schedules sc ON LOWER(sc.subject_code) = LOWER(ss.subject_code)
            """).fetchall()
            for lr in legacy_rows:
                migrated_rows.append((lr["student_id"], lr["subject_code"] or "", lr["subject"]))

        cursor.execute("DROP TABLE student_subjects")
        cursor.execute("""
            CREATE TABLE student_subjects (
                student_id TEXT NOT NULL,
                subject_code TEXT NOT NULL DEFAULT '',
                subject TEXT NOT NULL,
                PRIMARY KEY (student_id, subject)
            )
        """)
        for stu_id, s_code, s_name in migrated_rows:
            cursor.execute(
                "INSERT OR IGNORE INTO student_subjects (student_id, subject_code, subject) VALUES (?, ?, ?)",
                (stu_id, s_code, s_name),
            )
    elif ss_cols and "subject_code" not in ss_cols:
        cursor.execute("ALTER TABLE student_subjects ADD COLUMN subject_code TEXT NOT NULL DEFAULT ''")
        cursor.execute("""
            UPDATE student_subjects
            SET subject_code = (
                SELECT s.subject_code FROM schedules s
                WHERE LOWER(s.subject) = LOWER(student_subjects.subject) AND s.subject_code != ''
                LIMIT 1
            )
            WHERE subject_code = ''
        """)

    # Normalize any legacy Windows backslashes in stored proof_image paths
    cursor.execute("UPDATE attendance_logs SET proof_image = REPLACE(proof_image, '\\', '/') WHERE proof_image LIKE '%\\%'")

    # Backfill subject_code in attendance_logs from schedules where missing
    cursor.execute("""
        UPDATE attendance_logs
        SET subject_code = (
            SELECT s.subject_code FROM schedules s
            WHERE LOWER(s.subject) = LOWER(attendance_logs.subject) AND s.subject_code != ''
            LIMIT 1
        )
        WHERE subject_code = ''
    """)

    # Migrate legacy students in existing DB who have no subject mappings yet
    existing_stu_count = cursor.execute("SELECT COUNT(*) FROM students").fetchone()[0]
    existing_map_count = cursor.execute("SELECT COUNT(*) FROM student_subjects").fetchone()[0]
    if existing_stu_count > 0 and existing_map_count == 0:
        distinct_scheds = cursor.execute("""
            SELECT DISTINCT subject, subject_code FROM schedules WHERE subject != ''
        """).fetchall()
        all_stu_ids = cursor.execute("SELECT student_id FROM students").fetchall()
        for stu in all_stu_ids:
            for sch in distinct_scheds:
                cursor.execute(
                    "INSERT OR IGNORE INTO student_subjects (student_id, subject_code, subject) VALUES (?, ?, ?)",
                    (stu["student_id"], sch["subject_code"] or "", sch["subject"]),
                )

    conn.commit()
    conn.close()


def get_student_subjects(conn, student_id):
    rows = conn.execute(
        "SELECT subject_code, subject FROM student_subjects WHERE student_id = ? ORDER BY subject_code, subject",
        (student_id,),
    ).fetchall()
    return [{"subject_code": r["subject_code"], "subject": r["subject"]} for r in rows]


def set_student_subjects(conn, student_id, subjects):
    conn.execute("DELETE FROM student_subjects WHERE student_id = ?", (student_id,))
    seen = set()
    for item in subjects or []:
        if isinstance(item, dict):
            subj_name = " ".join(str(item.get("subject", "")).split())
            subj_code = " ".join(str(item.get("subject_code", "")).split()).upper()
        else:
            subj_name = " ".join(str(item).split())
            subj_code = ""

        if not subj_name or subj_name.lower() in seen:
            continue
        seen.add(subj_name.lower())

        if not subj_code:
            row = conn.execute(
                "SELECT subject_code FROM schedules WHERE LOWER(subject) = LOWER(?) AND subject_code != '' LIMIT 1",
                (subj_name,),
            ).fetchone()
            if row:
                subj_code = row["subject_code"]

        conn.execute(
            "INSERT OR IGNORE INTO student_subjects (student_id, subject_code, subject) VALUES (?, ?, ?)",
            (student_id, subj_code, subj_name),
        )


def is_student_enrolled_in_subject(conn, student_id, subject_name):
    row = conn.execute(
        "SELECT 1 FROM student_subjects WHERE student_id = ? AND LOWER(subject) = LOWER(?)",
        (student_id, subject_name),
    ).fetchone()
    return row is not None


def queue_sd_sync(conn, action, sd_path, local_rel_path="", payload=""):
    """Queues a file operation so the ESP32-CAM MicroSD stays 1:1 with local storage."""
    clean_sd = "/" + sd_path.replace("\\", "/").lstrip("/")
    clean_local = local_rel_path.replace("\\", "/").lstrip("/")

    if action == "DELETE_FILE":
        conn.execute("DELETE FROM sd_sync_queue WHERE sd_path = ?", (clean_sd,))
    elif action == "DOWNLOAD_FILE":
        conn.execute("DELETE FROM sd_sync_queue WHERE action = 'DOWNLOAD_FILE' AND sd_path = ?", (clean_sd,))

    conn.execute(
        "INSERT INTO sd_sync_queue (action, sd_path, local_rel_path, payload, created_at) VALUES (?, ?, ?, ?, ?)",
        (action, clean_sd, clean_local, payload, datetime.now().strftime("%Y-%m-%d %H:%M:%S")),
    )


def validate_schedule_input(conn, day_of_week, subject_code, subject, start_time, end_time, exclude_id=None):
    if day_of_week not in VALID_DAYS:
        return "Select a valid day of the week."
    if not subject_code or not subject or not start_time or not end_time:
        return "Day, Subject Code, Subject Name, Start Time, and End Time are required."
    if start_time >= end_time:
        return "End time must be after start time."

    if exclude_id is not None:
        overlap = conn.execute("""
            SELECT subject_code, subject, start_time, end_time
            FROM schedules
            WHERE day_of_week = ? AND id != ? AND start_time < ? AND end_time > ?
        """, (day_of_week, exclude_id, end_time, start_time)).fetchone()
    else:
        overlap = conn.execute("""
            SELECT subject_code, subject, start_time, end_time
            FROM schedules
            WHERE day_of_week = ? AND start_time < ? AND end_time > ?
        """, (day_of_week, end_time, start_time)).fetchone()

    if overlap:
        return f"Conflicts with {overlap['subject_code']} ({overlap['subject']}) {overlap['start_time']}-{overlap['end_time']} on {day_of_week}."
    return None


def get_schedule_at_datetime(target_dt):
    """Returns (subject_code, subject, attendance_status) for a given datetime, or (None, None, None)."""
    current_day = target_dt.strftime("%A")
    current_time = target_dt.strftime("%H:%M")

    conn = get_db()
    rows = conn.execute("SELECT * FROM schedules WHERE day_of_week = ?", (current_day,)).fetchall()
    conn.close()

    for row in rows:
        if row["start_time"] <= current_time <= row["end_time"]:
            start_dt = datetime.strptime(row["start_time"], "%H:%M")
            curr_dt = datetime.strptime(current_time, "%H:%M")
            diff_minutes = (curr_dt - start_dt).total_seconds() / 60.0
            status = "LATE" if diff_minutes > 15 else "PRESENT"
            return row["subject_code"], row["subject"], status

    return None, None, None


def get_active_schedule():
    """Returns (subject_code, subject, attendance_status) for the current day and time."""
    return get_schedule_at_datetime(datetime.now())


def sync_daily_csv_both_ends(conn, date_str, subject_code="", subject_name=""):
    """Writes daily attendance CSV in attendance_logs/<Date>/<Subject>/ and queues SD sync."""
    os.makedirs("attendance_logs", exist_ok=True)
    date_folder = sanitize_db_slug(date_str, "Unknown_Date")

    if subject_name:
        subj_pairs = [(subject_code, subject_name)]
    else:
        rows_s = conn.execute(
            "SELECT DISTINCT subject_code, subject FROM attendance_logs WHERE date_str = ?",
            (date_str,),
        ).fetchall()
        subj_pairs = [(r["subject_code"], r["subject"]) for r in rows_s]

    generated_rel_paths = []

    for s_code, s_name in subj_pairs:
        if not s_code and s_name:
            sc_row = conn.execute(
                "SELECT subject_code FROM schedules WHERE LOWER(subject) = LOWER(?) AND subject_code != '' LIMIT 1",
                (s_name,),
            ).fetchone()
            if sc_row:
                s_code = sc_row["subject_code"]

        subj_label = f"{s_code}_{s_name}" if s_code and s_name else (s_code or s_name or "General")
        subj_folder = sanitize_db_slug(subj_label, "General")
        local_dir = os.path.join("attendance_logs", date_folder, subj_folder)
        os.makedirs(local_dir, exist_ok=True)

        csv_filename = f"{date_folder}_{subj_folder}_Attendance.csv"
        local_csv_path = os.path.join(local_dir, csv_filename)
        local_rel_path = f"attendance_logs/{date_folder}/{subj_folder}/{csv_filename}"
        sd_csv_path = f"/attendance_logs/{date_folder}/{subj_folder}/{csv_filename}"

        rows = conn.execute("""
            SELECT student_id, full_name, subject_code, subject, status, date_str, time_str
            FROM attendance_logs
            WHERE date_str = ? AND LOWER(subject) = LOWER(?)
            ORDER BY id ASC
        """, (date_str, s_name)).fetchall()

        with open(local_csv_path, mode="w", newline="", encoding="utf-8-sig") as f:
            writer = csv.writer(f, quoting=csv.QUOTE_MINIMAL)
            writer.writerow(["Student ID", "Full Name", "Subject Code", "Subject Name", "Status", "Date", "Time"])
            for r in rows:
                writer.writerow([
                    f" {r['student_id']} ",
                    f" {r['full_name']} ",
                    f" {r['subject_code']} ",
                    f" {r['subject']} ",
                    f" {r['status']} ",
                    f" {r['date_str']} ",
                    f" {r['time_str']} ",
                ])

        queue_sd_sync(conn, "DOWNLOAD_FILE", sd_csv_path, local_rel_path=local_rel_path)
        generated_rel_paths.append(local_rel_path)

    return generated_rel_paths


def rebuild_all_daily_csvs(conn, only_missing=False):
    """Rebuilds local daily CSVs from SQLite (or only missing ones) so SD reconciliation has complete files."""
    pairs = conn.execute("SELECT DISTINCT date_str, subject_code, subject FROM attendance_logs").fetchall()
    all_paths = []
    for p in pairs:
        if only_missing:
            date_folder = sanitize_db_slug(p["date_str"], "Unknown_Date")
            s_code = p["subject_code"] or ""
            s_name = p["subject"] or ""
            subj_label = f"{s_code}_{s_name}" if s_code and s_name else (s_code or s_name or "General")
            subj_folder = sanitize_db_slug(subj_label, "General")
            csv_filename = f"{date_folder}_{subj_folder}_Attendance.csv"
            local_rel_path = f"attendance_logs/{date_folder}/{subj_folder}/{csv_filename}"
            if os.path.exists(local_rel_path):
                all_paths.append(local_rel_path)
                continue
        all_paths.extend(sync_daily_csv_both_ends(conn, p["date_str"], p["subject_code"], p["subject"]))
    return all_paths


def auto_mark_ended_classes(force=False):
    """Marks enrolled students ABSENT for ended scheduled classes today and across recent past days."""
    global _last_auto_mark_ts
    now_mono = time.monotonic()
    if not force and (now_mono - _last_auto_mark_ts) < AUTO_MARK_THROTTLE_SEC:
        return

    with _auto_mark_lock:
        now_mono = time.monotonic()
        if not force and (now_mono - _last_auto_mark_ts) < AUTO_MARK_THROTTLE_SEC:
            return
        _last_auto_mark_ts = now_mono
        _run_auto_mark_ended_classes()


def _run_auto_mark_ended_classes():
    now = datetime.now()
    today_str = now.strftime("%Y-%m-%d")
    current_time = now.strftime("%H:%M")

    conn = get_db()
    all_schedules = conn.execute("SELECT * FROM schedules").fetchall()
    enrolled_rows = conn.execute("""
        SELECT ss.student_id, s.full_name, ss.subject
        FROM student_subjects ss
        JOIN students s ON s.student_id = ss.student_id
    """).fetchall()

    if not all_schedules or not enrolled_rows:
        conn.close()
        return

    # Map lowercase subject -> list of enrolled (student_id, full_name)
    enrolled_by_subject = {}
    for er in enrolled_rows:
        key = er["subject"].strip().lower()
        enrolled_by_subject.setdefault(key, []).append((er["student_id"], er["full_name"]))

    updated_pairs = set()

    earliest_date = (now - timedelta(days=14)).strftime("%Y-%m-%d")
    existing_rows = conn.execute(
        "SELECT student_id, LOWER(subject) AS subj_lower, date_str FROM attendance_logs WHERE date_str >= ?",
        (earliest_date,),
    ).fetchall()
    existing_set = {(r["student_id"], r["subj_lower"], r["date_str"]) for r in existing_rows}

    # Check today + up to 14 prior days in case server was offline when classes ended
    for offset in range(0, 15):
        check_dt = now - timedelta(days=offset)
        date_str = check_dt.strftime("%Y-%m-%d")
        day_name = check_dt.strftime("%A")

        for sched in all_schedules:
            if sched["day_of_week"] != day_name:
                continue
            if date_str == today_str and current_time <= sched["end_time"]:
                continue

            subj_key = sched["subject"].strip().lower()
            stu_list = enrolled_by_subject.get(subj_key, [])
            if not stu_list:
                continue

            end_12h = datetime.strptime(sched["end_time"], "%H:%M").strftime("%I:%M:%S %p")

            for stu_id, stu_name in stu_list:
                if (stu_id, subj_key, date_str) not in existing_set:
                    existing_set.add((stu_id, subj_key, date_str))
                    conn.execute("""
                        INSERT INTO attendance_logs (student_id, full_name, subject_code, subject, status, date_str, time_str, proof_image)
                        VALUES (?, ?, ?, ?, 'ABSENT', ?, ?, '')
                    """, (stu_id, stu_name, sched["subject_code"] or "", sched["subject"], date_str, end_12h))
                    updated_pairs.add((date_str, sched["subject_code"] or "", sched["subject"]))

    for d_str, s_code, s_name in updated_pairs:
        sync_daily_csv_both_ends(conn, d_str, subject_code=s_code, subject_name=s_name)

    conn.commit()
    conn.close()