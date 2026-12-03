// eod_git's checks (apps/eod_git: the bridge's store through libgit2), on a stand-in remote made here (a bare
// repository with a few files on main, served as file://): a clone made at the first read; reads and listings; a
// missing file (exit 3); several files written and one removed in one commit; the same files again: no commit;
// another push first: the write made again on top of it, both kept; parallel writers and readers sharing the clone:
// every write kept; the remote gone: the clone's copy read, said stale (exit 10).
//   eod_git_check EOD_GIT_BINARY            the checks
//   eod_git_check --seed DIR                only the stand-in remote at DIR/origin.git (the bridge's Java check uses it)
#include <git2.h>

#include <cstdio>
#include <cstdlib>
#include <sys/wait.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace {

int bad = 0;
void expect(bool ok, const std::string& what) {
  std::printf("%s: %s\n", what.c_str(), ok ? "OK" : "FAILED");
  bad += !ok;
}
void ck(int rc, const char* what) {
  if (rc < 0) {
    const git_error* e = git_error_last();
    throw std::runtime_error(std::string(what) + ": " + (e && e->message ? e->message : "?"));
  }
}

// A commit on the bare repository's main: these files (path, bytes) over its current tree.
void commit(const std::string& bare, const std::vector<std::pair<std::string, std::string>>& files, const std::string& msg) {
  git_repository* r = nullptr;
  ck(git_repository_open_bare(&r, bare.c_str()), "open");
  git_oid parentId;
  git_commit* parent = nullptr;
  git_tree* base = nullptr;
  const bool has = git_reference_name_to_id(&parentId, r, "refs/heads/main") == 0;
  if (has) ck(git_commit_lookup(&parent, r, &parentId), "parent"), ck(git_commit_tree(&base, parent), "tree");
  std::vector<git_tree_update> ups;
  std::vector<git_oid> ids(files.size());
  for (std::size_t k = 0; k < files.size(); ++k) {
    ck(git_blob_create_from_buffer(&ids[k], r, files[k].second.data(), files[k].second.size()), "blob");
    git_tree_update u{};
    u.action = GIT_TREE_UPDATE_UPSERT, u.id = ids[k], u.filemode = GIT_FILEMODE_BLOB, u.path = files[k].first.c_str();
    ups.push_back(u);
  }
  git_oid treeId;
  if (base) {
    ck(git_tree_create_updated(&treeId, r, base, ups.size(), ups.data()), "tree");
  } else {
    git_treebuilder* tb = nullptr;
    ck(git_treebuilder_new(&tb, r, nullptr), "builder");
    git_oid empty;
    ck(git_treebuilder_write(&empty, tb), "empty tree");
    git_treebuilder_free(tb);
    git_tree* e = nullptr;
    ck(git_tree_lookup(&e, r, &empty), "tree");
    ck(git_tree_create_updated(&treeId, r, e, ups.size(), ups.data()), "tree");
    git_tree_free(e);
  }
  git_tree* t = nullptr;
  ck(git_tree_lookup(&t, r, &treeId), "tree");
  git_signature* sig = nullptr;
  ck(git_signature_now(&sig, "check", "check@example.com"), "sig");
  git_oid id;
  const git_commit* ps[] = {parent};
  ck(git_commit_create(&id, r, "refs/heads/main", sig, sig, nullptr, msg.c_str(), t, has ? 1 : 0, ps), "commit");
  git_signature_free(sig), git_tree_free(t);
  if (base) git_tree_free(base);
  if (parent) git_commit_free(parent);
  git_repository_free(r);
}

// The files on the bare repository's main (path -> bytes), and its commits' count.
std::pair<std::map<std::string, std::string>, int> tip(const std::string& bare) {
  git_repository* r = nullptr;
  ck(git_repository_open_bare(&r, bare.c_str()), "open");
  git_oid id;
  ck(git_reference_name_to_id(&id, r, "refs/heads/main"), "main");
  git_commit* c = nullptr;
  ck(git_commit_lookup(&c, r, &id), "commit");
  git_tree* t = nullptr;
  ck(git_commit_tree(&t, c), "tree");
  std::map<std::string, std::string> files;
  struct P { git_repository* r; std::map<std::string, std::string>* f; } p{r, &files};
  ck(git_tree_walk(t, GIT_TREEWALK_PRE, [](const char* root, const git_tree_entry* e, void* pl) {
       auto* q = static_cast<P*>(pl);
       if (git_tree_entry_type(e) != GIT_OBJECT_BLOB) return 0;
       git_blob* b = nullptr;
       git_blob_lookup(&b, q->r, git_tree_entry_id(e));
       (*q->f)[std::string(root) + git_tree_entry_name(e)] = std::string(static_cast<const char*>(git_blob_rawcontent(b)), std::size_t(git_blob_rawsize(b)));
       git_blob_free(b);
       return 0;
     }, &p), "walk");
  int n = 0;
  for (git_commit* k = c; k;) {
    ++n;
    git_commit* parent = nullptr;
    if (git_commit_parentcount(k) == 0 || git_commit_parent(&parent, k, 0) != 0) parent = nullptr;
    if (k != c) git_commit_free(k);
    k = parent;
  }
  git_tree_free(t), git_commit_free(c), git_repository_free(r);
  return {files, n};
}

