// eod_git: the store (svr-net/eod) for the bridge through libgit2 (include/eod/git.hpp), never file by file through
// GitHub's API: a bare clone (no working copy) at --dir, made once (main's newest commit), fetched again when a read
// finds it older than --fresh seconds; reads from it are local; a write is one commit of any number of files, pushed
// (never forced; made again on top of a newer main when another push came first). Processes share the clone: a lock
// file beside it (shared while reading, exclusive while fetching or writing). EOD_TOKEN: the HTTPS password.
//
//   eod_git --dir D [--url https://github.com/svr-net/eod.git] [--fresh 30] get PATH   the file's bytes (exit 3: none;
//                                                     10: from the clone as it was, the fetch failed: its reason on stderr)
//   eod_git --dir D ... ls DIR                                                       the folder's names, one a line
//   eod_git --dir D ... put --message M < manifest    manifest lines "PATH<TAB>FILE" (FILE "-": PATH removed);
//                                                     prints the commit's short id, or "unchanged"
//   eod_git --dir D ... fetch                                                        the clone brought up to date
#include <sys/file.h>
#include <fcntl.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include "eod/git.hpp"

namespace {

namespace fs = std::filesystem;
namespace git = eod::git;

// A lock on the clone, held while it lives (flock: released when the process ends, whatever happens).
struct Lock {
  int fd = -1;
  Lock(const std::string& path, bool exclusive) {
    fd = ::open(path.c_str(), O_CREAT | O_RDWR, 0644);
    if (fd < 0 || ::flock(fd, exclusive ? LOCK_EX : LOCK_SH) != 0) throw std::runtime_error("lock " + path);
  }
  ~Lock() {
    if (fd >= 0) ::flock(fd, LOCK_UN), ::close(fd);
  }
  Lock(const Lock&) = delete;
  Lock& operator=(const Lock&) = delete;
};

long long age(const std::string& stamp) {
  std::error_code ec;
  const auto t = fs::last_write_time(stamp, ec);
  if (ec) return 1LL << 40;
  return std::chrono::duration_cast<std::chrono::seconds>(fs::file_time_type::clock::now() - t).count();
}
void touch(const std::string& stamp) { std::ofstream(stamp) << std::time(nullptr) << "\n"; }

}  // namespace

int main(int argc, char** argv) {
  std::string dir, url = "https://github.com/svr-net/eod.git", message, cmd, arg;
  long long fresh = 30;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    const auto next = [&]() -> std::string { if (i + 1 >= argc) throw std::runtime_error("missing value for " + a); return argv[++i]; };
    if (a == "--dir") dir = next();
    else if (a == "--url") url = next();
    else if (a == "--fresh") fresh = std::stoll(next());
    else if (a == "--message") message = next();
    else if (cmd.empty()) cmd = a;
    else arg = a;
  }
  if (dir.empty() || cmd.empty()) {
    std::cerr << "usage: eod_git --dir D get PATH | ls DIR | put --message M < manifest | fetch (see the source's head)\n";
    return 2;
  }
  const std::string lock = dir + ".lock", stamp = dir + ".fetched";
  {
    std::error_code ec;
    const fs::path parent = fs::path(dir).parent_path();
    if (!parent.empty()) fs::create_directories(parent, ec);  // the clone's folder (its lock and stamp beside it)
  }
  // main's newest commit only over HTTPS; a local remote (the checks' stand-in) whole: libgit2 fetches no shallow
  // history from one ("shallow fetch is not supported by the local transport", 1.9)
  const int depth = url.rfind("file:", 0) == 0 || url.rfind("/", 0) == 0 ? 0 : 1;
  git::init();
  // the system's certificates wherever this runs (a static build carries no path of its own)
  for (const char* ca : {"/etc/ssl/certs/ca-certificates.crt", "/etc/ssl/cert.pem", "/etc/pki/tls/certs/ca-bundle.crt"})
    if (fs::exists(ca)) { git_libgit2_opts(GIT_OPT_SET_SSL_CERT_LOCATIONS, ca, nullptr); break; }
  try {
    // made (or brought up to date) under the exclusive lock; a fresh clone needs no fetch. A fetch that fails with a
    // clone already there: its reason (the reads use the clone as it is, said stale)
    const auto ready = [&](bool force) -> std::string {
      if (!force && fs::exists(dir) && age(stamp) < fresh) return "";
      Lock l(lock, true);
      if (!force && fs::exists(dir) && age(stamp) < fresh) return "";  // another process fetched meanwhile
      const bool had = fs::exists(dir);
      git_repository* r = git::openBare(dir, url, depth);
      try {
        if (had) git::fetchMain(r, depth);
      } catch (const std::exception& e) {
        git_repository_free(r);
        return e.what();
      }
      git_repository_free(r);
      touch(stamp);
      return "";
    };
    if (cmd == "fetch") {
      const std::string why = ready(true);
      if (!why.empty()) throw std::runtime_error(why);
      return 0;
    }
    if (cmd == "get" || cmd == "ls") {
      const std::string stale = ready(false);
      if (!stale.empty()) std::cerr << "stale: " << stale << "\n";
      Lock l(lock, false);
      git_repository* r = git::openBare(dir, url, depth);
      int code = 0;
      if (cmd == "get") {
        std::string body;
        if (git::readFile(r, arg, body)) std::cout.write(body.data(), std::streamsize(body.size())), code = stale.empty() ? 0 : 10;
        else code = 3;
      } else {
        for (const auto& n : git::listDir(r, arg)) std::cout << n << "\n";
      }
      git_repository_free(r);
      return code;
    }
    if (cmd == "put") {
      std::vector<std::pair<std::string, std::optional<std::string>>> files;
      for (std::string line; std::getline(std::cin, line);) {
        const auto tab = line.find('\t');
        if (tab == std::string::npos || line.empty()) continue;
        const std::string path = line.substr(0, tab), from = line.substr(tab + 1);
        if (from == "-") { files.emplace_back(path, std::nullopt); continue; }
        std::ifstream f(from, std::ios::binary);
        if (!f) throw std::runtime_error("no file " + from);
        std::ostringstream b;
        b << f.rdbuf();
        files.emplace_back(path, b.str());
      }
      if (files.empty()) { std::cout << "unchanged\n"; return 0; }
      if (!fs::exists(dir)) ready(true);
      Lock l(lock, true);
      git_repository* r = git::openBare(dir, url, depth);
      const std::string id = git::writeFiles(r, files, message.empty() ? "bridge" : message, depth);
      git_repository_free(r);
      std::cout << (id.empty() ? "unchanged" : id) << "\n";
      return 0;
    }
    std::cerr << "eod_git: unknown command " << cmd << "\n";
    return 2;
  } catch (const std::exception& e) {
    std::cerr << "eod_git: " << e.what() << "\n";
    return 1;
  }
}
