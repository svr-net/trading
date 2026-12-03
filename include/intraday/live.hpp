// The live PSAR book (apps/psar_live: the bridge's program on IBKR's C++ client), on the engine's own kernels
// (include/intraday/psar.hpp): the night's plan (ofm_intraday --plan) carried over each share's 5-minute bars as they
// finish, each position's SAR and stop with them, and the buys: a share whose SAR turned up at its latest bar, worth
// its round trip, as many as free slots. Pure logic (no IBKR): the program streams the bars and places the orders
// through Orders; the checks (tests/psar/psar_check.cpp) drive it with a stand-in.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "intraday/psar.hpp"
#include "strategy/backend.hpp"

namespace psar {

using json = nlohmann::json;

// A bar as stored (or as IBKR sends it) made whole: a missing open is the last close; high and low hold the open and
// close. False: not a bar.
inline bool clean(Bar& b, double prev) {
  if (!std::isfinite(b.o) || b.o <= 0) b.o = std::isfinite(prev) ? prev : b.c;
  if (!(b.h > 0 && b.l > 0 && b.c > 0 && b.o > 0)) return false;
  b.h = std::max({b.h, b.o, b.c}), b.l = std::min({b.l, b.o, b.c});
  return true;
}

inline json stateJson(const State& s) {
  json closes = json::array(), series = json::array();
  for (std::size_t k = std::min(s.n, WIN); k-- > 0;) closes.push_back(s.close(k));  // oldest first
  for (std::size_t p = 0; p < NP; ++p) {
    const auto& e = s.series[p];
    series.push_back({{"up", e.up}, {"sar", e.sar}, {"ep", e.ep}, {"af", e.af}, {"turn", s.turn[p]}});
  }
  const auto bar = [](const Bar& b) { return json{b.o, b.h, b.l, b.c}; };
  return {{"n", s.n}, {"vs", s.vs}, {"vl", s.vl}, {"sigma", s.sigma}, {"closes", closes}, {"last", bar(s.last)}, {"before", bar(s.before)},
          {"cell", s.cell}, {"vstate", s.vstate}, {"sar", series}};
}

inline State stateOf(const json& j) {
  State s;
  s.n = j.at("n").get<std::size_t>(), s.vs = j.at("vs").get<double>(), s.vl = j.at("vl").get<double>(), s.sigma = j.at("sigma").get<double>();
  const auto& c = j.at("closes");
  for (std::size_t k = 0; k < c.size(); ++k) s.closes[(s.n - c.size() + k) % WIN] = c[k].get<double>();
  const auto bar = [](const json& b) { return Bar{b[0].get<double>(), b[1].get<double>(), b[2].get<double>(), b[3].get<double>(), 0}; };
  s.last = bar(j.at("last")), s.before = bar(j.at("before"));
  s.cell = j.at("cell").get<long>(), s.vstate = j.at("vstate").get<long>();
  for (std::size_t p = 0; p < NP; ++p) {
    const auto& e = j.at("sar")[p];
    s.series[p] = {e.at("up").get<bool>(), e.at("sar").get<double>(), e.at("ep").get<double>(), e.at("af").get<double>()};
    s.turn[p] = e.at("turn").get<bool>();
  }
  return s;
}

// The night's plan (ofm_intraday --plan): the learnt choices and each share's running state after its last bar.
struct Plan {
  std::string market, day;
  double capital = 5000, slip = 10, money = 1;
  std::size_t slots = 5;
  std::array<std::size_t, NVS> periods{};
  std::vector<std::vector<std::pair<double, std::size_t>>> buy;  // per period, per cell: the value before costs (NaN: none), the offset
  struct Share {
    std::string ticker, day;
    bool stampFree = true;
    double usual = 0;
    State state;
  };
  std::vector<Share> shares;
};

inline Plan planOf(const json& j) {
  Plan p;
  p.market = j.at("market").get<std::string>(), p.day = j.at("day").get<std::string>();
  p.capital = j.at("capital").get<double>(), p.slip = j.at("slip").get<double>(), p.money = j.at("money").get<double>();
  p.slots = j.at("slots").get<std::size_t>();
  for (std::size_t v = 0; v < NVS; ++v) p.periods[v] = j.at("periods")[v].get<std::size_t>();
  for (const auto& per : j.at("buy")) {
    std::vector<std::pair<double, std::size_t>> cells;
    for (const auto& c : per) cells.emplace_back(c[0].is_number() ? c[0].get<double>() : kNaN, c[1].get<std::size_t>());
    p.buy.push_back(std::move(cells));
  }
  for (const auto& [t, s] : j.at("shares").items())
    p.shares.push_back({t, s.value("day", ""), s.value("stampFree", true), s.value("usual", 0.0), stateOf(s.at("state"))});
  return p;
}

// What the book asks of IBKR. Stop levels are rounded (round) before they are sent.
struct Orders {
  virtual ~Orders() = default;
  // The level on the share's price ticks, never above `level`.
  virtual double round(const std::string& ticker, double level) = 0;
  // A market buy with its GTC stop as its child, sent together (the stop works the moment the buy fills): the buy's
  // and the stop's ids, {0, 0} when not placed.
  virtual std::pair<int, int> bracket(const std::string& ticker, double qty, double stop) = 0;
  // A GTC stop on its own (a held share whose stop is not working): its id, 0 when not placed.
  virtual int stop(const std::string& ticker, double qty, double stop) = 0;
  // The stop moved in place (its id kept). False: not moved.
  virtual bool moveStop(const std::string& ticker, int stopId, double stop) = 0;
  virtual void cancel(int id) = 0;
};

// A position, or its buy still working: its SAR (carried over the day's bars taken, `applied`), offset, stop, orders.
struct Pos {
  bool held = false;  // false: the buy is working
  Sar z;
  double off = 0, qty = 0, stop = kNaN, placedStop = kNaN, value = 0, period = 0;
  int buyId = 0, stopId = 0;
  std::string bought;
  std::size_t applied = 0;
  bool stopHit = false;  // a finished bar reached its stop (IBKR's stop sold it, or will)
};

class Book {
 public:
  struct Live {
    State st;
    std::size_t taken = 0;  // the day's bars taken
    bool broken = false;    // a gap of more than half (a split, a data error): not traded today
    double near = kNaN;     // how near its SAR is to turning up, in volatilities
    std::optional<Pos> pos;
    bool sold = false;  // sold by its stop today: not bought again today
  };
  Plan plan;
  std::string day;
  std::vector<Live> live;
  std::map<std::string, std::size_t> index;