void seed(const std::string& dir) {
  fs::create_directories(dir);
  git_repository* r = nullptr;
  ck(git_repository_init(&r, (dir + "/origin.git").c_str(), 1), "init");
  ck(git_repository_set_head(r, "refs/heads/main"), "head");
  git_repository_free(r);
  commit(dir + "/origin.git", {{"orders/UK.json", "{\"a\":1}\n"}, {"intraday/LSE/AAA/2026-11.json", "m1\n"}}, "seed");
}

struct Out {
  int code;
  std::string out;
};
Out run(const std::string& cmd, const std::string& input = "") {
  const std::string in = fs::temp_directory_path() / ("eodgit-in-" + std::to_string(std::rand()));
  std::ofstream(in) << input;
  FILE* p = popen((cmd + " < " + in + " 2>/dev/null").c_str(), "r");
  std::string out;
  char buf[4096];
  for (std::size_t n; (n = std::fread(buf, 1, sizeof buf, p)) > 0;) out.append(buf, n);
  const int st = pclose(p);
  fs::remove(in);
  return {WEXITSTATUS(st), out};
}

}  // namespace

int main(int argc, char** argv) {
  git_libgit2_init();
  if (argc == 3 && std::string(argv[1]) == "--seed") {
    seed(argv[2]);
    return 0;
  }
  if (argc < 2) { std::cerr << "usage: eod_git_check EOD_GIT_BINARY | --seed DIR\n"; return 2; }
  const std::string bin = argv[1];
  const fs::path w = fs::temp_directory_path() / "eod-git-check";
  fs::remove_all(w);
  seed(w.string());
  const std::string origin = (w / "origin.git").string(), clone = (w / "clone").string();
  const std::string E = bin + " --dir " + clone + " --url file://" + origin;

  Out a = run(E + " get orders/UK.json");
  expect(a.code == 0 && a.out == "{\"a\":1}\n" && fs::exists(clone), "the clone made at the first read, a file read from it");
  expect(run(E + " get nope.json").code == 3, "a file not in the store: exit 3");
  expect(run(E + " ls intraday/LSE/AAA").out == "2026-11.json\n" && run(E + " ls nope").out.empty(), "a folder listed; a missing one empty");

  std::ofstream(w / "f1") << "new\n";
  std::ofstream(w / "f2") << "m2\n";
  const std::string man = "intraday/LSE/AAA/2026-12.json\t" + (w / "f1").string() + "\nintraday/LSE/BBB/2026-12.json\t" + (w / "f2").string() + "\norders/UK.json\t-\n";
  Out p = run(E + " put --message two", man);
  auto [files, commits] = tip(origin);
  expect(p.code == 0 && commits == 2 && files.count("intraday/LSE/AAA/2026-12.json") && files["intraday/LSE/BBB/2026-12.json"] == "m2\n" && !files.count("orders/UK.json") &&
             files.count("intraday/LSE/AAA/2026-11.json"),
         "two files written and one removed in one commit, the rest kept");
  Out same = run(E + " put --message again", man);
  expect(same.out == "unchanged\n" && tip(origin).second == 2, "the same files again: no commit");

  commit(origin, {{"other.txt", "someone else\n"}}, "another push");
  std::ofstream(w / "f3") << "v3\n";
  Out after = run(E + " put --message after", "orders/US.json\t" + (w / "f3").string() + "\n");
  auto [f2, n2] = tip(origin);
  expect(after.code == 0 && n2 == 4 && f2.count("other.txt") && f2["orders/US.json"] == "v3\n", "another push first: the write made again on top of it, both kept");

  std::vector<std::thread> ts;
  std::vector<int> codes(12, -1);
  for (int k = 0; k < 4; ++k) {
    std::ofstream(w / ("p" + std::to_string(k))) << "p" << k << "\n";
    ts.emplace_back([&, k] { codes[std::size_t(k)] = run(E + " put --message par" + std::to_string(k), "par/" + std::to_string(k) + "\t" + (w / ("p" + std::to_string(k))).string() + "\n").code; });
  }
  for (int k = 4; k < 12; ++k) ts.emplace_back([&, k] { codes[std::size_t(k)] = run(E + " --fresh 0 get orders/US.json").code; });
  for (auto& t : ts) t.join();
  auto [f3, n3] = tip(origin);
  bool allOk = true;
  for (int c : codes) allOk = allOk && c == 0;
  expect(allOk && n3 == 8 && f3.count("par/0") && f3.count("par/1") && f3.count("par/2") && f3.count("par/3"), "four writers and eight readers at once on one clone: every write kept");

  fs::rename(origin, w / "away.git");
  Out st = run(E + " --fresh 0 get orders/US.json");
  fs::rename(w / "away.git", origin);
  expect(st.code == 10 && st.out == "v3\n", "the remote gone: the clone's copy read, said stale (exit 10)");
  expect(run(E + " --fresh 0 get orders/US.json").code == 0, "the remote back: read fresh again");
  fs::remove_all(w);
  git_libgit2_shutdown();
  return bad ? 1 : 0;
}
