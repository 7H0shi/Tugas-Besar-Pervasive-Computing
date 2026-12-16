#include <WiFi.h>
#include <WebServer.h>
#include <ArduinoOTA.h>
#include <Preferences.h>
#include <DHT.h>
#include <math.h>

// ====== PENGATURAN WIFI, SETUP PORTAL & KEAMANAN ======
#define DHTPIN 4
#define PIN_LDR 34

const char* hostName      = "esp32-sensor";         // nama di Port Arduino IDE & alamat .local
const char* AP_SETUP_SSID = "SmartBookshelf-Setup"; // WiFi sementara saat Setup Portal aktif (http://192.168.4.1)
const int   PIN_TOMBOL_BOOT = 0;                    // Tombol BOOT bawaan papan ESP32: tahan 3 detik untuk ganti WiFi/API Key
const bool  TELNET_AKTIF    = false;                // Matikan port 23 saat pemakaian normal agar tidak terbuka tanpa login

// ID unik perangkat: awalnya "rak-01", lalu di setup() otomatis digabung dengan MAC Address chip ESP32
// Tujuannya supaya jika ada lebih dari 1 rak memakai kode sama, ID perangkat tidak pernah duplikat
String deviceId = "rak-01";

// Kredensial disimpan di memori flash internal ESP32 (Preferences), jadi TIDAK ada password di source code
Preferences prefs;
String wifiSsid = "";
String wifiPass = "";
String apiKey   = "";
String otaPass  = "";
bool setupMode  = false;
unsigned long bootTekanMulai = 0;

// ====== KALIBRASI LDR SKALA LOGARITMIK ======
// Dikalibrasi dari pengukuran nyata:
// 0 - 1.0 lux = ADC 3840 - 3853 (rata-rata 3850 -> 0.0 %)
// 5.0 lux     = ADC ~2500 (21.3 %)
// 50 lux      = ADC 1070 - 1085 (rata-rata 1078 -> 52.2 %)
// ~1900 lux   = ADC ~0 (100.0 %)
const int ADC_GELAP  = 3850;
const int ADC_TERANG = 0;

// Ambang batas cahaya dalam skala persentase logaritmik
const float LDR_PERSEN_50LUX  = 52.2;   // batas aman (50 lux)
const float LDR_PERSEN_300LUX = 76.0;   // batas bahaya (300 lux)
const bool  LDR_TERKALIBRASI  = true;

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
const float BATAS_MALAM_PERSEN = 5.0;

// Sakelar Mode Demo vs Mode Harian (bisa juga diganti lewat web /mode?harian=1 atau /mode?demo=1)
// true  = Mode Demo (UAS): pengingat cahaya tiap 15 detik dan langsung bunyi di bacaan bahaya pertama
// false = Mode Harian: pengingat cahaya tiap 5 menit dan harus bertahan 10 detik berturut-turut agar tidak kaget saat orang lewat
bool modeDemo = true;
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

DHT dht(DHTPIN, DHT22);
WebServer server(80);
WiFiServer telnetServer(23);
WiFiClient telnetClient;

float lastT = NAN, lastH = NAN;
int lastLdr = 0;
float lastLdrPersen = 0.0;
unsigned long lastRead = 0;
unsigned long lastReconnect = 0;
bool netStarted = false;

// Status aktuator & antrean bip non-blocking
int lvLembap = 0, lvCahaya = 0;          // 0 aman, 1 waspada, 2 bahaya
int prevLvLembap = 0, prevLvCahaya = 0;
bool dhtError = false;
bool merahLogis = false, kuningLogis = false, buzzerLogis = false;

int sisaBip = 0;
bool bipSedangNyala = false;
unsigned long bipTimer = 0;
unsigned long lastBuzzerCahaya = 0;
unsigned long lastBuzzerLembap = 0;
bool lembapPernahBunyi = false;
bool cahayaSudahBunyi = false;
int tahanLembap = 0;            // menghitung berapa siklus berturut-turut kelembapan berada di level Bahaya
int tahanCahaya = 0;            // menghitung berapa siklus berturut-turut cahaya berada di level Bahaya
bool modeMalam = false;         // true bila ruangan gelap (< BATAS_MALAM_PERSEN), otomatis meredupkan LED & membisukan buzzer
unsigned long muteSampai = 0;

String ujiMode = "";                      // uji manual: merah, kuning, buzzer, semua
unsigned long ujiSampai = 0;

// Identitas paket & ring buffer offline di RAM (120 sampel = ~20 menit tiap 10 detik)
unsigned long seqCounter = 0;
unsigned long lastClientFetch = 0;
const int BUF_KAPASITAS = 120;
struct SampelBuf {
  unsigned long seq;
  unsigned long uptime;
  float temp;
  float hum;
  float ldr;
  int ldr_adc;
  int lv_h;
  int lv_l;
  bool dht_error;
  bool led_merah;
  bool led_kuning;
  bool buzzer;
};
SampelBuf bufOffline[BUF_KAPASITAS];
int bufHead = 0;       // indeks paling tua
int bufCount = 0;      // jumlah sampel tersimpan
unsigned long lastBufSave = 0;

