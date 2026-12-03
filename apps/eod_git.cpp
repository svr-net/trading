// eod_git: the store (svr-net/eod) through libgit2 for what runs outside the bridge (the gateway workflow's desk files,
// through `docker exec`): include/eod/git.hpp's Bare, the clone the bridge itself reads and writes (EOD_CLONE), never
// file by file through GitHub's API. A bare clone (no working copy), made once (main's newest commit), fetched again
// when a read finds it older than --fresh seconds; reads local; a write one commit of any number of files, pushed
// (never forced; made again on top of a newer main when another push came first). EOD_TOKEN: the HTTPS password.
//
//   eod_git --dir D [--url https://github.com/svr-net/eod.git] [--fresh 30] get PATH   the file's bytes (exit 3: none;
//                                                     10: from the clone as it was, the fetch failed: its reason on stderr)
//   eod_git --dir D ... ls DIR                                                       the folder's names, one a line
//   eod_git --dir D ... put --message M < manifest    manifest lines "PATH<TAB>FILE" (FILE "-": PATH removed);
//                                                     prints the commit's short id, or "unchanged"
//   eod_git --dir D ... fetch                                                        the clone brought up to date
#include <fstream>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include "eod/git.hpp"

int main(int argc, char** argv) {
  std::string dir, url = "https://github.com/svr-net/eod.git", message, cmd, arg;
  long long fresh = 30;
  try {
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
    eod::git::Bare store(dir, url, fresh);
    if (cmd == "fetch") {
      const std::string why = store.fetch(true);
      if (!why.empty()) throw std::runtime_error(why);
      return 0;
    }
    if (cmd == "get") {
      const auto g = store.get(arg);
      if (!g.stale.empty()) std::cerr << "stale: " << g.stale << "\n";
      if (!g.body) return 3;
      std::cout.write(g.body->data(), std::streamsize(g.body->size()));
      return g.stale.empty() ? 0 : 10;
    }
    if (cmd == "ls") {
      for (const auto& n : store.list(arg)) std::cout << n << "\n";
      return 0;
    }
    if (cmd == "put") {
      std::vector<std::pair<std::string, std::optional<std::string>>> files;
      for (std::string line; std::getline(std::cin, line);) {
        const auto tab = line.find('\t');
        if (tab == std::string::npos) continue;
        const std::string path = line.substr(0, tab), from = line.substr(tab + 1);
        if (from == "-") { files.emplace_back(path, std::nullopt); continue; }
        std::ifstream f(from, std::ios::binary);
        if (!f) throw std::runtime_error("no file " + from);
        std::ostringstream b;
        b << f.rdbuf();
        files.emplace_back(path, b.str());
      }
      const std::string id = store.put(files, message);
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
