#include <llmp/status/events.hpp>

namespace llmp::status {
namespace {
class NullSink final : public StatusSink {  // for null_sink()
 public:
  void emit(const StatusEvent& /*ev*/) override {}
};
}  // namespace

void emit_noop(const StatusEvent& /*ev*/) {}  // discards by design

StatusSink& null_sink() {
  static NullSink sink;
  return sink;
}

}  // namespace llmp::status