// Dashboard (halaman utama "/") dan halaman penjelasan ("/fyi")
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
)rawliteral";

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
)rawliteral";

// Cetak ke USB (Serial) dan ke WiFi (telnet) sekaligus
void logLine(const String& s) {
  Serial.println(s);
  if (telnetClient && telnetClient.connected()) telnetClient.println(s);
}

bool isBuzzerMuted(unsigned long now) {
  return muteSampai != 0 && (long)(muteSampai - now) > 0;
}

void picuBip(int jumlah) {
  unsigned long now = millis();
  // Jangan bunyikan buzzer jika dimatikan, sedang /mute, atau ruangan sedang gelap/tidur (Mode Malam)
  if (!BUZZER_AKTIF || isBuzzerMuted(now) || modeMalam || jumlah <= 0) return;
  if (!bipSedangNyala && sisaBip == 0) {
    sisaBip = jumlah;
    bipSedangNyala = true;
    bipTimer = now;
  } else if (jumlah > sisaBip) {
    sisaBip = jumlah;
  }
}

// Konversi nilai ADC ke persentase skala logaritmik (0% = 0-1 lux, 100% = ~1900 lux)
float hitungPersenLogaritmik(int adc) {
  if (adc >= ADC_GELAP) return 0.0;
  if (adc <= 15) return 100.0; // titik jenuh terang maksimal (~1900 lux)

  // 1. Konversi ADC ke estimasi Lux (dikalibrasi dari 5 lux = ADC 2500 & 50 lux = ADC 1078)
  float rasio = (float)(ADC_GELAP - adc) / (float)adc;
  float lux = 9.85 * pow(rasio, 1.38);

  if (lux <= 1.0) return 0.0;

  // 2. Ubah Lux ke skala persentase logaritmik (rentang 1 lux s.d. 1900 lux)
  float persen = (log10(lux) / log10(1900.0)) * 100.0;
  return constrain(persen, 0.0, 100.0);
}

// Evaluasi level kelembapan dengan histeresis 2 % agar tidak berosilasi di ambang batas
int levelLembap(float h, int prevLv) {
  if (prevLv == 2) {
    if (h < H_BAWAH + H_HISTERESIS || h > H_BAHAYA - H_HISTERESIS) return 2;
    if (h > H_ATAS) return 1;
    return 0;
  }
  if (prevLv == 1) {
    if (h < H_BAWAH || h > H_BAHAYA) return 2;
    if (h > H_ATAS - H_HISTERESIS) return 1;
    return 0;
  }
  if (h < H_BAWAH || h > H_BAHAYA) return 2;
  if (h > H_ATAS) return 1;
  return 0;
}

int levelCahaya(float persen) {
  if (persen > LDR_PERSEN_300LUX) return 2;
  if (persen > LDR_PERSEN_50LUX) return 1;
  return 0;
}

// Hitung level dari pembacaan terakhir, cek Mode Malam, dan picu bip transisi / cooldown
void hitungAktuator() {
  unsigned long now = millis();
  prevLvLembap = lvLembap;
  prevLvCahaya = lvCahaya;

  dhtError = isnan(lastT) || isnan(lastH);
  lvLembap = dhtError ? 0 : levelLembap(lastH, prevLvLembap);
  lvCahaya = levelCahaya(lastLdrPersen);

  // Deteksi Mode Malam otomatis dari sensor LDR: jika ruangan gelap (< 5 %), redupkan LED dan senyapkan buzzer
  modeMalam = (lastLdrPersen < BATAS_MALAM_PERSEN);

  // Pilih aturan durasi tahan dan jeda pengingat sesuai Mode Demo vs Mode Harian
  int syaratTahan = modeDemo ? TAHAN_DEMO_SIKLUS : TAHAN_HARIAN_SIKLUS;
  unsigned long intervalCahaya = modeDemo ? BUZZER_CAHAYA_DEMO_MS : BUZZER_CAHAYA_HARIAN_MS;

  if (lvCahaya == 2) {
    tahanCahaya++; // hitung berapa siklus berturut-turut cahaya melewati 300 lux
    if (tahanCahaya >= syaratTahan && !cahayaSudahBunyi) {
      picuBip(2); // baru memenuhi syarat bahaya cahaya: bunyi 2x bip singkat
      lastBuzzerCahaya = now;
      cahayaSudahBunyi = true;
    } else if (cahayaSudahBunyi && (unsigned long)(now - lastBuzzerCahaya) >= intervalCahaya) {
      picuBip(1); // pengingat berkala cahaya berlebih (15 dtk demo / 5 mnt harian)
      lastBuzzerCahaya = now;
    }
  } else {
    tahanCahaya = 0; // reset penghitung jika cahaya sudah turun aman/waspada
    cahayaSudahBunyi = false;
  }

  if (!dhtError && lvLembap == 2) {
    tahanLembap++; // hitung berapa siklus berturut-turut kelembapan masuk Bahaya
    if (tahanLembap >= syaratTahan && !lembapPernahBunyi) {
      picuBip(1); // baru masuk bahaya kelembapan: bunyi 1x bip singkat saja
      lastBuzzerLembap = now;
      lembapPernahBunyi = true;
    } else if (lembapPernahBunyi && (unsigned long)(now - lastBuzzerLembap) >= BUZZER_LEMBAP_COOLDOWN_MS) {
      picuBip(1); // pengingat ulang setelah jeda tenang 30 menit
      lastBuzzerLembap = now;
    }
  } else {
    tahanLembap = 0;
    lembapPernahBunyi = false;
  }
}

