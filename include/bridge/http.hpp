// The bridge's HTTP endpoints (apps/ofm_bridge): HTTP/1.1 on a Unix socket (a file beside the bridge's history,
// mode 600: only the bridge's user, or root, connects; no network port at all), a thread a connection, one request a
// connection. The gateway workflow calls it with curl --unix-socket. The handler gets the method, the path, the
// query, the headers and the body.
#pragma once

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <cctype>
#include <functional>
#include <map>
#include <string>
#include <thread>

namespace bridge::http {

struct Request {
  std::string method, path;
  std::map<std::string, std::string> query, headers;  // headers' names in lower case
  std::string body;
};
struct Response {
  int code = 200;
  std::string body;
  std::string type = "application/json";
};
using Handler = std::function<Response(const Request&)>;

inline std::string decode(const std::string& s) {
  std::string out;
  for (std::size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '+') out += ' ';
    else if (s[i] == '%' && i + 2 < s.size() && std::isxdigit((unsigned char)s[i + 1]) && std::isxdigit((unsigned char)s[i + 2]))
      out += char(std::stoi(s.substr(i + 1, 2), nullptr, 16)), i += 2;
    else out += s[i];
  }
  return out;
}

// The request on the socket (false: not one): its line, headers and a body of Content-Length (at most 1 MB).
inline bool readRequest(int fd, Request& r) {
  std::string buf;
  char c[4096];
  std::size_t end;
  while ((end = buf.find("\r\n\r\n")) == std::string::npos) {
    const ssize_t n = ::recv(fd, c, sizeof c, 0);
    if (n <= 0 || buf.size() > (1 << 16)) return false;
    buf.append(c, std::size_t(n));
  }
  const std::string head = buf.substr(0, end);
  std::string rest = buf.substr(end + 4);
  const auto l1 = head.find("\r\n");
  const std::string line = head.substr(0, l1);
  const auto s1 = line.find(' '), s2 = line.find(' ', s1 + 1);
  if (s1 == std::string::npos || s2 == std::string::npos) return false;
  r.method = line.substr(0, s1);
  std::string target = line.substr(s1 + 1, s2 - s1 - 1);
  const auto q = target.find('?');
  r.path = decode(target.substr(0, q));
  if (q != std::string::npos) {
    std::string qs = target.substr(q + 1);
    std::size_t p = 0;
    while (p <= qs.size()) {
      std::size_t e = qs.find('&', p);
      if (e == std::string::npos) e = qs.size();
      const std::string part = qs.substr(p, e - p);
      const auto eq = part.find('=');
      if (eq != std::string::npos && eq > 0) r.query.emplace(decode(part.substr(0, eq)), decode(part.substr(eq + 1)));
      p = e + 1;
    }
  }
  std::size_t p = l1 == std::string::npos ? head.size() : l1 + 2;
  while (p < head.size()) {
    std::size_t e = head.find("\r\n", p);
    if (e == std::string::npos) e = head.size();
    const std::string h = head.substr(p, e - p);
    const auto colon = h.find(':');
    if (colon != std::string::npos) {
      std::string k = h.substr(0, colon), v = h.substr(colon + 1);
      for (auto& ch : k) ch = char(std::tolower((unsigned char)ch));
      v.erase(0, v.find_first_not_of(" \t"));
      r.headers[k] = v;
    }
    p = e + 2;
  }
  const std::size_t len = r.headers.count("content-length") ? std::stoul(r.headers["content-length"]) : 0;
  if (len > (1 << 20)) return false;
  while (rest.size() < len) {
    const ssize_t n = ::recv(fd, c, sizeof c, 0);
    if (n <= 0) return false;
    rest.append(c, std::size_t(n));
  }
  r.body = rest.substr(0, len);
  return true;
}

inline const char* reason(int code) {
  switch (code) {
    case 200: return "OK";
    case 202: return "Accepted";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 404: return "Not Found";
    case 409: return "Conflict";
    case 500: return "Internal Server Error";
    case 502: return "Bad Gateway";
    case 503: return "Service Unavailable";
    default: return "";
  }
}

inline void writeResponse(int fd, const Response& r) {
  const std::string out = "HTTP/1.1 " + std::to_string(r.code) + " " + reason(r.code) + "\r\nContent-Type: " + r.type +
                          "\r\nContent-Length: " + std::to_string(r.body.size()) + "\r\nConnection: close\r\n\r\n" + r.body;
  std::size_t sent = 0;
  while (sent < out.size()) {
    const ssize_t n = ::send(fd, out.data() + sent, out.size() - sent, MSG_NOSIGNAL);
    if (n <= 0) return;
    sent += std::size_t(n);
  }
}

class Server {
 public:
  // Listens on the socket file at `path` (one left by an earlier bridge removed first; mode 600).
  Server(const std::string& path, Handler h) : handler_(std::move(h)), path_(path) {
    sockaddr_un a{};
    if (path.size() >= sizeof a.sun_path) throw std::runtime_error("the socket's path is too long: " + path);
    a.sun_family = AF_UNIX;
    std::copy(path.begin(), path.end(), a.sun_path);
    ::unlink(path.c_str());
    fd_ = ::socket(AF_UNIX, SOCK_STREAM, 0);
    const mode_t was = ::umask(0177);  // created 600
    const bool ok = ::bind(fd_, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0 && ::listen(fd_, 64) == 0;
    ::umask(was);
    if (!ok) {
      ::close(fd_);
      throw std::runtime_error("the bridge's socket " + path + " cannot be made");
    }
    ::chmod(path.c_str(), 0600);
  }
  ~Server() { stop(); }
  const std::string& path() const { return path_; }

  // Serves until stop(): each connection on its own thread.
  void run() {
    while (!stopped_) {
      const int c = ::accept(fd_, nullptr, nullptr);
      if (c < 0) {
        if (stopped_) break;
        continue;
      }
      std::thread([this, c] {
        timeval tv{30, 0};
        ::setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        Request r;
        Response resp;
        if (!readRequest(c, r)) resp = {400, R"({"error":"bad request"})"};
        else {
          try {
            resp = handler_(r);
          } catch (const std::exception& e) {
            resp = {500, std::string(R"({"error":")") + e.what() + "\"}"};
          }
        }
        writeResponse(c, resp);
        ::close(c);
      }).detach();
    }
  }
  void stop() {
    if (stopped_.exchange(true)) return;
    ::shutdown(fd_, SHUT_RDWR);
    ::close(fd_);
    ::unlink(path_.c_str());
  }

 private:
  Handler handler_;
  std::string path_;
  int fd_ = -1;
  std::atomic<bool> stopped_{false};
};

}  // namespace bridge::http
