#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

// Worker-owned fixed storage. No socket peeking: NetworkClient may already own
// unread bytes in its shared RX buffer. Read only through its public interface.
namespace coffeeroast {
// Decision-event counters, not disjoint connection counts: NormalCompletion
// means parser/handler returned, not that a response reached the peer. A write
// failure can also be recorded for that request. No inferred root causes.
enum class HttpLifecycleReason : std::uint8_t {
  Accept, HeaderTimeout, HeaderOversize, MalformedHeader, ParserFailure,
  IdleExpiry, NormalCompletion, WriteFailure, PeerClosed, ServerStop
};

class HttpHeaderAdmission {
 public:
  static constexpr std::size_t kCapacity = 4096U; // Includes final CRLFCRLF.
  enum class Result { Pending, Ready, Oversize, Malformed };
  Result append(int byte) {
    if (size_ == kCapacity) return Result::Oversize;
    if (byte < 0 || byte == 0 || byte == 127 ||
        (byte < 32 && byte != '\r' && byte != '\n' && byte != '\t')) return Result::Malformed;
    if ((byte == '\n' && (size_ == 0U || bytes_[size_ - 1U] != '\r')) ||
        (size_ && bytes_[size_ - 1U] == '\r' && byte != '\n')) return Result::Malformed;
    bytes_[size_++] = static_cast<char>(byte);
    if (size_ >= 4U && std::memcmp(bytes_.data() + size_ - 4U, "\r\n\r\n", 4U) == 0)
      return valid() ? Result::Ready : Result::Malformed;
    return size_ == kCapacity ? Result::Oversize : Result::Pending;
  }
  const char* data() const { return bytes_.data(); }
  std::size_t size() const { return size_; }
  void reset() {
    // Header storage can contain bearer credentials; wipe before reuse/release.
    volatile char* bytes = bytes_.data();
    for (std::size_t i = 0U; i < size_; ++i) bytes[i] = 0;
    size_ = 0U;
  }
 private:
  static bool token(char c) {
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
           (c >= 'a' && c <= 'z') || std::strchr("!#$%&'*+-.^_`|~", c) != nullptr;
  }
  bool nameEquals(std::size_t begin, std::size_t end, const char* name) const {
    if (end - begin != std::strlen(name)) return false;
    for (std::size_t i = begin; i < end; ++i) {
      char c = bytes_[i];
      if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
      if (c != name[i - begin]) return false;
    }
    return true;
  }
  bool valid() const {
    std::size_t end = 0U;
    while (end + 1U < size_ && bytes_[end] != '\r') ++end;
    std::size_t first = 0U;
    while (first < end && token(bytes_[first])) ++first;
    if (first == 0U || first >= end || bytes_[first] != ' ') return false;
    std::size_t second = first + 1U;
    while (second < end && bytes_[second] != ' ') {
      if (static_cast<unsigned char>(bytes_[second]) <= 32U) return false;
      ++second;
    }
    if (second == first + 1U || end - second != 9U ||
        std::memcmp(bytes_.data() + second, " HTTP/1.", 8U) != 0 ||
        (bytes_[end - 1U] != '0' && bytes_[end - 1U] != '1')) return false;
    bool lengthSeen = false;
    std::size_t begin = end + 2U;
    while (begin < size_ - 2U) {
      end = begin;
      while (end + 1U < size_ && bytes_[end] != '\r') ++end;
      std::size_t colon = begin;
      while (colon < end && token(bytes_[colon])) ++colon;
      if (colon == begin || colon == end || bytes_[colon] != ':') return false;
      // Arduino's parser does not implement chunked request bodies. Reject
      // ambiguous framing before canHandle/raw/upload callbacks can run.
      if (nameEquals(begin, colon, "transfer-encoding")) return false;
      if (nameEquals(begin, colon, "content-length")) {
        if (lengthSeen) return false;
        lengthSeen = true;
        std::size_t value = colon + 1U, limit = end;
        while (value < limit && (bytes_[value] == ' ' || bytes_[value] == '\t')) ++value;
        while (limit > value && (bytes_[limit - 1U] == ' ' || bytes_[limit - 1U] == '\t')) --limit;
        if (value == limit) return false;
        std::uint32_t length = 0U;
        for (; value < limit; ++value) {
          if (bytes_[value] < '0' || bytes_[value] > '9') return false;
          const auto digit = static_cast<std::uint32_t>(bytes_[value] - '0');
          if (length > (2147483647U - digit) / 10U) return false;
          length = length * 10U + digit;
        }
      }
      begin = end + 2U;
    }
    return begin == size_ - 2U;
  }
  std::array<char, kCapacity> bytes_{};
  std::size_t size_{0U};
};

// Only the validated header is replayed. Base copies share the exact socket
// handle AND RX buffer; the body is never copied, capped or deadline-limited
// here. Pinned WebServer reads headers via Stream::readStringUntil -> read().
// Its NetworkClient::readBytes/clear body paths keep their original semantics.
class HttpHeaderReplayClient final : public NetworkClient {
 public:
  HttpHeaderReplayClient(const NetworkClient& client, const HttpHeaderAdmission& header)
      : NetworkClient(client), header_(header) {}
  int read() override {
    if (fd() < 0) return -1;
    if (offset_ < header_.size()) return static_cast<unsigned char>(header_.data()[offset_++]);
    return NetworkClient::read();
  }
  // The SDK bulk overload is non-virtual. Header parsing dispatches through
  // virtual read(); bulk body reads retain the original NetworkClient path.
  using NetworkClient::read;
  int peek() override {
    if (fd() < 0) return -1;
    return offset_ < header_.size() ? static_cast<unsigned char>(header_.data()[offset_]) : NetworkClient::peek();
  }
  int available() override {
    if (fd() < 0) return 0;
    return static_cast<int>(header_.size() - offset_) + NetworkClient::available();
  }
 private:
  const HttpHeaderAdmission& header_;
  std::size_t offset_{0U};
};
} // namespace coffeeroast