// Gerakkan pin LED (PWM lembut) dan buzzer. Dipanggil tiap putaran loop, tanpa delay.
void gerakkanAktuator() {
  unsigned long now = millis();
  bool muted = isBuzzerMuted(now);
  if (!muted) muteSampai = 0;

  // Buzzer diam jika dimatikan pengguna (/mute) ATAU kamar gelap/tidur (Mode Malam)
  bool senyap   = muted || modeMalam;
  // Pilih tingkat kecerahan LED via PWM: lebih redup lagi saat Mode Malam
  int pwmAktif  = modeMalam ? LED_PWM_MALAM : LED_PWM_SIANG;

  bool merah  = dhtError || lvLembap > 0;
  bool kuning = lvCahaya > 0;
  bool bahaya = (lvLembap == 2 || lvCahaya == 2);
  bool bunyi  = bahaya && BUZZER_AKTIF && !senyap;

  // Mode uji manual 5 detik (lewat /uji?m=...), mengabaikan sensor agar mudah diuji kapan saja
  if (ujiSampai != 0 && (long)(ujiSampai - now) > 0) {
    merah  = (ujiMode == "merah"  || ujiMode == "semua");
    kuning = (ujiMode == "kuning" || ujiMode == "semua");
    bunyi  = (ujiMode == "buzzer" || ujiMode == "semua");

    merahLogis = merah;
    kuningLogis = kuning;
    buzzerLogis = bunyi;

    // LED tetap memakai analogWrite (bukan digitalWrite) agar konsisten dengan kanal PWM ESP32
    analogWrite(PIN_LED_MERAH,  merah  ? LED_PWM_SIANG : 0);
    analogWrite(PIN_LED_KUNING, kuning ? LED_PWM_SIANG : 0);
    digitalWrite(PIN_BUZZER,    bunyi  ? HIGH : LOW);
    return;
  }
  ujiSampai = 0;

  merahLogis = merah;
  kuningLogis = kuning;
  buzzerLogis = bunyi;

  // Pola fisik LED Merah (menggunakan sisa bagi millis() agar loop utama tidak pernah macet):
  // - DHT22 error: kedip ganda cepat (2x tiap 1,5 detik) sebagai tanda gangguan sensor
  // - Level 2 (Bahaya): denyut tenang 0,15 detik setiap 3 detik (hemat mata, tidak mengganggu saat malam)
  // - Level 1 (Waspada): nyala terus redup
  bool merahFisik = false;
  if (dhtError) {
    unsigned long f = now % 1500;
    merahFisik = (f < 150) || (f >= 300 && f < 450);
  } else if (lvLembap == 2) {
    merahFisik = (now % 3000 < 150);
  } else if (lvLembap == 1) {
    merahFisik = true;
  }

  // Pola fisik LED Kuning:
  // - Level 1 (Waspada 50-300 lux): nyala terus redup
  // - Level 2 (Bahaya > 300 lux): kedip cepat (0,25 dtk nyala / 0,25 dtk mati) karena cahaya langsung perlu segera ditutup tirainya
  bool kuningFisik = false;
  if (lvCahaya == 2) {
    kuningFisik = (now % 500 < 250);
  } else if (lvCahaya == 1) {
    kuningFisik = true;
  }

  // Pola fisik Buzzer: antrean bip singkat berbasis transisi & jeda tenang
  bool buzzerFisik = false;
  if (!bunyi) {
    sisaBip = 0;
    bipSedangNyala = false;
  } else {
    if (bipSedangNyala) {
      if ((unsigned long)(now - bipTimer) >= BUZZER_DURASI_MS) {
        bipSedangNyala = false;
        sisaBip--;
        bipTimer = now;
      }
    } else if (sisaBip > 0) {
      if ((unsigned long)(now - bipTimer) >= BUZZER_JEDA_ANTARBIP_MS) {
        bipSedangNyala = true;
        bipTimer = now;
      }
    }
    buzzerFisik = bipSedangNyala;
  }

  // Kirim kecerahan PWM ke LED (0..255) dan sinyal nyala/mati ke buzzer aktif
  analogWrite(PIN_LED_MERAH,  merahFisik  ? pwmAktif : 0);
  analogWrite(PIN_LED_KUNING, kuningFisik ? pwmAktif : 0);
  digitalWrite(PIN_BUZZER,    buzzerFisik ? HIGH : LOW);
}

