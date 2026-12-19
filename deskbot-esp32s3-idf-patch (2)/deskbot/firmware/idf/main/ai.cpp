#include "ai.h"
#include "textutil.h"
#include "net.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "cJSON.h"
#include <string.h>
#include <stdlib.h>
#include <vector>

static const char *TAG = "ai";
static int cSTT = 0, cChat = 0, cVision = 0, cBackup = 0;
void ai_stats(int *a, int *b, int *c, int *d) { *a = cSTT; *b = cChat; *c = cVision; *d = cBackup; }

static const char *GROQ_CHAT = "https://api.groq.com/openai/v1/chat/completions";
static const char *GROQ_STT  = "https://api.groq.com/openai/v1/audio/transcriptions";
static const char *GEM_CHAT  = "https://generativelanguage.googleapis.com/v1beta/openai/chat/completions";
static const char *GEM_STT   = "https://generativelanguage.googleapis.com/v1beta/models/gemini-2.5-flash:generateContent";

static const char *SYS_PROMPT =
  "Esti un robot mic de birou, prietenos. Raspunde in romana, in maximum doua propozitii scurte, "
  "fara emoji si fara liste. Incepe raspunsul cu una din etichetele [happy] [neutral] [think] [sad].";

static std::vector<std::pair<std::string, std::string>> hist;

static esp_err_t onHttp(esp_http_client_event_t *e) {
  if (e->event_id == HTTP_EVENT_ON_DATA && e->user_data && e->data_len > 0) {
    ((std::string *)e->user_data)->append((const char *)e->data, e->data_len);
  }
  return ESP_OK;
}

static int httpPost(const char *url, const char *ctype, const char *auth, const char *googKey,
                    const uint8_t *body, size_t len, std::string &resp) {
  net_wait_time(5000);
  resp.clear();
  esp_http_client_config_t cfgH = {};
  cfgH.url = url;
  cfgH.method = HTTP_METHOD_POST;
  cfgH.timeout_ms = 30000;
  cfgH.crt_bundle_attach = esp_crt_bundle_attach;
  cfgH.event_handler = onHttp;
  cfgH.user_data = &resp;
  cfgH.buffer_size = 4096;
  cfgH.buffer_size_tx = 2048;

  esp_http_client_handle_t cl = esp_http_client_init(&cfgH);
  if (!cl) return -1;
  esp_http_client_set_header(cl, "User-Agent", "deskbot/1");
  if (ctype)   esp_http_client_set_header(cl, "Content-Type", ctype);
  if (auth)    esp_http_client_set_header(cl, "Authorization", auth);
  if (googKey) esp_http_client_set_header(cl, "x-goog-api-key", googKey);
  esp_http_client_set_post_field(cl, (const char *)body, (int)len);

  esp_err_t e = esp_http_client_perform(cl);
  int code = (e == ESP_OK) ? esp_http_client_get_status_code(cl) : -1;
  esp_http_client_cleanup(cl);
  return code;
}

static std::string codeMsg(int code) {
  if (code == 429) return "Limita API atinsa";
  if (code == 401 || code == 403) return "Cheie API gresita";
  if (code <= 0) return "Nu am internet";
  return "Eroare API " + std::to_string(code);
}

