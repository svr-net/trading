// What the stored headlines say of their shares, read by svr-net/synaptic's English reader (words as points of a conformal
// geometry, a sentence as a walk through it: its README), each headline by itself.
//   read EOD OUT     the headlines in EOD/news/US; OUT: a folder, for said.csv (unix,share,good, bad or other,why) and
//                    targets.csv (unix,share,how far a price target moved)
//   read check news/sample.txt    it says what it should
//   read show        each line of what comes in, and the facts read in it
// Built where svr-net/synaptic, compute and store are checked out (news/run.sh).
#include "judge.hpp"

// synaptic's English, and the ten verbs of the trade it does not teach, in its own words ("upgrades form upgrade"): the
// stems of rules.hpp, no other
#define kEnglish kOxford
#include "synaptic/english_oxford.hpp"
#undef kEnglish
namespace synaptic::english {
inline const std::string kEnglish = [] {
  std::string s = kOxford;
  for (const std::string v : {"upgrade", "downgrade", "reiterate", "initiate", "reaffirm", "maintain", "raise", "lower", "cut", "guide"}) {
    const bool e = v.back() == 'e', cut = v == "cut";
    for (const std::string& form : {v + "s", cut ? v : v + (e ? "d" : "ed"), (e ? v.substr(0, v.size() - 1) : cut ? v + "t" : v) + "ing"}) s += form + " be verb; " + form + " form " + v + "\n";
    s += v + " be base\n";
  }
  return s;
}();
}  // namespace synaptic::english
#include "synaptic/english.hpp"

using namespace news;

static std::string nameOf(const synaptic::Concept& c) {
  std::string r;
  for (auto m = c.mods.rbegin(); m != c.mods.rend(); ++m) r += *m + " ";
  return common::lower(r + c.name);
}

static std::vector<Fact> factsIn(const std::string& text) {
  const bool sure = !doubtful(text);
  std::vector<Fact> r;
  for (const auto& f : synaptic::english::factsOf(text)) {
    if (f.fact.op.terms.empty()) continue;
    const auto& t = f.fact.op.terms.front();
    r.push_back({nameOf(f.fact.subject), sure && !t.denied, common::lower(t.verb + (t.role.empty() ? "" : " " + t.role)), nameOf(f.fact.object)});
  }
  return r;
}

// What each text says, the same text read once.
static Readings readings(const std::vector<std::string>& texts) {
  std::set<std::string> once(texts.begin(), texts.end());
  const std::vector<std::string> all(once.begin(), once.end());
  auto facts = common::each(all.size(), [&](std::size_t i) { return factsIn(all[i]); });
  Readings r;
  for (std::size_t i = 0; i < all.size(); ++i) r[all[i]] = std::move(facts[i]);
  return r;
}

// news/sample.txt: good news, bad news and neither, each under its own line ("# good")
static int check(const std::string& file) {
  const std::string body = common::read(file);
  std::string want;
  std::map<std::string, int> n;
  for (const auto l : common::lines(body)) {
    if (l.empty()) continue;
    if (l.starts_with("# ")) { want = l.substr(2); continue; }
    const std::string text = plain(std::string(l));
    const Said s = said(factsIn(text), 1);
    const std::string got = s.of == Said::Good ? "good" : s.of == Said::Bad ? "bad" : "neither";
    common::expect(got == want, "read as " + got + ", not " + want + ": " + text);
    ++n[got];
  }
  std::cout << "the sample: " << n["good"] << " good, " << n["bad"] << " bad, " << n["neither"] << " neither: OK\n";
  return 0;
}

int main(int n, char** args) {
  return common::run([&] {
    const std::string what = n > 1 ? args[1] : "";
    if (n == 3 && what == "check") return check(args[2]);
    if (n == 2 && what == "show") {
      for (std::string l; std::getline(std::cin, l);) {
        const std::string text = plain(l);
        const Said s = said(factsIn(text), 1);
        const auto t = targetIn(text);
        std::cout << text << "  [" << (s.of ? s.why : "-") << (t ? "; target " + common::fixed(t->now, 2) + " from " + common::fixed(t->old, 2) : "") << "]\n";
        for (const Fact& f : factsIn(text)) std::cout << "    " << f.subject << " | " << (f.sure ? "" : "(not sure) ") << f.kind << " | " << f.object << "\n";
      }
      return 0;
    }
    if (n != 3) {
      std::cerr << "read EOD OUT | check SAMPLE | show\n";
      return 2;
    }
    const auto hs = headlines(what + "/news/US");
    std::vector<std::string> texts;
    for (const Headline& h : hs) texts.push_back(h.text);
    const Readings read = readings(texts);
    std::string all, moved;
    int good = 0, bad = 0;
    for (const Headline& h : hs) {
      const Said s = said(read.at(h.text), h.shares);
      all += written(h, s), good += s.of == Said::Good, bad += s.of == Said::Bad;
    }
    const auto ts = targets(hs, read);
    for (const auto& t : ts) moved += t;
    const std::filesystem::path out = args[2];
    common::write(out / "said.csv", all), common::write(out / "targets.csv", moved);
    std::cout << hs.size() << " headlines, " << read.size() << " different; " << good << " good, " << bad << " bad; " << ts.size() << " price targets moved\n";
    return 0;
  });
}
