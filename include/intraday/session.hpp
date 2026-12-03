// The live PSAR book's session (apps/ofm_bridge): the book (include/intraday/live.hpp) run against a venue through one
// market's session. The venue is IBKR (bridge/psar_venue.hpp: IBKR's C++ client) or a simulation (tests/psar/session_check.cpp:
// a whole day replayed, its clock simulated): the same loop either way.
//   the shares qualified at once; the 5-minute bars streamed for the positions and the shares nearest a SAR turn up
//   (at most `most`, moved as they change);
//   at each bar's end (3 seconds after): every streamed share's new bars through the kernels at once (the back end's
//   threads), then the orders (stops moved in place, buys as brackets);
//   the orders' statuses as the venue sends them, within the loop's next turn;
//   the state written at each change (the desk reads it; a restart goes on from it).
#pragma once

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <tuple>
#include <vector>

#include "intraday/live.hpp"
#include "strategy/backend.hpp"

namespace psar {

struct Venue {
  virtual ~Venue() = default;
  virtual long long now() = 0;     // seconds since 1970
  virtual void wait(int ms) = 0;   // the loop's pause
  virtual bool connected() = 0;
  virtual bool connect() = 0;      // (again): false when it cannot
  // The tickers qualified at once: whether each is known (the venue keeps their contracts).
  virtual std::vector<bool> qualify(const std::vector<std::string>& tickers) = 0;
  // The ticker's 5-minute bars streamed: `sink` gets each (its start, the bar), the forming one too, on any thread.
  virtual int stream(const std::string& ticker, std::function<void(long long, const Bar&)> sink) = 0;
  virtual void unstream(int id) = 0;
  virtual std::string streamError(int id) = 0;
  // Each order's status (id, status, filled), on any thread.
  virtual void onOrder(std::function<void(int, const std::string&, double)> sink) = 0;
  virtual std::map<std::string, double> held() = 0;  // ticker -> shares held
  virtual std::set<int> working() = 0;               // the open orders' ids
  virtual Orders& orders() = 0;
  virtual void say(const std::string& line) = 0;
};

struct SessionOptions {
  long long open = 0, until = 0;  // the session's open, and when the loop ends (seconds since 1970)
  std::size_t most = 45;          // the streams at most (IBKR's open historical requests)
  std::string statePath;
};

inline void writeState(const std::string& path, const json& j) {
  if (path.empty()) return;
  const std::string tmp = path + ".tmp";
  {
    std::ofstream f(tmp);
    f << j.dump(1);
  }
  std::filesystem::rename(tmp, path);
}

// The session: until `until` (or `stop` turns true). 0: ended in time; 1: no connection.
inline int runSession(Venue& v, Book& book, const SessionOptions& opt, const strat::Backend& be, const bool* stop = nullptr) {
  const std::size_t n = book.live.size();
  if (!n) { v.say("the plan follows no share"); return 0; }
  struct Stream {
    int id = 0;
    std::mutex m;
    std::map<long long, Bar> bars;
  };
  std::vector<std::shared_ptr<Stream>> streams(n);  // shared: a sink still running keeps its stream alive
  std::vector<char> known(n, 0);
  std::mutex evM;
  std::vector<std::tuple<int, std::string, double>> events;
  const auto save = [&] { writeState(opt.statePath, book.stateFile()); };
  const auto stream = [&](std::size_t i) {
    if (!known[i] || streams[i]) return;
    auto s = std::make_shared<Stream>();
    s->id = v.stream(book.plan.shares[i].ticker, [s](long long t, const Bar& b) {
      std::lock_guard<std::mutex> l(s->m);
      s->bars[t] = b;
    });
    streams[i] = s;
  };
  const auto unstream = [&](std::size_t i) {
    if (!streams[i]) return;
    v.unstream(streams[i]->id);
    streams[i].reset();
  };
  bool qualified = false;
  const auto connect = [&] {
    while (!v.connect()) {
      if (v.now() >= opt.until || (stop && *stop)) return false;
      v.wait(30000);
    }
    v.onOrder([&](int id, const std::string& st, double filled) {
      std::lock_guard<std::mutex> l(evM);
      events.emplace_back(id, st, filled);
    });
    if (!qualified) {
      std::vector<std::string> ts;
      for (const auto& s : book.plan.shares) ts.push_back(s.ticker);
      const auto ok = v.qualify(ts);
      std::size_t k = 0;
      for (std::size_t i = 0; i < n; ++i) known[i] = ok[i], k += ok[i];
      qualified = true;
      v.say(std::to_string(k) + " of " + std::to_string(n) + " shares qualified at once");
    }
    for (auto& s : streams) s.reset();  // the streams asked again: each gives the day's bars from its start
    for (std::size_t i : book.watch(opt.most)) stream(i);
    return true;
  };
  if (!connect()) return 1;

  // what the venue holds against the book kept: a position no longer held was sold by its stop while this was not
  // running; a working buy no longer open and not held did not fill; a held position's stop no longer open: placed again
  {
    const auto held = v.held();
    const auto open = v.working();
    for (std::size_t i = 0; i < n; ++i) {
      auto& L = book.live[i];
      if (!L.pos) continue;
      const std::string& t = book.plan.shares[i].ticker;
      const bool has = held.count(t) > 0;
      if (L.pos->held && !has) L.pos.reset(), L.sold = true, v.say(t + ": sold by its stop (while not running)");
      else if (!L.pos->held && has) L.pos->held = true, L.pos->qty = held.at(t);
      else if (!L.pos->held && !open.count(L.pos->buyId)) L.pos.reset();
      if (L.pos && L.pos->held && L.pos->stopId && !open.count(L.pos->stopId)) L.pos->stopId = 0, L.pos->placedStop = kNaN;
    }
  }
  save();
  v.say("following " + std::to_string(book.watch(opt.most).size()) + " of " + std::to_string(n) + " shares; " + std::to_string(book.holding()) + " held");

  long long lastSlot = 0;
  while (!(stop && *stop) && v.now() < opt.until) {
    v.wait(250);
    if (!v.connected()) {
      v.say("the connection dropped; connecting again");
      if (!connect()) break;
    }
    bool dirty = false;
    std::vector<std::tuple<int, std::string, double>> ev;
    {
      std::lock_guard<std::mutex> l(evM);
      ev.swap(events);
    }
    for (const auto& [id, st, filled] : ev) {
      const std::string line = book.event(v.orders(), id, st, filled);
      if (!line.empty()) v.say(line), dirty = true;
    }
    const long long now = v.now(), slot = now / 300;
    if (slot != lastSlot && now % 300 >= 3) {
      lastSlot = slot;
      const long long latest = slot * 300 - 300;  // the latest finished bar's start
      const auto t0 = std::chrono::steady_clock::now();
      std::vector<std::pair<std::size_t, std::vector<Bar>>> batch;
      std::vector<char> fresh(n, 0);
      for (std::size_t i = 0; i < n; ++i) {
        if (!streams[i]) continue;
        std::vector<Bar> done;
        long long last = -1;
        {
          std::lock_guard<std::mutex> l(streams[i]->m);
          for (const auto& [t, b] : streams[i]->bars)
            if (t + 300 <= now) done.push_back(b), last = t;
        }
        fresh[i] = done.empty() ? (now >= opt.open && now < opt.open + 300) : last == latest;
        batch.emplace_back(i, std::move(done));
      }
      book.takeAll(batch, be);
      const auto lines = book.act(v.orders(), fresh);
      for (const auto& l : lines) v.say(l);
      // the streams follow the positions and the shares nearest a turn (at most 10 changed a bar)
      const auto want = book.watch(opt.most);
      const std::set<std::size_t> keep(want.begin(), want.end());
      for (std::size_t i = 0; i < n; ++i)
        if (streams[i] && !keep.count(i) && !book.live[i].pos) unstream(i);
      int added = 0;
      for (std::size_t i : want)
        if (!streams[i] && added < 10) stream(i), ++added;
      for (std::size_t i = 0; i < n; ++i)
        if (streams[i]) {
          const std::string e = v.streamError(streams[i]->id);
          if (!e.empty()) v.say(book.plan.shares[i].ticker + ": its bars refused (" + e + ")"), unstream(i), book.live[i].broken = true;
        }
      const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
      if (!lines.empty() || slot % 6 == 0)
        v.say(std::to_string(batch.size()) + " shares through the kernels and the orders in " + std::to_string(ms) + " ms; " + std::to_string(book.holding()) +
              " held");
      dirty = true;
    }
    if (dirty) save();
  }
  for (std::size_t i = 0; i < n; ++i) unstream(i);
  save();
  v.say("session over: " + std::to_string(book.holding()) + " held, their GTC stops working");
  return 0;
}

}  // namespace psar
