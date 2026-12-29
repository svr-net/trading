// The private store (svr-net/eod) through libgit2: the clone at data/eoddata brought up to date (sync) and what a
// run wrote committed and pushed (push), never one file at a time through GitHub's API and never with the git
// command line. Authentication: EOD_TOKEN as the HTTPS password (x-access-token).
//
//   sync  open the clone (or make it: depth 1), fetch main's newest commit, the working copy reset to it (the files
//         the run will read and add to)
//   push  every change in the working copy (new, changed and deleted files) on main, pushed (never forced), in
//         commits of at most 250 files each pushed on its own (libgit2 sends every changed file whole: a day's
//         4,000 US files in one upload broke off, 16 Nov); when another market's job pushed first, the run's changes are made again on top of the newer
//         commit (a file both changed keeps this run's version, as `git pull --rebase -X ours` did), at most 5 tries
#pragma once

#include <fcntl.h>
#include <git2.h>
#include <pthread.h>
#include <sys/file.h>
#include <unistd.h>

#include <algorithm>
#include <iostream>
#include <ctime>
#include <fstream>
#include <mutex>
#include <optional>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

#include "eod/common.hpp"

namespace eod::git {

struct Lib {
  Lib() { git_libgit2_init(); }
  ~Lib() { git_libgit2_shutdown(); }
};
inline void init() { static Lib lib; }

inline void check(int rc, const char* what) {
  if (rc < 0) {
    const git_error* e = git_error_last();
    throw std::runtime_error(std::string(what) + ": " + (e && e->message ? e->message : "libgit2 error " + std::to_string(rc)));
  }
}

struct Push {
  std::string refused;
};

inline int credentials(git_credential** out, const char*, const char*, unsigned int, void*) {
  const char* t = std::getenv("EOD_TOKEN");
  if (!t || !*t) return GIT_PASSTHROUGH;
  return git_credential_userpass_plaintext_new(out, "x-access-token", t);
}

inline int pushUpdate(const char* ref, const char* status, void* payload) {
  if (status) static_cast<Push*>(payload)->refused = std::string(ref) + ": " + status;
  return 0;
}

inline git_fetch_options fetchOptions(int depth) {
  git_fetch_options o;
  git_fetch_options_init(&o, GIT_FETCH_OPTIONS_VERSION);
  o.callbacks.credentials = credentials;
  o.depth = depth;
  return o;
}

// Main's newest commit only (depth 1) over HTTPS; a local remote (the checks' stand-in) whole: libgit2 fetches no
// shallow history from one ("shallow fetch is not supported by the local transport", 1.9).
inline int depthFor(const std::string& url, int depth) { return url.rfind("file:", 0) == 0 || url.rfind("/", 0) == 0 ? 0 : depth; }

// The newest commit of origin's main (after a fetch).
inline git_oid originMain(git_repository* r) {
  git_oid id;
  check(git_reference_name_to_id(&id, r, "refs/remotes/origin/main"), "origin/main");
  return id;
}

// The working copy, index and main reset to a commit (a hard reset: the files the run reads).
inline void resetTo(git_repository* r, const git_oid& id) {
  git_object* obj = nullptr;
  check(git_object_lookup(&obj, r, &id, GIT_OBJECT_COMMIT), "lookup");
  git_checkout_options co;
  git_checkout_options_init(&co, GIT_CHECKOUT_OPTIONS_VERSION);
  co.checkout_strategy = GIT_CHECKOUT_FORCE | GIT_CHECKOUT_REMOVE_UNTRACKED;
  git_reference* ref = nullptr;
  check(git_reference_create(&ref, r, "refs/heads/main", &id, 1, "ofm-eod: main"), "main");
  git_reference_free(ref);
  check(git_repository_set_head(r, "refs/heads/main"), "head");
  check(git_reset(r, obj, GIT_RESET_HARD, &co), "reset");
  git_object_free(obj);
}

inline void fetchMain(git_repository* r, int depth) {
  git_remote* remote = nullptr;
  check(git_remote_lookup(&remote, r, "origin"), "origin");
  git_fetch_options fo = fetchOptions(depth);
  char spec[] = "+refs/heads/main:refs/remotes/origin/main";
  char* specs[] = {spec};
  git_strarray refspecs{specs, 1};
  const int rc = git_remote_fetch(remote, &refspecs, &fo, "ofm-eod fetch");
  git_remote_free(remote);
  check(rc, "fetch svr-net/eod");
}

// The clone at dir up to date with main's newest commit (made when missing). Returns the commit's short id and date.
inline std::string sync(const std::string& dir, const std::string& url, int depth = 1) {
  init();
  depth = depthFor(url, depth);
  git_repository* r = nullptr;
  if (git_repository_open(&r, dir.c_str()) < 0) {
    git_clone_options co;
    git_clone_options_init(&co, GIT_CLONE_OPTIONS_VERSION);
    co.fetch_opts = fetchOptions(depth);
    co.checkout_branch = "main";
    check(git_clone(&r, url.c_str(), dir.c_str(), &co), "clone svr-net/eod");
  } else {
    fetchMain(r, depth);
    resetTo(r, originMain(r));
  }
  git_oid head;
  check(git_reference_name_to_id(&head, r, "HEAD"), "HEAD");
  git_commit* c = nullptr;
  check(git_commit_lookup(&c, r, &head), "commit");
  char sha[8];
  git_oid_tostr(sha, sizeof sha, &head);
  const std::string when = ymd(std::time_t(git_commit_time(c)));
  git_commit_free(c);
  git_repository_free(r);
  return std::string(sha) + " of " + when;
}

// Every change of the working copy in one commit on top of `parent` (or the index's tree when none changed).
inline bool commitWorkingCopy(git_repository* r, const std::string& message, git_oid& out, git_oid& parentId) {
  git_index* idx = nullptr;
  check(git_repository_index(&idx, r), "index");
  char star[] = "*";
  char* pats[] = {star};
  git_strarray all{pats, 1};
  check(git_index_add_all(idx, &all, GIT_INDEX_ADD_DEFAULT, nullptr, nullptr), "add");
  check(git_index_update_all(idx, &all, nullptr, nullptr), "update");
  check(git_index_write(idx), "index write");
  git_oid tree;
  check(git_index_write_tree(&tree, idx), "tree");
  git_index_free(idx);
  check(git_reference_name_to_id(&parentId, r, "HEAD"), "HEAD");
  git_commit* parent = nullptr;
  check(git_commit_lookup(&parent, r, &parentId), "parent");
  if (git_oid_equal(git_commit_tree_id(parent), &tree)) {
    git_commit_free(parent);
    return false;  // nothing new
  }
  git_tree* t = nullptr;
  check(git_tree_lookup(&t, r, &tree), "tree");
  git_signature* sig = nullptr;
  check(git_signature_now(&sig, "github-actions[bot]", "41898282+github-actions[bot]@users.noreply.github.com"), "signature");
  const git_commit* parents[] = {parent};
  check(git_commit_create(&out, r, "HEAD", sig, sig, nullptr, message.c_str(), t, 1, parents), "commit");
  git_signature_free(sig);
  git_tree_free(t);
  git_commit_free(parent);
  return true;
}

// The run's changes (ours: its commit against its parent) made again on top of `base`: a new commit.
inline git_oid replay(git_repository* r, const git_oid& ours, const git_oid& base, const std::string& message) {
  git_commit *mine = nullptr, *mineParent = nullptr, *baseCommit = nullptr;
  check(git_commit_lookup(&mine, r, &ours), "ours");
  check(git_commit_parent(&mineParent, mine, 0), "parent");
  check(git_commit_lookup(&baseCommit, r, &base), "base");
  git_tree *a = nullptr, *b = nullptr, *baseTree = nullptr;
  check(git_commit_tree(&a, mineParent), "tree");
  check(git_commit_tree(&b, mine), "tree");
  check(git_commit_tree(&baseTree, baseCommit), "tree");
  git_diff* diff = nullptr;
  check(git_diff_tree_to_tree(&diff, r, a, b, nullptr), "diff");
  // through an index of base's tree, the removals first: a file one side made a folder (or a folder a file) goes too
  git_index* idx = nullptr;
  check(git_index_new(&idx), "index");
  check(git_index_read_tree(idx, baseTree), "base's tree");
  const std::size_t n = git_diff_num_deltas(diff);
  for (std::size_t k = 0; k < n; ++k)
    if (const git_diff_delta* dd = git_diff_get_delta(diff, k); dd->status == GIT_DELTA_DELETED) git_index_remove(idx, dd->old_file.path, 0);  // gone there already: fine
  for (std::size_t k = 0; k < n; ++k) {
    const git_diff_delta* dd = git_diff_get_delta(diff, k);
    if (dd->status == GIT_DELTA_DELETED) continue;
    git_index_entry e{};
    e.path = dd->new_file.path, e.id = dd->new_file.id, e.mode = dd->new_file.mode;
    check(git_index_add(idx, &e), "add on top");
  }
  git_oid treeId;
  check(git_index_write_tree_to(&treeId, idx, r), "tree on top");
  git_index_free(idx);
  git_tree* t = nullptr;
  check(git_tree_lookup(&t, r, &treeId), "tree");
  git_signature* sig = nullptr;
  check(git_signature_now(&sig, "github-actions[bot]", "41898282+github-actions[bot]@users.noreply.github.com"), "signature");
  const git_commit* parents[] = {baseCommit};
  git_oid out;
  check(git_commit_create(&out, r, nullptr, sig, sig, nullptr, message.empty() ? git_commit_message(mine) : message.c_str(), t, 1, parents), "commit");
  git_signature_free(sig);
  git_tree_free(t), git_tree_free(a), git_tree_free(b), git_tree_free(baseTree);
  git_diff_free(diff);
  git_commit_free(mine), git_commit_free(mineParent), git_commit_free(baseCommit);
  return out;
}

// Pushes the commit `id` to origin's main (through a temporary branch; never forced). "" or the refusal.
inline std::string pushCommit(git_repository* r, const git_oid& id) {
  git_reference* tmp = nullptr;
  check(git_reference_create(&tmp, r, "refs/heads/ofm-push", &id, 1, "ofm-eod: push"), "push ref");
  git_reference_free(tmp);
  git_remote* remote = nullptr;
  check(git_remote_lookup(&remote, r, "origin"), "origin");
  git_push_options po;
  git_push_options_init(&po, GIT_PUSH_OPTIONS_VERSION);
  po.callbacks.credentials = credentials;
  Push result;
  po.callbacks.push_update_reference = pushUpdate;
  po.callbacks.payload = &result;
  char spec[] = "refs/heads/ofm-push:refs/heads/main";
  char* specs[] = {spec};
  git_strarray refspecs{specs, 1};
  const int rc = git_remote_push(remote, &refspecs, &po);
  git_remote_free(remote);
  if (rc < 0) {
    const git_error* e = git_error_last();
    return e && e->message ? e->message : "push failed";
  }
  return result.refused;
}

// The working copy's changed paths (new, changed and deleted files), sorted.
inline std::vector<std::string> changedPaths(git_repository* r) {
  git_status_options so;
  git_status_options_init(&so, GIT_STATUS_OPTIONS_VERSION);
  so.show = GIT_STATUS_SHOW_INDEX_AND_WORKDIR;
  so.flags = GIT_STATUS_OPT_INCLUDE_UNTRACKED | GIT_STATUS_OPT_RECURSE_UNTRACKED_DIRS | GIT_STATUS_OPT_RENAMES_HEAD_TO_INDEX;
  git_status_list* list = nullptr;
  check(git_status_list_new(&list, r, &so), "status");
  std::vector<std::string> out;
  for (std::size_t k = 0; k < git_status_list_entrycount(list); ++k) {
    const git_status_entry* e = git_status_byindex(list, k);
    const git_diff_delta* d = e->index_to_workdir ? e->index_to_workdir : e->head_to_index;
    if (!d) continue;
    out.push_back(d->new_file.path ? d->new_file.path : d->old_file.path);
    if (d->old_file.path && d->new_file.path && std::string(d->old_file.path) != d->new_file.path) out.push_back(d->old_file.path);
  }
  git_status_list_free(list);
  std::sort(out.begin(), out.end());
  out.erase(std::unique(out.begin(), out.end()), out.end());
  return out;
}

// Commits and pushes the working copy's changes. libgit2 sends no thin packs (every changed file whole), so a large
// change goes as a chain of commits of at most `chunk` files, each pushed on its own: every upload stays small. When
// another job pushed first, the commits not yet pushed are made again on top of its commit (a file both changed
// keeps this run's version), at most 5 times. Returns what happened, in words.
inline std::string push(const std::string& dir, const std::string& message, int depth = 1, std::size_t chunk = 250, std::uintmax_t bytes = 40u << 20) {
  init();
  git_repository* r = nullptr;
  check(git_repository_open(&r, dir.c_str()), "open the store");
  {
    git_remote* origin = nullptr;
    if (git_remote_lookup(&origin, r, "origin") == 0) depth = depthFor(git_remote_url(origin), depth), git_remote_free(origin);
  }
  const std::vector<std::string> paths = changedPaths(r);
  if (paths.empty()) {
    git_repository_free(r);
    return "nothing new";
  }
  // The chain of commits, each adding the next `chunk` paths to the last.
  std::vector<git_oid> chain;
  git_index* idx = nullptr;
  check(git_repository_index(&idx, r), "index");
  git_signature* sig = nullptr;
  check(git_signature_now(&sig, "github-actions[bot]", "41898282+github-actions[bot]@users.noreply.github.com"), "signature");
  // The parts: at most `chunk` files and `bytes` bytes each (a file larger than that alone), so that no upload is
  // large (a market's share bars, markets/<MARKET>/, first pushed: hundreds of MB).
  std::vector<std::size_t> cut{0};
  std::uintmax_t size = 0;
  for (std::size_t k = 0; k < paths.size(); ++k) {
    std::error_code ec;
    const std::uintmax_t b = fs::is_regular_file(fs::path(dir) / paths[k], ec) ? fs::file_size(fs::path(dir) / paths[k], ec) : 0;
    if (k > cut.back() && (k - cut.back() >= chunk || size + b > bytes)) cut.push_back(k), size = 0;
    size += b;
  }
  cut.push_back(paths.size());
  const std::size_t parts = cut.size() - 1;
  for (std::size_t c = 0; c < parts; ++c) {
    for (std::size_t k = cut[c]; k < cut[c + 1]; ++k) {
      const fs::path f = fs::path(dir) / paths[k];
      // a path that is a folder now (a file split into a month a file) goes as the file it was; its files are paths of their own
      if (fs::exists(f) && !fs::is_directory(f)) check(git_index_add_bypath(idx, paths[k].c_str()), "add");
      else git_index_remove_bypath(idx, paths[k].c_str());
    }
    check(git_index_write(idx), "index write");
    git_oid tree, parentId, id;
    check(git_index_write_tree(&tree, idx), "tree");
    check(git_reference_name_to_id(&parentId, r, "HEAD"), "HEAD");
    git_commit* parent = nullptr;
    check(git_commit_lookup(&parent, r, &parentId), "parent");
    git_tree* t = nullptr;
    check(git_tree_lookup(&t, r, &tree), "tree");
    const std::string msg = parts > 1 ? message + " (" + std::to_string(c + 1) + "/" + std::to_string(parts) + ")" : message;
    const git_commit* ps[] = {parent};
    check(git_commit_create(&id, r, "HEAD", sig, sig, nullptr, msg.c_str(), t, 1, ps), "commit");
    git_tree_free(t), git_commit_free(parent);
    chain.push_back(id);
  }
  git_signature_free(sig);
  git_index_free(idx);
  std::size_t done = 0, again = 0;
  std::string last;
  git_repository* w = r;  // the repository pushed from (a fresh clone if the store's own cannot fetch)
  const std::string side = (fs::path(dir).lexically_normal().string() + ".push");
  while (done < chain.size()) {
    last = pushCommit(w, chain[done]);
    if (last.empty()) {
      ++done;
      continue;
    }
    if (++again > 5) {
      if (w != r) git_repository_free(w);
      git_repository_free(r);
      throw std::runtime_error("push to svr-net/eod refused 5 times (" + last + "; " + std::to_string(done) + " of " + std::to_string(chain.size()) + " parts pushed)");
    }
    std::this_thread::sleep_for(std::chrono::seconds(2 * again));
    // Someone pushed first (or the upload broke off): the rest again on top of origin's main. A shallow clone holding
    // commits of its own can fail to fetch ("incomplete pack header", 17 Nov): then a fresh shallow clone beside it,
    // borrowing this run's objects from the store's (an alternate), does the fetching and the pushing.
    try {
      if (w == r && std::getenv("OFM_TEST_PUSH_FETCH_FAIL")) throw std::runtime_error("fetch svr-net/eod: a test failure");  // tests only
      fetchMain(w, depth);
    } catch (const std::exception& e) {
      if (w != r) throw;
      std::cerr << "ofm_eod: push: " << e.what() << "; pushing from a fresh clone\n";
      git_remote* remote = nullptr;
      check(git_remote_lookup(&remote, r, "origin"), "origin");
      const std::string url = git_remote_url(remote);
      git_remote_free(remote);
      fs::remove_all(side);
      git_clone_options co;
      git_clone_options_init(&co, GIT_CLONE_OPTIONS_VERSION);
      co.fetch_opts = fetchOptions(depth);
      co.checkout_opts.checkout_strategy = GIT_CHECKOUT_NONE;  // no working copy needed: only trees and commits
      co.checkout_branch = "main";
      check(git_clone(&w, url.c_str(), side.c_str(), &co), "clone svr-net/eod (for the push)");
      git_odb* odb = nullptr;
      check(git_repository_odb(&odb, w), "odb");
      check(git_odb_add_disk_alternate(odb, (fs::path(git_repository_path(r)) / "objects").string().c_str()), "alternate");
      git_odb_free(odb);
    }
    git_oid base = originMain(w);
    for (std::size_t k = done; k < chain.size(); ++k) {
      const git_oid next = replay(w, chain[k], base, "");
      chain[k] = next, base = next;
    }
  }
  const bool viaSide = w != r;
  if (!viaSide) {
    resetTo(r, chain.back());  // the working copy at the pushed tip (this run's files and everyone else's)
    git_reference* tmp = nullptr;
    if (git_reference_lookup(&tmp, r, "refs/heads/ofm-push") == 0) git_reference_delete(tmp), git_reference_free(tmp);
  } else {
    git_repository_free(w);  // pushed from the side clone: the store's own clone keeps this run's files; the next sync
    fs::remove_all(side);    // (or a fresh clone) brings it to the pushed tip
  }
  git_repository_free(r);
  return std::string("pushed") + (chain.size() > 1 ? " in " + std::to_string(chain.size()) + " parts of at most " + std::to_string(chunk) + " files or " + std::to_string(bytes >> 20) + " MB" : "") +
         (again ? " (made again on top of newer commits " + std::to_string(again) + " time" + (again > 1 ? "s" : "") + ")" : "") +
         (viaSide ? " through a fresh clone" : "");
}


// --- a bare clone (no working copy) for the bridge (apps/eod_git): the store read from origin/main's tree, written as
// one commit on top of it. No file goes through GitHub's API: a read is local (after a fetch), a write is one push.

// The bare clone at dir (made when missing: main's newest commit only).
inline git_repository* openBare(const std::string& dir, const std::string& url, int depth = 1) {
  init();
  git_repository* r = nullptr;
  if (git_repository_open_bare(&r, dir.c_str()) == 0) return r;
  git_clone_options co;
  git_clone_options_init(&co, GIT_CLONE_OPTIONS_VERSION);
  co.bare = 1;
  co.fetch_opts = fetchOptions(depth);
  co.checkout_branch = "main";
  check(git_clone(&r, url.c_str(), dir.c_str(), &co), "clone svr-net/eod");
  // a bare clone's main is refs/heads/main: origin/main follows it from here on
  git_oid head;
  check(git_reference_name_to_id(&head, r, "refs/heads/main"), "main");
  git_reference* ref = nullptr;
  check(git_reference_create(&ref, r, "refs/remotes/origin/main", &head, 1, "ofm-eod: clone"), "origin/main");
  git_reference_free(ref);
  git_remote* remote = nullptr;
  if (git_remote_lookup(&remote, r, "origin") == 0) git_remote_free(remote);
  return r;
}

// The file at `path` in origin/main's tree: its bytes, or false when it is not there.
inline bool readFile(git_repository* r, const std::string& path, std::string& out) {
  git_commit* c = nullptr;
  const git_oid id = originMain(r);
  check(git_commit_lookup(&c, r, &id), "origin/main");
  git_tree* t = nullptr;
  check(git_commit_tree(&t, c), "tree");
  git_tree_entry* e = nullptr;
  bool found = false;
  if (git_tree_entry_bypath(&e, t, path.c_str()) == 0) {
    if (git_tree_entry_type(e) == GIT_OBJECT_BLOB) {
      git_blob* b = nullptr;
      check(git_blob_lookup(&b, r, git_tree_entry_id(e)), "blob");
      out.assign(static_cast<const char*>(git_blob_rawcontent(b)), std::size_t(git_blob_rawsize(b)));
      git_blob_free(b);
      found = true;
    }
    git_tree_entry_free(e);
  }
  git_tree_free(t), git_commit_free(c);
  return found;
}

// The id of the file or folder at `path` in origin/main's tree: another one, other content (empty: not there).
inline std::string idOf(git_repository* r, const std::string& path) {
  git_commit* c = nullptr;
  const git_oid head = originMain(r);
  check(git_commit_lookup(&c, r, &head), "origin/main");
  git_tree* t = nullptr;
  check(git_commit_tree(&t, c), "tree");
  git_tree_entry* e = nullptr;
  char id[GIT_OID_HEXSZ + 1] = "";
  if (git_tree_entry_bypath(&e, t, path.c_str()) == 0) git_oid_tostr(id, sizeof id, git_tree_entry_id(e)), git_tree_entry_free(e);
  git_tree_free(t), git_commit_free(c);
  return id;
}

// The names in the folder `dir` of origin/main's tree (none when it is not there), sorted.
inline std::vector<std::string> listDir(git_repository* r, const std::string& dir) {
  git_commit* c = nullptr;
  const git_oid id = originMain(r);
  check(git_commit_lookup(&c, r, &id), "origin/main");
  git_tree* root = nullptr;
  check(git_commit_tree(&root, c), "tree");
  std::vector<std::string> out;
  git_tree_entry* e = nullptr;
  git_tree* t = nullptr;
  if (dir.empty() || dir == ".") {
    check(git_tree_dup(&t, root), "tree");
  } else if (git_tree_entry_bypath(&e, root, dir.c_str()) == 0) {
    if (git_tree_entry_type(e) == GIT_OBJECT_TREE) check(git_tree_lookup(&t, r, git_tree_entry_id(e)), "folder");
    git_tree_entry_free(e);
  }
  if (t) {
    for (std::size_t k = 0; k < git_tree_entrycount(t); ++k) out.push_back(git_tree_entry_name(git_tree_entry_byindex(t, k)));
    git_tree_free(t);
  }
  git_tree_free(root), git_commit_free(c);
  std::sort(out.begin(), out.end());
  return out;
}

// The files written in one commit on top of origin/main (a value: the file's bytes; none: the file removed) and
// pushed, never forced; when another push came first, fetched and written again on top of it, at most 5 times.
// Returns the commit's short id ("" when nothing changed).
inline std::string writeFiles(git_repository* r, const std::vector<std::pair<std::string, std::optional<std::string>>>& files, const std::string& message,
                              int depth = 1) {
  std::vector<git_oid> blobs(files.size());
  for (std::size_t k = 0; k < files.size(); ++k)
    if (files[k].second) check(git_blob_create_from_buffer(&blobs[k], r, files[k].second->data(), files[k].second->size()), "blob");
  std::string last;
  for (int attempt = 0; attempt < 6; ++attempt) {
    if (attempt) {
      std::this_thread::sleep_for(std::chrono::seconds(attempt));
      fetchMain(r, depth);
    }
    const git_oid base = originMain(r);
    git_commit* parent = nullptr;
    check(git_commit_lookup(&parent, r, &base), "origin/main");
    git_tree* baseTree = nullptr;
    check(git_commit_tree(&baseTree, parent), "tree");
    std::vector<git_tree_update> ups;
    for (std::size_t k = 0; k < files.size(); ++k) {
      git_tree_update u{};
      u.path = files[k].first.c_str();
      if (files[k].second) {
        u.action = GIT_TREE_UPDATE_UPSERT, u.id = blobs[k], u.filemode = GIT_FILEMODE_BLOB;
      } else {
        git_tree_entry* e = nullptr;
        if (git_tree_entry_bypath(&e, baseTree, u.path) != 0) continue;  // already gone
        git_tree_entry_free(e);
        u.action = GIT_TREE_UPDATE_REMOVE;
      }
      ups.push_back(u);
    }
    git_oid treeId;
    check(git_tree_create_updated(&treeId, r, baseTree, ups.size(), ups.data()), "tree");
    if (git_oid_equal(&treeId, git_tree_id(baseTree))) {
      git_tree_free(baseTree), git_commit_free(parent);
      return "";  // the store has these files already
    }
    git_tree* t = nullptr;
    check(git_tree_lookup(&t, r, &treeId), "tree");
    git_signature* sig = nullptr;
    check(git_signature_now(&sig, "github-actions[bot]", "41898282+github-actions[bot]@users.noreply.github.com"), "signature");
    const git_commit* ps[] = {parent};
    git_oid id;
    check(git_commit_create(&id, r, nullptr, sig, sig, nullptr, message.c_str(), t, 1, ps), "commit");
    git_signature_free(sig), git_tree_free(t), git_tree_free(baseTree), git_commit_free(parent);
    last = pushCommit(r, id);
    if (last.empty()) {
      git_reference* ref = nullptr;
      check(git_reference_create(&ref, r, "refs/remotes/origin/main", &id, 1, "ofm-eod: pushed"), "origin/main");
      git_reference_free(ref);
      char sha[8];
      git_oid_tostr(sha, sizeof sha, &id);
      return sha;
    }
  }
  throw std::runtime_error("push to svr-net/eod refused 6 times: " + last);
}


// --- the store's bare clone as one object (apps/eod_git, the C++ bridge's store): reads fetched first when the clone is
// older than `fresh` seconds (GitHub not answering: the clone's copy, said stale), writes one commit; processes and
// threads share the clone under a lock file beside it (shared while reading, exclusive while fetching or writing).
class Bare {
 public:
  struct Got {
    std::optional<std::string> body;  // none: not in the store
    std::string stale;                // why the clone's copy was used ("": fresh)
  };

