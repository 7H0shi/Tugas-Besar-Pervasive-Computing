"""
Smart Bookshelf - Server Pendamping Python (Flask)

Instal  : pip install flask requests
Jalankan:
  python app.py --sim                  # mode simulasi, tanpa ESP32
  python app.py --esp 10.231.57.58     # ambil data asli dari ESP32 (IP ada di Serial Monitor)

Buka http://localhost:5000
Mode simulasi: panel kontrol di http://localhost:5000/sim
"""
import argparse  # mengurai argumen baris perintah (--sim, --esp, --port)
import csv  # menulis data log ke format file CSV
import hmac  # membandingkan API key secara aman terhadap timing attack
import io  # membuat buffer teks di memori untuk ekspor CSV
import json  # memproses serialisasi dan deserialisasi JSON
import math  # memeriksa validitas angka terbatas (isfinite)
import os  # mengakses path direktori dan environment variable
import random  # menghasilkan variasi acak untuk mode simulasi
import sqlite3  # berinteraksi dengan database lokal SQLite
import threading  # menjalankan poller ESP32 dan lock sinkronisasi thread
import time  # mengambil timestamp epoch dan memberi jeda polling
from collections import deque  # menyimpan antrean timestamp untuk rate limiter
from datetime import datetime, timezone  # memformat waktu lokal dan UTC ISO-8601

import requests  # mengirim permintaan HTTP ke endpoint ESP32
from flask import Flask, Response, jsonify, request  # membangun server web dan API REST Flask

BASE = os.path.dirname(os.path.abspath(__file__))  # menentukan direktori dasar tempat app.py berada
DB_PATH = os.path.join(BASE, "riwayat.db")  # menentukan path file database SQLite riwayat.db
app = Flask(__name__)  # membuat instance aplikasi Flask
app.config["MAX_CONTENT_LENGTH"] = 4 * 1024  # Batas ukuran body 4 KB agar aman dari payload raksasa

# Baca API Key dari environment variable (jangan ditulis permanen di kode sumber)
API_KEY = os.environ.get("SMART_BOOKSHELF_API_KEY", "").strip()  # mengambil API key opsional dari environment
RATE_LOCK = threading.Lock()  # kunci thread untuk melindungi akses dictionary rate limit
RATE_HITS = {}  # ip -> deque timestamps untuk membatasi spam ke /api/ingest
RATE_LIMIT_MAX = 30  # batas maksimal 30 permintaan per jendela waktu
RATE_LIMIT_WINDOW = 60.0  # durasi jendela rate limit dalam detik (1 menit)

# ====== BATAS (selaras dengan esp32_sensor_v2.ino dan dashboard.html) ======
T_LIM = 24.0  # batas suhu maksimal ideal (derajat Celsius)
H_BAWAH, H_ATAS, H_BAHAYA = 30.0, 55.0, 60.0   # batas ambang kelembapan (%)
L50, L300 = 52.2, 76.0                          # ambang cahaya (%) skala logaritmik (~50 lux dan ~300 lux)
ADC_GELAP = 3850  # nilai ADC acuan saat kondisi gelap untuk simulasi LDR

MODE = "sim"        # mode aktif server: "sim" atau "esp"
ESP_IP = "10.231.57.58"  # alamat IP default perangkat ESP32
START = time.time()  # mencatat waktu mulai server untuk menghitung uptime simulasi

# Kamus status sensor dan kontrol untuk mode simulasi
SIM = {
    "auto": True,  # mengaktifkan perubahan nilai sensor otomatis secara berkala
    "temp": 22.5,  # nilai suhu simulasi awal (Celsius)
    "hum": 48.0,  # nilai kelembapan simulasi awal (%)
    "ldr": 25.0,  # nilai intensitas cahaya simulasi awal (%)
    "dht_error": False,  # menyimulasikan kegagalan pembacaan sensor DHT22
    "putus": False,  # menyimulasikan koneksi ke perangkat terputus
    "muted": False,  # status mute buzzer pada mode simulasi
    "seq": 0,  # penghitung nomor urut paket simulasi
}

# Cache & state poller untuk mode --esp (mencegah ESP32 overload saat banyak tab dibuka)
ESP_LOCK = threading.Lock()  # kunci thread untuk membaca dan memperbarui cache ESP32
ESP_CACHE = {"data": None, "error": "Menunggu pembacaan pertama dari ESP32...", "updated": 0.0}  # cache data terakhir dari ESP32
POLLER_STARTED = False  # penanda apakah thread poller latar belakang sudah berjalan
LAST_LOG_TIME = 0.0  # timestamp terakhir data sensor dicatat ke database
LAST_LOG_STATE = None  # status level terakhir untuk memicu pencatatan saat kondisi berubah
BUF_RECOVERED_TOTAL = 0  # total sampel offline yang berhasil dipulihkan dari buffer ESP32
DB_LOCK = threading.Lock()  # kunci thread untuk menjaga akses tulis/baca SQLite tetap aman


def utc_iso(ts=None):  # mengonversi timestamp epoch ke string ISO-8601 zona waktu UTC
    if ts is None:  # gunakan waktu saat ini jika parameter tidak diberikan
        ts = time.time()  # ambil waktu epoch sekarang
    return datetime.fromtimestamp(ts, tz=timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")  # format waktu UTC


def lokal_iso(ts=None):  # mengonversi timestamp epoch ke format tanggal-waktu lokal
    if ts is None:  # gunakan waktu saat ini jika parameter tidak diberikan
        ts = time.time()  # ambil waktu epoch sekarang
    return datetime.fromtimestamp(ts).strftime("%Y-%m-%d %H:%M:%S")  # format waktu lokal


def get_conn():  # membuka koneksi baru ke database SQLite dengan Row factory
    conn = sqlite3.connect(DB_PATH, timeout=5)  # sambungkan ke riwayat.db dengan timeout 5 detik
    conn.row_factory = sqlite3.Row  # atur agar baris hasil query bisa diakses berdasarkan nama kolom
    return conn  # kembalikan objek koneksi database


def init_db():  # menginisialisasi tabel dan indeks database SQLite jika belum ada
    with DB_LOCK:  # pastikan hanya satu thread yang menginisialisasi skema DB
        conn = get_conn()  # buka koneksi ke database
        try:  # jalankan pembuatan tabel dan indeks di dalam blok try-finally
            # Buat tabel sensor_log untuk menyimpan riwayat pembacaan sensor dan status aktuator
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
            )  # eksekusi DDL pembuatan tabel sensor_log
            conn.execute(  # buat indeks pada kolom ts_epoch untuk mempercepat query rentang waktu
                "CREATE INDEX IF NOT EXISTS idx_sensor_ts ON sensor_log(ts_epoch)"  # query pembuatan indeks waktu
            )
            conn.execute(  # buat indeks gabungan untuk pengecekan paket duplikat berdasarkan device_id dan seq
                "CREATE INDEX IF NOT EXISTS idx_sensor_dev_seq ON sensor_log(device_id, seq, ts_epoch)"  # query pembuatan indeks duplikat
            )
            # Buat tabel rejected_log untuk mencatat paket sensor yang gagal validasi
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
            )  # eksekusi DDL pembuatan tabel rejected_log
            # Buat tabel comm_log untuk mencatat log komunikasi dan handshake antarperangkat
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
            )  # eksekusi DDL pembuatan tabel comm_log
            conn.execute(  # buat indeks pada kolom id tabel comm_log
                "CREATE INDEX IF NOT EXISTS idx_comm_id ON comm_log(id)"  # query pembuatan indeks comm_log
            )
            conn.commit()  # simpan seluruh perubahan skema ke file database
        finally:  # pastikan koneksi selalu ditutup meski terjadi error
            conn.close()  # tutup koneksi SQLite