  Book(Plan p, std::string today) : plan(std::move(p)), day(std::move(today)) {
    for (std::size_t i = 0; i < plan.shares.size(); ++i) {
      Live l;
      l.st = plan.shares[i].state;
      live.push_back(l);
      index[plan.shares[i].ticker] = i;
      nearOf(i);
    }
  }

  // The kernel: share i's finished bars of the day so far (all of them, oldest first); the new ones taken into its
  // state, its position's SAR carried over them (a bar reaching the stop marks it), its stop for the next bar.
  void take(std::size_t i, const std::vector<Bar>& bars) {
    Live& L = live[i];
    if (L.broken) return;
    for (std::size_t k = L.taken; k < bars.size(); ++k) {
      Bar b = bars[k];
      const double prev = L.st.last.c;
      if (!clean(b, prev)) continue;
      if (std::fabs(std::log(b.o / prev)) > 0.5) { L.broken = true; break; }
      if (L.pos && k >= L.pos->applied && !L.pos->stopHit) {
        Pos& q = *L.pos;
        const double sar = nextSar(q.z, L.st);
        // the stop working at the venue in this bar (on the price ticks), else the SAR's own level
        const double level = std::isfinite(q.placedStop) ? q.placedStop : stopLevel(sar, q.off, L.st);
        if (std::isfinite(hit(b, prev, level, 0))) q.stopHit = true;
        else carry(q.z, sar, b);
        q.applied = k + 1;
      }
      advance(L.st, b);
    }
    L.taken = std::max(L.taken, bars.size());
    if (L.pos && !L.pos->stopHit) L.pos->stop = stopLevel(nextSar(L.pos->z, L.st), L.pos->off, L.st);
    nearOf(i);
  }

  // Many shares' bars at once: each share's kernel on the back end, in parallel (a kernel writes only its own share).
  void takeAll(const std::vector<std::pair<std::size_t, std::vector<Bar>>>& batch, const strat::Backend& be) {
    be.parallelFor(batch.size(), [&](std::size_t a, std::size_t e) {
      for (std::size_t k = a; k < e; ++k) take(batch[k].first, batch[k].second);
    });
  }

  struct Buy {
    std::size_t i;
    double value, cost, qty, stop, period, off;
    Sar z;
  };

