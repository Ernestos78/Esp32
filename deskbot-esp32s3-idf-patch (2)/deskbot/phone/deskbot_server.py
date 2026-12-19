# SPDX-License-Identifier: GPL-3.0-or-later
#!/usr/bin/env python3
"""Deskbot server (runs on the phone). Standard library only.

ESP32 --POST /listen (raw int16 LE mono PCM, X-Rate: sample rate)--> this server
  -> whisper.cpp (speech to text) -> keyword router (PC actions, time, ...)
  -> else llama.cpp llama-server (short chat answer)
  -> JSON {"heard", "text", "mood"} back to the ESP (shown on the OLED).
"""
import array, atexit, base64, collections, hmac, json, os, re, shlex, signal, socket, subprocess, tempfile, threading, time, unicodedata, urllib.request, wave
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PROVIDERS = {
    "groq": {"url": "https://api.groq.com/openai/v1/chat/completions", "model": "llama-3.3-70b-versatile",
             "vision": "meta-llama/llama-4-scout-17b-16e-instruct", "stt": "whisper-large-v3-turbo"},
    "gemini": {"url": "https://generativelanguage.googleapis.com/v1beta/openai/chat/completions", "model": "gemini-2.5-flash",
               "vision": "gemini-2.5-flash", "stt": "gemini-2.5-flash"},
}
PROVIDER = os.environ.get("DESKBOT_PROVIDER", "groq").lower()
if PROVIDER not in PROVIDERS:
    PROVIDER = "groq"

CFG = {
    "listen_host": "0.0.0.0",
    "listen_port": int(os.environ.get("DESKBOT_PORT", "8000")),
    "token": os.environ.get("DESKBOT_TOKEN", "schimba-ma"),
    "whisper_bin": os.environ.get("WHISPER_BIN", os.path.expanduser("~/whisper.cpp/build/bin/whisper-cli")),
    "whisper_model": os.environ.get("WHISPER_MODEL", os.path.expanduser("~/whisper.cpp/models/ggml-base.bin")),
    "whisper_lang": os.environ.get("WHISPER_LANG", "ro"),
    "stt_mode": os.environ.get("DESKBOT_STT", "api"),
    "llama_url": os.environ.get("LLAMA_URL", "http://127.0.0.1:8081/v1/chat/completions"),
    "models": os.environ.get("DESKBOT_MODELS", "llama|" + os.environ.get("LLAMA_URL", "http://127.0.0.1:8081/v1/chat/completions")
                             + "\nllama2|" + os.environ.get("LLAMA2_URL", "http://127.0.0.1:8082/v1/chat/completions")),
    "llm_mode": os.environ.get("DESKBOT_LLM", "api"),
    "api_url": os.environ.get("API_URL", PROVIDERS[PROVIDER]["url"]),
    "api_model": os.environ.get("API_MODEL", PROVIDERS[PROVIDER]["model"]),
    "vision_model": os.environ.get("VISION_MODEL", PROVIDERS[PROVIDER]["vision"]),
    "stt_model": os.environ.get("STT_MODEL", PROVIDERS[PROVIDER]["stt"]),
    "backup_key": os.environ.get("GEMINI_API_KEY", "") if PROVIDER != "gemini" else "",
    "api_key": os.environ.get("API_KEY", os.environ.get("GROQ_API_KEY", os.environ.get("GEMINI_API_KEY", ""))),
    "cam_enabled": "1", "break_min": "0", "away_sleep_min": "2", "wake_on_arrival": "0", "away_lock_min": "0", "cam_mirror": "0",
    "pc_url": os.environ.get("PC_AGENT_URL", "http://192.168.1.10:8765/"),
    "pc_token": os.environ.get("PC_TOKEN", "schimba-ma"),
    "pc_mac": os.environ.get("PC_MAC", ""),
    "wake_word": os.environ.get("WAKE_WORD", ""),
    "max_chars": 120,
}
SYSTEM = ("Esti un robot mic de birou, prietenos. Raspunde in romana, in maximum doua propozitii scurte, "
          "fara emoji si fara liste. Incepe raspunsul cu una din etichetele [happy] [neutral] [think] [sad].")