def clamp(v, a, b):  # membatasi nilai v agar berada di antara batas bawah a dan batas atas b
    return max(a, min(b, v))  # kembalikan nilai terjepit dalam rentang [a, b]


def level_lembap(h):  # menentukan level peringatan kelembapan (0=aman, 1=waspada, 2=bahaya)
    if h < H_BAWAH or h > H_BAHAYA:  # terlalu kering atau melewati batas bahaya lembap
        return 2  # kembalikan level bahaya
    if h > H_ATAS:  # berada di antara batas atas aman dan batas bahaya
        return 1  # kembalikan level waspada
    return 0  # kembalikan level aman


def level_cahaya(p):  # menentukan level peringatan intensitas cahaya (0=aman, 1=waspada, 2=bahaya)
    if p > L300:  # intensitas cahaya melebihi ambang 300 lux
        return 2  # kembalikan level bahaya
    if p > L50:  # intensitas cahaya melebihi ambang 50 lux
        return 1  # kembalikan level waspada
    return 0  # kembalikan level aman


def tambah_aktuator(d):  # menghitung status LED dan buzzer berdasarkan nilai sensor pada kamus d
    """Hitung status LED dan buzzer selaras dengan aturan firmware terbaru."""
    dht_error = d.get("temp") is None or d.get("hum") is None  # anggap DHT error jika suhu atau kelembapan kosong
    lv_h = 0 if dht_error else level_lembap(d["hum"])  # hitung level kelembapan jika DHT normal
    lv_l = level_cahaya(d.get("ldr") or 0.0)  # hitung level cahaya dari persentase LDR
    muted = bool(d.get("buzzer_muted", False))  # baca status apakah buzzer sedang dibisukan
    d["lv_h"], d["lv_l"] = lv_h, lv_l  # simpan level kelembapan dan cahaya ke kamus data
    d["dht_error"] = dht_error  # simpan status error sensor DHT
    d["led_merah"] = dht_error or lv_h > 0  # nyalakan LED merah saat DHT error atau kelembapan tidak aman
    d["led_kuning"] = lv_l > 0  # nyalakan LED kuning saat cahaya melebihi batas aman
    d["buzzer"] = (lv_h == 2 or lv_l == 2) and not muted  # aktifkan buzzer saat level bahaya dan tidak di-mute
    return d  # kembalikan kamus data yang sudah dilengkapi status aktuator


def is_num(v):  # memeriksa apakah nilai v berupa angka valid (int/float, bukan bool, dan finite)
    return isinstance(v, (int, float)) and not isinstance(v, bool) and math.isfinite(float(v))  # kembalikan hasil cek tipe dan finitas


def validasi_paket(d):  # memvalidasi struktur, rentang nilai, dan duplikasi paket sensor masuk
    """Validasi paket sensor; kembalikan (ok, status_code, pesan_error, data_bersih)."""
    if not isinstance(d, dict):  # tolak jika payload bukan objek JSON (dictionary)
        return False, 400, "Payload harus berupa objek JSON", None  # kembalikan error 400

    dev_id = str(d.get("device_id") or "rak-01").strip()[:40]  # ambil dan bersihkan device_id maksimal 40 karakter
    if not dev_id:  # gunakan ID default jika hasil pembersihan string kosong
        dev_id = "rak-01"  # tetapkan device_id default

    temp = d.get("temp")  # ambil nilai suhu dari payload
    hum = d.get("hum")  # ambil nilai kelembapan dari payload
    ldr = d.get("ldr")  # ambil nilai persentase cahaya dari payload
    ldr_adc = d.get("ldr_adc")  # ambil nilai mentah ADC cahaya dari payload
    seq = d.get("seq")  # ambil nomor urut paket dari payload

    if temp is not None:  # validasi suhu jika field temp disertakan
        if not is_num(temp) or not (-40.0 <= float(temp) <= 80.0):  # cek apakah suhu berupa angka dan dalam rentang -40..80 C
            return False, 400, f"Nilai suhu tidak wajar ({temp}); rentang valid -40..80 C", None  # tolak suhu di luar batas
        temp = round(float(temp), 1)  # bulatkan suhu hingga 1 angka di belakang koma

    if hum is not None:  # validasi kelembapan jika field hum disertakan
        if not is_num(hum) or not (0.0 <= float(hum) <= 100.0):  # cek apakah kelembapan berupa angka dalam rentang 0..100 %
            return False, 400, f"Nilai kelembapan tidak wajar ({hum}); rentang valid 0..100 %", None  # tolak kelembapan di luar batas
        hum = round(float(hum), 1)  # bulatkan kelembapan hingga 1 angka di belakang koma

    if ldr is not None:  # validasi persentase cahaya jika field ldr disertakan
        if not is_num(ldr) or not (0.0 <= float(ldr) <= 100.0):  # cek apakah cahaya berupa angka dalam rentang 0..100 %
            return False, 400, f"Nilai cahaya tidak wajar ({ldr}); rentang valid 0..100 %", None  # tolak cahaya di luar batas
        ldr = round(float(ldr), 1)  # bulatkan cahaya hingga 1 angka di belakang koma

    if ldr_adc is not None:  # validasi nilai ADC LDR jika disertakan
        if not is_num(ldr_adc) or not (0 <= int(ldr_adc) <= 4095):  # cek apakah nilai ADC 12-bit berada pada rentang 0..4095
            return False, 400, f"Nilai ADC tidak wajar ({ldr_adc}); rentang valid 0..4095", None  # tolak nilai ADC tidak valid
        ldr_adc = int(ldr_adc)  # konversi nilai ADC ke integer

    if temp is None and hum is None and ldr is None:  # tolak paket jika seluruh nilai sensor kosong
        return False, 400, "Semua nilai sensor kosong", None  # kembalikan error 400

    seq_val = None  # inisialisasi nomor urut bersih sebagai None
    if seq is not None:  # validasi nomor urut jika disertakan
        if not is_num(seq) or int(seq) < 0:  # pastikan seq berupa angka non-negatif
            return False, 400, "Nomor urut seq tidak valid", None  # kembalikan error 400 jika seq tidak valid
        seq_val = int(seq)  # konversi seq menjadi integer

    now_epoch = time.time()  # ambil waktu epoch saat ini untuk jendela pengecekan duplikat
    if seq_val is not None and seq_val > 0:  # periksa duplikasi hanya jika seq bernilai positif
        with DB_LOCK:  # kunci akses database saat mengecek duplikat
            conn = get_conn()  # buka koneksi SQLite
            try:  # jalankan query pengecekan duplikat dalam blok try-finally
                dup = conn.execute(  # cari paket dengan device_id dan seq sama dalam 10 menit terakhir
                    "SELECT id FROM sensor_log WHERE device_id = ? AND seq = ? AND ts_epoch >= ? LIMIT 1",  # query cek duplikat
                    (dev_id, seq_val, now_epoch - 600),  # parameter filter device, seq, dan batas 600 detik
                ).fetchone()  # ambil satu baris jika ditemukan
            finally:  # tutup koneksi apa pun hasilnya
                conn.close()  # tutup koneksi database
        if dup is not None:  # jika ditemukan baris duplikat di database
            return False, 409, f"Paket duplikat untuk {dev_id} seq={seq_val}", None  # tolak dengan status HTTP 409 Conflict

    # Susun kamus data bersih yang sudah tervalidasi
    bersih = {
        "device_id": dev_id,  # ID perangkat pengirim
        "seq": seq_val,  # nomor urut paket
        "temp": temp,  # suhu tervalidasi
        "hum": hum,  # kelembapan tervalidasi
        "ldr": ldr,  # cahaya (%) tervalidasi
        "ldr_adc": ldr_adc,  # nilai ADC LDR tervalidasi
        "buzzer_muted": bool(d.get("buzzer_muted", False)),  # status mute buzzer dalam boolean
    }
    tambah_aktuator(bersih)  # hitung dan sisipkan status LED serta buzzer ke data bersih
    return True, 201, "OK", bersih  # kembalikan hasil validasi sukses beserta kode 201


