#pragma once

#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>

static String percentEncode(const char* text) {
  static const char hex[] = "0123456789ABCDEF";
  String out;
  for (const unsigned char* p = reinterpret_cast<const unsigned char*>(text); *p; ++p) {
    const unsigned char c = *p;
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
        c == '-' || c == '_' || c == '.' || c == '~') {
      out += static_cast<char>(c);
    } else {
      out += '%'; out += hex[c >> 4]; out += hex[c & 15];
    }
  }
  return out;
}

class ResponseBuffer : public Stream {
 public:
  ResponseBuffer(String& text, size_t limit) : text_(text), limit_(limit) { text_ = ""; }
  size_t write(uint8_t c) override { return write(&c, 1); }
  size_t write(const uint8_t* bytes, size_t count) override {
    if (count > limit_ - text_.length() || !text_.concat(reinterpret_cast<const char*>(bytes), count)) return 0;
    return count;
  }
  int available() override { return 0; }
  int read() override { return -1; }
  int peek() override { return -1; }
  void flush() override {}
 private:
  String& text_;
  size_t limit_;
};

class FirebaseClient {
 public:
  bool configured() const {
    const String url(FIREBASE_DB_URL);
    return url.startsWith("https://") && url.length() > 8 &&
           url.indexOf('@', 8) == -1 && url.indexOf('?', 8) == -1 && url.indexOf('#', 8) == -1 &&
           (url.indexOf('/', 8) == -1 || url.indexOf('/', 8) == static_cast<int>(url.length()) - 1) &&
           FIREBASE_API_KEY[0] && FIREBASE_EMAIL[0] && FIREBASE_PASSWORD[0] && FIREBASE_ROOT_CA[0];
  }

  bool request(const char* method, const char* path, const String& body, String* response = nullptr,
               size_t limit = 8192, const char* query = nullptr) {
    if (!authenticate()) return false;
    String url(FIREBASE_DB_URL);
    if (url.endsWith("/")) url.remove(url.length() - 1);
    url += path; url += ".json?auth="; url += percentEncode(id_.c_str());
    if (query) { url += '&'; url += query; }
    const uint32_t started = millis();
    const int code = exchange(method, url, body, "application/json", response, limit);
    if (code == 401) { id_ = ""; attempted_ = false; }
    if (ok(code)) {
      const uint32_t elapsed = millis() - started;
      if (!okCount || elapsed < minLatency) minLatency = elapsed;
      if (elapsed > maxLatency) maxLatency = elapsed;
      latencySum += elapsed;
      ++okCount;
      return true;
    }
    ++failCount;
    Serial.printf("Firebase request failed (%s, %d)\n", method, code);
    return false;
  }

  uint32_t okCount = 0, failCount = 0, minLatency = 0, maxLatency = 0;
  uint64_t latencySum = 0;

 private:
  static bool ok(int status) { return status >= 200 && status < 300; }

  static int exchange(const char* method, const String& url, const String& body, const char* content,
                      String* response, size_t limit) {
    WiFiClientSecure client;
    client.setCACert(FIREBASE_ROOT_CA);
    client.setHandshakeTimeout(4);
    HTTPClient http;
    http.setConnectTimeout(2500);
    http.setTimeout(2500);
    http.setFollowRedirects(HTTPC_DISABLE_FOLLOW_REDIRECTS);
    if (!http.begin(client, url)) return -1;
    http.addHeader("Content-Type", content);
    int code = http.sendRequest(method, reinterpret_cast<uint8_t*>(const_cast<char*>(body.c_str())), body.length());
    if (response && ok(code)) {
      ResponseBuffer buffer(*response, limit);
      if (http.getSize() > static_cast<int>(limit) || http.writeToStream(&buffer) < 0) code = -2;
    }
    http.end();
    return code;
  }

  bool authenticate() {
    if (!id_.isEmpty() && millis() - tokenAt_ < tokenFor_) return true;
    if (!configured() || WiFi.status() != WL_CONNECTED || (attempted_ && millis() - lastAttempt_ < 3000)) return false;
    lastAttempt_ = millis();
    attempted_ = true;
    String response;
    if (!refresh_.isEmpty()) {
      const String url = String("https://securetoken.googleapis.com/v1/token?key=") + percentEncode(FIREBASE_API_KEY);
      const String body = String("grant_type=refresh_token&refresh_token=") + percentEncode(refresh_.c_str());
      const int status = exchange("POST", url, body, "application/x-www-form-urlencoded", &response, 8192);
      if (ok(status) && updateToken(response, "id_token", "refresh_token", "expires_in")) return true;
      if (status != 400 && status != 401) return false;
      refresh_ = "";
    }
    JsonDocument credentials;
    credentials["email"] = FIREBASE_EMAIL;
    credentials["password"] = FIREBASE_PASSWORD;
    credentials["returnSecureToken"] = true;
    String body;
    serializeJson(credentials, body);
    const String url = String("https://identitytoolkit.googleapis.com/v1/accounts:signInWithPassword?key=") +
                       percentEncode(FIREBASE_API_KEY);
    const int status = exchange("POST", url, body, "application/json", &response, 8192);
    return ok(status) && updateToken(response, "idToken", "refreshToken", "expiresIn");
  }

  bool updateToken(const String& response, const char* idField, const char* refreshField, const char* expiryField) {
    JsonDocument parsed;
    if (deserializeJson(parsed, response)) return false;
    const char* id = parsed[idField] | "";
    const char* refresh = parsed[refreshField] | "";
    const char* expiry = parsed[expiryField] | "";
    const long seconds = atol(expiry);
    if (!id[0] || !refresh[0] || seconds < 1 || seconds > 86400) return false;
    id_ = id;
    refresh_ = refresh;
    tokenAt_ = millis();
    tokenFor_ = (seconds > 60 ? seconds - 60 : seconds) * 1000;
    return !id_.isEmpty() && !refresh_.isEmpty();
  }

  String id_, refresh_;
  uint32_t tokenAt_ = 0, tokenFor_ = 0, lastAttempt_ = 0;
  bool attempted_ = false;
};
