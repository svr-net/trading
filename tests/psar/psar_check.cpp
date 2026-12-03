// The live PSAR book's checks (include/intraday/live.hpp), on a stand-in for IBKR: no IBKR needed.
// The fixture (tests/psar): a plan with three US shares' state after 30 Nov 2026 (every cell worth buying, two slots)
// and their 5-minute bars of 1 Dec. The SAR turns up at the first bar: two bought as brackets (the third not: no slot),
// the stop with the buy; once filled the stops follow the SAR bar by bar, moved in place; a stop's sale ends the
// position and the share is not bought again that day. A restart from the state file gives the same stops, bit for bit;
// the kernels in parallel the same as one by one; a gap of more than half stops a share's trading; a share behind the
// plan is not bought.
//   psar_check [fixture dir]
#include <cstdio>
#include <fstream>
#include <iostream>
#include <map>
#include <string>
#include <vector>

#include "intraday/live.hpp"
#include "strategy/backend.hpp"

using namespace psar;

namespace {

int bad = 0;
void expect(bool ok, const std::string& what) {
  std::printf("%s: %s\n", what.c_str(), ok ? "OK" : "FAILED");
  bad += !ok;
}

struct FakeOrders : Orders {
  struct O { std::string ticker, kind; double qty, stop; int id, parent; };
  std::vector<O> placed;
  std::vector<std::pair<int, double>> moved;
  std::vector<int> cancelled;
  int next = 100;
  double round(const std::string&, double level) override { return std::floor(level * 2 + 1e-9) / 2; }  // ticks of 0.5
  std::pair<int, int> bracket(const std::string& t, double qty, double stop) override {
    const int b = ++next, s = ++next;
    placed.push_back({t, "buy", qty, 0, b, 0});
    placed.push_back({t, "stop", qty, stop, s, b});
    return {b, s};
  }
  int stop(const std::string& t, double qty, double stop) override {
    placed.push_back({t, "stop", qty, stop, ++next, 0});
    return next;
  }
  bool moveStop(const std::string&, int id, double stop) override {
    moved.emplace_back(id, stop);
    return true;
  }
  void cancel(int id) override { cancelled.push_back(id); }
  int count(const std::string& kind) const {
    int n = 0;
    for (const auto& o : placed) n += o.kind == kind;
    return n;
  }
};

}  // namespace

