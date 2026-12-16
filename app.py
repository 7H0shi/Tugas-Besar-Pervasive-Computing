"""
Smart Bookshelf - Server Pendamping Python (Flask)

Instal  : pip install flask requests
Jalankan:
  python app.py --sim                  # mode simulasi, tanpa ESP32
  python app.py --esp 10.231.57.58     # ambil data asli dari ESP32 (IP ada di Serial Monitor)

Buka http://localhost:5000
Mode simulasi: panel kontrol di http://localhost:5000/sim
"""
import argparse
import csv
import hmac
import io
import json
import math
import os
import random
import sqlite3
import threading
import time
from collections import deque
from datetime import datetime, timezone

import requests
from flask import Flask, Response, jsonify, request

BASE = os.path.dirname(os.path.abspath(__file__))
DB_PATH = os.path.join(BASE, "riwayat.db")
app = Flask(__name__)
app.config["MAX_CONTENT_LENGTH"] = 4 * 1024  # Batas ukuran body 4 KB agar aman dari payload raksasa

# Baca API Key dari environment variable (jangan ditulis permanen di kode sumber)
API_KEY = os.environ.get("SMART_BOOKSHELF_API_KEY", "").strip()
RATE_LOCK = threading.Lock()
RATE_HITS = {}  # ip -> deque timestamps untuk membatasi spam ke /api/ingest
RATE_LIMIT_MAX = 30
RATE_LIMIT_WINDOW = 60.0

# ====== BATAS (selaras dengan esp32_sensor_v2.ino dan dashboard.html) ======
T_LIM = 24.0
H_BAWAH, H_ATAS, H_BAHAYA = 30.0, 55.0, 60.0   # kelembapan (%)
L50, L300 = 52.2, 76.0                          # cahaya (%) skala logaritmik (~50 lux dan ~300 lux)
ADC_GELAP = 3850

MODE = "sim"        # "sim" atau "esp"
ESP_IP = "10.231.57.58"
START = time.time()

SIM = {
    "auto": True,
    "temp": 22.5,
    "hum": 48.0,
    "ldr": 25.0,
    "dht_error": False,
    "putus": False,
    "muted": False,
    "seq": 0,
}

# Cache & state poller untuk mode --esp (mencegah ESP32 overload saat banyak tab dibuka)
ESP_LOCK = threading.Lock()
ESP_CACHE = {"data": None, "error": "Menunggu pembacaan pertama dari ESP32...", "updated": 0.0}
POLLER_STARTED = False
LAST_LOG_TIME = 0.0
LAST_LOG_STATE = None
BUF_RECOVERED_TOTAL = 0
DB_LOCK = threading.Lock()