HISTORY = []

HERE = os.path.dirname(os.path.abspath(__file__))
SETTINGS_PATH = os.environ.get("DESKBOT_SETTINGS", os.path.join(HERE, "settings.json"))
EDITABLE = ("wake_word", "pc_url", "pc_mac", "whisper_lang", "llm_mode", "api_url", "api_model", "vision_model", "stt_model",
            "cam_enabled", "break_min", "away_sleep_min", "wake_on_arrival", "away_lock_min", "cam_mirror")
SECRET = ("api_key", "backup_key")


MODELS_PATH = os.environ.get("DESKBOT_MODELS_FILE", os.path.join(HERE, "models.json"))
MODEL_LOCK = threading.RLock()
PROC = {"name": None, "p": None, "ready": False}
LAST_LOCAL = [None]


def load_models():
    try:
        with open(MODELS_PATH) as f:
            out = []
            for e in json.load(f):
                if isinstance(e, dict) and str(e.get("name", "")).strip() and str(e.get("url", "")).startswith("http"):
                    cmd = e.get("cmd") or ""
                    out.append({"name": e["name"].strip(), "url": e["url"], "cmd": os.path.expanduser(cmd) if isinstance(cmd, str) else cmd,
                                "vision": bool(e.get("vision"))})
            if out:
                return out
    except (OSError, ValueError, TypeError):
        pass
    out = []
    for line in CFG["models"].splitlines():
        if "|" in line:
            n, u = line.split("|", 1)
            if n.strip() and u.strip().startswith("http"):
                out.append({"name": n.strip(), "url": u.strip(), "cmd": "", "vision": False})
    return out or [{"name": "llama", "url": CFG["llama_url"], "cmd": "", "vision": False}]


def parse_models():
    return [(m["name"], m["url"]) for m in load_models()]


def valid_mode(m):
    return m == "api" or m in [n for n, _ in parse_models()]


def stop_local():
    with MODEL_LOCK:
        p = PROC["p"]
        PROC.update(name=None, p=None, ready=False)
    if p and p.poll() is None:
        p.terminate()
        try:
            p.wait(10)
        except subprocess.TimeoutExpired:
            p.kill()
            p.wait(5)


def _ready(url):
    base = url.split("/v1/")[0].rstrip("/")
    try:
        with urllib.request.urlopen(base + "/health", timeout=2) as r:
            return r.status == 200
    except Exception:
        return False


def ensure_model(name, timeout=180):
    ent = next((m for m in load_models() if m["name"] == name), None)
    if not ent:
        return
    if not ent["cmd"]:
        return
    with MODEL_LOCK:
        alive = PROC["p"] is not None and PROC["p"].poll() is None
        if not (alive and PROC["name"] == name):
            stop_local()
            argv = shlex.split(ent["cmd"]) if isinstance(ent["cmd"], str) else list(ent["cmd"])
            print(f"[model] starting {name}", flush=True)
            PROC.update(name=name, p=subprocess.Popen(argv, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                                                         stderr=subprocess.DEVNULL, start_new_session=True), ready=False)
        p = PROC["p"]
    t0 = time.time()
    while time.time() - t0 < timeout:
        if p.poll() is not None:
            raise RuntimeError("model process exited")
        if _ready(ent["url"]):
            PROC["ready"] = True
            return
        time.sleep(0.5)
    raise RuntimeError("model start timeout")


def set_mode(mode):
    CFG["llm_mode"] = mode
    if mode != "api":
        LAST_LOCAL[0] = mode
    save_settings()

    def work():
        try:
            if mode == "api":
                stop_local()
            else:
                ensure_model(mode)
        except Exception as e:
            print("[model] error:", str(e)[:80], flush=True)
    threading.Thread(target=work, daemon=True).start()


atexit.register(stop_local)
EVENTS = collections.deque(maxlen=40)
OUTBOX = {"id": 0, "text": "", "mood": "neutral"}
LOCK = threading.Lock()
FACES = ("auto", "neutral", "happy", "sad", "think", "angry", "sleepy", "love", "surprised", "wink")
MOODS = FACES[1:]
ROBOT = {"face": "auto", "face_id": 0, "seen": 0.0, "ip": "", "rssi": 0, "pending": None, "applied": 0.0}


