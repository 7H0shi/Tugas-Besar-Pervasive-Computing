#include <WiFi.h>        // Pustaka untuk koneksi WiFi pada ESP32
#include <WebServer.h>   // Pustaka untuk menjalankan server HTTP lokal
#include <ArduinoOTA.h>  // Pustaka untuk pembaruan firmware lewat WiFi (OTA)
#include <Preferences.h> // Pustaka untuk menyimpan data konfigurasi ke flash NVS
#include <DHT.h>         // Pustaka untuk membaca sensor suhu dan kelembapan DHT22
#include <math.h>        // Pustaka fungsi matematika seperti log10 dan pow

// ====== PENGATURAN WIFI, SETUP PORTAL & KEAMANAN ======
#define DHTPIN 4   // Pin GPIO 4 yang terhubung ke pin data sensor DHT22
#define PIN_LDR 34 // Pin analog GPIO 34 (ADC1) yang membaca tegangan sensor cahaya LDR

const char* hostName      = "esp32-sensor";         // nama di Port Arduino IDE & alamat .local
const char* AP_SETUP_SSID = "SmartBookshelf-Setup"; // WiFi sementara saat Setup Portal aktif (http://192.168.4.1)
const int   PIN_TOMBOL_BOOT = 0;                    // Tombol BOOT bawaan papan ESP32: tahan 3 detik untuk ganti WiFi/API Key
const bool  TELNET_AKTIF    = false;                // Matikan port 23 saat pemakaian normal agar tidak terbuka tanpa login

// ID unik perangkat: awalnya "rak-01", lalu di setup() otomatis digabung dengan MAC Address chip ESP32
// Tujuannya supaya jika ada lebih dari 1 rak memakai kode sama, ID perangkat tidak pernah duplikat
String deviceId = "rak-01"; // Nilai awal ID perangkat sebelum digabung dengan MAC Address

// Kredensial disimpan di memori flash internal ESP32 (Preferences), jadi TIDAK ada password di source code
Preferences prefs;             // Objek Preferences untuk membaca dan menulis konfigurasi di NVS
String wifiSsid = "";          // Menyimpan nama jaringan WiFi (SSID) dari flash
String wifiPass = "";          // Menyimpan kata sandi WiFi dari flash
String apiKey   = "";          // Menyimpan kunci API untuk otentikasi endpoint POST
String otaPass  = "";          // Menyimpan kata sandi opsional untuk unggah OTA
bool setupMode  = false;       // Penanda apakah ESP32 sedang berada dalam mode Setup Portal AP
unsigned long bootTekanMulai = 0; // Waktu mulai tombol BOOT ditekan (ms) untuk deteksi tahan 3 detik

// ====== KALIBRASI LDR SKALA LOGARITMIK ======
// Dikalibrasi dari pengukuran nyata:
// 0 - 1.0 lux = ADC 3840 - 3853 (rata-rata 3850 -> 0.0 %)
// 5.0 lux     = ADC ~2500 (21.3 %)
// 50 lux      = ADC 1070 - 1085 (rata-rata 1078 -> 52.2 %)
// ~1900 lux   = ADC ~0 (100.0 %)
const int ADC_GELAP  = 3850; // Nilai rata-rata ADC saat kondisi gelap (0 sampai 1 lux)
const int ADC_TERANG = 0;    // Nilai batas bawah ADC saat cahaya sangat terang

// Ambang batas cahaya dalam skala persentase logaritmik
const float LDR_PERSEN_50LUX  = 52.2;   // batas aman (50 lux)
const float LDR_PERSEN_300LUX = 76.0;   // batas bahaya (300 lux)
const bool  LDR_TERKALIBRASI  = true;   // Penanda bahwa persentase LDR sudah dikalibrasi terhadap lux

// ====== AKTUATOR (LED dan buzzer) ======
// Pin di sisi kiri/bawah papan ESP32. LED memakai PWM agar kecerahan bisa diredupkan di malam hari.
#define PIN_LED_MERAH  26   // kelembapan: mati (aman), nyala (waspada), denyut tenang (bahaya), kedip ganda (DHT error)
#define PIN_LED_KUNING 25   // cahaya: mati (aman), nyala terus (waspada), kedip cepat (bahaya)
#define PIN_BUZZER     27   // buzzer aktif 2 pin: cukup diberi HIGH/LOW (tidak pakai PWM)
const bool BUZZER_AKTIF = true;   // false = matikan seluruh suara buzzer, LED tetap bekerja

// Pengaturan kecerahan LED via PWM (rentang 0 = mati sampai 255 = terang penuh)
// Tujuannya supaya LED indikator tidak menyilaukan mata di rak buku atau kamar tidur
const int LED_PWM_SIANG = 80;     // ~31 % kecerahan saat ruangan terang: jelas terlihat tanpa silau
const int LED_PWM_MALAM = 28;     // ~11 % kecerahan sangat lembut saat lampu kamar padam

// Batas cahaya untuk Mode Malam otomatis (memakai sensor LDR yang sudah ada, tanpa sensor tambahan)
// Jika cahaya ruangan < 5 %, sistem menganggap kamar sedang gelap/tidur sehingga buzzer otomatis diam
const float BATAS_MALAM_PERSEN = 5.0; // Ambang persentase cahaya (< 5%) untuk mengaktifkan Mode Malam

// Sakelar Mode Demo vs Mode Harian (bisa juga diganti lewat web /mode?harian=1 atau /mode?demo=1)
// true  = Mode Demo (UAS): pengingat cahaya tiap 15 detik dan langsung bunyi di bacaan bahaya pertama
// false = Mode Harian: pengingat cahaya tiap 5 menit dan harus bertahan 10 detik berturut-turut agar tidak kaget saat orang lewat
bool modeDemo = true; // Status awal mode operasi: true untuk demo, false untuk harian
const unsigned long BUZZER_CAHAYA_DEMO_MS   = 15000;   // 15 detik untuk demonstrasi cepat saat presentasi
const unsigned long BUZZER_CAHAYA_HARIAN_MS = 300000;  // 5 menit untuk pemakaian harian agar tidak berisik
const int TAHAN_DEMO_SIKLUS                 = 1;       // 1x bacaan (2 detik) langsung bunyi saat demo
const int TAHAN_HARIAN_SIKLUS               = 5;       // harus bahaya 5x berturut-turut (10 detik) baru bunyi

// Pengaturan pola bunyi buzzer berbasis transisi & jeda tenang (dalam milidetik)
const unsigned long BUZZER_DURASI_MS          = 150;     // durasi tiap bip singkat 0,15 detik agar tidak mengagetkan
const unsigned long BUZZER_JEDA_ANTARBIP_MS   = 150;     // jeda singkat antara bip ke-1 dan ke-2
const unsigned long BUZZER_LEMBAP_COOLDOWN_MS = 1800000; // jeda tenang 30 menit untuk kelembapan (iklim tropis sering lembap lama)
const unsigned long MUTE_DURASI_MS            = 3600000; // durasi senyap 1 jam saat tombol /mute ditekan pengguna

// Batas kelembapan + histeresis 2 % (HARUS sama dengan nilai S.hlo, S.hhi di dashboard)
const float H_BAWAH      = 30.0;   // di bawah ini = bahaya (terlalu kering)
const float H_ATAS       = 55.0;   // di atas ini = waspada
const float H_BAHAYA     = 60.0;   // di atas ini = bahaya (risiko jamur)
const float H_HISTERESIS = 2.0;    // menjaga status tidak berosilasi di sekitar ambang batas

DHT dht(DHTPIN, DHT22);      // Inisialisasi objek sensor DHT22 pada pin DHTPIN
WebServer server(80);        // Inisialisasi objek web server HTTP pada port 80
WiFiServer telnetServer(23); // Inisialisasi server Telnet pada port 23 untuk log jarak jauh
WiFiClient telnetClient;     // Objek klien Telnet yang sedang terhubung

float lastT = NAN, lastH = NAN; // Nilai pembacaan suhu dan kelembapan terakhir (NAN jika gagal baca)
int lastLdr = 0;                // Nilai pembacaan ADC LDR rata-rata terakhir (0..4095)
float lastLdrPersen = 0.0;      // Nilai persentase cahaya hasil konversi logaritmik terakhir
unsigned long lastRead = 0;     // Penanda waktu millis() pembacaan sensor terakhir
unsigned long lastReconnect = 0; // Penanda waktu millis() percobaan sambung ulang WiFi terakhir
bool netStarted = false;        // Penanda apakah layanan jaringan (OTA dan server web) sudah dimulai

// Status aktuator & antrean bip non-blocking
int lvLembap = 0, lvCahaya = 0;          // 0 aman, 1 waspada, 2 bahaya
int prevLvLembap = 0, prevLvCahaya = 0;  // Menyimpan level kelembapan dan cahaya dari siklus sebelumnya
bool dhtError = false;                   // True jika pembacaan suhu atau kelembapan DHT22 gagal (NaN)
bool merahLogis = false, kuningLogis = false, buzzerLogis = false; // Status logis indikator untuk laporan JSON dan buffer

int sisaBip = 0;                   // Jumlah bip buzzer yang masih tersisa dalam antrean
bool bipSedangNyala = false;       // True saat buzzer sedang aktif berbunyi dalam durasi satu bip
unsigned long bipTimer = 0;        // Penanda waktu millis() untuk mengatur durasi nyala dan jeda bip
unsigned long lastBuzzerCahaya = 0; // Waktu terakhir buzzer berbunyi karena bahaya cahaya
unsigned long lastBuzzerLembap = 0; // Waktu terakhir buzzer berbunyi karena bahaya kelembapan
bool lembapPernahBunyi = false;    // Penanda apakah peringatan awal bahaya kelembapan sudah berbunyi
bool cahayaSudahBunyi = false;     // Penanda apakah peringatan awal bahaya cahaya sudah berbunyi
int tahanLembap = 0;            // menghitung berapa siklus berturut-turut kelembapan berada di level Bahaya
int tahanCahaya = 0;            // menghitung berapa siklus berturut-turut cahaya berada di level Bahaya
bool modeMalam = false;         // true bila ruangan gelap (< BATAS_MALAM_PERSEN), otomatis meredupkan LED & membisukan buzzer
unsigned long muteSampai = 0;   // Batas waktu millis() hingga mode senyap buzzer (/mute) berakhir

String ujiMode = "";                      // uji manual: merah, kuning, buzzer, semua
unsigned long ujiSampai = 0;              // Batas waktu millis() selesainya mode uji manual aktuator

// Identitas paket & ring buffer offline di RAM (120 sampel = ~20 menit tiap 10 detik)
unsigned long seqCounter = 0;    // Penghitung nomor urut sampel pembacaan sensor sejak boot
unsigned long lastClientFetch = 0; // Waktu millis() terakhir kali klien mengambil data (/data atau /buffer)
const int BUF_KAPASITAS = 120;   // Kapasitas maksimal ring buffer offline di RAM (120 sampel)
// Struktur data untuk menyimpan satu sampel kondisi sensor dan aktuator saat offline
struct SampelBuf {
  unsigned long seq;     // Nomor urut sampel
  unsigned long uptime;  // Waktu aktif perangkat dalam detik
  float temp;            // Nilai suhu terakhir (Celsius)
  float hum;             // Nilai kelembapan terakhir (%)
  float ldr;             // Nilai persentase cahaya terakhir (%)
  int ldr_adc;           // Nilai mentah ADC LDR
  int lv_h;              // Level status kelembapan (0, 1, 2)
  int lv_l;              // Level status cahaya (0, 1, 2)
  bool dht_error;        // Status kegagalan baca sensor DHT22
  bool led_merah;        // Status logis LED merah
  bool led_kuning;       // Status logis LED kuning
  bool buzzer;           // Status logis buzzer
}; // Akhir definisi struct SampelBuf
SampelBuf bufOffline[BUF_KAPASITAS]; // Array ring buffer di RAM untuk menyimpan sampel saat offline
int bufHead = 0;       // indeks paling tua
int bufCount = 0;      // jumlah sampel tersimpan
unsigned long lastBufSave = 0; // Waktu millis() terakhir kali sampel disimpan ke ring buffer

