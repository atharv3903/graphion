#pragma once
#include <string>

namespace graphion {

struct BuildInfo {
  int stage;
  std::string build_type;
  std::string sanitizer;
  std::string compiler;
  std::string built_at;
};

const BuildInfo& build_info();

}  // namespace graphion
