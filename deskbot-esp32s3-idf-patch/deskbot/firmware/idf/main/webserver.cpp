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

static bool getBoolParam(const std::string &body, const char *key, bool fallback) {
  std::string s = jsonGetStr(body, key);
  if (!s.empty()) return (s == "1" || s == "true" || s == "on");
  std::string needle = std::string("\"") + key + "\"";
  size_t pos = body.find(needle);
  if (pos != std::string::npos) {
    pos = body.find(':', pos + needle.size());
    if (pos != std::string::npos) {
      while (pos + 1 < body.size() && (body[pos + 1] == ' ' || body[pos + 1] == '\t' || body[pos + 1] == '\r' || body[pos + 1] == '\n')) pos++;
      if (body.compare(pos + 1, 4, "true") == 0) return true;
      if (body.compare(pos + 1, 5, "false") == 0) return false;
      if (pos + 1 < body.size() && body[pos + 1] == '1') return true;
      if (pos + 1 < body.size() && body[pos + 1] == '0') return false;
    }
  }
  auto f = parseForm(body);
  if (f.count(key)) return (f[key] == "1" || f[key] == "true" || f[key] == "on");
  return fallback;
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

static esp_err_t sendChunkedFlash(httpd_req_t *r, const char *data, size_t len) {
  const size_t CHUNK = 4096;
  size_t off = 0;
  while (off < len) {
    size_t n = len - off;
    if (n > CHUNK) n = CHUNK;
    esp_err_t e = httpd_resp_send_chunk(r, data + off, (ssize_t)n);
    if (e != ESP_OK) return e;
    off += n;
  }
  return httpd_resp_send_chunk(r, nullptr, 0);
}

static const char INDEX_HTML[] = R"DESKBOT_HTML(<!doctype html>
<html lang="ro">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1,viewport-fit=cover">
<meta name="theme-color" content="#0e1114">
<meta name="apple-mobile-web-app-capable" content="yes">
<meta name="apple-mobile-web-app-status-bar-style" content="black-translucent">
<title>Deskbot · Panou Live ESP32-S3</title>
<style>
:root{--bg:#0e1114;--card:#15191e;--sub:#0b0d10;--line:#262c33;--line2:#333c46;--fg:#eceff3;--mut:#94a0ad;--dim:#6f7b89;--acc:#4cc2a1;--acc-fg:#06201a;--warn:#d99b38;--err:#e06c75;--blue:#3b82f6}
*{box-sizing:border-box;-webkit-tap-highlight-color:transparent}
html,body{margin:0;background:var(--bg);color:var(--fg);font:14px/1.45 system-ui,-apple-system,"Segoe UI",Roboto,sans-serif;overflow-x:hidden}
body{min-height:100vh;display:flex;flex-direction:column;padding-bottom:env(safe-area-inset-bottom)}
header{position:sticky;top:0;z-index:20;background:rgba(14,17,20,.95);backdrop-filter:blur(8px);border-bottom:1px solid var(--line)}
.hdr-in{max-width:1200px;margin:0 auto;padding:0 16px;height:60px;display:flex;align-items:center;justify-content:space-between;gap:16px}
.brand{font-weight:700;font-size:17px;letter-spacing:-.02em;color:var(--fg);background:none;border:0;padding:0;min-height:auto;cursor:pointer;white-space:nowrap}
.brand:hover{color:var(--acc)}
nav.tabs{display:flex;align-items:center;gap:22px}
nav.tabs button,nav.tabs a{background:none;border:0;border-bottom:2px solid transparent;border-radius:0;color:var(--mut);font-size:14px;font-weight:500;padding:18px 0 16px;min-height:auto;text-decoration:none;cursor:pointer;white-space:nowrap;transition:color .15s,border-color .15s}
nav.tabs button:hover,nav.tabs a:hover{color:var(--fg)}
nav.tabs button.on{color:var(--fg);border-bottom-color:var(--acc)}
nav.mtabs{display:none;border-top:1px solid #1e242b;padding:0 14px;gap:16px;overflow-x:auto;scrollbar-width:none}
nav.mtabs::-webkit-scrollbar{display:none}
nav.mtabs button,nav.mtabs a{background:none;border:0;border-bottom:2px solid transparent;border-radius:0;color:var(--mut);font-size:13px;font-weight:500;padding:10px 0;min-height:auto;text-decoration:none;white-space:nowrap}
nav.mtabs button.on{color:var(--fg);border-bottom-color:var(--acc)}
main{flex:1;width:100%;max-width:1200px;margin:0 auto;padding:20px 16px 28px}
.view{display:none}.view.on{display:block}
.grid-sim{display:grid;grid-template-columns:1.35fr 1fr;gap:18px;align-items:start}
.grid-pin{display:grid;grid-template-columns:1.3fr 1fr;gap:18px;align-items:start}
.stack{display:flex;flex-direction:column;gap:16px;min-width:0}
.card{background:var(--card);border:1px solid var(--line);border-radius:16px;padding:18px;min-width:0}
.card-h{display:flex;flex-wrap:wrap;align-items:baseline;justify-content:space-between;gap:8px;margin-bottom:12px}
h1{font-size:19px;font-weight:600;margin:0;letter-spacing:-.01em}
h2{font-size:14px;font-weight:600;margin:0;color:var(--fg)}
.meta{font-size:12px;color:var(--mut)}
.mono{font-family:ui-monospace,SFMono-Regular,Menlo,Consolas,monospace}
.bezel{position:relative;width:100%;max-width:580px;margin:0 auto;aspect-ratio:2/1;background:#000;border-radius:12px;border:1px solid #2a343d;overflow:hidden;cursor:crosshair;touch-action:none}
.bezel canvas{width:100%;height:100%;display:block}
.oled-grid{position:absolute;inset:0;pointer-events:none;background-image:linear-gradient(to right,rgba(0,0,0,.38) 1px,transparent 1px),linear-gradient(to bottom,rgba(0,0,0,.38) 1px,transparent 1px);background-size:calc(100%/128) calc(100%/64)}
.oled-grid.off{display:none}
.oled-lbl{position:absolute;top:8px;right:10px;font:11px ui-monospace,monospace;color:rgba(148,160,173,.6);pointer-events:none}
.subrow{display:flex;flex-wrap:wrap;align-items:center;justify-content:space-between;gap:8px;margin-top:12px;padding-top:12px;border-top:1px solid var(--line);min-height:22px}
.subtxt{font-size:13px;color:#dce2ea;word-break:break-word}
.chips{display:flex;flex-wrap:wrap;gap:7px;margin-top:12px}
.chips button{min-height:34px;padding:6px 10px}
button{font:inherit;font-size:12px;font-weight:500;min-height:36px;padding:7px 12px;border-radius:8px;border:1px solid var(--line);background:var(--bg);color:var(--fg);cursor:pointer;touch-action:manipulation;transition:border-color .15s,background .15s,color .15s;display:inline-flex;align-items:center;justify-content:center;gap:6px;white-space:nowrap}
button:hover{border-color:var(--acc)}
button:active{transform:translateY(1px)}
button:disabled{opacity:.5;cursor:not-allowed}
button.pri{background:var(--acc);color:var(--acc-fg);border-color:var(--acc);font-weight:600}
button.pri:hover{background:#5ed1b1}
button.act{background:#122923;border-color:rgba(76,194,161,.65);color:var(--acc)}
button.dan{background:#291417;border-color:rgba(224,108,117,.55);color:#f29aa2}
button.dan:hover{border-color:var(--err)}
.moods{display:grid;grid-template-columns:repeat(5,1fr);gap:8px}
.presets{display:flex;flex-wrap:wrap;gap:6px;margin-top:10px}
.presets button{min-height:28px;padding:4px 10px;font-size:11px;background:#1b2026;border-color:transparent;color:var(--mut)}
.presets button:hover{color:var(--fg);background:#232a33}
.formrow{display:flex;gap:8px;flex-wrap:wrap}
.formrow input{flex:1;min-width:170px}
input,select{width:100%;font:inherit;font-size:13px;min-height:38px;padding:8px 11px;border-radius:8px;border:1px solid var(--line);background:var(--bg);color:var(--fg)}
input:focus,select:focus{outline:none;border-color:var(--acc)}
label{display:block;font-size:11px;color:var(--mut);margin-bottom:4px}
.kv{display:grid;grid-template-columns:repeat(2,1fr);gap:8px}
.kvi{background:var(--bg);border:1px solid var(--line);border-radius:10px;padding:9px 11px;min-width:0}
.kvi span{display:block;color:var(--mut);font-size:11px;margin-bottom:2px}
.kvi b{display:block;font:600 12px ui-monospace,monospace;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.cam-wrap{position:relative;width:100%;aspect-ratio:4/3;border-radius:10px;background:#080a0d;border:1px solid var(--line);overflow:hidden;display:flex;align-items:center;justify-content:center}
.cam-ph{padding:16px;text-align:center;color:var(--mut);font-size:12px;line-height:1.5}
img.cam{width:100%;height:100%;object-fit:contain;display:none;transform-origin:center center;transition:transform .18s ease}
img.cam.ok{display:block}
.cam-btns{display:grid;grid-template-columns:repeat(4,1fr);gap:6px;margin-top:10px}
.cam-btns button{min-height:34px;padding:5px 4px;font-size:11px}
.log{max-height:195px;overflow-y:auto;display:flex;flex-direction:column}
.log-i{padding:8px 0;border-bottom:1px solid var(--line);font-size:12px}
.log-i:first-child{padding-top:0}.log-i:last-child{border-bottom:0;padding-bottom:0}
.log-t{display:flex;justify-content:space-between;color:var(--mut);font:11px ui-monospace,monospace}
.alert{border-radius:14px;border:1px solid var(--line);padding:14px 16px;margin-bottom:16px}
.alert.ok{background:#101f1b;border-color:rgba(76,194,161,.45)}
.alert.warn{background:#1f1a12;border-color:rgba(217,155,56,.45)}
.alert.err{background:#211416;border-color:rgba(224,108,117,.5)}
.alert ul{margin:8px 0 0 18px;padding:0;font-size:12px}
.pgrid{display:grid;grid-template-columns:repeat(3,1fr);gap:10px}
.cgrid{display:grid;grid-template-columns:repeat(7,1fr);gap:7px}
.gpio{display:grid;grid-template-columns:repeat(6,1fr);gap:5px}
.gp{border-radius:7px;border:1px solid var(--line);background:var(--bg);padding:5px 3px;text-align:center;min-width:0}
.gp .n{font:600 11px ui-monospace,monospace;line-height:1.1}
.gp .l{font-size:9px;opacity:.82;overflow:hidden;text-overflow:ellipsis;white-space:nowrap;margin-top:2px}
.gp.use{background:#122923;border-color:rgba(76,194,161,.55);color:var(--fg)}
.gp.rsv{background:#1c1415;border-color:#3d2326;color:#9c6368}
.gp.err{background:#3a161a;border-color:var(--err);color:#ffd1d5}
.bar{width:100%;height:14px;border-radius:8px;overflow:hidden;background:var(--bg);border:1px solid var(--line);display:flex}
.bar>div{height:100%;transition:width .25s ease}
.pbar{width:100%;height:30px;border-radius:8px;overflow:hidden;background:var(--bg);border:1px solid var(--line);display:flex}
.pbar>div{height:100%;border-right:1px solid var(--bg);display:flex;align-items:center;justify-content:center;font:600 10px ui-monospace,monospace;color:#06201a;overflow:hidden;white-space:nowrap}
.legend{display:flex;flex-wrap:wrap;gap:14px;margin-top:10px;font:11px ui-monospace,monospace;color:var(--mut)}
.dot{display:inline-block;width:9px;height:9px;border-radius:2px;margin-right:5px;vertical-align:middle}
table{width:100%;border-collapse:collapse;font-size:12px;margin-top:12px}
th,td{padding:7px 8px;text-align:left;border-bottom:1px solid #20262d}
th{color:var(--mut);font-weight:500}
td.r,th.r{text-align:right}
.audit-list>div{padding:14px 18px;border-bottom:1px solid var(--line);display:flex;gap:12px;align-items:flex-start}
.audit-list>div:last-child{border-bottom:0}
.badge{font:600 10px ui-monospace,monospace;padding:3px 7px;border-radius:5px;white-space:nowrap;flex-shrink:0;margin-top:1px}
.b-ok{background:#122923;color:var(--acc);border:1px solid rgba(76,194,161,.4)}
.b-warn{background:#251d10;color:var(--warn);border:1px solid rgba(217,155,56,.4)}
.b-err{background:#2d1417;color:#f29aa2;border:1px solid rgba(224,108,117,.45)}
.b-info{background:#1b2026;color:var(--mut);border:1px solid var(--line)}
.mem-grid{display:grid;grid-template-columns:repeat(2,1fr);gap:14px}
.confirm-box{margin-top:12px;padding:12px 14px;border-radius:10px;border:1px solid rgba(224,108,117,.45);background:#211416;display:none;align-items:center;justify-content:space-between;gap:10px;flex-wrap:wrap;font-size:12px}
.confirm-box.on{display:flex}
pre.jout{margin:0;padding:12px;border-radius:10px;background:var(--bg);border:1px solid var(--line);font:11px/1.5 ui-monospace,monospace;color:#c5ced8;overflow:auto;max-height:240px}
footer{border-top:1px solid #1e242b;padding:14px 16px}
.ftr-in{max-width:1200px;margin:0 auto;display:flex;flex-wrap:wrap;justify-content:space-between;gap:8px;font-size:12px;color:#7c8794}
footer a{color:var(--acc);text-decoration:none}
@media(max-width:920px){.grid-sim,.grid-pin,.mem-grid{grid-template-columns:1fr}.cgrid{grid-template-columns:repeat(4,1fr)}}
@media(max-width:680px){nav.tabs{display:none}nav.mtabs{display:flex}.hdr-in{height:54px}.moods{grid-template-columns:repeat(3,1fr)}.pgrid{grid-template-columns:repeat(2,1fr)}.gpio{grid-template-columns:repeat(4,1fr)}main{padding:14px 12px 24px}.card{padding:14px}}
</style>
</head>
<body>
<header>
  <div class="hdr-in">
    <button class="brand" onclick="setTab('panou')">Deskbot ESP32-S3</button>
    <nav class="tabs" aria-label="Navigare principală">
      <button data-t="panou" class="on" onclick="setTab('panou')">Panou</button>
      <button data-t="pini" onclick="setTab('pini')">Pini</button>
      <button data-t="audit" onclick="setTab('audit')">Audit</button>
      <a href="/config">Configurare</a>
    </nav>
    <button class="pri" onclick="wakeNow()">Ascultă acum</button>
  </div>
  <nav class="mtabs" aria-label="Navigare mobilă">
    <button data-t="panou" class="on" onclick="setTab('panou')">Panou</button>
    <button data-t="pini" onclick="setTab('pini')">Pini</button>
    <button data-t="audit" onclick="setTab('audit')">Audit</button>
    <a href="/config">Configurare</a>
  </nav>
</header>

<main>
  <!-- TAB 1: PANOU LIVE / SIMULATOR OLED -->
  <section id="tab-panou" class="view on">
    <div class="grid-sim">
      <div class="stack">
        <section class="card">
          <div class="card-h">
            <div>
              <h1>Panou OLED Deskbot Live</h1>
              <div class="meta" id="addr">http://deskbot.local · conectare...</div>
            </div>
            <div class="meta mono" id="top-st">Neutru · Hi ESP</div>
          </div>

          <div class="bezel" id="bezel">
            <canvas id="oled" width="512" height="256" aria-label="Ecran OLED Deskbot"></canvas>
            <div class="oled-grid" id="ogrid"></div>
            <div class="oled-lbl" id="olbl">128×64 SSD1306</div>
          </div>

          <div class="subrow">
            <div class="subtxt" id="sub-txt">Conectat la robot. Alege o expresie sau trimite o comandă.</div>
            <div class="meta mono" id="sub-ln"></div>
          </div>

          <div class="chips">
            <button id="btn-trk" class="act" onclick="tglTrk()">Cursor: Pornit</button>
            <button id="btn-grd" class="act" onclick="tglGrd()">Grilă OLED: Da</button>
            <button onclick="wakeNow()">Simulează „Hi ESP”</button>
            <button onclick="post('/api/show-ip',{});logEv('local','Arată IP pe OLED','happy')">Arată IP</button>
            <button onclick="say('')">Curăță</button>
          </div>
        </section>

        <section class="card">
          <div class="card-h"><h2>Expresie ochi</h2><span class="meta">Sincronizat cu OLED</span></div>
          <div class="moods" id="moods"></div>
        </section>

        <section class="card">
          <div class="card-h"><h2>Vorbește cu Deskbot</h2><span class="meta">Comenzi locale sau AI (Groq → Gemini)</span></div>
          <form class="formrow" onsubmit="event.preventDefault();sendAsk()">
            <input id="ask" placeholder="ex: cât e ceasul / trezește PC / spune o glumă..." maxlength="240">
            <button class="pri" type="submit">Trimite AI</button>
            <button type="button" onclick="sendOled()">Pe OLED</button>
          </form>
          <div class="presets">
            <button type="button" onclick="quickAsk('Cât e ceasul?')">Cât e ceasul?</button>
            <button type="button" onclick="quickAsk('Care e IP?')">Care e IP?</button>
            <button type="button" onclick="quickAsk('Trezește PC')">Trezește PC</button>
            <button type="button" onclick="quickAsk('Ce vezi acum?')">Ce vezi acum?</button>
          </div>
        </section>
      </div>

      <div class="stack">
        <section class="card">
          <div class="card-h"><h2>Rețea &amp; stare robot</h2><span class="meta mono" id="st-hw">ESP32-S3</span></div>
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
          <div class="card-h">
            <h2>Cameră OV5640</h2>
            <button onclick="snap()">Captură poză</button>
          </div>
          <div class="cam-wrap"><div class="cam-ph" id="cam-ph">Apasă „Captură poză” pentru imagine OV5640 (SVGA 800×600).</div><img class="cam" id="cam" alt="Cameră OV5640"></div>
          <div class="cam-btns">
            <button id="cb-rot" onclick="camRot()">Rot: 0°</button>
            <button id="cb-vf" onclick="camFlip('vf')">Flip V</button>
            <button id="cb-hm" onclick="camFlip('hm')">Oglindă H</button>
            <button id="cb-inv" onclick="camInv()">Invert</button>
          </div>
          <div class="meta" id="cam-note" style="margin-top:8px">ISP tuning activ (SVGA 800×600, AWB/AEC/LENC). Flip V/H se salvează în NVS.</div>
          <div class="meta mono" id="cam-pres" style="margin-top:4px">Prezență: inițializare...</div>
        </section>

        <section class="card">
          <div class="card-h"><h2>Jurnal evenimente</h2><span class="meta mono" id="ev-cnt">0 intrări</span></div>
          <div class="log" id="ev-log"><div class="meta">Nicio acțiune încă.</div></div>
        </section>
      </div>
    </div>
  </section>

  <!-- TAB 2: PINI & NVS LIVE -->
  <section id="tab-pini" class="view">
    <div class="card-h" style="margin-bottom:14px">
      <div>
        <h1>Pini &amp; Hardware ESP32-S3 N16R8</h1>
        <div class="meta">Citit direct din NVS (<code>/api/config</code>) · validare identică cu <code>config.c</code>.</div>
      </div>
      <div style="display:flex;gap:8px;flex-wrap:wrap">
        <button onclick="loadCfg()">Reîncarcă NVS</button>
        <button onclick="resetPinForm()">Valori implicite</button>
      </div>
    </div>

    <div class="alert ok" id="pin-alert">
      <strong id="pin-alert-t">Se încarcă configurația din robot...</strong>
      <ul id="pin-alert-l"></ul>
    </div>

    <div class="grid-pin">
      <div class="stack">
        <form id="pin-form" method="post" action="/save" class="stack">
          <section class="card">
            <div class="card-h"><h2>OLED, Microfon I2S &amp; Mod trezire</h2></div>
            <div class="pgrid">
              <div><label for="p-sda">OLED SDA</label><input id="p-sda" name="sda" type="number" oninput="renderPins()"></div>
              <div><label for="p-scl">OLED SCL</label><input id="p-scl" name="scl" type="number" oninput="renderPins()"></div>
              <div><label for="p-oled">Controller OLED</label><select id="p-oled" name="sh1106" onchange="renderPins()"><option value="0">SSD1306</option><option value="1">SH1106 (+2px)</option></select></div>
              <div><label for="p-sck">Mic SCK (BCLK)</label><input id="p-sck" name="sck" type="number" oninput="renderPins()"></div>
              <div><label for="p-ws">Mic WS (LRCK)</label><input id="p-ws" name="ws" type="number" oninput="renderPins()"></div>
              <div><label for="p-sd">Mic SD (DIN)</label><input id="p-sd" name="sd" type="number" oninput="renderPins()"></div>
            </div>
            <div class="pgrid" style="grid-template-columns:repeat(2,1fr);margin-top:12px;padding-top:12px;border-top:1px solid var(--line)">
              <div><label for="p-wake">Activare microfon</label><select id="p-wake" name="wake" onchange="renderPins()"><option value="0">Wake word „Hi ESP”</option><option value="1">Buton BOOT (GPIO 0)</option><option value="2">Mereu ascult</option></select></div>
              <div><label for="p-mir">Cameră răsturnată (implicit)</label><select id="p-mir" name="mirror" onchange="renderPins()"><option value="0">Nu (normal)</option><option value="1">Da (oglindire)</option></select></div>
              <div><label for="p-low">Pini LOW (masă)</label><input id="p-low" name="lowpins" oninput="renderPins()"></div>
              <div><label for="p-high">Pini HIGH (3.3V)</label><input id="p-high" name="highpins" oninput="renderPins()"></div>
              <div style="grid-column:span 2"><label for="p-mac">MAC PC (Wake-on-LAN)</label><input id="p-mac" name="mac" placeholder="aa:bb:cc:dd:ee:ff" oninput="renderPins()"></div>
            </div>
          </section>

          <section class="card">
            <div class="card-h"><h2>Pini cameră OV5640 (14 semnale)</h2><span class="meta">SCCB Port 1 separat de OLED</span></div>
            <input type="hidden" id="p-cam-raw" name="campins">
            <div class="cgrid" id="cam-inputs"></div>
            <div style="margin-top:14px;display:flex;gap:8px;flex-wrap:wrap;justify-content:space-between;align-items:center">
              <span class="meta">WiFi și cheile API salvate se păstrează neschimbate.</span>
              <button class="pri" type="submit" id="pin-save">Salvează pinii în NVS &amp; Repornește</button>
            </div>
          </section>
        </form>
      </div>

      <div class="stack">
        <section class="card">
          <div class="card-h">
            <h2>Harta GPIO ESP32-S3 (1–48)</h2>
            <span class="meta"><span style="color:var(--acc)">Alocat</span> · <span style="color:var(--err)">Interzis</span> · Liber</span>
          </div>
          <div class="gpio" id="gpio-map"></div>
        </section>

        <section class="card">
          <div class="card-h">
            <h2>Export parametri NVS</h2>
            <button onclick="copyPinJson()" id="btn-copy">Copiază JSON</button>
          </div>
          <pre class="jout" id="pin-json">{}</pre>
        </section>
      </div>
    </div>
  </section>

  <!-- TAB 3: AUDIT MEMORIE, FLASH & DIAGNOSTIC LIVE -->
  <section id="tab-audit" class="view">
    <div class="card-h" style="margin-bottom:14px">
      <div>
        <h1>Audit live memorie, Flash &amp; diagnostic</h1>
        <div class="meta">Telemetrie citită în timp real de pe ESP32-S3 N16R8 prin <code>/api/status</code>.</div>
      </div>
      <div style="display:flex;align-items:center;gap:10px;flex-wrap:wrap">
        <span class="meta mono" id="aud-sum">-</span>
        <button onclick="poll();loadCfg()">Actualizează</button>
        <a href="/api/status" target="_blank" style="text-decoration:none"><button type="button">JSON</button></a>
        <button class="dan" onclick="toggleReboot(true)">Repornește</button>
      </div>
    </div>

    <div class="confirm-box" id="reb-box">
      <span>Sigur vrei să repornești robotul ESP32-S3? Revine în ~5 secunde.</span>
      <div style="display:flex;gap:8px">
        <button onclick="toggleReboot(false)">Anulează</button>
        <button class="dan" onclick="doReboot()">Da, repornește</button>
      </div>
    </div>

    <section class="card" style="margin-top:14px">
      <div class="card-h"><h2>Memorie RAM live (Internal SRAM &amp; Octal PSRAM)</h2><span class="meta mono" id="mem-ts">-</span></div>
      <div class="mem-grid">
        <div style="background:var(--bg);border:1px solid var(--line);border-radius:12px;padding:14px">
          <div style="display:flex;justify-content:space-between;align-items:baseline;margin-bottom:8px">
            <strong style="font-size:13px">Internal SRAM Heap</strong>
            <span class="mono" style="font-size:12px;color:var(--acc)" id="h-free">-</span>
          </div>
          <div class="bar"><div id="h-bar" style="width:0%;background:var(--acc)"></div></div>
          <div class="kv" style="margin-top:10px">
            <div class="kvi"><span>Liber / Total</span><b id="h-tot">-</b></div>
            <div class="kvi"><span>Minim istoric</span><b id="h-min">-</b></div>
            <div class="kvi"><span>Cel mai mare bloc</span><b id="h-lrg">-</b></div>
            <div class="kvi"><span>Fragmentare</span><b id="h-frg">-</b></div>
          </div>
        </div>
        <div style="background:var(--bg);border:1px solid var(--line);border-radius:12px;padding:14px">
          <div style="display:flex;justify-content:space-between;align-items:baseline;margin-bottom:8px">
            <strong style="font-size:13px">Octal PSRAM (8 MB)</strong>
            <span class="mono" style="font-size:12px;color:var(--blue)" id="p-free">-</span>
          </div>
          <div class="bar"><div id="p-bar" style="width:0%;background:var(--blue)"></div></div>
          <div class="kv" style="margin-top:10px">
            <div class="kvi"><span>Liber / Total</span><b id="p-tot">-</b></div>
            <div class="kvi"><span>Minim istoric</span><b id="p-min">-</b></div>
            <div class="kvi"><span>Cel mai mare bloc</span><b id="p-lrg">-</b></div>
            <div class="kvi"><span>Utilizat acum</span><b id="p-use">-</b></div>
          </div>
        </div>
      </div>
    </section>

    <section class="card" style="margin-top:16px">
      <div class="card-h">
        <h2>Hartă Flash 16 MB (partitions.csv)</h2>
        <span class="meta mono">9.03 MB alocat · 6.97 MB liber</span>
      </div>
      <div class="pbar">
        <div style="width:25%;background:#4cc2a1">factory (4 MB)</div>
        <div style="width:25%;background:#3b82f6">model (4 MB)</div>
        <div style="width:6.25%;background:#d99b38">1MB</div>
        <div style="flex:1;background:transparent;color:#7c8794">Liber (6.97 MB)</div>
      </div>
      <div class="legend">
        <span><i class="dot" style="background:#6b7b8c"></i>nvs 24 KB</span>
        <span><i class="dot" style="background:#94a0ad"></i>phy_init 4 KB</span>
        <span><i class="dot" style="background:#4cc2a1"></i>factory 4 MB</span>
        <span><i class="dot" style="background:#3b82f6"></i>model 4 MB</span>
        <span><i class="dot" style="background:#d99b38"></i>storage 1 MB</span>
      </div>
      <div style="overflow-x:auto">
        <table>
          <thead><tr><th>Partiție</th><th>Tip</th><th>SubTip</th><th class="mono">Offset</th><th class="r">Dimensiune</th></tr></thead>
          <tbody class="mono">
            <tr><td>nvs</td><td class="meta">data</td><td class="meta">nvs</td><td style="color:var(--acc)">0x9000</td><td class="r">24 KB</td></tr>
            <tr><td>phy_init</td><td class="meta">data</td><td class="meta">phy</td><td style="color:var(--acc)">0xF000</td><td class="r">4 KB</td></tr>
            <tr><td>factory</td><td class="meta">app</td><td class="meta">factory</td><td style="color:var(--acc)">0x10000</td><td class="r">4 MB</td></tr>
            <tr><td>model</td><td class="meta">data</td><td class="meta">spiffs</td><td style="color:var(--acc)">0x410000</td><td class="r">4 MB</td></tr>
            <tr><td>storage</td><td class="meta">data</td><td class="meta">spiffs</td><td style="color:var(--acc)">0x810000</td><td class="r">1 MB</td></tr>
          </tbody>
        </table>
      </div>
    </section>

    <section class="card" style="padding:0;overflow:hidden;margin-top:16px">
      <div class="audit-list" id="aud-list">
        <div><span class="badge b-info">INFO</span><div><b>Se încarcă diagnosticul...</b></div></div>
      </div>
    </section>
  </section>
</main>

<footer>
  <div class="ftr-in">
    <span>Deskbot ESP-IDF · Licență <a href="/license">GNU GPL v3.0</a> · Port 80 activ permanent</span>
    <span class="mono" id="ftr-hw">ESP32-S3 N16R8</span>
  </div>
</footer>

<script>
const MOODS=[['neutral','Neutru'],['happy','Vesel'],['sad','Trist'],['think','Gândește'],['angry','Furios'],['sleepy','Somnoros'],['love','Îndrăgostit'],['surprised','Mirat'],['wink','Clipit']];
const M_LBL=Object.fromEntries(MOODS);
const CAM_LBL=['XCLK','SIOD','SIOC','D0','D1','D2','D3','D4','D5','D6','D7','VSYNC','HREF','PCLK'];
const DEF_CAM='15,4,5,11,9,8,10,12,18,17,16,6,7,13';
const RESETS={0:'Necunoscut',1:'Power-On (pornire normală)',2:'Pin extern',3:'Software (esp_restart)',4:'Panic / Crash!',5:'Interrupt Watchdog!',6:'Task Watchdog!',7:'Watchdog general',8:'Deep Sleep',9:'Brownout (alimentare slabă!)',10:'SDIO',11:'USB'};
let state={mood:'neutral',listening:false,away:false,sh1106:false,sub_on:false,subtitle:''};
let curTab='panou';
let lastSub='';
let localWakeUntil=0;
let evLog=[];
let trkOn=localStorage.getItem('db_trk')!=='0';
let grdOn=localStorage.getItem('db_grd')!=='0';
let cRot=parseInt(localStorage.getItem('db_crot')||'0',10)||0;
let cInv=localStorage.getItem('db_cinv')==='1';
let cVf=false,cHm=false;
let cfgLoaded=false;

function setTab(t){
  curTab=t;
  document.querySelectorAll('.view').forEach(v=>v.classList.toggle('on',v.id==='tab-'+t));
  document.querySelectorAll('[data-t]').forEach(b=>b.classList.toggle('on',b.dataset.t===t));
  if(t==='pini'&&!cfgLoaded)loadCfg();
  if(t==='audit')renderAudit(state);
  window.scrollTo(0,0);
}

const mb=document.getElementById('moods');
MOODS.forEach(([m,lbl])=>{
  const b=document.createElement('button');
  b.textContent=lbl;b.dataset.m=m;
  b.onclick=()=>{state.mood=m;post('/api/mood',{mood:m});logEv('oled','Expresie: '+lbl,m);};
  mb.appendChild(b);
});

function logEv(src,txt,m){
  const tm=new Date().toLocaleTimeString('ro-RO',{hour12:false});
  evLog.unshift({tm,src,txt,m});
  if(evLog.length>12)evLog.pop();
  document.getElementById('ev-cnt').textContent=evLog.length+(evLog.length===1?' intrare':' intrări');
  document.getElementById('ev-log').innerHTML=evLog.map(e=>
    '<div class="log-i"><div class="log-t"><span>'+esc(e.tm)+' · '+esc(e.src)+'</span><span>'+esc(M_LBL[e.m]||e.m)+'</span></div><div style="margin-top:2px">'+esc(e.txt)+'</div></div>'
  ).join('');
}
function esc(s){return String(s||'').replace(/[&<>"']/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c]));}
function fmtKB(b){return (b||0)>=1048576?((b/1048576).toFixed(2)+' MB'):(Math.round((b||0)/1024)+' KB');}

async function post(u,d){
  try{
    await fetch(u,{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify(d||{})});
    setTimeout(poll,140);
  }catch(e){}
}
function say(t){
  const m=t?'happy':'neutral';
  post('/api/say',{text:t,mood:m});
  setOledSub(t);
  logEv('oled',t||'Subtitru curățat',m);
}
function wakeNow(){
  localWakeUntil=performance.now()+2800;
  setOledSub('Hi ESP! Te ascult.');
  state.mood='happy';
  post('/api/wake',{});
  logEv('local','Ascultare pornită (Hi ESP)','happy');
}
function sendAsk(){
  const inp=document.getElementById('ask');
  const t=inp.value.trim();if(!t)return;
  inp.value='';
  state.mood='think';
  setOledSub('Gandesc...');
  post('/api/chat',{message:t});
  logEv('ai','Trimis: '+t,'think');
}
function sendOled(){
  const inp=document.getElementById('ask');
  const t=inp.value.trim();if(!t)return;
  inp.value='';
  say(t);
}
function quickAsk(t){document.getElementById('ask').value=t;sendAsk();}

function tglTrk(){trkOn=!trkOn;localStorage.setItem('db_trk',trkOn?'1':'0');updUiTgls();}
function tglGrd(){grdOn=!grdOn;localStorage.setItem('db_grd',grdOn?'1':'0');updUiTgls();}
function updUiTgls(){
  const bt=document.getElementById('btn-trk');
  bt.textContent='Cursor: '+(trkOn?'Pornit':'Oprit');bt.classList.toggle('act',trkOn);
  const bg=document.getElementById('btn-grd');
  bg.textContent='Grilă OLED: '+(grdOn?'Da':'Nu');bg.classList.toggle('act',grdOn);
  document.getElementById('ogrid').classList.toggle('off',!grdOn);
}
updUiTgls();

function applyCamFx(){
  const img=document.getElementById('cam');
  const sc=(cRot===90||cRot===270)?0.75:1;
  img.style.transform='rotate('+cRot+'deg) scale('+sc+')';
  img.style.filter=cInv?'invert(1)':'none';
  document.getElementById('cb-rot').textContent='Rot: '+cRot+'°';
  document.getElementById('cb-rot').classList.toggle('act',cRot!==0);
  document.getElementById('cb-vf').classList.toggle('act',cVf);
  document.getElementById('cb-hm').classList.toggle('act',cHm);
  document.getElementById('cb-inv').classList.toggle('act',cInv);
}
function camRot(){cRot=(cRot+90)%360;localStorage.setItem('db_crot',String(cRot));applyCamFx();}
function camInv(){cInv=!cInv;localStorage.setItem('db_cinv',cInv?'1':'0');applyCamFx();}
async function camFlip(k){
  const nv=k==='vf'?!cVf:cVf,nh=k==='hm'?!cHm:cHm;
  try{
    const r=await fetch('/api/cam-flip',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({vflip:nv,hmirror:nh})});
    if(r.ok){const d=await r.json();cVf=!!d.vflip;cHm=!!d.hmirror;applyCamFx();logEv('cam','Flip V='+(cVf?1:0)+' H='+(cHm?1:0),state.mood);snap();}
  }catch(e){}
}
async function loadCamFlip(){try{const r=await fetch('/api/cam-flip');if(r.ok){const d=await r.json();cVf=!!d.vflip;cHm=!!d.hmirror;applyCamFx();}}catch(e){}}
applyCamFx();loadCamFlip();
function snap(){
  const img=document.getElementById('cam'),ph=document.getElementById('cam-ph'),n=document.getElementById('cam-note');
  ph.textContent='Se capturează cadru SVGA...';ph.style.display='block';
  n.textContent='Se capturează cadru SVGA...';
  img.onload=()=>{img.classList.add('ok');ph.style.display='none';n.textContent='Captură: '+new Date().toLocaleTimeString('ro-RO');};
  img.onerror=()=>{img.classList.remove('ok');ph.textContent='Camera nu este disponibilă.';ph.style.display='block';n.textContent='Camera nu este disponibilă.';};
  img.src='/api/cam?t='+Date.now();
}

function toggleReboot(show){document.getElementById('reb-box').classList.toggle('on',show);}
async function doReboot(){
  toggleReboot(false);
  try{await fetch('/api/reboot',{method:'POST'});}catch(e){}
  document.getElementById('aud-sum').textContent='Repornire în curs...';
  setTimeout(()=>location.reload(),6000);
}

// ===== POLL STATUS & LIVE AUDIT =====
async function poll(){
  try{
    const r=await fetch('/api/status',{cache:'no-store'});if(!r.ok)return;
    const s=await r.json();state=s;
    document.getElementById('addr').textContent=s.url+' · '+s.mdns_url;
    document.getElementById('st-ip').textContent=s.ip||'-';
    document.getElementById('st-mdns').textContent=s.mdns||'deskbot.local';
    document.getElementById('st-wifi').textContent=(s.ssid||'-')+' ('+s.rssi+' dBm)';
    document.getElementById('st-mood').textContent=(M_LBL[s.mood]||s.mood)+(s.busy?' (AI)':'');
    document.getElementById('st-mem').textContent=Math.round((s.free_heap||0)/1024)+'K / '+Math.round((s.free_psram||0)/1024)+'K';
    const m=Math.floor((s.uptime_s||0)/60),sc=(s.uptime_s||0)%60;
    document.getElementById('st-up').textContent=m+'m '+sc+'s';
    const hw='Cam: '+(s.cam_ok?'OK':'OFF')+' · Mic: '+(s.mic_ok?'OK':'OFF');
    document.getElementById('st-hw').textContent=hw;
    document.getElementById('ftr-hw').textContent='ESP32-S3 N16R8 · '+hw;
    const wm=s.wake_mode===0?'Hi ESP':s.wake_mode===1?'Buton BOOT':'Mereu ascult';
    document.getElementById('top-st').textContent=(M_LBL[s.mood]||s.mood)+' · '+wm;
    document.getElementById('olbl').textContent='128×64 '+(s.sh1106?'SH1106':'SSD1306');
    document.getElementById('sub-txt').textContent=s.subtitle||'Fără text activ pe OLED.';
    if(s.sub_on&&s.subtitle&&s.subtitle!==lastSub){lastSub=s.subtitle;setOledSub(s.subtitle);}
    else if(!s.sub_on&&!s.subtitle){lastSub='';}
    document.querySelectorAll('#moods button').forEach(b=>b.classList.toggle('act',b.dataset.m===s.mood));
    if(typeof s.cam_vflip==='boolean'){cVf=s.cam_vflip;cHm=!!s.cam_hmirror;applyCamFx();}
    const cp=document.getElementById('cam-pres');
    if(cp){
      const px=typeof s.pres_x==='number'?((s.pres_x>=0?'+':'')+s.pres_x.toFixed(2)):'0.00';
      const py=typeof s.pres_y==='number'?((s.pres_y>=0?'+':'')+s.pres_y.toFixed(2)):'0.00';
      if(!s.cam_ok)cp.textContent='Prezență: cameră indisponibilă';
      else if(!s.pres_ok||!(s.pres_frames>0))cp.textContent='Prezență: nu decodează cadre ('+(s.pres_frames||0)+')';
      else if(s.moving)cp.textContent='Prezență: Mișcare (diff '+(s.pres_diff||0)+' · privire '+px+', '+py+')';
      else if(s.away)cp.textContent='Prezență: Plecat → sleepy ('+(s.pres_frames||0)+' cadre)';
      else cp.textContent='Prezență: Activ ('+(s.pres_frames||0)+' cadre · diff '+(s.pres_diff||0)+')';
    }
    if(curTab==='audit')renderAudit(s);
  }catch(e){}
}

function renderAudit(s){
  if(!s||!s.ip)return;
  const fh=s.free_heap||0,th=s.total_heap||Math.max(fh,1),mh=s.min_heap||0,lh=s.largest_heap||0;
  const fp=s.free_psram||0,tp=s.total_psram||Math.max(fp,1),mp=s.min_psram||0,lp=s.largest_psram||0;
  const hpct=Math.max(0,Math.min(100,Math.round(((th-fh)/th)*100)));
  const ppct=Math.max(0,Math.min(100,Math.round(((tp-fp)/tp)*100)));
  const frag=fh>0?Math.max(0,Math.round((1-lh/fh)*100)):0;

  document.getElementById('mem-ts').textContent='Actualizat: '+new Date().toLocaleTimeString('ro-RO');
  document.getElementById('h-free').textContent=fmtKB(fh)+' liber';
  const hb=document.getElementById('h-bar');hb.style.width=hpct+'%';
  hb.style.background=fh<30000?'var(--err)':fh<60000?'var(--warn)':'var(--acc)';
  document.getElementById('h-tot').textContent=fmtKB(fh)+' / '+fmtKB(th);
  document.getElementById('h-min').textContent=fmtKB(mh);
  document.getElementById('h-lrg').textContent=fmtKB(lh);
  document.getElementById('h-frg').textContent=frag+'%';

  document.getElementById('p-free').textContent=fmtKB(fp)+' liber';
  const pb=document.getElementById('p-bar');pb.style.width=ppct+'%';
  pb.style.background=fp<512000?'var(--err)':'var(--blue)';
  document.getElementById('p-tot').textContent=fmtKB(fp)+' / '+fmtKB(tp);
  document.getElementById('p-min').textContent=fmtKB(mp);
  document.getElementById('p-lrg').textContent=fmtKB(lp);
  document.getElementById('p-use').textContent=ppct+'%';

  const items=[];
  const add=(sev,t,d,f)=>items.push({sev,t,d,f});
  if(fh<32768||lh<20480)add('err','Memorie internă critică / fragmentată','Heap liber: '+fmtKB(fh)+', cel mai mare bloc: '+fmtKB(lh)+'. Risc de „Memorie insuficientă” la cereri AI / HTTPS.','main.cpp');
  else if(fh<65536||lh<32768)add('warn','Heap intern moderat','Heap liber: '+fmtKB(fh)+', cel mai mare bloc: '+fmtKB(lh)+', minim istoric: '+fmtKB(mh)+'.','main.cpp');
  else add('ok','Internal SRAM Heap sănătos','Heap liber: '+fmtKB(fh)+' (cel mai mare bloc: '+fmtKB(lh)+', minim istoric: '+fmtKB(mh)+').','main.cpp');

  if(tp>=4*1024*1024&&fp>=1024*1024)add('ok','Octal PSRAM 8 MB activ',fmtKB(fp)+' liber din '+fmtKB(tp)+' (minim: '+fmtKB(mp)+'). Buffer cameră și audio în PSRAM.','ESP32-S3 N16R8');
  else add('warn','PSRAM scăzut sau indisponibil',fmtKB(fp)+' liber din '+fmtKB(tp)+'. Verifică opțiunea OPI PSRAM din sdkconfig.','sdkconfig.defaults');

  add(s.ask_worker_ok?'ok':'err',s.ask_worker_ok?'Worker AI persistent activ':'Worker AI nepornit',
    s.ask_worker_ok?'Task-ul askWorker este pre-alocat din boot (evită eroarea „Memorie insuficientă” la întrebări).':'Stiva task-ului askWorker nu a putut fi alocată la pornire.','main.cpp');

  add(s.cam_ok?'ok':'warn',s.cam_ok?'Cameră OV5640 activă':'Cameră indisponibilă',
    s.cam_ok?'ISP tuning activ (AWB/AEC/LENC), captură SVGA 800×600. Flip V='+(s.cam_vflip?'DA':'NU')+', Oglindă H='+(s.cam_hmirror?'DA':'NU')+'.':'Verifică cei 14 pini și alimentarea camerei în tabul Pini.','cam.c');

  const prOk=!!(s.pres_ok&&(s.pres_frames||0)>0);
  add(prOk?'ok':'warn',prOk?'Detecție prezență cameră activă':'Detecție prezență fără cadre',
    prOk?('Cadre decodate: '+(s.pres_frames||0)+' · diff: '+(s.pres_diff||0)+' · stare: '+(s.moving?'Mișcare':s.away?'Plecat (sleepy)':'Prezent (calm)')+'. Timeout somn: 35s.'):'Task-ul presTask nu a decodat încă cadre QQVGA valide (160×120 JPEG).','cam.c');

  add(s.mic_ok?'ok':'warn',s.mic_ok?'Microfon I2S activ':'Eroare microfon I2S',
    s.mic_ok?'Mod trezire: '+(s.wake_mode===0?'WakeNet „Hi ESP” (Core 1)':s.wake_mode===1?'Buton BOOT':'Mereu ascult')+'.':'Verifică pinii SCK/WS/SD în tabul Pini.','audio.c');

  const rssi=s.rssi||-100;
  add(rssi>=-70?'ok':rssi>=-82?'warn':'err','Conexiune WiFi & RSSI',
    'Rețea: '+(s.ssid||'-')+' ('+rssi+' dBm) · IP: '+(s.ip||'-')+' · mDNS: http://'+(s.mdns||'deskbot.local'),'net.c');

  const rr=s.reset_reason||0;
  const rBad=[4,5,6,7,9].includes(rr);
  add(rBad?'warn':'ok','Ultimul motiv de reset',RESETS[rr]||('Cod '+rr),'esp_reset_reason()');

  add((s.has_groq||s.has_gemini)?'ok':'warn','Chei AI în NVS',
    'Groq: '+(s.has_groq?'salvată':'lipsă')+' · Gemini: '+(s.has_gemini?'salvată':'lipsă')+' · MAC WoL: '+(s.has_mac?'setat':'opțional')+'. (Valorile nu sunt expuse.)','config.c');

  add('info','Licență GNU GPL v3.0','Server HTTP port 80 permanent activ · 16 endpoint-uri înregistrate · pachet complet sursă la /license.','webserver.cpp');

  const okC=items.filter(x=>x.sev==='ok').length,wC=items.filter(x=>x.sev==='warn').length,eC=items.filter(x=>x.sev==='err').length;
  document.getElementById('aud-sum').textContent=okC+' ok · '+wC+' atenție'+(eC?' · '+eC+' erori':'');
  const bCls={ok:'b-ok',warn:'b-warn',err:'b-err',info:'b-info'},bTxt={ok:'OK',warn:'ATENȚIE',err:'EROARE',info:'INFO'};
  document.getElementById('aud-list').innerHTML=items.map(x=>
    '<div><span class="badge '+bCls[x.sev]+'">'+bTxt[x.sev]+'</span><div style="min-width:0;flex:1"><div style="display:flex;justify-content:space-between;gap:8px;flex-wrap:wrap"><b style="font-size:13px">'+esc(x.t)+'</b><span class="meta mono">'+esc(x.f)+'</span></div><div class="meta" style="margin-top:3px;color:#c5ced8">'+esc(x.d)+'</div></div></div>'
  ).join('');
}

// ===== TAB 2: PINOUT & VALIDATOR =====
const ci=document.getElementById('cam-inputs');
CAM_LBL.forEach((lbl,i)=>{
  ci.innerHTML+='<div><label for="cp-'+i+'">'+lbl+'</label><input id="cp-'+i+'" type="number" oninput="renderPins()"></div>';
});
function parsePins(raw){return String(raw||'').split(',').map(x=>x.trim()).filter(Boolean).map(Number);}
function forbidPin(p){
  if(!Number.isInteger(p)||p<1||p>48)return 'GPIO '+p+' în afara intervalului (1–48)';
  if(p>=26&&p<=37)return 'GPIO '+p+' rezervat Flash / Octal PSRAM';
  if(p===19||p===20)return 'GPIO '+p+' USB D-/D+ nativ';
  if(p===43||p===44)return 'GPIO '+p+' UART0 serial';
  return null;
}
function fillPinForm(c){
  document.getElementById('p-sda').value=c.sda;
  document.getElementById('p-scl').value=c.scl;
  document.getElementById('p-oled').value=String(c.sh1106||0);
  document.getElementById('p-sck').value=c.sck;
  document.getElementById('p-ws').value=c.ws;
  document.getElementById('p-sd').value=c.sd;
  document.getElementById('p-wake').value=String(c.wake||0);
  document.getElementById('p-mir').value=String(c.mirror||0);
  document.getElementById('p-low').value=c.low_pins||'';
  document.getElementById('p-high').value=c.high_pins||'';
  document.getElementById('p-mac').value=c.mac||'';
  const cp=parsePins(c.cam_pins||DEF_CAM);
  CAM_LBL.forEach((_,i)=>{document.getElementById('cp-'+i).value=cp[i]!==undefined?cp[i]:0;});
  renderPins();
}
function resetPinForm(){
  fillPinForm({sda:41,scl:42,sh1106:0,sck:1,ws:2,sd:14,wake:0,mirror:0,low_pins:'47,21',high_pins:'3',mac:'',cam_pins:DEF_CAM});
}
async function loadCfg(){
  try{
    const r=await fetch('/api/config',{cache:'no-store'});if(!r.ok)return;
    const c=await r.json();cfgLoaded=true;fillPinForm(c);
  }catch(e){}
}
function renderPins(){
  const camArr=CAM_LBL.map((_,i)=>parseInt(document.getElementById('cp-'+i).value,10));
  document.getElementById('p-cam-raw').value=camArr.map(n=>isNaN(n)?0:n).join(',');
  const c={
    sda:parseInt(document.getElementById('p-sda').value,10),
    scl:parseInt(document.getElementById('p-scl').value,10),
    sh1106:parseInt(document.getElementById('p-oled').value,10)||0,
    sck:parseInt(document.getElementById('p-sck').value,10),
    ws:parseInt(document.getElementById('p-ws').value,10),
    sd:parseInt(document.getElementById('p-sd').value,10),
    wake:parseInt(document.getElementById('p-wake').value,10)||0,
    mirror:parseInt(document.getElementById('p-mir').value,10)||0,
    lowpins:document.getElementById('p-low').value,
    highpins:document.getElementById('p-high').value,
    mac:document.getElementById('p-mac').value,
    campins:document.getElementById('p-cam-raw').value
  };
  const used=new Map(),errs=[],warns=[];
  const reg=(p,lbl)=>{
    const fb=forbidPin(p);if(fb)errs.push(lbl+': '+fb);
    if(Number.isInteger(p)){const a=used.get(p)||[];a.push(lbl);used.set(p,a);}
  };
  reg(c.sda,'OLED SDA');reg(c.scl,'OLED SCL');
  reg(c.sck,'Mic SCK');reg(c.ws,'Mic WS');reg(c.sd,'Mic SD');
  parsePins(c.lowpins).forEach(p=>reg(p,'LOW'));
  parsePins(c.highpins).forEach(p=>reg(p,'HIGH'));
  camArr.forEach((p,i)=>reg(p,CAM_LBL[i]));
  used.forEach((own,p)=>{if(own.length>1)errs.push('Conflict GPIO '+p+': '+own.join(' și '));});
  const mh=c.mac.trim().replace(/[^0-9a-fA-F]/g,'');
  if(c.mac.trim()&&mh.length!==12)warns.push('MAC invalid (necesită 12 caractere hex).');

  const al=document.getElementById('pin-alert');
  al.className='alert '+(errs.length?'err':warns.length?'warn':'ok');
  document.getElementById('pin-alert-t').textContent=errs.length?(errs.length+' erori de pini detectate'):warns.length?'Pini valizi cu avertisment minor':'Configurație validă — niciun conflict GPIO';
  document.getElementById('pin-alert-l').innerHTML=errs.concat(warns).map(x=>'<li>'+esc(x)+'</li>').join('');
  document.getElementById('pin-save').disabled=errs.length>0;

  let ghtml='';
  for(let p=1;p<=48;p++){
    const own=used.get(p)||[];
    const fb=forbidPin(p);
    const cf=own.length>1||(own.length>0&&!!fb);
    const cls=cf?'err':fb?'rsv':own.length?'use':'';
    const ttl=fb?'GPIO '+p+': '+fb:own.length?'GPIO '+p+': '+own.join(', '):'GPIO '+p+': liber';
    const short=cf?'ERR':fb?'RSV':own[0]?own[0].replace('OLED ','').replace('Mic ',''):'—';
    ghtml+='<div class="gp '+cls+'" title="'+esc(ttl)+'"><div class="n">'+p+'</div><div class="l">'+esc(short)+'</div></div>';
  }
  document.getElementById('gpio-map').innerHTML=ghtml;
  document.getElementById('pin-json').textContent=JSON.stringify(c,null,2);
}
function copyPinJson(){
  const txt=document.getElementById('pin-json').textContent;
  if(navigator.clipboard)navigator.clipboard.writeText(txt).catch(()=>{});
  const b=document.getElementById('btn-copy');b.textContent='Copiat';setTimeout(()=>b.textContent='Copiază JSON',1500);
}

// ===== OLED EYES ENGINE (PORTED FROM OledEyesCanvas.tsx) =====
const POSES={
  neutral:[[26,34,10,0,0,0,0,0],[26,34,10,0,0,0,0,0],10,0.25,0,0],
  happy:[[28,30,13,0,0,0.62,-2,0],[28,30,13,0,0,0.62,-2,0],24,1,0,0],
  sad:[[24,32,10,0.3,-0.9,0,3,0],[24,32,10,0.3,-0.9,0,3,0],16,-0.9,0,0],
  angry:[[30,28,5,0.34,1,0,1,0],[30,28,5,0.34,1,0,1,0],22,-0.45,0,0],
  sleepy:[[28,15,7,0.28,-0.2,0,4,0],[28,15,7,0.28,-0.2,0,4,0],9,0,0.55,0],
  love:[[26,26,10,0,0,0,0,1],[26,26,10,0,0,0,0,1],20,0.9,0,0],
  surprised:[[30,44,15,0,0,0,-2,0],[30,44,15,0,0,0,-2,0],12,0,1,0],
  wink:[[28,32,12,0,0,0.5,-1,0],[28,4,2,0,0,0,0,0],22,0.9,0,3],
  think:[[21,26,8,0.18,0.5,0,1,0],[27,36,11,0,0,0,-2,0],9,-0.1,0,12]
};
function foldRo(s){
  const mp={'ă':'a','Ă':'A','â':'a','Â':'A','î':'i','Î':'I','ș':'s','ş':'s','Ș':'S','Ş':'S','ț':'t','ţ':'t','Ț':'T','Ţ':'T','–':'-','—':'-','„':'"','”':'"','’':"'"};
  let o='';for(const ch of String(s||'')){if(mp[ch])o+=mp[ch];else if(ch.charCodeAt(0)<128)o+=ch;}return o;
}
function wrap21(raw){
  const t=foldRo(raw).replace(/\s+/g,' ').trim();if(!t)return[];
  const ws=t.split(' '),out=[];let cur='';
  for(let w of ws){
    while(w.length>21){if(cur){out.push(cur);cur='';}if(out.length>=24)return out;out.push(w.slice(0,21));w=w.slice(21);}
    if(out.length>=24)break;
    if(cur.length+w.length+(cur?1:0)>21){if(cur)out.push(cur);cur=w;}else cur=cur?cur+' '+w:w;
  }
  if(cur&&out.length<24)out.push(cur);return out;
}
let subO={lines:[],page:0,t0:0,on:false};
function setOledSub(txt){
  const ln=wrap21(txt);
  document.getElementById('sub-ln').textContent=ln.length?ln.length+' linii OLED':'';
  if(ln.length){subO={lines:ln,page:0,t0:performance.now(),on:true};}else{subO.on=false;}
}
(function(){
  const cv=document.getElementById('oled'),ctx=cv.getContext('2d'),bz=document.getElementById('bezel');
  const S=4,FG='#e8f4ff',ST=8,S_=8/33,pw=d=>Math.pow(d,S_),dm=a=>1-Math.pow(1-a,S_);
  const flat=mm=>{const p=POSES[mm]||POSES.neutral;return[...p[0],...p[1],p[2],p[3],p[4],p[5]];};
  let m='neutral',cur=flat(m),vel=cur.map(()=>0);
  let gx=0,gy=0,gX=0,gY=0,gvx=0,gvy=0,ptr={on:false,x:0,y:0};
  let nextS=1800,nextB=2600,bl=0,blV=1,bT=0,sq=-1,sqv=0,t=0,acc=0,last=0,pt=[],emT=0,tear=0,dbl=0,emA=0,lg=0,yw=0,act=0,ywW=50000,lastBl=-1e4,trX=0,trT=0,drT=0,dX=0,dY=0;
  bz.addEventListener('pointermove',e=>{
    const r=bz.getBoundingClientRect();
    ptr={on:true,x:Math.max(-1,Math.min(1,((e.clientX-r.left)/r.width)*2-1)),y:Math.max(-1,Math.min(1,((e.clientY-r.top)/r.height)*2-1))};
  });
  bz.addEventListener('pointerleave',()=>{ptr.on=false;});
  const sp=(i,tg,K,D)=>{vel[i]=vel[i]*pw(D)+(tg[i]-cur[i])*K*S_;cur[i]+=vel[i]*S_;};
  function emit(){
    if(t-emT<=120)return;
    const r=Math.random();let a=null;
    if(m==='love'&&r<0.18)a=[1,64+(Math.random()-0.5)*30,24,(Math.random()-0.5)*0.4,-0.9,28];
    else if(m==='sleepy'&&r<0.09)a=[2,103,22,0.35,-0.45,38];
    else if(m==='sad'&&t-tear>3200){tear=t;a=[3,30,43,0,0.2,30];}
    else if(m==='happy'&&r<0.07)a=[4,(Math.random()<0.5?8:118)+Math.random()*6,8+Math.random()*14,0,0,9];
    else if(m==='think'&&t-tear>2500){tear=t;a=[5,108,14,0,-0.05,70];}
    else if(m==='surprised'&&t-tear>1200){tear=t;a=[6,110,12,0,0,36];}
    if(a&&pt.length<8){emT=t;pt.push({ty:a[0],x:a[1],y:a[2],vx:a[3],vy:a[4],l:a[5]});}
  }
  function step(){
    const cmp=subO.on,tg=flat(m);
    if(cmp){for(const o of[0,8]){tg[o]*=0.82;tg[o+1]*=0.72;tg[o+6]-=7;}tg[16]=0;}
    if(!cmp&&m==='neutral'&&yw<=0&&t-act>ywW){yw=1700;act=t;ywW=40000+Math.random()*30000;}
    if(yw>0){
      let a=Math.sin((1-yw/1700)*Math.PI);a=a*a*(3-2*a);
      for(const o of[0,8]){tg[o+3]+=0.32*a;tg[o+1]*=1-0.22*a;tg[o+6]+=2*a;}
      tg[16]=12+2*a;tg[17]=0;tg[18]=0.25+0.75*a;yw-=ST;
      if(yw<=0){yw=0;bl=1;bT=0;lastBl=t;}
    }
    if(lg>0)lg-=S_;
    for(let i=0;i<tg.length;i++)sp(i,tg,0.26,0.62);
    sqv=sqv*pw(0.7)-sq*0.35*S_;sq+=sqv*S_;
    if(trkOn&&ptr.on){gx=ptr.x*(state.mirror?-1:1);gy=ptr.y;}
    else if(t>=nextS){
      nextS=t+1200+Math.random()*3200;
      const nx=Math.random()<0.3?0:(Math.random()*2-1)*0.8,ny=(Math.random()*2-1)*0.35;
      if(Math.abs(nx-gx)+Math.abs(ny-gy)>0.9&&t-lastBl>700){bl=1;bT=0;lastBl=t;}
      gx=nx;gy=ny;
    }
    let tx=gx,ty=gy;
    if(state.moving&&!(trkOn&&ptr.on)&&typeof state.pres_x==='number'&&typeof state.pres_y==='number'){
      tx=Math.max(-1,Math.min(1,state.pres_x));
      ty=Math.max(-1,Math.min(1,state.pres_y));
    }else if(m==='think'&&!(trkOn&&ptr.on)){tx=0.75;ty=-0.7;}
    if(t>=drT){drT=t+160;dX=(Math.random()-0.5)*0.05;dY=(Math.random()-0.5)*0.05;}
    tx+=dX;ty+=dY;
    gvx=gvx*pw(0.46)+(tx-gX)*0.38*S_;gX+=gvx*S_;
    gvy=gvy*pw(0.5)+(ty-gY)*0.3*S_;gY+=gvy*S_;
    if(m==='angry'&&t>=trT){trT=t+45;trX=Math.random()*1.6-0.8;}
    if(t>=nextB){
      bl=1;bT=0;lastBl=t;nextB=t+2200+Math.random()*3800;
      if(!dbl&&Math.random()<0.18){nextB=t+260;dbl=1;}else dbl=0;
    }
    bT+=ST;if(bT>(m==='sleepy'?700:90))bl=0;
    let b=m==='sleepy'&&t%6000<1500?0.55:bl;
    if(t<1400){let u=t<350?0:Math.min(1,(t-350)/1000);u=u*u*(3-2*u);let bo=1-u*0.9;if(t>900)bo=0;if(bo>b)b=bo;}
    blV+=(b-blV)*dm(b>blV?0.75:0.5);
    emA+=ST;if(emA>=33){emA=0;emit();}
    pt.forEach(p=>{p.x+=p.vx*S_;p.y+=p.vy*S_;p.l-=S_;if(p.ty===3)p.vy+=0.12*S_;});
    pt=pt.filter(p=>p.l>0);
  }
  function heart(x,y,r){
    ctx.beginPath();ctx.moveTo(x,y+r+2);
    ctx.bezierCurveTo(x-r*1.9,y-r*0.2,x-r*0.9,y-r*1.4,x,y-r*0.35);
    ctx.bezierCurveTo(x+r*0.9,y-r*1.4,x+r*1.9,y-r*0.2,x,y+r+2);ctx.fill();
  }
  function drawEye(i,x,y,w,h,p,full){
    const X=x-w/2,Y=y-h/2,R=Math.max(0,Math.min(p[2]*(h<full?h/full:1),h/2,w/2));
    ctx.save();ctx.shadowColor='rgba(150,210,255,0.45)';ctx.shadowBlur=(p[5]>0.02||p[3]>0.02)?0:8*S;
    ctx.fillStyle=FG;ctx.beginPath();ctx.roundRect(X,Y,w,h,R);ctx.fill();ctx.restore();
    ctx.save();ctx.beginPath();ctx.roundRect(X,Y,w,h,R);ctx.clip();ctx.fillStyle='#000';
    const lid=p[3]*full;
    if(lid>0.6&&h>6){
      const s=p[4]*0.22*w*0.5,inn=i?-1:1;
      const aL=Math.max(0,lid+(inn===-1?s:-s)),aR=Math.max(0,lid+(inn===1?s:-s));
      ctx.beginPath();ctx.moveTo(X-2,Y-2);ctx.lineTo(X+w+2,Y-2);ctx.lineTo(X+w+2,Y+aR);ctx.lineTo(X-2,Y+aL);ctx.fill();
    }
    if(p[5]>0.02&&h>6){const Rr=w*0.85;ctx.beginPath();ctx.arc(X+w/2,Y+h+Rr-p[5]*h*0.95,Rr,0,Math.PI*2);ctx.fill();}
    if(h>18&&p[3]<0.2&&p[5]<0.1&&m!=='sleepy'&&blV<0.2){
      const sx=X+w/2-gX*3-w/4,sy=Y+h/4-gY*2;
      ctx.beginPath();ctx.roundRect(sx-1,sy-1,5,5,2.2);ctx.fill();ctx.fillRect(sx+5,sy+4,2,2);
    }
    ctx.restore();
  }
  function render(nowTs){
    ctx.setTransform(S,0,0,S,0,0);ctx.fillStyle='#000';ctx.fillRect(0,0,128,64);
    ctx.save();ctx.translate(state.sh1106?2:0,0);
    ctx.fillStyle=FG;ctx.strokeStyle=FG;
    const br=Math.sin(t*0.0021),ex=gX*9+Math.round(1.6*Math.sin(t/9000)),ey=gY*5+Math.round(Math.sin(t/13000));
    const jx=m==='angry'?trX:0,jy=lg>0?(3*Math.sin(t*0.045)*lg)/24:0;
    for(let i=0;i<2;i++){
      const p=cur.slice(i*8,i*8+8),k=1-p[7],w=p[0]*k*(1+0.04*sq);
      let h=p[1]*(1-0.18*sq)*k+br*0.9*(m==='sleepy'?2.4:1);
      h*=1+0.16*gX*(i?1:-1);h*=1-0.1*gY;
      const bh=Math.max(2,h*(1-0.93*blV)),x=(i?90:38)+ex+jx,y=29+p[6]+ey*0.8+jy;
      if(k>0.04)drawEye(i,x,y,w,bh,p,h);
      if(p[7]>0.04){ctx.fillStyle=FG;heart(x,y+1,6+p[7]*(7+1.2*sq+1.2*Math.sin(t*0.011)));}
    }
    const mw=cur[16],mc=cur[17],mo=cur[18],mx=64+cur[19]+ex*0.5,my=54+br*0.6+ey*0.3;
    ctx.fillStyle=FG;ctx.lineWidth=1.6;ctx.lineCap='round';
    if(mw>2&&!subO.on){
      if(mo>0.12){ctx.beginPath();ctx.arc(mx,my+1,2+3*mo,0,Math.PI*2);ctx.lineWidth=2;ctx.stroke();}
      else{ctx.beginPath();const hw=mw/2;ctx.moveTo(mx-hw,my-mc);ctx.quadraticCurveTo(mx,my-mc+mc*8,mx+hw,my-mc);ctx.stroke();}
    }
    if(!subO.on){
      pt.forEach(p=>{
        ctx.fillStyle=FG;ctx.strokeStyle=FG;
        if(p.ty===1)heart(p.x,p.y,p.l>20?3:2);
        else if(p.ty===2){ctx.font='bold '+(p.l>18?9:7)+'px monospace';ctx.fillText(p.l>18?'Z':'z',p.x,p.y+7);}
        else if(p.ty===3){ctx.beginPath();ctx.ellipse(p.x,p.y+2,1.4,2.2,0,0,Math.PI*2);ctx.fill();}
        else if(p.ty===4){ctx.lineWidth=1;ctx.beginPath();ctx.moveTo(p.x-3,p.y);ctx.lineTo(p.x+3,p.y);ctx.moveTo(p.x,p.y-3);ctx.lineTo(p.x,p.y+3);ctx.stroke();}
        else{ctx.font='bold 14px monospace';ctx.fillText(p.ty===5?'?':'!',p.x,p.y+12);}
      });
    }
    if(state.listening||nowTs<localWakeUntil){
      ctx.fillStyle='#4cc2a1';ctx.beginPath();ctx.arc(7,7,2+Math.sin(nowTs*0.012)*1.1,0,Math.PI*2);ctx.fill();
    }
    if(subO.on){
      if(nowTs-subO.t0>4200){subO.t0=nowTs;subO.page++;if(subO.page*2>=subO.lines.length){subO.on=false;document.getElementById('sub-ln').textContent='';}}
      if(subO.on){
        ctx.fillStyle=FG;ctx.font='bold 6.8px ui-monospace,monospace';ctx.textBaseline='top';
        for(let l=0;l<2&&subO.page*2+l<subO.lines.length;l++){
          const ln=subO.lines[subO.page*2+l],lx=Math.max(0,(128-ln.length*5.6)/2);
          ctx.fillText(ln,lx,46+l*9);
        }
        if((subO.page+1)*2<subO.lines.length)ctx.fillRect(125,61,2,2);
      }
    }
    ctx.restore();
  }
  function loop(ts){
    if(curTab==='panou'&&!document.hidden){
      if(!last)last=ts;acc+=ts-last;last=ts;if(acc>250)acc=250;
      const dmM=state.busy?'think':(POSES[state.mood]?state.mood:'neutral');
      if(dmM!==m){m=dmM;sq=-1;pt=[];tear=t;act=t;if(m==='happy')lg=20;}
      while(acc>=ST){acc-=ST;t+=ST;step();}
      render(ts);
    }else{last=0;}
    requestAnimationFrame(loop);
  }
  requestAnimationFrame(loop);
})();

poll();setInterval(poll,1500);
loadCfg();
</script>
</body>
</html>
)DESKBOT_HTML";

static esp_err_t onRoot(httpd_req_t *r) {
  httpd_resp_set_type(r, "text/html; charset=utf-8");
  httpd_resp_set_hdr(r, "Cache-Control", "no-store");
  return sendChunkedFlash(r, INDEX_HTML, sizeof(INDEX_HTML) - 1);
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
    "<style>*{box-sizing:border-box}body{background:#0e1114;color:#eceff3;font:14px/1.45 system-ui,-apple-system,sans-serif;margin:0}"
    "header{position:sticky;top:0;background:rgba(14,17,20,.95);border-bottom:1px solid #262c33;padding:0 16px;height:60px;display:flex;align-items:center;justify-content:space-between}"
    "header a{color:#4cc2a1;text-decoration:none;font-size:13px;font-weight:500}"
    "main{max-width:560px;margin:0 auto;padding:22px 16px 36px}"
    ".card{background:#15191e;border:1px solid #262c33;border-radius:16px;padding:20px}"
    "input,select,button{width:100%;font:inherit;font-size:15px;min-height:44px;padding:10px 12px;margin:4px 0 12px;border-radius:10px;border:1px solid #262c33;background:#0e1114;color:#eceff3;touch-action:manipulation}"
    "input:focus,select:focus{outline:none;border-color:#4cc2a1}"
    "button{background:#4cc2a1;color:#06201a;font-weight:600;border:0;cursor:pointer;margin-top:6px}label{font-size:12px;color:#94a0ad}h2{margin:0 0 6px;font-size:18px}</style>"
    "<header><b style='font-size:16px'>Deskbot ESP32-S3</b><a href=/>&larr; Înapoi la Panou</a></header><main><div class=card>"
    "<h2>Configurare WiFi &amp; Chei API</h2>"
    "<p style='color:#94a0ad;font-size:12px;margin:0 0 16px'>Activ pe: <code>http://" + htmlEsc(ipbuf) + "</code> și <code>http://" DESKBOT_HOSTNAME ".local</code></p>"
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
    "<details><summary style='margin:6px 0 10px;cursor:pointer;color:#4cc2a1;font-size:13px'>Hardware / Pini (avansat — editați și în tabul Pini)</summary>"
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
    "</details><button>Salvează setările &amp; Repornește</button></form>"
    "<p style='font-size:12px;color:#7c8794;margin:8px 0 0'>Licență <a style='color:#4cc2a1' href=/license>GNU GPL v3.0</a></p></div></main>";
  httpd_resp_set_type(r, "text/html; charset=utf-8");
  httpd_resp_send(r, h.c_str(), h.size());
  return ESP_OK;
}

static esp_err_t onConfigJson(httpd_req_t *r) {
  addCors(r);
  deskbot_cfg_t c;
  config_load(&c);
  std::string j = "{";
  j += "\"ssid\":\"" + jsonEsc(c.ssid) + "\",";
  j += "\"has_pass\":" + std::string(c.pass[0] ? "true" : "false") + ",";
  j += "\"has_groq\":" + std::string(c.groq_key[0] ? "true" : "false") + ",";
  j += "\"has_gemini\":" + std::string(c.gemini_key[0] ? "true" : "false") + ",";
  j += "\"mac\":\"" + jsonEsc(c.mac) + "\",";
  j += "\"wake\":" + std::to_string(c.wake) + ",";
  j += "\"sh1106\":" + std::to_string(c.sh1106) + ",";
  j += "\"mirror\":" + std::to_string(c.mirror) + ",";
  j += "\"sda\":" + std::to_string(c.sda) + ",";
  j += "\"scl\":" + std::to_string(c.scl) + ",";
  j += "\"sck\":" + std::to_string(c.sck) + ",";
  j += "\"ws\":" + std::to_string(c.ws) + ",";
  j += "\"sd\":" + std::to_string(c.sd) + ",";
  j += "\"low_pins\":\"" + jsonEsc(c.low_pins) + "\",";
  j += "\"high_pins\":\"" + jsonEsc(c.high_pins) + "\",";
  j += "\"cam_pins\":\"" + jsonEsc(c.cam_pins) + "\"";
  j += "}";
  httpd_resp_set_type(r, "application/json; charset=utf-8");
  httpd_resp_set_hdr(r, "Cache-Control", "no-store");
  httpd_resp_send(r, j.c_str(), j.size());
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
  if (f.count("mac")) config_set_str("mac", f["mac"].c_str());
  if (f.count("wake")) config_set_int("wake", atoi(f["wake"].c_str()));
  if (f.count("sh1106")) config_set_int("sh1106", atoi(f["sh1106"].c_str()));
  if (f.count("mirror")) {
    int nm = atoi(f["mirror"].c_str());
    config_set_int("mirror", nm);
    if (nm != oldc.mirror) {
      config_erase_key("cam_vf");
      config_erase_key("cam_hm");
    }
  }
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
  bool vf = false, hm = false;
  cam_get_flip(&vf, &hm);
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
  j += "\"sub_on\":" + std::string(st.sub_on ? "true" : "false") + ",";
  j += "\"cam_ok\":" + std::string(st.cam_ok ? "true" : "false") + ",";
  j += "\"cam_vflip\":" + std::string(vf ? "true" : "false") + ",";
  j += "\"cam_hmirror\":" + std::string(hm ? "true" : "false") + ",";
  j += "\"mic_ok\":" + std::string(st.mic_ok ? "true" : "false") + ",";
  j += "\"listening\":" + std::string(st.listening ? "true" : "false") + ",";
  j += "\"busy\":" + std::string(st.busy ? "true" : "false") + ",";
  j += "\"away\":" + std::string(st.away ? "true" : "false") + ",";
  j += "\"moving\":" + std::string(st.moving ? "true" : "false") + ",";
  j += "\"pres_ok\":" + std::string(st.pres_ok ? "true" : "false") + ",";
  j += "\"pres_diff\":" + std::to_string(st.pres_diff) + ",";
  j += "\"pres_frames\":" + std::to_string(st.pres_frames) + ",";
  {
    char pbuf[48];
    snprintf(pbuf, sizeof(pbuf), "\"pres_x\":%.2f,\"pres_y\":%.2f,", (double)st.pres_x, (double)st.pres_y);
    j += pbuf;
  }
  j += "\"sh1106\":" + std::string(st.sh1106 ? "true" : "false") + ",";
  j += "\"mirror\":" + std::string(st.mirror ? "true" : "false") + ",";
  j += "\"ask_worker_ok\":" + std::string(st.ask_worker_ok ? "true" : "false") + ",";
  j += "\"has_groq\":" + std::string(st.has_groq ? "true" : "false") + ",";
  j += "\"has_gemini\":" + std::string(st.has_gemini ? "true" : "false") + ",";
  j += "\"has_mac\":" + std::string(st.has_mac ? "true" : "false") + ",";
  j += "\"free_heap\":" + std::to_string(st.free_heap) + ",";
  j += "\"total_heap\":" + std::to_string(st.total_heap) + ",";
  j += "\"min_heap\":" + std::to_string(st.min_heap) + ",";
  j += "\"largest_heap\":" + std::to_string(st.largest_heap) + ",";
  j += "\"free_psram\":" + std::to_string(st.free_psram) + ",";
  j += "\"total_psram\":" + std::to_string(st.total_psram) + ",";
  j += "\"min_psram\":" + std::to_string(st.min_psram) + ",";
  j += "\"largest_psram\":" + std::to_string(st.largest_psram) + ",";
  j += "\"reset_reason\":" + std::to_string(st.reset_reason) + ",";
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

static esp_err_t onCamFlipGet(httpd_req_t *r) {
  addCors(r);
  bool vf = false, hm = false;
  cam_get_flip(&vf, &hm);
  char buf[64];
  snprintf(buf, sizeof(buf), "{\"vflip\":%s,\"hmirror\":%s}", vf ? "true" : "false", hm ? "true" : "false");
  httpd_resp_set_type(r, "application/json");
  httpd_resp_set_hdr(r, "Cache-Control", "no-store");
  httpd_resp_sendstr(r, buf);
  return ESP_OK;
}

static esp_err_t onCamFlipPost(httpd_req_t *r) {
  addCors(r);
  bool vf = false, hm = false;
  cam_get_flip(&vf, &hm);
  std::string body = readBody(r, 256);
  vf = getBoolParam(body, "vflip", vf);
  hm = getBoolParam(body, "hmirror", hm);
  cam_set_flip(vf, hm);
  config_set_int("cam_vf", vf ? 1 : 0);
  config_set_int("cam_hm", hm ? 1 : 0);
  char buf[80];
  snprintf(buf, sizeof(buf), "{\"ok\":true,\"vflip\":%s,\"hmirror\":%s}", vf ? "true" : "false", hm ? "true" : "false");
  httpd_resp_set_type(r, "application/json");
  httpd_resp_sendstr(r, buf);
  return ESP_OK;
}

static esp_err_t onReboot(httpd_req_t *r) {
  addCors(r);
  httpd_resp_set_type(r, "application/json");
  httpd_resp_sendstr(r, "{\"ok\":true}");
  vTaskDelay(pdMS_TO_TICKS(400));
  esp_restart();
  return ESP_OK;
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
  hc.max_uri_handlers = 20;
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
  reg("/api/config", HTTP_GET, onConfigJson);
  reg("/api/mood", HTTP_POST, onMood);
  reg("/api/say", HTTP_POST, onSay);
  reg("/api/wake", HTTP_POST, onWake);
  reg("/api/show-ip", HTTP_POST, onShowIp);
  reg("/api/chat", HTTP_POST, onChat);
  reg("/api/cam", HTTP_GET, onCam);
  reg("/api/cam-flip", HTTP_GET, onCamFlipGet);
  reg("/api/cam-flip", HTTP_POST, onCamFlipPost);
  reg("/api/reboot", HTTP_POST, onReboot);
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
