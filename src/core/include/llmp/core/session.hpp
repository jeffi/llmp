#pragma once
#include <string>

namespace llmp::core {

struct SessionKey {                    // home for the type referenced by
  std::string id;                      // RouteRequest (standalone header);
  // id always "p<full.a hex>" — derived, never client-declared (§6.4)
};

}  // namespace llmp::core