def catat_sensor(d, sumber="esp_live", ts_epoch=None):  # menyimpan satu rekaman data sensor ke tabel sensor_log
    if ts_epoch is None:  # gunakan waktu sekarang bila timestamp tidak ditentukan
        ts_epoch = time.time()  # ambil waktu epoch saat ini
    with DB_LOCK:  # kunci akses database selama proses insert
        conn = get_conn()  # buka koneksi SQLite
        try:  # jalankan query insert dalam blok try-finally
            # Masukkan baris pembacaan sensor dan status aktuator ke tabel sensor_log
            conn.execute(
                """
                INSERT INTO sensor_log (
                    device_id, seq, ts_utc, ts_epoch, temp, hum, ldr, ldr_adc,
                    lv_h, lv_l, dht_error, led_merah, led_kuning, buzzer, sumber
                ) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
                """,
                (  # tuple parameter untuk mengisi kolom sensor_log
                    d.get("device_id", "rak-01"),  # ID perangkat
                    d.get("seq"),  # nomor urut sampel
                    utc_iso(ts_epoch),  # timestamp format UTC ISO
                    ts_epoch,  # timestamp epoch numerik
                    d.get("temp"),  # suhu
                    d.get("hum"),  # kelembapan
                    d.get("ldr"),  # persentase cahaya
                    d.get("ldr_adc"),  # nilai mentah ADC LDR
                    int(d.get("lv_h", 0)),  # level kelembapan sebagai integer
                    int(d.get("lv_l", 0)),  # level cahaya sebagai integer
                    int(bool(d.get("dht_error", False))),  # status DHT error (0 atau 1)
                    int(bool(d.get("led_merah", False))),  # status LED merah (0 atau 1)
                    int(bool(d.get("led_kuning", False))),  # status LED kuning (0 atau 1)
                    int(bool(d.get("buzzer", False))),  # status buzzer (0 atau 1)
                    sumber,  # asal data (mis. esp_live, buffer_offline, api_ingest)
                ),
            )  # eksekusi query INSERT sensor_log
            conn.commit()  # simpan transaksi ke database
        finally:  # pastikan koneksi selalu ditutup
            conn.close()  # tutup koneksi SQLite


def catat_ditolak(device_id, alasan, raw_payload):  # mencatat paket tidak valid ke tabel rejected_log
    with DB_LOCK:  # kunci akses database selama proses insert
        conn = get_conn()  # buka koneksi SQLite
        try:  # jalankan query insert dalam blok try-finally
            conn.execute(  # simpan informasi paket yang ditolak beserta alasannya
                "INSERT INTO rejected_log (ts_utc, device_id, alasan, payload) VALUES (?, ?, ?, ?)",  # query INSERT rejected_log
                (utc_iso(), device_id, alasan, json.dumps(raw_payload, ensure_ascii=False)[:500]),  # parameter dengan payload dipotong maks 500 karakter
            )
            conn.commit()  # simpan transaksi ke database
        finally:  # pastikan koneksi selalu ditutup
            conn.close()  # tutup koneksi SQLite


def catat_comm(device_id, arah, aksi, seq_info, http_status, status, latency_ms, ringkasan):  # mencatat aktivitas komunikasi ke comm_log
    """Catat log percakapan & handshake antarperangkat ke tabel comm_log."""
    now = time.time()  # ambil waktu epoch saat ini untuk kedua format timestamp
    with DB_LOCK:  # kunci akses database selama proses insert
        conn = get_conn()  # buka koneksi SQLite
        try:  # jalankan query insert dalam blok try-finally
            # Masukkan baris catatan handshake/komunikasi ke tabel comm_log
            conn.execute(
                """
                INSERT INTO comm_log (
                    ts_utc, ts_lokal, device_id, arah, aksi, seq_info,
                    http_status, status, latency_ms, ringkasan
                ) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
                """,
                (  # tuple nilai kolom comm_log
                    utc_iso(now),  # waktu UTC
                    lokal_iso(now),  # waktu lokal
                    device_id,  # ID perangkat terkait
                    arah,  # arah komunikasi (mis. ESP -> APP)
                    aksi,  # jenis aksi (mis. INGEST, BUFFER_FETCH, MUTE)
                    str(seq_info) if seq_info is not None else "",  # info nomor urut sebagai string
                    int(http_status) if http_status is not None else None,  # kode status HTTP
                    status,  # status hasil (OK, ERROR, REJECTED, dll.)
                    int(latency_ms) if latency_ms is not None else None,  # latensi dalam milidetik
                    str(ringkasan)[:300],  # ringkasan pesan dibatasi 300 karakter
                ),
            )  # eksekusi query INSERT comm_log
            conn.commit()  # simpan transaksi ke database
        finally:  # pastikan koneksi selalu ditutup
            conn.close()  # tutup koneksi SQLite


def baca_file(nama):  # membaca isi file statis (HTML) dari direktori proyek
    with open(os.path.join(BASE, nama), encoding="utf-8") as f:  # buka file dengan encoding UTF-8
        return f.read()  # kembalikan seluruh isi file sebagai string


def no_store(resp):  # menambahkan header Cache-Control no-store agar respons API tidak di-cache browser
    resp.headers["Cache-Control"] = "no-store"  # atur header anti-cache
    return resp  # kembalikan objek respons Flask


def api_headers():  # menyusun header HTTP autentikasi untuk dikirim ke endpoint ESP32
    return {"X-API-Key": API_KEY} if API_KEY else {}  # sertakan X-API-Key hanya jika API_KEY terisi


def cek_api_key_masuk():  # memverifikasi header X-API-Key pada permintaan yang masuk ke server
    if not API_KEY:  # lewati pemeriksaan jika server tidak mengonfigurasi API_KEY
        return True  # izinkan akses
    key = request.headers.get("X-API-Key", "")  # ambil nilai header X-API-Key dari permintaan
    return hmac.compare_digest(key, API_KEY)  # bandingkan key secara konstan waktu


def kena_rate_limit(ip):  # memeriksa apakah alamat IP telah melampaui batas permintaan per menit
    now = time.time()  # ambil waktu epoch saat ini
    with RATE_LOCK:  # kunci struktur data rate limiter antarthread
        q = RATE_HITS.setdefault(ip or "unknown", deque())  # ambil atau buat antrean timestamp untuk IP tersebut
        while q and (now - q[0]) > RATE_LIMIT_WINDOW:  # hapus catatan waktu yang sudah melewati jendela waktu
            q.popleft()  # keluarkan timestamp paling lama dari kiri antrean
        if len(q) >= RATE_LIMIT_MAX:  # cek apakah jumlah hit dalam jendela sudah mencapai batas maksimal
            return True  # tolak karena melebihi rate limit
        q.append(now)  # catat timestamp permintaan baru ke kanan antrean
        return False  # izinkan permintaan karena masih di bawah batas


@app.errorhandler(413)  # mendaftarkan handler khusus saat ukuran body HTTP melebihi MAX_CONTENT_LENGTH
def payload_terlalu_besar(_err):  # menangani error 413 Payload Too Large
    catat_comm(None, "NODE -> APP", "INGEST", "", 413, "PAYLOAD_TOO_LARGE", 0, "Payload melebihi batas 4 KB")  # catat insiden ke comm_log
    return no_store(jsonify(error="Ukuran payload melebihi batas 4 KB")), 413  # balas dengan JSON error 413


