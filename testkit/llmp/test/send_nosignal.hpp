#pragma once
// testkit — SIGPIPE-masking send flag (net.cpp §5 doctrine for raw test
// sockets): macOS/BSD have SO_NOSIGPIPE per socket but no MSG_NOSIGNAL;
// Linux has MSG_NOSIGNAL but no SO_NOSIGPIPE. Test servers/clients speak raw
// sockets (no http::Server::listen, hence no process-wide SIG_IGN), so every
// ::send pays the flag: on macOS it folds to 0 (SO_NOSIGPIPE already set or
// SIGPIPE simply matches the platform reality), on Linux it prevents a
// client-side close from killing the test process before assertions report.
#include <sys/socket.h>

#if defined(MSG_NOSIGNAL)
#define LLMP_SEND_NOSIGNAL MSG_NOSIGNAL
#else
#define LLMP_SEND_NOSIGNAL 0
#endif
