// SPDX-License-Identifier: GPL-3.0-or-later
#include "webserver.h"
#include "config.h"
#include "net.h"
#include "cam.h"
#include "esp_http_server.h"
#include "esp_system.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <string>
#include <map>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

static const char *TAG = "web";
static httpd_handle_t gSrv = nullptr;
static deskbot_web_hooks_t gHooks = {};

static std::string htmlEsc(const std::string &s) {
  std::string o;
  o.reserve(s.size());
  for (char c : s) {
    if (c == '&') o += "&amp;";
    else if (c == '<') o += "&lt;";
    else if (c == '>') o += "&gt;";
    else if (c == '"') o += "&quot;";
    else o.push_back(c);
  }
  return o;
}

static std::string jsonEsc(const char *src) {
  std::string o;
  if (!src) return o;
  for (const char *p = src; *p; p++) {
    unsigned char c = (unsigned char)*p;
    if (c == '"') o += "\\\"";
    else if (c == '\\') o += "\\\\";
    else if (c == '\n') o += "\\n";
    else if (c == '\r') o += "\\r";
    else if (c == '\t') o += "\\t";
    else if (c >= 0x20) o.push_back((char)c);
  }
  return o;
}

static std::string urlDec(const std::string &s) {
  std::string o;
  for (size_t i = 0; i < s.size(); i++) {
    if (s[i] == '+') o.push_back(' ');
    else if (s[i] == '%' && i + 2 < s.size()) {
      char hex[3] = {s[i + 1], s[i + 2], 0};
      o.push_back((char)strtol(hex, nullptr, 16));
      i += 2;
    } else o.push_back(s[i]);
  }
  return o;
}

static std::map<std::string, std::string> parseForm(const std::string &body) {
  std::map<std::string, std::string> m;
  size_t i = 0;
  while (i < body.size()) {
    size_t amp = body.find('&', i);
    if (amp == std::string::npos) amp = body.size();
    std::string kv = body.substr(i, amp - i);
    size_t eq = kv.find('=');
    if (eq != std::string::npos) m[urlDec(kv.substr(0, eq))] = urlDec(kv.substr(eq + 1));
    i = amp + 1;
  }
  return m;
}

// Lightweight JSON string value extractor (no extra dependency)
static std::string jsonGetStr(const std::string &body, const char *key) {
  std::string needle = std::string("\"") + key + "\"";
  size_t pos = body.find(needle);
  if (pos == std::string::npos) return "";
  pos = body.find(':', pos + needle.size());
  if (pos == std::string::npos) return "";
  while (pos + 1 < body.size() && (body[pos + 1] == ' ' || body[pos + 1] == '\t')) pos++;
  if (pos + 1 >= body.size() || body[pos + 1] != '"') return "";
  pos += 2;
  std::string out;
  while (pos < body.size() && body[pos] != '"') {
    if (body[pos] == '\\' && pos + 1 < body.size()) {
      pos++;
      if (body[pos] == 'n') out.push_back(' ');
      else if (body[pos] == 'r') out.push_back(' ');
      else if (body[pos] == 't') out.push_back(' ');
      else out.push_back(body[pos]);
    } else {
      out.push_back(body[pos]);
    }
    pos++;
  }
  return out;
}

static std::string readBody(httpd_req_t *r, size_t maxLen) {
  if (r->content_len <= 0 || (size_t)r->content_len > maxLen) return "";
  std::string body(r->content_len, '\0');
  int got = 0;
  while (got < r->content_len) {
    int n = httpd_req_recv(r, &body[got], r->content_len - got);
    if (n <= 0) break;
    got += n;
  }
  body.resize(got);
  return body;
}

static std::string getParam(const std::string &body, const char *key) {
  std::string v = jsonGetStr(body, key);
  if (!v.empty()) return v;
  auto f = parseForm(body);
  return f.count(key) ? f[key] : "";
}

