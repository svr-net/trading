// What the week's rules would have made in each market, and whether they may have money there.
//   replay EOD INTRADAY [FROM: the first day kept aside, 2026-07-01] [STOP: usual days, 0] [MARKETS: US,UK,EU,APAC]
//     [OUT: the desk page's file, web/data/week.json]
#include <set>

#include "weeks.hpp"

using namespace week;
using common::fixed, common::percent;

// A span of weeks: how the rule did, what that is a year, and its worst fall.
struct Span {
  Record did;
  double year, fall;
};

static Span span(const std::vector<Week>& ws, double cost) {
  double worth = 1, peak = 1, fall = 0;
  for (const Week& w : ws) {
    std::vector<double> made;
    for (const Trade& t : w.trades) made.push_back(t.made);
    worth *= 1 + mean(made) - cost, peak = std::max(peak, worth), fall = std::min(fall, worth / peak - 1);
  }
  return {judged(ws, cost), std::exp(std::log(std::max(worth, 0.000001)) * 52 / std::max(1.0, static_cast<double>(ws.size()))) - 1, fall};
}

static void said(const std::string& name, const Span& s) {
  std::cout << "  " << common::left(name, 14) << common::right(std::to_string(s.did.weeks), 4) << " weeks, after costs " << percent(s.did.made) << " a week (t "
            << fixed(s.did.madeT, 1) << "), " << percent(s.year) << " a year, worst fall " << percent(s.fall) << " | its own part, after costs " << percent(s.did.own) << " (t "
            << fixed(s.did.ownT, 1) << ")\n";
}

// The same for the desk page (web/data/week.json): parts of the money traded, no price and no share.
static std::string written(const Span& s) {
  return "{\"weeks\":" + std::to_string(s.did.weeks) + ",\"made\":" + fixed(s.did.made, 6) + ",\"own\":" + fixed(s.did.own, 6) + ",\"ownT\":" + fixed(s.did.ownT, 2) +
         ",\"fall\":" + fixed(s.fall, 4) + "}";
}

int main(int n, char** args) {
  return common::run([&] {
    if (n < 3) {
      std::cerr << "replay EOD INTRADAY [FROM 2026-07-01] [STOP 0] [MARKETS US,UK,EU,APAC] [OUT]\n";
      return 2;
    }
    const std::string eod = args[1], intraday = args[2];
    const int from = common::dayOf(n > 3 ? args[3] : "2026-07-01");
    const double stop = n > 4 ? common::number(args[4]).value_or(0) : 0;
    const std::string asked = n > 5 ? args[5] : "US,UK,EU,APAC";
    const auto names = common::split(asked, ',');
    const std::set<std::string_view> only(names.begin(), names.end());
    std::string found;
    int last = 0;
    for (const Market& m : markets()) {
      if (!only.count(m.name)) continue;
      const auto shares = readDays(eod + "/ibkr/" + m.name + "/daily");
      if (shares.empty()) throw std::runtime_error("no daily bars in " + eod + "/ibkr/" + m.name + "/daily");
      const auto ws = weeksOf(m, shares, intraday, stop, 20);
      const double cost = roundTrip(m);
      std::vector<Week> seen, unseen;
      std::size_t all = 0, five = 0, stops = 0;
      for (const Week& w : ws) {
        (w.day < from ? seen : unseen).push_back(w), last = std::max(last, w.day), all += w.trades.size();
        for (const Trade& t : w.trades) five += t.checked, stops += t.why == Act::Stop;
      }
      std::cout << m.name << ": " << shares.size() << " shares, a round trip costs " << percent(cost) << "; " << all << " trades, " << five << " on 5-minute checks, " << stops << " stopped\n";
      const Span before = span(seen, cost), since = span(unseen, cost);
      said("to " + iso(from), before);
      said("kept aside", since);
      const std::string no = refused(before.did, since.did);
      found += (found.empty() ? "" : ",") + std::string("{\"market\":\"") + m.name + "\",\"cost\":" + fixed(cost, 6) + ",\"seen\":" + written(before) + ",\"kept\":" + written(since) +
               ",\"why\":\"" + no + "\"}";
      std::cout << (no.empty() ? "  the rule may trade here" : "  no money for the rule here: " + no) << std::endl;
    }
    if (n > 6)
      common::write(args[6], "{\"from\":\"" + iso(from) + "\",\"lastWeek\":\"" + iso(last) + "\",\"places\":20,\"stop\":" + fixed(stop, 2) + ",\"markets\":[" + found + "]}\n");
    return 0;
  });
}