def robot_state():
    with LOCK:
        r = dict(ROBOT)
    return {"online": time.time() - r["seen"] < 12, "ip": r["ip"], "rssi": r["rssi"], "face": r["face"],
            "pending": r["pending"] is not None}


def load_settings():
    try:
        with open(SETTINGS_PATH) as f:
            for k, v in json.load(f).items():
                if k in EDITABLE + SECRET and isinstance(v, str):
                    CFG[k] = v
    except (OSError, ValueError):
        pass


def save_settings():
    tmp = SETTINGS_PATH + ".tmp"
    with open(tmp, "w") as f:
        json.dump({k: CFG[k] for k in EDITABLE + SECRET}, f, indent=2)
    os.chmod(tmp, 0o600)
    os.replace(tmp, SETTINGS_PATH)


def log_event(src, heard, text, mood):
    with LOCK:
        EVENTS.append({"t": time.strftime("%H:%M:%S"), "src": src, "heard": heard, "text": text, "mood": mood})


def say(text, mood="neutral"):
    with LOCK:
        OUTBOX.update(id=OUTBOX["id"] + 1, text=shorten(text), mood=mood)


load_settings()
import deskcam
CAM = deskcam.Cam(CFG, say, lambda: wake_pc(), lambda a: pc(a), log_event,
                  os.environ.get("DESKBOT_SNAPS", os.path.join(HERE, "snaps")))


def norm(s):
    s = unicodedata.normalize("NFD", s.lower())
    s = "".join(c for c in s if unicodedata.category(c) != "Mn")
    return re.sub(r"[^a-z0-9 ]+", " ", s).strip()