  // The buys: the fresh shares (their latest bar the latest finished one) whose SAR turned up at it, worth their round
  // trip after costs, best first. A share behind the plan (its state has a gap) is not bought.
  std::vector<Buy> buys(const std::vector<char>& fresh) const {
    std::vector<Buy> out;
    for (std::size_t i = 0; i < live.size(); ++i) {
      const Live& L = live[i];
      const auto& ps = plan.shares[i];
      if (!fresh[i] || L.pos || L.sold || L.broken || ps.day != plan.day || L.st.cell < 0 || L.st.vstate < 0) continue;
      const std::size_t P = plan.periods[std::size_t(L.st.vstate)];
      if (!L.st.turn[P]) continue;
      const auto& [v0, o] = plan.buy[P][std::size_t(L.st.cell)];
      if (!std::isfinite(v0)) continue;
      const double price = L.st.last.c, frac = std::min(1.0, 0.2 * ps.usual / plan.capital), amount = plan.capital * frac;
      const double cost = roundTrip(plan.market.c_str(), amount, price, ps.stampFree, plan.slip), value = v0 - cost;
      const double qty = std::floor(amount / (price * plan.money));
      if (!(value > 0) || qty < 1) continue;
      const Sar u = L.st.upAt(P);
      out.push_back({i, value, cost, qty, stopLevel(nextSar(u, L.st), OFF[o], L.st), STEPS[P], OFF[o], u});
    }
    std::stable_sort(out.begin(), out.end(), [](const Buy& a, const Buy& b) { return a.value > b.value; });
    return out;
  }

  std::size_t holding() const {
    std::size_t n = 0;
    for (const auto& L : live) n += L.pos.has_value();
    return n;
  }

  // The positions first, then the shares nearest a turn up: the `most` to follow.
  std::vector<std::size_t> watch(std::size_t most) const {
    std::vector<std::size_t> w, rest;
    for (std::size_t i = 0; i < live.size(); ++i) (live[i].pos ? w : rest).push_back(i);
    std::stable_sort(rest.begin(), rest.end(), [&](std::size_t a, std::size_t b) {
      const double x = live[a].near, y = live[b].near;
      return std::isfinite(x) && (!std::isfinite(y) || x < y);
    });
    for (std::size_t i : rest) {
      if (w.size() >= most) break;
      if (!live[i].broken && !live[i].sold) w.push_back(i);
    }
    return w;
  }

  // The orders after the bars taken: each position's stop moved to the level for the next bar (placed when it has none),
  // then the buys among the fresh shares, as many as free slots. What it did, as lines.
  std::vector<std::string> act(Orders& o, const std::vector<char>& fresh) {
    std::vector<std::string> said;
    const auto g = [](double x) { char b[32]; std::snprintf(b, sizeof b, "%g", x); return std::string(b); };
    for (std::size_t i = 0; i < live.size(); ++i) {
      if (!live[i].pos) continue;
      Pos& q = *live[i].pos;
      const std::string& t = plan.shares[i].ticker;
      if (q.stopHit || !std::isfinite(q.stop)) continue;  // its stop reached: IBKR's stop sells it
      const double lv = o.round(t, q.stop);
      if (q.held && q.stopId == 0) {
        q.stopId = o.stop(t, q.qty, lv);
        if (q.stopId) q.placedStop = lv, said.push_back(t + ": stop placed at " + g(lv));
        else said.push_back(t + ": NO STOP (not placed)");
      } else if (q.stopId && lv != q.placedStop && o.moveStop(t, q.stopId, lv)) {
        said.push_back(t + ": stop " + g(q.placedStop) + " -> " + g(lv));
        q.placedStop = lv;
      }
    }
    for (const Buy& b : buys(fresh)) {
      if (holding() >= plan.slots) break;
      const std::string& t = plan.shares[b.i].ticker;
      const double lv = o.round(t, b.stop);
      const auto [buyId, stopId] = o.bracket(t, b.qty, lv);
      if (!buyId) { said.push_back(t + ": its buy was not placed"); continue; }
      Pos q;
      q.z = b.z, q.off = b.off, q.qty = b.qty, q.stop = b.stop, q.placedStop = lv, q.value = b.value, q.period = b.period;
      q.buyId = buyId, q.stopId = stopId, q.bought = day, q.applied = live[b.i].taken;
      live[b.i].pos = q;
      said.push_back(t + ": bought at the market (" + g(b.qty) + ", the SAR " + g(b.period) + " turned up; worth " + g(100 * b.value) +
                     "% after costs), its stop " + g(lv) + " with it");
    }
    return said;
  }

