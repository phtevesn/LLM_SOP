// dp_ref.cpp -- independent exact reference for SOP: Held-Karp DP over all subsets (n <= 24).
// Written separately from the solver: it shares no code with it. usage: dp_ref file.sop -> optimal cost or -1
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>
int main(int argc, char** argv) {
  if (argc < 2) return 2;
  std::ifstream f(argv[1]);
  std::stringstream ss; ss << f.rdbuf();
  std::string txt = ss.str();
  size_t p = txt.find("EDGE_WEIGHT_SECTION");
  std::istringstream in(txt.substr(p + 19));
  int n; in >> n;
  std::vector<long long> T(n * n);
  for (auto& x : T) in >> x;
  if (n > 24) { std::fprintf(stderr, "n too large\n"); return 2; }
  std::vector<uint32_t> pred(n, 0);
  for (int a = 0; a < n; ++a) for (int b = 0; b < n; ++b) if (a != b && T[a * n + b] < 0) pred[a] |= 1u << b;
  const int32_t INF = INT32_MAX / 2;
  std::vector<int32_t> dp((size_t)(1u << n) * n, INF);
  for (int u = 0; u < n; ++u) if (pred[u] == 0) dp[(size_t)(1u << u) * n + u] = 0;
  for (uint32_t mask = 1; mask < (1u << n); ++mask)
    for (int last = 0; last < n; ++last) {
      int32_t c = dp[(size_t)mask * n + last];
      if (c >= INF) continue;
      for (int u = 0; u < n; ++u) {
        if (mask >> u & 1) continue;
        if (pred[u] & ~mask) continue;
        if (T[last * n + u] < 0) continue;
        int32_t nc = c + (int32_t)T[last * n + u];
        size_t k = (size_t)(mask | 1u << u) * n + u;
        if (nc < dp[k]) dp[k] = nc;
      }
    }
  int32_t best = INF;
  uint32_t full = (n == 32) ? 0xffffffffu : ((1u << n) - 1);
  for (int l = 0; l < n; ++l) best = std::min(best, dp[(size_t)full * n + l]);
  std::printf("%lld\n", best >= INF ? -1LL : (long long)best);
  return 0;
}