# ---------------- Poller Latar Belakang (--esp) & 2-Step ACK Handshake ----------------
def pulihkan_buffer(session, base_url):  # mengambil sampel offline dari buffer ESP32 lalu mengirim ACK
    global BUF_RECOVERED_TOTAL  # gunakan variabel global penghitung total sampel terpulihkan
    t0 = time.time()  # catat waktu mulai request pengambilan buffer
    try:  # tangani potensi kegagalan jaringan saat mengambil /buffer
        # Langkah 1: ambil isi buffer TANPA menghapus di ESP32
        r = session.get(f"{base_url}/buffer", timeout=2.5)  # kirim GET ke /buffer ESP32
        lat_ms = int((time.time() - t0) * 1000)  # hitung latensi respons dalam milidetik
        r.raise_for_status()  # lempar exception jika status HTTP bukan 2xx
        body = r.json()  # urai respons JSON dari ESP32
    except Exception as e:  # tangkap error koneksi, timeout, atau JSON tidak valid
        lat_ms = int((time.time() - t0) * 1000)  # hitung latensi hingga gagal terjadi
        catat_comm(None, "ESP -> APP", "BUFFER_FETCH", "", 503, "ERROR", lat_ms, f"Gagal ambil /buffer: {e}")  # catat kegagalan ke comm_log
        return 0  # hentikan pemulihan dan kembalikan 0 sampel baru

    items = body.get("items") or []  # ambil daftar item sampel dari body respons
    dev_id = body.get("device_id") or "rak-01"  # ambil ID perangkat atau gunakan default
    baru = 0  # penghitung sampel baru yang berhasil disimpan
    duplikat = 0  # penghitung sampel yang terdeteksi duplikat
    ditolak = 0  # penghitung sampel yang gagal validasi
    seqs = []  # daftar nomor urut dari sampel dalam buffer
    now = time.time()  # waktu referensi saat pemulihan berlangsung
    n = len(items)  # jumlah total item di dalam buffer
    for idx, item in enumerate(items):  # iterasi setiap item sampel secara berurutan
        if not isinstance(item, dict):  # lewati item jika formatnya bukan objek dictionary
            ditolak += 1  # tambah penghitung item ditolak
            continue  # lanjut ke item berikutnya
        item.setdefault("device_id", dev_id)  # isi device_id jika item belum memilikinya
        if item.get("seq") is not None:  # kumpulkan nilai seq jika tersedia
            try:  # tangani konversi seq ke integer dengan aman
                seqs.append(int(item["seq"]))  # tambahkan seq ke daftar
            except (TypeError, ValueError):  # abaikan jika seq tidak bisa diubah ke int
                pass  # lanjut tanpa memasukkan seq
        ok, code, _, bersih = validasi_paket(item)  # validasi item buffer menggunakan aturan standar
        if ok:  # jika sampel valid dan bukan duplikat
            # Beri estimasi mundur 10 detik per sampel bila belum punya timestamp
            ts_est = now - max(0, (n - 1 - idx)) * 10  # hitung perkiraan timestamp historis sampel
            catat_sensor(bersih, sumber="buffer_offline", ts_epoch=ts_est)  # simpan sampel buffer ke database
            baru += 1  # tambah penghitung sampel baru
        elif code == 409:  # jika sampel terdeteksi sudah ada di database
            duplikat += 1  # tambah penghitung duplikat
        else:  # jika sampel gagal validasi karena alasan lain
            ditolak += 1  # tambah penghitung ditolak

    max_seq = int(body.get("last_seq") or (max(seqs) if seqs else 0))  # tentukan seq tertinggi untuk dikirim pada ACK
    seq_info = f"{min(seqs)}..{max(seqs)}" if seqs else str(max_seq)  # susun rentang seq untuk dicatat di log
    catat_comm(  # catat hasil pengambilan buffer ke tabel comm_log
        dev_id, "ESP -> APP", "BUFFER_FETCH", seq_info, r.status_code, "OK", lat_ms,  # metadata fetch buffer
        f"Terima {n} sampel (baru={baru}, duplikat={duplikat}, ditolak={ditolak})"  # ringkasan hasil proses buffer
    )

    # Langkah 2: setelah tersimpan aman di riwayat.db, baru kirim POST ACK + X-API-Key ke ESP32
    if max_seq > 0:  # kirim konfirmasi hapus buffer hanya jika ada nomor urut yang valid
        t1 = time.time()  # catat waktu mulai pengiriman ACK
        try:  # tangani potensi kegagalan HTTP saat mengirim ACK
            ack_r = session.post(  # kirim permintaan POST ke endpoint /buffer/ack ESP32
                f"{base_url}/buffer/ack",  # URL endpoint ACK
                params={"upto_seq": max_seq},  # kirim batas seq tertinggi yang sudah aman disimpan
                headers=api_headers(),  # sertakan header X-API-Key jika dikonfigurasi
                timeout=2.5,  # batas waktu tunggu respons 2.5 detik
            )
            ack_ms = int((time.time() - t1) * 1000)  # hitung latensi pengiriman ACK
            ack_r.raise_for_status()  # pastikan status respons ACK sukses (2xx)
            ack_body = ack_r.json()  # urai respons JSON dari endpoint ACK
            catat_comm(  # catat keberhasilan handshake ACK ke comm_log
                dev_id, "APP -> ESP", "BUFFER_ACK", f"upto={max_seq}", ack_r.status_code,  # metadata ACK
                ack_body.get("status", "ACK_OK"), ack_ms,  # status dan latensi ACK
                f"Dihapus={ack_body.get('dihapus', 0)}, sisa={ack_body.get('sisa_buffer', 0)}"  # jumlah data terhapus dan sisa buffer
            )
        except Exception as e:  # tangkap error jika pengiriman ACK ke ESP32 gagal
            ack_ms = int((time.time() - t1) * 1000)  # hitung latensi sampai kegagalan ACK
            catat_comm(dev_id, "APP -> ESP", "BUFFER_ACK", f"upto={max_seq}", 503, "ERROR", ack_ms, f"ACK gagal: {e}")  # catat kegagalan ACK

    if baru:  # perbarui total sampel pulih jika ada sampel baru yang disimpan
        BUF_RECOVERED_TOTAL += baru  # tambahkan jumlah sampel baru ke total global
    return baru  # kembalikan jumlah sampel baru yang berhasil dipulihkan


