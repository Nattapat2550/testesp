#pragma once
// Small functional subset of the ArduinoJson 7 API, written for simulation tests.
#include <Arduino.h>
#include <memory>
#include <vector>
#include <utility>

struct JVal {
  enum T { Null, Bool, Int, Float, Str, Obj, Arr } t = Null;
  bool b = false;
  long long i = 0;
  double f = 0;
  std::string s;
  std::vector<std::pair<std::string, std::shared_ptr<JVal>>> obj;
  std::vector<std::shared_ptr<JVal>> arr;
  JVal* find(const std::string& k) {
    if (t != Obj) return nullptr;
    for (auto& kv : obj) if (kv.first == k) return kv.second.get();
    return nullptr;
  }
  JVal* ensure(const std::string& k) {
    if (t != Obj) { t = Obj; obj.clear(); }
    if (JVal* v = find(k)) return v;
    obj.emplace_back(k, std::make_shared<JVal>());
    return obj.back().second.get();
  }
};

// ---------------- parse / serialize ----------------
struct JParser {
  const char* p; const char* e; bool ok = true;
  void ws() { while (p < e && (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t')) p++; }
  bool str(std::string& out) {
    if (p >= e || *p != '"') return false;
    p++;
    while (p < e && *p != '"') {
      if (*p == '\\') {
        p++; if (p >= e) return false;
        switch (*p) {
          case 'n': out += '\n'; break; case 't': out += '\t'; break; case 'r': out += '\r'; break;
          case 'b': out += '\b'; break; case 'f': out += '\f'; break;
          case 'u': {
            if (e - p < 5) return false;
            unsigned cp = strtoul(std::string(p + 1, p + 5).c_str(), nullptr, 16); p += 4;
            if (cp < 0x80) out += (char)cp;
            else if (cp < 0x800) { out += (char)(0xC0 | (cp >> 6)); out += (char)(0x80 | (cp & 63)); }
            else { out += (char)(0xE0 | (cp >> 12)); out += (char)(0x80 | ((cp >> 6) & 63)); out += (char)(0x80 | (cp & 63)); }
            break;
          }
          default: out += *p;
        }
        p++;
      } else out += *p++;
    }
    if (p >= e) return false;
    p++;
    return true;
  }
  bool val(JVal& v) {
    ws(); if (p >= e) return false;
    if (*p == '{') {
      p++; v.t = JVal::Obj; ws();
      if (p < e && *p == '}') { p++; return true; }
      while (true) {
        ws(); std::string k; if (!str(k)) return false; ws();
        if (p >= e || *p != ':') return false; p++;
        auto c = std::make_shared<JVal>(); if (!val(*c)) return false;
        v.obj.emplace_back(k, c); ws();
        if (p < e && *p == ',') { p++; continue; }
        if (p < e && *p == '}') { p++; return true; }
        return false;
      }
    }
    if (*p == '[') {
      p++; v.t = JVal::Arr; ws();
      if (p < e && *p == ']') { p++; return true; }
      while (true) {
        auto c = std::make_shared<JVal>(); if (!val(*c)) return false; v.arr.push_back(c); ws();
        if (p < e && *p == ',') { p++; continue; }
        if (p < e && *p == ']') { p++; return true; }
        return false;
      }
    }
    if (*p == '"') { v.t = JVal::Str; return str(v.s); }
    if (!strncmp(p, "true", std::min<size_t>(4, e - p)) && e - p >= 4) { p += 4; v.t = JVal::Bool; v.b = true; return true; }
    if (!strncmp(p, "false", std::min<size_t>(5, e - p)) && e - p >= 5) { p += 5; v.t = JVal::Bool; v.b = false; return true; }
    if (!strncmp(p, "null", std::min<size_t>(4, e - p)) && e - p >= 4) { p += 4; v.t = JVal::Null; return true; }
    const char* s0 = p; bool isF = false;
    if (p < e && (*p == '-' || *p == '+')) p++;
    while (p < e && ((*p >= '0' && *p <= '9') || *p == '.' || *p == 'e' || *p == 'E' || *p == '-' || *p == '+')) {
      if (*p == '.' || *p == 'e' || *p == 'E') isF = true; p++;
    }
    if (p == s0) return false;
    std::string num(s0, p);
    if (isF) { v.t = JVal::Float; v.f = atof(num.c_str()); } else { v.t = JVal::Int; v.i = atoll(num.c_str()); }
    return true;
  }
};

inline void jEsc(std::string& o, const std::string& s) {
  o += '"';
  for (char c : s) {
    if (c == '"' || c == '\\') { o += '\\'; o += c; }
    else if (c == '\n') o += "\\n";
    else o += c;
  }
  o += '"';
}
inline void jSer(std::string& o, const JVal& v) {
  switch (v.t) {
    case JVal::Null: o += "null"; break;
    case JVal::Bool: o += v.b ? "true" : "false"; break;
    case JVal::Int: o += std::to_string(v.i); break;
    case JVal::Float: { char b[40]; snprintf(b, sizeof b, "%.6g", v.f); o += b; break; }
    case JVal::Str: jEsc(o, v.s); break;
    case JVal::Obj: {
      o += '{'; bool first = true;
      for (auto& kv : v.obj) { if (!first) o += ','; first = false; jEsc(o, kv.first); o += ':'; jSer(o, *kv.second); }
      o += '}'; break;
    }
    case JVal::Arr: {
      o += '['; bool first = true;
      for (auto& c : v.arr) { if (!first) o += ','; first = false; jSer(o, *c); }
      o += ']'; break;
    }
  }
}

// ---------------- API surface ----------------
struct JsonObject;
struct JsonVariant {
  JVal* parent = nullptr;    // object holding the key (may need creating on write)
  std::string key;
  JVal* direct = nullptr;    // when the variant is a value itself (e.g. pair value)
  JVal* get() const { return direct ? direct : (parent ? parent->find(key) : nullptr); }
  JVal* ensure() { return direct ? direct : parent->ensure(key); }

  template <class T> bool is() const;
  template <class T> T as() const;
  template <class T> T to();
  bool isNull() const { JVal* v = get(); return !v || v->t == JVal::Null; }

  bool operator|(bool d) const { JVal* v = get(); return v && v->t == JVal::Bool ? v->b : d; }
  float operator|(float d) const { JVal* v = get(); return !v ? d : v->t == JVal::Float ? (float)v->f : v->t == JVal::Int ? (float)v->i : d; }
  double operator|(double d) const { JVal* v = get(); return !v ? d : v->t == JVal::Float ? v->f : v->t == JVal::Int ? (double)v->i : d; }
  long long operator|(long long d) const { JVal* v = get(); return v && v->t == JVal::Int ? v->i : d; }
  int operator|(int d) const { JVal* v = get(); return v && v->t == JVal::Int ? (int)v->i : d; }
  const char* operator|(const char* d) const { JVal* v = get(); return v && v->t == JVal::Str ? v->s.c_str() : d; }

  JsonVariant operator[](const char* k) const { JsonVariant r; r.parent = const_cast<JsonVariant*>(this)->ensureObjForRead(); r.key = k; return r; }
  JVal* ensureObjForRead() { return get(); }

  JsonVariant& operator=(bool x) { JVal* v = ensure(); *v = JVal(); v->t = JVal::Bool; v->b = x; return *this; }
  JsonVariant& operator=(int x) { return setInt(x); }
  JsonVariant& operator=(unsigned x) { return setInt(x); }
  JsonVariant& operator=(long x) { return setInt(x); }
  JsonVariant& operator=(unsigned long x) { return setInt((long long)x); }
  JsonVariant& operator=(long long x) { return setInt(x); }
  JsonVariant& operator=(float x) { return setF(x); }
  JsonVariant& operator=(double x) { return setF(x); }
  JsonVariant& operator=(const char* x) { JVal* v = ensure(); *v = JVal(); v->t = JVal::Str; v->s = x ? x : ""; return *this; }
  JsonVariant& operator=(const String& x) { return operator=(x.c_str()); }
  JsonVariant& setInt(long long x) { JVal* v = ensure(); *v = JVal(); v->t = JVal::Int; v->i = x; return *this; }
  JsonVariant& setF(double x) { JVal* v = ensure(); *v = JVal(); v->t = JVal::Float; v->f = x; return *this; }
};

struct JsonString { std::string s; const char* c_str() const { return s.c_str(); } };
struct JsonPair {
  std::string k; JVal* v;
  JsonString key() const { return JsonString{k}; }
  JsonVariant value() const { JsonVariant r; r.direct = v; return r; }
};
struct JsonPairIter {
  std::vector<std::pair<std::string, std::shared_ptr<JVal>>>::iterator it;
  JsonPair operator*() const { return JsonPair{it->first, it->second.get()}; }
  JsonPairIter& operator++() { ++it; return *this; }
  bool operator!=(const JsonPairIter& o) const { return it != o.it; }
};
struct JsonObject {
  JVal* v = nullptr;
  bool isNull() const { return !v || v->t != JVal::Obj; }
  JsonVariant operator[](const char* k) const { JsonVariant r; r.parent = v; r.key = k; return r; }
  JsonPairIter begin() const { static std::vector<std::pair<std::string, std::shared_ptr<JVal>>> empty; return JsonPairIter{isNull() ? empty.begin() : v->obj.begin()}; }
  JsonPairIter end() const { static std::vector<std::pair<std::string, std::shared_ptr<JVal>>> empty; return JsonPairIter{isNull() ? empty.end() : v->obj.end()}; }
};

template <> inline bool JsonVariant::is<float>() const { JVal* v = get(); return v && (v->t == JVal::Float || v->t == JVal::Int); }
template <> inline bool JsonVariant::is<double>() const { return is<float>(); }
template <> inline bool JsonVariant::is<bool>() const { JVal* v = get(); return v && v->t == JVal::Bool; }
template <> inline bool JsonVariant::is<JsonObject>() const { JVal* v = get(); return v && v->t == JVal::Obj; }
template <> inline float JsonVariant::as<float>() const { return operator|(0.0f); }
template <> inline JsonObject JsonVariant::as<JsonObject>() const { JVal* v = get(); return JsonObject{v && v->t == JVal::Obj ? v : nullptr}; }
template <> inline JsonObject JsonVariant::to<JsonObject>() { JVal* v = ensure(); *v = JVal(); v->t = JVal::Obj; return JsonObject{v}; }

struct JsonDocument {
  std::shared_ptr<JVal> root = std::make_shared<JVal>();
  JsonVariant operator[](const char* k) { JsonVariant r; r.parent = root.get(); r.key = k; return r; }
  template <class T> bool is() const;
  template <class T> T as() const;
};
template <> inline bool JsonDocument::is<JsonObject>() const { return root->t == JVal::Obj; }
template <> inline JsonObject JsonDocument::as<JsonObject>() const { return JsonObject{root->t == JVal::Obj ? root.get() : nullptr}; }

struct DeserializationError {
  bool err = false;
  explicit operator bool() const { return err; }
  const char* c_str() const { return err ? "InvalidInput" : "Ok"; }
};
inline DeserializationError jParse(JsonDocument& d, const char* s, size_t n) {
  d.root = std::make_shared<JVal>();
  JParser P{s, s + n};
  bool ok = P.val(*d.root);
  P.ws();
  return DeserializationError{!ok};
}
inline DeserializationError deserializeJson(JsonDocument& d, const String& s) { return jParse(d, s.c_str(), s.length()); }
inline DeserializationError deserializeJson(JsonDocument& d, const char* s) { return jParse(d, s, strlen(s)); }
inline DeserializationError deserializeJson(JsonDocument& d, char* s) { return jParse(d, s, strlen(s)); }
inline size_t serializeJson(const JsonDocument& d, String& out) { std::string o; jSer(o, *d.root); out = String(o); return o.size(); }
