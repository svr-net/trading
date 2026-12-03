// The time zones the bridge reads: tzdata.zi in zoneinfo/ beside the program when it is there (the image ships the
// build's own copy: the C++ library reads the tzdata of its own release, and a newer system's file, as on the gateway
// image, it cannot), else the system's (/usr/share/zoneinfo). The program that links this names it to the C++ library
// (__gnu_cxx::zoneinfo_dir_override, apps/ofm_bridge.cpp).
#pragma once

#include <unistd.h>

#include <filesystem>
#include <string>

namespace bridge {

inline const char* zoneinfoDir() {
  static const std::string dir = [] {
    char buf[4096];
    const ssize_t n = ::readlink("/proc/self/exe", buf, sizeof buf - 1);
    if (n > 0) {
      const auto own = std::filesystem::path(std::string(buf, std::size_t(n))).parent_path() / "zoneinfo";
      if (std::filesystem::exists(own / "tzdata.zi")) return own.string();
    }
    return std::string("/usr/share/zoneinfo");
  }();
  return dir.c_str();
}

}  // namespace bridge