def loop_poller_esp():  # loop latar belakang yang melakukan polling berkala ke ESP32
    global LAST_LOG_TIME, LAST_LOG_STATE  # izinkan pembaruan state pencatatan global
    sess = requests.Session()  # buat sesi HTTP persisten agar koneksi TCP lebih efisien
    last_hb_comm = 0.0  # waktu terakhir log heartbeat dicatat
    last_err_comm = 0.0  # waktu terakhir log offline dicatat
    was_offline = True  # status awal dianggap offline hingga pembacaan pertama berhasil
    while True:  # jalankan polling terus-menerus selama server aktif
        base_url = f"http://{ESP_IP}"  # susun URL dasar perangkat ESP32
        t0 = time.time()  # catat waktu mulai polling
        try:  # tangani permintaan GET /data ke ESP32
            r = sess.get(f"{base_url}/data", timeout=2.0)  # ambil data sensor terkini dari ESP32
            lat_ms = int((time.time() - t0) * 1000)  # hitung latensi respons
            r.raise_for_status()  # pastikan kode respons HTTP sukses
            d = r.json()  # urai payload JSON dari ESP32
            if "led_merah" not in d:  # lengkapi status aktuator jika firmware belum menyertakannya
                tambah_aktuator(d)  # hitung status LED dan buzzer secara lokal
            now = time.time()  # ambil waktu saat data diterima
            with ESP_LOCK:  # perbarui cache global secara thread-safe
                ESP_CACHE["data"] = d  # simpan data sensor terbaru
                ESP_CACHE["error"] = None  # bersihkan pesan error sebelumnya
                ESP_CACHE["updated"] = now  # catat timestamp pembaruan cache

            dev_id = d.get("device_id") or "rak-01"  # ambil ID perangkat atau gunakan default
            if was_offline or (now - last_hb_comm >= 60.0):  # catat log saat baru tersambung ulang atau tiap 60 detik
                aksi = "RECONNECT_OK" if was_offline else "HEARTBEAT"  # pilih jenis aksi log komunikasi
                catat_comm(  # simpan log heartbeat/reconnect ke comm_log
                    dev_id, "ESP -> APP", aksi, d.get("seq"), r.status_code, "OK", lat_ms,  # metadata komunikasi
                    f"T={d.get('temp')}C H={d.get('hum')}% L={d.get('ldr')}% buf={d.get('buf_count', 0)}"  # ringkasan pembacaan
                )
                last_hb_comm = now  # perbarui waktu log heartbeat terakhir
                was_offline = False  # tandai perangkat kini dalam kondisi online

            if d.get("buf_count", 0) > 0:  # periksa apakah ESP32 menyimpan sampel tertunda di buffer offline
                pulihkan_buffer(sess, base_url)  # tarik dan simpan isi buffer dari ESP32

            state_now = (d.get("lv_h", 0), d.get("lv_l", 0), bool(d.get("dht_error", False)))  # bentuk tuple kondisi alert saat ini
            if (now - LAST_LOG_TIME >= 10.0) or (state_now != LAST_LOG_STATE):  # simpan ke DB tiap 10 detik atau saat status berubah
                d_log = dict(d)  # salin kamus data agar tidak mengubah objek cache
                d_log.setdefault("device_id", dev_id)  # pastikan device_id terisi
                catat_sensor(d_log, sumber="esp_live", ts_epoch=now)  # simpan pembacaan live ke tabel sensor_log
                LAST_LOG_TIME = now  # perbarui waktu pencatatan terakhir
                LAST_LOG_STATE = state_now  # perbarui status kondisi terakhir
        except Exception as e:  # tangani kegagalan saat ESP32 tidak dapat dijangkau
            now = time.time()  # ambil waktu saat error terjadi
            lat_ms = int((now - t0) * 1000)  # hitung durasi hingga timeout/error
            with ESP_LOCK:  # perbarui status error di cache secara thread-safe
                ESP_CACHE["error"] = f"ESP32 tidak terjangkau: {e}"  # simpan deskripsi error
            if (not was_offline) or (now - last_err_comm >= 30.0):  # catat log offline saat baru putus atau tiap 30 detik
                catat_comm(None, "APP -> ESP", "POLL_DATA", "", 503, "OFFLINE", lat_ms, f"ESP32 tidak terjangkau: {e}")  # catat status offline
                last_err_comm = now  # perbarui waktu pencatatan error terakhir
            was_offline = True  # tandai perangkat sedang offline
        time.sleep(2.0)  # tunggu 2 detik sebelum siklus polling berikutnya


def start_poller():  # memulai thread daemon poller ESP32 satu kali saja
    global POLLER_STARTED  # gunakan flag global status poller
    if POLLER_STARTED:  # hentikan jika poller sudah berjalan sebelumnya
        return  # keluar tanpa membuat thread ganda
    POLLER_STARTED = True  # tandai poller telah dimulai
    t = threading.Thread(target=loop_poller_esp, daemon=True)  # buat thread daemon untuk loop polling
    t.start()  # jalankan thread poller di latar belakang


# ---------------- Halaman ----------------
@app.get("/")  # mendaftarkan rute GET untuk halaman utama dashboard
def index():  # menyajikan file HTML dashboard utama
    return Response(baca_file("dashboard.html"), mimetype="text/html")  # kirim isi dashboard.html sebagai HTML


@app.get("/fyi")  # mendaftarkan rute GET untuk halaman informasi tambahan (/fyi)
def fyi():  # menyajikan file HTML halaman informasi FYI
    return Response(baca_file("fyi.html"), mimetype="text/html")  # kirim isi fyi.html sebagai HTML


# ---------------- Data & Kontrol ----------------
def data_esp():  # mengambil data sensor terkini dari cache poller ESP32
    start_poller()  # pastikan thread poller sudah aktif
    with ESP_LOCK:  # baca cache secara aman antarthread
        d = ESP_CACHE["data"]  # salin referensi data terakhir
        err = ESP_CACHE["error"]  # salin pesan error terakhir jika ada
        updated = ESP_CACHE["updated"]  # salin timestamp pembaruan terakhir
    if d is None or (time.time() - updated > 6.0 and err):  # cek apakah data belum ada atau sudah kedaluwarsa > 6 detik saat error
        return no_store(jsonify(error=err or "ESP32 tidak terjangkau")), 503  # kembalikan status 503 Service Unavailable
    return no_store(jsonify(d))  # kembalikan data sensor ESP32 dalam format JSON


def langkah_auto():  # menggeser nilai suhu, kelembapan, dan cahaya simulasi secara acak bertahap
    SIM["temp"] = clamp(SIM["temp"] + random.uniform(-0.15, 0.15), 18, 34)  # ubah suhu acak dalam rentang 18..34 C
    SIM["hum"] = clamp(SIM["hum"] + random.uniform(-0.8, 0.8), 20, 85)  # ubah kelembapan acak dalam rentang 20..85 %
    SIM["ldr"] = clamp(SIM["ldr"] + random.uniform(-1.0, 1.0), 0, 90)  # ubah cahaya acak dalam rentang 0..90 %


def data_sim():  # menghasilkan paket data sensor tiruan untuk mode simulasi
    if SIM["putus"]:  # simulasikan gangguan koneksi terputus jika flag aktif
        return no_store(jsonify(error="simulasi: koneksi putus")), 503  # kembalikan error 503
    if SIM["auto"]:  # perbarui nilai sensor otomatis jika mode auto aktif
        langkah_auto()  # jalankan satu langkah perubahan nilai acak
    SIM["seq"] += 1  # naikkan nomor urut paket simulasi
    err = SIM["dht_error"]  # baca status simulasi kerusakan sensor DHT22
    ldr = round(SIM["ldr"], 1)  # bulatkan persentase cahaya simulasi ke 1 desimal
    # Susun objek JSON paket sensor yang meniru struktur respons ESP32
    d = {
        "device_id": "rak-sim",  # ID perangkat simulasi
        "seq": SIM["seq"],  # nomor urut paket
        "temp": None if err else round(SIM["temp"], 1),  # kosongkan suhu saat DHT error, jika normal bulatkan 1 desimal
        "hum": None if err else round(SIM["hum"], 1),  # kosongkan kelembapan saat DHT error
        "ldr": ldr,  # nilai persentase cahaya
        "ldr_adc": int(round(ADC_GELAP * (1.0 - ldr / 100.0))),  # konversi balik persentase cahaya ke estimasi nilai ADC
        "h_lo": H_BAWAH,  # batas bawah kelembapan
        "h_hi": H_ATAS,  # batas atas aman kelembapan
        "h_bahaya": H_BAHAYA,  # batas bahaya kelembapan
        "l50": L50,  # ambang cahaya 50 lux
        "l300": L300,  # ambang cahaya 300 lux
        "lcal": True,  # penanda kalibrasi LDR aktif
        "uptime": int(time.time() - START),  # durasi aktif server simulasi dalam detik
        "rssi": -55 + random.randint(-3, 3),  # kekuatan sinyal Wi-Fi simulasi sekitar -55 dBm
        "buzzer_muted": SIM["muted"],  # status mute buzzer simulasi
        "buf_count": 0,  # jumlah sampel di buffer offline (0 pada simulasi)
    }
    tambah_aktuator(d)  # hitung status LED merah, LED kuning, dan buzzer
    return no_store(jsonify(d))  # kembalikan payload JSON simulasi tanpa cache


@app.get("/data")  # mendaftarkan endpoint GET /data untuk menyediakan pembacaan sensor terkini
def data():  # memilih sumber data sesuai mode operasi server (esp atau sim)
    return data_esp() if MODE == "esp" else data_sim()  # kembalikan data dari ESP32 atau simulator


