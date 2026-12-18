# Smart Bookshelf

**Sistem Pemantauan dan Peringatan Dini Rak Buku Berbasis Pervasive Computing untuk Preservasi Koleksi Buku**

Tugas Besar Pengganti UAS Mata Kuliah *Pervasive Computing*, Program Studi Teknik Informatika, Institut Teknologi Sumatera (ITERA), 2026.  
Dosen Pengampu: Arkham Zahri Rakhman.

## Apa yang Sudah Dilakukan

1. **Node Edge ESP32 (`esp32_sensor_v2/esp32_sensor_v2.ino`)**
   * Membaca sensor DHT22 (suhu dan kelembapan) serta sensor LDR (rata-rata 16 kali ADC 12-bit) dengan konversi logaritmik dua tahap ke skala lux dan persentase.
   * Menerapkan mekanisme **histeresis 2 %** di ambang bahaya kelembapan (`> 60 %` masuk bahaya, `< 58 %` kembali normal) agar status tidak berkedip di sekitar garis batas.
   * Mengendalikan indikator lokal secara tenang: LED merah dan kuning menggunakan peredupan PWM (31 % siang hari, 11 % malam hari), buzzer memakai jeda tenang 30 menit, tombol `/mute` menyenyapkan buzzer selama 1 jam, serta **Mode Malam** otomatis membungkam buzzer saat ruangan gelap (`< 5 %`).
   * Menyimpan kredensial WiFi, API Key, dan kata sandi OTA di flash NVS ESP32 (`Preferences.h`) melalui **Setup Portal** (`SmartBookshelf-Setup` di `192.168.4.1`) tanpa password hardcoded di kode sumber.
   * Menyediakan **ring buffer RAM (120 sampel)** saat koneksi WiFi terputus dan mengirim ulang secara terjamin melalui protokol **2-Step ACK** (`POST /api/buffer_ack`).

2. **Server Pendamping Flask dan Basis Data Lokal (`app.py`, `dashboard.html`, `fyi.html`)**
   * Mengambil pembacaan langsung dari ESP32 (`--esp`) maupun mode simulasi (`--sim`) serta menampilkan dashboard pemantauan real-time di browser.
   * Menyimpan riwayat pengukuran (`sensor_log`) dan catatan komunikasi (`comm_log`) ke SQLite lokal (`riwayat.db`), lengkap dengan validasi rentang sensor serta pencatatan data tidak valid ke `rejected_log`.
   * Melindungi endpoint kontrol dan ingest menggunakan header `X-API-Key` (`SMART_BOOKSHELF_API_KEY`) serta rate limiter per IP.
   * Menyediakan fitur unduh riwayat data dan log komunikasi dalam format CSV.

3. **Pengujian Nyata dan Verifikasi Kalibrasi**
   * **Pemantauan lapangan 13,23 jam:** tercatat 4.301 sampel nyata pada node `rak-CCE702`, 16 dari 16 paket *offline recovery* 2-Step ACK berhasil dipulihkan (1.209 sampel), 819 sampel tertahan stabil oleh histeresis 2 %, dan 2.256 sampel menjalankan Mode Malam otomatis.
   * **Verifikasi 4 titik terhadap alat pembanding:** menghasilkan MAE suhu **0,48 °C** (dalam toleransi datasheet ±0,5 °C) dan MAE kelembapan **4,3 % RH** (dalam batas maksimum datasheet ±5 % RH), sehingga sensor dikategorikan **Tolerable** dan layak digunakan apa adanya.

## Struktur Berkas

* `esp32_sensor_v2/esp32_sensor_v2.ino` : Firmware node edge ESP32 lengkap dengan komentar penjelasan per baris.
* `app.py` : Server Flask pengumpul data, penyimpan SQLite, validasi, dan API lokal.
* `dashboard.html` : Antarmuka web pemantauan kondisi rak buku, grafik 24 jam, dan log komunikasi.
* `fyi.html` : Halaman informasi ambang batas preservasi buku dan panduan indikator.

## Cara Menjalankan Singkat

1. Pasang dependensi Python:
   ```cmd
   pip install flask requests
   ```
2. Atur API Key melalui environment variable di Command Prompt Windows (ganti sesuai kunci pada Setup Portal ESP32):
   ```cmd
   set SMART_BOOKSHELF_API_KEY=<isi_kunci_api>
   ```
3. Jalankan server pendamping:
   ```cmd
   python app.py --esp <IP_ESP32>
   ```
   Gunakan mode cadangan simulasi jika tanpa perangkat keras:
   ```cmd
   python app.py --sim
   ```
4. Buka dashboard di browser pada alamat `http://127.0.0.1:5000`.

## Video Demonstrasi

* Tautan YouTube: https://youtu.be/KtzJGR4IM-4?is=RMFvHHl_puSBNAOC

## Tim Pengembang (Kelompok 1)

| NIM | Nama | Peran Utama |
| :--- | :--- | :--- |
| `123140097` | Ibrahim Budi Satria | Perancangan Hardware dan Integrasi Rak |
| `123140102` | Ardiansyah Fernando | Pengembangan Firmware ESP32, Backend, dan Proposal |
| `123140105` | Ariq Ramadhinov Ronny | Dukungan Instalasi Hardware, Kalibrasi, dan Pengujian |
| `123140138` | Yudhistira Novianto Kurniawan | Desain UI/UX, Visualisasi Data, dan Publikasi |
