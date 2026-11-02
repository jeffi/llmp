// llmp — M0 stub binary. Real wiring lands at M5
// (docs/spec/llmp/modules/app-integration.md §2: options → logger →
// registry → router → status bus/views → http server → signals).
#include <cstdio>

#include <llmp/version.hpp>

int main(int, char**) {
  std::fprintf(stderr, "llmp %s (%s, %s) — M0 stub, not implemented yet\n",
               llmp::version(), llmp::compiler(), llmp::platform());
  return 1;
}