@app.post("/mute")  # mendaftarkan endpoint POST /mute untuk membisukan atau menyalakan kembali buzzer
def mute():  # meneruskan perintah mute ke ESP32 atau mengubah status mute simulasi
    if MODE == "esp":  # jika berjalan pada mode perangkat keras ESP32
        t0 = time.time()  # catat waktu mulai permintaan
        try:  # kirim perintah mute ke ESP32 via HTTP POST
            r = requests.post(  # teruskan permintaan POST /mute ke IP ESP32
                f"http://{ESP_IP}/mute",  # URL endpoint mute pada ESP32
                params=request.args,  # teruskan parameter query string (mis. menit)
                headers=api_headers(),  # sertakan X-API-Key jika dikonfigurasi
                timeout=2.0,  # batas waktu tunggu 2 detik
            )
            lat_ms = int((time.time() - t0) * 1000)  # hitung latensi respons
            r.raise_for_status()  # pastikan ESP32 merespons sukses
            catat_comm(None, "APP -> ESP", "MUTE", "", r.status_code, "OK", lat_ms, r.text)  # catat perintah mute sukses ke comm_log
            return no_store(Response(r.text, mimetype="application/json"))  # teruskan respons JSON ESP32 ke klien
        except Exception as e:  # tangani kegagalan menghubungi /mute pada ESP32
            lat_ms = int((time.time() - t0) * 1000)  # hitung durasi hingga gagal
            catat_comm(None, "APP -> ESP", "MUTE", "", 503, "ERROR", lat_ms, str(e))  # catat kegagalan mute ke comm_log
            return no_store(jsonify(error=f"Gagal menghubungi /mute ESP32: {e}")), 503  # kembalikan error 503
    menit = request.args.get("menit")  # ambil parameter query 'menit' pada mode simulasi
    if menit is not None:  # jika parameter menit dikirim
        try:  # coba ubah parameter menit menjadi integer
            SIM["muted"] = int(menit) > 0  # mute aktif jika menit > 0, nonaktif jika <= 0
        except ValueError:  # jika bukan angka valid, lakukan toggle status mute
            SIM["muted"] = not SIM["muted"]  # balikkan status mute saat ini
    else:  # jika parameter menit tidak diberikan
        SIM["muted"] = not SIM["muted"]  # balikkan status mute saat ini (toggle)
    catat_comm("rak-sim", "UI -> APP", "MUTE", "", 200, "OK", 0, f"muted={SIM['muted']}")  # catat perubahan mute simulasi ke comm_log
    return no_store(jsonify(muted=SIM["muted"], sisa_detik=3600 if SIM["muted"] else 0))  # kembalikan status mute dan sisa durasi


@app.post("/api/ingest")  # mendaftarkan endpoint POST /api/ingest untuk menerima dorongan data dari node eksternal
def api_ingest():  # memproses, memvalidasi, dan menyimpan payload sensor yang masuk ke /api/ingest
    if kena_rate_limit(request.remote_addr):  # periksa batas frekuensi permintaan dari IP pengirim
        catat_comm(None, "NODE -> APP", "INGEST", "", 429, "RATE_LIMIT", 0, f"Melebihi {RATE_LIMIT_MAX} req/menit")  # catat pelanggaran rate limit
        return no_store(jsonify(error="Terlalu banyak permintaan, coba lagi sebentar")), 429  # tolak dengan HTTP 429
    if not cek_api_key_masuk():  # periksa keabsahan header X-API-Key
        catat_comm(None, "NODE -> APP", "INGEST", "", 401, "UNAUTHORIZED", 0, "Header X-API-Key kosong atau salah")  # catat kegagalan autentikasi
        return no_store(jsonify(error="Akses ditolak: header X-API-Key kosong atau salah")), 401  # tolak dengan HTTP 401
    t0 = time.time()  # catat waktu mulai pemrosesan paket
    body = request.get_json(silent=True)  # urai body JSON secara aman tanpa melempar exception
    if body is None:  # tolak jika body bukan JSON yang valid
        catat_ditolak(None, "Body bukan JSON valid", str(request.data[:200]))  # simpan potongan payload mentah ke rejected_log
        catat_comm(None, "NODE -> APP", "INGEST", "", 400, "REJECTED", 0, "Body bukan JSON valid")  # catat penolakan ke comm_log
        return no_store(jsonify(error="Body harus berupa JSON valid")), 400  # kembalikan HTTP 400
    dev_id = body.get("device_id") if isinstance(body, dict) else None  # ekstrak device_id untuk keperluan logging
    seq_val = body.get("seq") if isinstance(body, dict) else None  # ekstrak seq untuk keperluan logging
    ok, code, msg, bersih = validasi_paket(body)  # validasi isi paket sensor
    lat_ms = int((time.time() - t0) * 1000)  # hitung waktu pemrosesan validasi dalam milidetik
    if not ok:  # jika paket ditolak atau terdeteksi duplikat
        st_lbl = "DUPLICATE" if code == 409 else "REJECTED"  # bedakan label log untuk duplikat vs tidak valid
        catat_ditolak(dev_id, msg, body)  # simpan detail penolakan ke rejected_log
        catat_comm(dev_id, "NODE -> APP", "INGEST", seq_val, code, st_lbl, lat_ms, msg)  # catat status penolakan ke comm_log
        return no_store(jsonify(error=msg)), code  # kembalikan pesan error beserta kode HTTP-nya
    catat_sensor(bersih, sumber="api_ingest")  # simpan data valid ke tabel sensor_log
    catat_comm(bersih["device_id"], "NODE -> APP", "INGEST", bersih.get("seq"), 201, "OK", lat_ms, "Data valid tersimpan")  # catat keberhasilan ingest ke comm_log
    return no_store(jsonify(status="tersimpan", data=bersih)), 201  # kembalikan respons sukses 201 Created