// Tangani preflight CORS browser ketika mengirim header X-API-Key
void handleCorsOptions() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.sendHeader("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
  server.sendHeader("Access-Control-Allow-Headers", "Content-Type, X-API-Key");
  server.send(204);
}

// Periksa header X-API-Key untuk endpoint yang mengubah status atau menghapus buffer
bool cekApiKey() {
  if (apiKey.length() == 0) return true; // jika API Key belum disetel di Setup Portal, izinkan sementara
  String key = server.header("X-API-Key");
  if (key == apiKey) return true;
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.sendHeader("Cache-Control", "no-store");
  server.send(401, "application/json", "{\"error\":\"Akses ditolak: header X-API-Key kosong atau salah\"}");
  return false;
}

// Muat pengaturan WiFi, API Key, dan OTA Password dari memori flash internal ESP32
void muatPengaturan() {
  prefs.begin("bookshelf", true); // true = mode baca saja
  wifiSsid = prefs.getString("ssid", "");
  wifiPass = prefs.getString("pass", "");
  apiKey   = prefs.getString("apikey", "");
  otaPass  = prefs.getString("otapass", "");
  prefs.end();
}

String htmlEsc(const String& s) {
  String out = s;
  out.replace("&", "&amp;");
  out.replace("<", "&lt;");
  out.replace(">", "&gt;");
  out.replace("\"", "&quot;");
  return out;
}

// Halaman Setup Portal (http://192.168.4.1) untuk mengisi WiFi & API Key tanpa hardcode di source code
void handleSetupPage() {
  String h = "<!doctype html><html lang='id'><head><meta charset='utf-8'>";
  h += "<meta name='viewport' content='width=device-width,initial-scale=1'>";
  h += "<title>Setup Smart Bookshelf</title><style>";
  h += "body{font-family:system-ui,sans-serif;max-width:460px;margin:24px auto;padding:0 16px;line-height:1.5;color:#1a2230}";
  h += "label{display:block;margin:12px 0 4px;font-weight:600}input{width:100%;padding:9px;border:1px solid #bbb;border-radius:6px;box-sizing:border-box;font-size:15px}";
  h += "button{margin-top:16px;width:100%;padding:11px;font-size:16px;font-weight:700;background:#1b365d;color:#fff;border:0;border-radius:6px;cursor:pointer}";
  h += ".note{background:#f4f7fa;border:1px solid #cbd5e1;padding:10px 12px;border-radius:6px;font-size:14px;margin-bottom:12px}</style></head><body>";
  h += "<h2>Pengaturan Smart Bookshelf</h2>";
  h += "<div class='note'>Node ID: <b>" + htmlEsc(deviceId) + "</b><br>Isi WiFi 2,4 GHz dan API Key buatan Anda sendiri. Data disimpan aman di memori internal ESP32.</div>";
  h += "<form method='POST' action='/setup'>";
  if (!setupMode && apiKey.length() > 0) {
    h += "<label for='old_key'>API Key Lama (wajib untuk mengubah saat online)</label>";
    h += "<input id='old_key' name='old_key' type='password' required>";
  }
  h += "<label for='ssid'>Nama WiFi / Hotspot (2,4 GHz)</label>";
  h += "<input id='ssid' name='ssid' value='" + htmlEsc(wifiSsid) + "' required>";
  h += "<label for='pass'>Password WiFi (kosongkan jika tanpa password)</label>";
  h += "<input id='pass' name='pass' type='password' placeholder='Isi ulang password WiFi'>";
  h += "<label for='apikey'>API Key (bebas buat sendiri, samakan dengan app.py)</label>";
  h += "<input id='apikey' name='apikey' placeholder='mis. rakbuku-k1-rahasia'>";
  h += "<label for='otapass'>Password OTA (opsional, untuk upload via WiFi)</label>";
  h += "<input id='otapass' name='otapass' type='password' placeholder='Opsional'>";
  h += "<button type='submit'>Simpan &amp; Restart ESP32</button></form></body></html>";
  server.send(200, "text/html; charset=utf-8", h);
}

void handleSetupSave() {
  // Jika diakses saat sudah online dan API Key sudah terpasang, wajib cocokkan API Key lama dulu
  if (!setupMode && apiKey.length() > 0) {
    if (server.arg("old_key") != apiKey && server.header("X-API-Key") != apiKey) {
      server.send(401, "text/plain; charset=utf-8", "Ditolak: API Key lama salah.");
      return;
    }
  }
  String newSsid = server.arg("ssid");
  newSsid.trim();
  if (newSsid.length() == 0) {
    server.send(400, "text/plain; charset=utf-8", "Nama WiFi tidak boleh kosong.");
    return;
  }

  prefs.begin("bookshelf", false); // false = mode tulis
  prefs.putString("ssid", newSsid);
  prefs.putString("pass", server.arg("pass"));
  String newKey = server.arg("apikey");
  newKey.trim();
  if (newKey.length() > 0) prefs.putString("apikey", newKey);
  String newOta = server.arg("otapass");
  newOta.trim();
  if (newOta.length() > 0) prefs.putString("otapass", newOta);
  prefs.end();

  server.send(200, "text/html; charset=utf-8",
              "<html><body style='font-family:sans-serif;max-width:460px;margin:24px auto'>"
              "<h3>Pengaturan tersimpan</h3>"
              "<p>ESP32 sedang restart dan menyambung ke WiFi <b>" + htmlEsc(newSsid) + "</b>.</p>"
              "<p>Cek IP baru di Serial Monitor atau daftar perangkat hotspot Anda.</p></body></html>");
  delay(1500);
  ESP.restart();
}

