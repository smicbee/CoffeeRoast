#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {
constexpr std::size_t kMaxJsonBytes = 128 * 1024;
constexpr std::size_t kMaxCases = 128;
constexpr std::size_t kMaxDepth = 32;

struct Json {
  enum class Type { Null, Bool, Number, String, Object, Array } type = Type::Null;
  bool boolean = false;
  double number = 0;
  std::string string;
  std::map<std::string, Json> object;
  std::vector<Json> array;
};

class JsonParser {
 public:
  explicit JsonParser(std::string_view input) : input_(input) {}
  Json parse() { Json value = valueAt(0); whitespace(); if (pos_ != input_.size()) fail("trailing JSON"); return value; }
 private:
  std::string_view input_; std::size_t pos_ = 0;
  [[noreturn]] void fail(const char* why) const { throw std::runtime_error(std::string("malformed JSON at byte ") + std::to_string(pos_) + ": " + why); }
  void whitespace() { while (pos_ < input_.size() && (input_[pos_] == ' ' || input_[pos_] == '\n' || input_[pos_] == '\r' || input_[pos_] == '\t')) ++pos_; }
  void expect(char c) { whitespace(); if (pos_ >= input_.size() || input_[pos_] != c) fail("unexpected token"); ++pos_; }
  Json valueAt(std::size_t depth) {
    if (depth > kMaxDepth) fail("nesting limit");
    whitespace();
    if (pos_ >= input_.size()) fail("unexpected end");
    if (input_[pos_] == '{') return objectAt(depth + 1);
    if (input_[pos_] == '[') return arrayAt(depth + 1);
    if (input_[pos_] == '"') { Json v; v.type = Json::Type::String; v.string = stringAt(); return v; }
    if (input_.substr(pos_, 4) == "true") { pos_ += 4; Json v; v.type = Json::Type::Bool; v.boolean = true; return v; }
    if (input_.substr(pos_, 5) == "false") { pos_ += 5; Json v; v.type = Json::Type::Bool; return v; }
    if (input_.substr(pos_, 4) == "null") { pos_ += 4; return {}; }
    const std::size_t start = pos_;
    if (input_[pos_] == '-' || (input_[pos_] >= '0' && input_[pos_] <= '9')) {
      while (pos_ < input_.size() && std::string_view("-+.eE0123456789").find(input_[pos_]) != std::string_view::npos) ++pos_;
      try { Json v; v.type = Json::Type::Number; v.number = std::stod(std::string(input_.substr(start, pos_ - start))); return v; }
      catch (...) { fail("invalid number"); }
    }
    fail("invalid value");
  }
  std::string stringAt() {
    expect('"'); std::string out;
    while (pos_ < input_.size()) {
      const char c = input_[pos_++];
      if (c == '"') return out;
      if (static_cast<unsigned char>(c) < 0x20) fail("control character in string");
      if (c != '\\') { out += c; continue; }
      if (pos_ >= input_.size()) fail("unterminated escape");
      const char escaped = input_[pos_++];
      if (escaped == '"' || escaped == '\\' || escaped == '/') out += escaped;
      else if (escaped == 'b' || escaped == 'f' || escaped == 'n' || escaped == 'r' || escaped == 't') out += '?';
      else if (escaped == 'u') { if (pos_ + 4 > input_.size()) fail("short unicode escape"); pos_ += 4; out += '?'; }
      else fail("unknown escape");
    }
    fail("unterminated string");
  }
  Json objectAt(std::size_t depth) {
    Json v; v.type = Json::Type::Object; expect('{'); whitespace();
    if (pos_ < input_.size() && input_[pos_] == '}') { ++pos_; return v; }
    while (true) {
      whitespace(); if (pos_ >= input_.size() || input_[pos_] != '"') fail("object key");
      std::string key = stringAt(); expect(':'); if (v.object.size() >= kMaxCases * 8) fail("object member limit");
      if (!v.object.emplace(key, valueAt(depth)).second) fail("duplicate object key");
      whitespace(); if (pos_ >= input_.size()) fail("unterminated object");
      if (input_[pos_] == '}') { ++pos_; return v; } expect(',');
    }
  }
  Json arrayAt(std::size_t depth) {
    Json v; v.type = Json::Type::Array; expect('['); whitespace();
    if (pos_ < input_.size() && input_[pos_] == ']') { ++pos_; return v; }
    while (true) { if (v.array.size() >= kMaxCases * 8) fail("array member limit"); v.array.push_back(valueAt(depth)); whitespace(); if (pos_ >= input_.size()) fail("unterminated array"); if (input_[pos_] == ']') { ++pos_; return v; } expect(','); }
  }
};