static std::string b64enc(const uint8_t *d, size_t n) {
  static const char T[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string o;
  o.reserve(((n + 2) / 3) * 4);
  for (size_t i = 0; i < n; i += 3) {
    uint32_t v = ((uint32_t)d[i] << 16) |
                 ((i + 1 < n ? (uint32_t)d[i + 1] : 0) << 8) |
                 (i + 2 < n ? (uint32_t)d[i + 2] : 0);
    o.push_back(T[(v >> 18) & 63]);
    o.push_back(T[(v >> 12) & 63]);
    o.push_back(i + 1 < n ? T[(v >> 6) & 63] : '=');
    o.push_back(i + 2 < n ? T[v & 63] : '=');
  }
  return o;
}

static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void put16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void wavHeader(uint8_t *h, uint32_t dl) {
  memcpy(h, "RIFF", 4); put32(h + 4, 36 + dl); memcpy(h + 8, "WAVEfmt ", 8);
  put32(h + 16, 16); put16(h + 20, 1); put16(h + 22, 1);
  put32(h + 24, RATE); put32(h + 28, RATE * 2);
  put16(h + 32, 2); put16(h + 34, 16);
  memcpy(h + 36, "data", 4); put32(h + 40, dl);
}

static bool sttGroq(const char *key, const int16_t *pcm, int n, std::string &text, int &code) {
  const std::string bnd = "----deskbot7e3a91";
  std::string head =
    "--" + bnd + "\r\nContent-Disposition: form-data; name=\"model\"\r\n\r\nwhisper-large-v3-turbo\r\n"
    "--" + bnd + "\r\nContent-Disposition: form-data; name=\"language\"\r\n\r\nro\r\n"
    "--" + bnd + "\r\nContent-Disposition: form-data; name=\"response_format\"\r\n\r\njson\r\n"
    "--" + bnd + "\r\nContent-Disposition: form-data; name=\"file\"; filename=\"a.wav\"\r\nContent-Type: audio/wav\r\n\r\n";
  std::string tail = "\r\n--" + bnd + "--\r\n";
  size_t dl = (size_t)n * 2, total = head.size() + 44 + dl + tail.size();
  uint8_t *buf = (uint8_t *)heap_caps_malloc(total, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!buf) buf = (uint8_t *)malloc(total);
  if (!buf) { code = -2; return false; }

  memcpy(buf, head.data(), head.size());
  wavHeader(buf + head.size(), (uint32_t)dl);
  memcpy(buf + head.size() + 44, pcm, dl);
  memcpy(buf + head.size() + 44 + dl, tail.data(), tail.size());

  std::string auth = std::string("Bearer ") + key;
  std::string ctype = "multipart/form-data; boundary=" + bnd;
  std::string resp;
  code = httpPost(GROQ_STT, ctype.c_str(), auth.c_str(), nullptr, buf, total, resp);
  free(buf);
  if (code != 200) { ESP_LOGW(TAG, "Groq STT HTTP %d: %.120s", code, resp.c_str()); return false; }

  cJSON *j = cJSON_Parse(resp.c_str());
  if (!j) return false;
  cJSON *t = cJSON_GetObjectItem(j, "text");
  if (cJSON_IsString(t)) text = t->valuestring;
  cJSON_Delete(j);
  trim_str(text);
  return true;
}

static bool sttGemini(const char *key, const int16_t *pcm, int n, std::string &text, int &code) {
  size_t dl = (size_t)n * 2, wlen = 44 + dl;
  uint8_t *wav = (uint8_t *)heap_caps_malloc(wlen, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!wav) wav = (uint8_t *)malloc(wlen);
  if (!wav) { code = -2; return false; }
  wavHeader(wav, (uint32_t)dl);
  memcpy(wav + 44, pcm, dl);
  std::string b64 = b64enc(wav, wlen);
  free(wav);

  cJSON *root = cJSON_CreateObject();
  cJSON *cands = cJSON_AddArrayToObject(root, "contents");
  cJSON *item = cJSON_CreateObject();
  cJSON *parts = cJSON_AddArrayToObject(item, "parts");
  cJSON *p1 = cJSON_CreateObject();
  cJSON_AddStringToObject(p1, "text", "Transcrie exact ce se spune in romana sau engleza. Raspunde DOAR cu textul, fara comentarii.");
  cJSON_AddItemToArray(parts, p1);
  cJSON *p2 = cJSON_CreateObject();
  cJSON *inl = cJSON_AddObjectToObject(p2, "inline_data");
  cJSON_AddStringToObject(inl, "mime_type", "audio/wav");
  cJSON_AddStringToObject(inl, "data", b64.c_str());
  cJSON_AddItemToArray(parts, p2);
  cJSON_AddItemToArray(cands, item);
  cJSON *gcfg = cJSON_AddObjectToObject(root, "generationConfig");
  cJSON_AddNumberToObject(gcfg, "temperature", 0);
  cJSON_AddNumberToObject(gcfg, "maxOutputTokens", 180);

  char *body = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);
  std::string resp;
  code = httpPost(GEM_STT, "application/json", nullptr, key, (const uint8_t *)body, strlen(body), resp);
  cJSON_free(body);
  if (code != 200) { ESP_LOGW(TAG, "Gemini STT HTTP %d: %.120s", code, resp.c_str()); return false; }

  cJSON *j = cJSON_Parse(resp.c_str());
  if (j) {
    cJSON *ca = cJSON_GetObjectItem(j, "candidates");
    cJSON *c0 = cJSON_GetArrayItem(ca, 0);
    cJSON *co = cJSON_GetObjectItem(c0, "content");
    cJSON *pa = cJSON_GetObjectItem(co, "parts");
    cJSON *pt = cJSON_GetArrayItem(pa, 0);
    cJSON *tx = cJSON_GetObjectItem(pt, "text");
    if (cJSON_IsString(tx)) text = tx->valuestring;
    cJSON_Delete(j);
  }
  trim_str(text);
  return true;
}

bool ai_stt(const deskbot_cfg_t *c, const int16_t *pcm, int n, std::string &text, std::string &err) {
  text.clear();
  if (!c->groq_key[0] && !c->gemini_key[0]) { err = "Lipseste cheia API"; return false; }
  int code = 0;
  if (c->groq_key[0]) {
    cSTT++;
    if (sttGroq(c->groq_key, pcm, n, text, code)) return true;
    if (c->gemini_key[0]) {
      cBackup++;
      if (sttGemini(c->gemini_key, pcm, n, text, code)) return true;
    }
  } else {
    cSTT++;
    if (sttGemini(c->gemini_key, pcm, n, text, code)) return true;
  }
  err = codeMsg(code);
  return false;
}