// Uji aktuator tanpa menunggu kondisi sensor: POST /uji?m=merah|kuning|buzzer|semua|mati
void handleUji() {
  if (!cekApiKey()) return;
  String m = server.arg("m");
  if (m == "merah" || m == "kuning" || m == "buzzer" || m == "semua") {
    ujiMode = m;
    ujiSampai = millis() + 5000;
  } else {
    ujiMode = "";
    ujiSampai = 0;
    m = "mati";
  }
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.send(200, "text/plain; charset=utf-8", "Uji aktuator: " + m + " (5 detik)");
}

// Senyapkan buzzer sementara: POST /mute (toggle 1 jam), /mute?menit=60, atau /mute?menit=0 (aktifkan lagi)
void handleMute() {
  if (!cekApiKey()) return;
  unsigned long now = millis();
  if (server.hasArg("menit")) {
    long menit = server.arg("menit").toInt();
    if (menit <= 0) {
      muteSampai = 0;
    } else {
      muteSampai = now + (unsigned long)menit * 60000UL;
    }
  } else {
    if (isBuzzerMuted(now)) {
      muteSampai = 0;
    } else {
      muteSampai = now + MUTE_DURASI_MS;
    }
  }

  bool muted = isBuzzerMuted(now);
  unsigned long sisaDetik = muted ? ((unsigned long)(muteSampai - now) / 1000UL) : 0;
  String json = String("{\"muted\":") + (muted ? "true" : "false") +
                ",\"sisa_detik\":" + String(sisaDetik) + "}";
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", json);
}

// Kirim halaman PROGMEM secara bertahap per 1024 byte agar stabil di jaringan hotspot
void kirimProgmem(const char* html) {
  size_t len = strlen_P(html);
  server.sendHeader("Connection", "close");
  server.sendHeader("Cache-Control", "no-store");
  server.setContentLength(len);
  server.send(200, "text/html; charset=utf-8", "");
  const size_t CHUNK = 1024;
  size_t sent = 0;
  char buf[CHUNK + 1];
  while (sent < len) {
    size_t n = (len - sent > CHUNK) ? CHUNK : (len - sent);
    memcpy_P(buf, html + sent, n);
    buf[n] = '\0';
    server.sendContent(buf);
    sent += n;
  }
}

// Dashboard monitor rak buku
void handleRoot() {
  kirimProgmem(INDEX_HTML);
}

// Halaman penjelasan batas suhu, kelembapan, dan cahaya
void handleFyi() {
  kirimProgmem(FYI_HTML);
}

// Halaman tes sederhana
void handleTes() {
  String html = "<html><head>";
  html += "<meta name='viewport' content='width=device-width,initial-scale=1'>";
  html += "<meta http-equiv='refresh' content='3'></head>";
  html += "<body style='font-family:sans-serif;font-size:20px'>";
  html += "<h2>Tes Sensor ESP32</h2>";
  if (isnan(lastT) || isnan(lastH)) {
    html += "<p>DHT22 GAGAL dibaca</p>";
  } else {
    html += "<p>Suhu: " + String(lastT, 1) + " &deg;C</p>";
    html += "<p>Lembap: " + String(lastH, 1) + " %</p>";
  }
  html += "<p>Cahaya: " + String(lastLdrPersen, 1) + " % (ADC: " + String(lastLdr) + ")</p>";
  html += "</body></html>";
  server.send(200, "text/html", html);
}

// Simpan 1 sampel ke ring buffer offline di RAM ESP32
void simpanBuffer() {
  int idx = (bufHead + bufCount) % BUF_KAPASITAS;
  if (bufCount == BUF_KAPASITAS) {
    // Buffer penuh: timpa data paling lama
    idx = bufHead;
    bufHead = (bufHead + 1) % BUF_KAPASITAS;
  } else {
    bufCount++;
  }
  SampelBuf& s = bufOffline[idx];
  s.seq = seqCounter;
  s.uptime = millis() / 1000;
  s.temp = lastT;
  s.hum = lastH;
  s.ldr = lastLdrPersen;
  s.ldr_adc = lastLdr;
  s.lv_h = lvLembap;
  s.lv_l = lvCahaya;
  s.dht_error = dhtError;
  s.led_merah = merahLogis;
  s.led_kuning = kuningLogis;
  s.buzzer = buzzerLogis;
}