def pcm_to_wav(pcm, rate, path):
    a = array.array("h")
    a.frombytes(pcm[: len(pcm) // 2 * 2])
    if rate != 16000 and len(a) > 1:
        n = int(len(a) * 16000 / rate)
        out = array.array("h", bytes(2 * n))
        for i in range(n):
            x = i * rate / 16000
            j = int(x)
            f = x - j
            b = a[min(j + 1, len(a) - 1)]
            out[i] = int(a[j] * (1 - f) + b * f)
        a = out
    with wave.open(path, "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(16000)
        w.writeframes(a.tobytes())


def transcribe_groq(pcm, rate):
    if not CFG["api_key"]:
        raise RuntimeError("Lipseste cheia API (pune-o in panou)")
    with tempfile.TemporaryDirectory() as d:
        wav = os.path.join(d, "in.wav")
        pcm_to_wav(pcm, rate, wav)
        data = open(wav, "rb").read()
    bnd = "----deskbot" + os.urandom(8).hex()
    parts = []
    for k, v in (("model", CFG["stt_model"]), ("language", CFG["whisper_lang"]), ("response_format", "json"), ("temperature", "0")):
        parts.append(('--%s\r\nContent-Disposition: form-data; name="%s"\r\n\r\n%s\r\n' % (bnd, k, v)).encode())
    parts.append(('--%s\r\nContent-Disposition: form-data; name="file"; filename="a.wav"\r\nContent-Type: audio/wav\r\n\r\n' % bnd).encode())
    parts.append(data + ("\r\n--%s--\r\n" % bnd).encode())
    url = os.environ.get("DESKBOT_STT_URL") or CFG["api_url"].replace("/chat/completions", "/audio/transcriptions")
    req = urllib.request.Request(url, b"".join(parts), {"Content-Type": "multipart/form-data; boundary=" + bnd,
                                                        "Authorization": "Bearer " + CFG["api_key"], "User-Agent": "deskbot/1"})
    with urllib.request.urlopen(req, timeout=60) as r:
        return " ".join(str(json.load(r).get("text", "")).split())


def transcribe_api(pcm, rate):
    if "googleapis.com" not in CFG["api_url"]:
        return transcribe_groq(pcm, rate)
    return transcribe_gemini(pcm, rate)


def transcribe_gemini(pcm, rate, key=None, model=None):
    key = key or CFG["api_key"]
    if not key:
        raise RuntimeError("Lipseste cheia API (pune-o in panou)")
    with tempfile.TemporaryDirectory() as d:
        wav = os.path.join(d, "in.wav")
        pcm_to_wav(pcm, rate, wav)
        b64 = base64.b64encode(open(wav, "rb").read()).decode()
    lang = {"ro": "romana", "en": "engleza"}.get(CFG["whisper_lang"], CFG["whisper_lang"])
    body = {"contents": [{"parts": [
        {"text": "Transcrie exact ce se spune in acest audio (limba: %s). Raspunde DOAR cu textul transcris, fara ghilimele si fara comentarii. "
                 "Daca nu se aude nicio vorbire, raspunde cu un text gol." % lang},
        {"inline_data": {"mime_type": "audio/wav", "data": b64}}]}],
        "generationConfig": {"temperature": 0, "maxOutputTokens": 200}}
    url = os.environ.get("DESKBOT_STT_URL") or "https://generativelanguage.googleapis.com/v1beta/models/%s:generateContent" % (model or CFG["stt_model"])
    req = urllib.request.Request(url, json.dumps(body).encode(), {"Content-Type": "application/json", "x-goog-api-key": key})
    with urllib.request.urlopen(req, timeout=60) as r:
        out = json.load(r)
    try:
        return " ".join(out["candidates"][0]["content"]["parts"][0]["text"].split())
    except (KeyError, IndexError):
        return ""


STATS = {"day": "", "stt": 0, "llm": 0, "backup": 0}


def count(kind):
    today = time.strftime("%Y-%m-%d")
    if STATS["day"] != today:
        STATS.update(day=today, stt=0, llm=0, backup=0)
    STATS[kind] += 1


def transcribe(pcm, rate):
    if CFG["stt_mode"] == "api":
        try:
            count("stt")
            return transcribe_api(pcm, rate)
        except Exception as e:
            if not CFG["backup_key"]:
                raise
            print("[stt] main API failed (%s) -> Gemini backup" % str(e)[:60], flush=True)
            count("backup")
            return transcribe_gemini(pcm, rate, key=CFG["backup_key"], model="gemini-2.5-flash")
    with tempfile.TemporaryDirectory() as d:
        wav = os.path.join(d, "in.wav")
        pcm_to_wav(pcm, rate, wav)
        p = subprocess.run([CFG["whisper_bin"], "-m", CFG["whisper_model"], "-f", wav, "-l", CFG["whisper_lang"],
                            "-nt", "-np", "-t", "4"], capture_output=True, text=True, timeout=120)
    if p.returncode != 0:
        raise RuntimeError("whisper failed: " + p.stderr[-200:])
    return " ".join(p.stdout.split())


def pc(action, **kw):
    if not CFG["pc_url"].startswith("http"):
        return {"ok": False, "error": "pc_url nesetat"}
    req = urllib.request.Request(CFG["pc_url"], json.dumps({"action": action, **kw}).encode(),
                                 {"X-Token": CFG["pc_token"], "Content-Type": "application/json"})
    try:
        with urllib.request.urlopen(req, timeout=4) as r:
            return json.load(r).get("ok", False)
    except Exception:
        return False


def wake_pc():
    mac = re.sub(r"[^0-9a-fA-F]", "", CFG["pc_mac"])
    if len(mac) != 12:
        return False
    pkt = b"\xff" * 6 + bytes.fromhex(mac) * 16
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
    s.sendto(pkt, ("255.255.255.255", 9))
    s.close()
    return True


APPS = {"firefox": "firefox", "browser": "firefox", "internet": "firefox", "terminal": "terminal",
        "consola": "terminal", "fisiere": "fisiere", "fisier": "fisiere", "discord": "discord", "spotify": "spotify",
        "muzica": "spotify"}


MOOD_TAG = re.compile(r"\s*\[(happy|neutral|think|sad|angry|sleepy|love|surprised|wink)\]\s*")
VISION_PROMPT = ("Descrie in romana, in maximum doua propozitii scurte, ce se vede in imagine. Daca e o piesa electronica, "
                 "un cip sau un obiect cu inscriptii, spune ce este si citeste inscriptiile.")
READ_PROMPT = "Citeste exact textul din imagine si spune-l pe scurt. Daca nu e niciun text, spune asta."


def vision_ask(prompt):
    if not CAM.enabled:
        return ("Camera e oprita.", "sad")
    jpg = CAM.request_hires()
    if not jpg:
        return ("Nu vad camera.", "sad")
    b64 = base64.b64encode(CAM.shrink(jpg)).decode()
    body = {"messages": [{"role": "user", "content": [{"type": "text", "text": prompt},
                                                      {"type": "image_url", "image_url": {"url": "data:image/jpeg;base64," + b64}}]}],
            "max_tokens": 160, "temperature": 0.2}
    mode = CFG["llm_mode"]
    try:
        if mode == "api" and CFG["api_key"]:
            out = llm_call(CFG["api_url"], dict(body, model=CFG["vision_model"] or CFG["api_model"]), CFG["api_key"], timeout=120)
        else:
            ent = next((m for m in load_models() if m.get("vision")), None)
            if not ent:
                return ("Nu am model cu vedere. Vezi models.json.", "sad")
            ensure_model(ent["name"], timeout=300)
            out = llm_call(ent["url"], body, timeout=300)

            def back():
                try:
                    stop_local() if mode == "api" else ensure_model(mode)
                except Exception as e:
                    print("[model] error:", str(e)[:80], flush=True)
            threading.Thread(target=back, daemon=True).start()
    except Exception as e:
        print("[vision] failed:", str(e)[:100], flush=True)
        return ("Nu pot analiza imaginea.", "sad")
    m = MOOD_TAG.match(out)
    mood, out = (m.group(1), out[m.end():]) if m else ("neutral", out)
    return (out.strip() or "Nu am inteles imaginea.", mood)


def route(t):
    n = norm(t)
    m = re.search(r"\b(?:switch to|switch|treci pe|treci la|mergi pe|foloseste)\s+(.+)$", n)
    if m:
        want = m.group(1).strip()
        names = parse_models()
        mode = None
        if want in ("api", "gemini"):
            mode = "api"
        else:
            for cand in [want] + ([names[0][0]] if want == "local" else []):
                hit = next((nm for nm, _ in names if norm(nm) == norm(cand)), None) or \
                      next((nm for nm, _ in names if norm(nm).startswith(norm(cand)) or norm(cand) in norm(nm)), None)
                if hit:
                    mode = hit
                    break
        if mode:
            if mode == "api" and not CFG["api_key"]:
                return ("Nu am cheie API.", "sad")
            set_mode(mode)
            return ("Folosesc API-ul." if mode == "api" else "Pornesc " + mode + ".", "happy")
    if re.search(r"\b(ce vezi|ce e asta|ce este asta|ce i asta|ce am aici|ce se vede|what is this|what do you see|what s this|whats this)\b", n):
        return vision_ask(VISION_PROMPT)
    if re.search(r"\b(citeste (asta|textul|ce scrie)|read this|read the text)\b", n):
        return vision_ask(READ_PROMPT)
    if re.search(r"\bcamera\b", n):
        if re.search(r"\b(opreste|inchide|stop|dezactiveaza|turn off)\b", n):
            CFG["cam_enabled"] = "0"; save_settings()
            return ("Camera oprita.", "neutral")
        if re.search(r"\b(porneste|deschide|activeaza|turn on)\b", n):
            CFG["cam_enabled"] = "1"; save_settings()
            return ("Camera pornita.", "happy")
    if re.search(r"\b(fa o poza|fa poza|fotografiaza|take a (photo|picture))\b", n):
        name = CAM.save_snap()
        return ("Am salvat poza." if name else "Nu vad camera.", "happy" if name else "sad")
    if re.search(r"\b(trezeste|porneste|aprinde|wake)\b.*\b(pc|calculator|computer|laptop)\b", n) or n in ("wake pc", "wake the pc"):
        return ("Trezesc PC-ul." if wake_pc() else "Nu am MAC-ul PC-ului setat.", "happy")
    m = re.search(r"\b(deschide|porneste|open|start|lanseaza)\b (\w+)", n)
    if m:
        key = next((k for k in APPS if m.group(2).startswith(k)), None)
        if key:
            ok = pc("open", app=APPS[key])
            return (f"Deschid {APPS[key]}." if ok else "PC-ul nu raspunde.", "happy" if ok else "sad")
    if re.search(r"\b(blocheaza|lock)\b", n):
        return ("Blochez ecranul." if pc("lock") else "PC-ul nu raspunde.", "neutral")
    if re.search(r"\b(somn|sleep|suspend|adormi)\b", n):
        return ("PC-ul adoarme." if pc("sleep") else "PC-ul nu raspunde.", "neutral")
    m = re.search(r"\bvolum\w*\b.*\b(sus|mai tare|up|creste)\b", n) or re.search(r"\b(mai tare|volum sus)\b", n)
    if m:
        return ("Volum sus." if pc("volume", dir="up") else "PC-ul nu raspunde.", "neutral")
    if re.search(r"\bvolum\w*\b.*\b(jos|mai incet|down|scade)\b", n) or re.search(r"\bmai incet\b", n):
        return ("Volum jos." if pc("volume", dir="down") else "PC-ul nu raspunde.", "neutral")
    if re.search(r"\b(mute|taci|fara sunet)\b", n):
        return ("Sunet oprit." if pc("volume", dir="mute") else "PC-ul nu raspunde.", "neutral")
    if re.search(r"\b(ce ora|cat e ceasul|ora e)\b", n):
        return (time.strftime("Este ora %H:%M."), "neutral")
    return None


def llm_call(url, body, key="", timeout=120):
    hdr = {"Content-Type": "application/json", "User-Agent": "deskbot/1"}
    if key:
        hdr["Authorization"] = "Bearer " + key
    req = urllib.request.Request(url, json.dumps(body).encode(), hdr)
    with urllib.request.urlopen(req, timeout=timeout) as r:
        return json.load(r)["choices"][0]["message"]["content"].strip()


def llm(t):
    HISTORY.append({"role": "user", "content": t})
    del HISTORY[:-6]
    body = {"messages": [{"role": "system", "content": SYSTEM}] + HISTORY, "max_tokens": 70, "temperature": 0.7}
    mode, out = CFG["llm_mode"], None
    if mode == "api" and CFG["api_key"]:
        try:
            count("llm")
            out = llm_call(CFG["api_url"], dict(body, model=CFG["api_model"], max_tokens=120), CFG["api_key"])
        except Exception as e:
            print("[api] failed:", str(e)[:80], flush=True)
            if CFG["backup_key"]:
                try:
                    count("backup")
                    out = llm_call(PROVIDERS["gemini"]["url"], dict(body, model="gemini-2.5-flash", max_tokens=120), CFG["backup_key"])
                except Exception as e2:
                    print("[api] Gemini backup failed too:", str(e2)[:80], flush=True)
    if out is None and mode == "api" and not os.environ.get("DESKBOT_LOCAL_FALLBACK"):
        HISTORY.pop()
        return "Am atins limita API de azi.", "sad"
    if out is None:
        local = mode if mode != "api" else (LAST_LOCAL[0] if LAST_LOCAL[0] in dict(parse_models()) else parse_models()[0][0])
        ensure_model(local)
        out = llm_call(dict(parse_models())[local], body)
    HISTORY.append({"role": "assistant", "content": out})
    mood = "neutral"
    m = MOOD_TAG.match(out)
    if m:
        mood, out = m.group(1), out[m.end():]
    return out, mood


def process(text):
    n = norm(text)
    if CFG["wake_word"]:
        w = norm(CFG["wake_word"])
        if w not in n.split():
            return None
        text = re.sub(re.escape(CFG["wake_word"]), "", text, flags=re.I).strip(" ,.!")
    if len(norm(text)) < 2:
        return ("Te ascult.", "happy")
    r = route(text)
    if r:
        return r
    try:
        return llm(text)
    except Exception as e:
        return ("Modelul nu raspunde.", "sad")


def shorten(s):
    s = " ".join(s.split())
    return s if len(s) <= CFG["max_chars"] else s[: CFG["max_chars"] - 1].rsplit(" ", 1)[0] + "."


class H(BaseHTTPRequestHandler):
    def log_message(self, *a):
        pass

    def send(self, code, body, ctype="application/json; charset=utf-8"):
        b = body if isinstance(body, bytes) else json.dumps(body, ensure_ascii=False).encode()
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(b)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(b)

    def authed(self):
        return hmac.compare_digest(self.headers.get("X-Token", ""), CFG["token"])

    def body(self, limit=600_000):
        n = int(self.headers.get("Content-Length", "0"))
        if n > limit:
            raise ValueError("too big")
        return self.rfile.read(n)

    def do_GET(self):
        path = self.path.split("?")[0]
        if path in ("/", "/index.html"):
            with open(os.path.join(HERE, "web", "index.html"), "rb") as f:
                return self.send(200, f.read(), "text/html; charset=utf-8")
        if not self.authed():
            return self.send(401, {"error": "bad token"})
        if path == "/api/state":
            with LOCK:
                ev = list(EVENTS)
            return self.send(200, {"events": ev, "apps": sorted(set(APPS.values())),
                                   "pc_online": pc("ping"),
                                   "faces": list(FACES), "robot": robot_state(),
                                   "settings": {k: CFG[k] for k in EDITABLE}, "model_names": [n for n, _ in parse_models()],
                                   "model_state": {"running": PROC["name"], "ready": PROC["ready"]},
                                   "cam": CAM.state(), "api_key_set": bool(CFG["api_key"]), "backup_key_set": bool(CFG["backup_key"]), "api_calls": dict(STATS)})
        if path == "/api/cam.jpg":
            j = CAM.latest()
            return self.send(200, j, "image/jpeg") if j else self.send(404, {"error": "no frame"})
        if path == "/api/snap":
            j = CAM.read_snap(self.path.split("n=")[1].split("&")[0] if "n=" in self.path else "")
            return self.send(200, j, "image/jpeg") if j else self.send(404, {"error": "no such photo"})
        if path == "/poll":
            try:
                since = int(self.path.split("since=")[1].split("&")[0])
            except (IndexError, ValueError):
                since = -1
            with LOCK:
                o = dict(OUTBOX)
                ROBOT.update(seen=time.time(), ip=self.client_address[0])
                try:
                    ROBOT["rssi"] = int(self.path.split("rssi=")[1].split("&")[0])
                except (IndexError, ValueError):
                    pass
                o["face"], o["face_id"] = ROBOT["face"], ROBOT["face_id"]
                o["cam"] = CAM.enabled
                if ROBOT["pending"]:
                    o["cfg"], ROBOT["pending"] = ROBOT["pending"], None
                    ROBOT["applied"] = time.time()
            if o["id"] <= since:
                o["text"] = ""
            return self.send(200, o)
        self.send(404, {"error": "not found"})

    def do_POST(self):
        if not self.authed():
            return self.send(401, {"error": "bad token"})
        path = self.path.split("?")[0]
        try:
            raw = self.body(3_000_000 if path.startswith("/cam/") else 600_000)
            if path in ("/cam/frame", "/cam/hires"):
                if raw[:2] != b"\xff\xd8":
                    return self.send(400, {"error": "not a jpeg"})
                with LOCK:
                    ROBOT.update(seen=time.time(), ip=self.client_address[0])
                if path == "/cam/hires":
                    CAM.ingest_hires(raw)
                    return self.send(200, {"ok": True})
                return self.send(200, CAM.ingest(raw))
            if path == "/listen":
                heard = transcribe(raw, int(self.headers.get("X-Rate", "16000")))
                return self.answer("voce", heard)
            data = json.loads(raw or b"{}")
        except Exception as e:
            log_event("eroare", "", str(e)[:80], "sad")
            msg = str(e)[:80] if "cheia API" in str(e) else "Nu te-am auzit."
            return self.send(500, {"error": str(e)[:80], "text": msg, "mood": "sad"})
        if path in ("/text", "/api/text"):
            res = self.answer("web", str(data.get("text", "")), send=False)
            if path == "/api/text" and res.get("text"):
                say(res["text"], res["mood"])
            return self.send(200, res)
        if path == "/api/say":
            t = str(data.get("text", "")).strip()
            if t:
                say(t, data.get("mood", "happy") if data.get("mood") in MOODS else "neutral")
                log_event("oled", "", shorten(t), "happy")
            return self.send(200, {"ok": bool(t)})
        if path == "/api/snap":
            name = CAM.save_snap()
            return self.send(200, {"ok": bool(name), "name": name})
        if path == "/api/face":
            f = str(data.get("face", ""))
            if f not in FACES:
                return self.send(400, {"ok": False, "error": "unknown face"})
            with LOCK:
                ROBOT.update(face=f, face_id=ROBOT["face_id"] + 1)
            return self.send(200, {"ok": True, "face": f})
        if path == "/api/robot":
            cfg = {k: str(data[k]).strip()[:96] for k in ("ssid", "pass", "server") if isinstance(data.get(k), str) and data[k].strip()}
            if not cfg:
                return self.send(400, {"ok": False, "error": "nimic de aplicat"})
            with LOCK:
                ROBOT["pending"] = cfg
            log_event("web", "", "Robot: setari noi in asteptare" + (" (WiFi)" if "ssid" in cfg else ""), "happy")
            return self.send(200, {"ok": True})
        if path == "/api/pc":
            a = data.get("action")
            if a == "wol":
                ok = wake_pc()
            elif a == "open":
                ok = pc("open", app=str(data.get("app", "")))
            elif a == "volume":
                ok = pc("volume", dir=str(data.get("dir", "")))
            elif a in ("lock", "sleep"):
                ok = pc(a)
            else:
                return self.send(400, {"ok": False, "error": "unknown action"})
            log_event("web", "", f"PC: {a} {data.get('app') or data.get('dir') or ''}".strip(), "happy" if ok else "sad")
            return self.send(200, {"ok": ok})
        if path == "/api/settings":
            old_mode = CFG["llm_mode"]
            for k in EDITABLE:
                if isinstance(data.get(k), str):
                    CFG[k] = data[k].strip()
            if not valid_mode(CFG["llm_mode"]):
                CFG["llm_mode"] = parse_models()[0][0]
            if isinstance(data.get("api_key"), str) and data["api_key"].strip():
                CFG["api_key"] = data["api_key"].strip()
            if data.get("clear_api_key"):
                CFG["api_key"] = ""
            if isinstance(data.get("backup_key"), str) and data["backup_key"].strip():
                CFG["backup_key"] = data["backup_key"].strip()
            if data.get("clear_backup_key"):
                CFG["backup_key"] = ""
            if CFG["llm_mode"] != old_mode:
                set_mode(CFG["llm_mode"])
            save_settings()
            return self.send(200, {"ok": True})
        self.send(404, {"error": "not found"})

    def answer(self, src, heard, send=True):
        res = process(heard)
        if res is None:
            out = {"heard": heard, "text": "", "mood": "neutral"}
        else:
            text, mood = res
            out = {"heard": heard, "text": shorten(text), "mood": mood}
            log_event(src, heard, out["text"], mood)
            print(f"[{src}] heard={heard!r} -> {text!r} ({mood})", flush=True)
        if send:
            self.send(200, out)
        return out


if __name__ == "__main__":
    if CFG["token"] == "schimba-ma":
        print("WARNING: set DESKBOT_TOKEN")
    print(f"Deskbot panel: http://<ip-telefon>:{CFG['listen_port']}/")
    signal.signal(signal.SIGTERM, lambda *a: (stop_local(), os._exit(0)))
    if CFG["llm_mode"] != "api" and valid_mode(CFG["llm_mode"]):
        set_mode(CFG["llm_mode"])
    ThreadingHTTPServer((CFG["listen_host"], CFG["listen_port"]), H).serve_forever()