static void addCors(httpd_req_t *r) {
  httpd_resp_set_hdr(r, "Access-Control-Allow-Origin", "*");
  httpd_resp_set_hdr(r, "Access-Control-Allow-Methods", "GET, POST, OPTIONS");
  httpd_resp_set_hdr(r, "Access-Control-Allow-Headers", "Content-Type");
}

static esp_err_t onOptions(httpd_req_t *r) {
  addCors(r);
  httpd_resp_set_status(r, "204 No Content");
  httpd_resp_send(r, nullptr, 0);
  return ESP_OK;
}

static const char INDEX_HTML[] = R"DESKBOT_HTML(<!doctype html>
<html lang="ro">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1,viewport-fit=cover">
<meta name="theme-color" content="#0e1114">
<meta name="apple-mobile-web-app-capable" content="yes">
<meta name="apple-mobile-web-app-status-bar-style" content="black-translucent">
<title>Deskbot · Panou Local</title>
<style>
:root{--bg:#0e1114;--card:#15191e;--line:#262c33;--fg:#eceff3;--mut:#94a0ad;--acc:#4cc2a1;--acc-fg:#06201a}
*{box-sizing:border-box;-webkit-tap-highlight-color:transparent}
html,body{margin:0;background:var(--bg);color:var(--fg);font:15px/1.45 system-ui,-apple-system,sans-serif;overflow-x:hidden}
body{padding-bottom:env(safe-area-inset-bottom)}
header{position:sticky;top:0;z-index:5;background:rgba(14,17,20,.96);backdrop-filter:blur(8px);border-bottom:1px solid var(--line);padding:calc(10px + env(safe-area-inset-top)) 14px 10px;display:flex;align-items:center;justify-content:space-between;gap:10px;flex-wrap:wrap}
.brand{font-weight:700;font-size:16px;letter-spacing:-.02em}
.net{font:11px ui-monospace,monospace;color:var(--acc);word-break:break-all}
nav{display:flex;gap:6px;overflow-x:auto;max-width:100%;padding-bottom:2px;scrollbar-width:none}
nav::-webkit-scrollbar{display:none}
nav a{color:var(--mut);text-decoration:none;font-size:13px;font-weight:500;padding:8px 12px;min-height:38px;display:inline-flex;align-items:center;white-space:nowrap;border:1px solid var(--line);border-radius:10px;touch-action:manipulation}
nav a:hover,nav a:active{color:var(--fg);border-color:var(--acc)}
main{max-width:1040px;margin:0 auto;padding:14px;display:grid;grid-template-columns:1.25fr .95fr;gap:14px}
@media(max-width:820px){main{grid-template-columns:1fr;padding:12px}}
@media(max-width:520px){header{flex-direction:column;align-items:stretch;gap:8px}nav{width:100%}.card{padding:14px;border-radius:14px}}
.card{background:var(--card);border:1px solid var(--line);border-radius:16px;padding:16px}
.bezel{background:#050708;border:1px solid #262c33;border-radius:12px;padding:10px;display:flex;flex-direction:column;align-items:center;gap:6px}
canvas{width:100%;max-width:512px;aspect-ratio:2/1;background:#000;border-radius:6px;image-rendering:pixelated}
.sub{font:13px ui-monospace,monospace;color:var(--acc);min-height:20px;text-align:center;word-break:break-word}
.moods{display:grid;grid-template-columns:repeat(3,1fr);gap:8px;margin-top:12px}
.acts{display:grid;grid-template-columns:repeat(3,1fr);gap:8px;margin-top:10px}
@media(max-width:420px){.acts{grid-template-columns:1fr 1fr}.acts .wide{grid-column:span 2}}
.formrow{display:flex;gap:8px;margin-top:10px;flex-wrap:wrap}
.formrow input{flex:1;min-width:160px}
.formrow button{min-width:104px}
button{font:inherit;font-size:13px;font-weight:600;min-height:44px;padding:8px 12px;border-radius:10px;border:1px solid var(--line);background:#1b2026;color:var(--fg);cursor:pointer;touch-action:manipulation}
button:hover,button:active{border-color:var(--acc)}
button.pri{background:var(--acc);color:var(--acc-fg);border-color:var(--acc)}
button.act{background:#122923;border-color:var(--acc);color:var(--acc)}
input{width:100%;font:inherit;font-size:16px;min-height:44px;padding:10px 12px;border-radius:10px;border:1px solid var(--line);background:#0e1114;color:var(--fg)}
input:focus{outline:none;border-color:var(--acc)}
.kv{display:grid;grid-template-columns:repeat(2,1fr);gap:8px;font:12px ui-monospace,monospace}
.kvi{background:#0e1114;border:1px solid var(--line);border-radius:10px;padding:9px 10px;min-width:0}
.kvi span{display:block;color:var(--mut);font-size:11px;margin-bottom:2px}
.kvi b{display:block;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
img.cam{width:100%;border-radius:10px;background:#000;border:1px solid var(--line);display:block;min-height:150px;object-fit:cover}
h2{font-size:14px;margin:0 0 10px;color:var(--fg)}
footer{max-width:1040px;margin:0 auto;padding:6px 14px 24px;color:var(--mut);font-size:12px;display:flex;justify-content:space-between;flex-wrap:wrap;gap:6px}
footer a{color:var(--acc);text-decoration:none}
</style>
</head>
<body>
<header>
  <div>
    <div class="brand">Deskbot ESP32-S3</div>
    <div class="net" id="addr">http://deskbot.local</div>
  </div>
  <nav>
    <a href="/">Panou</a>
    <a href="/config">Configurare</a>
    <a href="/api/status">JSON</a>
    <a href="/license">GPLv3</a>
  </nav>
</header>
<main>
  <section class="card">
    <div class="bezel">
      <canvas id="oled" width="128" height="64"></canvas>
      <div class="sub" id="sub">Pornit si conectat</div>
    </div>
    <div class="moods" id="moods"></div>
    <div class="acts">
      <button class="pri wide" onclick="post('/api/wake',{})">Ascultă acum</button>
      <button onclick="post('/api/show-ip',{})">Arată IP</button>
      <button onclick="say('')">Curăță text</button>
    </div>
    <form class="formrow" onsubmit="event.preventDefault();say(msg.value);msg.value=''">
      <input id="msg" placeholder="Text scurt pe OLED..." maxlength="120">
      <button class="pri" type="submit">Afișează</button>
    </form>
    <form class="formrow" onsubmit="event.preventDefault();chat(ask.value);ask.value=''">
      <input id="ask" placeholder="Comandă / întrebare AI...">
      <button type="submit">Trimite AI</button>
    </form>
  </section>
  <div style="display:flex;flex-direction:column;gap:14px">
    <section class="card">
      <h2>Rețea &amp; stare robot</h2>
      <div class="kv">
        <div class="kvi"><span>IP Rețea</span><b id="st-ip">-</b></div>
        <div class="kvi"><span>mDNS</span><b id="st-mdns">deskbot.local</b></div>
        <div class="kvi"><span>WiFi / Semnal</span><b id="st-wifi">-</b></div>
        <div class="kvi"><span>Expresie</span><b id="st-mood">neutral</b></div>
        <div class="kvi"><span>Heap / PSRAM</span><b id="st-mem">-</b></div>
        <div class="kvi"><span>Uptime</span><b id="st-up">-</b></div>
      </div>
    </section>
    <section class="card">
      <div style="display:flex;align-items:center;justify-content:space-between;gap:8px;margin-bottom:8px">
        <h2 style="margin:0">Cameră OV5640</h2>
        <button onclick="snap()">Captură poză</button>
      </div>
      <img class="cam" id="cam" alt="Apasă Captură poză pentru imagine live">
      <div id="cam-note" style="font-size:12px;color:var(--mut);margin-top:6px">On-demand ca să nu blocheze detecția de prezență.</div>
    </section>
  </div>
</main>
<footer>
  <span>Licență: <a href="/license">GNU GPL v3.0</a> · Port 80 activ permanent</span>
  <span id="st-hw">ESP32-S3 N16R8</span>
</footer>
<script>
const MOODS=[['neutral','Neutru'],['happy','Vesel'],['sad','Trist'],['think','Gândește'],['angry','Furios'],['sleepy','Somnoros'],['love','Love'],['surprised','Mirat'],['wink','Clipit']];
let state={mood:'neutral',listening:false,away:false};
const mb=document.getElementById('moods');
MOODS.forEach(([m,lbl])=>{const b=document.createElement('button');b.textContent=lbl;b.dataset.m=m;b.onclick=()=>post('/api/mood',{mood:m});mb.appendChild(b);});
async function post(u,d){await fetch(u,{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify(d)});setTimeout(poll,120);}
function say(t){post('/api/say',{text:t,mood:t?'happy':'neutral'});}
function chat(t){if(t.trim())post('/api/chat',{message:t.trim()});}
function snap(){const img=document.getElementById('cam');const n=document.getElementById('cam-note');n.textContent='Se capturează...';img.onload=()=>{n.textContent='Captură: '+new Date().toLocaleTimeString('ro-RO');};img.onerror=()=>{n.textContent='Camera nu este disponibilă.';};img.src='/api/cam?t='+Date.now();}
async function poll(){try{const r=await fetch('/api/status');if(!r.ok)return;const s=await r.json();state=s;document.getElementById('addr').textContent=s.url+' · '+s.mdns_url;document.getElementById('st-ip').textContent=s.ip;document.getElementById('st-mdns').textContent=s.mdns;document.getElementById('st-wifi').textContent=(s.ssid||'-')+' ('+s.rssi+' dBm)';document.getElementById('st-mood').textContent=s.mood+(s.busy?' (AI)':'');document.getElementById('st-mem').textContent=Math.round(s.free_heap/1024)+'K / '+Math.round(s.free_psram/1024)+'K';const m=Math.floor(s.uptime_s/60),sc=s.uptime_s%60;document.getElementById('st-up').textContent=m+'m '+sc+'s';document.getElementById('st-hw').textContent='Cam: '+(s.cam_ok?'OK':'OFF')+' · Mic: '+(s.mic_ok?'OK':'OFF');document.getElementById('sub').textContent=s.subtitle||'';document.querySelectorAll('#moods button').forEach(b=>b.classList.toggle('act',b.dataset.m===s.mood));}catch(e){}}
poll();setInterval(poll,1500);
const cv=document.getElementById('oled'),cx=cv.getContext('2d');
function rr(x,y,w,h,r){cx.beginPath();cx.roundRect(x,y,w,h,r);cx.fill();}
function draw(t){cx.fillStyle='#000';cx.fillRect(0,0,128,64);cx.fillStyle='#fff';const m=state.mood||'neutral';const bp=Math.sin(t/2600)>0.985?0.15:1;let h=m==='sleepy'?10:m==='happy'?24:m==='angry'?18:28;h=Math.max(4,h*bp);const y=state.subtitle?8:16+(28-h)/2;const lx=22+Math.sin(t/1900)*2,rx=74+Math.sin(t/1900)*2;rr(lx,y,32,h,8);rr(rx,y,32,m==='wink'?4:h,8);if(state.listening){cx.fillStyle='#4cc2a1';cx.beginPath();cx.arc(122,6,3,0,Math.PI*2);cx.fill();}requestAnimationFrame(draw);}
requestAnimationFrame(draw);
</script>
</body>
</html>
)DESKBOT_HTML";

static esp_err_t onRoot(httpd_req_t *r) {
  httpd_resp_set_type(r, "text/html; charset=utf-8");
  httpd_resp_send(r, INDEX_HTML, sizeof(INDEX_HTML) - 1);
  return ESP_OK;
}

static esp_err_t onLicense(httpd_req_t *r) {
  const char *txt =
    "Deskbot ESP-IDF Firmware & Web Server\n"
    "Copyright (c) 2026 Ernest Bodisteanu\n"
    "\n"
    "Acest program este software liber: il puteti redistribui si/sau modifica\n"
    "in termenii licentei GNU General Public License publicata de Free Software\n"
    "Foundation, versiunea 3 sau (la alegerea dvs.) orice versiune ulterioara.\n"
    "\n"
    "Textul complet se afla in fisierul LICENSE din pachetul sursa:\n"
    "https://www.gnu.org/licenses/gpl-3.0.txt\n";
  httpd_resp_set_type(r, "text/plain; charset=utf-8");
  httpd_resp_send(r, txt, strlen(txt));
  return ESP_OK;
}

static esp_err_t onConfig(httpd_req_t *r) {
  deskbot_cfg_t c;
  config_load(&c);
  char ipbuf[24] = {0};
  net_ip(ipbuf, sizeof(ipbuf));
  std::string h =
    "<!doctype html><html lang=ro><meta charset=utf-8><meta name=viewport content='width=device-width,initial-scale=1,viewport-fit=cover'><meta name=theme-color content='#0e1114'><title>Deskbot Configurare</title>"
    "<style>body{background:#0e1114;color:#eceff3;font:15px system-ui;margin:auto;padding:20px;max-width:520px}"
    "input,select,button{width:100%;box-sizing:border-box;font:inherit;font-size:16px;min-height:46px;padding:11px;margin:4px 0 12px;border-radius:10px;border:1px solid #262c33;background:#15191e;color:#eceff3;touch-action:manipulation}"
    "button{background:#4cc2a1;color:#06201a;font-weight:700;border:0;cursor:pointer}label{font-size:12px;color:#94a0ad}a{color:#4cc2a1}</style>"
    "<p><a href=/>&larr; Înapoi la Panou</a></p>"
    "<h2>Configurare Deskbot</h2>"
    "<p style='color:#94a0ad;font-size:13px'>Activ pe: <code>http://" + htmlEsc(ipbuf) + "</code> și <code>http://" DESKBOT_HOSTNAME ".local</code></p>"
    "<form method=post action=/save>"
    "<label>WiFi (2.4 GHz)</label><input name=ssid value=\"" + htmlEsc(c.ssid) + "\">"
    "<label>Parola WiFi (" + std::string(c.pass[0] ? "salvată; gol = păstrează" : "NESALVATĂ") + ")</label><input name=pass type=password>"
    "<label>Cheie Groq (" + std::string(c.groq_key[0] ? "salvată; - șterge" : "lipsă") + ")</label><input name=groq type=password placeholder='gsk_...'>"
    "<label>Cheie Gemini rezervă (" + std::string(c.gemini_key[0] ? "salvată; - șterge" : "lipsă") + ")</label><input name=gemini type=password placeholder='AIza...'>"
    "<label>Activare microfon</label><select name=wake>"
    "<option value=0" + std::string(c.wake == 0 ? " selected" : "") + ">Wake word \"Hi ESP\"</option>"
    "<option value=1" + std::string(c.wake == 1 ? " selected" : "") + ">Buton BOOT</option>"
    "<option value=2" + std::string(c.wake == 2 ? " selected" : "") + ">Mereu ascult</option></select>"
    "<label>MAC PC pentru Wake-on-LAN</label><input name=mac value=\"" + htmlEsc(c.mac) + "\" placeholder='aa:bb:cc:dd:ee:ff'>"
    "<details><summary style='margin:8px 0;cursor:pointer;color:#4cc2a1'>Hardware / Pini (avansat)</summary>"
    "<label>Tip OLED</label><select name=sh1106><option value=0" + std::string(c.sh1106 ? "" : " selected") + ">SSD1306</option><option value=1" + std::string(c.sh1106 ? " selected" : "") + ">SH1106</option></select>"
    "<label>Camera răsturnată</label><select name=mirror><option value=0" + std::string(c.mirror ? "" : " selected") + ">Nu</option><option value=1" + std::string(c.mirror ? " selected" : "") + ">Da</option></select>"
    "<label>OLED SDA</label><input name=sda value=" + std::to_string(c.sda) + ">"
    "<label>OLED SCL</label><input name=scl value=" + std::to_string(c.scl) + ">"
    "<label>Mic SCK</label><input name=sck value=" + std::to_string(c.sck) + ">"
    "<label>Mic WS</label><input name=ws value=" + std::to_string(c.ws) + ">"
    "<label>Mic SD</label><input name=sd value=" + std::to_string(c.sd) + ">"
    "<label>Pini LOW</label><input name=lowpins value=\"" + htmlEsc(c.low_pins) + "\">"
    "<label>Pini HIGH</label><input name=highpins value=\"" + htmlEsc(c.high_pins) + "\">"
    "<label>Camera (14 pini)</label><input name=campins value=\"" + htmlEsc(c.cam_pins) + "\">"
    "</details><button>Salvează setările</button></form>"
    "<p style='font-size:12px;color:#7c8794'>Licență <a href=/license>GNU GPL v3.0</a></p>";
  httpd_resp_set_type(r, "text/html; charset=utf-8");
  httpd_resp_send(r, h.c_str(), h.size());
  return ESP_OK;
}

static esp_err_t onSave(httpd_req_t *r) {
  std::string body = readBody(r, 8192);
  if (body.empty()) {
    httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "invalid body");
    return ESP_FAIL;
  }
  auto f = parseForm(body);
  deskbot_cfg_t oldc;
  config_load(&oldc);

  auto saveKey = [&](const char *k, const std::string &v) {
    if (v == "-") config_erase_key(k);
    else if (!v.empty()) config_set_str(k, v.c_str());
  };
  bool wifiChanged = (!f["ssid"].empty() && f["ssid"] != oldc.ssid) || !f["pass"].empty();
  if (!f["ssid"].empty()) config_set_str("ssid", f["ssid"].c_str());
  if (!f["pass"].empty()) config_set_str("pass", f["pass"].c_str());
  saveKey("groqkey", f["groq"]);
  saveKey("geminikey", f["gemini"]);
  config_set_str("mac", f["mac"].c_str());
  if (f.count("wake"))   config_set_int("wake", atoi(f["wake"].c_str()));
  if (f.count("sh1106")) config_set_int("sh1106", atoi(f["sh1106"].c_str()));
  if (f.count("mirror")) config_set_int("mirror", atoi(f["mirror"].c_str()));
  const char *pinKeys[] = {"sda", "scl", "sck", "ws", "sd"};
  for (const char *k : pinKeys) {
    if (!f[k].empty()) config_set_int(k, atoi(f[k].c_str()));
  }
  if (f.count("lowpins"))  config_set_str("lowpins", f["lowpins"].c_str());
  if (f.count("highpins")) config_set_str("highpins", f["highpins"].c_str());
  if (!f["campins"].empty()) config_set_str("campins", f["campins"].c_str());

  const std::string head =
    "<!doctype html><html lang=ro><meta charset=utf-8><meta name=viewport content='width=device-width,initial-scale=1'>"
    "<body style='background:#0e1114;color:#eceff3;font:16px system-ui;padding:30px;max-width:480px;margin:auto'>";
  httpd_resp_set_type(r, "text/html; charset=utf-8");
  std::string m = head + "<b>Setări salvate în NVS.</b><br><br>Repornesc robotul ca să aplic toate schimbările... "
    + (wifiChanged ? "Reconectare la noua rețea WiFi." : "Va reveni la http://" DESKBOT_HOSTNAME ".local")
    + "<br><br><a style=color:#4cc2a1 href=/>Înapoi la panou</a>";
  httpd_resp_send(r, m.c_str(), m.size());
  vTaskDelay(pdMS_TO_TICKS(1000));
  esp_restart();
  return ESP_OK;
}

static esp_err_t onStatus(httpd_req_t *r) {
  addCors(r);
  deskbot_web_status_t st = {};
  if (gHooks.get_status) gHooks.get_status(&st);
  std::string j = "{";
  j += "\"ip\":\"" + jsonEsc(st.ip) + "\",";
  j += "\"mdns\":\"" + jsonEsc(st.mdns) + "\",";
  j += "\"url\":\"http://" + jsonEsc(st.ip) + "\",";
  j += "\"mdns_url\":\"http://" + jsonEsc(st.mdns) + "\",";
  j += "\"ssid\":\"" + jsonEsc(st.ssid) + "\",";
  j += "\"rssi\":" + std::to_string(st.rssi) + ",";
  j += "\"wake_mode\":" + std::to_string(st.wake_mode) + ",";
  j += "\"mood\":\"" + jsonEsc(st.mood) + "\",";
  j += "\"subtitle\":\"" + jsonEsc(st.subtitle) + "\",";
  j += "\"cam_ok\":" + std::string(st.cam_ok ? "true" : "false") + ",";
  j += "\"mic_ok\":" + std::string(st.mic_ok ? "true" : "false") + ",";
  j += "\"listening\":" + std::string(st.listening ? "true" : "false") + ",";
  j += "\"busy\":" + std::string(st.busy ? "true" : "false") + ",";
  j += "\"away\":" + std::string(st.away ? "true" : "false") + ",";
  j += "\"moving\":" + std::string(st.moving ? "true" : "false") + ",";
  j += "\"free_heap\":" + std::to_string(st.free_heap) + ",";
  j += "\"free_psram\":" + std::to_string(st.free_psram) + ",";
  j += "\"uptime_s\":" + std::to_string(st.uptime_s) + ",";
  j += "\"license\":\"" DESKBOT_LICENSE "\"";
  j += "}";
  httpd_resp_set_type(r, "application/json; charset=utf-8");
  httpd_resp_set_hdr(r, "Cache-Control", "no-store");
  httpd_resp_send(r, j.c_str(), j.size());
  return ESP_OK;
}

static esp_err_t onMood(httpd_req_t *r) {
  addCors(r);
  std::string body = readBody(r, 512);
  std::string m = getParam(body, "mood");
  if (!m.empty() && gHooks.set_mood) gHooks.set_mood(m.c_str());
  httpd_resp_set_type(r, "application/json");
  httpd_resp_sendstr(r, "{\"ok\":true}");
  return ESP_OK;
}

static esp_err_t onSay(httpd_req_t *r) {
  addCors(r);
  std::string body = readBody(r, 1024);
  std::string text = getParam(body, "text");
  std::string mood = getParam(body, "mood");
  if (gHooks.set_subtitle) gHooks.set_subtitle(text.c_str(), mood.empty() ? "happy" : mood.c_str());
  httpd_resp_set_type(r, "application/json");
  httpd_resp_sendstr(r, "{\"ok\":true}");
  return ESP_OK;
}

static esp_err_t onWake(httpd_req_t *r) {
  addCors(r);
  if (gHooks.trigger_wake) gHooks.trigger_wake();
  httpd_resp_set_type(r, "application/json");
  httpd_resp_sendstr(r, "{\"ok\":true}");
  return ESP_OK;
}

static esp_err_t onShowIp(httpd_req_t *r) {
  addCors(r);
  if (gHooks.trigger_show_ip) gHooks.trigger_show_ip();
  httpd_resp_set_type(r, "application/json");
  httpd_resp_sendstr(r, "{\"ok\":true}");
  return ESP_OK;
}

static esp_err_t onChat(httpd_req_t *r) {
  addCors(r);
  std::string body = readBody(r, 1024);
  std::string msg = getParam(body, "message");
  if (msg.empty()) {
    httpd_resp_set_status(r, "400 Bad Request");
    httpd_resp_set_type(r, "application/json");
    httpd_resp_sendstr(r, "{\"ok\":false,\"error\":\"empty message\"}");
    return ESP_OK;
  }
  if (gHooks.queue_chat) gHooks.queue_chat(msg.c_str());
  httpd_resp_set_type(r, "application/json");
  httpd_resp_sendstr(r, "{\"ok\":true,\"queued\":true}");
  return ESP_OK;
}

static esp_err_t onCam(httpd_req_t *r) {
  addCors(r);
  if (!cam_ok()) {
    httpd_resp_set_status(r, "503 Service Unavailable");
    httpd_resp_set_type(r, "application/json");
    httpd_resp_sendstr(r, "{\"error\":\"camera unavailable\"}");
    return ESP_OK;
  }
  uint8_t *jpg = nullptr;
  size_t len = 0;
  if (!cam_photo(&jpg, &len) || !jpg || len == 0) {
    httpd_resp_set_status(r, "500 Internal Server Error");
    httpd_resp_set_type(r, "application/json");
    httpd_resp_sendstr(r, "{\"error\":\"capture failed\"}");
    return ESP_OK;
  }
  httpd_resp_set_type(r, "image/jpeg");
  httpd_resp_set_hdr(r, "Cache-Control", "no-store");
  esp_err_t res = httpd_resp_send(r, (const char *)jpg, len);
  free(jpg);
  return res;
}

static void reg(const char *uri, httpd_method_t method, esp_err_t (*handler)(httpd_req_t *)) {
  httpd_uri_t u = {};
  u.uri = uri;
  u.method = method;
  u.handler = handler;
  httpd_register_uri_handler(gSrv, &u);
}

bool webserver_start(const deskbot_web_hooks_t *hooks) {
  if (gSrv) return true;
  if (hooks) gHooks = *hooks;
  httpd_config_t hc = HTTPD_DEFAULT_CONFIG();
  hc.server_port = 80;
  hc.max_uri_handlers = 16;
  hc.stack_size = 10240;
  hc.lru_purge_enable = true;
  hc.uri_match_fn = httpd_uri_match_wildcard;
  if (httpd_start(&gSrv, &hc) != ESP_OK) {
    ESP_LOGE(TAG, "Nu pot porni serverul web pe portul 80");
    gSrv = nullptr;
    return false;
  }
  reg("/", HTTP_GET, onRoot);
  reg("/config", HTTP_GET, onConfig);
  reg("/save", HTTP_POST, onSave);
  reg("/license", HTTP_GET, onLicense);
  reg("/api/status", HTTP_GET, onStatus);
  reg("/api/mood", HTTP_POST, onMood);
  reg("/api/say", HTTP_POST, onSay);
  reg("/api/wake", HTTP_POST, onWake);
  reg("/api/show-ip", HTTP_POST, onShowIp);
  reg("/api/chat", HTTP_POST, onChat);
  reg("/api/cam", HTTP_GET, onCam);
  reg("/api/*", HTTP_OPTIONS, onOptions);

  char ipbuf[24] = {0};
  net_ip(ipbuf, sizeof(ipbuf));
  ESP_LOGI(TAG, "Server web activ permanent: http://%s | http://%s.local", ipbuf, DESKBOT_HOSTNAME);
  return true;
}

void webserver_stop(void) {
  if (gSrv) {
    httpd_stop(gSrv);
    gSrv = nullptr;
  }
}

bool webserver_running(void) {
  return gSrv != nullptr;
}
