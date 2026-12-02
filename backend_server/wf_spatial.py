"""WasteFlow 3 HC-SR04: domain logic, per-zone telemetry and review.

A single tall object is a *reason to verify*, not proof of a fake reading.
This is a simulation heuristic: it cannot establish bin volume in real life.
No authentication code lives here; /api/spatial/review is protected in app.py.
"""
from __future__ import annotations
import math
import sqlite3
import time
from typing import Optional, Sequence

EMPTY_CM = 100.0
FULL_CM = 20.0
FULL_PERCENT = 80.0
SPREAD_WARNING_PERCENT = 40.0
SPREAD_REVIEW_PERCENT = 45.0
DECISION_RESET_DISTANCE_CM = 15.0


def fill_for_distance(d: float) -> float:
    return round(min(100.0, max(0.0, (EMPTY_CM - d) * 100.0 / (EMPTY_CM - FULL_CM))), 1)


def summarize(distances: Sequence[float]) -> dict:
    if len(distances) != 3:
        raise ValueError("Need exactly three ultrasonic distances [left,center,right]")
    values = []
    for d in distances:
        if isinstance(d, bool) or not isinstance(d, (int, float)) or not math.isfinite(float(d)):
            raise ValueError("Ultrasonic distances must be finite numbers")
        if d != -1 and not 2 <= d <= 400:
            raise ValueError("Invalid zone distance: only -1 (error) or 2..400 cm allowed")
        values.append(float(d))
    valid = [v for v in values if v != -1]
    n = len(valid)
    if n < 2:
        return {"distance_cm": -1.0, "fill_percent": -1.0, "valid_count": n,
                "spread_percent": None, "high_count": 0,
                "assessment": "SENSOR_ERROR", "review_required": False,
                "warning": "Insufficient valid ultrasonic zones"}
    v = sorted(valid)
    representative = v[1] if n == 3 else (v[0] + v[1]) / 2.0
    # C++ transmits deci-centimeters, and the legacy telemetry validator checks
    # fill% derived from the transmitted rounded distance.
    representative = round(representative * 10.0) / 10.0
    fills = [fill_for_distance(d) for d in valid]
    high_count = sum(x >= FULL_PERCENT for x in fills)
    spread = round(max(fills) - min(fills), 1)
    if high_count >= 2:
        assessment = "FULL_UNEVEN" if spread >= SPREAD_WARNING_PERCENT else (
            "FULL_DEGRADED" if n == 2 else "FULL")
        review_required = False
    elif high_count == 1:
        assessment, review_required = "REVIEW_REQUIRED", True
    elif spread >= SPREAD_REVIEW_PERCENT and max(fills) >= 60:
        assessment, review_required = "REVIEW_REQUIRED", True
    else:
        assessment, review_required = ("DEGRADED" if n == 2 else "NORMAL"), False
    warning = {
        "FULL_UNEVEN": "Two or more zones are full, but distribution is uneven",
        "FULL_DEGRADED": "One sensor failed; two zones suggest full",
        "REVIEW_REQUIRED": "Measurements disagree; physical check is required",
        "DEGRADED": "One ultrasonic sensor is unavailable",
    }.get(assessment)
    return {"distance_cm": representative, "fill_percent": fill_for_distance(representative),
            "valid_count": n, "spread_percent": spread, "high_count": high_count,
            "assessment": assessment, "review_required": review_required,
            "warning": warning}


def validate_telemetry(distances: Optional[Sequence[float]], distance_cm: float,
                       fill_percent: float, sensor_status: str) -> None:
    if distances is None:  # Backward-compatible queued telemetry from old firmware.
        return
    result = summarize(distances)
    should_error = result["assessment"] == "SENSOR_ERROR"
    if (sensor_status == "SENSOR_ERROR") != should_error:
        raise ValueError("sensor_status inconsistent with 3 ultrasonic zones")
    if should_error:
        if distance_cm != -1.0 or fill_percent != -1.0:
            raise ValueError("SENSOR_ERROR requires distance_cm=fill_percent=-1")
    elif abs(distance_cm-result["distance_cm"]) > 0.15 or abs(fill_percent-result["fill_percent"]) > 0.25:
        raise ValueError("Aggregate distance/fill does not match ultrasonic zone median")


def migrate(db_path: str) -> None:
    # CREATE-only, additive: does not alter existing bins, telemetry, trips or users.
    with sqlite3.connect(db_path, timeout=10) as conn:
        conn.executescript('''
        CREATE TABLE IF NOT EXISTS wf_spatial_samples (
          message_id TEXT PRIMARY KEY,
          bin_id TEXT NOT NULL,
          left_cm REAL NOT NULL, center_cm REAL NOT NULL, right_cm REAL NOT NULL,
          valid_count INTEGER NOT NULL,
          spread_percent REAL,
          assessment TEXT NOT NULL,
          received_at REAL NOT NULL,
          FOREIGN KEY(message_id) REFERENCES telemetry_logs(message_id)
        );
        CREATE INDEX IF NOT EXISTS idx_wf_spatial_samples_bin_time
          ON wf_spatial_samples(bin_id, received_at DESC);
        CREATE TABLE IF NOT EXISTS wf_spatial_state (
          bin_id TEXT PRIMARY KEY,
          left_cm REAL NOT NULL, center_cm REAL NOT NULL, right_cm REAL NOT NULL,
          valid_count INTEGER NOT NULL,
          spread_percent REAL,
          assessment TEXT NOT NULL,
          review_required INTEGER NOT NULL,
          review_decision TEXT,
          review_reason TEXT,
          reviewed_by TEXT,
          reviewed_at REAL,
          last_updated REAL NOT NULL,
          FOREIGN KEY(bin_id) REFERENCES bins(bin_id)
        );
        ''')