// Data JSON untuk dashboard / Flask / aplikasi lain
void handleData() {
  lastClientFetch = millis();
  bool muted = isBuzzerMuted(lastClientFetch);
  String json = "{\"device_id\":\"";
  json += deviceId;
  json += "\",\"seq\":" + String(seqCounter);
  json += ",\"temp\":";
  json += isnan(lastT) ? String("null") : String(lastT, 1);
  json += ",\"hum\":";
  json += isnan(lastH) ? String("null") : String(lastH, 1);
  json += ",\"ldr\":" + String(lastLdrPersen, 1);
  json += ",\"ldr_adc\":" + String(lastLdr);
  json += ",\"h_lo\":" + String(H_BAWAH, 1);
  json += ",\"h_hi\":" + String(H_ATAS, 1);
  json += ",\"h_bahaya\":" + String(H_BAHAYA, 1);
  json += ",\"l50\":" + String(LDR_PERSEN_50LUX, 1);
  json += ",\"l300\":" + String(LDR_PERSEN_300LUX, 1);
  json += String(",\"lcal\":") + (LDR_TERKALIBRASI ? "true" : "false");
  json += ",\"uptime\":" + String(lastClientFetch / 1000);
  json += ",\"rssi\":" + String(WiFi.RSSI());
  json += ",\"lv_h\":" + String(lvLembap);
  json += ",\"lv_l\":" + String(lvCahaya);
  json += String(",\"dht_error\":") + (dhtError ? "true" : "false");
  json += String(",\"led_merah\":") + (merahLogis ? "true" : "false");
  json += String(",\"led_kuning\":") + (kuningLogis ? "true" : "false");
  json += String(",\"buzzer\":") + (buzzerLogis ? "true" : "false");
  json += String(",\"buzzer_muted\":") + (muted ? "true" : "false");
  json += String(",\"mode_malam\":") + (modeMalam ? "true" : "false");
  json += String(",\"mode_demo\":") + (modeDemo ? "true" : "false");
  json += ",\"buf_count\":" + String(bufCount);
  json += "}";
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", json);
}

// Ganti antara Mode Demo (15 dtk, cepat) dan Mode Harian (5 menit, tahan 10 dtk) tanpa upload ulang
// Cara pakai: POST /mode?harian=1 atau POST /mode?demo=1
void handleMode() {
  if (!cekApiKey()) return;
  if (server.hasArg("harian") && server.arg("harian") == "1") {
    modeDemo = false;
  } else if (server.hasArg("demo") && server.arg("demo") == "1") {
    modeDemo = true;
  } else {
    modeDemo = !modeDemo;
  }
  // Reset penghitung tahan agar transisi mode langsung bersih
  tahanLembap = 0;
  tahanCahaya = 0;
  unsigned long intervalDtk = (modeDemo ? BUZZER_CAHAYA_DEMO_MS : BUZZER_CAHAYA_HARIAN_MS) / 1000UL;
  int tahanDtk = (modeDemo ? TAHAN_DEMO_SIKLUS : TAHAN_HARIAN_SIKLUS) * 2;
  String json = String("{\"mode\":\"") + (modeDemo ? "demo" : "harian") +
                "\",\"interval_cahaya_dtk\":" + String(intervalDtk) +
                ",\"tahan_dtk\":" + String(tahanDtk) + "}";
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", json);
}

// Langkah 1 dari 2-Step Handshake: kirim seluruh sampel buffer offline TANPA langsung menghapusnya.
// Data di RAM ESP32 baru boleh dihapus setelah server mengonfirmasi simpan via /buffer/ack?upto_seq=...
void handleBuffer() {
  lastClientFetch = millis();
  unsigned long lastSeq = 0;
  String json = "{\"device_id\":\"";
  json += deviceId;
  json += "\",\"count\":" + String(bufCount);
  String itemsJson = ",\"items\":[";
  for (int i = 0; i < bufCount; i++) {
    int idx = (bufHead + i) % BUF_KAPASITAS;
    const SampelBuf& s = bufOffline[idx];
    if (s.seq > lastSeq) lastSeq = s.seq;
    if (i > 0) itemsJson += ",";
    itemsJson += "{\"seq\":" + String(s.seq);
    itemsJson += ",\"uptime\":" + String(s.uptime);
    itemsJson += ",\"temp\":";
    itemsJson += isnan(s.temp) ? String("null") : String(s.temp, 1);
    itemsJson += ",\"hum\":";
    itemsJson += isnan(s.hum) ? String("null") : String(s.hum, 1);
    itemsJson += ",\"ldr\":" + String(s.ldr, 1);
    itemsJson += ",\"ldr_adc\":" + String(s.ldr_adc);
    itemsJson += ",\"lv_h\":" + String(s.lv_h);
    itemsJson += ",\"lv_l\":" + String(s.lv_l);
    itemsJson += String(",\"dht_error\":") + (s.dht_error ? "true" : "false");
    itemsJson += String(",\"led_merah\":") + (s.led_merah ? "true" : "false");
    itemsJson += String(",\"led_kuning\":") + (s.led_kuning ? "true" : "false");
    itemsJson += String(",\"buzzer\":") + (s.buzzer ? "true" : "false") + "}";
  }
  itemsJson += "]}";
  json += ",\"last_seq\":" + String(lastSeq) + itemsJson;
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", json);
}