const Json& required(const Json& object, const std::string& key, Json::Type type) {
  if (object.type != Json::Type::Object) throw std::runtime_error("expected object");
  const auto it = object.object.find(key);
  if (it == object.object.end() || it->second.type != type) throw std::runtime_error("missing/wrong type for " + key);
  return it->second;
}
std::string str(const Json& o, const std::string& k) { return required(o, k, Json::Type::String).string; }
double num(const Json& o, const std::string& k) { return required(o, k, Json::Type::Number).number; }
bool boolean(const Json& o, const std::string& k) { return required(o, k, Json::Type::Bool).boolean; }
std::optional<std::string> optStr(const Json& o, const std::string& k) { auto i=o.object.find(k); return i == o.object.end() ? std::nullopt : std::optional<std::string>(required(o,k,Json::Type::String).string); }
std::optional<unsigned long long> optUInt(const Json& o, const std::string& k) { auto i=o.object.find(k); if (i == o.object.end()) return std::nullopt; const double n=num(o,k); if (n < 0 || n != static_cast<unsigned long long>(n)) throw std::runtime_error("wrong integer type for " + k); return static_cast<unsigned long long>(n); }
std::string readBounded(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary); if (!in) throw std::runtime_error("cannot read " + path.string());
  in.seekg(0, std::ios::end); const auto size=in.tellg(); if (size < 0 || static_cast<std::size_t>(size) > kMaxJsonBytes) throw std::runtime_error("JSON file exceeds bounded parser limit");
  in.seekg(0); std::string text(static_cast<std::size_t>(size), '\0');
  in.read(text.data(), static_cast<std::streamsize>(text.size()));
  if (!in && !in.eof()) throw std::runtime_error("short read " + path.string());
  return text;
}
Json load(const std::filesystem::path& p) { return JsonParser(readBounded(p)).parse(); }

struct Message { std::string name, file, type, device, boot; std::optional<unsigned long long> eventSeq, telemetrySeq, stateRevision, commandSeq; std::optional<std::string> requestId, eventKind, admission, outcome, reasonCode, retryDisposition; std::optional<bool> changed; };
struct Meta { std::string file, schema, frame, runtime, expectedType; std::optional<unsigned long long> expectedEventSeq, expectedTelemetrySeq, expectedStateRevision, expectedCommandSeq; std::optional<std::string> expectedRequestId, admission, outcome, reasonCode, reason, eventKind, retryDisposition; std::optional<bool> changed; };
Message message(const std::string& name, const Json& raw) {
  Message m; m.name=name; m.type=str(raw,"type"); m.device=str(raw,"deviceId"); m.boot=str(raw,"bootId");
  m.eventSeq=optUInt(raw,"eventSeq"); m.telemetrySeq=optUInt(raw,"telemetrySeq"); m.stateRevision=optUInt(raw,"stateRevision"); m.commandSeq=optUInt(raw,"commandSeq");
  m.requestId=optStr(raw,"requestId"); m.eventKind=optStr(raw,"eventKind"); m.admission=optStr(raw,"admission"); m.outcome=optStr(raw,"outcome"); m.reasonCode=optStr(raw,"reasonCode"); m.retryDisposition=optStr(raw,"retryDisposition");
  auto it=raw.object.find("changed"); if (it != raw.object.end()) m.changed=boolean(raw,"changed"); return m;
}
Meta meta(const Json& x) {
  Meta m; m.file=str(x,"file"); m.schema=str(x,"schema"); m.frame=str(x,"frame"); m.runtime=str(x,"runtime"); m.expectedType=str(x,"expectedType");
  m.expectedEventSeq=optUInt(x,"expectedEventSeq"); m.expectedTelemetrySeq=optUInt(x,"expectedTelemetrySeq"); m.expectedStateRevision=optUInt(x,"expectedStateRevision"); m.expectedCommandSeq=optUInt(x,"expectedCommandSeq"); m.expectedRequestId=optStr(x,"expectedRequestId"); m.admission=optStr(x,"admission"); m.outcome=optStr(x,"outcome"); m.reasonCode=optStr(x,"reasonCode"); m.reason=optStr(x,"reason"); m.eventKind=optStr(x,"eventKind"); m.retryDisposition=optStr(x,"retryDisposition"); auto i=x.object.find("changed"); if(i!=x.object.end())m.changed=boolean(x,"changed"); return m;
}
bool check(bool condition, const std::string& what) { if (!condition) std::cerr << "FAIL: " << what << '\n'; return condition; }