@app.get("/stats")  # mendaftarkan endpoint GET /stats untuk ringkasan statistik 24 jam terakhir
def stats():  # menghitung durasi paparan, min/maks sensor, dan total penolakan/pemulihan
    batas_24j = time.time() - 86400  # tentukan batas waktu epoch 24 jam (86400 detik) ke belakang
    dev_id = request.args.get("device_id")  # ambil filter device_id opsional dari query string
    with DB_LOCK:  # kunci akses database saat membaca riwayat 24 jam
        conn = get_conn()  # buka koneksi SQLite
        try:  # jalankan query pembacaan data dalam blok try-finally
            if dev_id:  # jika filter device_id diberikan
                rows = conn.execute(  # ambil sampel 24 jam khusus untuk device_id tersebut
                    "SELECT ts_epoch, temp, hum, ldr, lv_h, lv_l FROM sensor_log "  # kolom yang diambil untuk kalkulasi statistik
                    "WHERE ts_epoch >= ? AND device_id = ? ORDER BY ts_epoch ASC",  # filter waktu dan device urut naik
                    (batas_24j, dev_id),  # parameter batas waktu dan ID perangkat
                ).fetchall()  # ambil seluruh baris hasil query
            else:  # jika tidak ada filter device_id
                rows = conn.execute(  # ambil sampel 24 jam dari semua perangkat
                    "SELECT ts_epoch, temp, hum, ldr, lv_h, lv_l FROM sensor_log "  # kolom yang diambil untuk kalkulasi statistik
                    "WHERE ts_epoch >= ? ORDER BY ts_epoch ASC",  # filter waktu urut naik
                    (batas_24j,),  # parameter batas waktu 24 jam
                ).fetchall()  # ambil seluruh baris hasil query
            rej_cnt = conn.execute("SELECT COUNT(*) FROM rejected_log").fetchone()[0]  # hitung total paket ditolak di rejected_log
        finally:  # pastikan koneksi selalu ditutup
            conn.close()  # tutup koneksi SQLite

    detik_di_atas_batas = 0.0  # akumulator durasi kondisi waspada/bahaya (detik)
    detik_bahaya = 0.0  # akumulator durasi kondisi bahaya saja (detik)
    temps = []  # daftar nilai suhu valid untuk mencari min dan maks
    hums = []  # daftar nilai kelembapan valid untuk mencari min dan maks
    for i, row in enumerate(rows):  # iterasi tiap sampel secara kronologis
        if row["temp"] is not None:  # kumpulkan suhu jika nilainya tersedia
            temps.append(row["temp"])  # masukkan suhu ke daftar
        if row["hum"] is not None:  # kumpulkan kelembapan jika nilainya tersedia
            hums.append(row["hum"])  # masukkan kelembapan ke daftar
        # Hitung rentang waktu antar sampel (dibatasi 120 detik agar jeda mati panjang tidak ikut dihitung)
        if i + 1 < len(rows):  # jika masih ada sampel berikutnya
            dt = min(max(0.0, rows[i + 1]["ts_epoch"] - row["ts_epoch"]), 120.0)  # selisih waktu antar sampel maks 120 detik
        else:  # untuk sampel paling akhir
            dt = 10.0  # gunakan estimasi interval standar 10 detik
        di_atas_batas = (  # tentukan apakah sampel berada di luar kondisi ideal
            (row["lv_h"] > 0)  # kelembapan waspada atau bahaya
            or (row["lv_l"] > 0)  # cahaya waspada atau bahaya
            or (row["temp"] is not None and row["temp"] > T_LIM)  # suhu melebihi batas ideal
        )
        bahaya = (row["lv_h"] == 2) or (row["lv_l"] == 2)  # tentukan apakah sampel berada pada level bahaya
        if di_atas_batas:  # tambahkan durasi dt ke akumulator di atas batas jika terpenuhi
            detik_di_atas_batas += dt  # akumulasi detik di atas batas
        if bahaya:  # tambahkan durasi dt ke akumulator bahaya jika terpenuhi
            detik_bahaya += dt  # akumulasi detik bahaya

    return no_store(  # kembalikan objek JSON statistik tanpa cache browser
        jsonify(  # susun field statistik hasil perhitungan
            total_sampel_24j=len(rows),  # jumlah sampel dalam 24 jam terakhir
            jam_di_atas_batas_24j=round(detik_di_atas_batas / 3600.0, 4),  # total jam di atas batas
            jam_bahaya_24j=round(detik_bahaya / 3600.0, 4),  # total jam bahaya
            menit_di_atas_batas_24j=round(detik_di_atas_batas / 60.0, 1),  # total menit di atas batas
            menit_bahaya_24j=round(detik_bahaya / 60.0, 1),  # total menit bahaya
            temp_min=min(temps) if temps else None,  # suhu minimum 24 jam
            temp_max=max(temps) if temps else None,  # suhu maksimum 24 jam
            hum_min=min(hums) if hums else None,  # kelembapan minimum 24 jam
            hum_max=max(hums) if hums else None,  # kelembapan maksimum 24 jam
            buf_recovered_total=BUF_RECOVERED_TOTAL,  # total sampel offline yang berhasil dipulihkan
            rejected_count=rej_cnt,  # total paket ditolak yang tercatat
        )
    )


@app.get("/riwayat")  # mendaftarkan endpoint GET /riwayat untuk mengambil data grafik historis
def riwayat():  # mengembalikan daftar rekaman sensor berdasarkan rentang jam dan batas baris
    try:  # validasi parameter query hours dan limit
        hours = clamp(float(request.args.get("hours", 24)), 0.1, 168.0)  # rentang waktu 0.1 hingga 168 jam (7 hari)
        limit = int(clamp(float(request.args.get("limit", 500)), 1, 5000))  # batas jumlah baris 1 hingga 5000
    except ValueError:  # tangani jika parameter bukan angka yang valid
        return no_store(jsonify(error="Parameter hours/limit tidak valid")), 400  # kembalikan error 400
    dev_id = request.args.get("device_id")  # ambil filter device_id opsional
    since = time.time() - hours * 3600.0  # hitung batas epoch awal berdasarkan jumlah jam
    with DB_LOCK:  # kunci akses database saat query riwayat
        conn = get_conn()  # buka koneksi SQLite
        try:  # jalankan query pembacaan riwayat dalam blok try-finally
            if dev_id:  # jika filter device_id disertakan
                rows = conn.execute(  # ambil rekaman terbaru sesuai device_id dan batas limit
                    "SELECT device_id, seq, ts_utc, temp, hum, ldr, ldr_adc, lv_h, lv_l, dht_error, sumber "  # kolom riwayat sensor
                    "FROM sensor_log WHERE ts_epoch >= ? AND device_id = ? ORDER BY ts_epoch DESC LIMIT ?",  # filter waktu, device, urut terbaru
                    (since, dev_id, limit),  # parameter query
                ).fetchall()  # ambil seluruh baris hasil
            else:  # jika tanpa filter device_id
                rows = conn.execute(  # ambil rekaman terbaru dari semua perangkat
                    "SELECT device_id, seq, ts_utc, temp, hum, ldr, ldr_adc, lv_h, lv_l, dht_error, sumber "  # kolom riwayat sensor
                    "FROM sensor_log WHERE ts_epoch >= ? ORDER BY ts_epoch DESC LIMIT ?",  # filter waktu urut terbaru
                    (since, limit),  # parameter query
                ).fetchall()  # ambil seluruh baris hasil
        finally:  # pastikan koneksi selalu ditutup
            conn.close()  # tutup koneksi SQLite
    items = [dict(r) for r in reversed(rows)]  # balik urutan agar kronologis (lama ke baru) dan ubah ke dict
    return no_store(jsonify(count=len(items), items=items))  # kembalikan jumlah dan daftar item riwayat


@app.get("/export.csv")  # mendaftarkan endpoint GET /export.csv untuk mengunduh seluruh riwayat sensor sebagai CSV
def export_csv():  # mengekspor seluruh isi tabel sensor_log menjadi file CSV unduhan
    with DB_LOCK:  # kunci akses database saat membaca seluruh tabel sensor_log
        conn = get_conn()  # buka koneksi SQLite
        try:  # jalankan query ekspor dalam blok try-finally
            rows = conn.execute(  # ambil seluruh kolom riwayat sensor terurut dari paling lama
                "SELECT ts_utc, device_id, seq, temp, hum, ldr, ldr_adc, lv_h, lv_l, "  # kolom bagian pertama
                "dht_error, led_merah, led_kuning, buzzer, sumber FROM sensor_log ORDER BY id ASC"  # kolom bagian kedua dan pengurutan
            ).fetchall()  # ambil semua baris
        finally:  # pastikan koneksi selalu ditutup
            conn.close()  # tutup koneksi SQLite
    buf = io.StringIO()  # buat buffer teks di memori untuk menyusun CSV
    writer = csv.writer(buf)  # inisialisasi penulis CSV pada buffer
    writer.writerow(  # tulis baris header kolom CSV
        ["ts_utc", "device_id", "seq", "temp", "hum", "ldr", "ldr_adc",  # nama kolom pertama hingga ketujuh
         "lv_h", "lv_l", "dht_error", "led_merah", "led_kuning", "buzzer", "sumber"]  # nama kolom kedelapan hingga keempat belas
    )
    for r in rows:  # iterasi tiap baris hasil query
        writer.writerow(list(r))  # tulis isi baris ke buffer CSV
    resp = Response(buf.getvalue(), mimetype="text/csv; charset=utf-8")  # buat respons HTTP bertipe text/csv
    resp.headers["Content-Disposition"] = "attachment; filename=riwayat_smart_bookshelf.csv"  # picu unduhan file bernama riwayat_smart_bookshelf.csv
    return no_store(resp)  # kembalikan respons CSV tanpa cache


