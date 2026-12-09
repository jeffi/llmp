#pragma once
#include <string_view>

namespace llmp::proxy::ui {

// The dashboard's three assets, embedded into the binary at build time
// (cmake/embed_assets.cmake generates the definitions from src/ui/*).
//
// They are compiled in rather than read from disk because llmp ships as one
// binary with no install tree: a --static-dir would add a path to traverse and a
// file to be missing, and buy nothing. The bytes are fixed at build time, so
// every asset response is a Content-Length body from a string literal.
//
// dashboard_html() is the TEMPLATE: it still contains the ui::token_placeholder
// marker where the page's read token belongs. Only the /ui handler substitutes
// it, so a secret never lands in a cached/static asset (and never in the two
// files a browser fetches without credentials).
std::string_view dashboard_html();
std::string_view app_css();
std::string_view app_js();

// The exact marker dashboard.html carries inside its <meta> content attribute.
constexpr std::string_view token_placeholder = "__LLMP_UI_TOKEN__";

// Content type for an embedded asset path ("/ui/app.css" → "text/css"), empty
// when the path is not an asset. Exact-match table: no path is ever resolved
// against a filesystem, so there is nothing to traverse.
std::string_view asset_type(std::string_view path);

}  // namespace llmp::proxy::ui