def utc_iso(ts=None):
    if ts is None:
        ts = time.time()
    return datetime.fromtimestamp(ts, tz=timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def lokal_iso(ts=None):
    if ts is None:
        ts = time.time()
    return datetime.fromtimestamp(ts).strftime("%Y-%m-%d %H:%M:%S")


def get_conn():
    conn = sqlite3.connect(DB_PATH, timeout=5)
    conn.row_factory = sqlite3.Row
    return conn


def init_db():
    with DB_LOCK:
        conn = get_conn()
        try:
            conn.execute(
                """
                CREATE TABLE IF NOT EXISTS sensor_log (
                    id INTEGER PRIMARY KEY AUTOINCREMENT,
                    device_id TEXT NOT NULL,
                    seq INTEGER,
                    ts_utc TEXT NOT NULL,
                    ts_epoch REAL NOT NULL,
                    temp REAL,
                    hum REAL,
                    ldr REAL,
                    ldr_adc INTEGER,
                    lv_h INTEGER NOT NULL,
                    lv_l INTEGER NOT NULL,
                    dht_error INTEGER NOT NULL,
                    led_merah INTEGER NOT NULL,
                    led_kuning INTEGER NOT NULL,
                    buzzer INTEGER NOT NULL,
                    sumber TEXT NOT NULL
                )
                """
            )
            conn.execute(
                "CREATE INDEX IF NOT EXISTS idx_sensor_ts ON sensor_log(ts_epoch)"
            )
            conn.execute(
                "CREATE INDEX IF NOT EXISTS idx_sensor_dev_seq ON sensor_log(device_id, seq, ts_epoch)"
            )
            conn.execute(
                """
                CREATE TABLE IF NOT EXISTS rejected_log (
                    id INTEGER PRIMARY KEY AUTOINCREMENT,
                    ts_utc TEXT NOT NULL,
                    device_id TEXT,
                    alasan TEXT NOT NULL,
                    payload TEXT NOT NULL
                )
                """
            )
            conn.execute(
                """
                CREATE TABLE IF NOT EXISTS comm_log (
                    id INTEGER PRIMARY KEY AUTOINCREMENT,
                    ts_utc TEXT NOT NULL,
                    ts_lokal TEXT NOT NULL,
                    device_id TEXT,
                    arah TEXT NOT NULL,
                    aksi TEXT NOT NULL,
                    seq_info TEXT,
                    http_status INTEGER,
                    status TEXT NOT NULL,
                    latency_ms INTEGER,
                    ringkasan TEXT NOT NULL
                )
                """
            )
            conn.execute(
                "CREATE INDEX IF NOT EXISTS idx_comm_id ON comm_log(id)"
            )
            conn.commit()
        finally:
            conn.close()


def clamp(v, a, b):
    return max(a, min(b, v))


def level_lembap(h):
    if h < H_BAWAH or h > H_BAHAYA:
        return 2
    if h > H_ATAS:
        return 1
    return 0


def level_cahaya(p):
    if p > L300:
        return 2
    if p > L50:
        return 1
    return 0


def tambah_aktuator(d):
    """Hitung status LED dan buzzer selaras dengan aturan firmware terbaru."""
    dht_error = d.get("temp") is None or d.get("hum") is None
    lv_h = 0 if dht_error else level_lembap(d["hum"])
    lv_l = level_cahaya(d.get("ldr") or 0.0)
    muted = bool(d.get("buzzer_muted", False))
    d["lv_h"], d["lv_l"] = lv_h, lv_l
    d["dht_error"] = dht_error
    d["led_merah"] = dht_error or lv_h > 0
    d["led_kuning"] = lv_l > 0
    d["buzzer"] = (lv_h == 2 or lv_l == 2) and not muted
    return d


def is_num(v):
    return isinstance(v, (int, float)) and not isinstance(v, bool) and math.isfinite(float(v))


def validasi_paket(d):
    """Validasi paket sensor; kembalikan (ok, status_code, pesan_error, data_bersih)."""
    if not isinstance(d, dict):
        return False, 400, "Payload harus berupa objek JSON", None

    dev_id = str(d.get("device_id") or "rak-01").strip()[:40]
    if not dev_id:
        dev_id = "rak-01"

    temp = d.get("temp")
    hum = d.get("hum")
    ldr = d.get("ldr")
    ldr_adc = d.get("ldr_adc")
    seq = d.get("seq")

    if temp is not None:
        if not is_num(temp) or not (-40.0 <= float(temp) <= 80.0):
            return False, 400, f"Nilai suhu tidak wajar ({temp}); rentang valid -40..80 C", None
        temp = round(float(temp), 1)

    if hum is not None:
        if not is_num(hum) or not (0.0 <= float(hum) <= 100.0):
            return False, 400, f"Nilai kelembapan tidak wajar ({hum}); rentang valid 0..100 %", None
        hum = round(float(hum), 1)

    if ldr is not None:
        if not is_num(ldr) or not (0.0 <= float(ldr) <= 100.0):
            return False, 400, f"Nilai cahaya tidak wajar ({ldr}); rentang valid 0..100 %", None
        ldr = round(float(ldr), 1)

    if ldr_adc is not None:
        if not is_num(ldr_adc) or not (0 <= int(ldr_adc) <= 4095):
            return False, 400, f"Nilai ADC tidak wajar ({ldr_adc}); rentang valid 0..4095", None
        ldr_adc = int(ldr_adc)

    if temp is None and hum is None and ldr is None:
        return False, 400, "Semua nilai sensor kosong", None

    seq_val = None
    if seq is not None:
        if not is_num(seq) or int(seq) < 0:
            return False, 400, "Nomor urut seq tidak valid", None
        seq_val = int(seq)

    now_epoch = time.time()
    if seq_val is not None and seq_val > 0:
        with DB_LOCK:
            conn = get_conn()
            try:
                dup = conn.execute(
                    "SELECT id FROM sensor_log WHERE device_id = ? AND seq = ? AND ts_epoch >= ? LIMIT 1",
                    (dev_id, seq_val, now_epoch - 600),
                ).fetchone()
            finally:
                conn.close()
        if dup is not None:
            return False, 409, f"Paket duplikat untuk {dev_id} seq={seq_val}", None

    bersih = {
        "device_id": dev_id,
        "seq": seq_val,
        "temp": temp,
        "hum": hum,
        "ldr": ldr,
        "ldr_adc": ldr_adc,
        "buzzer_muted": bool(d.get("buzzer_muted", False)),
    }
    tambah_aktuator(bersih)
    return True, 201, "OK", bersih


def catat_sensor(d, sumber="esp_live", ts_epoch=None):
    if ts_epoch is None:
        ts_epoch = time.time()
    with DB_LOCK:
        conn = get_conn()
        try:
            conn.execute(
                """
                INSERT INTO sensor_log (
                    device_id, seq, ts_utc, ts_epoch, temp, hum, ldr, ldr_adc,
                    lv_h, lv_l, dht_error, led_merah, led_kuning, buzzer, sumber
                ) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
                """,
                (
                    d.get("device_id", "rak-01"),
                    d.get("seq"),
                    utc_iso(ts_epoch),
                    ts_epoch,
                    d.get("temp"),
                    d.get("hum"),
                    d.get("ldr"),
                    d.get("ldr_adc"),
                    int(d.get("lv_h", 0)),
                    int(d.get("lv_l", 0)),
                    int(bool(d.get("dht_error", False))),
                    int(bool(d.get("led_merah", False))),
                    int(bool(d.get("led_kuning", False))),
                    int(bool(d.get("buzzer", False))),
                    sumber,
                ),
            )
            conn.commit()
        finally:
            conn.close()


def catat_ditolak(device_id, alasan, raw_payload):
    with DB_LOCK:
        conn = get_conn()
        try:
            conn.execute(
                "INSERT INTO rejected_log (ts_utc, device_id, alasan, payload) VALUES (?, ?, ?, ?)",
                (utc_iso(), device_id, alasan, json.dumps(raw_payload, ensure_ascii=False)[:500]),
            )
            conn.commit()
        finally:
            conn.close()


def catat_comm(device_id, arah, aksi, seq_info, http_status, status, latency_ms, ringkasan):
    """Catat log percakapan & handshake antarperangkat ke tabel comm_log."""
    now = time.time()
    with DB_LOCK:
        conn = get_conn()
        try:
            conn.execute(
                """
                INSERT INTO comm_log (
                    ts_utc, ts_lokal, device_id, arah, aksi, seq_info,
                    http_status, status, latency_ms, ringkasan
                ) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
                """,
                (
                    utc_iso(now),
                    lokal_iso(now),
                    device_id,
                    arah,
                    aksi,
                    str(seq_info) if seq_info is not None else "",
                    int(http_status) if http_status is not None else None,
                    status,
                    int(latency_ms) if latency_ms is not None else None,
                    str(ringkasan)[:300],
                ),
            )
            conn.commit()
        finally:
            conn.close()


def baca_file(nama):
    with open(os.path.join(BASE, nama), encoding="utf-8") as f:
        return f.read()


def no_store(resp):
    resp.headers["Cache-Control"] = "no-store"
    return resp


def api_headers():
    return {"X-API-Key": API_KEY} if API_KEY else {}


def cek_api_key_masuk():
    if not API_KEY:
        return True
    key = request.headers.get("X-API-Key", "")
    return hmac.compare_digest(key, API_KEY)


def kena_rate_limit(ip):
    now = time.time()
    with RATE_LOCK:
        q = RATE_HITS.setdefault(ip or "unknown", deque())
        while q and (now - q[0]) > RATE_LIMIT_WINDOW:
            q.popleft()
        if len(q) >= RATE_LIMIT_MAX:
            return True
        q.append(now)
        return False


@app.errorhandler(413)
def payload_terlalu_besar(_err):
    catat_comm(None, "NODE -> APP", "INGEST", "", 413, "PAYLOAD_TOO_LARGE", 0, "Payload melebihi batas 4 KB")
    return no_store(jsonify(error="Ukuran payload melebihi batas 4 KB")), 413


# ---------------- Poller Latar Belakang (--esp) & 2-Step ACK Handshake ----------------
def pulihkan_buffer(session, base_url):
    global BUF_RECOVERED_TOTAL
    t0 = time.time()
    try:
        # Langkah 1: ambil isi buffer TANPA menghapus di ESP32
        r = session.get(f"{base_url}/buffer", timeout=2.5)
        lat_ms = int((time.time() - t0) * 1000)
        r.raise_for_status()
        body = r.json()
    except Exception as e:
        lat_ms = int((time.time() - t0) * 1000)
        catat_comm(None, "ESP -> APP", "BUFFER_FETCH", "", 503, "ERROR", lat_ms, f"Gagal ambil /buffer: {e}")
        return 0

    items = body.get("items") or []
    dev_id = body.get("device_id") or "rak-01"
    baru = 0
    duplikat = 0
    ditolak = 0
    seqs = []
    now = time.time()
    n = len(items)
    for idx, item in enumerate(items):
        if not isinstance(item, dict):
            ditolak += 1
            continue
        item.setdefault("device_id", dev_id)
        if item.get("seq") is not None:
            try:
                seqs.append(int(item["seq"]))
            except (TypeError, ValueError):
                pass
        ok, code, _, bersih = validasi_paket(item)
        if ok:
            # Beri estimasi mundur 10 detik per sampel bila belum punya timestamp
            ts_est = now - max(0, (n - 1 - idx)) * 10
            catat_sensor(bersih, sumber="buffer_offline", ts_epoch=ts_est)
            baru += 1
        elif code == 409:
            duplikat += 1
        else:
            ditolak += 1

    max_seq = int(body.get("last_seq") or (max(seqs) if seqs else 0))
    seq_info = f"{min(seqs)}..{max(seqs)}" if seqs else str(max_seq)
    catat_comm(
        dev_id, "ESP -> APP", "BUFFER_FETCH", seq_info, r.status_code, "OK", lat_ms,
        f"Terima {n} sampel (baru={baru}, duplikat={duplikat}, ditolak={ditolak})"
    )

    # Langkah 2: setelah tersimpan aman di riwayat.db, baru kirim POST ACK + X-API-Key ke ESP32
    if max_seq > 0:
        t1 = time.time()
        try:
            ack_r = session.post(
                f"{base_url}/buffer/ack",
                params={"upto_seq": max_seq},
                headers=api_headers(),
                timeout=2.5,
            )
            ack_ms = int((time.time() - t1) * 1000)
            ack_r.raise_for_status()
            ack_body = ack_r.json()
            catat_comm(
                dev_id, "APP -> ESP", "BUFFER_ACK", f"upto={max_seq}", ack_r.status_code,
                ack_body.get("status", "ACK_OK"), ack_ms,
                f"Dihapus={ack_body.get('dihapus', 0)}, sisa={ack_body.get('sisa_buffer', 0)}"
            )
        except Exception as e:
            ack_ms = int((time.time() - t1) * 1000)
            catat_comm(dev_id, "APP -> ESP", "BUFFER_ACK", f"upto={max_seq}", 503, "ERROR", ack_ms, f"ACK gagal: {e}")

    if baru:
        BUF_RECOVERED_TOTAL += baru
    return baru


def loop_poller_esp():
    global LAST_LOG_TIME, LAST_LOG_STATE
    sess = requests.Session()
    last_hb_comm = 0.0
    last_err_comm = 0.0
    was_offline = True
    while True:
        base_url = f"http://{ESP_IP}"
        t0 = time.time()
        try:
            r = sess.get(f"{base_url}/data", timeout=2.0)
            lat_ms = int((time.time() - t0) * 1000)
            r.raise_for_status()
            d = r.json()
            if "led_merah" not in d:
                tambah_aktuator(d)
            now = time.time()
            with ESP_LOCK:
                ESP_CACHE["data"] = d
                ESP_CACHE["error"] = None
                ESP_CACHE["updated"] = now

            dev_id = d.get("device_id") or "rak-01"
            if was_offline or (now - last_hb_comm >= 60.0):
                aksi = "RECONNECT_OK" if was_offline else "HEARTBEAT"
                catat_comm(
                    dev_id, "ESP -> APP", aksi, d.get("seq"), r.status_code, "OK", lat_ms,
                    f"T={d.get('temp')}C H={d.get('hum')}% L={d.get('ldr')}% buf={d.get('buf_count', 0)}"
                )
                last_hb_comm = now
                was_offline = False

            if d.get("buf_count", 0) > 0:
                pulihkan_buffer(sess, base_url)

            state_now = (d.get("lv_h", 0), d.get("lv_l", 0), bool(d.get("dht_error", False)))
            if (now - LAST_LOG_TIME >= 10.0) or (state_now != LAST_LOG_STATE):
                d_log = dict(d)
                d_log.setdefault("device_id", dev_id)
                catat_sensor(d_log, sumber="esp_live", ts_epoch=now)
                LAST_LOG_TIME = now
                LAST_LOG_STATE = state_now
        except Exception as e:
            now = time.time()
            lat_ms = int((now - t0) * 1000)
            with ESP_LOCK:
                ESP_CACHE["error"] = f"ESP32 tidak terjangkau: {e}"
            if (not was_offline) or (now - last_err_comm >= 30.0):
                catat_comm(None, "APP -> ESP", "POLL_DATA", "", 503, "OFFLINE", lat_ms, f"ESP32 tidak terjangkau: {e}")
                last_err_comm = now
            was_offline = True
        time.sleep(2.0)


def start_poller():
    global POLLER_STARTED
    if POLLER_STARTED:
        return
    POLLER_STARTED = True
    t = threading.Thread(target=loop_poller_esp, daemon=True)
    t.start()


# ---------------- Halaman ----------------
@app.get("/")
def index():
    return Response(baca_file("dashboard.html"), mimetype="text/html")


@app.get("/fyi")
def fyi():
    return Response(baca_file("fyi.html"), mimetype="text/html")


# ---------------- Data & Kontrol ----------------
def data_esp():
    start_poller()
    with ESP_LOCK:
        d = ESP_CACHE["data"]
        err = ESP_CACHE["error"]
        updated = ESP_CACHE["updated"]
    if d is None or (time.time() - updated > 6.0 and err):
        return no_store(jsonify(error=err or "ESP32 tidak terjangkau")), 503
    return no_store(jsonify(d))


def langkah_auto():
    SIM["temp"] = clamp(SIM["temp"] + random.uniform(-0.15, 0.15), 18, 34)
    SIM["hum"] = clamp(SIM["hum"] + random.uniform(-0.8, 0.8), 20, 85)
    SIM["ldr"] = clamp(SIM["ldr"] + random.uniform(-1.0, 1.0), 0, 90)


def data_sim():
    if SIM["putus"]:
        return no_store(jsonify(error="simulasi: koneksi putus")), 503
    if SIM["auto"]:
        langkah_auto()
    SIM["seq"] += 1
    err = SIM["dht_error"]
    ldr = round(SIM["ldr"], 1)
    d = {
        "device_id": "rak-sim",
        "seq": SIM["seq"],
        "temp": None if err else round(SIM["temp"], 1),
        "hum": None if err else round(SIM["hum"], 1),
        "ldr": ldr,
        "ldr_adc": int(round(ADC_GELAP * (1.0 - ldr / 100.0))),
        "h_lo": H_BAWAH,
        "h_hi": H_ATAS,
        "h_bahaya": H_BAHAYA,
        "l50": L50,
        "l300": L300,
        "lcal": True,
        "uptime": int(time.time() - START),
        "rssi": -55 + random.randint(-3, 3),
        "buzzer_muted": SIM["muted"],
        "buf_count": 0,
    }
    tambah_aktuator(d)
    return no_store(jsonify(d))


@app.get("/data")
def data():
    return data_esp() if MODE == "esp" else data_sim()


@app.post("/mute")
def mute():
    if MODE == "esp":
        t0 = time.time()
        try:
            r = requests.post(
                f"http://{ESP_IP}/mute",
                params=request.args,
                headers=api_headers(),
                timeout=2.0,
            )
            lat_ms = int((time.time() - t0) * 1000)
            r.raise_for_status()
            catat_comm(None, "APP -> ESP", "MUTE", "", r.status_code, "OK", lat_ms, r.text)
            return no_store(Response(r.text, mimetype="application/json"))
        except Exception as e:
            lat_ms = int((time.time() - t0) * 1000)
            catat_comm(None, "APP -> ESP", "MUTE", "", 503, "ERROR", lat_ms, str(e))
            return no_store(jsonify(error=f"Gagal menghubungi /mute ESP32: {e}")), 503
    menit = request.args.get("menit")
    if menit is not None:
        try:
            SIM["muted"] = int(menit) > 0
        except ValueError:
            SIM["muted"] = not SIM["muted"]
    else:
        SIM["muted"] = not SIM["muted"]
    catat_comm("rak-sim", "UI -> APP", "MUTE", "", 200, "OK", 0, f"muted={SIM['muted']}")
    return no_store(jsonify(muted=SIM["muted"], sisa_detik=3600 if SIM["muted"] else 0))


@app.post("/api/ingest")
def api_ingest():
    if kena_rate_limit(request.remote_addr):
        catat_comm(None, "NODE -> APP", "INGEST", "", 429, "RATE_LIMIT", 0, f"Melebihi {RATE_LIMIT_MAX} req/menit")
        return no_store(jsonify(error="Terlalu banyak permintaan, coba lagi sebentar")), 429
    if not cek_api_key_masuk():
        catat_comm(None, "NODE -> APP", "INGEST", "", 401, "UNAUTHORIZED", 0, "Header X-API-Key kosong atau salah")
        return no_store(jsonify(error="Akses ditolak: header X-API-Key kosong atau salah")), 401
    t0 = time.time()
    body = request.get_json(silent=True)
    if body is None:
        catat_ditolak(None, "Body bukan JSON valid", str(request.data[:200]))
        catat_comm(None, "NODE -> APP", "INGEST", "", 400, "REJECTED", 0, "Body bukan JSON valid")
        return no_store(jsonify(error="Body harus berupa JSON valid")), 400
    dev_id = body.get("device_id") if isinstance(body, dict) else None
    seq_val = body.get("seq") if isinstance(body, dict) else None
    ok, code, msg, bersih = validasi_paket(body)
    lat_ms = int((time.time() - t0) * 1000)
    if not ok:
        st_lbl = "DUPLICATE" if code == 409 else "REJECTED"
        catat_ditolak(dev_id, msg, body)
        catat_comm(dev_id, "NODE -> APP", "INGEST", seq_val, code, st_lbl, lat_ms, msg)
        return no_store(jsonify(error=msg)), code
    catat_sensor(bersih, sumber="api_ingest")
    catat_comm(bersih["device_id"], "NODE -> APP", "INGEST", bersih.get("seq"), 201, "OK", lat_ms, "Data valid tersimpan")
    return no_store(jsonify(status="tersimpan", data=bersih)), 201


@app.get("/stats")
def stats():
    batas_24j = time.time() - 86400
    dev_id = request.args.get("device_id")
    with DB_LOCK:
        conn = get_conn()
        try:
            if dev_id:
                rows = conn.execute(
                    "SELECT ts_epoch, temp, hum, ldr, lv_h, lv_l FROM sensor_log "
                    "WHERE ts_epoch >= ? AND device_id = ? ORDER BY ts_epoch ASC",
                    (batas_24j, dev_id),
                ).fetchall()
            else:
                rows = conn.execute(
                    "SELECT ts_epoch, temp, hum, ldr, lv_h, lv_l FROM sensor_log "
                    "WHERE ts_epoch >= ? ORDER BY ts_epoch ASC",
                    (batas_24j,),
                ).fetchall()
            rej_cnt = conn.execute("SELECT COUNT(*) FROM rejected_log").fetchone()[0]
        finally:
            conn.close()

    detik_di_atas_batas = 0.0
    detik_bahaya = 0.0
    temps = []
    hums = []
    for i, row in enumerate(rows):
        if row["temp"] is not None:
            temps.append(row["temp"])
        if row["hum"] is not None:
            hums.append(row["hum"])
        # Hitung rentang waktu antar sampel (dibatasi 120 detik agar jeda mati panjang tidak ikut dihitung)
        if i + 1 < len(rows):
            dt = min(max(0.0, rows[i + 1]["ts_epoch"] - row["ts_epoch"]), 120.0)
        else:
            dt = 10.0
        di_atas_batas = (
            (row["lv_h"] > 0)
            or (row["lv_l"] > 0)
            or (row["temp"] is not None and row["temp"] > T_LIM)
        )
        bahaya = (row["lv_h"] == 2) or (row["lv_l"] == 2)
        if di_atas_batas:
            detik_di_atas_batas += dt
        if bahaya:
            detik_bahaya += dt

    return no_store(
        jsonify(
            total_sampel_24j=len(rows),
            jam_di_atas_batas_24j=round(detik_di_atas_batas / 3600.0, 4),
            jam_bahaya_24j=round(detik_bahaya / 3600.0, 4),
            menit_di_atas_batas_24j=round(detik_di_atas_batas / 60.0, 1),
            menit_bahaya_24j=round(detik_bahaya / 60.0, 1),
            temp_min=min(temps) if temps else None,
            temp_max=max(temps) if temps else None,
            hum_min=min(hums) if hums else None,
            hum_max=max(hums) if hums else None,
            buf_recovered_total=BUF_RECOVERED_TOTAL,
            rejected_count=rej_cnt,
        )
    )


@app.get("/riwayat")
def riwayat():
    try:
        hours = clamp(float(request.args.get("hours", 24)), 0.1, 168.0)
        limit = int(clamp(float(request.args.get("limit", 500)), 1, 5000))
    except ValueError:
        return no_store(jsonify(error="Parameter hours/limit tidak valid")), 400
    dev_id = request.args.get("device_id")
    since = time.time() - hours * 3600.0
    with DB_LOCK:
        conn = get_conn()
        try:
            if dev_id:
                rows = conn.execute(
                    "SELECT device_id, seq, ts_utc, temp, hum, ldr, ldr_adc, lv_h, lv_l, dht_error, sumber "
                    "FROM sensor_log WHERE ts_epoch >= ? AND device_id = ? ORDER BY ts_epoch DESC LIMIT ?",
                    (since, dev_id, limit),
                ).fetchall()
            else:
                rows = conn.execute(
                    "SELECT device_id, seq, ts_utc, temp, hum, ldr, ldr_adc, lv_h, lv_l, dht_error, sumber "
                    "FROM sensor_log WHERE ts_epoch >= ? ORDER BY ts_epoch DESC LIMIT ?",
                    (since, limit),
                ).fetchall()
        finally:
            conn.close()
    items = [dict(r) for r in reversed(rows)]
    return no_store(jsonify(count=len(items), items=items))


@app.get("/export.csv")
def export_csv():
    with DB_LOCK:
        conn = get_conn()
        try:
            rows = conn.execute(
                "SELECT ts_utc, device_id, seq, temp, hum, ldr, ldr_adc, lv_h, lv_l, "
                "dht_error, led_merah, led_kuning, buzzer, sumber FROM sensor_log ORDER BY id ASC"
            ).fetchall()
        finally:
            conn.close()
    buf = io.StringIO()
    writer = csv.writer(buf)
    writer.writerow(
        ["ts_utc", "device_id", "seq", "temp", "hum", "ldr", "ldr_adc",
         "lv_h", "lv_l", "dht_error", "led_merah", "led_kuning", "buzzer", "sumber"]
    )
    for r in rows:
        writer.writerow(list(r))
    resp = Response(buf.getvalue(), mimetype="text/csv; charset=utf-8")
    resp.headers["Content-Disposition"] = "attachment; filename=riwayat_smart_bookshelf.csv"
    return no_store(resp)


@app.get("/rejected")
def rejected():
    with DB_LOCK:
        conn = get_conn()
        try:
            rows = conn.execute(
                "SELECT ts_utc, device_id, alasan, payload FROM rejected_log ORDER BY id DESC LIMIT 20"
            ).fetchall()
        finally:
            conn.close()
    return no_store(jsonify(count=len(rows), items=[dict(r) for r in rows]))


@app.get("/comm_log")
def comm_log():
    with DB_LOCK:
        conn = get_conn()
        try:
            rows = conn.execute(
                "SELECT ts_lokal, ts_utc, device_id, arah, aksi, seq_info, http_status, status, latency_ms, ringkasan "
                "FROM comm_log ORDER BY id DESC LIMIT 50"
            ).fetchall()
        finally:
            conn.close()
    return no_store(jsonify(count=len(rows), items=[dict(r) for r in rows]))


@app.get("/comm_log.csv")
def comm_log_csv():
    with DB_LOCK:
        conn = get_conn()
        try:
            rows = conn.execute(
                "SELECT ts_lokal, ts_utc, device_id, arah, aksi, seq_info, http_status, status, latency_ms, ringkasan "
                "FROM comm_log ORDER BY id ASC"
            ).fetchall()
        finally:
            conn.close()
    buf = io.StringIO()
    writer = csv.writer(buf)
    writer.writerow(
        ["ts_lokal", "ts_utc", "device_id", "arah", "aksi", "seq_info", "http_status", "status", "latency_ms", "ringkasan"]
    )
    for r in rows:
        writer.writerow(list(r))
    resp = Response(buf.getvalue(), mimetype="text/csv; charset=utf-8")
    resp.headers["Content-Disposition"] = "attachment; filename=log_komunikasi_smart_bookshelf.csv"
    return no_store(resp)


# ---------------- Panel kontrol simulasi ----------------
SIM_PAGE = """<!doctype html><html lang="id"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1"><title>Kontrol simulasi</title>
<style>
body{font-family:system-ui,sans-serif;max-width:680px;margin:20px auto;padding:0 16px;line-height:1.5}
label{display:block;margin:14px 0 2px;font-weight:600}input[type=range]{width:100%}
button{padding:8px 12px;margin:4px 4px 0 0;font-size:15px;cursor:pointer}
.row{display:flex;flex-wrap:wrap}.box{border:1px solid #bbb;border-radius:8px;padding:10px 14px;margin:14px 0}
.dot{display:inline-block;width:14px;height:14px;border-radius:50%;border:2px solid #999;margin:0 6px 0 14px}
.on.r{background:#D93025;border-color:#D93025}.on.y{background:#F2C54F;border-color:#F2C54F}.on.b{background:#222;border-color:#222}
#valOut{margin:8px 0 0;font-family:monospace;font-size:13px;color:#333}
</style></head><body>
<h2>Kontrol simulasi sensor</h2>
<p><a href="/" target="_blank">Buka dashboard</a> (di tab lain, lihat perubahan langsung)</p>
<label><input type="checkbox" id="auto"> Mode otomatis (nilai berubah pelan-pelan sendiri)</label>
<label>Suhu: <span id="vt"></span> &deg;C</label><input type="range" id="temp" min="10" max="40" step="0.1">
<label>Kelembapan: <span id="vh"></span> %</label><input type="range" id="hum" min="0" max="100" step="1">
<label>Cahaya: <span id="vl"></span> %</label><input type="range" id="ldr" min="0" max="100" step="1">
<div class="box"><b>Skenario cepat</b><div class="row">
<button onclick="sk(22,48,25)">Aman</button>
<button onclick="sk(22,57,25)">Waspada lembap</button>
<button onclick="sk(22,72,25)">Bahaya lembap</button>
<button onclick="sk(22,22,25)">Bahaya kering</button>
<button onclick="sk(22,48,60)">Waspada cahaya</button>
<button onclick="sk(22,48,82)">Bahaya cahaya</button>
<button onclick="sk(27,48,25)">Suhu di atas 24</button></div></div>
<div class="box"><b>Gangguan</b><div class="row">
<button onclick="kirim({dht_error:true})">DHT22 error</button>
<button onclick="kirim({dht_error:false})">DHT22 normal</button>
<button onclick="kirim({putus:true})">Putus koneksi</button>
<button onclick="kirim({putus:false})">Sambung lagi</button></div></div>
<div class="box"><b>Uji validasi &amp; keamanan (POST /api/ingest)</b>
<label style="margin:8px 0 4px">API Key (isi jika SMART_BOOKSHELF_API_KEY aktif): <input type="password" id="simKey" placeholder="opsional" style="padding:4px 8px;font-size:14px"></label>
<div class="row">
<button onclick="ujiIngest({device_id:'rak-01',temp:999,hum:50,ldr:20})">Suhu 999 C</button>
<button onclick="ujiIngest({device_id:'rak-01',temp:22,hum:-20,ldr:20})">Lembap -20 %</button>
<button onclick="ujiIngest({device_id:'rak-01',temp:null,hum:null,ldr:null})">Semua kosong</button>
<button onclick="ujiDuplikat()">Paket duplikat</button>
<button onclick="ujiTanpaKey()">Kirim tanpa API Key</button></div>
<p id="valOut">Klik tombol di atas untuk menguji penolakan data salah ke riwayat.db. <a href="/comm_log" target="_blank">Lihat log komunikasi &amp; handshake</a></p></div>
<div class="box"><b>Status aktuator</b>
<span class="dot r" id="ar"></span>LED merah<span class="dot y" id="ay"></span>LED kuning<span class="dot b" id="ab"></span>Buzzer</div>
<script>
const $=id=>document.getElementById(id);
let tmr=null, loading=false;
async function kirim(o){await fetch('/sim/set',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify(o)});muat();}
function sk(t,h,l){kirim({auto:false,temp:t,hum:h,ldr:l,dht_error:false,putus:false});}
['temp','hum','ldr'].forEach(k=>{
  $(k).addEventListener('input',()=>{
    $('v'+k[0]).textContent=k==='temp'?(+$(k).value).toFixed(1):Math.round(+$(k).value);
    clearTimeout(tmr);
    tmr=setTimeout(()=>kirim({auto:false,[k]:+$(k).value}),150);
  });
  $(k).addEventListener('change',()=>{clearTimeout(tmr);kirim({auto:false,[k]:+$(k).value});});
});
$('auto').addEventListener('change',()=>kirim({auto:$('auto').checked}));
async function ujiIngest(p){
  const k=$('simKey').value.trim();
  const h=Object.assign({'Content-Type':'application/json'},k?{'X-API-Key':k}:{});
  const r=await fetch('/api/ingest',{method:'POST',headers:h,body:JSON.stringify(p)});
  const j=await r.json();
  $('valOut').textContent='HTTP '+r.status+' -> '+JSON.stringify(j);
}
async function ujiTanpaKey(){
  const r=await fetch('/api/ingest',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({device_id:'rak-01',seq:88801,temp:23,hum:50,ldr:20})});
  const j=await r.json();
  $('valOut').textContent='Tanpa API Key: HTTP '+r.status+' -> '+JSON.stringify(j);
}
async function ujiDuplikat(){
  const k=$('simKey').value.trim();
  const h=Object.assign({'Content-Type':'application/json'},k?{'X-API-Key':k}:{});
  const p={device_id:'rak-uji',seq:99901,temp:23,hum:50,ldr:20};
  await fetch('/api/ingest',{method:'POST',headers:h,body:JSON.stringify(p)});
  const r=await fetch('/api/ingest',{method:'POST',headers:h,body:JSON.stringify(p)});
  const j=await r.json();
  $('valOut').textContent='Kirim ke-2 (seq sama): HTTP '+r.status+' -> '+JSON.stringify(j);
}
async function muat(){
  if(loading)return; loading=true;
  try{
    const s=await (await fetch('/sim/state')).json();
    $('auto').checked=s.auto;
    ['temp','hum','ldr'].forEach(k=>{if(document.activeElement!==$(k))$(k).value=s[k];});
    $('vt').textContent=(+s.temp).toFixed(1);$('vh').textContent=Math.round(s.hum);$('vl').textContent=Math.round(s.ldr);
    const r=await fetch('/data');
    if(r.ok){const d=await r.json();
      $('ar').classList.toggle('on',d.led_merah);$('ay').classList.toggle('on',d.led_kuning);$('ab').classList.toggle('on',d.buzzer);}
  }finally{loading=false;}
}
muat();setInterval(muat,2000);
</script></body></html>"""


@app.get("/sim")
def sim_page():
    if MODE != "sim":
        return "Panel simulasi hanya aktif pada mode --sim.", 404
    return Response(SIM_PAGE, mimetype="text/html")


@app.get("/sim/state")
def sim_state():
    return no_store(jsonify(SIM))


@app.post("/sim/set")
def sim_set():
    if MODE != "sim":
        return jsonify(error="bukan mode simulasi"), 404
    body = request.get_json(silent=True) or {}
    for k, (lo, hi) in {"temp": (0, 60), "hum": (0, 100), "ldr": (0, 100)}.items():
        if k in body:
            SIM[k] = clamp(float(body[k]), lo, hi)
    for k in ("auto", "dht_error", "putus", "muted"):
        if k in body:
            SIM[k] = bool(body[k])
    return jsonify(SIM)


init_db()

if __name__ == "__main__":
    ap = argparse.ArgumentParser(description="Dashboard Smart Bookshelf")
    g = ap.add_mutually_exclusive_group()
    g.add_argument("--sim", action="store_true", help="pakai data simulasi (default)")
    g.add_argument("--esp", metavar="IP", help="ambil data dari ESP32, mis. 10.231.57.58")
    ap.add_argument("--port", type=int, default=5000)
    a = ap.parse_args()
    if a.esp:
        MODE, ESP_IP = "esp", a.esp.replace("http://", "").strip("/")
        start_poller()
        print(f"Mode ESP32: polling http://{ESP_IP}/data tiap 2 detik -> http://localhost:{a.port}")
    else:
        print("Mode simulasi. Panel kontrol: http://localhost:%d/sim" % a.port)
    app.run(host="0.0.0.0", port=a.port, threaded=True)