bool modeledFieldsMatch(const Message& m, const Meta& e, const Json& raw) {
  if (m.type != e.expectedType) return false;
  if (e.expectedStateRevision && m.stateRevision != e.expectedStateRevision) return false;
  if (e.expectedRequestId && m.requestId != e.expectedRequestId) return false;
  if (e.expectedCommandSeq && m.commandSeq != e.expectedCommandSeq) return false;
  if (e.admission && m.admission != e.admission) return false;
  if (e.outcome && m.outcome != e.outcome) return false;
  if (e.reasonCode && m.reasonCode != e.reasonCode) return false;
  if (e.retryDisposition && m.retryDisposition != e.retryDisposition) return false;
  if (e.eventKind && m.eventKind != e.eventKind) return false;
  if (e.changed && m.changed != e.changed) return false;
  // Known wire types must expose the fields that this test models; this is deliberately not a schema oracle.
  const auto nestedType = [&raw](const char* container, const char* field, Json::Type type) {
    const auto it = raw.object.find(container);
    if (it == raw.object.end() || it->second.type != Json::Type::Object) return false;
    const auto fieldIt = it->second.object.find(field);
    return fieldIt != it->second.object.end() && fieldIt->second.type == type;
  };
  if (m.type == "welcome" || m.type == "snapshot") return m.eventSeq && m.telemetrySeq && m.stateRevision && nestedType("snapshot", "state", Json::Type::String) && nestedType("snapshot", "heaterOn", Json::Type::Bool) && nestedType("snapshot", "fanPwm", Json::Type::Number) && nestedType("snapshot", "temperatureC", Json::Type::Number);
  if (m.type == "telemetry") return m.telemetrySeq && m.stateRevision && nestedType("sample", "temperatureC", Json::Type::Number) && nestedType("sample", "heaterOn", Json::Type::Bool) && nestedType("sample", "fanPwm", Json::Type::Number);
  if (m.type == "event") return m.eventSeq && m.stateRevision && m.eventKind && nestedType("snapshot", "state", Json::Type::String);
  if (m.type == "resetRequired") return m.eventSeq && m.telemetrySeq && m.stateRevision && raw.object.count("reason") && nestedType("snapshot", "state", Json::Type::String);
  if (m.type == "commandAck") return m.requestId && m.commandSeq && m.admission && m.retryDisposition;
  if (m.type == "commandResult") return m.requestId && m.commandSeq && m.stateRevision && m.outcome && m.changed && m.retryDisposition && nestedType("snapshot", "state", Json::Type::String);
  return false;
}
} // namespace

int main() {
  try {
    const std::filesystem::path dir=COFFEE_ROAST_SESSION_V2_FIXTURE_DIR; const Json index=load(dir/"index.json"); const Json cases=required(index,"cases",Json::Type::Object);
    if (!check(cases.object.size() > 0 && cases.object.size() <= kMaxCases, "bounded non-empty indexed corpus")) return 1;
    const std::vector<std::string> baseline={"welcome","snapshot","telemetry","command-ack","command-result-applied","command-result-stale","command-result-conflict","reset-required","unknown-type","oversize","wrong-event-sequence","wrong-telemetry-sequence","wrong-boot"};
    for (const auto& name: baseline) if (!check(cases.object.count(name) != 0, "required baseline case: "+name)) return 1;
    const std::string expectedDevice=str(index,"expectedDeviceId"), expectedBoot=str(index,"expectedBoot");
    const auto expectedEventSeq=static_cast<unsigned long long>(num(index,"expectedEventSeq"));
    const auto expectedTelemetrySeq=static_cast<unsigned long long>(num(index,"expectedTelemetrySeq"));
    std::map<std::string,Message> parsed;
    for (const auto& [name, entry] : cases.object) {
      const Meta e=meta(entry); const auto rawPath=dir/e.file; std::string rawText; Json raw; Message m;
      try { rawText=readBounded(rawPath); raw=JsonParser(rawText).parse(); m=message(name,raw); }
      catch (const std::exception& error) { throw std::runtime_error(name+": "+error.what()); }
      parsed.emplace(name,m);
      const bool known=m.type != "mystery" && modeledFieldsMatch(m,e,raw); const bool frame=rawText.size() <= 4096;
      const auto expectedEvent = (m.type == "event" || m.type == "resetRequired") ? expectedEventSeq + 1 : expectedEventSeq;
      const auto expectedTelemetry = (m.type == "telemetry" || m.type == "resetRequired") ? expectedTelemetrySeq + 1 : expectedTelemetrySeq;
      const bool cursors = (!m.eventSeq || *m.eventSeq == expectedEvent) && (!m.telemetrySeq || *m.telemetrySeq == expectedTelemetry);
      const bool runtime=known && frame && m.device==expectedDevice && m.boot==expectedBoot && cursors;
      if (!check(known == (e.schema=="valid"), name+" modeled schema classification") || !check(frame == (e.frame=="valid"), name+" frame classification") || !check(runtime == (e.runtime=="valid"), name+" runtime classification")) return 1;
    }
    if (!check(parsed.at("command-ack").requestId == parsed.at("command-result-applied").requestId, "ACK/result request correlation")) return 1;
    if (!check(parsed.at("command-ack").commandSeq == parsed.at("command-result-applied").commandSeq, "ACK/result sequence correlation")) return 1;
    if (!check(parsed.at("command-ack").device == parsed.at("command-result-applied").device && parsed.at("command-ack").boot == parsed.at("command-result-applied").boot, "ACK/result identity correlation")) return 1;
    return 0;
  } catch (const std::exception& error) { std::cerr << "session protocol test error: " << error.what() << '\n'; return 1; }
}