@app.get("/rejected")  # mendaftarkan endpoint GET /rejected untuk melihat daftar paket yang ditolak
def rejected():  # mengambil 20 entri terbaru dari tabel rejected_log
    with DB_LOCK:  # kunci akses database saat membaca tabel rejected_log
        conn = get_conn()  # buka koneksi SQLite
        try:  # jalankan query dalam blok try-finally
            rows = conn.execute(  # ambil 20 log penolakan terbaru
                "SELECT ts_utc, device_id, alasan, payload FROM rejected_log ORDER BY id DESC LIMIT 20"  # query 20 baris terbaru
            ).fetchall()  # ambil semua baris hasil
        finally:  # pastikan koneksi selalu ditutup
            conn.close()  # tutup koneksi SQLite
    return no_store(jsonify(count=len(rows), items=[dict(r) for r in rows]))  # kembalikan daftar paket ditolak dalam JSON


@app.get("/comm_log")  # mendaftarkan endpoint GET /comm_log untuk memantau log komunikasi perangkat
def comm_log():  # mengambil 50 entri terbaru dari tabel comm_log
    with DB_LOCK:  # kunci akses database saat membaca tabel comm_log
        conn = get_conn()  # buka koneksi SQLite
        try:  # jalankan query dalam blok try-finally
            rows = conn.execute(  # ambil 50 catatan komunikasi terbaru
                "SELECT ts_lokal, ts_utc, device_id, arah, aksi, seq_info, http_status, status, latency_ms, ringkasan "  # kolom log komunikasi
                "FROM comm_log ORDER BY id DESC LIMIT 50"  # urut terbaru dibatasi 50 baris
            ).fetchall()  # ambil semua baris hasil
        finally:  # pastikan koneksi selalu ditutup
            conn.close()  # tutup koneksi SQLite
    return no_store(jsonify(count=len(rows), items=[dict(r) for r in rows]))  # kembalikan daftar log komunikasi dalam JSON


@app.get("/comm_log.csv")  # mendaftarkan endpoint GET /comm_log.csv untuk mengunduh log komunikasi sebagai CSV
def comm_log_csv():  # mengekspor seluruh isi tabel comm_log menjadi file CSV unduhan
    with DB_LOCK:  # kunci akses database saat membaca seluruh tabel comm_log
        conn = get_conn()  # buka koneksi SQLite
        try:  # jalankan query ekspor dalam blok try-finally
            rows = conn.execute(  # ambil seluruh baris log komunikasi urut dari awal
                "SELECT ts_lokal, ts_utc, device_id, arah, aksi, seq_info, http_status, status, latency_ms, ringkasan "  # kolom log komunikasi
                "FROM comm_log ORDER BY id ASC"  # urutkan kronologis berdasarkan id naik
            ).fetchall()  # ambil semua baris
        finally:  # pastikan koneksi selalu ditutup
            conn.close()  # tutup koneksi SQLite
    buf = io.StringIO()  # buat buffer teks di memori untuk CSV
    writer = csv.writer(buf)  # inisialisasi penulis CSV
    writer.writerow(  # tulis header kolom CSV log komunikasi
        ["ts_lokal", "ts_utc", "device_id", "arah", "aksi", "seq_info", "http_status", "status", "latency_ms", "ringkasan"]  # daftar nama kolom
    )
    for r in rows:  # iterasi setiap baris log komunikasi
        writer.writerow(list(r))  # tulis baris ke buffer CSV
    resp = Response(buf.getvalue(), mimetype="text/csv; charset=utf-8")  # buat respons HTTP bertipe CSV
    resp.headers["Content-Disposition"] = "attachment; filename=log_komunikasi_smart_bookshelf.csv"  # atur nama file unduhan
    return no_store(resp)  # kembalikan respons CSV tanpa cache


# ---------------- Panel kontrol simulasi ----------------
# Template HTML/CSS/JS lengkap untuk halaman panel kontrol simulasi (/sim):
# menyediakan slider suhu/kelembapan/cahaya, skenario cepat, simulasi gangguan, uji validasi /api/ingest, dan indikator aktuator.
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


@app.get("/sim")  # mendaftarkan rute GET /sim untuk menampilkan panel kontrol simulasi
def sim_page():  # menyajikan halaman panel simulasi jika server berjalan di mode sim
    if MODE != "sim":  # tolak akses jika server berjalan di mode ESP32
        return "Panel simulasi hanya aktif pada mode --sim.", 404  # kembalikan pesan dan status 404
    return Response(SIM_PAGE, mimetype="text/html")  # kirim HTML panel simulasi


@app.get("/sim/state")  # mendaftarkan rute GET /sim/state untuk membaca nilai simulasi saat ini
def sim_state():  # mengembalikan isi kamus SIM dalam format JSON
    return no_store(jsonify(SIM))  # kirim state simulasi tanpa cache


@app.post("/sim/set")  # mendaftarkan rute POST /sim/set untuk memperbarui parameter simulasi
def sim_set():  # mengubah nilai sensor atau flag gangguan pada kamus SIM
    if MODE != "sim":  # tolak perubahan simulasi jika bukan di mode sim
        return jsonify(error="bukan mode simulasi"), 404  # kembalikan error 404
    body = request.get_json(silent=True) or {}  # ambil body JSON atau kamus kosong jika tidak ada
    for k, (lo, hi) in {"temp": (0, 60), "hum": (0, 100), "ldr": (0, 100)}.items():  # iterasi parameter numerik beserta rentangnya
        if k in body:  # jika parameter numerik dikirim dalam body
            SIM[k] = clamp(float(body[k]), lo, hi)  # jepit nilai ke rentang aman lalu simpan ke SIM
    for k in ("auto", "dht_error", "putus", "muted"):  # iterasi daftar flag boolean simulasi
        if k in body:  # jika flag dikirim dalam body
            SIM[k] = bool(body[k])  # konversi ke boolean lalu simpan ke SIM
    return jsonify(SIM)  # kembalikan state SIM terbaru sebagai JSON


init_db()  # pastikan skema database sudah siap saat modul dimuat

if __name__ == "__main__":  # jalankan blok berikut hanya saat file dieksekusi langsung
    ap = argparse.ArgumentParser(description="Dashboard Smart Bookshelf")  # buat parser argumen CLI
    g = ap.add_mutually_exclusive_group()  # buat grup argumen agar --sim dan --esp tidak dipakai bersamaan
    g.add_argument("--sim", action="store_true", help="pakai data simulasi (default)")  # tambahkan opsi mode simulasi
    g.add_argument("--esp", metavar="IP", help="ambil data dari ESP32, mis. 10.231.57.58")  # tambahkan opsi mode ESP32 dengan IP
    ap.add_argument("--port", type=int, default=5000)  # tambahkan opsi port server HTTP (default 5000)
    a = ap.parse_args()  # urai seluruh argumen yang diberikan pengguna
    if a.esp:  # jika pengguna memilih mode ESP32 dengan menyertakan IP
        MODE, ESP_IP = "esp", a.esp.replace("http://", "").strip("/")  # aktifkan mode esp dan bersihkan format IP
        start_poller()  # mulai thread poller latar belakang ke ESP32
        print(f"Mode ESP32: polling http://{ESP_IP}/data tiap 2 detik -> http://localhost:{a.port}")  # tampilkan info mode ESP32 di konsol
    else:  # jika berjalan pada mode simulasi (default)
        print("Mode simulasi. Panel kontrol: http://localhost:%d/sim" % a.port)  # tampilkan URL panel simulasi di konsol
    app.run(host="0.0.0.0", port=a.port, threaded=True)  # jalankan server web Flask agar bisa diakses jaringan lokal