  Bare(std::string dir, std::string url, long long fresh = 30) : dir_(std::move(dir)), url_(std::move(url)), fresh_(fresh), depth_(depthFor(url_, 1)) {
    std::error_code ec;
    const fs::path parent = fs::path(dir_).parent_path();
    if (!parent.empty()) fs::create_directories(parent, ec);  // the clone's folder (its lock and stamp beside it)
    init();
    // the system's certificates wherever this runs (a static build carries no path of its own)
    for (const char* ca : {"/etc/ssl/certs/ca-certificates.crt", "/etc/ssl/cert.pem", "/etc/pki/tls/certs/ca-bundle.crt"})
      if (fs::exists(ca)) { git_libgit2_opts(GIT_OPT_SET_SSL_CERT_LOCATIONS, ca, nullptr); break; }
  }

  // made (or brought up to date) now: "" or why the fetch failed (the clone there: its copy goes on being read)
  std::string fetch(bool force = true) {
    if (!force && fs::exists(dir_) && age() < fresh_) return "";
    Lock l(lockPath(), true);
    if (!force && fs::exists(dir_) && age() < fresh_) return "";  // another process fetched meanwhile
    const bool had = fs::exists(dir_);
    git_repository* r = openBare(dir_, url_, depth_);
    try {
      if (had) fetchMain(r, depth_);
    } catch (const std::exception& e) {
      git_repository_free(r);
      if (!had) throw;
      return e.what();
    }
    git_repository_free(r);
    std::ofstream(dir_ + ".fetched") << std::time(nullptr) << "\n";
    return "";
  }

