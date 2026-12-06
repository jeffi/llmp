#pragma once
// proxy-internal seam shared by pipeline.cpp and ui.cpp (same role as
// status_internal.hpp in that module): the pieces the dashboard needs that are
// not part of the module's public surface.
#include <llmp/proxy/pipeline.hpp>
#include <llmp/proxy/ui.hpp>

namespace llmp::proxy {

// OpenAI-shaped error reply (defined in pipeline.cpp, where every other
// generated response lives — ui.cpp needs it for its own 404/503 paths and the
// two must not grow separate shapes).
void respond_error(http::Server::Sink&, int status, std::string_view type,
                   std::string_view message, bool retry_after);

// The /stats document, built for one reader. Shared by GET /stats and every
// snapshot frame, because those two must never disagree about what the payload
// is — one builder, two envelopes (§5.3).
//
// `newest_seq`, when given, receives the highest delivery seq the events[]
// section actually contains (unchanged when the section is empty/absent). The
// stream needs exactly that number to advance a reader's resume cursor: taking
// it from a SECOND ring read would let a concurrent emit put the cursor past
// events the frame never carried, and a lost event never comes back.
json::Value stats_document(const Pipeline::Deps&, const StatsQuery&, util::TimePoint now,
                           uint64_t* newest_seq = nullptr);

// GET /stats/stream. Blocks the calling connection worker for the life of the
// stream (that is what a push stream is) and returns when the peer goes, the
// server stops, or --ui-stream-max-age expires the connection.
void serve_stats_stream(const Pipeline::Deps&, const http::Request&,
                        http::Server::Sink&, ui::StreamSlots&);

}  // namespace llmp::proxy
