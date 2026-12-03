// A stand-in for svr-net/eod in the checks: a bare repository with files on main, served as file:// (tests/eod/
// eod_git_check, tests/bridge/store_check): made, committed to (another job's push), and read back (its files, its
// commits).
#pragma once

#include <git2.h>

#include <filesystem>
#include <map>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace eod::stand_in {

namespace fs = std::filesystem;

inline void ck(int rc, const char* what) {
  if (rc < 0) {
    const git_error* e = git_error_last();
    throw std::runtime_error(std::string(what) + ": " + (e && e->message ? e->message : "?"));
  }
}

// A commit on the bare repository's main: these files (path, bytes) over its current tree.
inline void commit(const std::string& bare, const std::vector<std::pair<std::string, std::string>>& files, const std::string& msg) {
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
inline std::pair<std::map<std::string, std::string>, int> tip(const std::string& bare) {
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

inline void seed(const std::string& dir) {
  fs::create_directories(dir);
  git_repository* r = nullptr;
  ck(git_repository_init(&r, (dir + "/origin.git").c_str(), 1), "init");
  ck(git_repository_set_head(r, "refs/heads/main"), "head");
  git_repository_free(r);
  commit(dir + "/origin.git", {{"orders/UK.json", "{\"a\":1}\n"}, {"intraday/LSE/AAA/2026-11.json", "m1\n"}}, "seed");
}

}  // namespace eod::stand_in
