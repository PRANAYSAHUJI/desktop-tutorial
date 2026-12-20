"""RTO backend: receives violation records, verifies them, issues fines, handles appeals."""
import sqlite3
from datetime import datetime, timedelta, timezone
from flask import Flask, request, jsonify

app = Flask(__name__)
DB = "rto.db"

# Illustrative fine amounts in INR - replace with the official Motor Vehicles Act schedule.
FINES = {"OVERSPEED": 1000, "NO_SEATBELT": 1000, "NO_HELMET": 1000,
         "ALCOHOL": 10000, "TAMPER": 5000}

def db():
    con = sqlite3.connect(DB)
    con.row_factory = sqlite3.Row
    return con

def init():
    with db() as con:
        con.execute("""CREATE TABLE IF NOT EXISTS violations(
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            vehicle_reg TEXT, violation TEXT, lat REAL, lon REAL, speed_kmph REAL,
            occurred_at TEXT, status TEXT DEFAULT 'PENDING_REVIEW',
            fine_inr INTEGER, appeal_note TEXT)""")

@app.post("/api/violations")
def receive():
    d = request.get_json(force=True)
    for k in ("vehicle_reg", "violation"):
        if k not in d:
            return jsonify(error=f"missing {k}"), 400
    if d["violation"] not in FINES:
        return jsonify(error="unknown violation"), 400
    when = datetime.now(timezone.utc) - timedelta(milliseconds=float(d.get("age_ms", 0)))
    with db() as con:
        cur = con.execute(
            "INSERT INTO violations(vehicle_reg,violation,lat,lon,speed_kmph,occurred_at,fine_inr)"
            " VALUES(?,?,?,?,?,?,?)",
            (d["vehicle_reg"], d["violation"], d.get("lat"), d.get("lon"),
             d.get("speed_kmph"), when.isoformat(), FINES[d["violation"]]))
    return jsonify(id=cur.lastrowid, status="PENDING_REVIEW"), 201

@app.get("/api/violations")
def list_violations():
    status = request.args.get("status")
    q, args = "SELECT * FROM violations", ()
    if status:
        q, args = q + " WHERE status=?", (status,)
    with db() as con:
        return jsonify([dict(r) for r in con.execute(q + " ORDER BY id DESC", args)])

@app.post("/api/violations/<int:vid>/verify")
def verify(vid):
    """RTO officer confirms the evidence -> fine is issued to the registered owner."""
    approve = request.get_json(force=True).get("approve", True)
    status = "FINE_ISSUED" if approve else "REJECTED"
    with db() as con:
        con.execute("UPDATE violations SET status=? WHERE id=?", (status, vid))
    # Production: send SMS/app notification to the owner here.
    return jsonify(id=vid, status=status)

@app.post("/api/violations/<int:vid>/appeal")
def appeal(vid):
    note = request.get_json(force=True).get("note", "")
    with db() as con:
        con.execute("UPDATE violations SET status='APPEALED', appeal_note=? WHERE id=?", (note, vid))
    return jsonify(id=vid, status="APPEALED")

@app.post("/api/violations/<int:vid>/pay")
def pay(vid):
    with db() as con:
        con.execute("UPDATE violations SET status='PAID' WHERE id=? AND status='FINE_ISSUED'", (vid,))
    return jsonify(id=vid, status="PAID")

if __name__ == "__main__":
    init()
    app.run(host="0.0.0.0", port=5000)
