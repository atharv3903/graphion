#include "util/build_info.h"

namespace graphion {

const BuildInfo& build_info() {
  static const BuildInfo info{
      GRAPHION_STAGE,
      GRAPHION_BUILD_TYPE,
      GRAPHION_SANITIZER_NAME,
#if defined(__clang__)
      std::string("clang ") + __clang_version__,
#elif defined(__GNUC__)
      std::string("gcc ") + __VERSION__,
#else
      "unknown",
#endif
      std::string(__DATE__) + " " + __TIME__,
  };
  return info;
}

}  // namespace graphion