  // An order's status from IBKR: a buy filled (held), or dead (its stop cancelled; held if part filled); a stop filled
  // (sold, not bought again today), or dead while held (placed again at the next bar). What it did, as a line.
  std::string event(Orders& o, int id, const std::string& status, double filled) {
    const bool dead = status == "Cancelled" || status == "ApiCancelled" || status == "Inactive";
    for (std::size_t i = 0; i < live.size(); ++i) {
      if (!live[i].pos) continue;
      Pos& q = *live[i].pos;
      const std::string& t = plan.shares[i].ticker;
      if (id == q.buyId && !q.held) {
        if (status == "Filled" || (dead && filled > 0)) {
          q.held = true, q.qty = filled > 0 ? filled : q.qty;
          return t + ": bought (" + std::to_string(long(q.qty)) + "), its stop working";
        }
        if (dead) {
          if (q.stopId) o.cancel(q.stopId);
          live[i].pos.reset();
          return t + ": its buy did not fill";
        }
      }
      if (id == q.stopId && q.stopId) {
        if (status == "Filled") {
          live[i].pos.reset(), live[i].sold = true;
          return t + ": sold by its stop";
        }
        if (dead && q.held) {
          q.stopId = 0, q.placedStop = kNaN;
          return t + ": its stop was cancelled; placed again at the next bar";
        }
      }
    }
    return "";
  }

  // The state file (holds-<M>P.json, mirrored to the store; the desk reads it).
  json stateFile() const {
    json positions = json::object(), pending = json::object(), sold = json::object(), near = json::object();
    for (std::size_t i = 0; i < live.size(); ++i) {
      const auto& L = live[i];
      const std::string& t = plan.shares[i].ticker;
      if (L.sold) sold[t] = day;
      if (std::isfinite(L.near)) near[t] = L.near;
      if (!L.pos) continue;
      const Pos& q = *L.pos;
      (q.held ? positions : pending)[t] = {{"qty", q.qty}, {"bought", q.bought}, {"sar", q.z.sar}, {"ep", q.z.ep}, {"af", q.z.af}, {"step", q.z.step},
                                           {"off", q.off}, {"applied", q.applied}, {"stop", std::isfinite(q.stop) ? json(q.stop) : json(nullptr)},
                                           {"placedStop", std::isfinite(q.placedStop) ? json(q.placedStop) : json(nullptr)}, {"value", q.value},
                                           {"period", q.period}, {"buyId", q.buyId}, {"stopId", q.stopId}, {"stopHit", q.stopHit}};
    }
    return {{"day", day}, {"plan", plan.day}, {"positions", positions}, {"pending", pending}, {"sold", sold}, {"near", near}};
  }

  // The positions and buys kept from an earlier run (a restart, or an earlier day: their SAR goes on from the
  // night's last bar, none of today's bars taken yet); the day's stop sales only from today.
  void restore(const json& f) {
    const bool sameDay = f.value("day", "") == day;
    for (const char* k : {"positions", "pending"}) {
      const json part = f.value(k, json::object());  // kept: its items are iterated
      for (const auto& [t, v] : part.items()) {
        const auto it = index.find(t);
        if (it == index.end()) continue;
        Pos q;
        q.held = std::string(k) == "positions";
        q.z = {v.at("sar").get<double>(), v.at("ep").get<double>(), v.at("af").get<double>(), v.at("step").get<double>()};
        q.off = v.value("off", 0.0), q.qty = v.value("qty", 0.0), q.value = v.value("value", 0.0), q.period = v.value("period", 0.0);
        q.buyId = v.value("buyId", 0), q.stopId = v.value("stopId", 0), q.bought = v.value("bought", "");
        q.applied = sameDay ? v.value("applied", std::size_t(0)) : 0;
        q.stopHit = sameDay && v.value("stopHit", false);
        if (v.contains("placedStop") && v["placedStop"].is_number()) q.placedStop = v["placedStop"].get<double>();
        live[it->second].pos = q;
      }
    }
    const json sold = f.value("sold", json::object());
    if (sameDay)
      for (const auto& [t, v] : sold.items())
        if (index.count(t)) live[index.at(t)].sold = true;
  }

 private:
  void nearOf(std::size_t i) {
    Live& L = live[i];
    if (L.st.vstate < 0 || !(L.st.sigma > 0)) { L.near = kNaN; return; }
    const auto& e = L.st.series[plan.periods[std::size_t(L.st.vstate)]];
    // down: the reversal level over the close; up: it must turn down first
    L.near = (e.up ? 10 + (L.st.last.c - e.sar) / (L.st.sigma * L.st.last.c) : (e.sar - L.st.last.c) / (L.st.sigma * L.st.last.c));
  }
};

}  // namespace psar