def record(c: sqlite3.Cursor, bin_id: str, message_id: str,
           distances: Optional[Sequence[float]], received_at: float) -> None:
    if distances is None:
        # Older firmware or an old NVS backlog: retain spatial state for the
        # next modern message, but never fabricate three independent readings.
        return
    result = summarize(distances)
    c.execute('''INSERT INTO wf_spatial_samples
        (message_id,bin_id,left_cm,center_cm,right_cm,valid_count,spread_percent,assessment,received_at)
        VALUES (?,?,?,?,?,?,?,?,?)''',
        (message_id, bin_id, *distances, result['valid_count'],
         result['spread_percent'], result['assessment'], received_at))
    previous = c.execute('''SELECT left_cm,center_cm,right_cm,assessment,review_decision,
                                 review_reason,reviewed_by,reviewed_at
                           FROM wf_spatial_state WHERE bin_id=?''', (bin_id,)).fetchone()
    # Reset prior human approval if evidence has materially changed or review
    # is no longer necessary. Tiny jitter must not constantly reset approval.
    keep_review = bool(previous and result['review_required'] and previous[3] == 'REVIEW_REQUIRED'
                       and all((a == -1 and b == -1) or
                               (a != -1 and b != -1 and abs(a-b) < DECISION_RESET_DISTANCE_CM)
                               for a,b in zip(previous[:3], distances)))
    decision, reason, by, at = previous[4:8] if keep_review else (None, None, None, None)
    c.execute('''INSERT INTO wf_spatial_state
       (bin_id,left_cm,center_cm,right_cm,valid_count,spread_percent,assessment,review_required,
        review_decision,review_reason,reviewed_by,reviewed_at,last_updated)
       VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?)
       ON CONFLICT(bin_id) DO UPDATE SET
          left_cm=excluded.left_cm,center_cm=excluded.center_cm,right_cm=excluded.right_cm,
          valid_count=excluded.valid_count,spread_percent=excluded.spread_percent,
          assessment=excluded.assessment,review_required=excluded.review_required,
          review_decision=excluded.review_decision,review_reason=excluded.review_reason,
          reviewed_by=excluded.reviewed_by,reviewed_at=excluded.reviewed_at,
          last_updated=excluded.last_updated''',
       (bin_id,*distances,result['valid_count'],result['spread_percent'],result['assessment'],
        int(result['review_required']),decision,reason,by,at,received_at))


def confidence_label(valid_count: int, assessment: str) -> str:
    # A qualitative warning, NOT a calibrated statistical accuracy percentage.
    if valid_count < 2: return 'INVALID'
    if assessment == 'REVIEW_REQUIRED': return 'LOW'
    if valid_count == 2: return 'DEGRADED'
    if assessment == 'FULL_UNEVEN': return 'MEDIUM'
    return 'HIGH'


def list_states(c: sqlite3.Cursor) -> dict:
    rows = c.execute('''SELECT bin_id,left_cm,center_cm,right_cm,valid_count,spread_percent,
        assessment,review_required,review_decision,review_reason,reviewed_by,reviewed_at
        FROM wf_spatial_state''').fetchall()
    result = {}
    for r in rows:
        result[r[0]] = {"distances_cm": [r[1],r[2],r[3]], "valid_count": r[4],
                        "spread_percent": r[5], "assessment": r[6],
                        "confidence": confidence_label(r[4], r[6]),
                        "review_required": bool(r[7]), "review_decision": r[8],
                        "review_reason": r[9], "reviewed_by": r[10], "reviewed_at": r[11]}
    return result


def review(db_path: str, bin_id: str, decision: str, reason: str,
           username: str) -> dict:
    if decision not in ('APPROVE_COLLECTION', 'MONITOR') or not 3 <= len(reason.strip()) <= 200:
        raise ValueError("Invalid spatial review decision/reason")
    with sqlite3.connect(db_path, timeout=10) as conn:
        conn.execute('BEGIN IMMEDIATE')
        c=conn.cursor()
        row=c.execute('SELECT assessment,review_required FROM wf_spatial_state WHERE bin_id=?',
                      (bin_id,)).fetchone()
        if not row or not row[1] or row[0] != 'REVIEW_REQUIRED':
            return {"status": "no_pending_review", "bin_id": bin_id}
        now=time.time()
        c.execute('''UPDATE wf_spatial_state SET review_decision=?,review_reason=?,
                     reviewed_by=?,reviewed_at=? WHERE bin_id=?''',
                  (decision,reason.strip(),username,now,bin_id))
        c.execute('''INSERT INTO alert_events(bin_id,event_type,description,created_at)
                     VALUES (?,?,?,?)''',
                  (bin_id,'SPATIAL_APPROVED' if decision=='APPROVE_COLLECTION' else 'SPATIAL_MONITOR',
                   f'{username}: {reason.strip()}',now))
        return {"status": "approved" if decision=='APPROVE_COLLECTION' else 'monitoring',
                "bin_id":bin_id}


def history(db_path: str, bin_id: str, limit: int = 30) -> list:
    with sqlite3.connect(db_path) as conn:
        rows=conn.execute('''SELECT message_id,left_cm,center_cm,right_cm,valid_count,
                              spread_percent,assessment,received_at
                              FROM wf_spatial_samples WHERE bin_id=?
                              ORDER BY received_at DESC LIMIT ?''', (bin_id,limit)).fetchall()
    return [{"message_id":r[0],"distances_cm":[r[1],r[2],r[3]],
             "valid_count":r[4],"spread_percent":r[5],"assessment":r[6],"received_at":r[7]}
            for r in rows]