// Langkah 2 dari 2-Step Handshake: server mengirim POST ACK setelah data aman tersimpan di riwayat.db
// Hanya menghapus sampel yang nomor urutnya <= upto_seq agar sampel baru yang masuk di tengah jalan tidak ikut terhapus
void handleBufferAck() {
  if (!cekApiKey()) return;
  lastClientFetch = millis();
  if (!server.hasArg("upto_seq")) {
    server.send(400, "application/json", "{\"error\":\"parameter upto_seq wajib diisi\"}");
    return;
  }
  unsigned long uptoSeq = (unsigned long)server.arg("upto_seq").toInt();
  int dihapus = 0;
  while (bufCount > 0 && bufOffline[bufHead].seq <= uptoSeq) {
    bufHead = (bufHead + 1) % BUF_KAPASITAS;
    bufCount--;
    dihapus++;
  }
  if (bufCount == 0) bufHead = 0;

  String json = "{\"status\":\"ACK_OK\",\"device_id\":\"";
  json += deviceId;
  json += "\",\"upto_seq\":" + String(uptoSeq);
  json += ",\"dihapus\":" + String(dihapus);
  json += ",\"sisa_buffer\":" + String(bufCount) + "}";
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", json);
}

void mulaiModeSetup() {
  setupMode = true;
  WiFi.disconnect(true, false);
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAP(AP_SETUP_SSID);

  const char* headerKeys[] = {"X-API-Key"};
  server.collectHeaders(headerKeys, 1);

  server.on("/", HTTP_GET, handleSetupPage);
  server.on("/setup", HTTP_GET, handleSetupPage);
  server.on("/setup", HTTP_POST, handleSetupSave);
  server.on("/data", HTTP_GET, handleData);
  server.begin();

  Serial.println("=== MODE SETUP WIFI AKTIF ===");
  Serial.print("1. Sambungkan HP/laptop ke WiFi: ");
  Serial.println(AP_SETUP_SSID);
  Serial.print("2. Buka browser ke: http://");
  Serial.println(WiFi.softAPIP());
}

void startNetwork() {
  ArduinoOTA.setHostname(hostName);
  if (otaPass.length() > 0) ArduinoOTA.setPassword(otaPass.c_str());
  ArduinoOTA.onStart([]() { logLine("OTA: mulai upload..."); });
  ArduinoOTA.onEnd([]() { logLine("OTA: selesai, restart"); });
  ArduinoOTA.onError([](ota_error_t e) { logLine("OTA error: " + String((int)e)); });
  ArduinoOTA.begin();

  // Daftarkan header X-API-Key agar WebServer ESP32 mau membacanya
  const char* headerKeys[] = {"X-API-Key"};
  server.collectHeaders(headerKeys, 1);

  server.on("/", HTTP_GET, handleRoot);
  server.on("/tes", HTTP_GET, handleTes);
  server.on("/fyi", HTTP_GET, handleFyi);
  server.on("/data", HTTP_GET, handleData);
  server.on("/buffer", HTTP_GET, handleBuffer);
  server.on("/setup", HTTP_GET, handleSetupPage);
  server.on("/setup", HTTP_POST, handleSetupSave);

  // Endpoint yang mengubah kondisi atau menghapus buffer wajib memakai metode POST + X-API-Key
  server.on("/buffer/ack", HTTP_POST, handleBufferAck);
  server.on("/buffer/ack", HTTP_OPTIONS, handleCorsOptions);
  server.on("/uji", HTTP_POST, handleUji);
  server.on("/uji", HTTP_OPTIONS, handleCorsOptions);
  server.on("/mute", HTTP_POST, handleMute);
  server.on("/mute", HTTP_OPTIONS, handleCorsOptions);
  server.on("/mode", HTTP_POST, handleMode);
  server.on("/mode", HTTP_OPTIONS, handleCorsOptions);
  server.begin();

  if (TELNET_AKTIF) {
    telnetServer.begin();
    telnetServer.setNoDelay(true);
  }

  netStarted = true;
  Serial.print("WiFi OK. IP: ");
  Serial.println(WiFi.localIP());
  Serial.println("Device ID: " + deviceId);
  Serial.println("Dashboard: http://" + WiFi.localIP().toString());
  Serial.println("Setup    : http://" + WiFi.localIP().toString() + "/setup");
  Serial.println("JSON     : http://" + WiFi.localIP().toString() + "/data");
  Serial.println("Buffer   : http://" + WiFi.localIP().toString() + "/buffer");
  Serial.println("API Key  : " + String(apiKey.length() > 0 ? "AKTIF" : "BELUM DISETEL"));
  if (TELNET_AKTIF) Serial.println("Telnet   : " + WiFi.localIP().toString() + " port 23");
}

