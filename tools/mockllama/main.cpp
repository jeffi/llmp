// mockllama — mock llama-server for scenario tests. Full behavior per
// docs/spec/llmp/modules/app-integration.md §1 arrives at M3; M0 stub only.
#include <cstdio>

int main(int, char**) {
  std::fprintf(stderr, "mockllama — M0 stub, not implemented yet\n");
  return 1;
}
