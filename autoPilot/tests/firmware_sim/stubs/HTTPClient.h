#pragma once
// HTTPClient backed by an in-memory fake of Firebase Auth + Realtime Database REST.
#include "WiFiClientSecure.h"
#include "WiFi.h"
#include <ArduinoJson.h>
#include <vector>

extern JVal g_fbRoot;
extern unsigned long g_httpLatencyMs;   // simulated blocking time per request
extern int g_httpCount;
extern std::vector<std::string> g_httpLog;
extern bool g_fbFail;                   // force 503s
extern int g_pushSeq;
extern void (*g_beforeHttp)();   // lets the test trace wheel state before blocking
extern void (*g_afterHttp)();

inline std::vector<std::string> fbSplit(const std::string& path) {
  std::vector<std::string> parts; std::string cur;
  for (char c : path) { if (c == '/') { if (!cur.empty()) parts.push_back(cur); cur.clear(); } else cur += c; }
  if (!cur.empty()) parts.push_back(cur);
  return parts;
}
inline JVal* fbNode(const std::string& path, bool create) {
  JVal* n = &g_fbRoot;
  for (auto& p : fbSplit(path)) {
    JVal* c = n->find(p);
    if (!c) { if (!create) return nullptr; c = n->ensure(p); }
    n = c;
  }
  return n;
}
inline void fbDelete(const std::string& path) {
  auto parts = fbSplit(path); if (parts.empty()) { g_fbRoot = JVal(); return; }
  std::string last = parts.back(); parts.pop_back();
  JVal* n = &g_fbRoot;
  for (auto& p : parts) { n = n->find(p); if (!n) return; }
  if (n->t != JVal::Obj) return;
  for (size_t i = 0; i < n->obj.size(); i++) if (n->obj[i].first == last) { n->obj.erase(n->obj.begin() + i); return; }
}
inline std::string fbGetJson(const std::string& path) {
  JVal* n = fbNode(path, false);
  if (!n || n->t == JVal::Null || (n->t == JVal::Obj && n->obj.empty())) return "null";
  std::string o; jSer(o, *n); return o;
}
inline bool fbPut(const std::string& path, const std::string& body) {
  JsonDocument d; if (jParse(d, body.c_str(), body.size())) return false;
  *fbNode(path, true) = *d.root; return true;
}
inline std::string fbPost(const std::string& path, const std::string& body) {
  char k[32]; snprintf(k, sizeof k, "-P%06d", ++g_pushSeq);
  fbPut(path + "/" + k, body);
  return k;
}

struct HTTPClient {
  std::string url, resp;
  void setConnectTimeout(unsigned long) {}
  void setTimeout(unsigned long) {}
  bool begin(WiFiClientSecure&, const String& u) { url = u.s; return true; }
  void addHeader(const char*, const char*) {}
  int handle(const char* method, const std::string& body) {
    if (g_beforeHttp) g_beforeHttp();
    g_ms += g_httpLatencyMs;
    if (g_afterHttp) g_afterHttp();
    g_httpCount++;
    if (!g_wifiUp) return -1;
    if (g_fbFail) return 503;
    if (url.find("identitytoolkit") != std::string::npos) {
      resp = "{\"idToken\":\"tok\",\"refreshToken\":\"ref\",\"expiresIn\":\"3600\"}"; return 200;
    }
    if (url.find("securetoken") != std::string::npos) {
      resp = "{\"id_token\":\"tok\",\"refresh_token\":\"ref\",\"expires_in\":\"3600\"}"; return 200;
    }
    const std::string base = "https://db.test";
    if (url.rfind(base, 0) != 0) return 404;
    std::string rest = url.substr(base.size());
    size_t q = rest.find(".json");
    if (q == std::string::npos) return 400;
    if (rest.find("auth=tok") == std::string::npos) return 401;
    std::string path = rest.substr(0, q);
    g_httpLog.push_back(std::string(method) + " " + path + (body.empty() ? "" : " " + body));
    std::string m = method;
    if (m == "GET") { resp = fbGetJson(path); return 200; }
    if (m == "PUT") { if (!fbPut(path, body)) return 400; resp = body; return 200; }
    if (m == "POST") { resp = "{\"name\":\"" + fbPost(path, body) + "\"}"; return 200; }
    if (m == "DELETE") { fbDelete(path); resp = "null"; return 200; }
    if (m == "PATCH") return 400;
    return 405;
  }
  int GET() { return handle("GET", ""); }
  int POST(const String& b) { return handle("POST", b.s); }
  int PUT(const String& b) { return handle("PUT", b.s); }
  int PATCH(const String& b) { return handle("PATCH", b.s); }
  int sendRequest(const char* m, uint8_t*, size_t) { return handle(m, ""); }
  String getString() { return String(resp); }
  void end() {}
};
