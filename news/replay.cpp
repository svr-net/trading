// What buying on the news would have made, over the stored prices: what the headlines said (read.cpp) bought WAIT minutes
// after good news, sold at the week's last close. news/run.sh does both.
//   replay news|targets SAID EOD INTRADAY [WAIT 5]     news: said.csv, good news bought; targets: targets.csv, a price
//                                                      target raised by 10% or more
#include "judge.hpp"

int main(int n, char** args) {
  return common::run([&] {
    if (n < 5) {
      std::cerr << "replay news|targets SAID EOD INTRADAY [WAIT 5]\n";
      return 2;
    }
    const std::string eod = args[3];
    const week::Market& m = week::markets()[0];
    const auto shares = week::readDays(eod + "/ibkr/US/daily");
    auto es = news::events(common::read(args[2]), news::idsOf(shares));
    std::erase_if(es, [](const news::Event& e) { return e.book == "other"; });
    std::unordered_map<std::string, double> spread;
    if (const std::filesystem::path dir = eod + "/spreads/US"; std::filesystem::exists(dir))
      if (const auto files = common::files(dir, ""); !files.empty()) spread = news::spreads(common::read(files.back()));
    const int wait = n > 5 ? common::number<int>(args[5]).value_or(5) : 5;
    const auto ds = news::judge(es, shares, week::sessions(shares), spread, args[4], m, wait);
    if (ds.empty()) throw std::runtime_error("no news with prices to judge it on");
    if (std::string(args[1]) == "targets") news::report(ds, wait, "up 10% or more", {}, {"up less", "down less", "down 10% or more"});
    else news::report(ds, wait, "good", {"upgraded", "guidance raised"}, {"bad"});
    return 0;
  });
}