  Got get(const std::string& path) {
    Got g;
    g.stale = fetch(false);
    Lock l(lockPath(), false);
    git_repository* r = openBare(dir_, url_, depth_);
    std::string body;
    if (readFile(r, path, body)) g.body = std::move(body);
    git_repository_free(r);
    return g;
  }

  std::vector<std::string> list(const std::string& folder) {
    fetch(false);
    Lock l(lockPath(), false);
    git_repository* r = openBare(dir_, url_, depth_);
    auto out = listDir(r, folder);
    git_repository_free(r);
    return out;
  }

  std::string id(const std::string& path) {
    fetch(false);
    Lock l(lockPath(), false);
    git_repository* r = openBare(dir_, url_, depth_);
    auto out = idOf(r, path);
    git_repository_free(r);
    return out;
  }

  // the files in one commit (none: removed): its short id, "" when nothing changed
  std::string put(const std::vector<std::pair<std::string, std::optional<std::string>>>& files, const std::string& message) {
    if (files.empty()) return "";
    if (!fs::exists(dir_)) fetch(true);
    Lock l(lockPath(), true);
    git_repository* r = openBare(dir_, url_, depth_);
    try {
      const std::string id = writeFiles(r, files, message.empty() ? "bridge" : message, depth_);
      git_repository_free(r);
      return id;
    } catch (...) {
      git_repository_free(r);
      throw;
    }
  }

 private:
  // The process's one use of the store at a time, and none while it forks: a child starts with no lock of libgit2's, nor
  // the store's, held by a thread it does not have (29 Dec: a check's process waited 10 minutes on one, all others on it).
  static std::mutex& use() {
    static std::mutex m;
    static const int forks = ::pthread_atfork([] { use().lock(); }, [] { use().unlock(); }, [] { use().unlock(); });
    (void)forks;
    return m;
  }
  // flock: released when the holder ends, whatever happens; one per call
  struct Lock {
    std::lock_guard<std::mutex> own{use()};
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
  std::string lockPath() const { return dir_ + ".lock"; }
  long long age() const {
    std::error_code ec;
    const auto t = fs::last_write_time(dir_ + ".fetched", ec);
    if (ec) return 1LL << 40;
    return std::chrono::duration_cast<std::chrono::seconds>(fs::file_time_type::clock::now() - t).count();
  }
  std::string dir_, url_;
  long long fresh_;
  int depth_;
};

}  // namespace eod::git
