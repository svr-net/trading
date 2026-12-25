// A CSV whose rows are in their dates' order (the date its first column) kept one file a month: the scan writes the
// 5-minute checks' daily bars this way into the store (learn-cache/<MARKET>/rescan/csv/yyyy-mm.csv), so a night
// rewrites only the months it changed and no file grows past GitHub's 100 MB with the years; the bridge puts them
// together again before the day's first check. Split and join are this one pair: the file the bridge's checks read is
// the scan's byte for byte.
#pragma once

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

namespace months {

namespace fs = std::filesystem;

// `from` as dir/yyyy-mm.csv, each with the header line; rows out of their dates' order throw.
inline void split(const fs::path& from, const fs::path& dir) {
  std::ifstream in(from, std::ios::binary);
  std::string header, line, month;
  std::getline(in, header);
  fs::create_directories(dir);
  std::ofstream out;
  while (std::getline(in, line)) {
    if (line.size() < 7) continue;
    if (line.compare(0, 7, month) != 0) {
      if (!month.empty() && line.compare(0, 7, month) < 0) throw std::runtime_error(from.string() + ": rows out of their dates' order at " + line.substr(0, 10));
      month = line.substr(0, 7);
      out.close();
      out.open(dir / (month + ".csv"), std::ios::binary | std::ios::trunc);
      out << header << '\n';
    }
    out << line << '\n';
  }
}

// A folder of month files made one file of the folder's name: the first whole, the others without their header line.
inline void join(const fs::path& folder) {
  std::vector<fs::path> files;
  for (const auto& e : fs::directory_iterator(folder))
    if (e.path().extension() == ".csv") files.push_back(e.path());
  std::sort(files.begin(), files.end());
  const fs::path tmp = folder.string() + ".join";
  {
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    for (std::size_t k = 0; k < files.size(); ++k) {
      std::ifstream in(files[k], std::ios::binary);
      if (k > 0) in.ignore(std::numeric_limits<std::streamsize>::max(), '\n');
      if (in.peek() != std::ifstream::traits_type::eof()) out << in.rdbuf();
    }
  }
  fs::remove_all(folder);
  fs::rename(tmp, folder);
}

}  // namespace months