void readSensors() {
  seqCounter++;
  lastT = dht.readTemperature();
  lastH = dht.readHumidity();

  // Rata-rata 16 bacaan supaya angka LDR tidak loncat-loncat
  long sum = 0;
  for (int i = 0; i < 16; i++) sum += analogRead(PIN_LDR);
  lastLdr = sum / 16;

  lastLdrPersen = hitungPersenLogaritmik(lastLdr);
  hitungAktuator();

  unsigned long now = millis();
  bool tanpaKlien = (WiFi.status() != WL_CONNECTED) || ((unsigned long)(now - lastClientFetch) >= 10000UL);
  if (tanpaKlien && (unsigned long)(now - lastBufSave) >= 10000UL) {
    simpanBuffer();
    lastBufSave = now;
  }

  if (isnan(lastT) || isnan(lastH)) {
    logLine("DHT22 GAGAL dibaca");
  } else {
    char buf[96];
    snprintf(buf, sizeof(buf), "Suhu: %.1f C | Lembap: %.1f %% | Cahaya: %.1f %% (ADC: %d)",
             lastT, lastH, lastLdrPersen, lastLdr);
    logLine(buf);
  }
}

void setup() {
  Serial.begin(115200);
  dht.begin();
  Serial.println("Tes sensor dimulai");

  pinMode(PIN_TOMBOL_BOOT, INPUT_PULLUP);
  pinMode(PIN_LED_MERAH, OUTPUT);
  pinMode(PIN_LED_KUNING, OUTPUT);
  pinMode(PIN_BUZZER, OUTPUT);
  // LED langsung memakai analogWrite agar kanal PWM ESP32 terpasang konsisten sejak awal
  analogWrite(PIN_LED_MERAH, 0);
  analogWrite(PIN_LED_KUNING, 0);
  digitalWrite(PIN_BUZZER, LOW);

  // Tes singkat saat menyala: merah redup, kuning redup, lalu bip buzzer
  analogWrite(PIN_LED_MERAH, LED_PWM_SIANG);  delay(300); analogWrite(PIN_LED_MERAH, 0);
  analogWrite(PIN_LED_KUNING, LED_PWM_SIANG); delay(300); analogWrite(PIN_LED_KUNING, 0);
  if (BUZZER_AKTIF) { digitalWrite(PIN_BUZZER, HIGH); delay(120); digitalWrite(PIN_BUZZER, LOW); }

  WiFi.mode(WIFI_STA);
  // Bentuk ID unik otomatis dari 6 digit akhir MAC Address bawaan pabrik agar tidak bentrok jika memakai banyak ESP32
  uint64_t mac = ESP.getEfuseMac();
  char idBuf[16];
  snprintf(idBuf, sizeof(idBuf), "rak-%06X", (uint32_t)((mac >> 24) & 0xFFFFFF));
  deviceId = String(idBuf);
  Serial.println("Device ID unik: " + deviceId);
  WiFi.setHostname(hostName);

  muatPengaturan();
  if (wifiSsid.length() == 0) {
    Serial.println("Belum ada WiFi tersimpan. Membuka Setup Portal...");
    mulaiModeSetup();
    return;
  }

  WiFi.begin(wifiSsid.c_str(), wifiPass.c_str());
  Serial.print("Menyambung ke WiFi ");
  Serial.print(wifiSsid);
  int tries = 0;
  while (WiFi.status() != WL_CONNECTED && tries < 30) {
    delay(500);
    Serial.print(".");
    tries++;
  }
  Serial.println();

  if (WiFi.status() == WL_CONNECTED) {
    startNetwork();
  } else {
    Serial.println("WiFi tidak ditemukan. Membuka Setup Portal (tahan tombol BOOT 3 dtk kapan saja untuk ganti WiFi).");
    mulaiModeSetup();
  }
}

void loop() {
  unsigned long now = millis();

  // Jika tombol fisik BOOT (GPIO 0) ditahan 3 detik, buka Setup Portal agar bisa pindah WiFi tanpa upload ulang
  if (!setupMode) {
    if (digitalRead(PIN_TOMBOL_BOOT) == LOW) {
      if (bootTekanMulai == 0) bootTekanMulai = now;
      else if ((unsigned long)(now - bootTekanMulai) >= 3000UL) {
        mulaiModeSetup();
      }
    } else {
      bootTekanMulai = 0;
    }
  }

  if (setupMode) {
    server.handleClient();
  } else if (WiFi.status() == WL_CONNECTED) {
    if (!netStarted) startNetwork();
    ArduinoOTA.handle();
    server.handleClient();

    if (TELNET_AKTIF && telnetServer.hasClient()) {
      if (telnetClient && telnetClient.connected()) telnetClient.stop();
      telnetClient = telnetServer.available();
      telnetClient.println("Terhubung ke ESP32 sensor");
    }
  } else if ((unsigned long)(now - lastReconnect) >= 10000UL) {
    lastReconnect = now;
    WiFi.reconnect();
  }

  if ((unsigned long)(now - lastRead) >= 2000UL) {
    lastRead = now;
    readSensors();
  }

  gerakkanAktuator();
}
