#pragma once
#include <functional>
#include <map>
#include "WiFi.h"
#define HTTP_GET 1
#define HTTP_POST 2
struct WebServer {
  std::map<std::string, std::function<void()>> routes;
  std::function<void()> notFound;
  std::map<std::string, std::string> args;
  int lastCode = 0; std::string lastBody;
  WebServer(int) {}
  String arg(const char* k) { auto it = args.find(k); return it == args.end() ? String() : String(it->second); }
  bool hasArg(const char* k) { return args.count(k) > 0; }
  void send(int c, const char*, const String& b) { lastCode = c; lastBody = b.s; }
  void send(int c, const char* t, const char* b) { send(c, t, String(b)); }
  void send_P(int c, const char* t, const char* b) { send(c, t, String(b)); }
  void sendHeader(const char*, const String&, bool) {}
  void on(const char* p, int, std::function<void()> h) { routes[p] = h; }
  void onNotFound(std::function<void()> h) { notFound = h; }
  void begin() {}
  void handleClient() {}
  // test helper
  std::string request(const std::string& path, std::map<std::string, std::string> a = {}) {
    args = a; lastCode = 0; lastBody.clear();
    auto it = routes.find(path);
    if (it != routes.end()) it->second(); else if (notFound) notFound();
    return lastBody;
  }
};