// Dashboard (halaman utama "/") dan halaman penjelasan ("/fyi")
// Simpan halaman HTML dashboard utama (HTML/CSS/JS) di memori flash PROGMEM agar tidak memakan RAM
const char INDEX_HTML[] PROGMEM = R"rawliteral(<!DOCTYPE html>
<html lang="id">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1, viewport-fit=cover">
<title>Monitor rak buku ESP32</title>
<style>
:root{--bg:#F5F6F8;--ink:#1A2230;--mute:#566274;--line:#C9D0DA;--err:#B3261E;
--tb:#FBE2DA;--ta:#B8321F;--hb:#DAE9F7;--ha:#1B67A8;--lb:#F6E9BC;--la:#8A5F00;color-scheme:light;
box-sizing:border-box;padding-top:env(safe-area-inset-top,0px);padding-bottom:env(safe-area-inset-bottom,0px)}
@media (prefers-color-scheme:dark){:root:not([data-theme="light"]){--bg:#0F1318;--ink:#ECEFF3;--mute:#9AA6B6;--line:#2B3441;--err:#FF9A90;
--tb:#35201D;--ta:#FF8E78;--hb:#16293A;--ha:#72BBF4;--lb:#30290F;--la:#F2C54F;color-scheme:dark}}
:root[data-theme="dark"]{--bg:#0F1318;--ink:#ECEFF3;--mute:#9AA6B6;--line:#2B3441;--err:#FF9A90;
--tb:#35201D;--ta:#FF8E78;--hb:#16293A;--ha:#72BBF4;--lb:#30290F;--la:#F2C54F;color-scheme:dark}
html{scroll-padding-top:env(safe-area-inset-top,0px)}
*{box-sizing:border-box}
[hidden]{display:none!important}
body{margin:0;background:var(--bg);color:var(--ink);font:400 16px/1.5 Archivo,system-ui,sans-serif}
a{color:var(--ha)}
.in{padding-inline:max(20px,calc((100% - 1040px)/2))}
header{display:flex;flex-wrap:wrap;align-items:flex-end;justify-content:space-between;gap:14px;padding-block:28px 22px}
h1{font:800 clamp(28px,5vw,40px)/1 Archivo,system-ui,sans-serif;font-stretch:80%;margin:0}
h2.t2{font:700 20px Archivo,sans-serif;font-stretch:85%;margin:0 0 6px}
#status{margin:6px 0 0;color:var(--mute);font-size:15px}
.seg{display:flex;border:1px solid var(--line);border-radius:8px;overflow:hidden}
button,select{font:600 14px Archivo,sans-serif;color:var(--ink);background:transparent;border:0;padding:8px 14px;cursor:pointer}
.seg button[aria-pressed="true"]{background:var(--ink);color:var(--bg)}
:focus-visible{outline:3px solid var(--ha);outline-offset:2px}
#banner,#alerts{margin:0 0 14px;padding:12px 16px;border:1px solid var(--line);border-left:5px solid var(--line)}
#banner{border-left-color:var(--err);display:flex;flex-wrap:wrap;gap:12px;align-items:center;justify-content:space-between}
#banner[hidden]{display:none}
#banner p{margin:0;max-width:62ch}
#alerts.on{border-left-color:var(--err)}
#alerts ul{margin:0;padding:0;list-style:none}
#alerts li+li{margin-top:6px}
#alerts p{margin:0;color:var(--mute)}
.bt{border:1px solid var(--ink);border-radius:8px}
.bt:disabled{opacity:.5;cursor:not-allowed}
.chan{display:grid;grid-template-columns:minmax(260px,340px) 1fr;gap:28px;padding-block:22px;align-items:center}
.t{background:var(--tb);--ac:var(--ta)}.h{background:var(--hb);--ac:var(--ha)}.l{background:var(--lb);--ac:var(--la)}
.chan.lv1,.chan.lv2{box-shadow:inset 6px 0 0 var(--err)}
.rd h2{font:600 16px Archivo,sans-serif;margin:0;color:var(--ac)}
.rd small{font-weight:400;color:var(--mute);margin-left:6px}
.v{margin:0;line-height:1;display:flex;align-items:baseline;gap:6px}
.v b{font:800 clamp(72px,12vw,120px)/1 Archivo,sans-serif;font-stretch:75%;letter-spacing:-.02em;font-variant-numeric:tabular-nums}
.v span{font-size:24px;font-weight:500;color:var(--mute)}
.s{margin:2px 0 0;font-weight:700;font-size:20px;color:var(--ac)}
.lv1 .s,.lv2 .s,.s.err{color:var(--err)}
.s.err{font-size:15px;font-weight:600;max-width:34ch}
.m{margin:4px 0 0;font-size:14px;color:var(--mute);min-height:21px}
.stale .v,.stale .ch{opacity:.45}
.ch{position:relative;height:150px}
.ch svg{width:100%;height:120px;display:block;overflow:visible}
.ch path{fill:none;stroke:var(--ac);stroke-width:3;stroke-linejoin:round;stroke-linecap:round;vector-effect:non-scaling-stroke}
.ch rect{fill:var(--ac);opacity:.16}
.ch line{stroke:var(--ink);stroke-width:1.5;stroke-dasharray:6 5;vector-effect:non-scaling-stroke;opacity:.55}
.end{position:absolute;right:-6px;width:12px;height:12px;margin-top:-6px;border-radius:50%;background:var(--ac);border:2px solid var(--bg)}
.cap{position:absolute;left:0;bottom:0;margin:0;font-size:13px;color:var(--mute)}
.ax{display:grid;grid-template-columns:minmax(260px,340px) 1fr;gap:28px;padding-block:8px;color:var(--mute);font-size:13px}
.ax div{display:flex;justify-content:space-between}
.set{padding-block:24px 4px}
.lim{margin:10px 0 0;padding-left:18px;font-size:15px}
.set p{margin:0;color:var(--mute);font-size:14px;max-width:72ch}
.fields{display:grid;grid-template-columns:repeat(auto-fit,minmax(170px,1fr));gap:12px;margin:14px 0}
label.f{display:flex;flex-direction:column;gap:4px;font-size:14px;color:var(--mute)}
input[type=number],input[type=text]{font:600 16px Archivo,sans-serif;padding:8px 10px;border:1px solid var(--line);border-radius:8px;background:var(--bg);color:var(--ink);width:100%}
#log{margin:8px 0 0;padding:0;list-style:none;font-variant-numeric:tabular-nums}
#log li{padding:6px 0;border-top:1px solid var(--line);font-size:15px}
footer{padding-block:22px 36px;display:flex;flex-wrap:wrap;gap:12px 24px;align-items:center;color:var(--mute);font-size:14px}
footer select{border:1px solid var(--line);border-radius:8px;background:var(--bg)}
footer p{margin:0}
.act{display:flex;flex-wrap:wrap;gap:8px 22px;align-items:center;margin:0 0 14px;padding:10px 16px;border:1px solid var(--line);font-size:14px;color:var(--mute)}
.act b{color:var(--ink)}
.act .bt{margin-left:auto}
.dot{display:inline-block;width:14px;height:14px;border-radius:50%;border:2px solid var(--line);margin-right:6px;vertical-align:-2px}
.dot.r.on{background:#D93025;border-color:#D93025}.dot.y.on{background:#F2C54F;border-color:#F2C54F}.dot.b.on{background:var(--ink);border-color:var(--ink)}
@media (max-width:720px){.chan,.ax{grid-template-columns:1fr;gap:10px}.ax>span{display:none}.ch{height:140px}.act .bt{margin-left:0}}
@media (prefers-reduced-motion:reduce){*{transition:none!important}}
</style>
</head>
<body>
<header class="in">
  <div><h1>Monitor rak buku</h1><p id="status" role="status" aria-live="polite"></p></div>
  <div class="seg" role="group" aria-label="Tema tampilan">
    <button data-th="auto" aria-pressed="true">Otomatis</button>
    <button data-th="light" aria-pressed="false">Terang</button>
    <button data-th="dark" aria-pressed="false">Gelap</button>
  </div>
</header>
<div class="in"><div id="banner" role="alert" hidden><p id="btxt"></p><button id="retry" class="bt">Coba lagi</button></div>
<section id="alerts" aria-live="polite"></section><section id="act" class="act" hidden aria-live="polite"><b>Indikator rak</b><span><i class="dot r" id="a-r"></i>LED merah (kelembapan)</span><span><i class="dot y" id="a-y"></i>LED kuning (cahaya)</span><span><i class="dot b" id="a-b"></i>Buzzer (bahaya)</span><button id="muteBtn" class="bt" type="button">Senyapkan buzzer 1 jam</button></section></div>
<main id="chans"></main>
<div class="ax in"><span></span><div><span>2 menit lalu</span><span>sekarang</span></div></div>

<section class="set in">
  <h2 class="t2">Batas penyimpanan buku</h2>
  <p>Batas ini tetap dan mengacu pada Library of Congress serta rujukan perpustakaan di Indonesia. <a href="/fyi">Baca penjelasan tiap kondisi</a>.</p>
  <ul class="lim">
    <li>Suhu: ideal sampai 21 °C (LoC), dapat diterima sampai 24 °C (rujukan perpustakaan Indonesia)</li>
    <li id="lim-h">Kelembapan: 30–55 %. Bahaya di bawah 30 % atau di atas 60 % (histeresis 2 %)</li>
    <li id="lim-l">Cahaya: aman sampai sekitar 50 lux (52,2 %), bahaya di atas sekitar 300 lux (76,0 %) pada skala logaritmik</li>
  </ul>
</section>

<section class="set in">
  <h2 class="t2">Riwayat peringatan</h2>
  <ul id="log" aria-live="polite"></ul>
</section>

<footer class="in">
  <div id="addrBox" style="display:flex;gap:10px;align-items:center;flex-wrap:wrap">
    <label for="addr">Alamat ESP32</label>
    <input type="text" id="addr" placeholder="mis. 192.168.1.20" style="width:210px">
    <button id="conn" class="bt">Hubungkan</button>
  </div>
  <p>Data dibaca dari ESP32 (/data) setiap 2 detik.</p>
</footer>

<script>
const $=id=>document.getElementById(id);
const N=60, W=600, H=120;
const fmt=(v,d)=>v.toLocaleString('id-ID',{minimumFractionDigits:d,maximumFractionDigits:d});
const S={tmax:21,tlim:24,hlo:30,hhi:55,hbahaya:60,l1:52.2,l2:76.0,lcal:true};

const CH=[
 {k:'t',name:'Suhu',sensor:'DHT22',unit:'°C',lo:0,hi:50,d:1},
 {k:'h',name:'Kelembapan',sensor:'DHT22',unit:'%',lo:0,hi:100,d:0},
 {k:'l',name:'Cahaya',sensor:'LDR',unit:'%',lo:0,hi:100,d:1}
];
const DHTMSG='DHT22 tidak terbaca. Periksa kabel data dan catu daya sensor, lalu nyalakan ulang ESP32.';

function evalv(k,v){
  if(k==='t')return v>S.tlim?{lv:1,tx:'Di atas batas '+fmt(S.tlim,0)+' °C'}:v>S.tmax?{lv:0,tx:'Dapat diterima'}:{lv:0,tx:'Sesuai'};
  if(k==='h'){
    if(v<S.hlo)return {lv:2,tx:'Terlalu kering, risiko melengkung'};
    if(v>Math.max(S.hbahaya,S.hhi))return {lv:2,tx:'Risiko jamur dan melengkung'};
    if(v>S.hhi)return {lv:1,tx:'Di atas batas '+S.hhi+' %'};
    return {lv:0,tx:'Sesuai'};
  }
  return v>S.l2?{lv:2,tx:'Terlalu terang, risiko menguning cepat'}:v>S.l1?{lv:1,tx:'Di atas batas penyimpanan'}:{lv:0,tx:'Aman'};
}
const capOf={
 t:()=>'Ideal sampai '+fmt(S.tmax,0)+' °C · garis putus-putus: '+fmt(S.tlim,0)+' °C',
 h:()=>'Zona aman: '+S.hlo+'–'+S.hhi+' % · garis putus-putus: '+S.hbahaya+' %',
 l:()=>S.lcal?'Aman sampai '+fmt(S.l1,1)+' % (±50 lux) · garis putus-putus: '+fmt(S.l2,1)+' % (±300 lux)':'Batas '+fmt(S.l1,1)+' % dan '+fmt(S.l2,1)+' % masih perkiraan, belum dikalibrasi ke lux'
};

const hist={t:[],h:[],l:[]}, lim={t:[Infinity,-Infinity],h:[Infinity,-Infinity],l:[Infinity,-Infinity]};
const prevLv={t:0,h:0,l:0}, events=[];
let cur={t:21.5,h:54,l:25.0}, mode='loading', lastOk=null, got=false, fails=0, busy=false, API='', devId='', bufN=0;
const clamp=(v,a,b)=>Math.min(b,Math.max(a,v));
const yOf=(c,v)=>H-8-((clamp(v,c.lo,c.hi)-c.lo)/(c.hi-c.lo))*(H-16);
const clock=()=>new Date().toLocaleTimeString('id-ID');
const byK=k=>CH.find(c=>c.k===k);

$('chans').innerHTML=CH.map(c=>`<section class="chan in ${c.k}" id="c-${c.k}">
 <div class="rd"><h2>${c.name}<small>${c.sensor}</small></h2>
  <p class="v"><b id="v-${c.k}">–</b><span>${c.unit}</span></p>
  <p class="s" id="s-${c.k}"></p><p class="m" id="m-${c.k}"></p></div>
 <div class="ch"><svg viewBox="0 0 ${W} ${H}" preserveAspectRatio="none" aria-hidden="true">
  <rect id="z-${c.k}" x="0" width="${W}"/><line id="b-${c.k}" x1="0" x2="${W}"/><path id="p-${c.k}" d=""/></svg>
  <i class="end" id="e-${c.k}" hidden></i><p class="cap" id="cap-${c.k}"></p></div>
</section>`).join('');

function zones(){
  const t=byK('t'),h=byK('h'),l=byK('l'),bot=H-8;
  const set=(id,o)=>{const e=$(id);for(const a in o)e.setAttribute(a,o[a]);};
  set('z-t',{y:yOf(t,S.tmax),height:bot-yOf(t,S.tmax)});
  set('b-t',{y1:yOf(t,S.tlim),y2:yOf(t,S.tlim)});
  set('z-h',{y:yOf(h,S.hhi),height:Math.max(0,yOf(h,S.hlo)-yOf(h,S.hhi))});
  const y60=yOf(h,Math.max(S.hbahaya,S.hhi)); set('b-h',{y1:y60,y2:y60});
  set('z-l',{y:yOf(l,S.l1),height:bot-yOf(l,S.l1)});
  set('b-l',{y1:yOf(l,S.l2),y2:yOf(l,S.l2)});
  CH.forEach(c=>$('cap-'+c.k).textContent=capOf[c.k]());
  $('lim-h').textContent='Kelembapan: '+S.hlo+'–'+S.hhi+' %. Bahaya di bawah '+S.hlo+' % atau di atas '+S.hbahaya+' % (histeresis 2 %)';
  $('lim-l').textContent='Cahaya: aman sampai sekitar 50 lux ('+fmt(S.l1,1)+' %), bahaya di atas sekitar 300 lux ('+fmt(S.l2,1)+' %) pada skala logaritmik';
}

function draw(c){
  const a=hist[c.k]; let d='', pen=false, last=null;
  a.forEach((v,i)=>{
    if(v==null){pen=false;return}
    const x=W-(a.length-1-i)*(W/(N-1)), y=yOf(c,v);
    d+=(pen?'L':'M')+x.toFixed(1)+' '+y.toFixed(1)+' '; pen=true; last=y;
  });
  $('p-'+c.k).setAttribute('d',d);
  const e=$('e-'+c.k);
  e.hidden=last==null||mode==='loading';
  if(last!=null)e.style.top=last+'px';
}

function render(){
  zones();
  const stale=mode==='offline', active=[];
  CH.forEach(c=>{
    const k=c.k, sec=$('c-'+k), s=$('s-'+k), m=$('m-'+k), v=$('v-'+k);
    const broken=mode==='dht'&&k!=='l', live=mode==='normal'||(mode==='dht'&&!broken);
    const ev=evalv(k,cur[k]);
    sec.classList.toggle('stale',stale);
    sec.classList.remove('lv1','lv2');
    s.classList.remove('err');
    if(mode==='loading'){v.textContent='–';s.textContent='Menunggu pembacaan pertama…';m.textContent='';}
    else if(!got){v.textContent='–';s.textContent='Tidak ada data dari ESP32';m.textContent='';}
    else if(broken){v.textContent='–';s.textContent=DHTMSG;s.classList.add('err');m.textContent='';}
    else{
      v.textContent=fmt(cur[k],c.d);
      const pre=ev.lv===2?'Bahaya · ':ev.lv===1?'Waspada · ':'';
      s.textContent=pre+ev.tx+(stale?' (nilai terakhir)':'');
      const [lo,hi]=lim[k];
      m.textContent=stale?'Tidak ada pembaruan sejak '+lastOk:'Terendah '+fmt(lo,c.d)+' · Tertinggi '+fmt(hi,c.d)+' sesi ini';
      if(live&&ev.lv){sec.classList.add('lv'+ev.lv);active.push({c,ev});}
    }
    draw(c);
  });
  const st=$('status'), b=$('banner'), al=$('alerts');
  b.hidden=mode!=='offline';
  al.classList.toggle('on',active.length>0);
  if(mode==='offline')al.innerHTML='<p>Peringatan dijeda karena tidak ada data terbaru dari ESP32.</p>';
  else if(mode==='loading')al.innerHTML='<p>Peringatan aktif setelah pembacaan pertama masuk.</p>';
  else if(active.length)al.innerHTML='<ul>'+active.map(({c,ev})=>`<li><b>${ev.lv===2?'Bahaya':'Waspada'}</b> · ${c.name} ${fmt(cur[c.k],c.d)} ${c.unit}: ${ev.tx}.</li>`).join('')+'</ul>';
  else al.innerHTML='<p>Semua pembacaan yang tersedia masih dalam batas penyimpanan buku.</p>';
  const info=(devId?'Node '+devId+' · ':'')+(bufN>0?'buffer offline '+bufN+' sampel · ':'');
  if(mode==='loading')st.textContent='Menghubungkan ke ESP32…';
  else if(mode==='offline'){st.textContent='Terputus dari ESP32';$('btxt').textContent='Tidak ada data dari ESP32'+(lastOk?' sejak '+lastOk:'')+'. Pastikan ESP32 menyala dan satu jaringan WiFi dengan perangkat ini.';}
  else if(mode==='dht')st.textContent='Tersambung · '+info+'sensor DHT22 bermasalah, LDR normal';
  else st.textContent='Tersambung · '+info+'diperbarui '+lastOk;
  $('log').innerHTML=events.length?events.map(e=>'<li>'+e+'</li>').join(''):'<li>Belum ada peringatan sejak halaman dibuka.</li>';
}

function track(k,v){
  const c=byK(k), ev=evalv(k,v), p=prevLv[k];
  if(ev.lv===p)return;
  const t=clock();
  events.unshift(ev.lv===0?`${t} · ${c.name}: kembali sesuai (${fmt(v,c.d)} ${c.unit})`
    :`${t} · ${c.name}: ${ev.lv===2?'bahaya':'waspada'}, ${ev.tx.toLowerCase()} (${fmt(v,c.d)} ${c.unit})`);
  events.length=Math.min(events.length,6);
  prevLv[k]=ev.lv;
}

function ingest(d){
  fails=0; got=true;
  if(typeof d.h_lo==='number')S.hlo=d.h_lo;
  if(typeof d.h_hi==='number')S.hhi=d.h_hi;
  if(typeof d.h_bahaya==='number')S.hbahaya=d.h_bahaya;
  if(typeof d.l50==='number'&&typeof d.l300==='number'){S.l1=d.l50;S.l2=d.l300;}
  S.lcal=!!d.lcal;
  if(d.device_id)devId=d.device_id;
  bufN=(typeof d.buf_count==='number')?d.buf_count:0;
  const val={t:d.temp,h:d.hum,l:d.ldr};
  CH.forEach(c=>{
    const v=(typeof val[c.k]==='number')?val[c.k]:null;
    if(v!=null)cur[c.k]=v;
    hist[c.k].push(v); if(hist[c.k].length>N)hist[c.k].shift();
    if(v!=null){lim[c.k][0]=Math.min(lim[c.k][0],v);lim[c.k][1]=Math.max(lim[c.k][1],v);track(c.k,v);}
  });
  if(typeof d.led_merah==='boolean'){
    $('act').hidden=false;
    $('a-r').classList.toggle('on',d.led_merah);
    $('a-y').classList.toggle('on',d.led_kuning);
    $('a-b').classList.toggle('on',d.buzzer);
    $('muteBtn').textContent=d.buzzer_muted?'Aktifkan buzzer (sedang senyap)':'Senyapkan buzzer 1 jam';
    $('muteBtn').setAttribute('aria-pressed',d.buzzer_muted?'true':'false');
  }
  lastOk=clock();
  setMode(val.t==null||val.h==null?'dht':'normal');
}
function setMode(m){mode=m;render();}
async function poll(){
  if(busy)return; busy=true;
  try{
    if(location.protocol==='file:'&&!API)throw 0;
    const ctl=new AbortController(), to=setTimeout(()=>ctl.abort(),2500);
    const r=await fetch(API+'/data',{cache:'no-store',signal:ctl.signal});
    clearTimeout(to);
    if(!r.ok)throw 0;
    ingest(await r.json());
  }catch(err){
    fails++;
    if(fails>=3&&mode!=='offline')setMode('offline');
  }
  busy=false;
}
$('muteBtn').addEventListener('click',async ()=>{
  const b=$('muteBtn'); b.disabled=true;
  try{
    let k=''; try{k=sessionStorage.getItem('apiKey')||'';}catch(e){}
    let h=k?{'X-API-Key':k}:{};
    let r=await fetch(API+'/mute',{method:'POST',headers:h,cache:'no-store'});
    if(r.status===401){
      const inp=prompt('Masukkan API Key untuk membisukan buzzer:');
      if(inp!==null){
        try{sessionStorage.setItem('apiKey',inp.trim());}catch(e){}
        r=await fetch(API+'/mute',{method:'POST',headers:{'X-API-Key':inp.trim()},cache:'no-store'});
      }
    }
    if(r.ok)await poll();
  }catch(err){}
  b.disabled=false;
});
$('retry').addEventListener('click',async e=>{
  const b=e.target; b.disabled=true; b.textContent='Mencoba…';
  fails=0; await poll();
  b.disabled=false; b.textContent='Coba lagi';
});
if(location.protocol==='file:'){
  try{API=localStorage.getItem('esp')||'';}catch(err){}
  $('addr').value=API;
}else{$('addrBox').hidden=true;}
$('conn').addEventListener('click',()=>{
  let v=$('addr').value.trim(); if(!v)return;
  if(!/^https?:\/\//.test(v))v='http://'+v;
  API=v.replace(/\/$/,'');
  try{localStorage.setItem('esp',API)}catch(err){}
  fails=0; poll();
});

function applyTheme(t){
  const r=document.documentElement;
  if(t==='auto')r.removeAttribute('data-theme'); else r.setAttribute('data-theme',t);
  document.querySelectorAll('.seg button').forEach(b=>b.setAttribute('aria-pressed',b.dataset.th===t));
  try{localStorage.setItem('tema',t)}catch(e){}
}
document.querySelectorAll('.seg button').forEach(b=>b.addEventListener('click',()=>applyTheme(b.dataset.th)));
try{const t=localStorage.getItem('tema'); if(t)applyTheme(t);}catch(e){}

setMode('loading');
poll();
setInterval(poll,2000);
</script>
</body>
</html>
)rawliteral"; // Akhir raw string HTML dashboard utama

// Simpan halaman HTML penjelasan batas penyimpanan buku (/fyi) di memori flash PROGMEM
const char FYI_HTML[] PROGMEM = R"rawliteral(<!DOCTYPE html>
<html lang="id">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1, viewport-fit=cover">
<title>FYI: kenapa batas ini untuk buku</title>
<style>
:root{--bg:#F5F6F8;--ink:#1A2230;--mute:#566274;--line:#C9D0DA;--err:#B3261E;--ok:#1F6B4A;--wn:#8F5600;--ha:#1B67A8;color-scheme:light;
box-sizing:border-box;padding-top:env(safe-area-inset-top,0px);padding-bottom:env(safe-area-inset-bottom,0px)}
@media (prefers-color-scheme:dark){:root:not([data-theme="light"]){--bg:#0F1318;--ink:#ECEFF3;--mute:#9AA6B6;--line:#2B3441;--err:#FF9A90;--ok:#7FD6AE;--wn:#F2C54F;--ha:#72BBF4;color-scheme:dark}}
:root[data-theme="dark"]{--bg:#0F1318;--ink:#ECEFF3;--mute:#9AA6B6;--line:#2B3441;--err:#FF9A90;--ok:#7FD6AE;--wn:#F2C54F;--ha:#72BBF4;color-scheme:dark}
html{scroll-padding-top:env(safe-area-inset-top,0px)}
*{box-sizing:border-box}
body{margin:0;background:var(--bg);color:var(--ink);font:400 17px/1.65 Archivo,system-ui,sans-serif}
a{color:var(--ha)}
:focus-visible{outline:3px solid var(--ha);outline-offset:2px}
.top{display:flex;flex-wrap:wrap;gap:12px;justify-content:space-between;align-items:center;max-width:760px;margin:0 auto;padding:20px 20px 0}
.seg{display:flex;border:1px solid var(--line);border-radius:8px;overflow:hidden}
.seg button{font:600 14px Archivo,sans-serif;color:var(--ink);background:transparent;border:0;padding:8px 14px;cursor:pointer}
.seg button[aria-pressed="true"]{background:var(--ink);color:var(--bg)}
main{max-width:760px;margin:0 auto;padding:12px 20px 60px}
h1{font:800 clamp(30px,6vw,46px)/1.05 Archivo,system-ui,sans-serif;font-stretch:80%;margin:18px 0 14px}
h2{font:700 26px/1.2 Archivo,sans-serif;font-stretch:85%;margin:44px 0 10px}
h3{font:700 18px/1.3 Archivo,sans-serif;margin:0 0 4px}
p{margin:0 0 12px}
.lead{font-size:19px;color:var(--mute)}
.lim{width:100%;border-collapse:collapse;margin:10px 0 6px;font-size:16px}
.lim th,.lim td{text-align:left;padding:10px 12px 10px 0;border-top:1px solid var(--line);vertical-align:top}
.lim th{font-weight:700;width:28%}
.combo{border-left:6px solid var(--line);padding:2px 0 2px 16px;margin:18px 0}
.combo.ok{border-color:var(--ok)}.combo.wn{border-color:var(--wn)}.combo.bad{border-color:var(--err)}
.st{font-weight:800;margin-right:6px}
.ok .st{color:var(--ok)}.wn .st{color:var(--wn)}.bad .st{color:var(--err)}
.do{color:var(--mute);font-size:16px}
ol,code{font-size:16px}
ol{padding-left:22px;margin:0 0 12px}
.note{border:1px solid var(--line);padding:12px 16px;margin:16px 0;color:var(--mute);font-size:16px}
ul.src{padding-left:20px;margin:8px 0}
.grp{font-weight:700;margin:26px 0 0;color:var(--mute)}
</style>
</head>
<body>
<div class="top">
  <a href="/">Kembali ke monitor</a>
  <div class="seg" role="group" aria-label="Tema tampilan">
    <button data-th="auto" aria-pressed="true">Otomatis</button>
    <button data-th="light" aria-pressed="false">Terang</button>
    <button data-th="dark" aria-pressed="false">Gelap</button>
  </div>
</div>
<main>
<h1>Kenapa batas ini untuk buku</h1>
<p class="lead">Buku kertas rusak pelan-pelan karena tiga hal: kelembapan udara, suhu, dan cahaya. Monitor ini mengawasi ketiganya dan memakai batas tetap yang mengacu pada panduan <a href="https://guides.loc.gov/preserving-your-books/storing">Preserving Your Books</a> dari Library of Congress (LoC).</p>

<h2>Batas yang dipakai</h2>
<table class="lim">
  <tr><th>Suhu</th><td>Ideal sampai <b>21 °C</b> (LoC). Dapat diterima sampai <b>24 °C</b>. Di atas 24 °C status <b>Waspada</b>.</td></tr>
  <tr><th>Kelembapan</th><td>Sesuai <b>30–55 %</b>. Waspada di 55–60 %. <b>Bahaya</b> di bawah 30 % atau di atas 60 % (histeresis 2 %).</td></tr>
  <tr><th>Cahaya</th><td>Aman sampai sekitar <b>50 lux</b>. Waspada di 50–300 lux. <b>Bahaya</b> di atas 300 lux. Di dashboard, angka ini dibaca dalam persen skala logaritmik setelah dikalibrasi.</td></tr>
</table>
<p class="do">LoC menyebut suhu sejuk (70 °F atau lebih rendah) dan kelembapan 30–55 %, serta menyatakan di atas 60 % berisiko jamur dan melengkung, sedangkan di bawah sekitar 30 % bisa melengkung karena menyusut. Batas atas suhu 24 °C dan batas cahaya dalam lux dijelaskan di bagian masing-masing di bawah.</p>

<h2>Kenapa kelembapan paling sering jadi masalah</h2>
<p><b>Terlalu kering.</b> Kertas, kulit, kain sampul, dan perekat jilid mengandung air. Saat udara terlalu kering, bahan itu melepas air dan menyusut. Akibatnya sampul melengkung, jilid tegang, kertas menjadi getas, dan kulit mudah retak.</p>
<p><b>Terlalu lembap.</b> Bahan buku menyerap uap air dan mengembang, halaman bergelombang, dan di atas sekitar 60 % jamur mulai berisiko tumbuh. Jamur meninggalkan noda dan bau apek, dan sulit dihilangkan sepenuhnya. Debu yang menempel ikut menyerap kelembapan dan menarik hama, sehingga memperburuk keadaan.</p>
<p><b>Berubah-ubah.</b> Buku terus menyerap dan melepas uap air mengikuti udara. Ayunan yang sering membuat bahan mengembang lalu menyusut berulang kali, dan jilid lama-lama kelelahan. Karena itu LoC juga meminta menghindari ayunan suhu atau kelembapan yang ekstrem. Grafik di monitor membantu melihat ayunan semacam itu, tetapi monitor belum membunyikan peringatan khusus untuk perubahan cepat.</p>

<h2>Kenapa suhu penting</h2>
<p>Panas mempercepat reaksi kimia yang menguraikan kertas, kulit, dan perekat, jadi buku menua lebih cepat. LoC mencatat suhu dan kelembapan tinggi mempercepat kerusakan bahan koleksi seperti kertas, perkamen, dan kulit. Suhu dingin sendiri tidak merugikan buku, tetapi suhu dan kelembapan saling terkait: udara yang lebih dingin menampung lebih sedikit uap, sehingga kelembapan relatif ikut berubah saat suhu berubah.</p>

<h2>Kenapa batas atas suhu 24 °C</h2>
<p>LoC menyebut 21 °C (70 °F) atau lebih rendah. Literatur perpustakaan di Indonesia umumnya menyebut ruang koleksi 20–24 °C dengan kelembapan 45–60 %, sementara rujukan lain menyebut 19–23 °C dan 40–50 %. Semuanya mengandaikan AC. Karena itu monitor memakai dua tingkat: sampai 21 °C ideal, 21–24 °C dapat diterima, dan di atas 24 °C status Waspada.</p>
<p class="do">Tidak ditemukan satu standar Indonesia yang mengikat untuk rak buku di rumah. Angka Indonesia di atas berasal dari makalah yang mengutip literatur lain, bukan dari teks SNI.</p>

<h2>Kombinasi suhu dan kelembapan</h2>
<p class="grp">Suhu sampai 24 °C</p>
<div class="combo bad"><h3><span class="st">Bahaya</span>Terlalu kering</h3>
<p>Suhu aman tidak menolong, karena masalahnya kurang air di dalam bahan. Kertas dan kulit menyusut dan mengering, sampul melengkung, jilid dan kulit berisiko retak.</p>
<p class="do">Naikkan kelembapan pelan-pelan, bukan sekaligus. Jauhkan rak dari embusan AC, kipas, dan ventilasi yang mengeringkan udara.</p></div>
<div class="combo ok"><h3><span class="st">Sesuai</span>Kondisi ideal</h3>
<p>Penuaan kimia berjalan lambat, tidak ada tekanan penyusutan atau pengembangan, dan jamur tidak punya cukup air untuk tumbuh. Targetnya menjaga kondisi ini tetap stabil.</p></div>
<div class="combo wn"><h3><span class="st">Waspada</span>Agak lembap (55–60 %)</h3>
<p>Belum sampai ambang jamur dari LoC, tetapi sudah di atas batas aman dan makin dekat. Kalau bertahan berhari-hari, risiko jamur dan serangga kecil pemakan kertas naik.</p>
<p class="do">Turunkan kelembapan sebelum menembus 60 %. Perbaiki sirkulasi udara dan periksa sumber lembap di sekitar rak.</p></div>
<div class="combo bad"><h3><span class="st">Bahaya</span>Terlalu lembap (di atas 60 %)</h3>
<p>Suhu sejuk sedikit memperlambat kerusakan, tetapi tidak mencegah jamur dan melengkungnya halaman akibat bahan yang menyerap air. Ini kondisi yang paling cepat merusak buku.</p>
<p class="do">Periksa buku dari tanda jamur dan bau apek. Turunkan kelembapan dengan AC, dehumidifier, atau pindahkan rak dari area lembap.</p></div>

<p class="grp">Suhu di atas 24 °C</p>
<div class="combo bad"><h3><span class="st">Bahaya</span>Panas dan terlalu kering</h3>
<p>Panas mempercepat penguraian kimia, sedangkan udara kering membuat bahan menyusut dan getas. Perekat dan kulit paling rentan, dan buku bisa retak saat dibuka.</p>
<p class="do">Pindahkan rak dari sumber panas, sinar matahari, dan embusan AC langsung, lalu naikkan kelembapan pelan-pelan.</p></div>
<div class="combo wn"><h3><span class="st">Waspada</span>Panas, kelembapan sesuai</h3>
<p>Kerusakan fisik jarang terjadi, tetapi penuaan kimia lebih cepat dari seharusnya. Ini kondisi yang paling umum di rumah tanpa AC di daerah tropis. Dampaknya pelan, jadi yang terpenting menjaga kelembapan tetap di zona aman dan suhu stabil.</p></div>
<div class="combo wn"><h3><span class="st">Waspada ganda</span>Panas dan agak lembap (55–60 %)</h3>
<p>Dua faktor memburuk bersamaan: penuaan kimia dipercepat panas, dan kelembapan sudah mendekati ambang jamur. Hama kecil juga lebih aktif di udara hangat dan lembap.</p>
<p class="do">Utamakan menurunkan kelembapan, karena itu yang paling cepat jadi masalah.</p></div>
<div class="combo bad"><h3><span class="st">Bahaya</span>Panas dan terlalu lembap (di atas 60 %)</h3>
<p>Kombinasi terburuk. LoC menyebut suhu hangat berkepanjangan bersama kelembapan tinggi sebagai faktor kritis. Jamur dan serangga mudah berkembang, bahan menyerap air, dan penuaan kimia berjalan paling cepat.</p>
<p class="do">Tindak sekarang: sirkulasikan udara, turunkan kelembapan, periksa buku dari jamur, dan pisahkan buku yang sudah berjamur supaya tidak menular ke yang lain.</p></div>

<h2>Cahaya</h2>
<p>Cahaya memicu reaksi kimia pada kertas dan tinta: kertas menguning dan getas, warna memudar. LoC mencatat kerusakan ini bersifat kumulatif, jadi yang berbahaya bukan hanya seberapa terang, tetapi juga berapa lama buku terkena cahaya.</p>
<table class="lim">
  <tr><th>Aman</th><td>Sampai sekitar 50 lux. Ini batas maksimum yang dianjurkan untuk bahan berbasis kertas, dan juga angka yang dipakai panduan desain perpustakaan untuk ruang penyimpanan.</td></tr>
  <tr><th>Waspada</th><td>50–300 lux. Cukup untuk membaca, tetapi bukan untuk disinari terus-menerus.</td></tr>
  <tr><th>Bahaya</th><td>Di atas 300 lux, yaitu di atas tingkat ruang pemakaian perpustakaan. Sinar matahari langsung sekitar 30.000 lux.</td></tr>
</table>
<p>Sebagai gambaran, 50 lux setara lampu ruang tamu di malam hari, dan lampu kantor sekitar 400 lux. Kerusakan sebanding dengan terang dikali lama paparan: 50 lux selama 10 jam sehari mencapai 50.000 lux-jam dalam 100 hari, sedangkan pada 100 lux batas yang sama tercapai dalam 50 hari. Pedoman museum bahkan menyarankan penyimpanan tanpa cahaya sama sekali.</p>
<p><b>Sinar UV</b> paling merusak. Pedoman menyebut UV di bawah 75 µW/lumen. Cara paling mudah: hindari sinar matahari langsung dan pasang film penyaring UV pada jendela. LoC juga menyarankan mematikan lampu saat ruang penyimpanan tidak dipakai dan menyimpan buku berharga di kotak yang kedap cahaya.</p>
<p class="do">Angka-angka ini berasal dari pedoman pameran dan penyimpanan koleksi di lembaga. Untuk rak buku di rumah, 50 lux sangat ketat, itu sebabnya ada tingkat Waspada sebelum Bahaya.</p>
<h3>Menyetel dashboard ke lux</h3>
<p>Sensor LDR membaca terang-gelap relatif, bukan lux, jadi perlu dikalibrasi sekali:</p>
<ol>
  <li>Pasang aplikasi lux meter di HP (akurasinya kasar, tetapi cukup).</li>
  <li>Taruh HP di rak, atur cahaya sampai terbaca 50 lux, lalu catat persen cahaya di dashboard. Isi angka itu ke <code>LDR_PERSEN_50LUX</code> di kode ESP32.</li>
  <li>Ulangi untuk 300 lux dan isi <code>LDR_PERSEN_300LUX</code>.</li>
  <li>Ubah <code>LDR_TERKALIBRASI</code> menjadi <code>true</code>, lalu upload.</li>
</ol>

<h2>Catatan untuk iklim tropis</h2>
<p>Standar suhu dan kelembapan umumnya disusun untuk iklim sedang dan bisa sulit dicapai di daerah tropis, seperti dicatat tutorial preservasi dari Cornell. Di rumah tanpa AC, status suhu kemungkinan sering Waspada. Itu wajar. Yang paling cepat membahayakan buku di iklim lembap biasanya kelembapan, jadi jaga kelembapan tetap di zona aman dan stabil, jauhkan buku dari cahaya, lalu turunkan suhu bila memungkinkan.</p>
<ul>
  <li>Hindari menyimpan buku berharga di loteng, ruang bawah tanah, atau garasi.</li>
  <li>Jauhi radiator, ventilasi, dan sumber panas.</li>
  <li>Bersihkan debu secara rutin dengan pengebut debu tanpa pewangi.</li>
</ul>

<div class="note">Angka batas berasal dari panduan LoC. Penjelasan cara kerjanya (menyusut, mengembang, jamur, penuaan kimia) adalah pengetahuan umum konservasi buku. Ini panduan untuk koleksi pribadi, bukan pengganti saran konservator untuk buku langka atau bernilai tinggi.</div>

<h2>Sumber</h2>
<ul class="src">
  <li><a href="https://guides.loc.gov/preserving-your-books/storing">Storing Your Books</a> dan <a href="https://guides.loc.gov/preserving-your-books/introduction">Introduction</a>, Library of Congress</li>
  <li><a href="https://loc.gov/preservation/about/faqs/books.html">FAQ Buku</a>, Library of Congress Preservation</li>
  <li><a href="https://loc.gov/preservation/scientists/projects/environ_monitor.html">Environmental Monitoring</a>, Library of Congress Preservation</li>
  <li><a href="https://www.loc.gov/preservation/care/light.html">Lighting of Library Materials</a>, Library of Congress Preservation</li>
  <li><a href="https://www.nedcc.org/free-resources/preservation-leaflets/2.-the-environment/2.5-protecting-paper-and-book-collections-during-exhibition">Leaflet 2.5, Protecting Paper and Book Collections During Exhibition</a>, NEDCC</li>
  <li><a href="https://guides.library.yale.edu/pc/environmental">Environmental conditions</a>, Yale University Library</li>
  <li><a href="https://journals.ala.org/lrts/article/download/5225/6349">Kajian tingkat cahaya di perpustakaan</a>, Library Resources &amp; Technical Services (ALA)</li>
  <li><a href="https://ejournal.unp.ac.id/index.php/iipk/article/download/8148/6231">Jurnal UNP (rujukan suhu dan kelembapan perpustakaan di Indonesia)</a></li>
  <li><a href="https://core.ac.uk/download/350213407.pdf">Studi suhu dan kelembapan ruang koleksi (core.ac.uk)</a></li>
  <li><a href="https://chinapreservationtutorial.library.cornell.edu/content/climate-control">Climate Control</a>, Cornell University Library</li>
</ul>
</main>
<script>
function applyTheme(t){
  const r=document.documentElement;
  if(t==='auto')r.removeAttribute('data-theme'); else r.setAttribute('data-theme',t);
  document.querySelectorAll('.seg button').forEach(b=>b.setAttribute('aria-pressed',b.dataset.th===t));
  try{localStorage.setItem('tema',t)}catch(e){}
}
document.querySelectorAll('.seg button').forEach(b=>b.addEventListener('click',()=>applyTheme(b.dataset.th)));
try{const t=localStorage.getItem('tema'); if(t)applyTheme(t);}catch(e){}
</script>
</body>
</html>
)rawliteral"; // Akhir raw string HTML halaman penjelasan

// Cetak ke USB (Serial) dan ke WiFi (telnet) sekaligus
void logLine(const String& s) {                      // Fungsi untuk mencatat teks log ke Serial dan Telnet
  Serial.println(s);                                 // Cetak satu baris pesan log ke antarmuka Serial USB
  if (telnetClient && telnetClient.connected()) telnetClient.println(s); // Kirim juga ke klien Telnet jika sedang terhubung
} // Akhir fungsi logLine

bool isBuzzerMuted(unsigned long now) {              // Fungsi untuk memeriksa apakah buzzer sedang dalam masa senyap (/mute)
  return muteSampai != 0 && (long)(muteSampai - now) > 0; // Kembalikan true bila waktu senyap aktif dan belum melewati now
} // Akhir fungsi isBuzzerMuted

void picuBip(int jumlah) {                           // Fungsi untuk menambahkan antrean bunyi bip buzzer secara non-blocking
  unsigned long now = millis();                      // Ambil waktu saat ini dalam milidetik sejak ESP32 menyala
  // Jangan bunyikan buzzer jika dimatikan, sedang /mute, atau ruangan sedang gelap/tidur (Mode Malam)
  if (!BUZZER_AKTIF || isBuzzerMuted(now) || modeMalam || jumlah <= 0) return; // Batalkan jika buzzer nonaktif, senyap, malam, atau jumlah <= 0
  if (!bipSedangNyala && sisaBip == 0) {             // Jika buzzer sedang diam dan tidak ada antrean bip tersisa
    sisaBip = jumlah;                                // Set jumlah bip yang harus dibunyikan
    bipSedangNyala = true;                           // Tandai fase bip pertama mulai berbunyi
    bipTimer = now;                                  // Catat waktu mulai bip untuk menghitung durasi
  } else if (jumlah > sisaBip) {                     // Jika sudah ada antrean dan permintaan baru lebih banyak
    sisaBip = jumlah;                                // Perbarui sisa bip ke jumlah yang lebih besar
  } // Akhir cabang else if antrean bip
} // Akhir fungsi picuBip

// Konversi nilai ADC ke persentase skala logaritmik (0% = 0-1 lux, 100% = ~1900 lux)
float hitungPersenLogaritmik(int adc) {              // Fungsi mengubah nilai mentah ADC LDR menjadi persen cahaya skala logaritmik
  if (adc >= ADC_GELAP) return 0.0;                  // Jika ADC >= batas gelap, kembalikan 0.0%
  if (adc <= 15) return 100.0; // titik jenuh terang maksimal (~1900 lux)

  // 1. Konversi ADC ke estimasi Lux (dikalibrasi dari 5 lux = ADC 2500 & 50 lux = ADC 1078)
  float rasio = (float)(ADC_GELAP - adc) / (float)adc; // Hitung rasio perubahan resistansi LDR dari nilai ADC
  float lux = 9.85 * pow(rasio, 1.38);               // Hitung estimasi nilai lux dengan kurva pangkat hasil kalibrasi

  if (lux <= 1.0) return 0.0;                        // Jika estimasi lux <= 1.0, anggap 0.0% agar tidak negatif saat log10

  // 2. Ubah Lux ke skala persentase logaritmik (rentang 1 lux s.d. 1900 lux)
  float persen = (log10(lux) / log10(1900.0)) * 100.0; // Normalisasi log10(lux) terhadap batas atas 1900 lux ke rentang 0-100%
  return constrain(persen, 0.0, 100.0);              // Batasi hasil akhir agar selalu berada di rentang 0.0 sampai 100.0
} // Akhir fungsi hitungPersenLogaritmik

// Evaluasi level kelembapan dengan histeresis 2 % agar tidak berosilasi di ambang batas
int levelLembap(float h, int prevLv) {               // Fungsi menentukan level kelembapan (0 aman, 1 waspada, 2 bahaya)
  if (prevLv == 2) {                                 // Jika siklus sebelumnya berada di level Bahaya
    if (h < H_BAWAH + H_HISTERESIS || h > H_BAHAYA - H_HISTERESIS) return 2; // Tetap Bahaya sampai melewati batas plus/minus histeresis
    if (h > H_ATAS) return 1;                        // Turun ke Waspada jika masih di atas ambang atas aman
    return 0;                                        // Kembali ke level Aman jika sudah masuk rentang normal
  } // Akhir cabang prevLv == 2
  if (prevLv == 1) {                                 // Jika siklus sebelumnya berada di level Waspada
    if (h < H_BAWAH || h > H_BAHAYA) return 2;       // Naik ke Bahaya bila melewati ambang bawah atau atas bahaya
    if (h > H_ATAS - H_HISTERESIS) return 1;         // Tetap Waspada sampai turun melewati ambang atas dikurangi histeresis
    return 0;                                        // Kembali ke Aman bila sudah cukup kering
  } // Akhir cabang prevLv == 1
  if (h < H_BAWAH || h > H_BAHAYA) return 2;         // Dari level Aman, langsung Bahaya bila di luar batas bawah atau bahaya
  if (h > H_ATAS) return 1;                          // Dari level Aman, masuk Waspada bila di atas H_ATAS
  return 0;                                          // Tetap di level Aman
} // Akhir fungsi levelLembap

int levelCahaya(float persen) {                      // Fungsi menentukan level cahaya dari persentase logaritmik
  if (persen > LDR_PERSEN_300LUX) return 2;          // Kembalikan 2 (Bahaya) jika cahaya melebihi batas 300 lux
  if (persen > LDR_PERSEN_50LUX) return 1;           // Kembalikan 1 (Waspada) jika cahaya melebihi batas 50 lux
  return 0;                                          // Kembalikan 0 (Aman) jika cahaya di bawah atau sama dengan 50 lux
} // Akhir fungsi levelCahaya

// Hitung level dari pembacaan terakhir, cek Mode Malam, dan picu bip transisi / cooldown
void hitungAktuator() {                              // Fungsi evaluasi status sensor untuk menentukan perilaku LED dan buzzer
  unsigned long now = millis();                      // Ambil waktu saat ini dalam milidetik
  prevLvLembap = lvLembap;                           // Simpan level kelembapan sebelumnya untuk histeresis
  prevLvCahaya = lvCahaya;                           // Simpan level cahaya sebelumnya

  dhtError = isnan(lastT) || isnan(lastH);           // Tandai error jika nilai suhu atau kelembapan terakhir bukan angka (NaN)
  lvLembap = dhtError ? 0 : levelLembap(lastH, prevLvLembap); // Hitung level kelembapan, atau 0 bila sensor DHT22 error
  lvCahaya = levelCahaya(lastLdrPersen);             // Hitung level bahaya cahaya dari persentase LDR terakhir

  // Deteksi Mode Malam otomatis dari sensor LDR: jika ruangan gelap (< 5 %), redupkan LED dan senyapkan buzzer
  modeMalam = (lastLdrPersen < BATAS_MALAM_PERSEN);  // Aktifkan Mode Malam bila persentase cahaya kurang dari 5%

  // Pilih aturan durasi tahan dan jeda pengingat sesuai Mode Demo vs Mode Harian
  int syaratTahan = modeDemo ? TAHAN_DEMO_SIKLUS : TAHAN_HARIAN_SIKLUS; // Tentukan jumlah siklus berturut-turut sebelum buzzer berbunyi
  unsigned long intervalCahaya = modeDemo ? BUZZER_CAHAYA_DEMO_MS : BUZZER_CAHAYA_HARIAN_MS; // Tentukan jeda pengingat ulang bahaya cahaya

  if (lvCahaya == 2) {                               // Jika cahaya berada pada level Bahaya (> 300 lux)
    tahanCahaya++; // hitung berapa siklus berturut-turut cahaya melewati 300 lux
    if (tahanCahaya >= syaratTahan && !cahayaSudahBunyi) { // Jika syarat siklus terpenuhi dan belum berbunyi sebelumnya
      picuBip(2); // baru memenuhi syarat bahaya cahaya: bunyi 2x bip singkat
      lastBuzzerCahaya = now;                        // Catat waktu terakhir buzzer berbunyi akibat cahaya
      cahayaSudahBunyi = true;                       // Tandai bahwa peringatan awal bahaya cahaya sudah berbunyi
    } else if (cahayaSudahBunyi && (unsigned long)(now - lastBuzzerCahaya) >= intervalCahaya) { // Jika sudah waktunya pengingat ulang cahaya
      picuBip(1); // pengingat berkala cahaya berlebih (15 dtk demo / 5 mnt harian)
      lastBuzzerCahaya = now;                        // Perbarui waktu bunyi pengingat cahaya terakhir
    } // Akhir pengecekan bunyi bahaya cahaya
  } else {                                           // Jika cahaya sudah keluar dari level Bahaya
    tahanCahaya = 0; // reset penghitung jika cahaya sudah turun aman/waspada
    cahayaSudahBunyi = false;                        // Reset status agar peringatan awal berbunyi lagi jika bahaya muncul kembali
  } // Akhir cabang if lvCahaya == 2

  if (!dhtError && lvLembap == 2) {                  // Jika DHT22 terbaca normal dan kelembapan berada di level Bahaya
    tahanLembap++; // hitung berapa siklus berturut-turut kelembapan masuk Bahaya
    if (tahanLembap >= syaratTahan && !lembapPernahBunyi) { // Jika syarat siklus terpenuhi dan belum berbunyi
      picuBip(1); // baru masuk bahaya kelembapan: bunyi 1x bip singkat saja
      lastBuzzerLembap = now;                        // Catat waktu terakhir buzzer berbunyi akibat kelembapan
      lembapPernahBunyi = true;                      // Tandai bahwa peringatan awal bahaya kelembapan sudah berbunyi
    } else if (lembapPernahBunyi && (unsigned long)(now - lastBuzzerLembap) >= BUZZER_LEMBAP_COOLDOWN_MS) { // Jika jeda tenang 30 menit telah lewat
      picuBip(1); // pengingat ulang setelah jeda tenang 30 menit
      lastBuzzerLembap = now;                        // Perbarui waktu bunyi pengingat kelembapan terakhir
    } // Akhir pengecekan bunyi bahaya kelembapan
  } else {                                           // Jika DHT22 error atau kelembapan tidak di level Bahaya
    tahanLembap = 0;                                 // Reset penghitung siklus bahaya kelembapan
    lembapPernahBunyi = false;                       // Reset penanda bunyi kelembapan
  } // Akhir cabang if (!dhtError && lvLembap == 2)
} // Akhir fungsi hitungAktuator

// Gerakkan pin LED (PWM lembut) dan buzzer. Dipanggil tiap putaran loop, tanpa delay.
void gerakkanAktuator() {                            // Fungsi memperbarui sinyal PWM LED dan pin buzzer secara real-time
  unsigned long now = millis();                      // Ambil waktu saat ini dalam milidetik
  bool muted = isBuzzerMuted(now);                   // Periksa apakah buzzer sedang dalam masa senyap (/mute)
  if (!muted) muteSampai = 0;                        // Reset nilai muteSampai ke 0 jika masa senyap sudah habis

  // Buzzer diam jika dimatikan pengguna (/mute) ATAU kamar gelap/tidur (Mode Malam)
  bool senyap   = muted || modeMalam;                // Gabungkan kondisi senyap manual dan Mode Malam otomatis
  // Pilih tingkat kecerahan LED via PWM: lebih redup lagi saat Mode Malam
  int pwmAktif  = modeMalam ? LED_PWM_MALAM : LED_PWM_SIANG; // Tentukan nilai duty cycle PWM LED sesuai terang ruangan

  bool merah  = dhtError || lvLembap > 0;            // Status logis LED merah menyala jika DHT error atau kelembapan > aman
  bool kuning = lvCahaya > 0;                        // Status logis LED kuning menyala jika cahaya > aman
  bool bahaya = (lvLembap == 2 || lvCahaya == 2);    // Status bahaya jika salah satu parameter berada di level 2
  bool bunyi  = bahaya && BUZZER_AKTIF && !senyap;   // Buzzer hanya boleh bunyi saat bahaya, fitur aktif, dan tidak senyap

  // Mode uji manual 5 detik (lewat /uji?m=...), mengabaikan sensor agar mudah diuji kapan saja
  if (ujiSampai != 0 && (long)(ujiSampai - now) > 0) { // Jika mode uji manual masih dalam durasi 5 detik
    merah  = (ujiMode == "merah"  || ujiMode == "semua"); // Nyalakan LED merah jika mode uji merah atau semua
    kuning = (ujiMode == "kuning" || ujiMode == "semua"); // Nyalakan LED kuning jika mode uji kuning atau semua
    bunyi  = (ujiMode == "buzzer" || ujiMode == "semua"); // Nyalakan buzzer jika mode uji buzzer atau semua

    merahLogis = merah;                              // Simpan status logis LED merah selama mode uji
    kuningLogis = kuning;                            // Simpan status logis LED kuning selama mode uji
    buzzerLogis = bunyi;                             // Simpan status logis buzzer selama mode uji

    // LED tetap memakai analogWrite (bukan digitalWrite) agar konsisten dengan kanal PWM ESP32
    analogWrite(PIN_LED_MERAH,  merah  ? LED_PWM_SIANG : 0); // Atur kecerahan PWM LED merah saat mode uji
    analogWrite(PIN_LED_KUNING, kuning ? LED_PWM_SIANG : 0); // Atur kecerahan PWM LED kuning saat mode uji
    digitalWrite(PIN_BUZZER,    bunyi  ? HIGH : LOW);        // Nyalakan atau matikan pin buzzer saat mode uji
    return;                                          // Keluar lebih awal agar pola normal tidak menimpa mode uji
  } // Akhir blok mode uji manual
  ujiSampai = 0;                                     // Reset waktu uji manual setelah durasi 5 detik berakhir

  merahLogis = merah;                                // Perbarui status logis LED merah untuk laporan JSON
  kuningLogis = kuning;                              // Perbarui status logis LED kuning untuk laporan JSON
  buzzerLogis = bunyi;                               // Perbarui status logis buzzer untuk laporan JSON

  // Pola fisik LED Merah (menggunakan sisa bagi millis() agar loop utama tidak pernah macet):
  // - DHT22 error: kedip ganda cepat (2x tiap 1,5 detik) sebagai tanda gangguan sensor
  // - Level 2 (Bahaya): denyut tenang 0,15 detik setiap 3 detik (hemat mata, tidak mengganggu saat malam)
  // - Level 1 (Waspada): nyala terus redup
  bool merahFisik = false;                           // Penentu kondisi nyala/mati fisik LED merah pada milidetik ini
  if (dhtError) {                                    // Jika sensor DHT22 gagal dibaca
    unsigned long f = now % 1500;                    // Hitung fase waktu dalam siklus berulang 1,5 detik
    merahFisik = (f < 150) || (f >= 300 && f < 450); // Buat dua kedipan singkat 150 ms sebagai tanda sensor bermasalah
  } else if (lvLembap == 2) {                        // Jika kelembapan berada di level Bahaya
    merahFisik = (now % 3000 < 150);                 // Nyalakan denyut singkat 150 ms setiap 3 detik
  } else if (lvLembap == 1) {                        // Jika kelembapan berada di level Waspada
    merahFisik = true;                               // Nyalakan LED merah secara terus-menerus
  } // Akhir penentuan pola fisik LED merah

  // Pola fisik LED Kuning:
  // - Level 1 (Waspada 50-300 lux): nyala terus redup
  // - Level 2 (Bahaya > 300 lux): kedip cepat (0,25 dtk nyala / 0,25 dtk mati) karena cahaya langsung perlu segera ditutup tirainya
  bool kuningFisik = false;                          // Penentu kondisi nyala/mati fisik LED kuning pada milidetik ini
  if (lvCahaya == 2) {                               // Jika cahaya berada di level Bahaya (> 300 lux)
    kuningFisik = (now % 500 < 250);                 // Kedip cepat 250 ms nyala dan 250 ms mati
  } else if (lvCahaya == 1) {                        // Jika cahaya berada di level Waspada (50-300 lux)
    kuningFisik = true;                              // Nyalakan LED kuning terus-menerus
  } // Akhir penentuan pola fisik LED kuning

  // Pola fisik Buzzer: antrean bip singkat berbasis transisi & jeda tenang
  bool buzzerFisik = false;                          // Penentu apakah buzzer mengeluarkan suara pada milidetik ini
  if (!bunyi) {                                      // Jika kondisi bahaya hilang atau buzzer sedang disenyapkan
    sisaBip = 0;                                     // Kosongkan antrean bip yang tersisa
    bipSedangNyala = false;                          // Hentikan bunyi bip yang sedang berjalan
  } else {                                           // Jika buzzer diizinkan berbunyi
    if (bipSedangNyala) {                            // Jika bip sedang berada pada fase berbunyi
      if ((unsigned long)(now - bipTimer) >= BUZZER_DURASI_MS) { // Jika durasi 150 ms satu bip sudah tercapai
        bipSedangNyala = false;                      // Matikan suara buzzer untuk masuk fase jeda
        sisaBip--;                                   // Kurangi jumlah sisa antrean bip
        bipTimer = now;                              // Catat waktu mulai jeda antar-bip
      } // Akhir cek durasi bip nyala
    } else if (sisaBip > 0) {                       // Jika sedang fase jeda namun masih ada sisa bip
      if ((unsigned long)(now - bipTimer) >= BUZZER_JEDA_ANTARBIP_MS) { // Jika jeda 150 ms antar-bip sudah selesai
        bipSedangNyala = true;                       // Nyalakan kembali buzzer untuk bip berikutnya
        bipTimer = now;                              // Catat waktu mulai bip baru
      } // Akhir cek durasi jeda antar-bip
    } // Akhir manajemen state machine antrean bip
    buzzerFisik = bipSedangNyala;                    // Hubungkan status fisik buzzer ke state bipSedangNyala
  } // Akhir blok logika buzzer

  // Kirim kecerahan PWM ke LED (0..255) dan sinyal nyala/mati ke buzzer aktif
  analogWrite(PIN_LED_MERAH,  merahFisik  ? pwmAktif : 0); // Tulis sinyal PWM ke LED merah (0 jika mati, pwmAktif jika nyala)
  analogWrite(PIN_LED_KUNING, kuningFisik ? pwmAktif : 0); // Tulis sinyal PWM ke LED kuning (0 jika mati, pwmAktif jika nyala)
  digitalWrite(PIN_BUZZER,    buzzerFisik ? HIGH : LOW);   // Tulis logika HIGH/LOW ke pin buzzer aktif
} // Akhir fungsi gerakkanAktuator

// Tangani preflight CORS browser ketika mengirim header X-API-Key
void handleCorsOptions() {                           // Handler untuk permintaan HTTP OPTIONS (preflight CORS)
  server.sendHeader("Access-Control-Allow-Origin", "*"); // Izinkan akses lintas domain (CORS) dari origin mana saja
  server.sendHeader("Access-Control-Allow-Methods", "GET, POST, OPTIONS"); // Daftarkan metode HTTP yang diizinkan
  server.sendHeader("Access-Control-Allow-Headers", "Content-Type, X-API-Key"); // Izinkan header Content-Type dan X-API-Key
  server.send(204);                                  // Kirim status 204 No Content untuk menyelesaikan preflight CORS
} // Akhir fungsi handleCorsOptions

// Periksa header X-API-Key untuk endpoint yang mengubah status atau menghapus buffer
bool cekApiKey() {                                   // Fungsi validasi kunci API pada permintaan HTTP
  if (apiKey.length() == 0) return true; // jika API Key belum disetel di Setup Portal, izinkan sementara
  String key = server.header("X-API-Key");           // Ambil nilai header X-API-Key dari permintaan klien
  if (key == apiKey) return true;                    // Izinkan permintaan jika nilai header cocok dengan apiKey tersimpan
  server.sendHeader("Access-Control-Allow-Origin", "*"); // Sertakan header CORS pada respons penolakan
  server.sendHeader("Cache-Control", "no-store");    // Cegah browser menyimpan respons error otentikasi di cache
  // Kirim respons HTTP 401 Unauthorized dalam format JSON jika API Key salah atau kosong
  server.send(401, "application/json", "{\"error\":\"Akses ditolak: header X-API-Key kosong atau salah\"}");
  return false;                                      // Tolak akses ke handler pemanggil
} // Akhir fungsi cekApiKey

// Muat pengaturan WiFi, API Key, dan OTA Password dari memori flash internal ESP32
void muatPengaturan() {                              // Fungsi membaca kredensial tersimpan dari NVS Preferences
  prefs.begin("bookshelf", true); // true = mode baca saja
  wifiSsid = prefs.getString("ssid", "");            // Baca SSID WiFi tersimpan (kosong jika belum ada)
  wifiPass = prefs.getString("pass", "");            // Baca kata sandi WiFi tersimpan
  apiKey   = prefs.getString("apikey", "");          // Baca kunci API tersimpan
  otaPass  = prefs.getString("otapass", "");         // Baca kata sandi OTA tersimpan
  prefs.end();                                       // Tutup sesi Preferences untuk membebaskan handle NVS
} // Akhir fungsi muatPengaturan

String htmlEsc(const String& s) {                    // Fungsi meng-escape karakter khusus HTML untuk mencegah XSS
  String out = s;                                    // Salin string masukan ke variabel keluaran
  out.replace("&", "&amp;");                         // Ganti karakter & menjadi entitas HTML &amp;
  out.replace("<", "&lt;");                          // Ganti karakter < menjadi entitas HTML &lt;
  out.replace(">", "&gt;");                          // Ganti karakter > menjadi entitas HTML &gt;
  out.replace("\"", "&quot;");                       // Ganti tanda kutip ganda menjadi entitas HTML &quot;
  return out;                                        // Kembalikan string yang sudah aman disisipkan ke HTML
} // Akhir fungsi htmlEsc

// Halaman Setup Portal (http://192.168.4.1) untuk mengisi WiFi & API Key tanpa hardcode di source code
void handleSetupPage() {                             // Handler untuk menampilkan form HTML Setup Portal (GET /setup)
  String h = "<!doctype html><html lang='id'><head><meta charset='utf-8'>"; // Awal dokumen HTML5 berbahasa Indonesia
  h += "<meta name='viewport' content='width=device-width,initial-scale=1'>"; // Atur viewport responsif untuk layar ponsel
  h += "<title>Setup Smart Bookshelf</title><style>"; // Judul halaman dan pembuka tag CSS internal
  // Tambahkan gaya dasar tata letak dan tipografi halaman setup
  h += "body{font-family:system-ui,sans-serif;max-width:460px;margin:24px auto;padding:0 16px;line-height:1.5;color:#1a2230}";
  // Tambahkan gaya label dan kolom input formulir
  h += "label{display:block;margin:12px 0 4px;font-weight:600}input{width:100%;padding:9px;border:1px solid #bbb;border-radius:6px;box-sizing:border-box;font-size:15px}";
  // Tambahkan gaya tombol simpan berwarna biru tua
  h += "button{margin-top:16px;width:100%;padding:11px;font-size:16px;font-weight:700;background:#1b365d;color:#fff;border:0;border-radius:6px;cursor:pointer}";
  // Tambahkan gaya kotak catatan informasi Node ID
  h += ".note{background:#f4f7fa;border:1px solid #cbd5e1;padding:10px 12px;border-radius:6px;font-size:14px;margin-bottom:12px}</style></head><body>";
  h += "<h2>Pengaturan Smart Bookshelf</h2>";        // Tampilkan judul utama formulir pengaturan
  // Tampilkan Node ID unik dan petunjuk pengisian WiFi serta API Key
  h += "<div class='note'>Node ID: <b>" + htmlEsc(deviceId) + "</b><br>Isi WiFi 2,4 GHz dan API Key buatan Anda sendiri. Data disimpan aman di memori internal ESP32.</div>";
  h += "<form method='POST' action='/setup'>";        // Buka formulir HTML yang mengirim data via POST ke /setup
  if (!setupMode && apiKey.length() > 0) {           // Jika halaman dibuka saat online dan API Key sudah ada
    h += "<label for='old_key'>API Key Lama (wajib untuk mengubah saat online)</label>"; // Label input API Key lama
    h += "<input id='old_key' name='old_key' type='password' required>"; // Input wajib API Key lama untuk verifikasi
  } // Akhir kondisi tampilkan input API Key lama
  h += "<label for='ssid'>Nama WiFi / Hotspot (2,4 GHz)</label>"; // Label untuk kolom SSID WiFi
  h += "<input id='ssid' name='ssid' value='" + htmlEsc(wifiSsid) + "' required>"; // Input teks SSID dengan nilai awal tersimpan
  h += "<label for='pass'>Password WiFi (kosongkan jika tanpa password)</label>"; // Label untuk kolom kata sandi WiFi
  h += "<input id='pass' name='pass' type='password' placeholder='Isi ulang password WiFi'>"; // Input sandi WiFi bertipe password
  h += "<label for='apikey'>API Key (bebas buat sendiri, samakan dengan app.py)</label>"; // Label untuk kolom API Key baru
  h += "<input id='apikey' name='apikey' placeholder='mis. rakbuku-k1-rahasia'>"; // Input API Key opsional
  h += "<label for='otapass'>Password OTA (opsional, untuk upload via WiFi)</label>"; // Label untuk kolom sandi OTA
  h += "<input id='otapass' name='otapass' type='password' placeholder='Opsional'>"; // Input sandi OTA bertipe password
  h += "<button type='submit'>Simpan &amp; Restart ESP32</button></form></body></html>"; // Tombol kirim form dan penutup HTML
  server.send(200, "text/html; charset=utf-8", h);   // Kirim halaman HTML Setup Portal dengan status 200 OK
} // Akhir fungsi handleSetupPage

void handleSetupSave() {                             // Handler untuk menyimpan konfigurasi dari form Setup Portal (POST /setup)
  // Jika diakses saat sudah online dan API Key sudah terpasang, wajib cocokkan API Key lama dulu
  if (!setupMode && apiKey.length() > 0) {           // Cek otentikasi bila mengubah pengaturan saat perangkat sudah online
    if (server.arg("old_key") != apiKey && server.header("X-API-Key") != apiKey) { // Bandingkan API Key lama di form atau header
      server.send(401, "text/plain; charset=utf-8", "Ditolak: API Key lama salah."); // Tolak perubahan dengan status 401
      return;                                        // Hentikan proses penyimpanan pengaturan
    } // Akhir pengecekan API Key lama
  } // Akhir blok verifikasi mode online
  String newSsid = server.arg("ssid");               // Ambil nilai parameter SSID dari body POST
  newSsid.trim();                                    // Hapus spasi berlebih di awal dan akhir SSID
  if (newSsid.length() == 0) {                       // Validasi agar SSID tidak kosong
    server.send(400, "text/plain; charset=utf-8", "Nama WiFi tidak boleh kosong."); // Kirim error 400 Bad Request
    return;                                          // Hentikan penyimpanan jika SSID kosong
  } // Akhir validasi SSID

  prefs.begin("bookshelf", false); // false = mode tulis
  prefs.putString("ssid", newSsid);                  // Simpan SSID WiFi baru ke flash NVS
  prefs.putString("pass", server.arg("pass"));       // Simpan kata sandi WiFi baru ke flash NVS
  String newKey = server.arg("apikey");              // Ambil nilai API Key baru dari form
  newKey.trim();                                     // Hapus spasi berlebih pada API Key baru
  if (newKey.length() > 0) prefs.putString("apikey", newKey); // Simpan API Key baru hanya jika kolom tidak kosong
  String newOta = server.arg("otapass");             // Ambil nilai kata sandi OTA baru dari form
  newOta.trim();                                     // Hapus spasi berlebih pada kata sandi OTA
  if (newOta.length() > 0) prefs.putString("otapass", newOta); // Simpan kata sandi OTA baru hanya jika diisi
  prefs.end();                                       // Tutup sesi penulisan NVS Preferences

  // Kirim halaman konfirmasi HTML bahwa pengaturan tersimpan sebelum perangkat restart
  server.send(200, "text/html; charset=utf-8",
              "<html><body style='font-family:sans-serif;max-width:460px;margin:24px auto'>" // Pembuka halaman konfirmasi HTML
              "<h3>Pengaturan tersimpan</h3>"        // Judul konfirmasi penyimpanan berhasil
              "<p>ESP32 sedang restart dan menyambung ke WiFi <b>" + htmlEsc(newSsid) + "</b>.</p>" // Info SSID tujuan koneksi
              "<p>Cek IP baru di Serial Monitor atau daftar perangkat hotspot Anda.</p></body></html>"); // Petunjuk cek IP baru
  delay(1500);                                       // Beri jeda 1,5 detik agar respons HTTP selesai terkirim ke browser
  ESP.restart();                                     // Restart ESP32 agar menerapkan konfigurasi WiFi baru
} // Akhir fungsi handleSetupSave

// Uji aktuator tanpa menunggu kondisi sensor: POST /uji?m=merah|kuning|buzzer|semua|mati
void handleUji() {                                   // Handler endpoint POST /uji untuk menguji LED dan buzzer secara manual
  if (!cekApiKey()) return;                          // Pastikan pemanggil menyertakan header X-API-Key yang valid
  String m = server.arg("m");                        // Ambil parameter query/body "m" yang menentukan target uji
  if (m == "merah" || m == "kuning" || m == "buzzer" || m == "semua") { // Jika target uji termasuk mode aktif yang valid
    ujiMode = m;                                     // Simpan nama mode uji yang dipilih
    ujiSampai = millis() + 5000;                     // Atur durasi uji manual selama 5 detik ke depan
  } else {                                           // Jika parameter "mati" atau nilai tidak dikenal
    ujiMode = "";                                    // Kosongkan mode uji manual
    ujiSampai = 0;                                   // Hentikan mode uji seketika
    m = "mati";                                      // Set label respons menjadi "mati"
  } // Akhir pemilihan mode uji
  server.sendHeader("Access-Control-Allow-Origin", "*"); // Izinkan CORS agar dashboard lokal bisa memanggil endpoint
  server.send(200, "text/plain; charset=utf-8", "Uji aktuator: " + m + " (5 detik)"); // Kirim konfirmasi mode uji aktif
} // Akhir fungsi handleUji

// Senyapkan buzzer sementara: POST /mute (toggle 1 jam), /mute?menit=60, atau /mute?menit=0 (aktifkan lagi)
void handleMute() {                                  // Handler endpoint POST /mute untuk membisukan atau mengaktifkan buzzer
  if (!cekApiKey()) return;                          // Validasi X-API-Key sebelum mengubah status mute
  unsigned long now = millis();                      // Ambil waktu saat ini dalam milidetik
  if (server.hasArg("menit")) {                      // Jika pemanggil menentukan durasi melalui parameter "menit"
    long menit = server.arg("menit").toInt();        // Ubah argumen menit dari string menjadi bilangan bulat
    if (menit <= 0) {                                // Jika menit <= 0, berarti pengguna ingin membatalkan mode senyap
      muteSampai = 0;                                // Aktifkan kembali buzzer dengan mereset muteSampai
    } else {                                         // Jika menit > 0
      muteSampai = now + (unsigned long)menit * 60000UL; // Hitung batas waktu senyap dalam milidetik
    } // Akhir pengecekan nilai menit
  } else {                                           // Jika tidak ada parameter menit, lakukan toggle senyap 1 jam
    if (isBuzzerMuted(now)) {                        // Jika buzzer saat ini sedang senyap
      muteSampai = 0;                                // Matikan mode senyap agar buzzer aktif lagi
    } else {                                         // Jika buzzer saat ini aktif
      muteSampai = now + MUTE_DURASI_MS;             // Aktifkan mode senyap selama MUTE_DURASI_MS (1 jam)
    } // Akhir toggle mute
  } // Akhir pengecekan argumen menit

  bool muted = isBuzzerMuted(now);                   // Periksa status senyap terbaru setelah diubah
  unsigned long sisaDetik = muted ? ((unsigned long)(muteSampai - now) / 1000UL) : 0; // Hitung sisa waktu senyap dalam detik
  // Susun string JSON berisi status muted dan sisa durasi senyap dalam detik
  String json = String("{\"muted\":") + (muted ? "true" : "false") +
                ",\"sisa_detik\":" + String(sisaDetik) + "}"; // Tutup objek JSON respons mute
  server.sendHeader("Access-Control-Allow-Origin", "*"); // Tambahkan header CORS pada respons
  server.sendHeader("Cache-Control", "no-store");    // Pastikan status mute tidak di-cache browser
  server.send(200, "application/json", json);        // Kirim respons JSON status mute ke klien
} // Akhir fungsi handleMute

// Kirim halaman PROGMEM secara bertahap per 1024 byte agar stabil di jaringan hotspot
void kirimProgmem(const char* html) {                // Fungsi mengirim HTML berukuran besar dari PROGMEM secara bertahap (chunked)
  size_t len = strlen_P(html);                       // Hitung panjang total string HTML di memori flash PROGMEM
  server.sendHeader("Connection", "close");          // Tutup koneksi HTTP setelah transfer selesai agar soket cepat bebas
  server.sendHeader("Cache-Control", "no-store");    // Nonaktifkan cache agar browser selalu memuat versi terbaru
  server.setContentLength(len);                      // Beritahu klien panjang total konten HTTP (Content-Length)
  server.send(200, "text/html; charset=utf-8", "");  // Kirim header HTTP 200 OK tanpa body awal
  const size_t CHUNK = 1024;                         // Ukuran potongan pengiriman sebesar 1024 byte per iterasi
  size_t sent = 0;                                   // Jumlah byte yang sudah terkirim sejauh ini
  char buf[CHUNK + 1];                               // Buffer sementara di RAM untuk menampung satu potongan + null terminator
  while (sent < len) {                               // Ulangi selama masih ada byte HTML yang belum terkirim
    size_t n = (len - sent > CHUNK) ? CHUNK : (len - sent); // Tentukan ukuran potongan (maksimal 1024 byte)
    memcpy_P(buf, html + sent, n);                   // Salin n byte dari memori flash PROGMEM ke buffer RAM
    buf[n] = '\0';                                   // Tambahkan karakter null terminator di akhir potongan string
    server.sendContent(buf);                         // Kirim potongan isi buffer ke klien melalui WebServer
    sent += n;                                       // Tambahkan jumlah byte terkirim ke penghitung sent
  } // Akhir loop pengiriman potongan PROGMEM
} // Akhir fungsi kirimProgmem

// Dashboard monitor rak buku
void handleRoot() {                                  // Handler rute utama "/" untuk menampilkan halaman dashboard
  kirimProgmem(INDEX_HTML);                          // Kirim HTML dashboard dari PROGMEM secara bertahap
} // Akhir fungsi handleRoot

// Halaman penjelasan batas suhu, kelembapan, dan cahaya
void handleFyi() {                                   // Handler rute "/fyi" untuk menampilkan halaman penjelasan standar batas
  kirimProgmem(FYI_HTML);                            // Kirim HTML halaman penjelasan dari PROGMEM secara bertahap
} // Akhir fungsi handleFyi

// Halaman tes sederhana
void handleTes() {                                   // Handler rute "/tes" untuk halaman teks sederhana dengan auto-refresh 3 detik
  String html = "<html><head>";                      // Mulai menyusun dokumen HTML sederhana
  html += "<meta name='viewport' content='width=device-width,initial-scale=1'>"; // Atur skala tampilan di layar seluler
  html += "<meta http-equiv='refresh' content='3'></head>"; // Muat ulang halaman otomatis setiap 3 detik
  html += "<body style='font-family:sans-serif;font-size:20px'>"; // Atur font dan ukuran teks isi halaman
  html += "<h2>Tes Sensor ESP32</h2>";               // Judul halaman tes sensor
  if (isnan(lastT) || isnan(lastH)) {                // Periksa apakah pembacaan suhu atau kelembapan DHT22 gagal
    html += "<p>DHT22 GAGAL dibaca</p>";             // Tampilkan pesan kegagalan sensor DHT22
  } else {                                           // Jika sensor DHT22 terbaca normal
    html += "<p>Suhu: " + String(lastT, 1) + " &deg;C</p>"; // Tampilkan suhu terakhir dengan 1 angka desimal
    html += "<p>Lembap: " + String(lastH, 1) + " %</p>";    // Tampilkan kelembapan terakhir dengan 1 angka desimal
  } // Akhir cabang pembacaan DHT22
  // Tampilkan persentase cahaya dan nilai mentah ADC LDR
  html += "<p>Cahaya: " + String(lastLdrPersen, 1) + " % (ADC: " + String(lastLdr) + ")</p>";
  html += "</body></html>";                          // Tutup tag body dan html
  server.send(200, "text/html", html);               // Kirim halaman tes ke browser dengan status 200 OK
} // Akhir fungsi handleTes

// Simpan 1 sampel ke ring buffer offline di RAM ESP32
void simpanBuffer() {                                // Fungsi menyimpan snapshot data sensor dan aktuator ke ring buffer RAM
  int idx = (bufHead + bufCount) % BUF_KAPASITAS;    // Hitung indeks slot kosong berikutnya pada ring buffer
  if (bufCount == BUF_KAPASITAS) {                   // Jika kapasitas ring buffer sudah penuh (120 sampel)
    // Buffer penuh: timpa data paling lama
    idx = bufHead;                                   // Gunakan posisi data paling tua untuk ditimpa
    bufHead = (bufHead + 1) % BUF_KAPASITAS;         // Geser pointer kepala buffer ke sampel paling tua berikutnya
  } else {                                           // Jika buffer belum penuh
    bufCount++;                                      // Tambah jumlah sampel tersimpan di buffer
  } // Akhir pengecekan kapasitas buffer
  SampelBuf& s = bufOffline[idx];                    // Ambil referensi ke slot struct target di array bufOffline
  s.seq = seqCounter;                                // Simpan nomor urut sampel saat ini
  s.uptime = millis() / 1000;                        // Simpan waktu aktif perangkat dalam satuan detik
  s.temp = lastT;                                    // Simpan nilai suhu terakhir
  s.hum = lastH;                                     // Simpan nilai kelembapan terakhir
  s.ldr = lastLdrPersen;                             // Simpan nilai persentase cahaya terakhir
  s.ldr_adc = lastLdr;                               // Simpan nilai mentah ADC LDR terakhir
  s.lv_h = lvLembap;                                 // Simpan level status kelembapan
  s.lv_l = lvCahaya;                                 // Simpan level status cahaya
  s.dht_error = dhtError;                            // Simpan status error DHT22
  s.led_merah = merahLogis;                          // Simpan status logis LED merah
  s.led_kuning = kuningLogis;                        // Simpan status logis LED kuning
  s.buzzer = buzzerLogis;                            // Simpan status logis buzzer
} // Akhir fungsi simpanBuffer

// Data JSON untuk dashboard / Flask / aplikasi lain
void handleData() {                                  // Handler endpoint GET /data untuk mengirim telemetri terkini dalam JSON
  lastClientFetch = millis();                        // Catat waktu terakhir klien mengambil data agar buffer offline tahu klien aktif
  bool muted = isBuzzerMuted(lastClientFetch);       // Cek apakah buzzer sedang disenyapkan saat ini
  String json = "{\"device_id\":\"";                 // Mulai menyusun objek JSON dengan field device_id
  json += deviceId;                                  // Masukkan ID unik perangkat
  json += "\",\"seq\":" + String(seqCounter);        // Tambahkan nomor urut sampel pembacaan
  json += ",\"temp\":";                              // Tambahkan kunci nilai suhu
  json += isnan(lastT) ? String("null") : String(lastT, 1); // Tulis null jika DHT gagal, atau angka suhu 1 desimal
  json += ",\"hum\":";                               // Tambahkan kunci nilai kelembapan
  json += isnan(lastH) ? String("null") : String(lastH, 1); // Tulis null jika DHT gagal, atau angka kelembapan 1 desimal
  json += ",\"ldr\":" + String(lastLdrPersen, 1);    // Tambahkan persentase cahaya skala logaritmik
  json += ",\"ldr_adc\":" + String(lastLdr);         // Tambahkan nilai mentah ADC sensor LDR
  json += ",\"h_lo\":" + String(H_BAWAH, 1);         // Tambahkan batas bawah kelembapan
  json += ",\"h_hi\":" + String(H_ATAS, 1);          // Tambahkan batas atas aman kelembapan
  json += ",\"h_bahaya\":" + String(H_BAHAYA, 1);    // Tambahkan batas bahaya kelembapan
  json += ",\"l50\":" + String(LDR_PERSEN_50LUX, 1); // Tambahkan ambang persentase cahaya untuk 50 lux
  json += ",\"l300\":" + String(LDR_PERSEN_300LUX, 1); // Tambahkan ambang persentase cahaya untuk 300 lux
  json += String(",\"lcal\":") + (LDR_TERKALIBRASI ? "true" : "false"); // Tambahkan status kalibrasi LDR
  json += ",\"uptime\":" + String(lastClientFetch / 1000); // Tambahkan durasi nyala ESP32 dalam detik
  json += ",\"rssi\":" + String(WiFi.RSSI());        // Tambahkan kekuatan sinyal WiFi (dBm)
  json += ",\"lv_h\":" + String(lvLembap);           // Tambahkan level kelembapan (0, 1, atau 2)
  json += ",\"lv_l\":" + String(lvCahaya);           // Tambahkan level cahaya (0, 1, atau 2)
  json += String(",\"dht_error\":") + (dhtError ? "true" : "false"); // Tambahkan status gangguan sensor DHT22
  json += String(",\"led_merah\":") + (merahLogis ? "true" : "false"); // Tambahkan status logis LED merah
  json += String(",\"led_kuning\":") + (kuningLogis ? "true" : "false"); // Tambahkan status logis LED kuning
  json += String(",\"buzzer\":") + (buzzerLogis ? "true" : "false"); // Tambahkan status logis buzzer
  json += String(",\"buzzer_muted\":") + (muted ? "true" : "false"); // Tambahkan status apakah buzzer sedang di-mute
  json += String(",\"mode_malam\":") + (modeMalam ? "true" : "false"); // Tambahkan status aktif tidaknya Mode Malam
  json += String(",\"mode_demo\":") + (modeDemo ? "true" : "false"); // Tambahkan status aktif tidaknya Mode Demo
  json += ",\"buf_count\":" + String(bufCount);      // Tambahkan jumlah sampel yang mengantre di buffer offline
  json += "}";                                       // Tutup objek JSON
  server.sendHeader("Access-Control-Allow-Origin", "*"); // Izinkan akses lintas domain (CORS)
  server.sendHeader("Cache-Control", "no-store");    // Cegah caching agar data sensor selalu segar
  server.send(200, "application/json", json);        // Kirim respons JSON dengan kode 200 OK
} // Akhir fungsi handleData

// Ganti antara Mode Demo (15 dtk, cepat) dan Mode Harian (5 menit, tahan 10 dtk) tanpa upload ulang
// Cara pakai: POST /mode?harian=1 atau POST /mode?demo=1
void handleMode() {                                  // Handler endpoint POST /mode untuk beralih antara Mode Demo dan Mode Harian
  if (!cekApiKey()) return;                          // Validasi X-API-Key sebelum mengubah mode
  if (server.hasArg("harian") && server.arg("harian") == "1") { // Jika parameter harian=1 dikirim
    modeDemo = false;                                // Aktifkan Mode Harian
  } else if (server.hasArg("demo") && server.arg("demo") == "1") { // Jika parameter demo=1 dikirim
    modeDemo = true;                                 // Aktifkan Mode Demo
  } else {                                           // Jika tidak ada parameter spesifik, balikkan mode saat ini (toggle)
    modeDemo = !modeDemo;                            // Tukar antara Mode Demo dan Mode Harian
  } // Akhir pemilihan mode
  // Reset penghitung tahan agar transisi mode langsung bersih
  tahanLembap = 0;                                   // Nolkan penghitung siklus tahan kelembapan
  tahanCahaya = 0;                                   // Nolkan penghitung siklus tahan cahaya
  unsigned long intervalDtk = (modeDemo ? BUZZER_CAHAYA_DEMO_MS : BUZZER_CAHAYA_HARIAN_MS) / 1000UL; // Hitung interval pengingat dalam detik
  int tahanDtk = (modeDemo ? TAHAN_DEMO_SIKLUS : TAHAN_HARIAN_SIKLUS) * 2; // Hitung durasi tahan bahaya dalam detik (asumsi baca tiap 2 dtk)
  // Susun JSON konfirmasi mode aktif beserta nilai interval dan durasi tahannya
  String json = String("{\"mode\":\"") + (modeDemo ? "demo" : "harian") +
                "\",\"interval_cahaya_dtk\":" + String(intervalDtk) + // Sisipkan nilai interval pengingat cahaya
                ",\"tahan_dtk\":" + String(tahanDtk) + "}"; // Sisipkan nilai durasi tahan bahaya
  server.sendHeader("Access-Control-Allow-Origin", "*"); // Izinkan CORS
  server.sendHeader("Cache-Control", "no-store");    // Nonaktifkan cache respons
  server.send(200, "application/json", json);        // Kirim respons JSON konfigurasi mode terbaru
} // Akhir fungsi handleMode

// Langkah 1 dari 2-Step Handshake: kirim seluruh sampel buffer offline TANPA langsung menghapusnya.
// Data di RAM ESP32 baru boleh dihapus setelah server mengonfirmasi simpan via /buffer/ack?upto_seq=...
void handleBuffer() {                                // Handler endpoint GET /buffer untuk mengirim isi ring buffer offline
  lastClientFetch = millis();                        // Perbarui penanda waktu akses klien terakhir
  unsigned long lastSeq = 0;                         // Menyimpan nomor urut (seq) terbesar dari seluruh item buffer
  String json = "{\"device_id\":\"";                 // Mulai menyusun JSON respons dengan device_id
  json += deviceId;                                  // Masukkan ID perangkat
  json += "\",\"count\":" + String(bufCount);        // Masukkan jumlah total sampel yang ada di buffer
  String itemsJson = ",\"items\":[";                 // Mulai array JSON untuk menampung seluruh item sampel
  for (int i = 0; i < bufCount; i++) {               // Iterasi semua sampel dari indeks terlama hingga terbaru
    int idx = (bufHead + i) % BUF_KAPASITAS;         // Hitung posisi indeks melingkar di array bufOffline
    const SampelBuf& s = bufOffline[idx];            // Ambil referensi baca-saja ke sampel pada indeks idx
    if (s.seq > lastSeq) lastSeq = s.seq;            // Perbarui lastSeq jika nomor urut sampel ini lebih besar
    if (i > 0) itemsJson += ",";                     // Tambahkan pemisah koma antar objek JSON setelah elemen pertama
    itemsJson += "{\"seq\":" + String(s.seq);        // Tambahkan nomor urut sampel
    itemsJson += ",\"uptime\":" + String(s.uptime);  // Tambahkan uptime sampel (detik)
    itemsJson += ",\"temp\":";                       // Tambahkan kunci suhu
    itemsJson += isnan(s.temp) ? String("null") : String(s.temp, 1); // Tulis null atau suhu 1 desimal
    itemsJson += ",\"hum\":";                        // Tambahkan kunci kelembapan
    itemsJson += isnan(s.hum) ? String("null") : String(s.hum, 1); // Tulis null atau kelembapan 1 desimal
    itemsJson += ",\"ldr\":" + String(s.ldr, 1);     // Tambahkan persentase cahaya
    itemsJson += ",\"ldr_adc\":" + String(s.ldr_adc); // Tambahkan nilai ADC LDR
    itemsJson += ",\"lv_h\":" + String(s.lv_h);       // Tambahkan level kelembapan
    itemsJson += ",\"lv_l\":" + String(s.lv_l);       // Tambahkan level cahaya
    itemsJson += String(",\"dht_error\":") + (s.dht_error ? "true" : "false"); // Tambahkan flag error DHT22
    itemsJson += String(",\"led_merah\":") + (s.led_merah ? "true" : "false"); // Tambahkan status LED merah
    itemsJson += String(",\"led_kuning\":") + (s.led_kuning ? "true" : "false"); // Tambahkan status LED kuning
    itemsJson += String(",\"buzzer\":") + (s.buzzer ? "true" : "false") + "}"; // Tambahkan status buzzer dan tutup objek item
  } // Akhir loop penyusunan item buffer
  itemsJson += "]}";                                 // Tutup array items dan objek JSON utama
  json += ",\"last_seq\":" + String(lastSeq) + itemsJson; // Gabungkan field last_seq dan daftar items ke JSON utama
  server.sendHeader("Access-Control-Allow-Origin", "*"); // Tambahkan header CORS
  server.sendHeader("Cache-Control", "no-store");    // Nonaktifkan cache pada endpoint buffer
  server.send(200, "application/json", json);        // Kirim seluruh isi buffer offline ke server/klien
} // Akhir fungsi handleBuffer

// Langkah 2 dari 2-Step Handshake: server mengirim POST ACK setelah data aman tersimpan di riwayat.db
// Hanya menghapus sampel yang nomor urutnya <= upto_seq agar sampel baru yang masuk di tengah jalan tidak ikut terhapus
void handleBufferAck() {                             // Handler endpoint POST /buffer/ack untuk mengonfirmasi penghapusan buffer
  if (!cekApiKey()) return;                          // Wajibkan API Key agar pihak luar tidak bisa menghapus buffer sembarangan
  lastClientFetch = millis();                        // Perbarui waktu akses klien terakhir
  if (!server.hasArg("upto_seq")) {                  // Periksa apakah parameter upto_seq disertakan
    server.send(400, "application/json", "{\"error\":\"parameter upto_seq wajib diisi\"}"); // Kirim error 400 jika parameter hilang
    return;                                          // Hentikan eksekusi handler
  } // Akhir validasi parameter upto_seq
  unsigned long uptoSeq = (unsigned long)server.arg("upto_seq").toInt(); // Konversi parameter upto_seq ke unsigned long
  int dihapus = 0;                                   // Penghitung jumlah sampel yang berhasil dihapus dari buffer
  while (bufCount > 0 && bufOffline[bufHead].seq <= uptoSeq) { // Hapus berurutan selama kepala buffer <= uptoSeq
    bufHead = (bufHead + 1) % BUF_KAPASITAS;         // Majukan pointer kepala ring buffer satu langkah
    bufCount--;                                      // Kurangi jumlah sampel tersimpan di buffer
    dihapus++;                                       // Tambah hitungan sampel yang dihapus
  } // Akhir loop penghapusan sampel terkonfirmasi
  if (bufCount == 0) bufHead = 0;                    // Kembalikan bufHead ke indeks 0 bila seluruh buffer sudah kosong

  String json = "{\"status\":\"ACK_OK\",\"device_id\":\""; // Susun JSON konfirmasi penghapusan buffer
  json += deviceId;                                  // Sertakan ID unik perangkat
  json += "\",\"upto_seq\":" + String(uptoSeq);      // Sertakan batas seq yang diakui
  json += ",\"dihapus\":" + String(dihapus);         // Sertakan jumlah sampel yang dihapus
  json += ",\"sisa_buffer\":" + String(bufCount) + "}"; // Sertakan jumlah sisa sampel di buffer
  server.sendHeader("Access-Control-Allow-Origin", "*"); // Izinkan CORS
  server.sendHeader("Cache-Control", "no-store");    // Nonaktifkan cache respons
  server.send(200, "application/json", json);        // Kirim respons JSON konfirmasi ACK ke server
} // Akhir fungsi handleBufferAck

void mulaiModeSetup() {                              // Fungsi mengaktifkan Access Point sementara untuk Setup Portal
  setupMode = true;                                  // Tandai bahwa ESP32 kini berada dalam Mode Setup
  WiFi.disconnect(true, false);                      // Putuskan koneksi STA yang sedang berjalan tanpa menghapus konfigurasi NVS
  WiFi.mode(WIFI_AP_STA);                            // Aktifkan mode ganda AP+STA agar portal konfigurasi bisa diakses langsung
  WiFi.softAP(AP_SETUP_SSID);                        // Pancarkan jaringan WiFi Setup Portal dengan SSID SmartBookshelf-Setup

  const char* headerKeys[] = {"X-API-Key"};          // Daftar header HTTP khusus yang perlu dikumpulkan WebServer
  server.collectHeaders(headerKeys, 1);              // Instruksikan WebServer untuk membaca header X-API-Key

  server.on("/", HTTP_GET, handleSetupPage);         // Arahkan rute utama "/" ke halaman form setup
  server.on("/setup", HTTP_GET, handleSetupPage);    // Arahkan GET /setup ke halaman form setup
  server.on("/setup", HTTP_POST, handleSetupSave);   // Arahkan POST /setup untuk menyimpan kredensial baru
  server.on("/data", HTTP_GET, handleData);          // Tetap sediakan GET /data selama mode setup berlangsung
  server.begin();                                    // Mulai jalankan web server HTTP pada port 80

  Serial.println("=== MODE SETUP WIFI AKTIF ===");   // Cetak penanda dimulainya Mode Setup ke Serial Monitor
  Serial.print("1. Sambungkan HP/laptop ke WiFi: "); // Cetak langkah pertama panduan setup
  Serial.println(AP_SETUP_SSID);                     // Cetak nama SSID WiFi Setup Portal
  Serial.print("2. Buka browser ke: http://");       // Cetak langkah kedua panduan setup
  Serial.println(WiFi.softAPIP());                   // Cetak alamat IP Access Point (umumnya 192.168.4.1)
} // Akhir fungsi mulaiModeSetup

void startNetwork() {                                // Fungsi memulai OTA, semua rute WebServer, dan Telnet setelah WiFi terhubung
  ArduinoOTA.setHostname(hostName);                  // Atur nama host mDNS/OTA perangkat di jaringan lokal
  if (otaPass.length() > 0) ArduinoOTA.setPassword(otaPass.c_str()); // Pasang kata sandi OTA jika dikonfigurasi
  ArduinoOTA.onStart([]() { logLine("OTA: mulai upload..."); }); // Callback log saat pembaruan firmware OTA dimulai
  ArduinoOTA.onEnd([]() { logLine("OTA: selesai, restart"); }); // Callback log saat pembaruan OTA selesai
  ArduinoOTA.onError([](ota_error_t e) { logLine("OTA error: " + String((int)e)); }); // Callback log bila terjadi galat OTA
  ArduinoOTA.begin();                                // Aktifkan layanan penerima pembaruan firmware OTA

  // Daftarkan header X-API-Key agar WebServer ESP32 mau membacanya
  const char* headerKeys[] = {"X-API-Key"};          // Array nama header yang harus disimpan WebServer
  server.collectHeaders(headerKeys, 1);              // Aktifkan pengumpulan header X-API-Key pada tiap request

  server.on("/", HTTP_GET, handleRoot);              // Daftarkan rute GET / untuk halaman dashboard utama
  server.on("/tes", HTTP_GET, handleTes);            // Daftarkan rute GET /tes untuk halaman diagnostik sederhana
  server.on("/fyi", HTTP_GET, handleFyi);            // Daftarkan rute GET /fyi untuk halaman edukasi batas penyimpanan
  server.on("/data", HTTP_GET, handleData);          // Daftarkan rute GET /data untuk pembacaan JSON terkini
  server.on("/buffer", HTTP_GET, handleBuffer);      // Daftarkan rute GET /buffer untuk mengambil sampel offline
  server.on("/setup", HTTP_GET, handleSetupPage);    // Daftarkan rute GET /setup untuk form pengaturan saat online
  server.on("/setup", HTTP_POST, handleSetupSave);   // Daftarkan rute POST /setup untuk menyimpan perubahan pengaturan

  // Endpoint yang mengubah kondisi atau menghapus buffer wajib memakai metode POST + X-API-Key
  server.on("/buffer/ack", HTTP_POST, handleBufferAck); // Daftarkan POST /buffer/ack untuk mengosongkan buffer terkonfirmasi
  server.on("/buffer/ack", HTTP_OPTIONS, handleCorsOptions); // Daftarkan preflight CORS untuk /buffer/ack
  server.on("/uji", HTTP_POST, handleUji);           // Daftarkan POST /uji untuk pengujian aktuator manual
  server.on("/uji", HTTP_OPTIONS, handleCorsOptions); // Daftarkan preflight CORS untuk /uji
  server.on("/mute", HTTP_POST, handleMute);         // Daftarkan POST /mute untuk menyenyapkan buzzer
  server.on("/mute", HTTP_OPTIONS, handleCorsOptions); // Daftarkan preflight CORS untuk /mute
  server.on("/mode", HTTP_POST, handleMode);         // Daftarkan POST /mode untuk mengganti Mode Demo/Harian
  server.on("/mode", HTTP_OPTIONS, handleCorsOptions); // Daftarkan preflight CORS untuk /mode
  server.begin();                                    // Jalankan server HTTP pada port 80

  if (TELNET_AKTIF) {                                // Jika fitur Telnet diaktifkan di konfigurasi
    telnetServer.begin();                            // Mulai dengarkan koneksi Telnet pada port 23
    telnetServer.setNoDelay(true);                   // Matikan algoritma Nagle agar baris log terkirim seketika
  } // Akhir inisialisasi Telnet

  netStarted = true;                                 // Tandai bahwa layanan jaringan sudah berjalan
  Serial.print("WiFi OK. IP: ");                     // Cetak label alamat IP ke Serial
  Serial.println(WiFi.localIP());                    // Cetak alamat IP lokal yang diperoleh ESP32
  Serial.println("Device ID: " + deviceId);          // Cetak ID unik perangkat ke Serial
  Serial.println("Dashboard: http://" + WiFi.localIP().toString()); // Cetak URL dashboard utama
  Serial.println("Setup    : http://" + WiFi.localIP().toString() + "/setup"); // Cetak URL halaman setup
  Serial.println("JSON     : http://" + WiFi.localIP().toString() + "/data"); // Cetak URL endpoint data JSON
  Serial.println("Buffer   : http://" + WiFi.localIP().toString() + "/buffer"); // Cetak URL endpoint buffer offline
  Serial.println("API Key  : " + String(apiKey.length() > 0 ? "AKTIF" : "BELUM DISETEL")); // Cetak status aktif API Key
  if (TELNET_AKTIF) Serial.println("Telnet   : " + WiFi.localIP().toString() + " port 23"); // Cetak alamat Telnet jika aktif
} // Akhir fungsi startNetwork

void readSensors() {                                 // Fungsi membaca sensor DHT22 dan LDR, memperbarui aktuator, dan mengisi buffer
  seqCounter++;                                      // Naikkan nomor urut pembacaan sensor sebesar 1
  lastT = dht.readTemperature();                     // Baca nilai suhu udara (Celsius) dari sensor DHT22
  lastH = dht.readHumidity();                        // Baca nilai kelembapan relatif (%) dari sensor DHT22

  // Rata-rata 16 bacaan supaya angka LDR tidak loncat-loncat
  long sum = 0;                                      // Akumulator penjumlahan 16 pembacaan ADC LDR
  for (int i = 0; i < 16; i++) sum += analogRead(PIN_LDR); // Baca pin analog LDR sebanyak 16 kali dan jumlahkan
  lastLdr = sum / 16;                                // Hitung nilai rata-rata ADC LDR untuk meredam noise

  lastLdrPersen = hitungPersenLogaritmik(lastLdr);   // Konversi nilai rata-rata ADC menjadi persentase cahaya logaritmik
  hitungAktuator();                                  // Evaluasi level bahaya dan jadwalkan bunyi buzzer berdasarkan bacaan baru

  unsigned long now = millis();                      // Ambil waktu saat ini dalam milidetik
  // Anggap tanpa klien bila WiFi terputus atau belum ada yang mengambil data selama >= 10 detik
  bool tanpaKlien = (WiFi.status() != WL_CONNECTED) || ((unsigned long)(now - lastClientFetch) >= 10000UL);
  if (tanpaKlien && (unsigned long)(now - lastBufSave) >= 10000UL) { // Simpan ke buffer tiap 10 detik saat tidak ada klien aktif
    simpanBuffer();                                  // Masukkan satu sampel snapshot ke ring buffer offline
    lastBufSave = now;                               // Catat waktu penyimpanan buffer terakhir
  } // Akhir kondisi penyimpanan buffer offline

  if (isnan(lastT) || isnan(lastH)) {                // Jika sensor DHT22 gagal mengembalikan angka valid
    logLine("DHT22 GAGAL dibaca");                   // Catat pesan galat sensor ke Serial/Telnet
  } else {                                           // Jika pembacaan DHT22 berhasil
    char buf[96];                                    // Siapkan buffer teks untuk format log sensor
    // Format ringkasan suhu, kelembapan, dan cahaya ke dalam satu baris log
    snprintf(buf, sizeof(buf), "Suhu: %.1f C | Lembap: %.1f %% | Cahaya: %.1f %% (ADC: %d)",
             lastT, lastH, lastLdrPersen, lastLdr);  // Argumen nilai sensor untuk snprintf
    logLine(buf);                                    // Cetak baris log pembacaan sensor ke Serial dan Telnet
  } // Akhir cabang pelaporan hasil sensor
} // Akhir fungsi readSensors

void setup() {                                       // Fungsi inisialisasi utama ESP32 yang berjalan sekali saat boot
  Serial.begin(115200);                              // Mulai komunikasi Serial USB pada baud rate 115200 bps
  dht.begin();                                       // Inisialisasi sensor DHT22
  Serial.println("Tes sensor dimulai");              // Cetak pesan awal ke Serial Monitor

  pinMode(PIN_TOMBOL_BOOT, INPUT_PULLUP);            // Atur pin tombol BOOT sebagai input dengan pull-up internal
  pinMode(PIN_LED_MERAH, OUTPUT);                    // Atur pin LED merah sebagai output
  pinMode(PIN_LED_KUNING, OUTPUT);                   // Atur pin LED kuning sebagai output
  pinMode(PIN_BUZZER, OUTPUT);                       // Atur pin buzzer aktif sebagai output
  // LED langsung memakai analogWrite agar kanal PWM ESP32 terpasang konsisten sejak awal
  analogWrite(PIN_LED_MERAH, 0);                     // Matikan LED merah via PWM pada posisi awal
  analogWrite(PIN_LED_KUNING, 0);                    // Matikan LED kuning via PWM pada posisi awal
  digitalWrite(PIN_BUZZER, LOW);                     // Pastikan buzzer dalam kondisi mati (LOW) saat awal nyala

  // Tes singkat saat menyala: merah redup, kuning redup, lalu bip buzzer
  analogWrite(PIN_LED_MERAH, LED_PWM_SIANG);  delay(300); analogWrite(PIN_LED_MERAH, 0); // Nyalakan LED merah 300 ms lalu matikan
  analogWrite(PIN_LED_KUNING, LED_PWM_SIANG); delay(300); analogWrite(PIN_LED_KUNING, 0); // Nyalakan LED kuning 300 ms lalu matikan
  if (BUZZER_AKTIF) { digitalWrite(PIN_BUZZER, HIGH); delay(120); digitalWrite(PIN_BUZZER, LOW); } // Bunyikan buzzer 120 ms jika aktif

  WiFi.mode(WIFI_STA);                               // Atur WiFi ke mode Station (klien) terlebih dahulu
  // Bentuk ID unik otomatis dari 6 digit akhir MAC Address bawaan pabrik agar tidak bentrok jika memakai banyak ESP32
  uint64_t mac = ESP.getEfuseMac();                  // Baca alamat MAC unik 64-bit dari eFuse chip ESP32
  char idBuf[16];                                    // Siapkan buffer teks untuk merangkai ID perangkat
  snprintf(idBuf, sizeof(idBuf), "rak-%06X", (uint32_t)((mac >> 24) & 0xFFFFFF)); // Format ID menjadi "rak-XXXXXX" heksadesimal
  deviceId = String(idBuf);                          // Simpan hasil ID unik ke variabel global deviceId
  Serial.println("Device ID unik: " + deviceId);     // Cetak ID perangkat unik ke Serial Monitor
  WiFi.setHostname(hostName);                        // Tetapkan hostname jaringan perangkat

  muatPengaturan();                                  // Baca SSID, password, API Key, dan password OTA dari flash NVS
  if (wifiSsid.length() == 0) {                      // Jika belum ada SSID WiFi yang tersimpan
    Serial.println("Belum ada WiFi tersimpan. Membuka Setup Portal..."); // Cetak pemberitahuan membuka Setup Portal
    mulaiModeSetup();                                // Jalankan mode Setup Portal AP
    return;                                          // Hentikan fungsi setup() lebih awal karena sudah masuk mode setup
  } // Akhir pengecekan SSID kosong

  WiFi.begin(wifiSsid.c_str(), wifiPass.c_str());    // Mulai proses penyambungan ke jaringan WiFi tersimpan
  Serial.print("Menyambung ke WiFi ");               // Cetak awal pesan status koneksi WiFi
  Serial.print(wifiSsid);                            // Cetak nama SSID WiFi tujuan
  int tries = 0;                                     // Penghitung jumlah percobaan tunggu koneksi WiFi
  while (WiFi.status() != WL_CONNECTED && tries < 30) { // Tunggu hingga terhubung atau maksimal 30 kali (15 detik)
    delay(500);                                      // Tunggu 500 ms tiap iterasi pengecekan status WiFi
    Serial.print(".");                               // Cetak tanda titik sebagai indikator progres koneksi
    tries++;                                         // Tambah penghitung percobaan tunggu
  } // Akhir loop tunggu koneksi WiFi
  Serial.println();                                  // Cetak baris baru setelah loop tunggu selesai

  if (WiFi.status() == WL_CONNECTED) {               // Jika ESP32 berhasil tersambung ke WiFi
    startNetwork();                                  // Mulai layanan OTA, web server, dan Telnet
  } else {                                           // Jika gagal tersambung dalam batas waktu
    // Cetak pesan gagal koneksi dan buka Setup Portal agar pengguna dapat mengganti WiFi
    Serial.println("WiFi tidak ditemukan. Membuka Setup Portal (tahan tombol BOOT 3 dtk kapan saja untuk ganti WiFi).");
    mulaiModeSetup();                                // Jalankan mode Setup Portal AP sebagai fallback
  } // Akhir pengecekan hasil koneksi WiFi
} // Akhir fungsi setup

void loop() {                                        // Fungsi loop utama ESP32 yang dijalankan berulang terus-menerus
  unsigned long now = millis();                      // Ambil waktu saat ini dalam milidetik pada tiap putaran loop

  // Jika tombol fisik BOOT (GPIO 0) ditahan 3 detik, buka Setup Portal agar bisa pindah WiFi tanpa upload ulang
  if (!setupMode) {                                  // Cek tombol BOOT hanya jika belum berada dalam Mode Setup
    if (digitalRead(PIN_TOMBOL_BOOT) == LOW) {       // Jika tombol BOOT sedang ditekan (logika LOW karena pull-up)
      if (bootTekanMulai == 0) bootTekanMulai = now; // Catat waktu awal saat tombol pertama kali ditekan
      else if ((unsigned long)(now - bootTekanMulai) >= 3000UL) { // Jika tombol sudah ditahan selama >= 3 detik
        mulaiModeSetup();                            // Aktifkan Mode Setup Portal
      } // Akhir pengecekan durasi tahan 3 detik
    } else {                                         // Jika tombol BOOT dilepas
      bootTekanMulai = 0;                            // Reset penanda waktu tekan tombol BOOT
    } // Akhir pengecekan status tombol BOOT
  } // Akhir blok pengecekan tombol BOOT

  if (setupMode) {                                   // Jika sedang dalam Mode Setup Portal
    server.handleClient();                           // Layani permintaan HTTP klien untuk halaman setup
  } else if (WiFi.status() == WL_CONNECTED) {        // Jika dalam mode normal dan WiFi terhubung
    if (!netStarted) startNetwork();                 // Pastikan layanan jaringan sudah aktif jika baru pulih dari putus WiFi
    ArduinoOTA.handle();                             // Periksa dan tangani permintaan pembaruan firmware OTA
    server.handleClient();                           // Layani permintaan HTTP yang masuk ke WebServer

    if (TELNET_AKTIF && telnetServer.hasClient()) {  // Jika Telnet aktif dan ada klien baru yang mencoba terhubung
      if (telnetClient && telnetClient.connected()) telnetClient.stop(); // Putus klien Telnet lama sebelum menerima yang baru
      telnetClient = telnetServer.available();       // Terima koneksi klien Telnet baru
      telnetClient.println("Terhubung ke ESP32 sensor"); // Kirim pesan sambutan ke klien Telnet
    } // Akhir penanganan klien Telnet
  } else if ((unsigned long)(now - lastReconnect) >= 10000UL) { // Jika WiFi terputus dan sudah lewat 10 detik sejak percobaan terakhir
    lastReconnect = now;                             // Catat waktu percobaan sambung ulang saat ini
    WiFi.reconnect();                                // Coba sambungkan kembali ke WiFi tersimpan
  } // Akhir blok manajemen koneksi jaringan

  if ((unsigned long)(now - lastRead) >= 2000UL) {   // Jika sudah berlalu >= 2 detik sejak pembacaan sensor terakhir
    lastRead = now;                                  // Catat waktu pembacaan sensor saat ini
    readSensors();                                   // Baca ulang sensor DHT22 dan LDR serta evaluasi aktuator
  } // Akhir jadwal pembacaan sensor tiap 2 detik

  gerakkanAktuator();                                // Perbarui kedipan LED PWM dan bunyi buzzer secara non-blocking tiap putaran
} // Akhir fungsi loop
