#include "ingest/scc.h"

#include <algorithm>
#include <limits>

namespace graphion::ingest {

SccResult tarjan_scc(std::uint32_t n, const std::vector<std::uint32_t>& first_out,
                     const std::vector<std::uint32_t>& dst) {
  constexpr std::uint32_t kUnvisited = std::numeric_limits<std::uint32_t>::max();
  std::vector<std::uint32_t> index(n, kUnvisited), low(n, 0);
  std::vector<bool> on_stack(n, false);
  std::vector<std::uint32_t> scc_stack;   // Tarjan's node stack
  struct Frame {
    std::uint32_t v;
    std::uint32_t next_edge;  // next outgoing edge of v to examine
  };
  std::vector<Frame> call;                 // explicit DFS call stack

  SccResult r;
  r.component.assign(n, kUnvisited);
  std::uint32_t next_index = 0;

  for (std::uint32_t root = 0; root < n; ++root) {
    if (index[root] != kUnvisited) continue;
    call.push_back({root, first_out[root]});
    index[root] = low[root] = next_index++;
    scc_stack.push_back(root);
    on_stack[root] = true;

    while (!call.empty()) {
      Frame& f = call.back();
      const std::uint32_t v = f.v;
      if (f.next_edge < first_out[v + 1]) {
        const std::uint32_t w = dst[f.next_edge++];
        if (index[w] == kUnvisited) {  // tree edge: "recurse" into w
          index[w] = low[w] = next_index++;
          scc_stack.push_back(w);
          on_stack[w] = true;
          call.push_back({w, first_out[w]});  // invalidates f; not used again this iteration
        } else if (on_stack[w]) {      // back/cross edge into the current SCC candidate
          low[v] = std::min(low[v], index[w]);
        }
        continue;
      }
      // All edges of v done: v is a root of an SCC if low == index.
      if (low[v] == index[v]) {
        std::uint32_t size = 0;
        for (;;) {
          const std::uint32_t w = scc_stack.back();
          scc_stack.pop_back();
          on_stack[w] = false;
          r.component[w] = r.count;
          ++size;
          if (w == v) break;
        }
        r.sizes.push_back(size);
        ++r.count;
      }
      call.pop_back();
      if (!call.empty()) {  // "return" to the parent: propagate low
        const std::uint32_t parent = call.back().v;
        low[parent] = std::min(low[parent], low[v]);
      }
    }
  }
  r.largest = static_cast<std::uint32_t>(std::max_element(r.sizes.begin(), r.sizes.end()) - r.sizes.begin());
  return r;
}

}  // namespace graphion::ingest