static bool openaiChat(const char *url, const char *key, const char *model,
                       cJSON *msgs, std::string &reply, int &code) {
  cJSON *req = cJSON_CreateObject();
  cJSON_AddStringToObject(req, "model", model);
  cJSON_AddNumberToObject(req, "max_tokens", 140);
  cJSON_AddNumberToObject(req, "temperature", 0.6);
  cJSON_AddItemToObject(req, "messages", cJSON_Duplicate(msgs, 1));
  char *body = cJSON_PrintUnformatted(req);
  cJSON_Delete(req);

  std::string auth = std::string("Bearer ") + key;
  std::string resp;
  code = httpPost(url, "application/json", auth.c_str(), nullptr, (const uint8_t *)body, strlen(body), resp);
  cJSON_free(body);
  if (code != 200) { ESP_LOGW(TAG, "Chat HTTP %d: %.120s", code, resp.c_str()); return false; }

  cJSON *j = cJSON_Parse(resp.c_str());
  if (!j) return false;
  cJSON *ch = cJSON_GetArrayItem(cJSON_GetObjectItem(j, "choices"), 0);
  cJSON *ms = cJSON_GetObjectItem(ch, "message");
  cJSON *ct = cJSON_GetObjectItem(ms, "content");
  if (cJSON_IsString(ct)) reply = ct->valuestring;
  cJSON_Delete(j);
  trim_str(reply);
  return !reply.empty();
}

bool ai_chat(const deskbot_cfg_t *c, const std::string &user, std::string &reply, std::string &err) {
  if (!c->groq_key[0] && !c->gemini_key[0]) { err = "Lipseste cheia API"; return false; }
  cJSON *msgs = cJSON_CreateArray();
  auto addMsg = [&](const char *role, const char *txt) {
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "role", role);
    cJSON_AddStringToObject(o, "content", txt);
    cJSON_AddItemToArray(msgs, o);
  };
  addMsg("system", SYS_PROMPT);
  for (size_t i = 0; i < hist.size(); i++) addMsg(hist[i].first.c_str(), hist[i].second.c_str());
  addMsg("user", user.c_str());

  int code = 0;
  bool ok = false;
  if (c->groq_key[0]) {
    cChat++;
    ok = openaiChat(GROQ_CHAT, c->groq_key, "llama-3.3-70b-versatile", msgs, reply, code);
    if (!ok && c->gemini_key[0]) {
      cBackup++;
      ok = openaiChat(GEM_CHAT, c->gemini_key, "gemini-2.5-flash", msgs, reply, code);
    }
  } else {
    cChat++;
    ok = openaiChat(GEM_CHAT, c->gemini_key, "gemini-2.5-flash", msgs, reply, code);
  }
  cJSON_Delete(msgs);
  if (!ok) { err = codeMsg(code); return false; }

  hist.push_back({"user", user});
  hist.push_back({"assistant", reply});
  if (hist.size() > 6) hist.erase(hist.begin(), hist.begin() + 2);
  return true;
}

bool ai_vision(const deskbot_cfg_t *c, const uint8_t *jpg, size_t len, const std::string &question, std::string &reply, std::string &err) {
  if (!c->groq_key[0] && !c->gemini_key[0]) { err = "Lipseste cheia API"; return false; }
  std::string dataUrl = "data:image/jpeg;base64," + b64enc(jpg, len);

  cJSON *msgs = cJSON_CreateArray();
  cJSON *u = cJSON_CreateObject();
  cJSON_AddStringToObject(u, "role", "user");
  cJSON *content = cJSON_AddArrayToObject(u, "content");
  cJSON *p1 = cJSON_CreateObject();
  cJSON_AddStringToObject(p1, "type", "text");
  std::string q = question + " Raspunde in romana in 1-2 propozitii scurte si incepe cu [happy] [neutral] [think] sau [sad].";
  cJSON_AddStringToObject(p1, "text", q.c_str());
  cJSON_AddItemToArray(content, p1);
  cJSON *p2 = cJSON_CreateObject();
  cJSON_AddStringToObject(p2, "type", "image_url");
  cJSON *iu = cJSON_AddObjectToObject(p2, "image_url");
  cJSON_AddStringToObject(iu, "url", dataUrl.c_str());
  cJSON_AddItemToArray(content, p2);
  cJSON_AddItemToArray(msgs, u);

  int code = 0;
  bool ok = false;
  if (c->groq_key[0]) {
    cVision++;
    ok = openaiChat(GROQ_CHAT, c->groq_key, "meta-llama/llama-4-scout-17b-16e-instruct", msgs, reply, code);
    if (!ok && c->gemini_key[0]) {
      cBackup++;
      ok = openaiChat(GEM_CHAT, c->gemini_key, "gemini-2.5-flash", msgs, reply, code);
    }
  } else {
    cVision++;
    ok = openaiChat(GEM_CHAT, c->gemini_key, "gemini-2.5-flash", msgs, reply, code);
  }
  cJSON_Delete(msgs);
  if (!ok) { err = codeMsg(code); return false; }
  return true;
}