int main(int argc, char** argv) {
  const std::string dir = argc > 1 ? argv[1] : "tests/psar";
  json pj, bj;
  {
    std::ifstream f(dir + "/plan-US.json");
    if (!f) { std::cerr << "no " << dir << "/plan-US.json\n"; return 2; }
    f >> pj;
    std::ifstream g(dir + "/bars-US.json");
    g >> bj;
  }
  const Plan plan = planOf(pj);
  std::map<std::string, std::vector<Bar>> bars;
  for (const auto& [t, rows] : bj.items())
    for (const auto& r : rows) bars[t].push_back({r[1].get<double>(), r[2].get<double>(), r[3].get<double>(), r[4].get<double>(), r[5].get<double>()});
  const auto upTo = [&](const std::string& t, std::size_t k) { return std::vector<Bar>(bars[t].begin(), bars[t].begin() + long(k)); };
  const auto serial = strat::backends().at("serial")();
  const auto threads = strat::backends().at("threads")();
  const std::vector<char> all(plan.shares.size(), 1);

  // the day, bar by bar
  Book book(plan, "2026-12-01");
  FakeOrders o;
  const auto step = [&](Book& b, FakeOrders& fo, std::size_t k, const strat::Backend& be) {
    std::vector<std::pair<std::size_t, std::vector<Bar>>> batch;
    for (std::size_t i = 0; i < b.live.size(); ++i) batch.emplace_back(i, upTo(b.plan.shares[i].ticker, k));
    b.takeAll(batch, be);
    return b.act(fo, all);
  };
  step(book, o, 1, *threads);
  expect(o.count("buy") == 2 && o.count("stop") == 2 && o.placed[1].parent == o.placed[0].id && o.placed[3].parent == o.placed[2].id,
         "the turn up: two bought as brackets (the stop the buy's child), within two slots");
  expect(!book.live[book.index.at("CCC")].pos, "the third share not bought: no slot");
  const double aaaStop = book.live[book.index.at("AAA")].pos->placedStop;
  expect(aaaStop > 0 && aaaStop < bars["AAA"][0].c && aaaStop == std::floor(book.live[book.index.at("AAA")].pos->stop * 2) / 2,
         "the stop under the price, on the share's ticks, never above the SAR's level");
  for (const auto& x : o.placed)
    if (x.kind == "buy") book.event(o, x.id, "Filled", x.qty);
  expect(book.live[book.index.at("AAA")].pos->held && book.live[book.index.at("BBB")].pos->held, "the buys filled: held, their stops working");
  for (std::size_t k = 2; k <= 6; ++k) step(book, o, k, *threads);
  expect(o.count("stop") == 2 && !o.moved.empty(), "the stops follow the SAR, moved in place (none placed again)");
  for (const auto& [id, lv] : o.moved) {
    (void)id;
    if (!(lv > 0)) expect(false, "a stop moved to a level");
  }
  const Pos bbb = *book.live[book.index.at("BBB")].pos;
  expect(bbb.applied == 6, "the position's SAR has taken the day's bars after its buy");
  // a restart: the state file read back, the same bars: the same stops and SARs, bit for bit
  {
    Book again(plan, "2026-12-01");
    again.restore(json::parse(book.stateFile().dump()));
    FakeOrders o2;
    for (std::size_t i = 0; i < again.live.size(); ++i) again.take(i, upTo(again.plan.shares[i].ticker, 6));
    const Pos& b2 = *again.live[again.index.at("BBB")].pos;
    expect(b2.held && b2.stop == bbb.stop && b2.z.sar == bbb.z.sar && b2.z.ep == bbb.z.ep && b2.z.af == bbb.z.af && b2.stopId == bbb.stopId,
           "a restart from the state file: the same stops and SARs");
  }
  // AAA's stop sells it: the position ends; not bought again today
  book.event(o, book.live[book.index.at("AAA")].pos->stopId, "Filled", 33);
  expect(!book.live[book.index.at("AAA")].pos && book.live[book.index.at("AAA")].sold && book.stateFile()["sold"].contains("AAA"), "sold by its stop");
  const int buys = o.count("buy");
  for (std::size_t k = 7; k <= bars["AAA"].size(); ++k) step(book, o, k, *threads);
  int aaaBuys = 0;
  for (const auto& x : o.placed) aaaBuys += x.ticker == "AAA" && x.kind == "buy";
  expect(aaaBuys == 1, "not bought again the day its stop sold it (" + std::to_string(o.count("buy") - buys) + " other buys later)");
  // a buy that never filled: its stop cancelled, the slot free
  {
    Book b(plan, "2026-12-01");
    FakeOrders f;
    step(b, f, 1, *serial);
    const int id = b.live[b.index.at("AAA")].pos->buyId, stopId = b.live[b.index.at("AAA")].pos->stopId;
    b.event(f, id, "Cancelled", 0);
    expect(!b.live[b.index.at("AAA")].pos && f.cancelled.size() == 1 && f.cancelled[0] == stopId, "a buy that did not fill: its stop cancelled, the slot free");
  }
  // the kernels in parallel: the same as one share at a time
  {
    Book a(plan, "2026-12-01"), b(plan, "2026-12-01");
    std::vector<std::pair<std::size_t, std::vector<Bar>>> batch;
    for (std::size_t i = 0; i < a.live.size(); ++i) batch.emplace_back(i, bars[a.plan.shares[i].ticker]);
    a.takeAll(batch, *threads);
    for (std::size_t i = 0; i < b.live.size(); ++i) b.take(i, bars[b.plan.shares[i].ticker]);
    bool same = true;
    for (std::size_t i = 0; i < a.live.size(); ++i) same = same && stateJson(a.live[i].st).dump() == stateJson(b.live[i].st).dump();
    expect(same, "the kernels on every back end's threads: the same states as one share at a time");
  }
  // a gap of more than half: no trading that day; a share behind the plan: not bought
  {
    Book b(plan, "2026-12-01");
    std::vector<Bar> g = upTo("AAA", 1);
    g[0].o *= 2, g[0].h *= 2, g[0].l *= 2, g[0].c *= 2;
    b.take(b.index.at("AAA"), g);
    Plan behind = plan;
    for (auto& s : behind.shares) s.day = "2026-11-27";
    Book c(behind, "2026-12-01");
    for (std::size_t i = 0; i < c.live.size(); ++i) c.take(i, upTo(c.plan.shares[i].ticker, 1));
    expect(b.live[b.index.at("AAA")].broken && c.buys(all).empty(), "a gap of more than half: not traded; a share behind the plan: not bought");
  }
  // the buys best first: worth more after costs, bought first (the slots filled by value)
  {
    Plan p2 = plan;
    for (auto& per : p2.buy)
      for (auto& c : per) c.first = 0.05;
    p2.shares[p2.shares.size() - 1].usual *= 1;
    Book b(p2, "2026-12-01");
    for (std::size_t i = 0; i < b.live.size(); ++i) b.take(i, upTo(b.plan.shares[i].ticker, 1));
    const auto bs = b.buys(all);
    bool ranked = !bs.empty();
    for (std::size_t k = 1; k < bs.size(); ++k) ranked = ranked && bs[k - 1].value >= bs[k].value;
    expect(ranked, "the buys ranked by their value after costs, best first (" + std::to_string(bs.size()) + ")");
  }
  // a cell with no value learnt (null in the plan): never bought; a share the plan does not follow: restored nowhere
  {
    Plan p3 = plan;
    for (auto& per : p3.buy)
      for (auto& c : per) c.first = kNaN;
    Book b(p3, "2026-12-01");
    for (std::size_t i = 0; i < b.live.size(); ++i) b.take(i, upTo(b.plan.shares[i].ticker, 1));
    json f = json::parse(R"({"day":"2026-12-01","positions":{"ZZZ":{"sar":1,"ep":2,"af":0.02,"step":0.02,"qty":5}}})");
    b.restore(f);
    expect(b.buys(all).empty() && b.holding() == 0, "no value learnt for the cell: not bought; a position in a share the plan does not follow: ignored");
  }
  // a stop IBKR cancelled while held: placed again at the next bar (on its own, at the SAR's level)
  {
    Book b(plan, "2026-12-01");
    FakeOrders f;
    step(b, f, 1, *serial);
    Pos& q = *b.live[b.index.at("AAA")].pos;
    b.event(f, q.buyId, "Filled", q.qty);
    const int oldStop = q.stopId;
    const std::string said = b.event(f, oldStop, "Cancelled", 0);
    const auto lines = step(b, f, 2, *serial);
    bool placed = false;
    for (const auto& l : lines) placed = placed || l.find("AAA: stop placed") != std::string::npos;
    expect(said.find("placed again") != std::string::npos && placed && b.live[b.index.at("AAA")].pos->stopId != oldStop && f.count("stop") == 3,
           "a held share's stop cancelled at IBKR: placed again at the next bar");
  }
  // a buy partly filled, then cancelled: held for what filled
  {
    Book b(plan, "2026-12-01");
    FakeOrders f;
    step(b, f, 1, *serial);
    Pos& q = *b.live[b.index.at("BBB")].pos;
    b.event(f, q.buyId, "Cancelled", 7);
    expect(b.live[b.index.at("BBB")].pos && b.live[b.index.at("BBB")].pos->held && b.live[b.index.at("BBB")].pos->qty == 7, "a buy cancelled after a part filled: held for that part");
  }
  // the next day: a position kept from yesterday goes on (its SAR from the night's state, none of today's bars taken);
  // yesterday's stop sales forgotten
  {
    Book b(plan, "2026-12-01");
    FakeOrders f;
    step(b, f, 1, *serial);
    b.event(f, b.live[b.index.at("BBB")].pos->buyId, "Filled", 161);
    for (std::size_t k = 2; k <= 10; ++k) step(b, f, k, *serial);
    b.live[b.index.at("CCC")].sold = true;
    Book next(plan, "2026-12-02");
    next.restore(json::parse(b.stateFile().dump()));
    const auto& p = next.live[next.index.at("BBB")].pos;
    expect(p && p->held && p->applied == 0 && !next.live[next.index.at("CCC")].sold && p->z.sar == b.live[b.index.at("BBB")].pos->z.sar,
           "the next day: the position kept, its SAR going on, no bar of the new day taken; yesterday's stop sales forgotten");
  }
  // what to follow: the positions first, then the shares nearest a turn up, at most `most`
  {
    Book b(plan, "2026-12-01");
    FakeOrders f;
    step(b, f, 1, *serial);
    const auto w1 = b.watch(1);
    bool posFirst = true;
    for (std::size_t i : w1) posFirst = posFirst && b.live[i].pos.has_value();
    Book c(plan, "2026-12-01");
    const auto w = c.watch(3);
    bool nearest = w.size() == 3;
    for (std::size_t k = 1; k < w.size(); ++k) nearest = nearest && !(c.live[w[k]].near < c.live[w[k - 1]].near);
    expect(posFirst && w1.size() == 2 && nearest, "followed: the positions first (even past the limit), then the nearest to a turn up");
  }
  return bad ? 1 : 0;
}
